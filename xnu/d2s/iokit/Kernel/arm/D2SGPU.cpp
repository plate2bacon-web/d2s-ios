/*
 * Galaxy Note 10+ (d2s): user-space interface to the Mali-G76 driver core
 * (bsd/dev/d2s_gpu.c). GPU step 3b.
 *
 * IOServiceOpen(IOServiceMatching("D2SGPU"), mach_task_self(), 0, &conn)
 * gives a process its own GPU context: a hardware address space and page
 * tables. Buffers are wired kernel memory mapped into that GPU address
 * space and, with IOConnectMapMemory64(conn, handle, ...), into the
 * process. Selectors (IOConnectCall*Method):
 *
 *   0 GET_INFO      struct out  struct d2s_gpu_uinfo
 *   1 BUF_CREATE    in  size, flags (1 GPU write, 2 GPU exec)
 *                   out handle, GPU address, size (4 KiB multiple)
 *   2 BUF_DESTROY   in  handle (process mappings keep the memory alive)
 *   3 SUBMIT        in  job slot, GPU address of the first job, timeout us
 *                   out rc (0 done, 1 job error, 2 MMU fault, 3 timeout,
 *                   4 invalid), us, JS status, fault status, fault
 *                   address, reset ok
 *   4 LOG           struct in  text, written to the kernel log
 *
 * SUBMIT is synchronous (completion is polled; no interrupts yet) and
 * writes back and invalidates every buffer of the context around the job,
 * since the GPU does not snoop CPU caches. GPU addresses come from
 * [32 MiB, 4 GiB) with a guard page between buffers, like Linux panfrost.
 *
 * At boot, a thread runs the same buffer and submit path once from the
 * kernel and logs "D2S GPU UC: BOOT TEST ...".
 */
#include <pexpert/arm64/board_config.h>

#if defined(D2S)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include "SweetSurface.h"
#include "D2SAudio.h"
extern "C" void d2s_wifi_start(void);
extern "C" void d2s_bt_start(void);
extern "C" void HakiosMaliStart(void);
#include "../../../bsd/dev/d2s_gpu.h"

extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);

static int d2s_gpu_wc = 1;		/* boot-arg d2sgpu_wc=1: write-combined BOs (no per-submit cache flush) */
static volatile SInt64 g_d2s_perf_submits, g_d2s_perf_gpu_us;
static volatile SInt64 g_d2s_perf_syncs, g_d2s_perf_sync_us;
static volatile UInt64 g_d2s_perf_since;

static void
d2s_gpu_perf_tick(uint64_t now)
{
	uint64_t was = (uint64_t)g_d2s_perf_since;
	if (was == 0) {
		(void)OSCompareAndSwap64(0, now, &g_d2s_perf_since);
		return;
	}
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(now - was, &ns);
	if (ns < 10000000000ull || !OSCompareAndSwap64(was, now, &g_d2s_perf_since)) {
		return;
	}
	SInt64 sub = OSAddAtomic64(-g_d2s_perf_submits, &g_d2s_perf_submits);
	SInt64 gus = OSAddAtomic64(-g_d2s_perf_gpu_us, &g_d2s_perf_gpu_us);
	SInt64 syn = OSAddAtomic64(-g_d2s_perf_syncs, &g_d2s_perf_syncs);
	SInt64 sus = OSAddAtomic64(-g_d2s_perf_sync_us, &g_d2s_perf_sync_us);
	if (sub > 0 || syn > 0) {
		IOLog("D2S GPU PERF: 10s submits=%lld gpu=%lldms (avg %lldus) syncs=%lld sync=%lldms (avg %lldus) wc=%d\n",
		    (long long)sub, (long long)(gus / 1000), (long long)(sub ? gus / sub : 0),
		    (long long)syn, (long long)(sus / 1000), (long long)(syn ? sus / syn : 0),
		    d2s_gpu_wc);
	}
}

#define GPAGE		4096u
#define VA_START	(32ull << 20)
#define VA_END		(4ull << 30)
#define MAX_BUFS	2048u
#define MAX_BUF_SIZE	(256u << 20)

/* GET_INFO payload; same layout in user space (tools/d2s-gpu/d2sgpu.h) */
struct d2s_gpu_uinfo {
	uint32_t version;		/* 1 */
	uint32_t gpu_id;
	uint32_t mmu_features;
	uint32_t as_present;
	uint32_t js_present;
	uint32_t tiler_present;
	uint32_t l2_present;
	uint32_t as;			/* this connection's address space */
	uint64_t shader_present;
};

/* ---- one GPU address space with its buffers ------------------------- */

struct D2SGPUBuf {
	IOMemoryDescriptor *md;		/* NULL = free slot */
	SweetSurface *surf;		/* non-NULL when imported from an IOSurface */
	vm_offset_t kva;		/* kernel mapping address for cache flush */
	uint64_t gva;
	uint32_t size;
	uint32_t flags;
	bool cpu_mapped;		/* true once mapped into user task via clientMemoryForType */
};

class D2SGPUSpace {
public:
	bool init(void);
	void destroy(void);
	IOReturn create(uint64_t size, uint32_t flags, uint32_t *handle, uint64_t *gva,
	    uint64_t *out_size);
	IOReturn importSurface(uint32_t surface_id, uint32_t *handle, uint64_t *gva,
	    uint64_t *out_size, uint32_t *out_w, uint32_t *out_h, uint32_t *out_bpr,
	    uint32_t *out_fmt);
	IOReturn syncBuf(uint32_t handle);
	IOReturn destroyBuf(uint32_t handle);
	IOMemoryDescriptor *buffer(uint32_t handle, bool *is_surf = NULL);	/* retained */
	int submit(int js, uint64_t head, uint32_t timeout_us, struct d2s_gpu_result *r,
	    const uint32_t *bos = NULL, uint32_t nbos = 0);
	int as(void) const { return ctx.as; }

private:
	uint64_t findVA(uint64_t size, uint32_t flags);
	void flushAll(void);
	void flushHandles(const uint32_t *bos, uint32_t nbos);

	IOLock *lock;
	struct d2s_gpu_ctx ctx;
	D2SGPUBuf *bufs;
	bool ready;
};

bool
D2SGPUSpace::init(void)
{
	ready = false;
	bufs = NULL;
	lock = IOLockAlloc();
	if (lock == NULL) {
		return false;
	}
	bufs = IONewZero(D2SGPUBuf, MAX_BUFS);
	if (bufs == NULL || !d2s_gpu_ctx_init(&ctx)) {
		destroy();
		return false;
	}
	ready = true;
	return true;
}

void
D2SGPUSpace::destroy(void)
{
	if (bufs != NULL) {
		for (uint32_t i = 0; i < MAX_BUFS; i++) {
			if (bufs[i].md != NULL) {
				(void)destroyBuf(i + 1);
			}
		}
		IODelete(bufs, D2SGPUBuf, MAX_BUFS);
		bufs = NULL;
	}
	if (ready) {
		d2s_gpu_ctx_destroy(&ctx);
		ready = false;
	}
	if (lock != NULL) {
		IOLockFree(lock);
		lock = NULL;
	}
}

/* First fit in [VA_START, VA_END) with a guard page after every buffer;
 * executable shader buffers must not cross a 16 MiB boundary on Bifrost;
 * lock held. */
uint64_t
D2SGPUSpace::findVA(uint64_t size, uint32_t flags)
{
	uint64_t cand = VA_START;
	bool exec = (flags & D2S_GPU_MAP_EXEC) != 0 && size <= (16ull << 20);
	bool moved = true;
	while (moved) {
		moved = false;
		if (exec && ((cand & 0xffffffull) + size > 0x1000000ull)) {
			cand = (cand + 0x1000000ull) & ~0xffffffull;
		}
		if (cand + size > VA_END) {
			return 0;
		}
		for (uint32_t i = 0; i < MAX_BUFS; i++) {
			if (bufs[i].md == NULL) {
				continue;
			}
			uint64_t lo = bufs[i].gva, hi = lo + bufs[i].size + GPAGE;
			if (cand < hi && lo < cand + size + GPAGE) {
				cand = hi;
				moved = true;
			}
		}
	}
	return cand;
}

IOReturn
D2SGPUSpace::create(uint64_t size, uint32_t flags, uint32_t *handle, uint64_t *gva,
    uint64_t *out_size)
{
	if (!ready || size == 0 || size > MAX_BUF_SIZE || (flags & ~3u)) {
		return kIOReturnBadArgument;
	}
	/* whole kernel pages: a process maps whole pages, so nothing else may
	 * share the last one */
	size = (size + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	IOOptionBits opts = kIODirectionInOut | kIOMemoryKernelUserShared;
	if (d2s_gpu_wc) {
		opts |= kIOMapWriteCombineCache;
	}
	IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
		kernel_task, opts, size, PAGE_SIZE);
	if (md == NULL) {
		return kIOReturnNoMemory;
	}
	uint32_t npages = (uint32_t)(size / GPAGE);
	uint64_t *pas = IONew(uint64_t, npages);
	if (pas == NULL) {
		md->release();
		return kIOReturnNoMemory;
	}
	for (uint32_t i = 0; i < npages; i++) {
		IOByteCount len = 0;
		pas[i] = md->getPhysicalSegment((IOByteCount)i * GPAGE, &len, kIOMemoryMapperNone);
	}
	bzero(md->getBytesNoCopy(), size);
	d2s_gpu_flush((vm_offset_t)md->getBytesNoCopy(), (uint32_t)size);

	IOReturn ret = kIOReturnNoSpace;
	IOLockLock(lock);
	uint32_t slot = MAX_BUFS;
	for (uint32_t i = 0; i < MAX_BUFS; i++) {
		if (bufs[i].md == NULL) {
			slot = i;
			break;
		}
	}
	uint64_t va = slot < MAX_BUFS ? findVA(size, flags) : 0;
	if (va != 0) {
		if (d2s_gpu_map_pages(&ctx, va, pas, npages, flags)) {
			bufs[slot].md = md;
			bufs[slot].surf = NULL;
			bufs[slot].kva = (vm_offset_t)md->getBytesNoCopy();
			bufs[slot].gva = va;
			bufs[slot].size = (uint32_t)size;
			bufs[slot].flags = flags;
			bufs[slot].cpu_mapped = false;
			*handle = slot + 1;
			*gva = va;
			*out_size = size;
			md = NULL;
			ret = kIOReturnSuccess;
		} else {
			d2s_gpu_unmap(&ctx, va, size);
			ret = kIOReturnNoMemory;
		}
	}
	IOLockUnlock(lock);
	IODelete(pas, uint64_t, npages);
	if (md != NULL) {
		md->release();
	}
	return ret;
}

IOReturn
D2SGPUSpace::importSurface(uint32_t surface_id, uint32_t *handle, uint64_t *gva,
    uint64_t *out_size, uint32_t *out_w, uint32_t *out_h, uint32_t *out_bpr,
    uint32_t *out_fmt)
{
	if (!ready || surface_id == 0) {
		return kIOReturnBadArgument;
	}
	SweetSurface *s = sweet_surface_copy(surface_id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	/* Only import kernel-allocated writable surfaces (not read-only wrapped client memory) */
	if (s->memory == NULL || s->wrapped || s->allocSize == 0 || s->allocSize > MAX_BUF_SIZE) {
		s->release();
		return kIOReturnUnsupported;
	}
	vm_offset_t kva = (vm_offset_t)s->kernelAddress();
	uint64_t size = (s->allocSize + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	if (size > s->memory->getLength()) {
		size = s->memory->getLength() & ~(uint64_t)(PAGE_SIZE - 1);
	}
	if (kva == 0 || size == 0) {
		s->release();
		return kIOReturnNoMemory;
	}
	uint32_t npages = (uint32_t)(size / GPAGE);
	uint64_t *pas = IONew(uint64_t, npages);
	if (pas == NULL) {
		s->release();
		return kIOReturnNoMemory;
	}
	bool bad_pa = false;
	for (uint32_t i = 0; i < npages; i++) {
		IOByteCount len = 0;
		pas[i] = s->memory->getPhysicalSegment((IOByteCount)i * GPAGE, &len, kIOMemoryMapperNone);
		if (pas[i] == 0) {
			bad_pa = true;
			break;
		}
	}
	if (bad_pa) {
		IODelete(pas, uint64_t, npages);
		s->release();
		return kIOReturnVMError;
	}
	d2s_gpu_flush(kva, (uint32_t)size);

	uint32_t flags = D2S_GPU_MAP_WRITE;
	IOReturn ret = kIOReturnNoSpace;
	IOLockLock(lock);
	uint32_t slot = MAX_BUFS;
	for (uint32_t i = 0; i < MAX_BUFS; i++) {
		if (bufs[i].md == NULL) {
			slot = i;
			break;
		}
	}
	uint64_t va = slot < MAX_BUFS ? findVA(size, flags) : 0;
	if (va != 0) {
		if (d2s_gpu_map_pages(&ctx, va, pas, npages, flags)) {
			s->memory->retain();
			bufs[slot].md = s->memory;
			bufs[slot].surf = s;	/* takes our ref */
			bufs[slot].kva = kva;
			bufs[slot].gva = va;
			bufs[slot].size = (uint32_t)size;
			bufs[slot].flags = flags;
			bufs[slot].cpu_mapped = false;
			*handle = slot + 1;
			*gva = va;
			*out_size = size;
			*out_w = s->width;
			*out_h = s->height;
			*out_bpr = s->bytesPerRow;
			*out_fmt = s->pixelFormat;
			s = NULL;
			ret = kIOReturnSuccess;
		} else {
			d2s_gpu_unmap(&ctx, va, size);
			ret = kIOReturnNoMemory;
		}
	}
	IOLockUnlock(lock);
	IODelete(pas, uint64_t, npages);
	if (s != NULL) {
		s->release();
	}
	return ret;
}

IOReturn
D2SGPUSpace::syncBuf(uint32_t handle)
{
	IOLockLock(lock);
	if (handle < 1 || handle > MAX_BUFS || bufs[handle - 1].md == NULL) {
		IOLockUnlock(lock);
		return kIOReturnBadArgument;
	}
	D2SGPUBuf *b = &bufs[handle - 1];
	if (b->kva != 0) {
		uint32_t flen = b->size;
		if (b->surf != NULL && b->surf->bytesPerRow > 0 && b->surf->height > 0) {
			uint64_t plane0 = (uint64_t)b->surf->bytesPerRow * b->surf->height;
			if (plane0 < flen) {
				flen = (uint32_t)plane0;
			}
		}
		uint64_t t0 = mach_absolute_time();
		d2s_gpu_flush(b->kva, flen);
		uint64_t t1 = mach_absolute_time(), ns = 0;
		absolutetime_to_nanoseconds(t1 - t0, &ns);
		OSAddAtomic64(1, &g_d2s_perf_syncs);
		OSAddAtomic64((SInt64)(ns / 1000), &g_d2s_perf_sync_us);
		d2s_gpu_perf_tick(t1);
	}
	IOLockUnlock(lock);
	return kIOReturnSuccess;
}

IOReturn
D2SGPUSpace::destroyBuf(uint32_t handle)
{
	IOMemoryDescriptor *md = NULL;
	SweetSurface *surf = NULL;
	IOLockLock(lock);
	if (handle >= 1 && handle <= MAX_BUFS && bufs[handle - 1].md != NULL) {
		D2SGPUBuf *b = &bufs[handle - 1];
		d2s_gpu_unmap(&ctx, b->gva, b->size);
		md = b->md;
		surf = b->surf;
		bzero(b, sizeof(*b));
	}
	IOLockUnlock(lock);
	if (md == NULL) {
		return kIOReturnBadArgument;
	}
	md->release();
	if (surf != NULL) {
		surf->release();
	}
	return kIOReturnSuccess;
}

IOMemoryDescriptor *
D2SGPUSpace::buffer(uint32_t handle, bool *is_surf)
{
	IOMemoryDescriptor *md = NULL;
	IOLockLock(lock);
	if (handle >= 1 && handle <= MAX_BUFS && bufs[handle - 1].md != NULL) {
		bufs[handle - 1].cpu_mapped = true;
		if (is_surf != NULL) {
			*is_surf = (bufs[handle - 1].surf != NULL);
		}
		md = bufs[handle - 1].md;
		md->retain();
	}
	IOLockUnlock(lock);
	return md;
}

/* lock held */
void
D2SGPUSpace::flushAll(void)
{
	for (uint32_t i = 0; i < MAX_BUFS; i++) {
		if (bufs[i].md != NULL && bufs[i].cpu_mapped && bufs[i].surf == NULL && bufs[i].kva != 0) {
			d2s_gpu_flush(bufs[i].kva, bufs[i].size);
		}
	}
}

/* lock held: skip GPU-only BOs (PANFROST_BO_HEAP, offscreen FBOs) and imported
 * IOSurface targets (which are flushed once at end-of-frame via SYNC_BUF). */
void
D2SGPUSpace::flushHandles(const uint32_t *bos, uint32_t nbos)
{
	if (bos == NULL || nbos == 0) {
		flushAll();
		return;
	}
	for (uint32_t i = 0; i < nbos; i++) {
		uint32_t h = bos[i];
		if (h >= 1 && h <= MAX_BUFS && bufs[h - 1].md != NULL &&
		    bufs[h - 1].cpu_mapped && bufs[h - 1].surf == NULL && bufs[h - 1].kva != 0) {
			d2s_gpu_flush(bufs[h - 1].kva, bufs[h - 1].size);
		}
	}
}

int
D2SGPUSpace::submit(int js, uint64_t head, uint32_t timeout_us, struct d2s_gpu_result *r,
    const uint32_t *bos, uint32_t nbos)
{
	if (!ready) {
		bzero(r, sizeof(*r));
		return D2S_GPU_JOB_INVALID;
	}
	if (timeout_us == 0 || timeout_us > 2000000) {
		timeout_us = 2000000;
	}
	IOLockLock(lock);
	if (d2s_gpu_wc) {
		__asm__ volatile("dsb sy" ::: "memory");
	} else {
		flushHandles(bos, nbos);
	}
	int rc = d2s_gpu_run(&ctx, js, head, timeout_us, r);
	if (!d2s_gpu_wc) {
		flushHandles(bos, nbos);
	}
	IOLockUnlock(lock);
	OSAddAtomic64(1, &g_d2s_perf_submits);
	OSAddAtomic64((SInt64)r->us, &g_d2s_perf_gpu_us);
	d2s_gpu_perf_tick(mach_absolute_time());
	return rc;
}

/* ---- the service ----------------------------------------------------- */

class D2SGPU : public IOService {
	OSDeclareDefaultStructors(D2SGPU);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;

private:
	static void bootTest(void *arg, wait_result_t wr);
};

OSDefineMetaClassAndStructors(D2SGPU, IOService);

bool
D2SGPU::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "D2SGPUUserClient");
	registerService();
	(void)PE_parse_boot_argn("d2sgpu_wc", &d2s_gpu_wc, sizeof(d2s_gpu_wc));
	IOLog("D2S GPU UC: D2SGPU registered (wc=%d)\n", d2s_gpu_wc);

	int test = 1;
	(void)PE_parse_boot_argn("d2sgpu", &test, sizeof(test));
	thread_t th;
	if (test && kernel_thread_start(&D2SGPU::bootTest, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
	return true;
}

static void
uc_write_value_job(uint32_t *j, uint64_t dst, uint32_t value)
{
	bzero(j, 64);
	j[4] = 1u | 2u << 1 | 1u << 16;		/* is64b, Write Value, index 1 */
	j[8] = (uint32_t)dst;
	j[9] = (uint32_t)(dst >> 32);
	j[10] = 6;				/* Immediate 32 */
	j[12] = value;
}

/*
 * Exynos 9825 ACPM CPU + G3D DVFS boost (from d2s_merged.dtb: acpm_ipc 0x15900000 /
 * SRAM 0x02039000+0x30000, initdata 0x7000, fvmap_offset 0xa400, ch 5,
 * cpufreq cal-id 0x0b040002/3/4 -> idx 2/3/4, mali g3d_cmu_cal_id 0x0b04000a -> idx 10).
 * Picks highest firmware fvmap level <= safe cap; APM firmware sets voltage.
 */
static void
d2s_gpu_dvfs_boost(void)
{
	int gpu_en = 1, cpu_en = 1;
	(void)PE_parse_boot_argn("d2sgpu_dvfs", &gpu_en, sizeof(gpu_en));
	(void)PE_parse_boot_argn("d2scpu_dvfs", &cpu_en, sizeof(cpu_en));
	if (!gpu_en && !cpu_en) {
		IOLog("D2S DVFS: disabled by boot-arg\n");
		return;
	}
	const uint32_t SRAM_SZ = 0x30000u, INITDATA = 0x7000u, FVMAP_OFF = 0xa400u, CH = 5u;
	volatile uint8_t *sram = (volatile uint8_t *)ml_io_map(0x02039000ull, SRAM_SZ);
	volatile uint8_t *mbox = (volatile uint8_t *)ml_io_map(0x15900000ull, 0x1000u);
	if (sram == NULL || mbox == NULL) {
		IOLog("D2S DVFS: map failed\n");
		return;
	}
	auto rd32 = [&](uint32_t off) -> uint32_t { return *(volatile const uint32_t *)(sram + off); };
	auto wr32 = [&](uint32_t off, uint32_t v) { *(volatile uint32_t *)(sram + off) = v; };
	auto in_sram = [&](uint32_t off, uint32_t bytes) -> bool {
		return off < SRAM_SZ && bytes <= SRAM_SZ - off && !(off & 3u);
	};

	uint32_t plugins = rd32(INITDATA + 0), nplugins = rd32(INITDATA + 4);
	uint32_t chans = rd32(INITDATA + 8), ap_max = rd32(INITDATA + 24);
	if (ap_max <= CH || ap_max > 32 || !in_sram(chans, 72u * ap_max)) {
		IOLog("D2S DVFS: bad header ap_max=%u chans=%#x\n", ap_max, chans);
		return;
	}
	uint32_t c = chans + 72u * CH, ci = c + 16;
	uint32_t id = rd32(c), type = rd32(c + 12), len = rd32(ci + 36), elem = rd32(ci + 40);
	uint32_t tx_rear = rd32(ci + 0), tx_front = rd32(ci + 4), tx_base = rd32(ci + 8);
	if (id >= 16 || elem < 16 || elem > 64 || (elem & 3u) || len < 1 || len > 64 ||
	    (type != 1 && type != 2) || !in_sram(tx_rear, 4) || !in_sram(tx_front, 4) ||
	    !in_sram(tx_base, elem * len)) {
		IOLog("D2S DVFS: bad ch5 id=%u type=%u len=%u elem=%u\n", id, type, len, elem);
		return;
	}

	uint32_t fvmap = 0;
	if (nplugins > 0 && nplugins <= 32 && in_sram(plugins, 48u * nplugins)) {
		for (uint32_t i = 0; i < nplugins; i++) {
			uint32_t p = plugins + 48u * i;
			uint32_t base = rd32(p + 4) & ~1u;
			uint32_t nm = rd32(p + 44);
			uint8_t att = sram[p + 32], stay = sram[p + 40];
			if (att != 1 || stay != 1 || nm == 0 || nm >= SRAM_SZ - 16) {
				continue;
			}
			bool is_dvfs = false;
			for (uint32_t k = 0; k + 4 <= 32 && nm + k + 4 <= SRAM_SZ && sram[nm + k]; k++) {
				if ((sram[nm + k] | 0x20) == 'd' && (sram[nm + k + 1] | 0x20) == 'v' &&
				    (sram[nm + k + 2] | 0x20) == 'f' && (sram[nm + k + 3] | 0x20) == 's') {
					is_dvfs = true;
					break;
				}
			}
			if (is_dvfs && base < SRAM_SZ && in_sram(base + FVMAP_OFF, 24u * 16u)) {
				fvmap = base + FVMAP_OFF;
				break;
			}
		}
	}
	if (fvmap == 0) {
		IOLog("D2S DVFS: fvmap not found\n");
		return;
	}

	struct dvfs_target {
		const char *label;
		uint32_t idx;
		uint32_t cap_khz;
		bool enabled;
	};
	const struct dvfs_target targets[4] = {
		{ "cl0-A55",  2u, 1950000u, cpu_en != 0 },
		{ "cl1-A75",  3u, 2314000u, cpu_en != 0 },
		{ "cl2-M4",   4u, 2496000u, cpu_en != 0 },
		{ "G3D-GPU", 10u,  702000u, gpu_en != 0 },
	};
	uint32_t seq = 40u;

	for (unsigned t = 0; t < 4; t++) {
		if (!targets[t].enabled) {
			continue;
		}
		uint32_t idx = targets[t].idx;
		if (!in_sram(fvmap + 24u * idx, 24)) {
			continue;
		}
		uint32_t h = fvmap + 24u * idx;
		uint32_t nlv = sram[h + 1];
		uint32_t off = (uint32_t)sram[h + 20] | ((uint32_t)sram[h + 21] << 8);
		if (nlv < 2 || nlv > 48 || !in_sram(fvmap + off, 8u * nlv)) {
			IOLog("D2S DVFS: %s bad fvmap[%u] nlv=%u off=%#x\n", targets[t].label, idx, nlv, off);
			continue;
		}
		uint32_t prev_r = 0, pick = 0, top_r = 0, bot_r = 0;
		bool valid = true;
		for (uint32_t i = 0; i < nlv; i++) {
			uint32_t r = rd32(fvmap + off + 8u * i);
			uint32_t v = rd32(fvmap + off + 8u * i + 4u);
			if (r < 100000 || r > 3500000 || v < 400000 || v > 1300000 || (i && r >= prev_r)) {
				IOLog("D2S DVFS: %s implausible fvmap[%u][%u] r=%u v=%u\n", targets[t].label, idx, i, r, v);
				valid = false;
				break;
			}
			prev_r = r;
			if (i == 0) top_r = r;
			bot_r = r;
			if (pick == 0 && r <= targets[t].cap_khz) {
				pick = r;
			}
		}
		if (!valid || pick == 0) {
			continue;
		}
		if (++seq >= 64u) seq = 1u;
		uint32_t cmd[4] = { (idx & 0xffffu) | (seq << 16), pick, 0u /* FREQ_REQ */, 0u };
		if (type == 2 && len == 1) {
			for (uint32_t i = 0; i < elem / 4; i++) {
				wr32(tx_base + 4u * i, i < 4 ? cmd[i] : 0u);
			}
			__asm__ volatile("dsb sy" ::: "memory");
			*(volatile uint32_t *)(mbox + 0x08u) = (1u << id) << 16;
			IODelay(500);
		} else {
			uint32_t front = rd32(tx_front);
			if (front >= len) continue;
			uint32_t next = (front + 1u) % len;
			if (next == rd32(tx_rear)) continue;
			uint32_t slot = tx_base + elem * front;
			for (uint32_t i = 0; i < elem / 4; i++) {
				wr32(slot + 4u * i, i < 4 ? cmd[i] : 0u);
			}
			__asm__ volatile("dsb sy" ::: "memory");
			wr32(tx_front, next);
			__asm__ volatile("dsb sy" ::: "memory");
			*(volatile uint32_t *)(mbox + 0x08u) = (1u << id) << 16;
			IODelay(500);
		}
		IOLog("D2S DVFS: %s fvmap[%u] nlv=%u top=%u bot=%u -> %u kHz OK\n",
		    targets[t].label, idx, nlv, top_r, bot_r, pick);
		IOSleep(20);
	}
}

/* The user-client path, driven from the kernel once the GPU is up. */
void
D2SGPU::bootTest(__unused void *arg, __unused wait_result_t wr)
{
	for (int i = 0; i < 600 && d2s_gpu_get_info() == NULL; i++) {
		IOSleep(100);
	}
	if (d2s_gpu_get_info() == NULL) {
		IOLog("D2S GPU UC: BOOT TEST skipped, GPU not up after 60 s\n");
		return;
	}
	d2s_gpu_dvfs_boost();
	D2SGPUSpace s;
	uint32_t hjob = 0, hres = 0, hres2 = 0;
	uint64_t gjob = 0, gres = 0, gres2 = 0, sz = 0;
	struct d2s_gpu_result r;
	bool ok = false, reuse = false;
	int rc = -1;
	if (!s.init()) {
		IOLog("D2S GPU UC: BOOT TEST FAIL, no context\n");
	} else if (s.create(GPAGE, 1, &hjob, &gjob, &sz) != kIOReturnSuccess ||
	    s.create(64 * 1024, 1, &hres, &gres, &sz) != kIOReturnSuccess) {
		IOLog("D2S GPU UC: BOOT TEST FAIL, buffer create\n");
	} else {
		IOBufferMemoryDescriptor *jm = (IOBufferMemoryDescriptor *)s.buffer(hjob);
		IOBufferMemoryDescriptor *rm = (IOBufferMemoryDescriptor *)s.buffer(hres);
		uint32_t *job = (uint32_t *)jm->getBytesNoCopy();
		volatile uint32_t *res = (volatile uint32_t *)rm->getBytesNoCopy();
		/* last page of a 16-page buffer: crosses kernel pages if they are 4 KiB */
		uc_write_value_job(job, gres + 60 * 1024, 0xD25B0001u);
		res[60 * 1024 / 4] = 0x33333333u;
		rc = s.submit(0, gjob, 100000, &r);
		ok = rc == D2S_GPU_JOB_DONE && res[60 * 1024 / 4] == 0xD25B0001u;
		IOLog("D2S GPU UC: job rc %d in %u us, result %#x, AS%d, job %#llx res %#llx\n",
		    rc, r.us, res[60 * 1024 / 4], s.as(), gjob, gres);
		jm->release();
		rm->release();
		/* a freed range is found again */
		reuse = s.destroyBuf(hres) == kIOReturnSuccess &&
		    s.create(64 * 1024, 1, &hres2, &gres2, &sz) == kIOReturnSuccess && gres2 == gres;
	}
	int as = s.as();
	s.destroy();
	IOLog("D2S GPU UC: BOOT TEST %s (job %s, VA reuse %s, AS%d released)\n",
	    ok && reuse ? "OK" : "FAIL", ok ? "ok" : "FAIL", reuse ? "ok" : "FAIL", as);
	HakiosMaliStart();
	b2l_audio_probe();
	d2s_wifi_start();
	d2s_bt_start();
}

/* ---- the user client ------------------------------------------------- */

class D2SGPUUserClient : public IOUserClient {
	OSDeclareDefaultStructors(D2SGPUUserClient);

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientDied(void) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
	    IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;

private:
	D2SGPUSpace *space;
	char name[32];
};

OSDefineMetaClassAndStructors(D2SGPUUserClient, IOUserClient);

bool
D2SGPUUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	space = NULL;
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	proc_selfname(name, sizeof(name));
	if (d2s_gpu_get_info() == NULL) {
		IOLog("D2S GPU UC: %s: open refused, GPU not up\n", name);
		return false;
	}
	space = IONew(D2SGPUSpace, 1);
	if (space == NULL || !space->init()) {
		IOLog("D2S GPU UC: %s: open refused, no free address space\n", name);
		if (space != NULL) {
			IODelete(space, D2SGPUSpace, 1);
			space = NULL;
		}
		return false;
	}
	IOLog("D2S GPU UC: %s: open, AS%d\n", name, space->as());
	return true;
}

void
D2SGPUUserClient::free(void)
{
	if (space != NULL) {
		space->destroy();
		IODelete(space, D2SGPUSpace, 1);
		space = NULL;
	}
	IOUserClient::free();
}

IOReturn
D2SGPUUserClient::clientClose(void)
{
	IOLog("D2S GPU UC: %s: close\n", name);
	terminate();
	return kIOReturnSuccess;
}

IOReturn
D2SGPUUserClient::clientDied(void)
{
	return clientClose();
}

/* type = buffer handle; the caller gets a reference */
IOReturn
D2SGPUUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
    IOMemoryDescriptor **memory)
{
	bool is_surf = false;
	IOMemoryDescriptor *md = space != NULL ? space->buffer(type, &is_surf) : NULL;
	if (md == NULL) {
		return kIOReturnBadArgument;
	}
	*options = (d2s_gpu_wc && !is_surf) ? kIOMapPrefault : 0;
	*memory = md;
	return kIOReturnSuccess;
}

IOReturn
D2SGPUUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	if (space == NULL) {
		return kIOReturnNotOpen;
	}
	switch (selector) {
	case 0: {	/* GET_INFO */
		const struct d2s_gpu_info *gi = d2s_gpu_get_info();
		struct d2s_gpu_uinfo u = {};
		if (a->structureOutput == NULL || a->structureOutputSize < sizeof(u) || gi == NULL) {
			return kIOReturnBadArgument;
		}
		u.version = 1;
		u.gpu_id = gi->gpu_id;
		u.mmu_features = gi->mmu_features;
		u.as_present = gi->as_present;
		u.js_present = gi->js_present;
		u.tiler_present = gi->tiler_present;
		u.l2_present = gi->l2_present;
		u.as = (uint32_t)space->as();
		u.shader_present = gi->shader_present;
		bcopy(&u, a->structureOutput, sizeof(u));
		a->structureOutputSize = sizeof(u);
		return kIOReturnSuccess;
	}
	case 1: {	/* BUF_CREATE */
		if (a->scalarInputCount != 2 || a->scalarOutputCount != 3) {
			return kIOReturnBadArgument;
		}
		uint32_t h = 0;
		uint64_t va = 0, size = 0;
		IOReturn ret = space->create(a->scalarInput[0], (uint32_t)a->scalarInput[1], &h, &va, &size);
		a->scalarOutput[0] = h;
		a->scalarOutput[1] = va;
		a->scalarOutput[2] = size;
		return ret;
	}
	case 2:		/* BUF_DESTROY */
		if (a->scalarInputCount != 1) {
			return kIOReturnBadArgument;
		}
		return space->destroyBuf((uint32_t)a->scalarInput[0]);
	case 3: {	/* SUBMIT */
		if (a->scalarInputCount != 3 || a->scalarOutputCount != 6) {
			return kIOReturnBadArgument;
		}
		struct d2s_gpu_result r;
		int rc = space->submit((int)a->scalarInput[0], a->scalarInput[1],
		    (uint32_t)a->scalarInput[2], &r);
		a->scalarOutput[0] = (uint64_t)rc;
		a->scalarOutput[1] = r.us;
		a->scalarOutput[2] = r.js_status;
		a->scalarOutput[3] = r.fault_status;
		a->scalarOutput[4] = r.fault_addr;
		a->scalarOutput[5] = r.reset_ok;
		if (rc != D2S_GPU_JOB_DONE) {
			IOLog("D2S GPU UC: %s: job rc %d js status %#x fault %#x @ %#llx\n",
			    name, rc, r.js_status, r.fault_status, r.fault_addr);
		}
		return kIOReturnSuccess;
	}
	case 4: {	/* LOG */
		char text[160];
		uint32_t n = a->structureInputSize < sizeof(text) - 1 ?
		    a->structureInputSize : (uint32_t)sizeof(text) - 1;
		if (a->structureInput == NULL) {
			return kIOReturnBadArgument;
		}
		bcopy(a->structureInput, text, n);
		text[n] = 0;
		IOLog("D2S GPU UC: %s: %s\n", name, text);
		return kIOReturnSuccess;
	}
	case 5: {	/* GET_PARAM (Linux DRM_PANFROST_PARAM_*) */
		if (a->scalarInputCount != 1 || a->scalarOutputCount != 1) {
			return kIOReturnBadArgument;
		}
		uint64_t val = 0;
		if (!d2s_gpu_get_param((uint32_t)a->scalarInput[0], &val)) {
			return kIOReturnBadArgument;
		}
		a->scalarOutput[0] = val;
		return kIOReturnSuccess;
	}
	case 6: {	/* SUBMIT_BOS: optional uint32_t bo handle array in structureInput */
		if (a->scalarInputCount != 3 || a->scalarOutputCount != 6) {
			return kIOReturnBadArgument;
		}
		const uint32_t *bos = NULL;
		uint32_t nbos = 0;
		if (a->structureInput != NULL && a->structureInputSize >= sizeof(uint32_t)) {
			bos = (const uint32_t *)a->structureInput;
			nbos = a->structureInputSize / (uint32_t)sizeof(uint32_t);
		}
		struct d2s_gpu_result r;
		int rc = space->submit((int)a->scalarInput[0], a->scalarInput[1],
		    (uint32_t)a->scalarInput[2], &r, bos, nbos);
		a->scalarOutput[0] = (uint64_t)rc;
		a->scalarOutput[1] = r.us;
		a->scalarOutput[2] = r.js_status;
		a->scalarOutput[3] = r.fault_status;
		a->scalarOutput[4] = r.fault_addr;
		a->scalarOutput[5] = r.reset_ok;
		if (rc != D2S_GPU_JOB_DONE) {
			IOLog("D2S GPU UC: %s: job rc %d js status %#x fault %#x @ %#llx\n",
			    name, rc, r.js_status, r.fault_status, r.fault_addr);
		}
		return kIOReturnSuccess;
	}
	case 7: {	/* IMPORT_SURFACE: in [surface_id] -> out [handle, gva, size, w, h, bpr, fmt] */
		if (a->scalarInputCount != 1 || a->scalarOutputCount < 7) {
			return kIOReturnBadArgument;
		}
		uint32_t h = 0, w = 0, ht = 0, bpr = 0, fmt = 0;
		uint64_t gva = 0, sz = 0;
		IOReturn ret = space->importSurface((uint32_t)a->scalarInput[0],
		    &h, &gva, &sz, &w, &ht, &bpr, &fmt);
		a->scalarOutput[0] = h;
		a->scalarOutput[1] = gva;
		a->scalarOutput[2] = sz;
		a->scalarOutput[3] = w;
		a->scalarOutput[4] = ht;
		a->scalarOutput[5] = bpr;
		a->scalarOutput[6] = fmt;
		return ret;
	}
	case 8: {	/* SYNC_BUF: in [handle] -> clean/invalidate CPU cache for buffer */
		if (a->scalarInputCount != 1) {
			return kIOReturnBadArgument;
		}
		return space->syncBuf((uint32_t)a->scalarInput[0]);
	}
	default:
		return kIOReturnUnsupported;
	}
}
#endif /* D2S */

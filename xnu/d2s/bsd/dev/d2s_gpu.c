/*
 * Galaxy Note 10+ (d2s, Exynos 9825): Mali-G76 MP12 kernel driver core.
 *
 * GPU step 3a. The pieces Mesa's Panfrost/PanVK need underneath; the
 * user-space interface is iokit/Kernel/arm/D2SGPU.cpp (step 3b):
 *  - bring-up: soft reset, L2/tiler/shader power (the power domain is left
 *    on by S-Boot; the loader's gpu_probe.c logs it)
 *  - GPU memory: wired kernel memory, mapped to the GPU page by page (no
 *    physical contiguity needed), freed again
 *  - GPU virtual memory: per-context Mali LPAE page tables (4 levels,
 *    4 KiB leaves) at any GPU address, in a hardware address space (1-7)
 *    taken when the context is created and given back when it is destroyed
 *  - job chains on a job slot, polled completion, job and MMU fault report,
 *    recovery by soft reset; contexts are bound again after a reset
 *  - a boot self-test through exactly these functions (boot-arg d2sgpu,
 *    default 1; 0 = skip)
 *
 * Register and page-table formats: Linux panfrost (panfrost_regs.h,
 * panfrost_mmu.c, panfrost_job.c) and io-pgtable-arm.c ARM_MALI_LPAE; job
 * descriptors: Mesa genxml v7. Verified in the loader first (shim/d2s,
 * GPU steps 1 and 2).
 *
 * Interrupts are not routed yet: completion is polled, as the touch driver
 * does. The GPU does not snoop CPU caches: descriptors and page tables are
 * cleaned to memory before a job, results invalidated after.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
extern boolean_t pmap_valid_page(ppnum_t pn);
#include <pexpert/pexpert.h>
#include <pexpert/arm64/board_config.h>
#include <libkern/libkern.h>

void d2s_gpu_start(void);

#if defined(D2S)
#include "d2s_gpu.h"

/* Not exported to BSD code by the headers; same approach as a5xelte_touch.c. */
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern ppnum_t pmap_find_phys(pmap_t map, addr64_t va);
extern vm_map_address_t phystokv(uint64_t pa);

#define GPU_PA			0x18500000ull
#define GPU_SIZE		0x5000
#define PMU_PA			0x15862000ull	/* EMBEDDED_G3D_STATUS at +0x104 */

/* GPU control */
#define GPU_ID			0x000
#define MMU_FEATURES		0x014
#define AS_PRESENT		0x018
#define JS_PRESENT		0x01c
#define GPU_IRQ_RAWSTAT		0x020
#define GPU_IRQ_CLEAR		0x024
#define GPU_IRQ_MASK		0x028
#define GPU_COMMAND		0x030
#define GPU_STATUS		0x034
#define GPU_FAULTSTATUS		0x03c
#define SHADER_PRESENT		0x100
#define TILER_PRESENT		0x110
#define L2_PRESENT		0x120
#define SHADER_READY		0x140
#define TILER_READY		0x150
#define L2_READY		0x160
#define SHADER_PWRON		0x180
#define TILER_PWRON		0x190
#define L2_PWRON		0x1a0
#define CMD_SOFT_RESET		0x01
#define CMD_CLEAN_INV_CACHES	0x08
#define IRQ_RESET_COMPLETED	(1u << 8)
#define IRQ_CLEAN_CACHES_DONE	(1u << 17)

/* job manager */
#define JOB_INT_RAWSTAT		0x1000
#define JOB_INT_CLEAR		0x1004
#define JOB_INT_MASK		0x1008
#define JS(n)			(0x1800 + (n) * 0x80)
#define JS_HEAD_LO		0x00
#define JS_HEAD_HI		0x04
#define JS_STATUS		0x24
#define JS_HEAD_NEXT_LO		0x40
#define JS_HEAD_NEXT_HI		0x44
#define JS_AFFINITY_NEXT_LO	0x50
#define JS_AFFINITY_NEXT_HI	0x54
#define JS_CONFIG_NEXT		0x58
#define JS_COMMAND_NEXT		0x60
#define JS_CFG_START_FLUSH_CI	(3u << 8)
#define JS_CFG_END_FLUSH_CI	(3u << 12)
#define JS_CFG_THREAD_PRI(n)	((n) << 16)
#define JS_CMD_START		1
#define JS_CMD_HARD_STOP	3

/* MMU */
#define MMU_INT_RAWSTAT		0x2000
#define MMU_INT_CLEAR		0x2004
#define MMU_INT_MASK		0x2008
#define AS(n)			(0x2400 + (n) * 0x40)
#define AS_TRANSTAB_LO		0x00
#define AS_TRANSTAB_HI		0x04
#define AS_MEMATTR_LO		0x08
#define AS_MEMATTR_HI		0x0c
#define AS_LOCKADDR_LO		0x10
#define AS_LOCKADDR_HI		0x14
#define AS_COMMAND		0x18
#define AS_FAULTSTATUS		0x1c
#define AS_FAULTADDR_LO		0x20
#define AS_FAULTADDR_HI		0x24
#define AS_STATUS		0x28
#define AS_CMD_UPDATE		1
#define AS_CMD_LOCK		2
#define AS_CMD_FLUSH_PT		4
#define AS_CMD_FLUSH_MEM	5
#define AS_ACTIVE		1

/* Mali LPAE (io-pgtable-arm.c ARM_MALI_LPAE) */
#define PTE_TABLE		3ull
#define PTE_LEAF		1ull		/* type "block", also at level 3 */
#define PTE_READ		(1ull << 6)
#define PTE_WRITE		(1ull << 7)
#define PTE_SH_OS		(2ull << 8)
#define PTE_XN			(1ull << 54)
#define PTE_ADDR		0x000ffffffffff000ull
#define TRANSTAB_FLAGS		((1u << 2) | 3u)	/* READ_INNER | ADRMODE_TABLE */
#define TRANSTAB_UNMAPPED	1u
#define MEMATTR			(0x88u | 0x8du << 8 | 0x88u << 16)

#define GPAGE			4096u

static vm_offset_t gpu;			/* MMIO */
static struct d2s_gpu_info info;
static lck_grp_t *gpu_lck_grp;
static lck_mtx_t *gpu_lock;
static bool gpu_ready;
static uint32_t as_used = 1;		/* AS0 is never handed out */
static uint32_t reset_gen;		/* bumped by every reset */

static inline uint32_t gr(uint32_t o) { return *(volatile uint32_t *)(gpu + o); }
static inline void gw(uint32_t o, uint32_t v) { *(volatile uint32_t *)(gpu + o) = v; }

static uint64_t
now_us(void)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

/* Poll (reg & mask) == val for up to us microseconds. */
static bool
gwait(uint32_t reg, uint32_t mask, uint32_t val, uint32_t us)
{
	uint64_t end = now_us() + us;
	do {
		if ((gr(reg) & mask) == val) {
			return true;
		}
	} while (now_us() < end);
	return false;
}

/* ---- GPU memory ------------------------------------------------------ */

/*
 * Write back and invalidate a kernel virtual range (the GPU does not snoop
 * CPU caches). Physically indexed caches: this also covers any other
 * mapping of the same memory, such as a user process's.
 */
void
d2s_gpu_flush(vm_offset_t va, uint32_t len)
{
	flush_dcache64((addr64_t)va, len, FALSE);
}

void
d2s_gpu_flush_phys(uint64_t phys, uint64_t len)
{
	while (len != 0) {
		uint64_t n = PAGE_SIZE - (phys & PAGE_MASK);
		if (n > len) {
			n = len;
		}
		if (pmap_valid_page((ppnum_t)(phys >> PAGE_SHIFT))) {
			flush_dcache64((addr64_t)phystokv(phys), (unsigned)n, FALSE);
		}
		phys += n;
		len -= n;
	}
}

/* Physical address of one byte of wired kernel memory. */
uint64_t
d2s_gpu_kva_to_pa(vm_offset_t va)
{
	return ptoa_64(pmap_find_phys(kernel_pmap, (addr64_t)(va & ~(vm_offset_t)PAGE_MASK))) +
	       (va & PAGE_MASK);
}

/* Zeroed, wired kernel memory, not physically contiguous beyond one kernel
 * page; m->pa is the address of the first byte. */
bool
d2s_gpu_alloc(uint32_t size, struct d2s_gpu_mem *m)
{
	vm_offset_t va = 0;
	bzero(m, sizeof(*m));
	size = (uint32_t)round_page(size ? size : 1);
	if (kmem_alloc(kernel_map, &va, size, KMA_DATA | KMA_ZERO,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	m->va = va;
	m->pa = d2s_gpu_kva_to_pa(va);
	m->size = size;
	d2s_gpu_flush(va, size);
	return true;
}

void
d2s_gpu_free(struct d2s_gpu_mem *m)
{
	if (m->va) {
		kmem_free(kernel_map, m->va, m->size);
	}
	bzero(m, sizeof(*m));
}

static void
sync_pte(const uint64_t *p)
{
	d2s_gpu_flush((vm_offset_t)p, sizeof(*p));
}

/* ---- GPU virtual memory ---------------------------------------------- */

static bool
ctx_live(const struct d2s_gpu_ctx *c)
{
	return c->bound && c->gen == reset_gen;
}

/* Take a free hardware address space (1-7) and an empty level-0 table. */
bool
d2s_gpu_ctx_init(struct d2s_gpu_ctx *c)
{
	bzero(c, sizeof(*c));
	c->as = -1;
	if (!gpu_ready) {
		return false;
	}
	lck_mtx_lock(gpu_lock);
	for (int as = 1; as < 8; as++) {
		if ((info.as_present & (1u << as)) && !(as_used & (1u << as))) {
			as_used |= 1u << as;
			c->as = as;
			break;
		}
	}
	lck_mtx_unlock(gpu_lock);
	if (c->as < 0) {
		return false;
	}
	if (!d2s_gpu_alloc(GPAGE, &c->l0)) {
		lck_mtx_lock(gpu_lock);
		as_used &= ~(1u << c->as);
		lck_mtx_unlock(gpu_lock);
		c->as = -1;
		return false;
	}
	return true;
}

/* Room for one more entry in the context's list of page-table pages. */
static bool
table_list_grow(struct d2s_gpu_ctx *c)
{
	if (c->ntbl < c->captbl) {
		return true;
	}
	uint32_t cap = c->captbl ? c->captbl * 2 : 32;
	struct d2s_gpu_mem *n = kalloc_data(cap * sizeof(*n), Z_WAITOK | Z_ZERO);
	if (n == NULL) {
		return false;
	}
	if (c->tbl) {
		bcopy(c->tbl, n, c->ntbl * sizeof(*n));
		kfree_data(c->tbl, c->captbl * sizeof(*n));
	}
	c->tbl = n;
	c->captbl = cap;
	return true;
}

/*
 * Walk to the level-3 table for va. With alloc, missing tables are created
 * (kmem_alloc may block; gpu_lock is a mutex, so that is allowed).
 */
static uint64_t *
l3_table(struct d2s_gpu_ctx *c, uint64_t va, bool alloc)
{
	uint64_t *t = (uint64_t *)c->l0.va;
	for (int lvl = 0; lvl < 3; lvl++) {
		unsigned idx = (va >> (39 - 9 * lvl)) & 0x1ff;
		uint64_t e = t[idx];
		if ((e & 3) != PTE_TABLE) {
			struct d2s_gpu_mem m;
			if (!alloc || !table_list_grow(c) || !d2s_gpu_alloc(GPAGE, &m)) {
				return NULL;
			}
			c->tbl[c->ntbl++] = m;
			e = m.pa | PTE_TABLE;
			t[idx] = e;
			sync_pte(&t[idx]);
		}
		/* the physical aperture alias of the table: same memory and
		 * cacheability as the kmem mapping kept in c->tbl for freeing */
		t = (uint64_t *)phystokv(e & PTE_ADDR);
	}
	return t;
}

/* MMU operation on a locked region (panfrost mmu_hw_do_operation). */
static bool
as_op(int as, uint64_t va, uint64_t size, uint32_t op)
{
	if (!gwait(AS(as) + AS_STATUS, AS_ACTIVE, 0, 100000)) {
		return false;
	}
	if (size) {
		/* panfrost lock_region: naturally aligned power of two, encoded
		 * as log2(size) - 1, at least AS_LOCK_REGION_MIN_SIZE (32 KiB) */
		uint64_t diff = va ^ (va + size - 1);
		int width = diff ? 64 - __builtin_clzll(diff) : 0;	/* fls64 */
		if (width < 15) {
			width = 15;
		}
		width -= 1;
		uint64_t region = (va & ~((1ull << width) - 1)) | (uint64_t)width;
		gw(AS(as) + AS_LOCKADDR_LO, (uint32_t)region);
		gw(AS(as) + AS_LOCKADDR_HI, (uint32_t)(region >> 32));
		gw(AS(as) + AS_COMMAND, AS_CMD_LOCK);
		if (!gwait(AS(as) + AS_STATUS, AS_ACTIVE, 0, 100000)) {
			return false;
		}
	}
	gw(AS(as) + AS_COMMAND, op);
	return gwait(AS(as) + AS_STATUS, AS_ACTIVE, 0, 100000);
}

static uint64_t
pte_attr(uint32_t flags)
{
	uint64_t attr = PTE_LEAF | PTE_READ | PTE_SH_OS;
	if (flags & D2S_GPU_MAP_WRITE) {
		attr |= PTE_WRITE;
	}
	if (!(flags & D2S_GPU_MAP_EXEC)) {
		attr |= PTE_XN;
	}
	return attr;
}

/*
 * Map npages 4 KiB GPU pages from va; page i goes to pa(arg, i). One TLB
 * flush for the whole range. On failure the pages mapped so far stay
 * mapped; the caller unmaps the range.
 */
static bool
map_pages(struct d2s_gpu_ctx *c, uint64_t va, uint32_t npages, uint32_t flags,
    uint64_t (*pa)(const void *arg, uint32_t i), const void *arg)
{
	uint64_t attr = pte_attr(flags);
	if (va & (GPAGE - 1)) {
		return false;
	}
	lck_mtx_lock(gpu_lock);
	bool ok = true;
	for (uint32_t i = 0; i < npages && ok; i++) {
		uint64_t *t = l3_table(c, va + (uint64_t)i * GPAGE, true);
		uint64_t p = pa(arg, i);
		if (!t || (p & (GPAGE - 1))) {
			ok = false;
			break;
		}
		unsigned idx = ((va + (uint64_t)i * GPAGE) >> 12) & 0x1ff;
		t[idx] = p | attr;
		sync_pte(&t[idx]);
	}
	if (ctx_live(c)) {
		ok = as_op(c->as, va, (uint64_t)npages * GPAGE, AS_CMD_FLUSH_PT) && ok;
	}
	lck_mtx_unlock(gpu_lock);
	return ok;
}

static uint64_t
pa_linear(const void *arg, uint32_t i)
{
	return *(const uint64_t *)arg + (uint64_t)i * GPAGE;
}

static uint64_t
pa_kva(const void *arg, uint32_t i)
{
	return d2s_gpu_kva_to_pa(*(const vm_offset_t *)arg + (vm_offset_t)i * GPAGE);
}

static uint64_t
pa_array(const void *arg, uint32_t i)
{
	return ((const uint64_t *)arg)[i];
}

/* Map [va, va+size) to physically contiguous [pa, pa+size). */
bool
d2s_gpu_map(struct d2s_gpu_ctx *c, uint64_t va, uint64_t pa, uint64_t size, uint32_t flags)
{
	if ((pa | size) & (GPAGE - 1)) {
		return false;
	}
	return map_pages(c, va, (uint32_t)(size / GPAGE), flags, pa_linear, &pa);
}

/* Map [va, va+size) to wired kernel memory at kva (any physical layout). */
bool
d2s_gpu_map_kva(struct d2s_gpu_ctx *c, uint64_t va, vm_offset_t kva, uint64_t size, uint32_t flags)
{
	if ((kva | size) & (GPAGE - 1)) {
		return false;
	}
	return map_pages(c, va, (uint32_t)(size / GPAGE), flags, pa_kva, &kva);
}

/* Map npages pages from va to the physical pages listed in pas. */
bool
d2s_gpu_map_pages(struct d2s_gpu_ctx *c, uint64_t va, const uint64_t *pas, uint32_t npages,
    uint32_t flags)
{
	return map_pages(c, va, npages, flags, pa_array, pas);
}

/* Remove [va, va+size); page tables stay allocated until the context dies. */
void
d2s_gpu_unmap(struct d2s_gpu_ctx *c, uint64_t va, uint64_t size)
{
	lck_mtx_lock(gpu_lock);
	for (uint64_t off = 0; off < size; off += GPAGE) {
		uint64_t *t = l3_table(c, va + off, false);
		if (t) {
			unsigned idx = ((va + off) >> 12) & 0x1ff;
			t[idx] = 0;
			sync_pte(&t[idx]);
		}
	}
	if (ctx_live(c)) {
		(void)as_op(c->as, va, size, AS_CMD_FLUSH_PT);
	}
	lck_mtx_unlock(gpu_lock);
}

/* Load the context's tables into its hardware address space; gpu_lock held. */
static bool
bind_locked(struct d2s_gpu_ctx *c)
{
	uint64_t tt = c->l0.pa | TRANSTAB_FLAGS;
	bool ok = as_op(c->as, 0, 0, AS_CMD_FLUSH_MEM);
	gw(AS(c->as) + AS_TRANSTAB_LO, (uint32_t)tt);
	gw(AS(c->as) + AS_TRANSTAB_HI, (uint32_t)(tt >> 32));
	gw(AS(c->as) + AS_MEMATTR_LO, MEMATTR);
	gw(AS(c->as) + AS_MEMATTR_HI, 0);
	ok = ok && as_op(c->as, 0, 0, AS_CMD_UPDATE);
	c->bound = ok;
	c->gen = reset_gen;
	return ok;
}

bool
d2s_gpu_ctx_bind(struct d2s_gpu_ctx *c)
{
	lck_mtx_lock(gpu_lock);
	bool ok = bind_locked(c);
	lck_mtx_unlock(gpu_lock);
	return ok;
}

/* Unload the address space, give it back and free every page table. */
void
d2s_gpu_ctx_destroy(struct d2s_gpu_ctx *c)
{
	if (c->as < 0) {
		return;
	}
	lck_mtx_lock(gpu_lock);
	(void)as_op(c->as, 0, 0, AS_CMD_FLUSH_MEM);
	gw(AS(c->as) + AS_TRANSTAB_LO, TRANSTAB_UNMAPPED);
	gw(AS(c->as) + AS_TRANSTAB_HI, 0);
	(void)as_op(c->as, 0, 0, AS_CMD_UPDATE);
	as_used &= ~(1u << c->as);
	lck_mtx_unlock(gpu_lock);
	for (uint32_t i = 0; i < c->ntbl; i++) {
		d2s_gpu_free(&c->tbl[i]);
	}
	if (c->tbl) {
		kfree_data(c->tbl, c->captbl * sizeof(*c->tbl));
	}
	d2s_gpu_free(&c->l0);
	bzero(c, sizeof(*c));
	c->as = -1;
}

/* ---- bring-up and recovery ------------------------------------------- */

static bool
power_cores(void)
{
	gw(L2_PWRON, info.l2_present);
	gw(L2_PWRON + 4, 0);
	if (!gwait(L2_READY, info.l2_present, info.l2_present, 20000)) {
		return false;
	}
	gw(TILER_PWRON, info.tiler_present);
	gw(TILER_PWRON + 4, 0);
	gw(SHADER_PWRON, (uint32_t)info.shader_present);
	gw(SHADER_PWRON + 4, (uint32_t)(info.shader_present >> 32));
	return gwait(TILER_READY, info.tiler_present, info.tiler_present, 20000) &&
	       gwait(SHADER_READY, (uint32_t)info.shader_present,
	    (uint32_t)info.shader_present, 20000);
}

/* Soft reset, then cores back on; address spaces must be bound again. */
static bool
gpu_reset(void)
{
	gw(GPU_IRQ_MASK, 0);
	gw(JOB_INT_MASK, 0);
	gw(MMU_INT_MASK, 0);
	gw(GPU_IRQ_CLEAR, 0xffffffffu);
	reset_gen++;		/* every context must be bound again */
	gw(GPU_COMMAND, CMD_SOFT_RESET);
	if (!gwait(GPU_IRQ_RAWSTAT, IRQ_RESET_COMPLETED, IRQ_RESET_COMPLETED, 100000)) {
		return false;
	}
	gw(GPU_IRQ_CLEAR, 0xffffffffu);
	gw(JOB_INT_CLEAR, 0xffffffffu);
	gw(MMU_INT_CLEAR, 0xffffffffu);
	return power_cores();
}

/* ---- jobs ------------------------------------------------------------ */

/*
 * Run a job chain starting at GPU address head on slot js in the context's
 * address space and wait up to timeout_us. Returns D2S_GPU_JOB_*; r gets
 * the status registers. The context is bound first if it is not (new, or
 * a reset since). A fault or timeout resets the GPU.
 */
int
d2s_gpu_run(struct d2s_gpu_ctx *c, int js, uint64_t head, uint32_t timeout_us,
    struct d2s_gpu_result *r)
{
	bzero(r, sizeof(*r));
	if (!gpu_ready || c->as < 0 || js < 0 || js > 2 || !(info.js_present & (1u << js))) {
		return D2S_GPU_JOB_INVALID;
	}
	lck_mtx_lock(gpu_lock);
	if (!ctx_live(c) && !bind_locked(c)) {
		lck_mtx_unlock(gpu_lock);
		return D2S_GPU_JOB_INVALID;
	}
	uint32_t done = 1u << js, err = 1u << (js + 16);
	gw(JOB_INT_CLEAR, done | err);
	gw(MMU_INT_CLEAR, 1u << c->as | 1u << (c->as + 16));
	gw(JS(js) + JS_HEAD_NEXT_LO, (uint32_t)head);
	gw(JS(js) + JS_HEAD_NEXT_HI, (uint32_t)(head >> 32));
	gw(JS(js) + JS_AFFINITY_NEXT_LO, (uint32_t)info.shader_present);
	gw(JS(js) + JS_AFFINITY_NEXT_HI, (uint32_t)(info.shader_present >> 32));
	gw(JS(js) + JS_CONFIG_NEXT, (uint32_t)c->as | JS_CFG_THREAD_PRI(8) |
	    JS_CFG_START_FLUSH_CI | JS_CFG_END_FLUSH_CI);
	uint64_t t0 = now_us();
	gw(JS(js) + JS_COMMAND_NEXT, JS_CMD_START);

	int rc = D2S_GPU_JOB_TIMEOUT;
	uint32_t raw = 0, mmu = 0;
	do {
		raw = gr(JOB_INT_RAWSTAT);
		mmu = gr(MMU_INT_RAWSTAT);
		if (mmu & (1u << c->as | 1u << (c->as + 16))) {
			rc = D2S_GPU_JOB_MMU_FAULT;
			break;
		}
		if (raw & err) {
			rc = D2S_GPU_JOB_ERROR;
			break;
		}
		if (raw & done) {
			rc = D2S_GPU_JOB_DONE;
			break;
		}
	} while (now_us() - t0 < timeout_us);
	r->us = (uint32_t)(now_us() - t0);
	r->job_rawstat = raw;
	r->js_status = gr(JS(js) + JS_STATUS);
	r->js_head = (uint64_t)gr(JS(js) + JS_HEAD_HI) << 32 | gr(JS(js) + JS_HEAD_LO);
	r->mmu_rawstat = mmu;
	r->fault_status = gr(AS(c->as) + AS_FAULTSTATUS);
	r->fault_addr = (uint64_t)gr(AS(c->as) + AS_FAULTADDR_HI) << 32 | gr(AS(c->as) + AS_FAULTADDR_LO);
	gw(JOB_INT_CLEAR, done | err);
	if (rc != D2S_GPU_JOB_DONE) {
		gw(JS(js) + JS_COMMAND_NEXT, 0);
		gw(JS(js) + 0x20 /* JS_COMMAND */, JS_CMD_HARD_STOP);
		r->reset_ok = gpu_reset();
	}
	lck_mtx_unlock(gpu_lock);
	return rc;
}

const struct d2s_gpu_info *
d2s_gpu_get_info(void)
{
	return gpu_ready ? &info : NULL;
}

/*
 * Linux DRM_PANFROST_PARAM_* (0..40) read-only feature registers for Mesa Panfrost.
 * Register table & THREAD_TLS_ALLOC fallback adapted from ios-b1lte (BSD-2-Clause)
 * and Linux panfrost_drv.c.
 */
bool
d2s_gpu_get_param(uint32_t which, uint64_t *value)
{
	static const uint16_t simple[] = {
		[5] = 0x0e0,	/* STACK_PRESENT (0 on Bifrost) */
		[6] = 0x018,	/* AS_PRESENT */
		[7] = 0x01c,	/* JS_PRESENT */
		[8] = 0x004,	/* L2_FEATURES */
		[9] = 0x008,	/* CORE_FEATURES */
		[10] = 0x00c,	/* TILER_FEATURES */
		[11] = 0x010,	/* MEM_FEATURES */
		[12] = 0x014,	/* MMU_FEATURES */
		[13] = 0x0ac,	/* THREAD_FEATURES */
		[14] = 0x0a0,	/* MAX_THREADS */
		[15] = 0x0a4,	/* THREAD_MAX_WORKGROUP_SZ */
		[16] = 0x0a8,	/* THREAD_MAX_BARRIER_SZ */
		[17] = 0x300,	/* COHERENCY_FEATURES */
		[18] = 0x0b0,	/* TEXTURE_FEATURES0 */
		[19] = 0x0b4,	/* TEXTURE_FEATURES1 */
		[20] = 0x0b8,	/* TEXTURE_FEATURES2 */
		[21] = 0x0bc,	/* TEXTURE_FEATURES3 */
	};

	if (!gpu_ready || value == NULL) {
		return false;
	}
	switch (which) {
	case 0: /* GPU_PROD_ID */
		*value = info.gpu_id >> 16;
		return true;
	case 1: /* GPU_REVISION */
		*value = info.gpu_id & 0xffffu;
		return true;
	case 2: /* SHADER_PRESENT */
		*value = info.shader_present;
		return true;
	case 3: /* TILER_PRESENT */
		*value = (uint64_t)gr(TILER_PRESENT + 4) << 32 | gr(TILER_PRESENT);
		return true;
	case 4: /* L2_PRESENT */
		*value = (uint64_t)gr(L2_PRESENT + 4) << 32 | gr(L2_PRESENT);
		return true;
	case 38: /* NR_CORE_GROUPS */
		*value = __builtin_popcount(info.l2_present) ? (uint64_t)__builtin_popcount(info.l2_present) : 1;
		return true;
	case 39: { /* THREAD_TLS_ALLOC (0x310), never less than THREAD_MAX_THREADS */
		uint32_t tls = gr(0x310);
		uint32_t max_t = gr(0x0a0);
		*value = tls >= max_t ? tls : max_t;
		return true;
	}
	case 40: /* AFBC_FEATURES (0 = AFBC supported on arch >= 5) */
		*value = 0;
		return true;
	case 0x7900: /* kMaliParamWrittenHandles */
	case 0x7901: /* kMaliParamSampledHandles */
		*value = 1;
		return true;
	default:
		if (which >= 22 && which <= 37) { /* JS_FEATURES0..15 */
			*value = gr(0x0c0 + (which - 22) * 4);
			return true;
		}
		if (which < sizeof(simple) / sizeof(simple[0]) && simple[which] != 0) {
			*value = gr(simple[which]);
			return true;
		}
		return false;
	}
}

/* ---- boot self-test -------------------------------------------------- */

/* genxml v7 Write Value Job: header 32 bytes + payload; 64 bytes each here */
static void
write_value_job(uint32_t *j, uint16_t index, uint16_t dep, uint64_t next,
    uint64_t dst, uint32_t value)
{
	bzero(j, 64);
	j[4] = 1u | 2u << 1 | (uint32_t)index << 16;	/* is64b, type 2 */
	j[5] = dep;
	j[6] = (uint32_t)next;
	j[7] = (uint32_t)(next >> 32);
	j[8] = (uint32_t)dst;
	j[9] = (uint32_t)(dst >> 32);
	j[10] = 6;					/* Immediate 32 */
	j[12] = value;
}

static void
log_result(const char *what, int rc, const struct d2s_gpu_result *r)
{
	printf("D2S GPU: %s rc %d in %u us: job raw %#x js status %#x head %#llx "
	    "mmu raw %#x fault %#x (type %#x access %u) @ %#llx%s\n", what, rc, r->us,
	    r->job_rawstat, r->js_status, r->js_head, r->mmu_rawstat, r->fault_status,
	    r->fault_status & 0xff, (r->fault_status >> 8) & 3, r->fault_addr,
	    rc == D2S_GPU_JOB_DONE || rc == D2S_GPU_JOB_INVALID ? "" :
	    (r->reset_ok ? ", GPU reset OK" : ", GPU RESET FAILED"));
}

static void
self_test(void)
{
	struct d2s_gpu_ctx c;
	struct d2s_gpu_mem buf;
	struct d2s_gpu_result r;
	const uint64_t gva = 0x0000004000000000ull;	/* not identity: real 4-level walk */

	if (!d2s_gpu_ctx_init(&c)) {
		printf("D2S GPU: self-test: no context\n");
		return;
	}
	if (!d2s_gpu_alloc(3 * GPAGE, &buf)) {
		printf("D2S GPU: self-test: no memory\n");
		d2s_gpu_ctx_destroy(&c);
		return;
	}
	/* page 0: jobs, pages 2-3: results; gva + 1 page stays unmapped for the
	 * fault test. Job pages must be writable: the GPU writes the job status
	 * back into the header (boot 1 faulted there: 0xc8, write access). */
	if (!d2s_gpu_map_kva(&c, gva, buf.va, GPAGE, D2S_GPU_MAP_WRITE) ||
	    !d2s_gpu_map_kva(&c, gva + 2 * GPAGE, buf.va + GPAGE, 2 * GPAGE, D2S_GPU_MAP_WRITE)) {
		printf("D2S GPU: self-test: map failed\n");
		d2s_gpu_ctx_destroy(&c);
		d2s_gpu_free(&buf);
		return;
	}
	printf("D2S GPU: self-test context: AS%d\n", c.as);
	uint32_t *jobs = (uint32_t *)buf.va;
	volatile uint32_t *res = (volatile uint32_t *)(buf.va + GPAGE);
	uint64_t res_gva = gva + 2 * GPAGE;

	/* 1. chain of two jobs: job 2 depends on job 1 and is reached by Next */
	write_value_job(&jobs[0], 1, 0, gva + 64, res_gva + 0x00, 0xD25A0001u);
	write_value_job(&jobs[16], 2, 1, 0, res_gva + GPAGE + 0x40, 0xD25A0002u);
	res[0] = 0x11111111u;
	res[(GPAGE + 0x40) / 4] = 0x22222222u;
	d2s_gpu_flush(buf.va, 3 * GPAGE);
	int rc = d2s_gpu_run(&c, 0, gva, 100000, &r);
	d2s_gpu_flush(buf.va, 3 * GPAGE);
	log_result("chain", rc, &r);
	printf("D2S GPU: chain results %#x %#x, job exception %#x %#x\n",
	    res[0], res[(GPAGE + 0x40) / 4], jobs[0], jobs[16]);
	bool chain_ok = rc == D2S_GPU_JOB_DONE && res[0] == 0xD25A0001u &&
	    res[(GPAGE + 0x40) / 4] == 0xD25A0002u;

	/* 2. a write to an unmapped page must fault, and the GPU recover */
	write_value_job(&jobs[0], 1, 0, 0, gva + GPAGE, 0xBAD);
	d2s_gpu_flush(buf.va, GPAGE);
	rc = d2s_gpu_run(&c, 0, gva, 100000, &r);
	log_result("fault test", rc, &r);
	bool fault_ok = rc == D2S_GPU_JOB_MMU_FAULT && r.reset_ok &&
	    (r.fault_addr & ~0xfffull) == gva + GPAGE;

	/* 3. after the reset: d2s_gpu_run binds the context again by itself */
	write_value_job(&jobs[0], 1, 0, 0, res_gva + 0x80, 0xD25A0003u);
	d2s_gpu_flush(buf.va, 3 * GPAGE);
	rc = d2s_gpu_run(&c, 0, gva, 100000, &r);
	d2s_gpu_flush(buf.va, 3 * GPAGE);
	log_result("after reset", rc, &r);
	bool again_ok = rc == D2S_GPU_JOB_DONE && res[0x80 / 4] == 0xD25A0003u;

	d2s_gpu_ctx_destroy(&c);
	d2s_gpu_free(&buf);
	printf("D2S GPU: SELF-TEST chain %s, fault %s, after-reset %s\n",
	    chain_ok ? "OK" : "FAIL", fault_ok ? "OK" : "FAIL", again_ok ? "OK" : "FAIL");
}

void
d2s_gpu_start(void)
{
	int test = 1;
	(void)PE_parse_boot_argn("d2sgpu", &test, sizeof(test));

	vm_offset_t pmu = ml_io_map(PMU_PA, 0x1000);
	if (!pmu || !(*(volatile uint32_t *)(pmu + 0x104) & 1)) {
		printf("D2S GPU: power domain off, not touching the GPU\n");
		return;
	}
	gpu = ml_io_map(GPU_PA, GPU_SIZE);
	if (!gpu) {
		printf("D2S GPU: MMIO map failed\n");
		return;
	}
	gpu_lck_grp = lck_grp_alloc_init("d2s_gpu", LCK_GRP_ATTR_NULL);
	gpu_lock = lck_mtx_alloc_init(gpu_lck_grp, LCK_ATTR_NULL);

	info.gpu_id = gr(GPU_ID);
	info.mmu_features = gr(MMU_FEATURES);
	info.as_present = gr(AS_PRESENT);
	info.js_present = gr(JS_PRESENT);
	info.shader_present = (uint64_t)gr(SHADER_PRESENT + 4) << 32 | gr(SHADER_PRESENT);
	info.tiler_present = gr(TILER_PRESENT);
	info.l2_present = gr(L2_PRESENT);
	printf("D2S GPU: id %#x (product %#x r%up%u) shaders %#llx l2 %#x tiler %#x js %#x as %#x mmu %#x\n",
	    info.gpu_id, info.gpu_id >> 16, (info.gpu_id >> 12) & 0xf, (info.gpu_id >> 4) & 0xff,
	    info.shader_present, info.l2_present, info.tiler_present, info.js_present,
	    info.as_present, info.mmu_features);
	if ((info.gpu_id >> 16) != 0x7211) {
		printf("D2S GPU: not a Mali-G76, stopping\n");
		return;
	}

	if (!gpu_reset()) {
		printf("D2S GPU: reset/power-up failed (gpu status %#x, l2 %#x shader %#x)\n",
		    gr(GPU_STATUS), gr(L2_READY), gr(SHADER_READY));
		return;
	}
	gpu_ready = true;
	printf("D2S GPU: ready (kernel page %u bytes)\n", (unsigned)PAGE_SIZE);
	if (test) {
		self_test();
	}
}
#else
void
d2s_gpu_start(void)
{
}
#endif /* D2S */

/*
 * Galaxy Note 10+ (d2s): HakiosMali kernel core bridge over d2s_gpu.c.
 * Provides the hakios_mali_* API expected by B2LMaliService.cpp (HakiosMali
 * IOKit service) plus the kern.hakios.say sysctl used by Scion/Mesa Metal.
 * SPDX-License-Identifier: APSL-2.0
 */
#include <pexpert/arm64/board_config.h>

#if defined(D2S)

#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/proc.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <stdarg.h>
#include <string.h>

#include "d2s_gpu.h"
#include "hakios.mali_va.h"

/* ---- kern.hakios.say sysctl & hakios_keep -------------------------------- */

SYSCTL_NODE(_kern, OID_AUTO, hakios, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "D2S: HakiOS/B2L drivers");

static int
d2s_hakios_say_sysctl(struct sysctl_oid *oidp __unused, void *arg1 __unused,
    int arg2 __unused, struct sysctl_req *req)
{
	char line[320];
	size_t n;

	if (req->newptr == USER_ADDR_NULL) {
		return 0;
	}
	n = req->newlen;
	if (n >= sizeof(line)) {
		n = sizeof(line) - 1;
	}
	int err = SYSCTL_IN(req, line, n);
	if (err != 0) {
		return err;
	}
	line[n] = '\0';
	while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
		line[--n] = '\0';
	}
	if (n > 0) {
		printf("HAKIOS: %s\n", line);
	}
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, say,
    CTLTYPE_STRING | CTLFLAG_WR | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
    NULL, 0, d2s_hakios_say_sysctl, "A", "log a line from userland");

void hakios_keep(const char *format, ...) __printflike(1, 2);
void
hakios_keep(const char *format, ...)
{
	char buf[256];
	va_list ap;

	va_start(ap, format);
	vsnprintf(buf, sizeof(buf), format, ap);
	va_end(ap);
	printf("%s\n", buf);
}

/* ---- Mali hardware bridge over d2s_gpu.c --------------------------------- */

#define D2S_MALI_QSIZE 128u

struct d2s_mali_job {
	uint64_t seq;
	uint64_t chain;
	bool     fragment;
};

static LCK_GRP_DECLARE(d2s_hm_lck_grp, "d2s_hakios_mali");
static LCK_MTX_DECLARE(d2s_hm_va_lock, &d2s_hm_lck_grp);
static LCK_MTX_DECLARE(d2s_hm_q_lock, &d2s_hm_lck_grp);

static bool g_hm_inited;
static struct d2s_gpu_ctx g_hm_ctx;
static struct mali_va g_hm_va;

static struct d2s_mali_job g_hm_q[D2S_MALI_QSIZE];
static uint32_t g_hm_q_head, g_hm_q_tail;
static uint64_t g_hm_next_seq = 1;
static uint64_t g_hm_done_seq = 0;

extern uint32_t gMaliFailed;
extern void hakios_mali_scan(uint64_t seq, uint64_t address);

static void
d2s_hm_worker(__unused void *arg, __unused wait_result_t wr)
{
	static uint32_t fault_logs;

	for (;;) {
		struct d2s_mali_job job;

		lck_mtx_lock(&d2s_hm_q_lock);
		while (g_hm_q_head == g_hm_q_tail) {
			(void)lck_mtx_sleep(&d2s_hm_q_lock, LCK_SLEEP_DEFAULT,
			    (event_t)&g_hm_q_tail, THREAD_UNINT);
		}
		job = g_hm_q[g_hm_q_head % D2S_MALI_QSIZE];
		g_hm_q_head++;
		lck_mtx_unlock(&d2s_hm_q_lock);

		struct d2s_gpu_result res;
		int rc = d2s_gpu_run(&g_hm_ctx, job.fragment ? 0 : 1, job.chain, 500000, &res);
		if (rc != D2S_GPU_JOB_DONE) {
			gMaliFailed++;
			if (fault_logs++ < 32) {
				printf("HakiosMali: job #%llu (%s) chain=%#llx rc=%d js=%#x fault=%#x addr=%#llx us=%u\n",
				    job.seq, job.fragment ? "frag" : "vtx", job.chain, rc,
				    res.js_status, res.fault_status, res.fault_addr, res.us);
				if (rc == D2S_GPU_JOB_MMU_FAULT && res.fault_addr != 0) {
					hakios_mali_scan(job.seq, res.fault_addr);
				}
			}
		}

		lck_mtx_lock(&d2s_hm_q_lock);
		g_hm_done_seq = job.seq;
		thread_wakeup((event_t)&g_hm_done_seq);
		lck_mtx_unlock(&d2s_hm_q_lock);
	}
}

bool
hakios_mali_bridge_init(void)
{
	if (g_hm_inited) {
		return true;
	}
	if (d2s_gpu_get_info() == NULL) {
		return false;
	}
	lck_mtx_lock(&d2s_hm_va_lock);
	if (!g_hm_inited) {
		bzero(&g_hm_va, sizeof(g_hm_va));
		if (!d2s_gpu_ctx_init(&g_hm_ctx)) {
			lck_mtx_unlock(&d2s_hm_va_lock);
			printf("HakiosMali: d2s_gpu_ctx_init failed\n");
			return false;
		}
		thread_t th = THREAD_NULL;
		if (kernel_thread_start(d2s_hm_worker, NULL, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		}
		g_hm_inited = true;
		printf("HakiosMali: bridge ready on D2S Mali AS%d\n", g_hm_ctx.as);
	}
	lck_mtx_unlock(&d2s_hm_va_lock);
	return true;
}

bool
hakios_mali_ready(void)
{
	return g_hm_inited && d2s_gpu_get_info() != NULL;
}

bool
hakios_mali_parameter(uint32_t which, uint64_t *value)
{
	if (!hakios_mali_ready()) {
		return false;
	}
	return d2s_gpu_get_param(which, value);
}

uint64_t
hakios_mali_address(uint64_t size, bool executable)
{
	uint64_t addr;

	if (!hakios_mali_ready() || size == 0) {
		return 0;
	}
	lck_mtx_lock(&d2s_hm_va_lock);
	addr = mali_va_alloc(&g_hm_va, size, executable);
	lck_mtx_unlock(&d2s_hm_va_lock);
	return addr;
}

bool
hakios_mali_map(uint64_t gpu, uint64_t phys)
{
	if (!hakios_mali_ready()) {
		return false;
	}
	return d2s_gpu_map(&g_hm_ctx, gpu, phys, 4096, D2S_GPU_MAP_WRITE | D2S_GPU_MAP_EXEC);
}

bool
hakios_mali_map_pages(uint64_t gpu, const uint64_t *pas, uint32_t npages)
{
	if (!hakios_mali_ready() || npages == 0) {
		return false;
	}
	return d2s_gpu_map_pages(&g_hm_ctx, gpu, pas, npages, D2S_GPU_MAP_WRITE | D2S_GPU_MAP_EXEC);
}

bool
hakios_mali_map_pages_ro(uint64_t gpu, const uint64_t *pas, uint32_t npages)
{
	if (!hakios_mali_ready() || npages == 0) {
		return false;
	}
	return d2s_gpu_map_pages(&g_hm_ctx, gpu, pas, npages, 0);
}

void
hakios_mali_flush_phys(uint64_t phys, uint64_t length)
{
	d2s_gpu_flush_phys(phys, length);
}

void
hakios_mali_mapped(void)
{
	/* d2s_gpu_map already syncs PTEs and flushes the AS TLB */
}

void
hakios_mali_unmap(uint64_t gpu, uint64_t size)
{
	if (!hakios_mali_ready() || gpu == 0 || size == 0) {
		return;
	}
	d2s_gpu_unmap(&g_hm_ctx, gpu, size);
	lck_mtx_lock(&d2s_hm_va_lock);
	(void)mali_va_free(&g_hm_va, gpu, size);
	lck_mtx_unlock(&d2s_hm_va_lock);
}

void
hakios_mali_tag(uint64_t address __unused, uint32_t kind __unused, uint32_t width __unused,
    uint32_t height __unused, uint32_t row_bytes __unused, uint32_t format __unused,
    uint32_t offset __unused)
{
}

uint64_t
hakios_mali_enqueue(uint64_t chain, bool fragment)
{
	if (!hakios_mali_ready() || chain == 0) {
		return 0;
	}
	lck_mtx_lock(&d2s_hm_q_lock);
	while (g_hm_q_tail - g_hm_q_head >= D2S_MALI_QSIZE) {
		uint64_t wait_for = g_hm_done_seq + 1;
		(void)wait_for;
		(void)lck_mtx_sleep(&d2s_hm_q_lock, LCK_SLEEP_DEFAULT,
		    (event_t)&g_hm_done_seq, THREAD_UNINT);
	}
	uint64_t seq = g_hm_next_seq++;
	g_hm_q[g_hm_q_tail % D2S_MALI_QSIZE] = (struct d2s_mali_job){
		.seq = seq,
		.chain = chain,
		.fragment = fragment,
	};
	g_hm_q_tail++;
	thread_wakeup((event_t)&g_hm_q_tail);
	lck_mtx_unlock(&d2s_hm_q_lock);
	return seq;
}

bool
hakios_mali_wait(uint64_t seq, uint64_t timeout_ns)
{
	if (seq == 0) {
		return true;
	}
	lck_mtx_lock(&d2s_hm_q_lock);
	if (g_hm_done_seq >= seq) {
		lck_mtx_unlock(&d2s_hm_q_lock);
		return true;
	}
	if (timeout_ns == 0) {
		lck_mtx_unlock(&d2s_hm_q_lock);
		return false;
	}
	uint64_t deadline = 0;
	clock_interval_to_deadline((uint32_t)(timeout_ns > 10000000000ull ? 10000000u : (timeout_ns + 999) / 1000),
	    NSEC_PER_USEC, &deadline);
	while (g_hm_done_seq < seq) {
		wait_result_t wr = lck_mtx_sleep_deadline(&d2s_hm_q_lock, LCK_SLEEP_DEFAULT,
		    (event_t)&g_hm_done_seq, THREAD_UNINT, deadline);
		if (wr == THREAD_TIMED_OUT) {
			break;
		}
	}
	bool ok = g_hm_done_seq >= seq;
	lck_mtx_unlock(&d2s_hm_q_lock);
	return ok;
}

uint32_t
hakios_mali_submit(uint64_t chain, bool fragment)
{
	uint64_t seq = hakios_mali_enqueue(chain, fragment);
	if (seq == 0) {
		return 0;
	}
	return hakios_mali_wait(seq, 2000000000ull) ? 1 : 0;
}

#endif /* D2S */

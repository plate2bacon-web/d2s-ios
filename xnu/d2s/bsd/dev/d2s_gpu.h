/*
 * Galaxy Note 10+ (d2s) Mali-G76 kernel driver core (bsd/dev/d2s_gpu.c).
 * Used by the boot self-test and by the user client
 * (iokit/Kernel/arm/D2SGPU.cpp, GPU step 3b).
 */
#ifndef _D2S_GPU_H_
#define _D2S_GPU_H_

#include <stdint.h>
#include <stdbool.h>
#include <mach/vm_types.h>

#ifdef __cplusplus
extern "C" {
#endif

struct d2s_gpu_info {
	uint32_t gpu_id;
	uint32_t mmu_features;
	uint32_t as_present;
	uint32_t js_present;
	uint64_t shader_present;
	uint32_t tiler_present;
	uint32_t l2_present;
};

struct d2s_gpu_mem {
	vm_offset_t va;		/* kernel address */
	uint64_t pa;		/* first byte; pages beyond one kernel page may not follow */
	uint32_t size;
};

struct d2s_gpu_ctx {
	int as;			/* hardware address space 1-7, -1 = none */
	bool bound;		/* tables loaded into the address space ... */
	uint32_t gen;		/* ... as of this reset generation */
	struct d2s_gpu_mem l0;
	struct d2s_gpu_mem *tbl;	/* page-table pages below l0, for freeing */
	uint32_t ntbl, captbl;
};

struct d2s_gpu_result {
	uint32_t us;
	uint32_t job_rawstat;
	uint32_t js_status;
	uint64_t js_head;
	uint32_t mmu_rawstat;
	uint32_t fault_status;
	uint64_t fault_addr;
	bool reset_ok;
};

#define D2S_GPU_MAP_WRITE	1u
#define D2S_GPU_MAP_EXEC	2u

#define D2S_GPU_JOB_DONE	0
#define D2S_GPU_JOB_ERROR	1
#define D2S_GPU_JOB_MMU_FAULT	2
#define D2S_GPU_JOB_TIMEOUT	3
#define D2S_GPU_JOB_INVALID	4

const struct d2s_gpu_info *d2s_gpu_get_info(void);	/* NULL until the GPU is up */
bool d2s_gpu_get_param(uint32_t which, uint64_t *value); /* Linux DRM_PANFROST_PARAM_* (0..40) */
bool d2s_gpu_alloc(uint32_t size, struct d2s_gpu_mem *m);
void d2s_gpu_free(struct d2s_gpu_mem *m);
void d2s_gpu_flush(vm_offset_t va, uint32_t len);	/* write back + invalidate */
void d2s_gpu_flush_phys(uint64_t phys, uint64_t len);	/* write back + invalidate by PA */
uint64_t d2s_gpu_kva_to_pa(vm_offset_t va);
bool d2s_gpu_ctx_init(struct d2s_gpu_ctx *c);
void d2s_gpu_ctx_destroy(struct d2s_gpu_ctx *c);
bool d2s_gpu_map(struct d2s_gpu_ctx *c, uint64_t va, uint64_t pa, uint64_t size, uint32_t flags);
bool d2s_gpu_map_kva(struct d2s_gpu_ctx *c, uint64_t va, vm_offset_t kva, uint64_t size, uint32_t flags);
bool d2s_gpu_map_pages(struct d2s_gpu_ctx *c, uint64_t va, const uint64_t *pas, uint32_t npages,
    uint32_t flags);
void d2s_gpu_unmap(struct d2s_gpu_ctx *c, uint64_t va, uint64_t size);
bool d2s_gpu_ctx_bind(struct d2s_gpu_ctx *c);
int d2s_gpu_run(struct d2s_gpu_ctx *c, int js, uint64_t head, uint32_t timeout_us,
    struct d2s_gpu_result *r);

#ifdef __cplusplus
}
#endif

#endif

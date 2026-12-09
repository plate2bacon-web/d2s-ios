/*
 * d2s_drm.c: Panfrost libdrm stand-in over the Galaxy Note 10+ (d2s) D2SGPU
 * IOKit UserClient (xnu/iokit/Kernel/arm/D2SGPU.cpp).
 *
 * SPDX-License-Identifier: MIT
 * Design & syncobj ABI informed by HakiOS / ios-b1lte (BSD-2-Clause / MIT).
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>

#include "drm.h"
#include "panfrost_drm.h"
#include "xf86drm.h"

#define D2SGPU_GET_INFO     0
#define D2SGPU_BUF_CREATE   1
#define D2SGPU_BUF_DESTROY  2
#define D2SGPU_SUBMIT       3
#define D2SGPU_LOG          4
#define D2SGPU_GET_PARAM      5
#define D2SGPU_SUBMIT_BOS     6
#define D2SGPU_IMPORT_SURFACE 7
#define D2SGPU_SYNC_BUF       8
#define D2S_PRIME_TOKEN_BIT   0x40000000u

#define D2SGPU_BUF_WRITE    1u
#define D2SGPU_BUF_EXEC     2u
#define D2SGPU_MAP_ANYWHERE 1u

#define MAX_HANDLES         4096
#define MAX_SYNCOBJS        512
#define MAX_SYNC_FILES      64
#define HEAP_CAP_BYTES      (16u << 20) /* cap Panfrost 128 MiB heap to 16 MiB on 512 MiB XNU */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static io_connect_t g_conn = MACH_PORT_NULL;
static int g_fd = -1;
static uint64_t g_bo_gva[MAX_HANDLES];
static uint64_t g_bo_size[MAX_HANDLES];
static bool g_syncobj_used[MAX_SYNCOBJS];
static uint64_t g_submit_count = 0;

void
d2s_drm_log(const char *fmt, ...)
{
	if (g_conn == MACH_PORT_NULL) {
		return;
	}
	char line[156];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if ((size_t)n >= sizeof(line)) {
		n = (int)sizeof(line) - 1;
	}
	IOConnectCallMethod(g_conn, D2SGPU_LOG, NULL, 0, line, (size_t)n, NULL, NULL, NULL, NULL);
}

int
drmOpenWithType(const char *name, const char *busid, int type)
{
	(void)busid;
	(void)type;
	if (name == NULL || strcmp(name, "panfrost") != 0) {
		errno = ENOENT;
		return -1;
	}
	pthread_mutex_lock(&g_lock);
	if (g_fd >= 0) {
		int fd = dup(g_fd);
		pthread_mutex_unlock(&g_lock);
		return fd;
	}
	io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("D2SGPU"));
	if (svc == MACH_PORT_NULL) {
		pthread_mutex_unlock(&g_lock);
		errno = ENODEV;
		return -1;
	}
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &g_conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS || g_conn == MACH_PORT_NULL) {
		g_conn = MACH_PORT_NULL;
		pthread_mutex_unlock(&g_lock);
		errno = EIO;
		return -1;
	}
	g_fd = open("/dev/null", O_RDWR);
	int fd = g_fd >= 0 ? dup(g_fd) : -1;
	d2s_drm_log("d2s-drm: opened D2SGPU for panfrost (fd=%d)", fd);
	pthread_mutex_unlock(&g_lock);
	return fd;
}

drmVersionPtr
drmGetVersion(int fd)
{
	(void)fd;
	if (g_conn == MACH_PORT_NULL) {
		errno = ENODEV;
		return NULL;
	}
	drmVersionPtr v = calloc(1, sizeof(*v));
	if (!v) {
		return NULL;
	}
	v->version_major = 1;
	v->version_minor = 2; /* 1.2: HEAP + NOEXEC + AFBC; avoids 1.3 timestamp freq query */
	v->name = strdup("panfrost");
	v->name_len = (int)strlen(v->name);
	v->date = strdup("20261203");
	v->date_len = (int)strlen(v->date);
	v->desc = strdup("Mali-G76 on D2S Darwin");
	v->desc_len = (int)strlen(v->desc);
	return v;
}

void
drmFreeVersion(drmVersionPtr v)
{
	if (!v) {
		return;
	}
	free(v->name);
	free(v->date);
	free(v->desc);
	free(v);
}

int
drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
	(void)fd;
	(void)capability;
	if (value) {
		*value = 0;
	}
	return 0;
}

int
drmCloseBufferHandle(int fd, uint32_t handle)
{
	(void)fd;
	if (g_conn == MACH_PORT_NULL || handle == 0) {
		return 0;
	}
	uint64_t h = handle;
	pthread_mutex_lock(&g_lock);
	if (handle < MAX_HANDLES) {
		g_bo_gva[handle] = 0;
		g_bo_size[handle] = 0;
	}
	pthread_mutex_unlock(&g_lock);
	kern_return_t kr = IOConnectCallMethod(g_conn, D2SGPU_BUF_DESTROY, &h, 1,
	    NULL, 0, NULL, NULL, NULL, NULL);
	if (kr != KERN_SUCCESS) {
		errno = EINVAL;
		return -1;
	}
	return 0;
}

void *
d2s_drm_map(int fd, uint32_t handle, size_t size)
{
	(void)fd;
	(void)size;
	if (g_conn == MACH_PORT_NULL || handle == 0) {
		errno = EINVAL;
		return (void *)-1;
	}
	mach_vm_address_t addr = 0;
	mach_vm_size_t len = 0;
	kern_return_t kr = IOConnectMapMemory64(g_conn, handle, mach_task_self(),
	    &addr, &len, D2SGPU_MAP_ANYWHERE);
	if (kr != KERN_SUCCESS) {
		d2s_drm_log("d2s-drm: map h=%u failed kr=%#x", handle, kr);
		errno = ENOMEM;
		return (void *)-1;
	}
	return (void *)(uintptr_t)addr;
}

int
d2s_drm_unmap(int fd, uint32_t handle, void *addr)
{
	(void)fd;
	if (g_conn == MACH_PORT_NULL || handle == 0 || addr == NULL) {
		return 0;
	}
	IOConnectUnmapMemory64(g_conn, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)addr);
	return 0;
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
	(void)fd;
	if (g_conn == MACH_PORT_NULL) {
		errno = ENODEV;
		return -1;
	}
	unsigned nr = (unsigned)(request & 0xff);

	if (nr == (DRM_IOCTL_GEM_CLOSE & 0xff)) {
		struct drm_gem_close *r = arg;
		return drmCloseBufferHandle(fd, r->handle);
	}
	if (nr == DRM_COMMAND_BASE + DRM_PANFROST_GET_PARAM) {
		struct drm_panfrost_get_param *r = arg;
		uint64_t in = r->param, out = 0;
		uint32_t nout = 1;
		kern_return_t kr = IOConnectCallMethod(g_conn, D2SGPU_GET_PARAM, &in, 1,
		    NULL, 0, &out, &nout, NULL, NULL);
		if (kr != KERN_SUCCESS) {
			errno = EINVAL;
			return -1;
		}
		r->value = out;
		return 0;
	}
	if (nr == DRM_COMMAND_BASE + DRM_PANFROST_CREATE_BO) {
		struct drm_panfrost_create_bo *r = arg;
		uint64_t sz = r->size;
		if ((r->flags & PANFROST_BO_HEAP) && sz > HEAP_CAP_BYTES) {
			sz = HEAP_CAP_BYTES;
		}
		if (sz == 0) {
			sz = 4096;
		}
		uint64_t flags = D2SGPU_BUF_WRITE;
		if (!(r->flags & PANFROST_BO_NOEXEC)) {
			flags |= D2SGPU_BUF_EXEC;
		}
		uint64_t in[2] = { sz, flags }, out[3] = { 0 };
		uint32_t nout = 3;
		kern_return_t kr = IOConnectCallMethod(g_conn, D2SGPU_BUF_CREATE, in, 2,
		    NULL, 0, out, &nout, NULL, NULL);
		if (kr != KERN_SUCCESS) {
			d2s_drm_log("d2s-drm: CREATE_BO sz=%llu fl=%#x failed kr=%#x",
			    (unsigned long long)sz, r->flags, kr);
			errno = ENOMEM;
			return -1;
		}
		uint32_t h = (uint32_t)out[0];
		pthread_mutex_lock(&g_lock);
		if (h < MAX_HANDLES) {
			g_bo_gva[h] = out[1];
			g_bo_size[h] = out[2];
		}
		pthread_mutex_unlock(&g_lock);
		r->handle = h;
		r->offset = out[1];
		return 0;
	}
	if (nr == DRM_COMMAND_BASE + DRM_PANFROST_GET_BO_OFFSET) {
		struct drm_panfrost_get_bo_offset *r = arg;
		pthread_mutex_lock(&g_lock);
		uint64_t gva = r->handle < MAX_HANDLES ? g_bo_gva[r->handle] : 0;
		pthread_mutex_unlock(&g_lock);
		if (gva == 0) {
			errno = EINVAL;
			return -1;
		}
		r->offset = gva;
		return 0;
	}
	if (nr == DRM_COMMAND_BASE + DRM_PANFROST_MMAP_BO) {
		struct drm_panfrost_mmap_bo *r = arg;
		r->offset = (uint64_t)r->handle << 12;
		return 0;
	}
	if (nr == DRM_COMMAND_BASE + DRM_PANFROST_WAIT_BO) {
		/* Synchronous submit: BO is already done. */
		return 0;
	}
	if (nr == DRM_COMMAND_BASE + DRM_PANFROST_MADVISE) {
		struct drm_panfrost_madvise *r = arg;
		r->retained = 1;
		return 0;
	}
	if (nr == DRM_COMMAND_BASE + DRM_PANFROST_SUBMIT) {
		struct drm_panfrost_submit *r = arg;
		uint64_t js = (r->requirements & PANFROST_JD_REQ_FS) ? 0 : 1;
		uint64_t in[3] = { js, r->jc, 1000000 };
		uint64_t out[6] = { 0 };
		uint32_t nout = 6;
		const void *bos = NULL;
		size_t bos_len = 0;
		if (r->bo_handles != 0 && r->bo_handle_count > 0 && r->bo_handle_count <= 256) {
			bos = (const void *)(uintptr_t)r->bo_handles;
			bos_len = (size_t)r->bo_handle_count * sizeof(uint32_t);
		}
		kern_return_t kr = IOConnectCallMethod(g_conn, D2SGPU_SUBMIT_BOS, in, 3,
		    bos, bos_len, out, &nout, NULL, NULL);
		uint64_t cnt = __atomic_add_fetch(&g_submit_count, 1, __ATOMIC_RELAXED);
		if (kr != KERN_SUCCESS || out[0] != 0) {
			d2s_drm_log("d2s-drm: SUBMIT#%llu js=%llu jc=%#llx kr=%#x rc=%llu st=%#llx flt=%#llx@%#llx",
			    (unsigned long long)cnt, (unsigned long long)js,
			    (unsigned long long)r->jc, kr, (unsigned long long)out[0],
			    (unsigned long long)out[2], (unsigned long long)out[3],
			    (unsigned long long)out[4]);
			errno = EIO;
			return -1;
		}
		if (cnt <= 4) {
			d2s_drm_log("d2s-drm: SUBMIT#%llu OK js=%llu us=%llu bos=%u",
			    (unsigned long long)cnt, (unsigned long long)js,
			    (unsigned long long)out[1], r->bo_handle_count);
		}
		return 0;
	}

	d2s_drm_log("d2s-drm: unsupported ioctl nr=%#x req=%#lx", nr, request);
	errno = ENOSYS;
	return -1;
}

int
drmCommandWrite(int fd, unsigned long index, void *data, unsigned long size)
{
	(void)fd; (void)index; (void)data; (void)size;
	return -ENOSYS;
}

int
drmCommandWriteRead(int fd, unsigned long index, void *data, unsigned long size)
{
	(void)fd; (void)index; (void)data; (void)size;
	return -ENOSYS;
}

/* ---- synchronous syncobjs (every submit finishes before returning) ---- */

int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
	(void)fd; (void)flags;
	pthread_mutex_lock(&g_lock);
	for (uint32_t i = 0; i < MAX_SYNCOBJS; i++) {
		if (!g_syncobj_used[i]) {
			g_syncobj_used[i] = true;
			*handle = i + 1;
			pthread_mutex_unlock(&g_lock);
			return 0;
		}
	}
	pthread_mutex_unlock(&g_lock);
	errno = ENOMEM;
	return -1;
}

int
drmSyncobjDestroy(int fd, uint32_t handle)
{
	(void)fd;
	pthread_mutex_lock(&g_lock);
	if (handle >= 1 && handle <= MAX_SYNCOBJS) {
		g_syncobj_used[handle - 1] = false;
	}
	pthread_mutex_unlock(&g_lock);
	return 0;
}

int
drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count)
{
	(void)fd; (void)handles; (void)count;
	return 0;
}

int
drmSyncobjWait(int fd, uint32_t *handles, unsigned count, int64_t timeout_nsec,
    unsigned flags, uint32_t *first_signaled)
{
	(void)fd; (void)handles; (void)count; (void)timeout_nsec; (void)flags;
	if (first_signaled) {
		*first_signaled = 0;
	}
	return 0;
}

int
drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd)
{
	(void)fd; (void)handle;
	if (g_fd < 0) {
		errno = ENODEV;
		return -1;
	}
	int f = fcntl(g_fd, F_DUPFD_CLOEXEC, 0);
	if (f < 0) {
		return -1;
	}
	*sync_file_fd = f;
	return 0;
}

int
drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd)
{
	(void)fd; (void)handle; (void)sync_file_fd;
	return 0;
}

int
drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle)
{
	(void)obj_fd;
	return drmSyncobjCreate(fd, 0, handle);
}

int
drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd)
{
	return drmSyncobjExportSyncFile(fd, handle, obj_fd);
}

int
drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned count,
    int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
	(void)fd; (void)handles; (void)points; (void)count; (void)timeout_nsec; (void)flags;
	if (first_signaled) {
		*first_signaled = 0;
	}
	return 0;
}

int
drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle,
    uint64_t src_point, uint32_t flags)
{
	(void)fd; (void)dst_handle; (void)dst_point; (void)src_handle; (void)src_point; (void)flags;
	return 0;
}

int
drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
	(void)fd; (void)handle; (void)flags; (void)prime_fd;
	errno = ENOSYS;
	return -1;
}

int
d2s_drm_import_surface(uint32_t surface_id, uint32_t *out_handle, uint64_t *out_size,
    uint32_t *out_w, uint32_t *out_h, uint32_t *out_bpr, uint32_t *out_fmt)
{
	if (g_conn == MACH_PORT_NULL || surface_id == 0) {
		return -1;
	}
	uint64_t in = surface_id;
	uint64_t out[7] = { 0 };
	uint32_t nout = 7;
	kern_return_t kr = IOConnectCallMethod(g_conn, D2SGPU_IMPORT_SURFACE, &in, 1,
	    NULL, 0, out, &nout, NULL, NULL);
	if (kr != KERN_SUCCESS || out[0] == 0) {
		return -1;
	}
	uint32_t h = (uint32_t)out[0];
	pthread_mutex_lock(&g_lock);
	if (h < MAX_HANDLES) {
		g_bo_gva[h] = out[1];
		g_bo_size[h] = out[2];
	}
	pthread_mutex_unlock(&g_lock);
	if (out_handle) *out_handle = h;
	if (out_size) *out_size = out[2];
	if (out_w) *out_w = (uint32_t)out[3];
	if (out_h) *out_h = (uint32_t)out[4];
	if (out_bpr) *out_bpr = (uint32_t)out[5];
	if (out_fmt) *out_fmt = (uint32_t)out[6];
	return 0;
}

int
d2s_drm_sync_buf(uint32_t handle)
{
	if (g_conn == MACH_PORT_NULL || handle == 0) {
		return -1;
	}
	uint64_t in = handle;
	kern_return_t kr = IOConnectCallMethod(g_conn, D2SGPU_SYNC_BUF, &in, 1,
	    NULL, 0, NULL, NULL, NULL, NULL);
	return kr == KERN_SUCCESS ? 0 : -1;
}

size_t
d2s_drm_bo_size(uint32_t handle)
{
	pthread_mutex_lock(&g_lock);
	size_t sz = (handle < MAX_HANDLES) ? (size_t)g_bo_size[handle] : 0;
	pthread_mutex_unlock(&g_lock);
	return sz;
}

int
drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
	(void)fd;
	if (!handle) {
		errno = EINVAL;
		return -1;
	}
	if (((uint32_t)prime_fd & D2S_PRIME_TOKEN_BIT) != 0) {
		uint32_t h = (uint32_t)prime_fd & ~D2S_PRIME_TOKEN_BIT;
		pthread_mutex_lock(&g_lock);
		bool ok = (h > 0 && h < MAX_HANDLES && g_bo_gva[h] != 0);
		pthread_mutex_unlock(&g_lock);
		if (ok) {
			*handle = h;
			return 0;
		}
	}
	errno = ENOSYS;
	return -1;
}

int
drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
	(void)fd; (void)flags; (void)device;
	errno = ENOSYS;
	return -1;
}

void
drmFreeDevice(drmDevicePtr *device)
{
	(void)device;
}

int
drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices)
{
	(void)flags; (void)devices; (void)max_devices;
	return 0;
}

void
drmFreeDevices(drmDevicePtr devices[], int count)
{
	(void)devices; (void)count;
}

char *
drmGetRenderDeviceNameFromFd(int fd)
{
	(void)fd;
	return strdup("/dev/dri/renderD128");
}

char *
drmGetDeviceNameFromFd2(int fd)
{
	(void)fd;
	return strdup("/dev/dri/renderD128");
}

int
drmGetNodeTypeFromFd(int fd)
{
	(void)fd;
	return DRM_NODE_RENDER;
}

int
drmIsMaster(int fd)
{
	(void)fd;
	return 0;
}

int
drmDropMaster(int fd)
{
	(void)fd;
	return 0;
}

int
drmSetMaster(int fd)
{
	(void)fd;
	return 0;
}

int
drmAuthMagic(int fd, drm_magic_t magic)
{
	(void)fd; (void)magic;
	return 0;
}

int
drmGetMagic(int fd, drm_magic_t *magic)
{
	(void)fd;
	if (magic) *magic = 0;
	return 0;
}

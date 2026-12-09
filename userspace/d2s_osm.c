/*
 * d2s_osm.c: OSMesa wrapper for Bergamota MIT EAGL shim on Galaxy Note 10+ (d2s)
 * backed by Mesa 25.0.7 Panfrost (Mali-G76 MP12) over D2SGPU.
 * SPDX-License-Identifier: MIT
 */
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach-o/dyld.h>
#include <GL/osmesa.h>
#include "osm.h"

#define OSMESA_ES_PROFILE 0x36

extern void d2s_drm_log(const char *fmt, ...);

static void d2s_disable_locationd_plist(void) {
    const char *bak = "/System/Library/xpc/launchd.plist.bak";
    const char *dst = "/System/Library/xpc/launchd.plist";
    int in = open(bak, O_RDONLY);
    if (in < 0) in = open(dst, O_RDONLY);
    if (in < 0) return;
    struct stat st;
    if (fstat(in, &st) != 0 || st.st_size <= 0 || st.st_size > 16 * 1024 * 1024) { close(in); return; }
    size_t len = (size_t)st.st_size;
    uint8_t *buf = malloc(len);
    if (!buf) { close(in); return; }
    size_t got = 0;
    while (got < len) {
        ssize_t r = read(in, buf + got, len - got);
        if (r <= 0) { free(buf); close(in); return; }
        got += (size_t)r;
    }
    close(in);
    CFDataRef data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, buf, (CFIndex)len, kCFAllocatorNull);
    CFErrorRef err = NULL;
    CFPropertyListRef pl = CFPropertyListCreateWithData(kCFAllocatorDefault, data,
        kCFPropertyListMutableContainersAndLeaves, NULL, &err);
    CFRelease(data);
    if (pl && CFGetTypeID(pl) == CFDictionaryGetTypeID()) {
        CFMutableDictionaryRef root = (CFMutableDictionaryRef)pl;
        CFMutableDictionaryRef daemons = (CFMutableDictionaryRef)CFDictionaryGetValue(root, CFSTR("LaunchDaemons"));
        if (daemons && CFGetTypeID(daemons) == CFDictionaryGetTypeID()) {
            CFIndex count = CFDictionaryGetCount(daemons);
            const void **keys = calloc((size_t)count, sizeof(void *));
            const void **vals = calloc((size_t)count, sizeof(void *));
            CFDictionaryGetKeysAndValues(daemons, keys, vals);
            for (CFIndex i = 0; i < count; i++) {
                if (CFGetTypeID(vals[i]) != CFDictionaryGetTypeID()) continue;
                CFMutableDictionaryRef job = (CFMutableDictionaryRef)vals[i];
                CFStringRef lbl = CFDictionaryGetValue(job, CFSTR("Label"));
                char lbuf[128] = { 0 };
                if (lbl && CFGetTypeID(lbl) == CFStringGetTypeID())
                    CFStringGetCString(lbl, lbuf, sizeof(lbuf), kCFStringEncodingUTF8);
                if (strcmp(lbuf, "com.apple.locationd") == 0) {
                    CFDictionarySetValue(job, CFSTR("Disabled"), kCFBooleanTrue);
                    CFDictionarySetValue(job, CFSTR("KeepAlive"), kCFBooleanFalse);
                    CFDictionarySetValue(job, CFSTR("RunAtLoad"), kCFBooleanFalse);
                }
            }
            free(keys);
            free(vals);
        }
        CFDataRef out = CFPropertyListCreateData(kCFAllocatorDefault, root,
            kCFPropertyListBinaryFormat_v1_0, 0, &err);
        if (out) {
            const char *tmp = "/System/Library/xpc/launchd.plist.d2stmp";
            int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) {
                const uint8_t *p = CFDataGetBytePtr(out);
                size_t olen = (size_t)CFDataGetLength(out), put = 0;
                while (put < olen) {
                    ssize_t w = write(fd, p + put, olen - put);
                    if (w <= 0) break;
                    put += (size_t)w;
                }
                fchown(fd, 0, 0);
                fchmod(fd, 0644);
                fsync(fd);
                close(fd);
                if (put == olen) rename(tmp, dst);
                else unlink(tmp);
            }
            CFRelease(out);
        }
        CFRelease(pl);
    }
    if (err) CFRelease(err);
    free(buf);
}

__attribute__((constructor)) static void d2s_keybagd_nolocd(void) {
    const char *prog = getprogname();
    if (!prog || strcmp(prog, "keybagd") != 0) return;
    struct stat st;
    if (stat("/private/var/tmp/.d2s_nolocd_v55_done", &st) == 0) return;
    d2s_disable_locationd_plist();
    if (lstat("/usr/libexec/locationd", &st) == 0 && lstat("/usr/libexec/locationd.disabled", &st) != 0) {
        rename("/usr/libexec/locationd", "/usr/libexec/locationd.disabled");
    }
    sync();
    int fd = open("/private/var/tmp/.d2s_nolocd_v55_done", O_CREAT | O_WRONLY, 0644);
    if (fd >= 0) close(fd);
}

static void d2s_setup_shader_cache(void) {
    if (getenv("MESA_SHADER_CACHE_DISABLE") || getenv("MESA_SHADER_CACHE_DIR")) return;
    const char *base = "/private/var/tmp/d2s-gl-cache";
    char dir[256];
    if (mkdir(base, 01777) != 0 && errno != EEXIST) return;
    chmod(base, 01777);
    snprintf(dir, sizeof(dir), "%s/%u", base, (unsigned)getuid());
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) return;
    if (access(dir, W_OK) != 0) return;
    setenv("MESA_SHADER_CACHE_DIR", dir, 0);
    setenv("MESA_SHADER_CACHE_MAX_SIZE", "96M", 0);
}

osm_ctx osm_create(int es_api, osm_ctx share) {
    static pthread_once_t cache_once = PTHREAD_ONCE_INIT;
    pthread_once(&cache_once, d2s_setup_shader_cache);
    const int attr[] = {
        OSMESA_FORMAT, OSMESA_RGBA,
        OSMESA_DEPTH_BITS, 0,
        OSMESA_STENCIL_BITS, 0,
        OSMESA_PROFILE, OSMESA_ES_PROFILE,
        OSMESA_CONTEXT_MAJOR_VERSION, es_api,
        OSMESA_CONTEXT_MINOR_VERSION, 0,
        0
    };
    OSMesaContext c = OSMesaCreateContextAttribs(attr, (OSMesaContext)share);
    static int logged = 0;
    if (logged++ < 4) {
        d2s_drm_log("D2S EAGL: osm_create(ES%d) -> %p", es_api, (void *)c);
    }
    return (osm_ctx)c;
}

void osm_destroy(osm_ctx c) {
    OSMesaDestroyContext((OSMesaContext)c);
}

int osm_make_current(osm_ctx c, void *buf, int w, int h) {
    static int mc_log = 0;
    if (!c) {
        OSMesaMakeCurrent(NULL, NULL, GL_UNSIGNED_BYTE, 0, 0);
        if (mc_log++ < 4) d2s_drm_log("D2S EAGL: make_current(NULL)");
        return 1;
    }
    int ok = OSMesaMakeCurrent((OSMesaContext)c, buf, GL_UNSIGNED_BYTE, w, h) ? 1 : 0;
    if (mc_log++ < 4) d2s_drm_log("D2S EAGL: make_current(%p %dx%d) -> %d", (void *)c, w, h, ok);
    return ok;
}

void *osm_getproc(const char *name) {
    return (void *)OSMesaGetProcAddress(name);
}

/* Zero-copy direct IOSurface rendering on Mali-G76 MP12 (Panfrost) */
extern int OSMesaD2SActive(void);
extern int OSMesaD2SAttachDirect(unsigned name, unsigned surface_id);
extern void OSMesaD2SDirectSync(unsigned surface_id);
extern void OSMesaD2SForgetSurface(unsigned surface_id);

int osm_bergamota_active(void) { return OSMesaD2SActive(); }
int osm_bergamota_blit(unsigned name, int is_texture, unsigned surface_id, int flip, int opaque) {
    (void)name; (void)is_texture; (void)surface_id; (void)flip; (void)opaque;
    return 0;
}
void osm_bergamota_forget(unsigned surface_id) { OSMesaD2SForgetSurface(surface_id); }
void osm_bergamota_stats(double *out, int n) { if (out && n > 0) memset(out, 0, (size_t)n * sizeof(double)); }
int osm_bergamota_attach_direct(unsigned name, unsigned surface_id) { return OSMesaD2SAttachDirect(name, surface_id); }
void osm_bergamota_direct_sync(unsigned surface_id) { OSMesaD2SDirectSync(surface_id); }
int osm_bergamota_surface_alias(unsigned surface_id, void **base, unsigned *bpr, unsigned *w, unsigned *h) {
    (void)surface_id; (void)base; (void)bpr; (void)w; (void)h;
    return 0;
}
void osm_bergamota_alias_sync(unsigned surface_id) { (void)surface_id; }
void osm_bergamota_zero_texture(void) {}
int osm_bergamota_wrap_texture(unsigned name, unsigned surface_id, int kind, unsigned w, unsigned h) {
    (void)name; (void)surface_id; (void)kind; (void)w; (void)h;
    return 0;
}
void osm_bergamota_wrap_sync(unsigned surface_id) { (void)surface_id; }

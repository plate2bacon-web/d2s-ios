/*
 * D2SMetal: the Metal plug-in for the Galaxy Note 10+ (d2s), Mali-G76.
 *
 * Metal finds the IOKit service of class IOAcceleratorES (kernel patch 0138),
 * reads its MetalPluginName / MetalPluginClassName (boot-arg metal=1), opens
 * /System/Library/Extensions/D2SMetal.bundle, takes the class
 * D2SMetalDevice, requires it to be a subclass of Metal's private
 * _MTLDevice, and sends it -initWithAcceleratorPort:. That object is the
 * process's one MTLDevice.
 *
 * Staged bring-up (tools/d2s-metal/PLAN.md). CoreAnimation commits to Metal
 * as soon as a device exists and has no fallback if the device then fails,
 * so the device is only registered in processes started with D2SMETAL=1:
 * the test program (metaltest.c) sets it, and backboardd gets it with
 * d2senv=backboardd:D2SMETAL=1 once the test draws. Every other process sees
 * no Metal device and keeps the renderer it has today.
 *
 * Done so far: the device and its limits, command queues (Metal's own
 * _MTLCommandQueue), buffers in GPU memory (D2SGPU buffers, mapped into the
 * process), linear 2D textures in GPU memory with replaceRegion/getBytes.
 * Everything else is logged once ("asked and not implemented: -selector")
 * and answered with zero: that log is the work list.
 *
 * Built without ARC (objects made here follow Metal's own retain rules).
 * The approach (private-base subclasses built at load time, a logged zero
 * stub for the rest) follows hakios' HakiosMetal.m (MIT); rewritten here.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <mach/mach.h>
#include "d2sgpu.h"
#include <IOSurface/IOSurfaceRef.h>

static Class gBase;			/* _MTLDevice */
static id gDevice;
static unsigned int gPort;
static io_connect_t gConn = MACH_PORT_NULL;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableSet *gSeen;
static Class gQueueClass, gBufferClass, gTextureClass;

#define MAX_PROTOCOLS 64
static Protocol *gProtocols[MAX_PROTOCOLS];
static int gNProtocols;

static io_connect_t
gpu(void)
{
	pthread_mutex_lock(&gLock);
	if (gConn == MACH_PORT_NULL) {
		gConn = d2sgpu_open();
	}
	pthread_mutex_unlock(&gLock);
	return gConn;
}

#include <fcntl.h>
#include <unistd.h>

static void
sayc(const char *fmt, ...)
{
	char line[150];
	int n = snprintf(line, sizeof(line), "D2SMetal: ");
	va_list ap;
	va_start(ap, fmt);
	int m = vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
	va_end(ap);
	if (m < 0) {
		return;
	}
	size_t len = strlen(line);
	io_connect_t c = gpu();
	if (c != MACH_PORT_NULL) {
		d2sgpu_log(c, line, len);
	}
int fd = open("/var/d2s_metal.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
if (fd >= 0) {
write(fd, line, strlen(line));
write(fd, "\n", 1);
fsync(fd);
close(fd);
}
}

static void
say(NSString *text)
{
	sayc("%s", [text UTF8String]);
}

/* ---- the logged zero stub, shared by every class made here ---------- */

static void
addProtocolFamily(const char *prefix)
{
	unsigned int n = 0;
	Protocol **all = (Protocol **)objc_copyProtocolList(&n);
	size_t pl = strlen(prefix);
	for (unsigned int i = 0; i < n && gNProtocols < MAX_PROTOCOLS; i++) {
		const char *name = protocol_getName(all[i]);
		if (strncmp(name, prefix, pl) == 0) {
			gProtocols[gNProtocols++] = all[i];
		}
	}
	free(all);
}

static id
stubSignature(id self, SEL _cmd, SEL selector)
{
	(void)_cmd;
	for (int i = 0; i < gNProtocols; i++) {
		for (int required = 1; required >= 0; required--) {
			struct objc_method_description d = protocol_getMethodDescription(gProtocols[i], selector, required, YES);
			if (d.name != NULL && d.types != NULL) {
				return [NSMethodSignature signatureWithObjCTypes:d.types];
			}
		}
	}
	struct objc_super sup = { self, class_getSuperclass(object_getClass(self)) };
	id (*send)(struct objc_super *, SEL, SEL) = (id (*)(struct objc_super *, SEL, SEL))objc_msgSendSuper;
	id sig = send(&sup, @selector(methodSignatureForSelector:), selector);
	if (sig == nil) {
		/* unknown to every protocol we know: answer a plain 8-byte zero instead of letting Metal raise */
		sayc("no signature for -%s on %s: guessed Q@:", sel_getName(selector), class_getName(object_getClass(self)));
		sig = [NSMethodSignature signatureWithObjCTypes:"Q@:"];
	}
	return sig;
}

static void
stubForward(id self, SEL _cmd, NSInvocation *inv)
{
	(void)_cmd;
	NSMethodSignature *sig = [inv methodSignature];
	NSUInteger length = [sig methodReturnLength];
	char key[200];
	snprintf(key, sizeof(key), "%s -%s", class_getName(object_getClass(self)), sel_getName([inv selector]));
	NSString *k = [NSString stringWithUTF8String:key];
	@synchronized(gBase) {
		if (gSeen == nil) {
			gSeen = [NSMutableSet new];
		}
		if (![gSeen containsObject:k]) {
			[gSeen addObject:k];
			sayc("asked and not implemented: %s (returns %s)", key, [sig methodReturnType]);
		}
	}
	if (length != 0) {
		void *zero = calloc(1, length);
		[inv setReturnValue:zero];
		free(zero);
	}
}

/* every object made here: one pointer of our own state */
static ptrdiff_t gStateOffset[8];
enum { K_QUEUE, K_BUFFER, K_TEXTURE, K_PIPE, K_CB, K_ENC };
static Class gCBClass, gRenderEncClass, gBlitEncClass, gComputeEncClass;

static void **
stateOf(id obj, int kind)
{
	return (void **)((char *)obj + gStateOffset[kind]);
}

static Class
makeClass(const char *name, const char *base, const char *const *protocols, int kind)
{
	Class super = objc_getClass(base);
	if (super == Nil) {
		sayc("no %s on this system, %s not made", base, name);
		return Nil;
	}
	Class cls = objc_allocateClassPair(super, name, 0);
	if (cls == Nil) {
		return Nil;
	}
	class_addIvar(cls, "_d2s", sizeof(void *), 3, "^v");
	for (int i = 0; protocols != NULL && protocols[i] != NULL; i++) {
		Protocol *p = objc_getProtocol(protocols[i]);
		if (p != NULL) {
			class_addProtocol(cls, p);
		}
	}
	class_addMethod(cls, @selector(methodSignatureForSelector:), (IMP)stubSignature, "@@::");
	class_addMethod(cls, @selector(forwardInvocation:), (IMP)stubForward, "v@:@");
	return cls;
}

static void
finishClass(Class cls, int kind)
{
	objc_registerClassPair(cls);
	gStateOffset[kind] = ivar_getOffset(class_getInstanceVariable(cls, "_d2s"));
}

/* ---- shared small methods ------------------------------------------- */

struct common {
	id label;
};

static id
objDevice(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return gDevice;
}

/* ---- buffers: D2SGPU memory, mapped into this process -------------- */

struct buffer {
	struct common c;
	struct d2sgpu_buf b;
	uint64_t length;
	uint64_t options;
	void *plain;			/* when there is no GPU memory */
};

static id
bufferMake(uint64_t length, uint64_t options, const void *bytes)
{
	if (length == 0 || length > (256ull << 20)) {
		sayc("newBuffer length %llu: refused", (unsigned long long)length);
		return nil;
	}
	struct buffer *s = calloc(1, sizeof(*s));
	s->length = length;
	s->options = options;
	io_connect_t c = gpu();
	if (c == MACH_PORT_NULL ||
	    d2sgpu_buf_create(c, (length + 4095) & ~4095ull, D2SGPU_BUF_GPU_WRITE, &s->b) != KERN_SUCCESS ||
	    s->b.cpu == NULL) {
		sayc("newBuffer length %llu: no GPU memory, plain memory instead", (unsigned long long)length);
		memset(&s->b, 0, sizeof(s->b));
		s->plain = calloc(1, length);
	}
	if (bytes != NULL) {
		memcpy(s->plain ? s->plain : s->b.cpu, bytes, length);
	}
	id obj = class_createInstance(gBufferClass, 0);
	obj = ((id (*)(id, SEL))objc_msgSend)(obj, @selector(init));
	*stateOf(obj, K_BUFFER) = s;
	return obj;
}

static struct buffer *
buf(id self)
{
	return (struct buffer *)*stateOf(self, K_BUFFER);
}

static void *
bufferContents(id self, SEL _cmd)
{
	(void)_cmd;
	struct buffer *s = buf(self);
	return s->plain ? s->plain : s->b.cpu;
}

static uint64_t
bufferLength(id self, SEL _cmd)
{
	(void)_cmd;
	return buf(self)->length;
}

static uint64_t
bufferGPUAddress(id self, SEL _cmd)
{
	(void)_cmd;
	return buf(self)->b.gpu_va;
}

static uint64_t
bufferOptions(id self, SEL _cmd)
{
	(void)_cmd;
	return buf(self)->options;
}

static uint64_t
bufferStorageMode(id self, SEL _cmd)
{
	(void)_cmd;
	return (buf(self)->options >> 4) & 0xf;	/* MTLResourceStorageModeShift */
}

static uint64_t
bufferCacheMode(id self, SEL _cmd)
{
	(void)_cmd;
	return buf(self)->options & 0xf;
}

static void
nothingRange(id self, SEL _cmd, NSRange r)
{
	(void)self; (void)_cmd; (void)r;
}

static int
kindOf(id obj)
{
	Class c = object_getClass(obj);
	if (c == gQueueClass) return K_QUEUE;
	if (c == gBufferClass) return K_BUFFER;
	if (c == gCBClass) return K_CB;
	if (c == gRenderEncClass || c == gBlitEncClass || c == gComputeEncClass) return K_ENC;
	return K_TEXTURE;
}

static id
labelGet(id self, SEL _cmd)
{
	(void)_cmd;
	struct common *s = *stateOf(self, kindOf(self));
	return s ? s->label : nil;
}

static void
labelSet(id self, SEL _cmd, id label)
{
	(void)_cmd;
	struct common *s = *stateOf(self, kindOf(self));
	if (s != NULL) {
		id old = s->label;
		s->label = [label copy];
		[old release];
	}
}

static void
bufferDealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct buffer *s = buf(self);
	if (s != NULL) {
		if (s->b.handle != 0 && gConn != MACH_PORT_NULL) {
			d2sgpu_buf_destroy(gConn, &s->b);
		}
		free(s->plain);
		[s->c.label release];
		free(s);
	}
	struct objc_super sup = { self, class_getSuperclass(gBufferClass) };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(dealloc));
}

/* ---- textures: one linear 2D image in GPU memory --------------------- */

struct texture {
	struct common c;
	struct d2sgpu_buf b;
	void *plain;
	uint64_t width, height, depth, pixelFormat, type, usage, storage, mips, samples, arrayLength;
	uint64_t bpp, rowBytes;
	IOSurfaceRef surface;		/* a texture over an IOSurface: its pages, its row bytes */
	uint8_t *surfaceBase;
};

static uint64_t
bytesPerPixel(uint64_t fmt)
{
	switch (fmt) {
	case 10: case 11: case 12: case 13: case 14:		/* R8 */
	case 1:							/* A8 */
		return 1;
	case 20: case 22: case 23: case 24: case 25:		/* R16 */
	case 30: case 32: case 33: case 34:			/* RG8 */
		return 2;
	case 70: case 71: case 72: case 73: case 74:		/* RGBA8 */
	case 80: case 81:					/* BGRA8 */
	case 90: case 91: case 92: case 93: case 94:		/* RGB10A2, RG11B10, RGB9E5 */
	case 53: case 54: case 55:				/* R32 */
	case 60: case 62: case 63: case 64: case 65:		/* RG16 */
	case 252: case 253:					/* Depth32 / Stencil8? sizes: 4 */
		return 4;
	case 110: case 112: case 113: case 114: case 115:	/* RGBA16 */
	case 103: case 104: case 105:				/* RG32 */
		return 8;
	case 123: case 124: case 125:				/* RGBA32 */
		return 16;
	default:
		return 4;
	}
}

static struct texture *tex(id self);
static struct texture *tex_(id o) { return tex(o); }
static struct texture *
tex(id self)
{
	return (struct texture *)*stateOf(self, K_TEXTURE);
}

#define DESC(obj, name) (((uint64_t (*)(id, SEL))objc_msgSend)(obj, @selector(name)))

static id
deviceNewTexture(id self, SEL _cmd, id desc)
{
	(void)self; (void)_cmd;
	struct texture *t = calloc(1, sizeof(*t));
	t->width = DESC(desc, width);
	t->height = DESC(desc, height);
	t->depth = DESC(desc, depth);
	t->pixelFormat = DESC(desc, pixelFormat);
	t->type = DESC(desc, textureType);
	t->usage = DESC(desc, usage);
	t->storage = DESC(desc, storageMode);
	t->mips = DESC(desc, mipmapLevelCount);
	t->samples = DESC(desc, sampleCount);
	t->arrayLength = DESC(desc, arrayLength);
	t->bpp = bytesPerPixel(t->pixelFormat);
	t->rowBytes = (t->width * t->bpp + 63) & ~63ull;
	uint64_t layers = (t->depth ? t->depth : 1) * (t->arrayLength ? t->arrayLength : 1) * (t->type == 5 ? 6 : 1);
	uint64_t size = t->rowBytes * (t->height ? t->height : 1) * layers;
	size = size * 2;	/* room for mip levels (crude) */
	io_connect_t c = gpu();
	if (c == MACH_PORT_NULL || d2sgpu_buf_create(c, (size + 4095) & ~4095ull, D2SGPU_BUF_GPU_WRITE, &t->b) != KERN_SUCCESS ||
	    t->b.cpu == NULL) {
		memset(&t->b, 0, sizeof(t->b));
		t->plain = calloc(1, size);
	}
	static int logged;
	if (logged++ < 12) {
		sayc("newTexture %llux%llu fmt %llu type %llu usage %#llx storage %llu mips %llu samples %llu",
		    t->width, t->height, t->pixelFormat, t->type, t->usage, t->storage, t->mips, t->samples);
	}
	id obj = class_createInstance(gTextureClass, 0);
	obj = ((id (*)(id, SEL))objc_msgSend)(obj, @selector(init));
	*stateOf(obj, K_TEXTURE) = t;
	return obj;
}

#define TEXGET(field) \
	static uint64_t tex_##field(id self, SEL _cmd) { (void)_cmd; return tex(self)->field; }
TEXGET(width)
TEXGET(height)
TEXGET(pixelFormat)
TEXGET(usage)
TEXGET(storage)
TEXGET(samples)
TEXGET(rowBytes)
static uint64_t tex_protection(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
static uint64_t tex_type(id self, SEL _cmd) { (void)_cmd; return tex(self)->type; }
static uint64_t tex_depth(id self, SEL _cmd) { (void)_cmd; return tex(self)->depth ? tex(self)->depth : 1; }
static uint64_t tex_mips(id self, SEL _cmd) { (void)_cmd; return tex(self)->mips ? tex(self)->mips : 1; }
static uint64_t tex_array(id self, SEL _cmd) { (void)_cmd; return tex(self)->arrayLength ? tex(self)->arrayLength : 1; }
static uint64_t tex_gpu(id self, SEL _cmd) { (void)_cmd; return tex(self)->b.gpu_va; }

typedef struct { uint64_t x, y, z; } D2SOrigin;
typedef struct { uint64_t w, h, d; } D2SSize;
typedef struct { D2SOrigin o; D2SSize s; } D2SRegion;

static uint8_t *
texBase(struct texture *t)
{
	return t->surfaceBase ? t->surfaceBase : t->plain ? t->plain : t->b.cpu;
}

static void
texReplace(id self, SEL _cmd, D2SRegion r, uint64_t level, const void *bytes, uint64_t bpr)
{
	(void)_cmd;
	struct texture *t = tex(self);
	if (level != 0 || bytes == NULL) {
		return;
	}
	for (uint64_t y = 0; y < r.s.h && r.o.y + y < t->height; y++) {
		uint64_t n = r.s.w * t->bpp;
		memcpy(texBase(t) + (r.o.y + y) * t->rowBytes + r.o.x * t->bpp, (const uint8_t *)bytes + y * bpr, n);
	}
}

static void
texReplace6(id self, SEL _cmd, D2SRegion r, uint64_t level, uint64_t slice, const void *bytes, uint64_t bpr, uint64_t bpi)
{
	(void)slice; (void)bpi;
	texReplace(self, _cmd, r, level, bytes, bpr);
}

static void
texGet(id self, SEL _cmd, void *bytes, uint64_t bpr, D2SRegion r, uint64_t level)
{
	(void)_cmd;
	struct texture *t = tex(self);
	if (level != 0 || bytes == NULL) {
		return;
	}
	for (uint64_t y = 0; y < r.s.h && r.o.y + y < t->height; y++) {
		memcpy((uint8_t *)bytes + y * bpr, texBase(t) + (r.o.y + y) * t->rowBytes + r.o.x * t->bpp, r.s.w * t->bpp);
	}
}

static void
texGet6(id self, SEL _cmd, void *bytes, uint64_t bpr, uint64_t bpi, D2SRegion r, uint64_t level, uint64_t slice)
{
	(void)bpi; (void)slice;
	texGet(self, _cmd, bytes, bpr, r, level);
}

static void
textureDealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct texture *t = tex(self);
	if (t != NULL) {
		if (t->b.handle != 0 && gConn != MACH_PORT_NULL) {
			d2sgpu_buf_destroy(gConn, &t->b);
		}
		free(t->plain);
		if (t->surface != NULL) {
			CFRelease(t->surface);
		}
		[t->c.label release];
		free(t);
	}
	struct objc_super sup = { self, class_getSuperclass(gTextureClass) };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(dealloc));
}

/* ---- device ---------------------------------------------------------- */

static id
deviceInit(id self, SEL _cmd, unsigned int port)
{
	(void)_cmd;
	struct objc_super sup = { self, gBase };
	self = ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(init));
	gPort = port;
	gDevice = self;
	sayc("-initWithAcceleratorPort:%u -> %s", port, self ? "device made" : "nil");
	return self;
}

static id deviceName(id s, SEL c) { (void)s; (void)c; return @"D2S Mali-G76 MC12 (Metal bring-up)"; }
static uint64_t deviceRegistryID(id s, SEL c) { (void)s; (void)c; return gPort; }
static uint64_t deviceMaxBufferLength(id s, SEL c) { (void)s; (void)c; return 256ull << 20; }
/* initLimits switches on 0,1,4..9; 7 gives 8 colour attachments (A11-class guess) */
static uint64_t deviceFeatureProfile(id s, SEL c) { (void)s; (void)c; return 7; }
/*
 * -targetDeviceInfo: the struct Metal reads by pointer (type r^{MTLTargetDeviceArch=QI*}).
 * MTLPipelineLibraryBuilder::newLibraryWithFile formats name into
 * "<lib>.pipelinelib/pipelines.<name>"; _MTLDevice's own answer is NULL, which
 * that caller dereferences (boot 16). Layout as documented by hakios (MIT).
 */
struct d2s_target_arch {
	uint64_t target;
	uint32_t version;
	const char *name;
};
static struct d2s_target_arch gTarget = { 0, 0, "D2SMali-G76MC12" };

static const struct d2s_target_arch *
deviceTargetInfo(id s, SEL c)
{
	(void)s; (void)c;
	static int logged;
	if (logged++ == 0) {
		sayc("targetDeviceInfo asked: pipelines.%s (no precompiled pipelines for this GPU)", gTarget.name);
	}
	return &gTarget;
}

static BOOL deviceYes(id s, SEL c) { (void)s; (void)c; return YES; }
static BOOL deviceNo(id s, SEL c) { (void)s; (void)c; return NO; }
static uint64_t deviceWorkingSet(id s, SEL c) { (void)s; (void)c; return 1ull << 30; }

static BOOL
deviceSupportsFamily(id s, SEL c, int64_t family)
{
	(void)s; (void)c;
	/* MTLGPUFamilyApple1..4 (1001..1004), Common1/2 (3001, 3002) */
	return (family >= 1001 && family <= 1004) || family == 3001 || family == 3002;
}

static BOOL
deviceSupportsFeatureSet(id s, SEL c, uint64_t fs)
{
	(void)s; (void)c;
	return fs <= 11;	/* iOS GPU families 1..4, v1..v2 */
}

static BOOL
deviceSampleCount(id s, SEL c, uint64_t n)
{
	(void)s; (void)c;
	return n == 1 || n == 4;
}

struct queue {
	struct common c;
	dispatch_queue_t q;
};

static id
newQueue(id self)
{
	id q = class_createInstance(gQueueClass, 0);
	q = ((id (*)(id, SEL, id))objc_msgSend)(q, @selector(initWithDevice:), self);
	if (q != nil) {
		struct queue *s = calloc(1, sizeof(*s));
		s->q = dispatch_queue_create("d2s.metal.queue", DISPATCH_QUEUE_SERIAL);
		*stateOf(q, K_QUEUE) = s;
	}
	static int logged;
	if (logged++ < 4) {
		sayc("newCommandQueue -> %p", q);
	}
	return q;
}

static id deviceNewQueue(id s, SEL c) { (void)c; return newQueue(s); }
static id deviceNewQueueN(id s, SEL c, uint64_t n) { (void)c; (void)n; return newQueue(s); }
static id deviceNewQueueD(id s, SEL c, id d) { (void)c; (void)d; return newQueue(s); }

static id
deviceNewBuffer(id s, SEL c, uint64_t length, uint64_t options)
{
	(void)s; (void)c;
	return bufferMake(length, options, NULL);
}

static id
deviceNewBufferBytes(id s, SEL c, const void *bytes, uint64_t length, uint64_t options)
{
	(void)s; (void)c;
	return bufferMake(length, options, bytes);
}

static id
deviceNewBufferNoCopy(id s, SEL c, void *bytes, uint64_t length, uint64_t options, void (^dealloc)(void *, NSUInteger))
{
	(void)s; (void)c; (void)dealloc;
	static int logged;
	if (logged++ < 2) {
		sayc("newBufferWithBytesNoCopy: copied (no user-page import yet; writes after this are not seen)");
	}
	return bufferMake(length, options, bytes);
}

/* -newTextureWithDescriptor:iosurface:plane: the window server's screens and layers */
static id
deviceNewSurfaceTexture(id self, SEL _cmd, id desc, IOSurfaceRef surf, uint64_t plane)
{
	(void)self; (void)_cmd;
	if (surf == NULL) {
		return nil;
	}
	struct texture *t = calloc(1, sizeof(*t));
	t->width = DESC(desc, width);
	t->height = DESC(desc, height);
	t->depth = 1;
	t->pixelFormat = DESC(desc, pixelFormat);
	t->type = DESC(desc, textureType);
	t->usage = DESC(desc, usage);
	t->storage = DESC(desc, storageMode);
	t->mips = 1;
	t->samples = 1;
	t->arrayLength = 1;
	t->bpp = bytesPerPixel(t->pixelFormat);
	t->surface = (IOSurfaceRef)CFRetain(surf);
	t->rowBytes = IOSurfaceGetBytesPerRowOfPlane(surf, plane);
	t->surfaceBase = IOSurfaceGetBaseAddressOfPlane(surf, plane);
	io_connect_t c = gpu();
	if (c != MACH_PORT_NULL && d2sgpu_import_surface(c, IOSurfaceGetID(surf), D2SGPU_BUF_GPU_WRITE, &t->b) != KERN_SUCCESS) {
		memset(&t->b, 0, sizeof(t->b));
	}
	static int logged;
	if (logged++ < 12) {
		sayc("newTexture over IOSurface %u plane %llu: %llux%llu fmt %llu row %llu gpu %#llx", IOSurfaceGetID(surf),
		    plane, t->width, t->height, t->pixelFormat, t->rowBytes, t->b.gpu_va);
	}
	id obj = class_createInstance(gTextureClass, 0);
	obj = ((id (*)(id, SEL))objc_msgSend)(obj, @selector(init));
	*stateOf(obj, K_TEXTURE) = t;
	return obj;
}

/*
 * State objects: Metal's own base classes keep the descriptor's values
 * (their -initWithDevice:...Descriptor:); ours only add the logged stub.
 * Pipelines hold their descriptor too, so the draw path can read the
 * vertex/fragment functions, formats and blending from them later.
 */
static Class gDepthClass, gSamplerClass, gRenderPipeClass, gComputePipeClass;

static id
deviceNewDepth(id self, SEL _cmd, id desc)
{
	(void)_cmd;
	id o = class_createInstance(gDepthClass, 0);
	return ((id (*)(id, SEL, id, id))objc_msgSend)(o, sel_registerName("initWithDevice:depthStencilDescriptor:"), self, desc);
}

static id
deviceNewSampler(id self, SEL _cmd, id desc)
{
	(void)_cmd;
	id o = class_createInstance(gSamplerClass, 0);
	return ((id (*)(id, SEL, id, id))objc_msgSend)(o, sel_registerName("initWithDevice:samplerDescriptor:"), self, desc);
}

static const char *
fnName(id fn)
{
	if (fn == nil) {
		return "-";
	}
	id n = ((id (*)(id, SEL))objc_msgSend)(fn, @selector(name));
	return n ? [n UTF8String] : "?";
}

static id
renderPipe(id self, id desc)
{
	id vf = ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("vertexFunction"));
	id ff = ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("fragmentFunction"));
	static int logged;
	if (logged++ < 40) {
		sayc("newRenderPipelineState: vertex %s fragment %s", fnName(vf), fnName(ff));
	}
	id o = class_createInstance(gRenderPipeClass, 0);
	o = ((id (*)(id, SEL, id, id))objc_msgSend)(o, sel_registerName("initWithDevice:pipelineStateDescriptor:"), self, desc);
	if (o != nil) {
		*stateOf(o, K_PIPE) = [desc copy];
	}
	return o;
}

static id
deviceNewRenderPipe(id s, SEL c, id d, id *err)
{
	(void)c;
	if (err) {
		*err = nil;
	}
	return renderPipe(s, d);
}

static id
deviceNewRenderPipeOpt(id s, SEL c, id d, uint64_t opt, id *refl, id *err)
{
	(void)c; (void)opt;
	if (refl) {
		*refl = nil;
	}
	if (err) {
		*err = nil;
	}
	return renderPipe(s, d);
}

static void
deviceNewRenderPipeAsync(id s, SEL c, id d, void (^done)(id, id))
{
	(void)c;
	id p = renderPipe(s, d);
	if (done) {
		done(p, nil);
	}
	[p release];
}

static id
deviceNewComputePipe(id self, SEL _cmd, id fn, id *err)
{
	(void)_cmd;
	if (err) {
		*err = nil;
	}
	sayc("newComputePipelineState: %s (no compute yet)", fnName(fn));
	id o = class_createInstance(gComputePipeClass, 0);
	return ((id (*)(id, SEL))objc_msgSend)(o, @selector(init));
}

/* ===== command buffers and encoders =====================================
 * Our own _MTLCommandBuffer subclass: commit runs on the queue's serial
 * dispatch queue (scheduled handlers, the recorded work, completed
 * handlers); waitUntilCompleted waits on a semaphore. The recorded work is
 * only clears for now (done on the CPU at endEncoding); draws are counted
 * and logged by pipeline name so the next step knows which shaders to make.
 */
struct cb {
	struct common c;
	id queue;			/* retained */
	NSMutableArray *completed, *scheduled;
	int status;			/* MTLCommandBufferStatus */
	BOOL committed;
	dispatch_semaphore_t done;
	int encoders, draws;
};

#define ENC_MAX_BUFS 16
#define ENC_MAX_TEX  8

typedef struct {
	double originX, originY, width, height, znear, zfar;
} D2SViewport;

typedef struct {
	uint64_t x, y, width, height;
} D2SScissor;

struct enc_slot {
	id buf;                         /* retained D2SMetalBuffer, or nil for inline bytes */
	uint64_t offset;
	void *bytes;                    /* malloc'd copy from set*Bytes:length:atIndex: */
	uint64_t length;
};

struct enc {
	struct common c;
	id cb;                          /* retained */
	int type;                       /* 0 render, 1 blit, 2 compute */
	int draws, pipeSets, ended, cleared;
	id pipeline;                    /* last set, retained */
	id color0;                      /* render target, retained */
	uint64_t load;
	double clear[4];
	int hasViewport, hasScissor;
	D2SViewport viewport;
	D2SScissor scissor;
	struct enc_slot vbuf[ENC_MAX_BUFS];
	struct enc_slot fbuf[ENC_MAX_BUFS];
	id vtex[ENC_MAX_TEX];
	id ftex[ENC_MAX_TEX];
	char seen[96];                  /* first pipeline names seen, for the log */
};

static struct cb *cbs(id o) { return (struct cb *)*stateOf(o, K_CB); }
static struct enc *encs(id o) { return (struct enc *)*stateOf(o, K_ENC); }

static id
queueCommandBuffer(id self, SEL _cmd)
{
	(void)_cmd;
	id o = class_createInstance(gCBClass, 0);
	o = ((id (*)(id, SEL))objc_msgSend)(o, @selector(init));
	struct cb *c = calloc(1, sizeof(*c));
	c->queue = [self retain];
	c->completed = [NSMutableArray new];
	c->scheduled = [NSMutableArray new];
	c->done = dispatch_semaphore_create(0);
	*stateOf(o, K_CB) = c;
	return [o autorelease];
}

static id queueCommandBufferD(id self, SEL _cmd, id d) { (void)d; return queueCommandBuffer(self, _cmd); }

static void
cbCommit(id self, SEL _cmd)
{
	(void)_cmd;
	struct cb *c = cbs(self);
	if (c == NULL || c->committed) {
		return;
	}
	c->committed = YES;
	c->status = 2;
	struct queue *q = *stateOf(c->queue, K_QUEUE);
	[self retain];
	dispatch_async(q->q, ^{
		c->status = 3;
		for (void (^h)(id) in c->scheduled) {
			h(self);
		}
		c->status = 4;
		for (void (^h)(id) in c->completed) {
			h(self);
		}
		dispatch_semaphore_signal(c->done);
		[self release];
	});
}

static void cbEnqueue(id self, SEL _cmd) { (void)self; (void)_cmd; }

static void
cbWait(id self, SEL _cmd)
{
	(void)_cmd;
	struct cb *c = cbs(self);
	if (c != NULL && c->committed) {
		dispatch_semaphore_wait(c->done, DISPATCH_TIME_FOREVER);
		dispatch_semaphore_signal(c->done);
	}
}

static void cbWaitScheduled(id self, SEL _cmd) { cbWait(self, _cmd); }

static void
cbAddCompleted(id self, SEL _cmd, void (^h)(id))
{
	(void)_cmd;
	struct cb *c = cbs(self);
	if (c != NULL && !c->committed && h != nil) {
		[c->completed addObject:[[h copy] autorelease]];
	}
}

static void
cbAddScheduled(id self, SEL _cmd, void (^h)(id))
{
	(void)_cmd;
	struct cb *c = cbs(self);
	if (c != NULL && !c->committed && h != nil) {
		[c->scheduled addObject:[[h copy] autorelease]];
	}
}

static uint64_t cbStatus(id self, SEL _cmd) { (void)_cmd; return cbs(self) ? (uint64_t)cbs(self)->status : 0; }
static id cbError(id self, SEL _cmd) { (void)self; (void)_cmd; return nil; }
static id cbQueue(id self, SEL _cmd) { (void)_cmd; return cbs(self)->queue; }
static double cbTime(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
static BOOL cbRetained(id self, SEL _cmd) { (void)self; (void)_cmd; return YES; }

static void
cbDealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct cb *c = cbs(self);
	if (c != NULL) {
		[c->queue release];
		[c->completed release];
		[c->scheduled release];
		[c->c.label release];
		free(c);
	}
	struct objc_super sup = { self, class_getSuperclass(gCBClass) };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(dealloc));
}

static id
makeEncoder(id cbo, Class cls, int type)
{
	id e = class_createInstance(cls, 0);
	e = ((id (*)(id, SEL))objc_msgSend)(e, @selector(init));
	struct enc *s = calloc(1, sizeof(*s));
	s->cb = [cbo retain];
	s->type = type;
	*stateOf(e, K_ENC) = s;
	cbs(cbo)->encoders++;
	return e;
}

typedef struct { double r, g, b, a; } D2SClear;

static id
cbRenderEncoder(id self, SEL _cmd, id desc)
{
	(void)_cmd;
	id e = makeEncoder(self, gRenderEncClass, 0);
	struct enc *s = encs(e);
	id arr = ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("colorAttachments"));
	id ca = ((id (*)(id, SEL, uint64_t))objc_msgSend)(arr, sel_registerName("objectAtIndexedSubscript:"), 0);
	if (ca != nil) {
		id t = ((id (*)(id, SEL))objc_msgSend)(ca, sel_registerName("texture"));
		s->color0 = [t retain];
		s->load = ((uint64_t (*)(id, SEL))objc_msgSend)(ca, sel_registerName("loadAction"));
		D2SClear cc = ((D2SClear (*)(id, SEL))objc_msgSend)(ca, sel_registerName("clearColor"));
		s->clear[0] = cc.r; s->clear[1] = cc.g; s->clear[2] = cc.b; s->clear[3] = cc.a;
	}
	return [e autorelease];
}

static id cbBlitEncoder(id self, SEL _cmd) { (void)_cmd; return [makeEncoder(self, gBlitEncClass, 1) autorelease]; }
static id cbBlitEncoderD(id self, SEL _cmd, id d) { (void)d; return cbBlitEncoder(self, _cmd); }
static id cbComputeEncoder(id self, SEL _cmd) { (void)_cmd; return [makeEncoder(self, gComputeEncClass, 2) autorelease]; }
static id cbComputeEncoderD(id self, SEL _cmd, id d) { (void)d; return cbComputeEncoder(self, _cmd); }
static id cbComputeEncoderT(id self, SEL _cmd, uint64_t t) { (void)t; return cbComputeEncoder(self, _cmd); }

static void
pipeNames(id pipe, char *out, size_t n)
{
	snprintf(out, n, "?");
	void **slot = stateOf(pipe, K_PIPE);
	id desc = slot ? (id)*slot : nil;
	if (desc != nil) {
		snprintf(out, n, "%s/%s", fnName(((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("vertexFunction"))),
		    fnName(((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("fragmentFunction"))));
	}
}

static void
encSetPipeline(id self, SEL _cmd, id pipe)
{
	(void)_cmd;
	struct enc *s = encs(self);
	s->pipeSets++;
	if (s->pipeline != pipe) {
		[s->pipeline release];
		s->pipeline = [pipe retain];
	}
	static int logged;
	if (logged < 60 && pipe != nil) {
		char nm[100];
		pipeNames(pipe, nm, sizeof(nm));
		if (strstr(s->seen, nm) == NULL) {
			size_t l = strlen(s->seen);
			snprintf(s->seen + l, sizeof(s->seen) - l, "%s ", nm);
			sayc("pipeline %s", nm);
			logged++;
		}
	}
}

static void
slotClear(struct enc_slot *sl)
{
	[sl->buf release];
	sl->buf = nil;
	sl->offset = 0;
	free(sl->bytes);
	sl->bytes = NULL;
	sl->length = 0;
}

static const uint8_t *
slotData(const struct enc_slot *sl, uint64_t *avail)
{
	*avail = 0;
	if (sl->bytes != NULL && sl->length > 0) {
		*avail = sl->length;
		return (const uint8_t *)sl->bytes;
	}
	if (sl->buf != nil && object_getClass(sl->buf) == gBufferClass) {
		struct buffer *b = buf(sl->buf);
		const uint8_t *base = (const uint8_t *)(b->plain ? b->plain : b->b.cpu);
		if (base != NULL && sl->offset < b->length) {
			*avail = b->length - sl->offset;
			return base + sl->offset;
		}
	}
	return NULL;
}

static void
encSetSlotBuf(struct enc_slot *slots, id b, uint64_t offset, uint64_t index)
{
	if (index >= ENC_MAX_BUFS) {
		return;
	}
	struct enc_slot *sl = &slots[index];
	free(sl->bytes);
	sl->bytes = NULL;
	sl->length = 0;
	if (sl->buf != b) {
		[sl->buf release];
		sl->buf = [b retain];
	}
	sl->offset = offset;
}

static void
encSetSlotOffset(struct enc_slot *slots, uint64_t offset, uint64_t index)
{
	if (index < ENC_MAX_BUFS) {
		slots[index].offset = offset;
	}
}

static void
encSetSlotBytes(struct enc_slot *slots, const void *bytes, uint64_t length, uint64_t index)
{
	if (index >= ENC_MAX_BUFS) {
		return;
	}
	struct enc_slot *sl = &slots[index];
	slotClear(sl);
	if (bytes != NULL && length > 0 && length <= 65536) {
		sl->bytes = malloc((size_t)length);
		if (sl->bytes != NULL) {
			memcpy(sl->bytes, bytes, (size_t)length);
			sl->length = length;
		}
	}
}

static void
encSetViewport(id self, SEL _cmd, D2SViewport vp)
{
	(void)_cmd;
	struct enc *s = encs(self);
	s->viewport = vp;
	s->hasViewport = 1;
}

static void
encSetViewports(id self, SEL _cmd, const D2SViewport *vps, uint64_t count)
{
	(void)_cmd;
	if (vps != NULL && count > 0) {
		encSetViewport(self, _cmd, vps[0]);
	}
}

static void
encSetScissor(id self, SEL _cmd, D2SScissor sc)
{
	(void)_cmd;
	struct enc *s = encs(self);
	s->scissor = sc;
	s->hasScissor = 1;
}

static void
encSetScissors(id self, SEL _cmd, const D2SScissor *scs, uint64_t count)
{
	(void)_cmd;
	if (scs != NULL && count > 0) {
		encSetScissor(self, _cmd, scs[0]);
	}
}

static void encSetVBuf(id self, SEL _cmd, id b, uint64_t off, uint64_t idx) { (void)_cmd; encSetSlotBuf(encs(self)->vbuf, b, off, idx); }
static void encSetVOff(id self, SEL _cmd, uint64_t off, uint64_t idx) { (void)_cmd; encSetSlotOffset(encs(self)->vbuf, off, idx); }
static void encSetVBytes(id self, SEL _cmd, const void *bytes, uint64_t len, uint64_t idx) { (void)_cmd; encSetSlotBytes(encs(self)->vbuf, bytes, len, idx); }
static void encSetVBufs(id self, SEL _cmd, const id *bufs, const uint64_t *offs, NSRange r)
{
	(void)_cmd;
	struct enc *s = encs(self);
	for (NSUInteger i = 0; i < r.length; i++) {
		encSetSlotBuf(s->vbuf, bufs ? bufs[i] : nil, offs ? offs[i] : 0, r.location + i);
	}
}

static void encSetFBuf(id self, SEL _cmd, id b, uint64_t off, uint64_t idx) { (void)_cmd; encSetSlotBuf(encs(self)->fbuf, b, off, idx); }
static void encSetFOff(id self, SEL _cmd, uint64_t off, uint64_t idx) { (void)_cmd; encSetSlotOffset(encs(self)->fbuf, off, idx); }
static void encSetFBytes(id self, SEL _cmd, const void *bytes, uint64_t len, uint64_t idx) { (void)_cmd; encSetSlotBytes(encs(self)->fbuf, bytes, len, idx); }
static void encSetFBufs(id self, SEL _cmd, const id *bufs, const uint64_t *offs, NSRange r)
{
	(void)_cmd;
	struct enc *s = encs(self);
	for (NSUInteger i = 0; i < r.length; i++) {
		encSetSlotBuf(s->fbuf, bufs ? bufs[i] : nil, offs ? offs[i] : 0, r.location + i);
	}
}

static void
encSetTex(id *arr, id t, uint64_t idx)
{
	if (idx >= ENC_MAX_TEX) {
		return;
	}
	if (arr[idx] != t) {
		[arr[idx] release];
		arr[idx] = [t retain];
	}
}

static void encSetVTex(id self, SEL _cmd, id t, uint64_t idx) { (void)_cmd; encSetTex(encs(self)->vtex, t, idx); }
static void encSetVTexs(id self, SEL _cmd, const id *ts, NSRange r)
{
	(void)_cmd;
	struct enc *s = encs(self);
	for (NSUInteger i = 0; i < r.length; i++) {
		encSetTex(s->vtex, ts ? ts[i] : nil, r.location + i);
	}
}

static void encSetFTex(id self, SEL _cmd, id t, uint64_t idx) { (void)_cmd; encSetTex(encs(self)->ftex, t, idx); }
static void encSetFTexs(id self, SEL _cmd, const id *ts, NSRange r)
{
	(void)_cmd;
	struct enc *s = encs(self);
	for (NSUInteger i = 0; i < r.length; i++) {
		encSetTex(s->ftex, ts ? ts[i] : nil, r.location + i);
	}
}

static void encNoopObj(id self, SEL _cmd, id a) { (void)self; (void)_cmd; (void)a; }
static void encNoopObjIdx(id self, SEL _cmd, id a, uint64_t i) { (void)self; (void)_cmd; (void)a; (void)i; }
static void encNoopObjsRng(id self, SEL _cmd, const id *a, NSRange r) { (void)self; (void)_cmd; (void)a; (void)r; }
static void encNoopU64(id self, SEL _cmd, uint64_t a) { (void)self; (void)_cmd; (void)a; }
static void encNoopU32(id self, SEL _cmd, uint32_t a) { (void)self; (void)_cmd; (void)a; }
static void encNoopBlend(id self, SEL _cmd, float r, float g, float b, float a) { (void)self; (void)_cmd; (void)r; (void)g; (void)b; (void)a; }

static float
d2sHalfToFloat(uint16_t h)
{
	uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
	uint32_t exp = (h >> 10) & 0x1fu;
	uint32_t mant = h & 0x3ffu;
	uint32_t f;
	if (exp == 0) {
		if (mant == 0) {
			f = sign;
		} else {
			exp = 113;
			while ((mant & 0x400u) == 0) {
				mant <<= 1;
				exp--;
			}
			f = sign | (exp << 23) | ((mant & 0x3ffu) << 13);
		}
	} else if (exp == 31) {
		f = sign | 0x7f800000u | (mant << 13);
	} else {
		f = sign | ((exp + 112) << 23) | (mant << 13);
	}
	float out;
	memcpy(&out, &f, 4);
	return out;
}

static int
d2sFloatFinite(float v)
{
	uint32_t u;
	memcpy(&u, &v, 4);
	return (u & 0x7f800000u) != 0x7f800000u;
}

static uint8_t
d2sClamp8(double v)
{
	if (v <= 0.0) return 0;
	if (v >= 1.0) return 255;
	return (uint8_t)(v * 255.0 + 0.5);
}

static void
fillRectColor(id texObj, uint64_t x0, uint64_t y0, uint64_t x1, uint64_t y1, const double c[4])
{
	if (texObj == nil || object_getClass(texObj) != gTextureClass) {
		return;
	}
	struct texture *t = tex_(texObj);
	if (t->bpp != 4 || t->rowBytes == 0) {
		return;
	}
	if (x1 > t->width) x1 = t->width;
	if (y1 > t->height) y1 = t->height;
	if (x0 >= x1 || y0 >= y1) {
		return;
	}
	uint8_t px[4];
	uint8_t r = d2sClamp8(c[0]), g = d2sClamp8(c[1]), b = d2sClamp8(c[2]), a = d2sClamp8(c[3]);
	if (t->pixelFormat == 80 || t->pixelFormat == 81) {             /* BGRA8 */
		px[0] = b; px[1] = g; px[2] = r; px[3] = a;
	} else if (t->pixelFormat == 70 || t->pixelFormat == 71) {      /* RGBA8 */
		px[0] = r; px[1] = g; px[2] = b; px[3] = a;
	} else {
		return;
	}
	uint32_t v;
	memcpy(&v, px, 4);
	uint8_t *base = texBase(t);
	for (uint64_t y = y0; y < y1; y++) {
		uint32_t *row = (uint32_t *)(base + y * t->rowBytes);
		for (uint64_t x = x0; x < x1; x++) {
			row[x] = v;
		}
	}
}

static void
fillColor(id texObj, const double c[4])
{
	if (texObj == nil || object_getClass(texObj) != gTextureClass) {
		return;
	}
	struct texture *t = tex_(texObj);
	fillRectColor(texObj, 0, 0, t->width, t->height, c);
}

static void
encEnsureCleared(struct enc *s)
{
	if (s->type == 0 && s->color0 != nil && s->load == 2 && !s->cleared) {
		fillColor(s->color0, s->clear);
		s->cleared = 1;
	}
}

static int
tryDecodeColor(const uint8_t *data, uint64_t len, double out[4], const char **how)
{
	if (data == NULL || len < 8) {
		return 0;
	}
	if (len >= 16) {
		float f[4];
		memcpy(f, data, 16);
		if (d2sFloatFinite(f[0]) && d2sFloatFinite(f[1]) && d2sFloatFinite(f[2]) && d2sFloatFinite(f[3]) &&
		    f[0] >= 0.0f && f[0] <= 1.0f && f[1] >= 0.0f && f[1] <= 1.0f &&
		    f[2] >= 0.0f && f[2] <= 1.0f && f[3] > 0.0f && f[3] <= 1.0f &&
		    (f[0] > 0.0f || f[1] > 0.0f || f[2] > 0.0f || f[3] > 0.0f)) {
			out[0] = f[0]; out[1] = f[1]; out[2] = f[2]; out[3] = f[3];
			*how = "f32x4";
			return 1;
		}
	}
	uint16_t h[4];
	memcpy(h, data, 8);
	float hf[4] = { d2sHalfToFloat(h[0]), d2sHalfToFloat(h[1]), d2sHalfToFloat(h[2]), d2sHalfToFloat(h[3]) };
	if (d2sFloatFinite(hf[0]) && d2sFloatFinite(hf[1]) && d2sFloatFinite(hf[2]) && d2sFloatFinite(hf[3]) &&
	    hf[0] >= 0.0f && hf[0] <= 1.0f && hf[1] >= 0.0f && hf[1] <= 1.0f &&
	    hf[2] >= 0.0f && hf[2] <= 1.0f && hf[3] > 0.0f && hf[3] <= 1.0f) {
		out[0] = hf[0]; out[1] = hf[1]; out[2] = hf[2]; out[3] = hf[3];
		*how = "f16x4";
		return 1;
	}
	return 0;
}

static void
logSlots(const char *tag, const struct enc_slot *slots)
{
	for (int i = 0; i < 8; i++) {
		uint64_t len = 0;
		const uint8_t *d = slotData(&slots[i], &len);
		if (d == NULL) {
			continue;
		}
		uint32_t w[4] = { 0, 0, 0, 0 };
		size_t cp = len < 16 ? (size_t)len : 16;
		memcpy(w, d, cp);
		sayc("  %s[%d] len=%llu %08x %08x %08x %08x", tag, i, (unsigned long long)len, w[0], w[1], w[2], w[3]);
	}
}

static void
encExecuteDraw(struct enc *s, const char *kind, uint64_t prim, uint64_t count, int indexed, uint64_t idxType, uint64_t idxOff)
{
	s->draws++;
	encEnsureCleared(s);
	if (s->color0 == nil || object_getClass(s->color0) != gTextureClass) {
		return;
	}
	struct texture *t = tex_(s->color0);
	uint64_t x0 = 0, y0 = 0, x1 = t->width, y1 = t->height;
	if (s->hasViewport && s->viewport.width > 0 && s->viewport.height > 0) {
		uint64_t vx0 = s->viewport.originX > 0 ? (uint64_t)s->viewport.originX : 0;
		uint64_t vy0 = s->viewport.originY > 0 ? (uint64_t)s->viewport.originY : 0;
		uint64_t vx1 = (uint64_t)(s->viewport.originX + s->viewport.width + 0.5);
		uint64_t vy1 = (uint64_t)(s->viewport.originY + s->viewport.height + 0.5);
		if (vx0 > x0) x0 = vx0;
		if (vy0 > y0) y0 = vy0;
		if (vx1 < x1) x1 = vx1;
		if (vy1 < y1) y1 = vy1;
	}
	if (s->hasScissor) {
		uint64_t sx0 = s->scissor.x, sy0 = s->scissor.y;
		uint64_t sx1 = sx0 + s->scissor.width, sy1 = sy0 + s->scissor.height;
		if (sx0 > x0) x0 = sx0;
		if (sy0 > y0) y0 = sy0;
		if (sx1 < x1) x1 = sx1;
		if (sy1 < y1) y1 = sy1;
	}

	double col[4] = { 0, 0, 0, 0 };
	const char *how = NULL;
	int colSlot = -1;
	for (int i = 0; i < 4 && how == NULL; i++) {
		uint64_t flen = 0;
		const uint8_t *fd = slotData(&s->fbuf[i], &flen);
		if (tryDecodeColor(fd, flen, col, &how)) {
			colSlot = i;
		}
	}

	static int drawLogged;
	if (drawLogged++ < 16) {
		char nm[80];
		if (s->pipeline != nil) {
			pipeNames(s->pipeline, nm, sizeof(nm));
		} else {
			snprintf(nm, sizeof(nm), "-");
		}
		sayc("draw %s p=%llu n=%llu idx=%d/%llu+%llu rect=%llu,%llu..%llu,%llu pipe=%s",
		    kind, (unsigned long long)prim, (unsigned long long)count, indexed,
		    (unsigned long long)idxType, (unsigned long long)idxOff,
		    (unsigned long long)x0, (unsigned long long)y0,
		    (unsigned long long)x1, (unsigned long long)y1, nm);
		logSlots("vb", s->vbuf);
		logSlots("fb", s->fbuf);
		if (how != NULL) {
			sayc("  fill fb[%d] (%s) rgba=%.2f,%.2f,%.2f,%.2f", colSlot, how, col[0], col[1], col[2], col[3]);
		}
	}

	if (how != NULL) {
		fillRectColor(s->color0, x0, y0, x1, y1, col);
	}
}

static void
encDraw(id self, SEL _cmd, uint64_t type, uint64_t start, uint64_t count)
{
	(void)_cmd; (void)start;
	encExecuteDraw(encs(self), "prim", type, count, 0, 0, 0);
}

static void
encDrawInst(id self, SEL _cmd, uint64_t type, uint64_t start, uint64_t count, uint64_t inst)
{
	(void)_cmd; (void)start; (void)inst;
	encExecuteDraw(encs(self), "primI", type, count, 0, 0, 0);
}

static void
encDrawInstBase(id self, SEL _cmd, uint64_t type, uint64_t start, uint64_t count, uint64_t inst, uint64_t baseInst)
{
	(void)_cmd; (void)start; (void)inst; (void)baseInst;
	encExecuteDraw(encs(self), "primIB", type, count, 0, 0, 0);
}

static void
encDrawIndexed(id self, SEL _cmd, uint64_t type, uint64_t count, uint64_t idxType, id idxBuf, uint64_t idxOff)
{
	(void)_cmd; (void)idxBuf;
	encExecuteDraw(encs(self), "idx", type, count, 1, idxType, idxOff);
}

static void
encDrawIndexedInst(id self, SEL _cmd, uint64_t type, uint64_t count, uint64_t idxType, id idxBuf, uint64_t idxOff, uint64_t inst)
{
	(void)_cmd; (void)idxBuf; (void)inst;
	encExecuteDraw(encs(self), "idxI", type, count, 1, idxType, idxOff);
}

static void
encDrawIndexedInstBase(id self, SEL _cmd, uint64_t type, uint64_t count, uint64_t idxType, id idxBuf, uint64_t idxOff,
    uint64_t inst, int64_t baseVert, uint64_t baseInst)
{
	(void)_cmd; (void)idxBuf; (void)inst; (void)baseVert; (void)baseInst;
	encExecuteDraw(encs(self), "idxIB", type, count, 1, idxType, idxOff);
}

static void
encEnd(id self, SEL _cmd)
{
	(void)_cmd;
	struct enc *s = encs(self);
	if (s == NULL || s->ended) {
		return;
	}
	s->ended = 1;
	encEnsureCleared(s);
	static int logged;
	if (logged++ < 40) {
		struct texture *t = s->color0 && object_getClass(s->color0) == gTextureClass ? tex_(s->color0) : NULL;
		sayc("encoder %d ended: target %llux%llu fmt %llu load %llu clear %.2f,%.2f,%.2f,%.2f draws %d pipes %d",
		    s->type, t ? t->width : 0, t ? t->height : 0, t ? t->pixelFormat : 0, (unsigned long long)s->load,
		    s->clear[0], s->clear[1], s->clear[2], s->clear[3], s->draws, s->pipeSets);
	}
	cbs(s->cb)->draws += s->draws;
}

static id encCommandBuffer(id self, SEL _cmd) { (void)_cmd; return encs(self)->cb; }

static void
encDealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct enc *s = encs(self);
	if (s != NULL) {
		for (int i = 0; i < ENC_MAX_BUFS; i++) {
			slotClear(&s->vbuf[i]);
			slotClear(&s->fbuf[i]);
		}
		for (int i = 0; i < ENC_MAX_TEX; i++) {
			[s->vtex[i] release];
			[s->ftex[i] release];
		}
		[s->cb release];
		[s->pipeline release];
		[s->color0 release];
		[s->c.label release];
		free(s);
	}
	struct objc_super sup = { self, class_getSuperclass(object_getClass(self)) };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(dealloc));
}

static void
addEncoderMethods(Class c)
{
	class_addMethod(c, sel_registerName("endEncoding"), (IMP)encEnd, "v@:");
	class_addMethod(c, sel_registerName("commandBuffer"), (IMP)encCommandBuffer, "@@:");
	class_addMethod(c, @selector(device), (IMP)objDevice, "@@:");
	class_addMethod(c, @selector(label), (IMP)labelGet, "@@:");
	class_addMethod(c, sel_registerName("setLabel:"), (IMP)labelSet, "v@:@");
	class_addMethod(c, @selector(dealloc), (IMP)encDealloc, "v@:");
}

__attribute__((constructor)) static void
d2sMetalLoad(void)
{
	const char *prog = getprogname();
	if (getenv("D2SMETAL") == NULL) {
		sayc("loaded in %s without D2SMETAL=1: no device registered", prog ? prog : "?");
		return;
	}
	gBase = objc_getClass("_MTLDevice");
	if (gBase == Nil) {
		sayc("no _MTLDevice on this system");
		return;
	}
	/* the public protocols compiled in from the SDK headers: the on-device Metal binary has no runtime
	 * copy of some (MTLRenderCommandEncoder, MTLBlitCommandEncoder, ...), and the stub needs their selectors */
	Protocol *extra[] = { @protocol(MTLRenderCommandEncoder), @protocol(MTLBlitCommandEncoder),
		@protocol(MTLComputeCommandEncoder), @protocol(MTLCommandEncoder), @protocol(MTLParallelRenderCommandEncoder),
		@protocol(MTLCommandBuffer), @protocol(MTLCommandQueue), @protocol(MTLTexture), @protocol(MTLBuffer),
		@protocol(MTLResource), @protocol(MTLRenderPipelineState), @protocol(MTLComputePipelineState),
		@protocol(MTLDepthStencilState), @protocol(MTLSamplerState), @protocol(MTLDevice), @protocol(MTLLibrary),
		@protocol(MTLFunction), @protocol(MTLFence), @protocol(MTLEvent), @protocol(MTLSharedEvent) };
	for (size_t i = 0; i < sizeof(extra) / sizeof(extra[0]) && gNProtocols < MAX_PROTOCOLS; i++) {
		gProtocols[gNProtocols++] = extra[i];
	}
	addProtocolFamily("MTLDevice");
	addProtocolFamily("MTLBuffer");
	addProtocolFamily("MTLResource");
	addProtocolFamily("MTLTexture");
	addProtocolFamily("MTLCommandQueue");
	addProtocolFamily("MTLAllocation");

	/* command queue: Metal's own, with our stub for what it asks of us */
	static const char *const qp[] = { "MTLCommandQueue", "MTLCommandQueueSPI", NULL };
	gQueueClass = makeClass("D2SMetalCommandQueue", "_MTLCommandQueue", qp, K_QUEUE);
	if (gQueueClass != Nil) {
		class_addMethod(gQueueClass, @selector(device), (IMP)objDevice, "@@:");
		class_addMethod(gQueueClass, @selector(label), (IMP)labelGet, "@@:");
		class_addMethod(gQueueClass, sel_registerName("setLabel:"), (IMP)labelSet, "v@:@");
		class_addMethod(gQueueClass, sel_registerName("commandBuffer"), (IMP)queueCommandBuffer, "@@:");
		class_addMethod(gQueueClass, sel_registerName("commandBufferWithUnretainedReferences"), (IMP)queueCommandBuffer, "@@:");
		class_addMethod(gQueueClass, sel_registerName("commandBufferWithDescriptor:"), (IMP)queueCommandBufferD, "@@:@");
		finishClass(gQueueClass, K_QUEUE);
	}

	static const char *const bp[] = { "MTLBuffer", "MTLBufferSPI", "MTLResource", "MTLResourceSPI", NULL };
	gBufferClass = makeClass("D2SMetalBuffer", "_MTLResource", bp, K_BUFFER);
	if (gBufferClass != Nil) {
		class_addMethod(gBufferClass, @selector(contents), (IMP)bufferContents, "^v@:");
		class_addMethod(gBufferClass, @selector(length), (IMP)bufferLength, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("gpuAddress"), (IMP)bufferGPUAddress, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("resourceOptions"), (IMP)bufferOptions, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("storageMode"), (IMP)bufferStorageMode, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("cpuCacheMode"), (IMP)bufferCacheMode, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("didModifyRange:"), (IMP)nothingRange, "v@:{_NSRange=QQ}");
		class_addMethod(gBufferClass, @selector(device), (IMP)objDevice, "@@:");
		class_addMethod(gBufferClass, @selector(label), (IMP)labelGet, "@@:");
		class_addMethod(gBufferClass, sel_registerName("setLabel:"), (IMP)labelSet, "v@:@");
		class_addMethod(gBufferClass, @selector(dealloc), (IMP)bufferDealloc, "v@:");
		finishClass(gBufferClass, K_BUFFER);
	}

	static const char *const tp[] = { "MTLTexture", "MTLTextureSPI", "MTLTextureImplementation", "MTLResource",
		                          "MTLResourceSPI", NULL };
	gTextureClass = makeClass("D2SMetalTexture", "_MTLResource", tp, K_TEXTURE);
	if (gTextureClass != Nil) {
		Class t = gTextureClass;
		class_addMethod(t, sel_registerName("width"), (IMP)tex_width, "Q@:");
		class_addMethod(t, sel_registerName("height"), (IMP)tex_height, "Q@:");
		class_addMethod(t, sel_registerName("depth"), (IMP)tex_depth, "Q@:");
		class_addMethod(t, sel_registerName("pixelFormat"), (IMP)tex_pixelFormat, "Q@:");
		class_addMethod(t, sel_registerName("textureType"), (IMP)tex_type, "Q@:");
		class_addMethod(t, sel_registerName("usage"), (IMP)tex_usage, "Q@:");
		class_addMethod(t, sel_registerName("storageMode"), (IMP)tex_storage, "Q@:");
		class_addMethod(t, sel_registerName("mipmapLevelCount"), (IMP)tex_mips, "Q@:");
		class_addMethod(t, sel_registerName("sampleCount"), (IMP)tex_samples, "Q@:");
		class_addMethod(t, sel_registerName("arrayLength"), (IMP)tex_array, "Q@:");
		class_addMethod(t, sel_registerName("gpuAddress"), (IMP)tex_gpu, "Q@:");
		class_addMethod(t, sel_registerName("rowBytes"), (IMP)tex_rowBytes, "Q@:");
		class_addMethod(t, sel_registerName("protectionOptions"), (IMP)tex_protection, "Q@:");
		class_addMethod(t, sel_registerName("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), (IMP)texReplace,
		    "v@:{?={?=QQQ}{?=QQQ}}Q^vQ");
		class_addMethod(t, sel_registerName("replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:bytesPerImage:"),
		    (IMP)texReplace6, "v@:{?={?=QQQ}{?=QQQ}}QQ^vQQ");
		class_addMethod(t, sel_registerName("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), (IMP)texGet,
		    "v@:^vQ{?={?=QQQ}{?=QQQ}}Q");
		class_addMethod(t, sel_registerName("getBytes:bytesPerRow:bytesPerImage:fromRegion:mipmapLevel:slice:"),
		    (IMP)texGet6, "v@:^vQQ{?={?=QQQ}{?=QQQ}}QQ");
		class_addMethod(t, @selector(device), (IMP)objDevice, "@@:");
		class_addMethod(t, @selector(label), (IMP)labelGet, "@@:");
		class_addMethod(t, sel_registerName("setLabel:"), (IMP)labelSet, "v@:@");
		class_addMethod(t, @selector(dealloc), (IMP)textureDealloc, "v@:");
		finishClass(t, K_TEXTURE);
	}

	static const char *const dsp[] = { "MTLDepthStencilState", "MTLDepthStencilStateSPI", NULL };
	if ((gDepthClass = makeClass("D2SMetalDepthStencilState", "_MTLDepthStencilState", dsp, 0)) != Nil) {
		objc_registerClassPair(gDepthClass);
	}
	static const char *const ssp[] = { "MTLSamplerState", "MTLSamplerStateSPI", NULL };
	if ((gSamplerClass = makeClass("D2SMetalSamplerState", "_MTLSamplerState", ssp, 0)) != Nil) {
		objc_registerClassPair(gSamplerClass);
	}
	static const char *const rpp[] = { "MTLRenderPipelineState", "MTLRenderPipelineStateSPI", NULL };
	if ((gRenderPipeClass = makeClass("D2SMetalRenderPipelineState", "_MTLRenderPipelineState", rpp, K_PIPE)) != Nil) {
		finishClass(gRenderPipeClass, K_PIPE);
	}
	static const char *const cpp[] = { "MTLComputePipelineState", "MTLComputePipelineStateSPI", NULL };
	if ((gComputePipeClass = makeClass("D2SMetalComputePipelineState", "_MTLComputePipelineState", cpp, 0)) != Nil) {
		objc_registerClassPair(gComputePipeClass);
	}
	addProtocolFamily("MTLCommandBuffer");
	addProtocolFamily("MTLCommandEncoder");
	addProtocolFamily("MTLRenderCommandEncoder");
	addProtocolFamily("MTLBlitCommandEncoder");
	addProtocolFamily("MTLComputeCommandEncoder");
	static const char *const cbp[] = { "MTLCommandBuffer", "MTLCommandBufferSPI", NULL };
	if ((gCBClass = makeClass("D2SMetalCommandBuffer", "_MTLCommandBuffer", cbp, K_CB)) != Nil) {
		Class c = gCBClass;
		class_addMethod(c, sel_registerName("commit"), (IMP)cbCommit, "v@:");
		class_addMethod(c, sel_registerName("enqueue"), (IMP)cbEnqueue, "v@:");
		class_addMethod(c, sel_registerName("waitUntilCompleted"), (IMP)cbWait, "v@:");
		class_addMethod(c, sel_registerName("waitUntilScheduled"), (IMP)cbWaitScheduled, "v@:");
		class_addMethod(c, sel_registerName("addCompletedHandler:"), (IMP)cbAddCompleted, "v@:@?");
		class_addMethod(c, sel_registerName("addScheduledHandler:"), (IMP)cbAddScheduled, "v@:@?");
		class_addMethod(c, sel_registerName("status"), (IMP)cbStatus, "Q@:");
		class_addMethod(c, sel_registerName("error"), (IMP)cbError, "@@:");
		class_addMethod(c, sel_registerName("commandQueue"), (IMP)cbQueue, "@@:");
		class_addMethod(c, @selector(device), (IMP)objDevice, "@@:");
		class_addMethod(c, @selector(label), (IMP)labelGet, "@@:");
		class_addMethod(c, sel_registerName("setLabel:"), (IMP)labelSet, "v@:@");
		class_addMethod(c, sel_registerName("retainedReferences"), (IMP)cbRetained, "B@:");
		class_addMethod(c, sel_registerName("GPUStartTime"), (IMP)cbTime, "d@:");
		class_addMethod(c, sel_registerName("GPUEndTime"), (IMP)cbTime, "d@:");
		class_addMethod(c, sel_registerName("kernelStartTime"), (IMP)cbTime, "d@:");
		class_addMethod(c, sel_registerName("kernelEndTime"), (IMP)cbTime, "d@:");
		class_addMethod(c, sel_registerName("renderCommandEncoderWithDescriptor:"), (IMP)cbRenderEncoder, "@@:@");
		class_addMethod(c, sel_registerName("blitCommandEncoder"), (IMP)cbBlitEncoder, "@@:");
		class_addMethod(c, sel_registerName("blitCommandEncoderWithDescriptor:"), (IMP)cbBlitEncoderD, "@@:@");
		class_addMethod(c, sel_registerName("computeCommandEncoder"), (IMP)cbComputeEncoder, "@@:");
		class_addMethod(c, sel_registerName("computeCommandEncoderWithDescriptor:"), (IMP)cbComputeEncoderD, "@@:@");
		class_addMethod(c, sel_registerName("computeCommandEncoderWithDispatchType:"), (IMP)cbComputeEncoderT, "@@:Q");
		class_addMethod(c, @selector(dealloc), (IMP)cbDealloc, "v@:");
		finishClass(c, K_CB);
	}
	static const char *const rep_[] = { "MTLRenderCommandEncoder", "MTLCommandEncoder", NULL };
	if ((gRenderEncClass = makeClass("D2SMetalRenderEncoder", "_MTLCommandEncoder", rep_, K_ENC)) != Nil) {
		Class r = gRenderEncClass;
		addEncoderMethods(r);
		class_addMethod(r, sel_registerName("setRenderPipelineState:"), (IMP)encSetPipeline, "v@:@");
		class_addMethod(r, sel_registerName("setViewport:"), (IMP)encSetViewport, "v@:{?=dddddd}");
		class_addMethod(r, sel_registerName("setViewports:count:"), (IMP)encSetViewports, "v@:r^{?=dddddd}Q");
		class_addMethod(r, sel_registerName("setScissorRect:"), (IMP)encSetScissor, "v@:{?=QQQQ}");
		class_addMethod(r, sel_registerName("setScissorRects:count:"), (IMP)encSetScissors, "v@:r^{?=QQQQ}Q");
		class_addMethod(r, sel_registerName("setVertexBuffer:offset:atIndex:"), (IMP)encSetVBuf, "v@:@QQ");
		class_addMethod(r, sel_registerName("setVertexBufferOffset:atIndex:"), (IMP)encSetVOff, "v@:QQ");
		class_addMethod(r, sel_registerName("setVertexBytes:length:atIndex:"), (IMP)encSetVBytes, "v@:r^vQQ");
		class_addMethod(r, sel_registerName("setVertexBuffers:offsets:withRange:"), (IMP)encSetVBufs, "v@:r^@r^Q{_NSRange=QQ}");
		class_addMethod(r, sel_registerName("setFragmentBuffer:offset:atIndex:"), (IMP)encSetFBuf, "v@:@QQ");
		class_addMethod(r, sel_registerName("setFragmentBufferOffset:atIndex:"), (IMP)encSetFOff, "v@:QQ");
		class_addMethod(r, sel_registerName("setFragmentBytes:length:atIndex:"), (IMP)encSetFBytes, "v@:r^vQQ");
		class_addMethod(r, sel_registerName("setFragmentBuffers:offsets:withRange:"), (IMP)encSetFBufs, "v@:r^@r^Q{_NSRange=QQ}");
		class_addMethod(r, sel_registerName("setVertexTexture:atIndex:"), (IMP)encSetVTex, "v@:@Q");
		class_addMethod(r, sel_registerName("setVertexTextures:withRange:"), (IMP)encSetVTexs, "v@:r^@{_NSRange=QQ}");
		class_addMethod(r, sel_registerName("setFragmentTexture:atIndex:"), (IMP)encSetFTex, "v@:@Q");
		class_addMethod(r, sel_registerName("setFragmentTextures:withRange:"), (IMP)encSetFTexs, "v@:r^@{_NSRange=QQ}");
		class_addMethod(r, sel_registerName("setFragmentSamplerState:atIndex:"), (IMP)encNoopObjIdx, "v@:@Q");
		class_addMethod(r, sel_registerName("setFragmentSamplerStates:withRange:"), (IMP)encNoopObjsRng, "v@:r^@{_NSRange=QQ}");
		class_addMethod(r, sel_registerName("setVertexSamplerState:atIndex:"), (IMP)encNoopObjIdx, "v@:@Q");
		class_addMethod(r, sel_registerName("setVertexSamplerStates:withRange:"), (IMP)encNoopObjsRng, "v@:r^@{_NSRange=QQ}");
		class_addMethod(r, sel_registerName("setDepthStencilState:"), (IMP)encNoopObj, "v@:@");
		class_addMethod(r, sel_registerName("setCullMode:"), (IMP)encNoopU64, "v@:Q");
		class_addMethod(r, sel_registerName("setFrontFacingWinding:"), (IMP)encNoopU64, "v@:Q");
		class_addMethod(r, sel_registerName("setTriangleFillMode:"), (IMP)encNoopU64, "v@:Q");
		class_addMethod(r, sel_registerName("setBlendColorRed:green:blue:alpha:"), (IMP)encNoopBlend, "v@:ffff");
		class_addMethod(r, sel_registerName("setStencilReferenceValue:"), (IMP)encNoopU32, "v@:I");
		class_addMethod(r, sel_registerName("drawPrimitives:vertexStart:vertexCount:"), (IMP)encDraw, "v@:QQQ");
		class_addMethod(r, sel_registerName("drawPrimitives:vertexStart:vertexCount:instanceCount:"), (IMP)encDrawInst, "v@:QQQQ");
		class_addMethod(r, sel_registerName("drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:"), (IMP)encDrawInstBase, "v@:QQQQQ");
		class_addMethod(r, sel_registerName("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:"), (IMP)encDrawIndexed, "v@:QQQ@Q");
		class_addMethod(r, sel_registerName("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:"), (IMP)encDrawIndexedInst, "v@:QQQ@QQ");
		class_addMethod(r, sel_registerName("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:"), (IMP)encDrawIndexedInstBase, "v@:QQQ@QQqQ");
		finishClass(r, K_ENC);
	}
	static const char *const bep[] = { "MTLBlitCommandEncoder", "MTLCommandEncoder", NULL };
	if ((gBlitEncClass = makeClass("D2SMetalBlitEncoder", "_MTLCommandEncoder", bep, K_ENC)) != Nil) {
		addEncoderMethods(gBlitEncClass);
		objc_registerClassPair(gBlitEncClass);
	}
	static const char *const cep[] = { "MTLComputeCommandEncoder", "MTLCommandEncoder", NULL };
	if ((gComputeEncClass = makeClass("D2SMetalComputeEncoder", "_MTLCommandEncoder", cep, K_ENC)) != Nil) {
		addEncoderMethods(gComputeEncClass);
		objc_registerClassPair(gComputeEncClass);
	}
	addProtocolFamily("MTLDepthStencil");
	addProtocolFamily("MTLSampler");
	addProtocolFamily("MTLRenderPipeline");
	addProtocolFamily("MTLComputePipeline");

	Class cls = objc_allocateClassPair(gBase, "D2SMetalDevice", 0);
	if (cls == Nil) {
		sayc("could not make D2SMetalDevice");
		return;
	}
	static const char *const dp[] = { "MTLDevice", "MTLDeviceSPI", NULL };
	for (int i = 0; dp[i] != NULL; i++) {
		Protocol *p = objc_getProtocol(dp[i]);
		if (p != NULL) {
			class_addProtocol(cls, p);
		}
	}
	class_addMethod(cls, sel_registerName("initWithAcceleratorPort:"), (IMP)deviceInit, "@@:I");
	class_addMethod(cls, @selector(name), (IMP)deviceName, "@@:");
	class_addMethod(cls, sel_registerName("registryID"), (IMP)deviceRegistryID, "Q@:");
	class_addMethod(cls, sel_registerName("maxBufferLength"), (IMP)deviceMaxBufferLength, "Q@:");
	class_addMethod(cls, sel_registerName("featureProfile"), (IMP)deviceFeatureProfile, "Q@:");
	class_addMethod(cls, sel_registerName("targetDeviceInfo"), (IMP)deviceTargetInfo, "r^{MTLTargetDeviceArch=QI*}16@0:8");
	class_addMethod(cls, sel_registerName("hasUnifiedMemory"), (IMP)deviceYes, "B@:");
	class_addMethod(cls, sel_registerName("isLowPower"), (IMP)deviceYes, "B@:");
	class_addMethod(cls, sel_registerName("isHeadless"), (IMP)deviceNo, "B@:");
	class_addMethod(cls, sel_registerName("isRemovable"), (IMP)deviceNo, "B@:");
	class_addMethod(cls, sel_registerName("recommendedMaxWorkingSetSize"), (IMP)deviceWorkingSet, "Q@:");
	class_addMethod(cls, sel_registerName("supportsFamily:"), (IMP)deviceSupportsFamily, "B@:q");
	class_addMethod(cls, sel_registerName("supportsFeatureSet:"), (IMP)deviceSupportsFeatureSet, "B@:Q");
	class_addMethod(cls, sel_registerName("supportsTextureSampleCount:"), (IMP)deviceSampleCount, "B@:Q");
	class_addMethod(cls, sel_registerName("newCommandQueue"), (IMP)deviceNewQueue, "@@:");
	class_addMethod(cls, sel_registerName("newCommandQueueWithMaxCommandBufferCount:"), (IMP)deviceNewQueueN, "@@:Q");
	class_addMethod(cls, sel_registerName("newCommandQueueWithDescriptor:"), (IMP)deviceNewQueueD, "@@:@");
	class_addMethod(cls, sel_registerName("newBufferWithLength:options:"), (IMP)deviceNewBuffer, "@@:QQ");
	class_addMethod(cls, sel_registerName("newBufferWithBytes:length:options:"), (IMP)deviceNewBufferBytes, "@@:^vQQ");
	class_addMethod(cls, sel_registerName("newBufferWithBytesNoCopy:length:options:deallocator:"),
	    (IMP)deviceNewBufferNoCopy, "@@:^vQQ@?");
	class_addMethod(cls, sel_registerName("newTextureWithDescriptor:"), (IMP)deviceNewTexture, "@@:@");
	class_addMethod(cls, sel_registerName("newTextureWithDescriptor:iosurface:plane:"), (IMP)deviceNewSurfaceTexture, "@@:@^{__IOSurface=}Q");
	class_addMethod(cls, sel_registerName("newDepthStencilStateWithDescriptor:"), (IMP)deviceNewDepth, "@@:@");
	class_addMethod(cls, sel_registerName("newSamplerStateWithDescriptor:"), (IMP)deviceNewSampler, "@@:@");
	class_addMethod(cls, sel_registerName("newRenderPipelineStateWithDescriptor:error:"), (IMP)deviceNewRenderPipe, "@@:@^@");
	class_addMethod(cls, sel_registerName("newRenderPipelineStateWithDescriptor:options:reflection:error:"),
	    (IMP)deviceNewRenderPipeOpt, "@@:@Q^@^@");
	class_addMethod(cls, sel_registerName("newRenderPipelineStateWithDescriptor:completionHandler:"),
	    (IMP)deviceNewRenderPipeAsync, "v@:@@?");
	class_addMethod(cls, sel_registerName("newComputePipelineStateWithFunction:error:"), (IMP)deviceNewComputePipe, "@@:@^@");
	class_addMethod(cls, @selector(methodSignatureForSelector:), (IMP)stubSignature, "@@::");
	class_addMethod(cls, @selector(forwardInvocation:), (IMP)stubForward, "v@:@");
	objc_registerClassPair(cls);
	sayc("loaded in %s: D2SMetalDevice registered (queue %s, buffer %s, texture %s, %d protocols)", prog ? prog : "?",
	    gQueueClass ? "yes" : "no", gBufferClass ? "yes" : "no", gTextureClass ? "yes" : "no", gNProtocols);
}


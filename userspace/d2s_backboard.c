/* SPDX-License-Identifier: MIT-0
 * d2s_backboard.c: backboardd & containermanagerd GPU/Metal/OpenGL ES + orientation helper
 * for Samsung Galaxy Note10+ (SM-N975F/DS, d2s, Exynos 9825) running iOS 16.5 (20F66, iPhone10,3).
 *
 * Adapted from Scion-Project's userland/src/inject.c (MIT-0) and d2s_metal_plugin.m (BSD-2-Clause):
 *   1. In containermanagerd / containermanagerd_system:
 *      Answers NO to +[MCMUserIdentityCache personasAreSupported] so container setup does not stall 20 s.
 *   2. In backboardd (CoreAnimation WindowServer, 20F66 iPhone10,3 dyld shared cache):
 *      - Loads /usr/local/lib/d2s-metal/libhakios.gl.dylib (Mesa 25.0.7 Panfrost OpenGL ES 3.1 on Mali-G76)
 *        whenever HakiosMali is active in IOKit (unless gl=0).
 *      - Installs the 20F66 CA::WindowServer / CA::OGL::GLESContext vtable hooks (with exact unslid address
 *        verification before touching any page) + "sb3" shadow blur shader fallback.
 *      - Keeps CoreAnimation on OpenGL ES (Panfrost 60 FPS) when camtl=0 or if Metal-on-Vulkan did not open
 *        for the window server; allows full Metal compositor when camtl=1 or HakiosMetalVK opened cleanly!
 *      - Hooks CMDeviceOrientationManager to poll kern.d2s_orientation (from BCM4775B1 SensorHub / sysctl).
 *      - Note: Does NOT create virtual userland HID services because d2s kernel SweetHID already drives
 *        native IOHIDEventService for S6SY771 multitouch, Wacom S-Pen, and ALIVE GPIO hardware keys!
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <Block.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/vm_page_size.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include "scion/scion_bootline.h"
#include "scion/hakios.gl.h"

extern const void *_dyld_get_shared_cache_range(size_t *length);
extern id objc_retain(id object);

#define CACHE_BASE              0x180000000UL
#define HAKIOS_GL               "/usr/local/lib/d2s-metal/libhakios.gl.dylib"

#define VT_APPLE_CLCD_DISPLAY   0x1d5b44520UL
#define VT_EAGL_SERVER          0x1d5b45c58UL
#define VT_GLES_CONTEXT         0x1d5b3b540UL
#define VSLOT(vtable, offset)   ((vtable) + 0x10 + (offset))
#define CA_SHADER_TABLE         0x1d5b54790UL
#define MTL_DEVICE_ARRAY        0x1e1efe9a0UL
#define CA_DETECT_DISPLAYS      0x1884da264UL

static uintptr_t slide;
static int gl_loaded;
static int metal_by_default;
static void (*gl_function_refused)(unsigned function);
static void (*gl_function_values)(void *context, unsigned function, unsigned index, size_t components, size_t count,
    const float *values);

static void
say(const char *format, ...)
{
	char line[320];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
	(void)sysctlbyname("kern.hakios.say", NULL, NULL, line, (size_t)n);
}

static void *
replace_virtual(const char *what, uintptr_t slot, uintptr_t expected, void *replacement)
{
	uintptr_t *entry = (uintptr_t *)(slot + slide);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);
	kern_return_t kr;
	void *original;

	if (*entry != expected + slide) {
		say("d2s-bb: %s: found %#lx, expected %#lx; left alone\n", what, *entry - slide, expected);
		return NULL;
	}
	kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		say("d2s-bb: %s: vm_protect failed (%d)\n", what, kr);
		return NULL;
	}
	original = (void *)*entry;
	*entry = (uintptr_t)replacement;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	return original;
}

static void *(*orig_renderer)(void *server);
static uintptr_t (*orig_render_update)(void *server, void *update, unsigned *flags);
static int (*orig_function_supported)(void *context);
static void (*orig_function_uniform)(void *context, unsigned index, size_t components, size_t count, const float *values);
static void (*orig_detect_displays)(id server, SEL selector);

static void *
my_renderer(void *server)
{
	static int failed, said;
	void *renderer;

	if (failed) {
		return NULL;
	}
	renderer = orig_renderer(server);
	if (renderer == NULL) {
		failed = 1;
		say("d2s-bb: no accelerated renderer; software renderer active\n");
	} else if (!said) {
		said = 1;
		say("d2s-bb: accelerated GPU renderer active (%p, gl=%d)\n", renderer, gl_loaded);
	}
	return renderer;
}

static uintptr_t
my_render_update(void *server, void *update, unsigned *flags)
{
	static unsigned calls_render;
	uintptr_t r = orig_render_update(server, update, flags);
	if (calls_render++ < 6) {
		say("d2s-bb: render_update #%u -> %#lx (flags %#x)\n", calls_render, r, flags ? *flags : 0);
	}
	return r;
}

static const char shadow_blur_source[] =
    "uniform lowp sampler2DRect texture0;\n"
    "varying highp vec2 texcoord0, texcoord1, texcoord2, texcoord3;\n"
    "void main () {\n"
    "  lowp vec4 q0, q1, q2, q3;\n"
    "  q0 = texture2DRect(texture0, texcoord0);\n"
    "  q1 = texture2DRect(texture0, texcoord1);\n"
    "  q2 = texture2DRect(texture0, texcoord2);\n"
    "  q3 = texture2DRect(texture0, texcoord3);\n"
    "  gl_FragData[0] = (q0 + q1 + q2 + q3) * 0.25;\n"
    "}\n";

static void
give_the_renderer_a_shader(unsigned function, const char *source)
{
	uintptr_t *entry = (uintptr_t *)(CA_SHADER_TABLE + slide + 8 * (uintptr_t)function);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);

	if (*entry != 0) {
		return;
	}
	if (vm_protect(mach_task_self(), page, vm_page_size, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		return;
	}
	*entry = (uintptr_t)source;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	say("d2s-bb: CoreAnimation function %u (\"sb3\") shader installed\n", function);
}

static int
my_function_supported(void *context)
{
	static const char names[] = HAKIOS_CA_FUNCTIONS;
	static uint8_t said[256];
	int supported = orig_function_supported(context);
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);

	if (!supported && gl_function_refused != NULL) {
		gl_function_refused(function);
	}
	if (!supported && !said[function]) {
		said[function] = 1;
		say("d2s-bb: CA GLES missing function %u (\"%.3s\")\n",
		    function, function < 90 ? names + 4 * function : "?");
	}
	return supported;
}

static void
my_function_uniform(void *context, unsigned index, size_t components, size_t count, const float *values)
{
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);
	if (gl_function_values != NULL) {
		gl_function_values(context, function, index, components, count, values);
	}
	orig_function_uniform(context, index, components, count, values);
}

static void
keep_metal_from_core_animation(void)
{
	unsigned long (*ask)(id, SEL) = (unsigned long (*)(id, SEL))objc_msgSend;
	void (*tell)(id, SEL) = (void (*)(id, SEL))objc_msgSend;
	id (*create)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
	id *slot = (id *)(MTL_DEVICE_ARRAY + slide);
	id device, array;

	if (create == NULL || (device = create()) == NULL) {
		say("d2s-bb: metal: no MTLDevice in backboardd; CoreAnimation uses OpenGL ES (gl=%d)\n", gl_loaded);
		return;
	}
	if (metal_by_default) {
		SEL opened = sel_registerName("hakiosOpenedForWindowServer");
		if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(device, sel_registerName("respondsToSelector:"), opened) &&
		    ((BOOL (*)(id, SEL))objc_msgSend)(device, opened)) {
			say("d2s-bb: metal: backboardd draws with Metal (%s on PanVK)\n", object_getClassName(device));
			return;
		}
	}
	if ((array = *slot) != NULL &&
	    ((BOOL (*)(id, SEL, Class))objc_msgSend)(array, sel_registerName("isKindOfClass:"), objc_getClass("NSMutableArray"))) {
		unsigned long held = ask(array, sel_registerName("count"));
		objc_retain(device);
		tell(array, sel_registerName("removeAllObjects"));
		say("d2s-bb: metal: %s removed from backboardd (%lu -> %lu); CoreAnimation uses OpenGL ES Panfrost\n",
		    object_getClassName(device), held, ask(array, sel_registerName("count")));
	}
}

static void
my_detect_displays(id server, SEL selector)
{
	static int once;
	if (!once) {
		once = 1;
		keep_metal_from_core_animation();
	}
	orig_detect_displays(server, selector);
}

static void
opengl_es(const char *arguments)
{
	const char *argument;
	io_service_t gpu;
	void *library;
	int wanted = -1;

	if (access(HAKIOS_GL, R_OK) != 0) {
		say("d2s-bb: %s not present\n", HAKIOS_GL);
		return;
	}
	if ((argument = scion_boot_arg_in(arguments, "gl", NULL)) != NULL) {
		wanted = argument[0] != '0';
	}
	if (wanted < 0) {
		gpu = IOServiceGetMatchingService(0, IOServiceMatching("HakiosMali"));
		wanted = gpu != 0;
		if (gpu != 0) {
			IOObjectRelease(gpu);
		}
	}
	if (!wanted) {
		say("d2s-bb: gl=0 or no HakiosMali: keeping software/Metal path\n");
		return;
	}
	if ((library = dlopen(HAKIOS_GL, RTLD_NOW)) == NULL) {
		say("d2s-bb: dlopen(%s) failed: %s\n", HAKIOS_GL, dlerror());
		return;
	}
	gl_loaded = 1;
	gl_function_values = (void (*)(void *, unsigned, unsigned, size_t, size_t, const float *))dlsym(library,
	    "hakios_gl_function_values");
	gl_function_refused = (void (*)(unsigned))dlsym(library, "hakios_gl_function_refused");
	say("d2s-bb: loaded %s (Mesa Panfrost OpenGL ES 3.1 ready)\n", HAKIOS_GL);
}

static void
window_server_setup(const char *arguments)
{
	const char *camtl = scion_boot_arg_in(arguments, "camtl", NULL);
	if (camtl != NULL && atoi(camtl) != 0) {
		say("d2s-bb: camtl=1: allowing CoreAnimation Metal compositor\n");
	} else {
		metal_by_default = (camtl == NULL);
		Class cls = objc_getClass("CAWindowServer");
		Method method = cls ? class_getInstanceMethod(cls, sel_registerName("_detectDisplays")) : NULL;
		IMP original = method ? method_getImplementation(method) : NULL;
		if (original != NULL && (uintptr_t)original == CA_DETECT_DISPLAYS + slide) {
			orig_detect_displays = (void (*)(id, SEL))original;
			method_setImplementation(method, (IMP)my_detect_displays);
		}
	}
	orig_renderer = replace_virtual("renderer", VSLOT(VT_EAGL_SERVER, 0x1a0), 0x1882e2548UL, my_renderer);
	orig_render_update = replace_virtual("render_update", VSLOT(VT_EAGL_SERVER, 0x178), 0x18835770cUL, my_render_update);
	if (gl_loaded) {
		orig_function_supported = replace_virtual("function_supported", VSLOT(VT_GLES_CONTEXT, 0x378), 0x1884a9308UL,
		    my_function_supported);
		if (gl_function_values != NULL) {
			orig_function_uniform = replace_virtual("function_uniform", VSLOT(VT_GLES_CONTEXT, 0x388), 0x1884a9350UL,
			    my_function_uniform);
		}
		give_the_renderer_a_shader(40, shadow_blur_source);
	}
}

/* ---- CoreMotion orientation hook for backboardd (polls kern.d2s_orientation) ---- */
static pthread_mutex_t g_ori_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_ori_cur = 1;
static id g_ori_queue = nil;
static void (^g_ori_handler)(id, id) = NULL;

static id
d2s_make_orientation(int value)
{
	Class cls = objc_getClass("CMDeviceOrientation");
	id obj = cls ? ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc")) : nil;
	if (obj == nil) return nil;
	return ((id (*)(id, SEL, int, double))objc_msgSend)(obj, sel_registerName("initWithOrientation:andTimestamp:"),
	    value, CFAbsoluteTimeGetCurrent());
}

static void
d2s_orientation_push(int value)
{
	id q = nil;
	void (^h)(id, id) = NULL;
	pthread_mutex_lock(&g_ori_lock);
	g_ori_cur = value;
	q = g_ori_queue;
	h = g_ori_handler ? Block_copy(g_ori_handler) : NULL;
	pthread_mutex_unlock(&g_ori_lock);
	if (!h || !q) {
		if (h) Block_release(h);
		return;
	}
	((void (*)(id, SEL, void (^)(void)))objc_msgSend)(q, sel_registerName("addOperationWithBlock:"), ^{
		id o = d2s_make_orientation(value);
		h(o, nil);
		if (o) ((void (*)(id, SEL))objc_msgSend)(o, sel_registerName("release"));
		Block_release(h);
	});
}

static void
d2s_start_orientation(__unused id self, __unused SEL sel, id queue, void (^handler)(id, id))
{
	int cur = 1;
	pthread_mutex_lock(&g_ori_lock);
	if (g_ori_handler) Block_release(g_ori_handler);
	if (g_ori_queue) ((void (*)(id, SEL))objc_msgSend)(g_ori_queue, sel_registerName("release"));
	g_ori_handler = handler ? Block_copy(handler) : NULL;
	g_ori_queue = queue ? ((id (*)(id, SEL))objc_msgSend)(queue, sel_registerName("retain")) : nil;
	cur = g_ori_cur;
	pthread_mutex_unlock(&g_ori_lock);
	d2s_orientation_push(cur);
}

static void
d2s_stop_orientation(__unused id self, __unused SEL sel)
{
	pthread_mutex_lock(&g_ori_lock);
	if (g_ori_handler) { Block_release(g_ori_handler); g_ori_handler = NULL; }
	if (g_ori_queue) { ((void (*)(id, SEL))objc_msgSend)(g_ori_queue, sel_registerName("release")); g_ori_queue = nil; }
	pthread_mutex_unlock(&g_ori_lock);
}

static id
d2s_orientation_blocking(__unused id self, __unused SEL sel)
{
	id o = d2s_make_orientation(g_ori_cur);
	return o ? ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName("autorelease")) : nil;
}

static BOOL
d2s_orientation_available(__unused id self, __unused SEL sel)
{
	return YES;
}

static void *
d2s_ori_poll_thread(__unused void *arg)
{
	int last = g_ori_cur;
	for (;;) {
		int val = 0;
		size_t sz = sizeof(val);
		if (sysctlbyname("kern.d2s_orientation", &val, &sz, NULL, 0) == 0 && val >= 1 && val <= 6 && val != last) {
			last = val;
			d2s_orientation_push(val);
		}
		usleep(200000);
	}
	return NULL;
}

static void
install_orientation_hooks(void)
{
	int initial = 1;
	size_t sz = sizeof(initial);
	if (sysctlbyname("kern.d2s_orientation", &initial, &sz, NULL, 0) == 0 && initial >= 1 && initial <= 6) {
		g_ori_cur = initial;
	}
	Class cls = objc_getClass("CMDeviceOrientationManager");
	if (cls != NULL) {
		static const struct { const char *name; IMP imp; } mtab[] = {
			{ "startDeviceOrientationUpdatesToQueue:withHandler:", (IMP)d2s_start_orientation },
			{ "stopDeviceOrientationUpdates", (IMP)d2s_stop_orientation },
			{ "deviceOrientationBlocking", (IMP)d2s_orientation_blocking },
			{ "isDeviceOrientationAvailable", (IMP)d2s_orientation_available },
		};
		for (unsigned i = 0; i < sizeof(mtab) / sizeof(mtab[0]); i++) {
			Method m = class_getInstanceMethod(cls, sel_registerName(mtab[i].name));
			if (m) method_setImplementation(m, mtab[i].imp);
		}
	}
	pthread_t th;
	if (pthread_create(&th, NULL, d2s_ori_poll_thread, NULL) == 0) {
		pthread_detach(th);
	}
}

/* ---- containermanagerd persona bypass ---- */
static BOOL
personas_are_supported(__unused id self, __unused SEL selector)
{
	return NO;
}

static void
container_manager_fixes(void)
{
	Class cls = objc_getClass("MCMUserIdentityCache");
	Method method = cls ? class_getClassMethod(cls, sel_registerName("personasAreSupported")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original != NULL && (uintptr_t)original == 0x1c3ea6298UL + slide) {
		method_setImplementation(method, (IMP)personas_are_supported);
		say("d2s-bb: %s: personas disabled\n", getprogname());
	}
}

__attribute__((constructor))
static void
d2s_backboard_init(void)
{
	const char *name = getprogname();
	size_t length = 0;
	const void *cache = _dyld_get_shared_cache_range(&length);

	if (name == NULL || cache == NULL) {
		return;
	}
	slide = (uintptr_t)cache - CACHE_BASE;
	if (strcmp(name, "backboardd") == 0) {
		const char *arguments = scion_boot_line();
		if (scion_boot_arg_is_in(arguments, "ca_vbl", "1")) {
			setenv("CA_FORCE_TIMER", "1", 1);
		}
		opengl_es(arguments);
		window_server_setup(arguments);
		install_orientation_hooks();
	} else if (strncmp(name, "containermanagerd", 17) == 0) {
		container_manager_fixes();
	}
}

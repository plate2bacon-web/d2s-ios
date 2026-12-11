/*
 * Built-in IOMobileFramebuffer for SWEET: the ABL's continuous-splash
 * framebuffer (1080x2400 a8r8g8b8 in RAM, the panel scans it out by
 * itself) as the main display, driven by CoreAnimation's CPU renderer.
 *
 * IOMobileFramebuffer.framework (iOS 16.7) counts /arm-io children with
 * device_type "display-subsystem", waits for that many services matching
 * IOServiceMatching("IOMobileFramebuffer"), opens each with type 0 and
 * reads canvas-width/canvas-height from the service's provider. The class
 * here (AppleCLCD, an IOMobileFramebuffer) matches the /arm-io/disp0 nub.
 *
 * User client selectors used by CoreAnimation:
 *   3  GetLayerDefaultSurface [layer, ?] -> [IOSurface port name]
 *   4  SwapBegin -> [swap id]
 *   5  SwapEnd, struct 0x46c: +0x50 swap id, +0x54 IOSurface id per layer
 *      (4 layers), +0x64 rect a / +0xc4 rect b per layer (int x,y,w,h),
 *      +0x104 enabled layer mask
 *   6  SwapWait, 7 GetID, 8 GetDisplaySize -> [w, h],
 *   12 RequestPowerChange [state]: 0 = display off (backboardd, power
 *      button / auto-lock), else on. Off fades the panel out over a few
 *      vsyncs (halving each pixel) and keeps it black until on again;
 *      the panel itself stays powered (AMOLED black pixels are off).
 *   18 IsMainDisplay,
 *   28 GetDotPitch, 72 Enable/DisableNotifications [func, refcon, type, 0]
 * Everything else is accepted and logged once.
 *
 * SwapEnd copies the enabled layers' surfaces into the panel memory (no
 * scaling, CPU copy). Vsync (notification type 5) is a 60 Hz timer that
 * sends (count, mach_absolute_time, 0) as 32-bit halves to clients that
 * enabled it, through the port they registered (IOConnectSetNotificationPort).
 *
 * The panel memory itself is published as an IOSurface and returned as the
 * default framebuffer surface. The kernel text console keeps drawing over
 * the GUI by default: boot-arg sweetfb_noconsole=1 stops drawing it from
 * the first swap on (it still reaches the persistent log; panics draw).
 */
#include "SweetSurface.h"

extern "C" int sweet_console_muted;     /* osfmk/console/serial_console.c */
#if defined(D2S)
static uint32_t d2s_fb_scale = 1;       /* boot-arg d2sfb_scale, see d2s_present_scaled */
static bool d2s_fb_cleared;
#endif

#if defined(ARM64_BOARD_CONFIG_SWEET) || defined(ARM64_BOARD_CONFIG_A5XELTE)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/system.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/board_config.h>
#if defined(D2S)
#include <kern/thread.h>
#include <sys/proc.h>
#include <libkern/c++/OSSerialize.h>
#include "D2SPanel.h"

class AppleARMBacklight : public IOService {
	OSDeclareDefaultStructors(AppleARMBacklight);
	uint32_t fLogged;
public:
	void publish(uint32_t value);
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

static void
d2s_bl_range(OSDictionary *parameters, const char *key, uint64_t lo, uint64_t hi, uint64_t now)
{
	OSDictionary *d = OSDictionary::withCapacity(3);
	OSNumber *a = OSNumber::withNumber(lo, 32), *b = OSNumber::withNumber(hi, 32), *c = OSNumber::withNumber(now, 32);
	if (d && a && b && c) {
		d->setObject("min", a);
		d->setObject("max", b);
		d->setObject("value", c);
		parameters->setObject(key, d);
	}
	OSSafeReleaseNULL(a);
	OSSafeReleaseNULL(b);
	OSSafeReleaseNULL(c);
	OSSafeReleaseNULL(d);
}

void
AppleARMBacklight::publish(uint32_t value)
{
	OSDictionary *parameters = OSDictionary::withCapacity(3);
	if (parameters) {
		d2s_bl_range(parameters, "brightness", 0, 255, value);
		d2s_bl_range(parameters, "BrightnessMilliNits", 1000, 1060000, 1000 + (uint64_t)value * 1059000 / 255);
		d2s_bl_range(parameters, "BrightnessMicroAmps", 0, 1000, (uint64_t)value * 1000 / 255);
		setProperty("IODisplayParameters", parameters);
	}
	OSSafeReleaseNULL(parameters);
}

IOReturn
AppleARMBacklight::setProperties(OSObject *properties)
{
	OSDictionary *d = OSDynamicCast(OSDictionary, properties);
	if (!d) {
		return kIOReturnBadArgument;
	}
	OSNumber *nits = OSDynamicCast(OSNumber, d->getObject("brightness-nits"));
	OSNumber *kept = OSDynamicCast(OSNumber, d->getObject("DisplayBrightnessNitsNVRAM"));
	OSNumber *brt = OSDynamicCast(OSNumber, d->getObject("brightness"));
	if (nits) {
		b2l_panel_request(nits->unsigned32BitValue(), false);
	} else if (brt) {
		uint32_t v = brt->unsigned32BitValue();
		/* iOS 16 CoreBrightness sets brightness 0..255 (or 0..65536 fixed-point): map to 1..1060 nits (16.16) */
		uint32_t n16;
		if (v <= 255) {
			n16 = (uint32_t)(65536ULL + ((uint64_t)v * 1059ULL * 65536ULL) / 255ULL);
			publish(v);
		} else if (v <= 65536) {
			n16 = (uint32_t)(65536ULL + ((uint64_t)v * 1059ULL));
			publish(v * 255u / 65536u);
		} else {
			n16 = v;
		}
		b2l_panel_request(n16, false);
	}
	if (kept) {
		b2l_panel_request(kept->unsigned32BitValue(), true);
	}
	if (fLogged < 30) {
		OSSerialize *s = OSSerialize::withCapacity(512);
		if (s && d->serialize(s)) {
			char name[32], text[300];
			proc_selfname(name, sizeof(name));
			strlcpy(text, s->text(), sizeof(text));
			for (char *c = text; *c; c++) {
				if (*c == '\n' || *c == '\t') *c = ' ';
			}
			fLogged++;
			IOLog("D2S BL: %s sets %s\n", name, text);
		}
		OSSafeReleaseNULL(s);
	}
	return kIOReturnSuccess;
}
#endif
#include <kern/clock.h>
#include <sys/proc.h>

enum {
	kSweetFBGetLayerDefaultSurface  = 3,
	kSweetFBSwapBegin               = 4,
	kSweetFBSwapEnd                 = 5,
	kSweetFBSwapWait                = 6,
	kSweetFBGetID                   = 7,
	kSweetFBGetDisplaySize          = 8,
	kSweetFBRequestPowerChange      = 12,
	kSweetFBIsMainDisplay           = 18,
	kSweetFBGetDotPitch             = 28,
	kSweetFBNotifications           = 72,
};

#define SWEET_FB_SWAP_REC_SIZE          0x46c
#define SWEET_FB_LAYERS                 4
#define SWEET_FB_NOTIFY_TYPES           8
#define SWEET_FB_NOTIFY_VSYNC           5
#define SWEET_FB_VSYNC_US               16667
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
#define SWEET_FB_DOT_PITCH              424     /* 1080 pixels across 5.2 inches */
#else
#define SWEET_FB_DOT_PITCH              458     /* ppi, as the iPhone X panel */
#endif
/*
 * The iOS userland only has status bar / layout data for real iPhone
 * screens (UIKit: "No status bar visual provider for screen", the red
 * rdar://45025538 bar for 360x800 points). The display is therefore
 * presented as the iPhone X panel, 1125x2436 (375x812 points @3x), and the
 * centered 1080x2400 part of it is shown on the 1080x2400 panel.
 * Boot-arg sweetfb_native=1 presents the real panel size instead.
 */
#define SWEET_FB_LOGICAL_W              1125
#define SWEET_FB_LOGICAL_H              2436
#define SWEET_FB_FORMAT_BGRA            0x42475241

class IOMobileFramebuffer : public IOService {
	OSDeclareDefaultStructors(IOMobileFramebuffer);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

class IOMobileFramebufferUserClient;

class AppleCLCD : public IOMobileFramebuffer {
	OSDeclareDefaultStructors(AppleCLCD);

	IOWorkLoop         *fWorkLoop;
	IOTimerEventSource *fVsync;
	uint64_t            fVsyncCount;

	static void vsyncFired(OSObject *owner, IOTimerEventSource *sender);

public:
	uint64_t      fPhys;
	uint32_t      fWidth, fHeight, fRowBytes;
	uint32_t      fLogicalW, fLogicalH;     /* size reported to userland */
	int32_t       fOffX, fOffY;             /* logical origin of the panel */
	uintptr_t     fPixels;          /* kernel mapping of the panel memory */
	IOMemoryMap  *fMap;
	SweetSurface *fSurface;         /* the panel memory as an IOSurface */
	SweetSurface *fClientSurface;   /* ordinary RAM backing surface for clients */
	IOLock       *fLock;            /* swaps and client list */
	OSArray      *fClients;
	uint32_t      fSwapID;
	bool          fConsolePaused;
	uint8_t       fPending[SWEET_FB_SWAP_REC_SIZE];     /* latest swap, not yet shown */
	bool          fDirty;
	uint32_t      fFlushTicks;    /* vsync ticks between panel copies */
	bool          fPowerOff;      /* RequestPowerChange(0) */
	void wakeVsync(uint32_t us) { if (fVsync != NULL) { fVsync->setTimeoutUS(us); } }
	uint32_t      fFadeStep;      /* fade-out steps done while off */
	IOLock       *fPresentLock;   /* one panel copy at a time */
	uint64_t      fLastPresent;   /* mach_absolute_time of the last copy */
	uint64_t      fMinGap;        /* 1/hz in timebase ticks */

	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void addClient(IOMobileFramebufferUserClient *client);
	void removeClient(IOMobileFramebufferUserClient *client);
	void swap(const uint8_t *rec);
	void present(const uint8_t *rec);
};

OSDefineMetaClassAndStructors(AppleCLCD, IOMobileFramebuffer);

class IOMobileFramebufferUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

public:
	AppleCLCD          *fFB;
	task_t              fTask;
	mach_port_t         fPort;
	io_user_reference_t fFunc[SWEET_FB_NOTIFY_TYPES];
	io_user_reference_t fRefcon[SWEET_FB_NOTIFY_TYPES];

	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
	    io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	void notify(uint32_t type, const uint64_t *values, uint32_t count);
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

#if defined(D2S)
/* Exynos 9820/9825 DECON-F zero-copy page flip (from B2LFramebuffer.cpp). */
static volatile uint32_t *b2l_zc_decon, *b2l_zc_dma;
static IOMemoryMap *b2l_zc_decon_map, *b2l_zc_dma_map;
static volatile uint32_t *b2l_zc_base;
static uint64_t b2l_zc_base_pa;
static bool b2l_zc_on;
static uint64_t b2l_zc_panel, b2l_zc_shown;
static uint32_t b2l_zc_src_size, b2l_zc_shown_bpr, b2l_zc_panel_bpr;
static unsigned b2l_zc_flips;

#define B2L_DECON_PA            0x19030000ULL
#define B2L_DMA_PA              0x19070000ULL
#define B2L_DECON_UPDATE_REQ    (0x0060 / 4)
#define B2L_DECON_UPDATE_BITS   ((1u << 31) | 0x3fu)

static volatile uint32_t *
b2l_zc_map(uint64_t pa, uint32_t size, IOMemoryMap **out)
{
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(pa, size, kIODirectionInOut);
	if (md == NULL) {
		return NULL;
	}
	*out = md->map(kIOMapInhibitCache);
	md->release();
	return *out != NULL ? (volatile uint32_t *)(*out)->getVirtualAddress() : NULL;
}

static void
b2l_zc_init(uint64_t panel)
{
	uint32_t want = 1;
	PE_parse_boot_argn("b2l_fb_zc", &want, sizeof(want));
	b2l_zc_panel = panel;
	b2l_zc_decon = b2l_zc_map(B2L_DECON_PA, 0x10000, &b2l_zc_decon_map);
	b2l_zc_dma = b2l_zc_map(B2L_DMA_PA, 0x8000, &b2l_zc_dma_map);
	if (b2l_zc_decon == NULL || b2l_zc_dma == NULL) {
		IOLog("B2L ZC: display registers could not be mapped: copy\n");
		return;
	}
	static const struct { uint64_t pa; const char *name; } area[] = {
		{ 0x19020000ULL, "DPP" }, { 0x19030000ULL, "DECON" }, { 0x19070000ULL, "DMA" },
	};
	int hits = 0;
	for (unsigned a = 0; a < sizeof(area) / sizeof(area[0]); a++) {
		IOMemoryMap *m = NULL;
		volatile uint32_t *r = b2l_zc_map(area[a].pa, 0x8000, &m);
		if (r == NULL) {
			continue;
		}
		for (uint32_t off = 0; off < 0x8000; off += 4) {
			uint32_t v = r[off / 4];
			if (v == (uint32_t)panel && hits < 16) {
				hits++;
				IOLog("B2L ZC: panel %#x at %s+%#x (%#llx)\n", v, area[a].name, off,
				    (unsigned long long)(area[a].pa + off));
				if (b2l_zc_base == NULL && (off & 0xfff) == 0x40 && area[a].pa != 0x19030000ULL) {
					b2l_zc_base = &r[off / 4];
					b2l_zc_base_pa = area[a].pa + off;
					m->retain();
				}
			}
		}
		m->release();
	}
	if (b2l_zc_base == NULL) {
		IOLog("B2L ZC: no IDMA base register holds panel %#llx (%d hits): copy\n",
		    (unsigned long long)panel, hits);
		return;
	}
	b2l_zc_shown = panel;
	b2l_zc_src_size = b2l_zc_base[(0x10 - 0x40) / 4];
	b2l_zc_panel_bpr = (b2l_zc_src_size & 0xffff) * 4;
	b2l_zc_shown_bpr = b2l_zc_panel_bpr;
	b2l_zc_on = want != 0 && (b2l_zc_src_size & 0xffff) != 0;
	IOLog("B2L ZC: base %#llx src %08x: zero-copy %s\n",
	    (unsigned long long)b2l_zc_base_pa, b2l_zc_src_size, b2l_zc_on ? "ON" : "off");
}

static bool
b2l_zc_active(void)
{
	return b2l_zc_on;
}

static bool
b2l_zc_show(uint64_t phys, uint32_t bytesPerRow)
{
	if (!b2l_zc_on || phys == 0 || phys >= 0x100000000ULL) {
		return false;
	}
	if (phys == b2l_zc_shown && bytesPerRow == b2l_zc_shown_bpr) {
		return true;
	}
	uint32_t req = 0;
	for (int i = 0; ((req = b2l_zc_decon[B2L_DECON_UPDATE_REQ]) & B2L_DECON_UPDATE_BITS) != 0 && i < 50; i++) {
		IOSleep(1);
	}
	if ((req & B2L_DECON_UPDATE_BITS) == 0) {
		b2l_zc_base[(0x10 - 0x40) / 4] = (b2l_zc_src_size & 0xffff0000u) | (bytesPerRow / 4);
		*b2l_zc_base = (uint32_t)phys;
		__asm__ volatile("dsb sy" ::: "memory");
		b2l_zc_decon[B2L_DECON_UPDATE_REQ] = b2l_zc_decon[B2L_DECON_UPDATE_REQ] | B2L_DECON_UPDATE_BITS;
		__asm__ volatile("dsb sy" ::: "memory");
		if (b2l_zc_flips < 8) {
			for (int i = 0; ((req = b2l_zc_decon[B2L_DECON_UPDATE_REQ]) & B2L_DECON_UPDATE_BITS) != 0 && i < 50; i++) {
				IOSleep(1);
			}
		} else {
			req = 0;
		}
	}
	if (b2l_zc_flips < 8 || (req & B2L_DECON_UPDATE_BITS) != 0) {
		IOLog("B2L ZC: flip %u -> %#llx (bpr %u) req=%08x base=%08x\n",
		    b2l_zc_flips, (unsigned long long)phys, bytesPerRow, req, *b2l_zc_base);
	}
	if ((req & B2L_DECON_UPDATE_BITS) != 0) {
		*b2l_zc_base = (uint32_t)b2l_zc_panel;
		b2l_zc_base[(0x10 - 0x40) / 4] = b2l_zc_src_size;
		b2l_zc_decon[B2L_DECON_UPDATE_REQ] = b2l_zc_decon[B2L_DECON_UPDATE_REQ] | B2L_DECON_UPDATE_BITS;
		b2l_zc_on = false;
		b2l_zc_shown = b2l_zc_panel;
		IOLog("B2L ZC: DECON timeout (50 ms): zero-copy OFF, falling back to CPU copy\n");
		return false;
	}
	b2l_zc_flips++;
	b2l_zc_shown = phys;
	b2l_zc_shown_bpr = bytesPerRow;
	return true;
}
#endif

bool
AppleCLCD::start(IOService *provider)
{
	PE_Video video;

	if (!IOService::start(provider)) {
		return false;
	}
	PE_current_console(&video);
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
	/* The loader's DECON handoff scans out this physical XRGB8888 buffer.
	 * It does not fill boot_args.Video, so PE_current_console is empty.
	 * Keep the physical address out of the donor path. */
	fPhys = A5_FB_PHYS;
	fWidth = A5_FB_WIDTH;
	fHeight = A5_FB_HEIGHT;
	fRowBytes = A5_FB_STRIDE;
#else
	fPhys = video.v_baseAddr;
	fWidth = (uint32_t)video.v_width;
	fHeight = (uint32_t)video.v_height;
	fRowBytes = (uint32_t)video.v_rowBytes;
#endif
	if (fPhys == 0 || fWidth == 0 || fHeight == 0 || fRowBytes < fWidth * 4) {
		IOLog("SWEET FB: no boot framebuffer\n");
		return false;
	}
	int native = 0;
	PE_parse_boot_argn("sweetfb_native", &native, sizeof(native));
	fLogicalW = fWidth;
	fLogicalH = fHeight;
#if defined(DREAMLTE)
	if (!native) {
		fLogicalW = SWEET_FB_LOGICAL_W;
		fLogicalH = SWEET_FB_LOGICAL_H;
	}
#elif !defined(ARM64_BOARD_CONFIG_A5XELTE)
	if (!native && fWidth <= SWEET_FB_LOGICAL_W && fHeight <= SWEET_FB_LOGICAL_H) {
		fLogicalW = SWEET_FB_LOGICAL_W;
		fLogicalH = SWEET_FB_LOGICAL_H;
	}
#endif
	fOffX = (int32_t)(fLogicalW - fWidth) / 2;
	fOffY = (int32_t)(fLogicalH - fHeight) / 2;
#if defined(D2S)
	PE_parse_boot_argn("d2sfb_scale", &d2s_fb_scale, sizeof(d2s_fb_scale));
	IOLog("SWEET FB: d2s scale mode %u (0 centred 1:1, 1 stretch, 2 keep shape)\n", d2s_fb_scale);
#endif
	fLock = IOLockAlloc();
	fClients = OSArray::withCapacity(4);
	fSurface = sweet_surface_create_physical(fPhys, fWidth, fHeight, fRowBytes, SWEET_FB_FORMAT_BGRA);
	fPixels = fSurface != NULL ? fSurface->kernelAddress() : 0;
	fWorkLoop = IOWorkLoop::workLoop();
	if (fLock == NULL || fClients == NULL || fPixels == 0 || fWorkLoop == NULL) {
		IOLog("SWEET FB: setup failed\n");
		OSSafeReleaseNULL(fSurface);    /* stays published: also held by the table */
		OSSafeReleaseNULL(fWorkLoop);
		return false;
	}
	fVsync = IOTimerEventSource::timerEventSource(this, &AppleCLCD::vsyncFired);
	if (fVsync == NULL || fWorkLoop->addEventSource(fVsync) != kIOReturnSuccess) {
		IOLog("SWEET FB: no vsync timer\n");
		return false;
	}
	uint32_t hz = 10;
	PE_parse_boot_argn("sweetfb_hz", &hz, sizeof(hz));
	fFlushTicks = (hz == 0 || hz >= 60) ? 1 : 60 / hz;
	fMinGap = (hz == 0 || hz >= 60) ? 0 : (26000000ULL / hz);     /* 26 MHz timebase; 0 at >=60Hz so swaps never drop */
	fPresentLock = IOLockAlloc();
	if (fPresentLock == NULL) {
		return false;
	}
	fVsync->setTimeoutUS(SWEET_FB_VSYNC_US);

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	setProperty("external", false);
	if (OSDictionary *alignDict = OSDictionary::withCapacity(6)) {
		if (OSNumber *n64 = OSNumber::withNumber(64ULL, 32)) {
			alignDict->setObject("PlaneBaseAlignmentLinear", n64);
			alignDict->setObject("DefaultStride", n64);
			alignDict->setObject("LinearX_Alignment", n64);
			alignDict->setObject("LinearY_Alignment", n64);
			alignDict->setObject("StrideLinearHorizontal", n64);
			alignDict->setObject("StrideLinearVertical", n64);
			n64->release();
		}
		setProperty("DisplayPipePlaneBaseAlignment", alignDict);
		alignDict->release();
	}
	registerService();
#if defined(D2S)
	if (fLogicalW == fWidth && fLogicalH == fHeight) {
		b2l_zc_init(fPhys);
		d2s_surface_set_scanout_shape(fWidth, fHeight, fRowBytes, b2l_zc_active());
	} else {
		d2s_surface_set_scanout_shape(0, 0, 0, false);
	}
	uint32_t cbpr = (fLogicalW == fWidth) ? fRowBytes : ((fLogicalW * 4u + 63u) & ~63u);
	fClientSurface = fSurface != NULL ? d2s_surface_create_memory(fLogicalW, fLogicalH, cbpr,
	    SWEET_FB_FORMAT_BGRA, b2l_zc_active()) : NULL;
	IOLog("D2S FB: client default surface %s (id %u, scanout %#llx)\n",
	    fClientSurface != NULL ? "own memory" : "panel fallback",
	    fClientSurface != NULL ? fClientSurface->id : (fSurface != NULL ? fSurface->id : 0),
	    fClientSurface != NULL ? (unsigned long long)fClientSurface->scanoutPhys : 0ULL);
	{
		int bl_on = 1;
		PE_parse_boot_argn("d2s_backlight", &bl_on, sizeof(bl_on));
		AppleARMBacklight *bl = bl_on ? OSTypeAlloc(AppleARMBacklight) : NULL;
		bool ok = bl && bl->init() && bl->attach(this);
		if (ok) {
			bl->setProperty("backlight-control", true);
			bl->publish(128);
			bl->registerService();
			b2l_panel_start();
		}
		IOLog("D2S BL: AppleARMBacklight %s\n", !bl_on ? "off" : ok ? "published + DSIM0 panel thread started" : "FAILED");
		OSSafeReleaseNULL(bl);
	}
#endif
	IOLog("SWEET FB: AppleCLCD %ux%u stride %u at 0x%llx, default surface %u, presented as %ux%u\n",
	    fWidth, fHeight, fRowBytes, fPhys, fSurface->id, fLogicalW, fLogicalH);
	return true;
}

extern "C" volatile int d2s_display_off = 0;

void
AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)
{
	AppleCLCD *fb = (AppleCLCD *)owner;
	uint64_t now = mach_absolute_time();
	uint64_t count = ++fb->fVsyncCount;
	uint64_t values[6] = {
		(uint32_t)count, (uint32_t)(count >> 32),
		(uint32_t)now, (uint32_t)(now >> 32),
		0, 0,
	};

	IOLockLock(fb->fLock);
	if (fb->fPowerOff && fb->fFadeStep != 0) {
		IOLockUnlock(fb->fLock);
		sender->setTimeoutUS(500000);
		return;
	}
	for (unsigned int i = 0; i < fb->fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *client =
		    (IOMobileFramebufferUserClient *)fb->fClients->getObject(i);
		client->notify(SWEET_FB_NOTIFY_VSYNC, values, 6);
	}
	if (fb->fPowerOff) {
		/* Fade out: halve every channel each vsync, then black, then idle. */
		uint32_t step = fb->fFadeStep;
#if defined(D2S)
		if (step == 0) {
			fb->fFadeStep = 7;
			IOLockUnlock(fb->fLock);
			IOLockLock(fb->fPresentLock);
			(void)b2l_zc_show(fb->fPhys, fb->fRowBytes);
			memset((void *)fb->fPixels, 0, (size_t)fb->fHeight * fb->fRowBytes);
			__asm__ volatile("dsb sy" ::: "memory");
			IOLockUnlock(fb->fPresentLock);
			sender->setTimeoutUS(SWEET_FB_VSYNC_US);
			return;
		}
		IOLockUnlock(fb->fLock);
		sender->setTimeoutUS(SWEET_FB_VSYNC_US);
		return;
#endif
		if (step <= 6) {
			fb->fFadeStep = step + 1;
		}
		IOLockUnlock(fb->fLock);
		if (step <= 6) {
			for (uint32_t y = 0; y < fb->fHeight; y++) {
				volatile uint32_t *row = (volatile uint32_t *)(fb->fPixels + (uint64_t)y * fb->fRowBytes);
				for (uint32_t x = 0; x < fb->fWidth; x++) {
					row[x] = step < 6 ? (row[x] >> 1) & 0x7f7f7f7f : 0;
				}
			}
		}
		sender->setTimeoutUS(SWEET_FB_VSYNC_US);
		return;
	}
	bool flush = fb->fDirty && (count % fb->fFlushTicks) == 0;
	uint8_t *rec = NULL;
	if (flush) {
		rec = (uint8_t *)IOMallocData(SWEET_FB_SWAP_REC_SIZE);
		if (rec != NULL) {
			memcpy(rec, fb->fPending, SWEET_FB_SWAP_REC_SIZE);
			fb->fDirty = false;
		}
	}
	IOLockUnlock(fb->fLock);
	if (rec != NULL) {
		fb->present(rec);
		IOFreeData(rec, SWEET_FB_SWAP_REC_SIZE);
	}
	sender->setTimeoutUS(SWEET_FB_VSYNC_US);
}

void
AppleCLCD::addClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	fClients->setObject(client);
	IOLockUnlock(fLock);
}

void
AppleCLCD::removeClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	unsigned int i = fClients->getNextIndexOfObject(client, 0);
	if (i != (unsigned int)-1) {
		fClients->removeObject(i);
	}
	IOLockUnlock(fLock);
}

static uint32_t
get32(const uint8_t *p, uint32_t off)
{
	uint32_t v;
	memcpy(&v, p + off, 4);
	return v;
}

#if defined(DREAMLTE) && !defined(D2S)
/*
 * Boot 31 video: torn frames (top half of one screen, bottom of the
 * next). DECON_F fetches the panel memory at 60 Hz (boot 30 probe: 30
 * frame-done events per 0.5 s) while we copy into it. Start each copy
 * right after a frame-done (INTERRUPT_PENDING 0x4c bit 13, source
 * enabled in INTERRUPT_ENABLE 0x40; the SPI is not routed), so the copy
 * runs ahead of the next fetch.
 */
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
static vm_offset_t sweet_fb_decon;

static void
sweet_fb_wait_frame_done(void)
{
	if (sweet_fb_decon == 0) {
#if defined(D2S)
		sweet_fb_decon = ml_io_map(D2S_DECON_PHYS, 0x1000);
#else
		sweet_fb_decon = ml_io_map(0x12860000, 0x1000);
#endif
		if (sweet_fb_decon == 0) {
			return;
		}
		*(volatile uint32_t *)(sweet_fb_decon + 0x40) |= (1u << 13) | 1u;
	}
	volatile uint32_t *pend = (volatile uint32_t *)(sweet_fb_decon + 0x4c);
	*pend = 1u << 13;
	for (int i = 0; i < 200 && !(*pend & (1u << 13)); i++) {
		IODelay(100);
	}
}
#endif

static uint32_t sweet_fb_swaps_logged;
static uint64_t sweet_fb_swap_count;

/* Copy each enabled layer's surface into the panel memory (no scaling). */
/*
 * A swap only records the frame: copying 10 MB into the panel on every
 * swap (backboardd presents at 60 Hz) took the whole CPU. The vsync timer
 * shows the latest frame every fFlushTicks ticks (boot-arg sweetfb_hz,
 * default 10 Hz).
 */
void
AppleCLCD::swap(const uint8_t *rec)
{
	IOLockLock(fLock);
	memcpy(fPending, rec, SWEET_FB_SWAP_REC_SIZE);
	fDirty = true;
	uint64_t now = mach_absolute_time();
	bool copyNow = !fPowerOff && now - fLastPresent >= fMinGap;
	if (copyNow) {
		fDirty = false;
		fLastPresent = now;
	}
	IOLockUnlock(fLock);
	if (copyNow) {
		present(rec);
	}
	uint64_t sc = ++sweet_fb_swap_count;
	if (sc <= 8) {
		IOLog("SWEET FB: swap#%llu mask=0x%x id0=%u id1=%u copyNow=%d pwrOff=%d\n",
		    sc, get32(rec, 0x104), get32(rec, 0x54), get32(rec, 0x58),
		    (int)copyNow, (int)fPowerOff);
	}
	if ((sc % 1000) == 0) {
		IOLog("SWEET FB: %llu swaps\n", sc);
	}
}

#if defined(D2S)
/*
 * d2s: iOS draws the iPhone X canvas (1125x2436); the panel is 1440x3040.
 * d2sfb_scale=1 (default) stretches the canvas over the whole panel
 * (x 1.28, y 1.248: 2.6% wider than true shape), 2 keeps the shape (1404
 * wide, 18 px bars), 0 is the 1:1 centred copy. Nearest neighbour in
 * 16.16 fixed point; the logical rect (dx,dy,w,h) of a layer maps to the
 * panel rect it covers. (d2s_fb_scale is declared at the top of the file.)
 */
static uint16_t d2s_xmap[1440];
static uint32_t d2s_linebuf[1440];
static uint32_t d2s_xmap_pw, d2s_xmap_lw, d2s_xmap_scale;
static int32_t d2s_xmap_dx, d2s_xmap_w;
static uint64_t d2s_xmap_px0, d2s_xmap_px1;

static uint64_t d2s_fb_perf_since, d2s_fb_perf_swaps, d2s_fb_perf_us;

static void
d2s_present_scaled(uintptr_t panel, uint32_t rowBytes, uint32_t pw, uint32_t ph,
    uint32_t lw, uint32_t lh, const uint8_t *src, uint32_t sbpr,
    int32_t sx, int32_t sy, int32_t dx, int32_t dy, int32_t w, int32_t h)
{
	uint64_t t0 = mach_absolute_time();
	/* logical -> panel: p = o + l * k (k in 16.16) */
	uint64_t kx = ((uint64_t)pw << 16) / lw, ky = ((uint64_t)ph << 16) / lh;
	uint64_t ox = 0, oy = 0;
	if (d2s_fb_scale == 2) {
		kx = ky = kx < ky ? kx : ky;
		ox = (pw - ((lw * kx) >> 16)) / 2;
		oy = (ph - ((lh * ky) >> 16)) / 2;
		if (!d2s_fb_cleared) {
			for (uint32_t y = 0; y < ph; y++) {
				bzero((void *)(panel + (uint64_t)y * rowBytes), (size_t)pw * 4);
			}
			d2s_fb_cleared = true;
		}
	}
	/* rounded edges: 1125 * 1.28 = 1439.99 must reach column 1440 */
	uint64_t px0 = ox + (((uint64_t)dx * kx + 0x8000) >> 16);
	uint64_t px1 = ox + (((uint64_t)(dx + w) * kx + 0x8000) >> 16);
	uint64_t py0 = oy + (((uint64_t)dy * ky + 0x8000) >> 16);
	uint64_t py1 = oy + (((uint64_t)(dy + h) * ky + 0x8000) >> 16);
	if (px1 > pw) {
		px1 = pw;
	}
	if (py1 > ph) {
		py1 = ph;
	}
	if (px0 >= px1 || py0 >= py1) {
		return;
	}
	/* panel -> logical step (16.16) */
	uint64_t ix = ((uint64_t)1 << 32) / kx, iy = ((uint64_t)1 << 32) / ky;
	uint32_t count = (uint32_t)(px1 - px0);

	if (count <= 1440) {
		if (d2s_xmap_pw != pw || d2s_xmap_lw != lw || d2s_xmap_scale != (uint32_t)d2s_fb_scale ||
		    d2s_xmap_dx != dx || d2s_xmap_w != w || d2s_xmap_px0 != px0 || d2s_xmap_px1 != px1) {
			uint64_t fx = (((px0 - ox) << 16) + (1 << 15)) * ix >> 16;
			int64_t base = (int64_t)dx << 16;
			for (uint32_t i = 0; i < count; i++, fx += ix) {
				int64_t lx = ((int64_t)fx - base) >> 16;
				if (lx < 0) lx = 0;
				else if (lx >= w) lx = w - 1;
				d2s_xmap[i] = (uint16_t)lx;
			}
			d2s_xmap_pw = pw;
			d2s_xmap_lw = lw;
			d2s_xmap_scale = (uint32_t)d2s_fb_scale;
			d2s_xmap_dx = dx;
			d2s_xmap_w = w;
			d2s_xmap_px0 = px0;
			d2s_xmap_px1 = px1;
		}
		int64_t prev_ly = -1;
		size_t row_bytes = (size_t)count * 4;
		for (uint64_t py = py0; py < py1; py++) {
			int64_t ly = (int64_t)((((py - oy) << 16) + (1 << 15)) * iy >> 32) - dy;
			if (ly < 0) ly = 0;
			else if (ly >= h) ly = h - 1;
			uint32_t *drow = (uint32_t *)(panel + py * rowBytes) + px0;
			if (ly != prev_ly) {
				prev_ly = ly;
				const uint32_t *srow = (const uint32_t *)(src + (uint64_t)(sy + ly) * sbpr) + sx;
				uint32_t *lb = d2s_linebuf;
				const uint16_t *xm = d2s_xmap;
				uint32_t i = 0;
				for (; i + 8 <= count; i += 8) {
					lb[i + 0] = srow[xm[i + 0]];
					lb[i + 1] = srow[xm[i + 1]];
					lb[i + 2] = srow[xm[i + 2]];
					lb[i + 3] = srow[xm[i + 3]];
					lb[i + 4] = srow[xm[i + 4]];
					lb[i + 5] = srow[xm[i + 5]];
					lb[i + 6] = srow[xm[i + 6]];
					lb[i + 7] = srow[xm[i + 7]];
				}
				for (; i < count; i++) {
					lb[i] = srow[xm[i]];
				}
			}
			/* Write sequentially from L1-cached linebuf into WC framebuffer */
			memcpy(drow, d2s_linebuf, row_bytes);
		}
	} else {
		for (uint64_t py = py0; py < py1; py++) {
			int64_t ly = (int64_t)((((py - oy) << 16) + (1 << 15)) * iy >> 32) - dy;
			ly = ly < 0 ? 0 : (ly >= h ? h - 1 : ly);
			const uint32_t *srow = (const uint32_t *)(src + (uint64_t)(sy + ly) * sbpr) + sx;
			uint32_t *drow = (uint32_t *)(panel + py * rowBytes);
			uint64_t fx = (((px0 - ox) << 16) + (1 << 15)) * ix >> 16;
			int64_t base = (int64_t)dx << 16;
			for (uint64_t px = px0; px < px1; px++, fx += ix) {
				int64_t lx = ((int64_t)fx - base) >> 16;
				lx = lx < 0 ? 0 : (lx >= w ? w - 1 : lx);
				drow[px] = srow[lx];
			}
		}
	}
	uint64_t t1 = mach_absolute_time(), ns = 0;
	absolutetime_to_nanoseconds(t1 - t0, &ns);
	d2s_fb_perf_swaps++;
	d2s_fb_perf_us += ns / 1000;
	if (d2s_fb_perf_since == 0) {
		d2s_fb_perf_since = t1;
	} else {
		uint64_t span_ns = 0;
		absolutetime_to_nanoseconds(t1 - d2s_fb_perf_since, &span_ns);
		if (span_ns >= 10000000000ull) {
			IOLog("SWEET FB PERF: 10s swaps=%llu present=%llums (avg %lluus)\n",
			    (unsigned long long)d2s_fb_perf_swaps,
			    (unsigned long long)(d2s_fb_perf_us / 1000),
			    (unsigned long long)(d2s_fb_perf_swaps ? d2s_fb_perf_us / d2s_fb_perf_swaps : 0));
			d2s_fb_perf_since = t1;
			d2s_fb_perf_swaps = 0;
			d2s_fb_perf_us = 0;
		}
	}
}
#endif

void
AppleCLCD::present(const uint8_t *rec)
{
	uint32_t mask = get32(rec, 0x104);
	IOLockLock(fPresentLock);
#if defined(DREAMLTE) && !defined(D2S)
	sweet_fb_wait_frame_done();
#endif


	if (!fConsolePaused) {
		int quiet = 0;
		fConsolePaused = true;
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
		if (PE_parse_boot_argn("a5fb_noconsole", &quiet, sizeof(quiet)) && quiet != 0) {
#else
		if (PE_parse_boot_argn("sweetfb_noconsole", &quiet, sizeof(quiet)) && quiet != 0) {
#endif
			/* Not PE_initialize_console(kPEDisableScreen): its console switch
			 * writes the read-only-late cons_ops_index and panics. */
			sweet_console_muted = 1;
		}
	}

	for (uint32_t layer = 0; layer < SWEET_FB_LAYERS; layer++) {
		uint32_t id = get32(rec, 0x54 + 4 * layer);
		const uint8_t *a = rec + 0x64 + 16 * layer;
		const uint8_t *b = rec + 0xc4 + 16 * layer;
		int32_t sx = (int32_t)get32(a, 0), sy = (int32_t)get32(a, 4);
		int32_t dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
		int32_t w = (int32_t)get32(b, 8), h = (int32_t)get32(b, 12);

		if (!(mask & (1u << layer)) || id == 0) {
			continue;
		}
		SweetSurface *s = sweet_surface_copy(id);
		if (sweet_fb_swaps_logged < 16) {
			sweet_fb_swaps_logged++;
			IOLog("SWEET FB: swap %u layer %u surface %u %ux%u fmt 0x%x bpr %u a %d,%d %ux%u b %d,%d %dx%d\n",
			    get32(rec, 0x50), layer, id, s ? s->width : 0, s ? s->height : 0,
			    s ? s->pixelFormat : 0, s ? s->bytesPerRow : 0, sx, sy, get32(a, 8),
			    get32(a, 12), dx, dy, w, h);
		}
		if (s == NULL || s == fSurface) {
			OSSafeReleaseNULL(s);
			continue;
		}
#if defined(D2S)
		(void)HakiosMaliDrawn(s, 200);
#endif
		uintptr_t src = s->kernelAddress();
		uint32_t bpe = s->bytesPerElement ? s->bytesPerElement : 4;
		if (w <= 0 || h <= 0) {
			w = (int32_t)s->width;
			h = (int32_t)s->height;
		}
		if (sx < 0 || sy < 0) {
			sx = sy = 0;
		}
		if (dx < 0 || dy < 0) {
			dx = dy = 0;
		}
#if defined(D2S)
		if (fLogicalW == fWidth && fLogicalH == fHeight && s->scanoutPhys != 0 &&
		    dx == 0 && dy == 0 && sx == 0 && sy == 0 &&
		    w == (int32_t)fWidth && h == (int32_t)fHeight &&
		    (mask & ~((1u << (layer + 1)) - 1)) == 0 &&
		    b2l_zc_show(s->scanoutPhys, s->bytesPerRow)) {
			s->release();
			continue;
		}
#endif
#if defined(D2S)
		if (d2s_fb_scale != 0 && (fLogicalW != fWidth || fLogicalH != fHeight)) {
			/* clip in logical space, then scale onto the panel */
			if (w > (int32_t)s->width - sx) {
				w = (int32_t)s->width - sx;
			}
			if (h > (int32_t)s->height - sy) {
				h = (int32_t)s->height - sy;
			}
			if (w > (int32_t)fLogicalW - dx) {
				w = (int32_t)fLogicalW - dx;
			}
			if (h > (int32_t)fLogicalH - dy) {
				h = (int32_t)fLogicalH - dy;
			}
			uint64_t end = (uint64_t)s->offset + (uint64_t)(sy + h - 1) * s->bytesPerRow +
			    (uint64_t)(sx + w) * 4;
			if (src != 0 && bpe == 4 && w > 0 && h > 0 && s->elementWidth == 1 &&
			    s->elementHeight == 1 && s->memory != NULL && end + s->wrapDelta <= s->memory->getLength()) {
				d2s_present_scaled(fPixels, fRowBytes, fWidth, fHeight, fLogicalW, fLogicalH,
				    (const uint8_t *)(src + s->offset), s->bytesPerRow, sx, sy, dx, dy, w, h);
			}
			s->release();
			continue;
		}
#endif
		/* Logical (presented) display coordinates -> panel coordinates. */
		dx -= fOffX;
		dy -= fOffY;
		if (dx < 0) {
			sx -= dx;
			w += dx;
			dx = 0;
		}
		if (dy < 0) {
			sy -= dy;
			h += dy;
			dy = 0;
		}
		if (w > (int32_t)s->width - sx) {
			w = (int32_t)s->width - sx;
		}
		if (h > (int32_t)s->height - sy) {
			h = (int32_t)s->height - sy;
		}
		if (w > (int32_t)fWidth - dx) {
			w = (int32_t)fWidth - dx;
		}
		if (h > (int32_t)fHeight - dy) {
			h = (int32_t)fHeight - dy;
		}
		uint64_t last = (uint64_t)s->offset + (uint64_t)(sy + h - 1) * s->bytesPerRow +
		    (uint64_t)(sx + w) * 4;
		if (w <= 0 || h <= 0 || s->elementWidth != 1 || s->elementHeight != 1 ||
		    s->memory == NULL || last + s->wrapDelta > s->memory->getLength()) {
			src = 0;
		}
		if (src != 0 && bpe == 4) {
#if defined(D2S)
			(void)b2l_zc_show(fPhys, fRowBytes);
#endif
			for (int32_t y = 0; y < h; y++) {
				memcpy((void *)(fPixels + (uint64_t)(dy + y) * fRowBytes + (uint64_t)dx * 4),
				    (const void *)(src + s->offset + (uint64_t)(sy + y) * s->bytesPerRow + (uint64_t)sx * 4),
				    (size_t)w * 4);
			}
		}
		s->release();
	}
	IOLockUnlock(fPresentLock);
}

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService *provider)
{
	fFB = OSDynamicCast(AppleCLCD, provider);
	if (fFB == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fFB->addClient(this);
	return true;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fFB != NULL) {
		fFB->removeClient(this);
		IOLockLock(fFB->fLock);
		mach_port_t old = fPort;
		fPort = MACH_PORT_NULL;
		IOLockUnlock(fFB->fLock);
		if (old != MACH_PORT_NULL) {
			releaseNotificationPort(old);
		}
	}
	terminate();
	return kIOReturnSuccess;
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, __unused UInt32 type,
    __unused io_user_reference_t refCon)
{
	mach_port_t old;
	IOLockLock(fFB->fLock);
	old = fPort;
	fPort = port;
	IOLockUnlock(fFB->fLock);
	if (old != MACH_PORT_NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

/* Called with the framebuffer lock held. */
void
IOMobileFramebufferUserClient::notify(uint32_t type, const uint64_t *values, uint32_t count)
{
	OSAsyncReference64 ref;

	if (type >= SWEET_FB_NOTIFY_TYPES || fFunc[type] == 0 || fPort == MACH_PORT_NULL) {
		return;
	}
	bzero(ref, sizeof(ref));
	setAsyncReference64(ref, fPort, (mach_vm_address_t)fFunc[type], fRefcon[type], fTask);
	sendAsyncResult64WithOptions(ref, kIOReturnSuccess, (io_user_reference_t *)values, count,
	    kIOUserNotifyOptionCanDrop);
}

static uint64_t sweet_fb_logged;        /* selectors already logged (< 64) */

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	IOReturn ret = kIOReturnSuccess;
	uint64_t out[2] = { 0, 0 };
	uint32_t outCount = 0;

	switch (selector) {
	case kSweetFBGetLayerDefaultSurface:
#if defined(D2S)
		out[0] = sweet_surface_port_in_task(
		    fFB->fClientSurface != NULL ? fFB->fClientSurface : fFB->fSurface, fTask);
#else
		out[0] = sweet_surface_port_in_task(fFB->fSurface, fTask);
#endif
		outCount = 1;
		break;
	case kSweetFBSwapBegin:
		IOLockLock(fFB->fLock);
		out[0] = ++fFB->fSwapID;
		IOLockUnlock(fFB->fLock);
		outCount = 1;
		break;
	case kSweetFBSwapEnd: {
		uint8_t rec[SWEET_FB_SWAP_REC_SIZE];
		if (args->structureInputDescriptor != NULL ||
		    args->structureInputSize < SWEET_FB_SWAP_REC_SIZE) {
			ret = kIOReturnBadArgument;
			break;
		}
		memcpy(rec, args->structureInput, sizeof(rec));
		fFB->swap(rec);
		break;
	}
	case kSweetFBGetID:
		out[0] = 0;
		outCount = 1;
		break;
	case kSweetFBGetDisplaySize:
		out[0] = fFB->fLogicalW;
		out[1] = fFB->fLogicalH;
		outCount = 2;
		break;
	case kSweetFBIsMainDisplay:
		out[0] = 1;
		outCount = 1;
		break;
	case kSweetFBGetDotPitch:
		out[0] = SWEET_FB_DOT_PITCH;
		outCount = 1;
		break;
	case kSweetFBNotifications:
		if (args->scalarInputCount >= 3 && args->scalarInput[2] < SWEET_FB_NOTIFY_TYPES) {
			uint32_t type = (uint32_t)args->scalarInput[2];
			IOLockLock(fFB->fLock);
			fFunc[type] = args->scalarInput[0];
			fRefcon[type] = args->scalarInput[1];
			IOLockUnlock(fFB->fLock);
			char name[32];
			proc_selfname(name, sizeof(name));
			IOLog("SWEET FB: %s notifications type %u %s\n", name, type,
			    args->scalarInput[0] ? "on" : "off");
		}
		break;
	case kSweetFBRequestPowerChange:
		if (args->scalarInputCount >= 1) {
			bool off = args->scalarInput[0] == 0;
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
			int keep_on = 0;
			if (off && PE_parse_boot_argn("a5fb_keep_on", &keep_on, sizeof(keep_on)) && keep_on) {
				IOLog("A5XELTE FB: display-off request ignored (a5fb_keep_on)\n");
				break;
			}
#endif
			bool wakeTimer = false;
			IOLockLock(fFB->fLock);
			if (off != fFB->fPowerOff) {
				fFB->fPowerOff = off;
				d2s_display_off = off ? 1 : 0;
				fFB->fFadeStep = 0;
				fFB->fDirty = true;	/* on: redraw the latest frame */
				wakeTimer = !off;
			}
			IOLockUnlock(fFB->fLock);
			if (wakeTimer) {
				fFB->wakeVsync(SWEET_FB_VSYNC_US);
			}
			IOLog("SWEET FB: display %s\n", off ? "off" : "on");
		}
		break;
	case kSweetFBSwapWait:
	default:
		break;
	}

	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = i < outCount ? out[i] : 0;
	}
	if (args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	if (selector >= 64 || !(sweet_fb_logged & (1ULL << selector))) {
		if (selector < 64) {
			sweet_fb_logged |= 1ULL << selector;
		}
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("SWEET FB: %s sel %u in %u/%u out %u/%u -> 0x%x\n", name, selector,
		    args->scalarInputCount, args->structureInputSize,
		    args->scalarOutputCount, args->structureOutputSize, ret);
	}
	return ret;
}
#endif /* SWEET || A5XELTE */

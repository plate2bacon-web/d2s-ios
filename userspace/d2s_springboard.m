// SPDX-License-Identifier: BSD-2-Clause
// d2s-springboard: SpringBoard enhancements for Galaxy Note 10+ (iPhone10,3 / iOS 16.7.16)
//   - Wallpaper placeholder behind/over PosterBoard black remote views (b2l-springboard.m)
//   - Drop arm64e capability check on CCSModuleMetadata so Control Center loads all modules
//   - Raise SpringBoard animation frame-rate caps (<60 -> 60 fps, Jesvi-iOS inject_sb.c)
//   - Plain vibrancy mode when software CoreAnimation is active (BSUIVibrancyEffectViewDisabled)
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <math.h>
#include <dlfcn.h>
#include <mach-o/getsect.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define B2L_FORCE_WALLPAPER 1
static const NSInteger kB2LTag = 0x42324c42;
static unsigned rounds;
static FILE *b2l_logfile;

static void b2l_log(NSString *s)
{
    if (!b2l_logfile) b2l_logfile = fopen("/private/var/mobile/Library/Logs/b2l-springboard.log", "a");
    if (b2l_logfile) { fprintf(b2l_logfile, "%s\n", s.UTF8String); fflush(b2l_logfile); }
}

static BOOL wants_placeholder(UIWindow *w)
{
    NSString *n = NSStringFromClass([w class]);
    NSString *r = w.rootViewController ? NSStringFromClass([w.rootViewController class]) : @"";
    return [n rangeOfString:@"Wallpaper" options:NSCaseInsensitiveSearch].location != NSNotFound ||
           [r rangeOfString:@"Wallpaper" options:NSCaseInsensitiveSearch].location != NSNotFound;
}

static UIImage *b2l_owner_wallpaper(void)
{
    Dl_info info;
    unsigned long size = 0;
    if (!dladdr((const void *)&b2l_owner_wallpaper, &info) || !info.dli_fbase) return nil;
    uint8_t *data = getsectiondata((const struct mach_header_64 *)info.dli_fbase, "__DATA", "__b2l_wall", &size);
    if (!data || size < 1024) return nil;
    UIImage *jpeg = [UIImage imageWithData:[NSData dataWithBytesNoCopy:data length:size freeWhenDone:NO]];
    UIImage *img = nil;
    if (jpeg) {
        CGSize screen = UIScreen.mainScreen.bounds.size;
        UIGraphicsImageRendererFormat *f = [UIGraphicsImageRendererFormat preferredFormat];
        f.opaque = YES;
        f.preferredRange = UIGraphicsImageRendererFormatRangeStandard;
        UIGraphicsImageRenderer *r = [[UIGraphicsImageRenderer alloc] initWithSize:screen format:f];
        img = [r imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
            (void)ctx;
            CGSize js = jpeg.size;
            CGFloat k = MAX(screen.width / js.width, screen.height / js.height);
            CGSize d = CGSizeMake(js.width * k, js.height * k);
            [jpeg drawInRect:CGRectMake((screen.width - d.width) / 2, (screen.height - d.height) / 2, d.width, d.height)];
        }];
    }
    return img;
}

static UIImage *b2l_wallpaper(CGSize size)
{
    static UIImage *img;
    if (img) return img;
    img = b2l_owner_wallpaper();
    if (img) return img;
    if (size.width < 1 || size.height < 1) size = UIScreen.mainScreen.bounds.size;
    UIGraphicsImageRendererFormat *f = [UIGraphicsImageRendererFormat preferredFormat];
    f.opaque = YES;
    f.preferredRange = UIGraphicsImageRendererFormatRangeStandard;
    UIGraphicsImageRenderer *r = [[UIGraphicsImageRenderer alloc] initWithSize:size format:f];
    img = [r imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
        CGContextRef c = ctx.CGContext;
        CGFloat W = size.width, H = size.height;
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGFloat comps[] = { 0.13, 0.05, 0.32, 1,   0.04, 0.30, 0.50, 1,   0.93, 0.42, 0.22, 1 };
        CGFloat locs[] = { 0, 0.55, 1 };
        CGGradientRef g = CGGradientCreateWithColorComponents(cs, comps, locs, 3);
        CGContextDrawLinearGradient(c, g, CGPointMake(0, 0), CGPointMake(W, H), 0);
        CGGradientRelease(g);
        const CGFloat blobs[][6] = {
            { 0.18, 0.12, 0.55, 1.00, 0.22, 0.55 }, { 0.88, 0.30, 0.45, 0.15, 0.90, 0.70 },
            { 0.25, 0.62, 0.55, 0.55, 0.30, 1.00 }, { 0.80, 0.86, 0.50, 1.00, 0.80, 0.20 },
            { 0.55, 0.42, 0.30, 0.20, 0.55, 1.00 },
        };
        for (unsigned i = 0; i < sizeof(blobs) / sizeof(blobs[0]); i++) {
            CGFloat bc[] = { blobs[i][3], blobs[i][4], blobs[i][5], 0.80, blobs[i][3], blobs[i][4], blobs[i][5], 0.0 };
            CGFloat bl[] = { 0, 1 };
            CGGradientRef rg = CGGradientCreateWithColorComponents(cs, bc, bl, 2);
            CGPoint p = CGPointMake(blobs[i][0] * W, blobs[i][1] * H);
            CGContextDrawRadialGradient(c, rg, p, 0, p, blobs[i][2] * W, 0);
            CGGradientRelease(rg);
        }
        CGColorSpaceRelease(cs);
    }];
    return img;
}

static void give_placeholder(UIWindow *w, BOOL on_top)
{
    UIView *v = [w viewWithTag:kB2LTag];
    if (v) {
        if (on_top && w.subviews.lastObject != v) [w bringSubviewToFront:v];
        return;
    }
    UIImageView *iv = [[UIImageView alloc] initWithFrame:w.bounds];
    iv.image = b2l_wallpaper(UIScreen.mainScreen.bounds.size);
    iv.contentMode = UIViewContentModeScaleAspectFill;
    iv.clipsToBounds = YES;
    v = iv;
    v.tag = kB2LTag;
    v.userInteractionEnabled = NO;
    v.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    v.backgroundColor = [UIColor colorWithRed:0.07 green:0.30 blue:0.78 alpha:1.0];
    if (on_top) [w addSubview:v]; else [w insertSubview:v atIndex:0];
}

static NSArray *all_windows(void)
{
    SEL s = NSSelectorFromString(@"allWindowsIncludingInternalWindows:onlyVisibleWindows:");
    if ([UIWindow respondsToSelector:s]) {
        NSArray *(*f)(id, SEL, BOOL, BOOL) = (void *)objc_msgSend;
        return f([UIWindow class], s, YES, NO);
    }
    return @[];
}

static void look(void)
{
    rounds++;
    NSArray *ws = all_windows();
    if (rounds == 1 || rounds == 10 || rounds == 60) {
        NSMutableString *m = [NSMutableString stringWithFormat:@"round %u: %lu windows:", rounds, (unsigned long)ws.count];
        for (UIWindow *w in ws) [m appendFormat:@" %@/%@", NSStringFromClass([w class]), NSStringFromClass([w.rootViewController class])];
        b2l_log(m);
    }
    for (UIWindow *w in ws) {
        if (!B2L_FORCE_WALLPAPER) break;
        if (wants_placeholder(w)) give_placeholder(w, YES);
        else if ([NSStringFromClass([w class]) isEqualToString:@"SBHomeScreenWindow"]) give_placeholder(w, NO);
    }
    double next = rounds < 120 ? 1.0 : 10.0;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(next * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ look(); });
}

/* Drop arm64e capability check on CCSModuleMetadata */
static NSSet *(*caps_was)(id, SEL);
static NSSet *caps_without_arm64e(id self, SEL cmd)
{
    NSSet *s = caps_was(self, cmd);
    if (![s containsObject:@"arm64e"]) return s;
    NSMutableSet *m = [s mutableCopy];
    [m removeObject:@"arm64e"];
    return m;
}
static void hook_module_caps(void)
{
    static BOOL done;
    if (done) return;
    Class c = objc_getClass("CCSModuleMetadata");
    Method meth = c ? class_getInstanceMethod(c, NSSelectorFromString(@"requiredDeviceCapabilities")) : NULL;
    if (!meth) return;
    caps_was = (NSSet *(*)(id, SEL))method_setImplementation(meth, (IMP)caps_without_arm64e);
    done = YES;
    b2l_log(@"CCSModuleMetadata requiredDeviceCapabilities: arm64e dropped");
}

/* Raise SpringBoard 20-30 fps caps to 60 fps (Jesvi-iOS sb_fps_hooks) */
#define SB_FPS_FLOOR 60.0f
typedef struct { float minimum, maximum, preferred; } sb_frame_rate_range;
static void (*orig_fluid_set_range)(id, SEL, sb_frame_rate_range, unsigned);
static void (*orig_anim_set_range)(id, SEL, sb_frame_rate_range, unsigned);
static sb_frame_rate_range sb_fps_raise(sb_frame_rate_range r)
{
    if (r.maximum > 0.0f && r.maximum < SB_FPS_FLOOR) {
        r.maximum = SB_FPS_FLOOR;
        r.preferred = SB_FPS_FLOOR;
    }
    return r;
}
static void d2s_fluid_set_range(id self, SEL cmd, sb_frame_rate_range r, unsigned reason)
{
    orig_fluid_set_range(self, cmd, sb_fps_raise(r), reason);
}
static void d2s_anim_set_range(id self, SEL cmd, sb_frame_rate_range r, unsigned reason)
{
    orig_anim_set_range(self, cmd, sb_fps_raise(r), reason);
}
static void hook_sb_fps(void)
{
    static BOOL done_f, done_a;
    if (!done_f) {
        Class c = objc_getClass("SBFFluidBehaviorSettings");
        Method m = c ? class_getInstanceMethod(c, NSSelectorFromString(@"setFrameRateRange:highFrameRateReason:")) : NULL;
        if (m) { orig_fluid_set_range = (void *)method_setImplementation(m, (IMP)d2s_fluid_set_range); done_f = YES; }
    }
    if (!done_a) {
        Class c = objc_getClass("SBFAnimationSettings");
        Method m = c ? class_getInstanceMethod(c, NSSelectorFromString(@"setFrameRateRange:highFrameRateReason:")) : NULL;
        if (m) { orig_anim_set_range = (void *)method_setImplementation(m, (IMP)d2s_anim_set_range); done_a = YES; }
    }
}

static void apply_plain_vibrancy_if_needed(void)
{
    BOOL want_plain = NO;
    if (access("/var/tmp/d2s_no_bb_metal", F_OK) == 0 || access("/var/tmp/d2s_plain_vibrancy", F_OK) == 0) {
        want_plain = YES;
    } else {
        char args[1024] = "";
        size_t len = sizeof(args) - 1;
        if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && strstr(args, "b2l_metal_ui=0") != NULL) {
            want_plain = YES;
        }
    }
    if (want_plain) {
        CFPreferencesSetAppValue(CFSTR("BSUIVibrancyEffectViewDisabled"), kCFBooleanTrue, kCFPreferencesCurrentApplication);
        b2l_log(@"BSUIVibrancyEffectViewDisabled=true (CPU vibrancy fix)");
    } else {
        CFPreferencesSetAppValue(CFSTR("BSUIVibrancyEffectViewDisabled"), NULL, kCFPreferencesCurrentApplication);
    }
}

__attribute__((constructor)) static void d2s_springboard_init(void)
{
    b2l_log(@"d2s-springboard (sb_fps + vibrancy + rotation-ready) loaded");
    /* Never call objc_getClass("CCSModuleMetadata") or CFPreferences under dyld's loader lock:
     * ControlCenterServices +load queries LaunchServices synchronously and deadlocks SpringBoard t0! */
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        apply_plain_vibrancy_if_needed();
        hook_module_caps();
        hook_sb_fps();
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        hook_module_caps();
        hook_sb_fps();
        look();
    });
}

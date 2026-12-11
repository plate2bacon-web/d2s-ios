/*
 * Copyright (c) 2026 the B2L port authors. Licensed under the Apple Public Source License 2.0 as the XNU it is part of.
 *
 * D2S / B1L-0044 (Metal): publishes IOAcceleratorES so Metal.framework loads
 * /System/Library/Extensions/D2SMetalv1.bundle (B2LMetalUIDevice -> HakiosMetalDevice).
 * Automatic fallback disables Metal if backboardd launches 3 times.
 * Kill switches: boot-arg b2l_metal=0 or b2l_metal_ui=0.
 */
#include <pexpert/arm64/board_config.h>

#if defined(D2S)

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>

class IOAcceleratorES : public IOService
{
	OSDeclareDefaultStructors(IOAcceleratorES);
};
OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

extern "C" void b2l_metal_accel_start(void);
extern "C" void b2l_metal_ui_fallback(void);

static IOAcceleratorES *b2l_accel;

void
b2l_metal_accel_start(void)
{
	int on = 1;
	IOService *platform = IOService::getPlatform();
	IOAcceleratorES *accel;

	(void)PE_parse_boot_argn("b2l_metal", &on, sizeof(on));
	if (!on || platform == NULL) {
		IOLog("D2S METAL: no IOAcceleratorES (%s)\n", on ? "no platform" : "b2l_metal=0");
		return;
	}
	accel = OSTypeAlloc(IOAcceleratorES);
	if (accel == NULL || !accel->init()) {
		OSSafeReleaseNULL(accel);
		IOLog("D2S METAL: IOAcceleratorES not made\n");
		return;
	}
	int ui = 1;
	int stub_metal = 0;
	(void)PE_parse_boot_argn("b2l_metal_ui", &ui, sizeof(ui));
	(void)PE_parse_boot_argn("d2s_stub_metal", &stub_metal, sizeof(stub_metal));
	const char *plugin_name = stub_metal ? "D2SMetal" : (ui ? "HakiosMetal" : "D2SMetalOff");
	const char *plugin_class = stub_metal ? "D2SMetalDevice" : "HakiosMetalDevice";
	accel->setName("D2SMetal");
	accel->setProperty("MetalPluginName", plugin_name);
	accel->setProperty("MetalPluginClassName", plugin_class);
	accel->setProperty("IOClass", "IOAcceleratorES");
	if (!accel->attach(platform) || !accel->start(platform)) {
		IOLog("D2S METAL: IOAcceleratorES did not start\n");
		accel->release();
		return;
	}
	accel->registerService();
	b2l_accel = accel;
	accel->release();
	IOLog("D2S METAL: IOAcceleratorES published: MetalPluginName %s class %s (stub=%d b2l_metal_ui=%d)\n",
	    plugin_name, plugin_class, stub_metal, ui);
}

void
b2l_metal_ui_fallback(void)
{
	if (b2l_accel == NULL) {
		return;
	}
	b2l_accel->setProperty("MetalPluginName", "D2SMetalOff");
	b2l_accel->setProperty("MetalPluginClassName", "HakiosMetalDevice");
	IOLog("D2S METAL: backboardd started three times: disabling Metal plugin for next launch\n");
}

#endif /* D2S */

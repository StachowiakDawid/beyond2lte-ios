/* SPDX-License-Identifier: BSD-2-Clause
 * B1L-0080, Metal M6b: the plug-in Metal loads for IOAcceleratorES when the kernel's switch b2l_metal_ui is on
 * (MetalPluginName B2LMetalV4, MetalPluginClassName B2LMetalUIDevice; B2LMetalAccel.cpp). It is a thin bundle over
 * Scion's Mali driver, libhakiosmetal (linked by its install name, so every process shares the one image the tests and
 * M6a also load): B2LMetalUIDevice is HakiosMetalDevice, shown ONLY to the window server, backboardd -- QuartzCore
 * there takes it instead of the CPU renderer. Every other process gets no device from Metal's discovery, as before.
 * Log prefix "b2l-plugin:" (kern.hakios.say).
 */
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <stdlib.h>
#include <TargetConditionals.h>
#include <dlfcn.h>
#include <objc/runtime.h>

@interface HakiosMetalDevice : NSObject
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

@interface B2LMetalUIDevice : HakiosMetalDevice
@end

static void
psay(const char *format, ...)
{
	char line[400], out[440];
	va_list ap;
	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	snprintf(out, sizeof(out), "b2l-plugin: %s", line);
	(void)sysctlbyname("kern.hakios.say", NULL, NULL, out, strlen(out));
}

@implementation B2LMetalUIDevice
- (instancetype)initWithAcceleratorPort:(io_service_t)port
{
	/* B2L (B1L-0185): the window server, and the processes that draw icons, widgets and Control Center glyphs
	 * offscreen and get nothing on screen without a GPU (SpringBoard, chronod, iconservicesagent) */
	/* B1L-0269: the window server alone again, as before B1L-0185. Icons, widgets and Control Center glyphs are
	 * drawn without the GPU by Apple's own code (right, but Clock, Calendar and widgets stay empty as in 0184).
	 * Boot-arg b2l_gpu_icons=1 brings back the 0185 list, b2l_gpu_all=1 every process (the 0248 behaviour).
	 * A process the sandbox stops from reading kern.bootargs reads neither, so it stays without a GPU. */
	/* B1L-0292 (O1, docs/journal/suivi-plan-gpu.md): every process gets the Mali but those that draw the home screen's icons,
	 * widgets, snapshots and posters, whose GPU drawing is still wrong (enquete-icones-lenteur.md). The first four
	 * come back with b2l_gpu_icons=1 (here: the default), all of them with b2l_gpu_all=1; b2l_gpu_apps=0 is 0269 again (backboardd alone).
	 * Shaders are now kept on disk for every process (B1L-0290), so each compiles once, not at every boot. */
	static const char *const denied[] = { "SpringBoard", "chronod", "iconservicesagent", "WidgetRenderer_Default",
	    /* beyond2lte: those four get it by default since 2026-12-24. Without a device SpringBoard cannot read the
	     * poster snapshots PosterBoard writes (ImageIO asks the device for their layout), so the wallpaper
	     * switcher's cards are black, and Calendar and Clock have no icon. b2l_gpu_icons=0 refuses them again. */
	    /* B1L-0337: PosterBoard and MercuryPosterExtension get the Mali, to draw Apple's wallpaper.
	     * beyond2lte: SBRendererService, theirs to take a poster's picture, gets it too: without a device its
	     * NeutrinoCore aborts at every boot. b2l_gpu_poster=0 refuses it again. */
	    /* B1L-0294: Safari's pages came out white with it on the Mali (0292/0293). beyond2lte: allowed since
	     * 2026-12-24, after the fixes to depth, lines and images; b2l_gpu_web=0 refuses it again. */
	    "com.apple.WebKit.GPU" };
	const char *me = getprogname();
#if TARGET_OS_OSX
	/* B1L-0422, macOS: every process gets a device, WindowServer first (it waits for one before its first frame:
	 * "Metal device initially absent"). Without the Mali (no HakiosMali service) Mesa falls back to softpipe. */
	setenv("RWA_CPU_FALLBACK", "1", 0);
	psay("%s (pid %d) asks for a device (macOS)", me, getpid());
	self = [super initWithAcceleratorPort:port];
	psay("device %s", self != nil ? "made" : "NOT made");
	/* B1L-0436: who asked (QuartzCore's CAMetalContextCreate goes through MTLCopyAllDevices and falls back to its
	 * software renderer when that list is empty), then what Metal's two discovery calls answer 8 s later. */
	NSArray<NSString *> *st = [NSThread callStackSymbols];
	for (NSUInteger i = 1; i < st.count && i < 14; i++)
		psay("%s asked from #%lu %s", me, (unsigned long)i, [[st objectAtIndex:i] UTF8String] + 4);
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
			id (*all)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "MTLCopyAllDevices");
			id (*def)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
			NSArray *list = all != NULL ? all() : nil;
			id d = def != NULL ? def() : nil;
			psay("%s: MTLCopyAllDevices -> %lu device(s)%s%s; MTLCreateSystemDefaultDevice -> %s", getprogname(),
			    (unsigned long)list.count, list.count ? ", first " : "",
			    list.count ? object_getClassName([list objectAtIndex:0]) : "", d != nil ? object_getClassName(d) : "nil");
		});
	});
	return self;
#endif
	char args[1024] = "";
	size_t len = sizeof(args) - 1;
	(void)sysctlbyname("kern.bootargs", args, &len, NULL, 0);
	bool icons = strstr(args, "b2l_gpu_icons=0") == NULL;
	bool ok = strstr(args, "b2l_gpu_all=1") != NULL || (me != NULL && strcmp(me, "backboardd") == 0);
	if (!ok && me != NULL && strstr(args, "b2l_gpu_apps=0") == NULL) {
		ok = true;
		for (unsigned i = 0; i < sizeof(denied) / sizeof(denied[0]); i++)
			if (strcmp(me, denied[i]) == 0)
				ok = i < 4 ? icons : strstr(args, "b2l_gpu_web=0") == NULL;
		if (strcmp(me, "SBRendererService") == 0 && strstr(args, "b2l_gpu_poster=0") != NULL)
			ok = false;
	}
	if (!ok) {
		/* not the window server: no device, as the hidden plug-in of B1L-0049. NOT released: -[_MTLDevice dealloc]
		 * on an object _MTLDevice never initialised crashed SpringBoard four times a boot (B1L-0085..0087, EXC_BAD_ACCESS
		 * in its dealloc, via -[HakiosMetalDevice dealloc]); one unused object a process is the price. */
		return nil;
	}
	psay("%s (pid %d) asks for a device: the Mali's", me, getpid());
	self = [super initWithAcceleratorPort:port];
	psay("device %s", self != nil ? "made" : "NOT made");
	return self;
}
#if TARGET_OS_OSX
/* B1L-0424: macOS Metal hands each plug-in device its accelerator service after making it (WindowServer aborted on
 * "-_setAcceleratorService:" not answered). shortcut: kept unretained and unused; retain it if Metal reads it back later. */
static void *b2l_accel_service;
- (void)_setAcceleratorService:(void *)service
{
	b2l_accel_service = service;
	psay("%s: accelerator service %p", getprogname(), service);
}
- (void *)acceleratorService
{
	return b2l_accel_service;
}
#endif
@end

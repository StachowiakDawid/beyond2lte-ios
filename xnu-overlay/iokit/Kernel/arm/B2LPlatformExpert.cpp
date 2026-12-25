/* SPDX-License-Identifier: BSD-2-Clause
 * Minimal non-Apple device-tree platform for the Exynos 9820 first boot.
 */
#include <pexpert/arm64/board_config.h>
#if defined(B2L)
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <uuid/uuid.h>
#include "b2l_platform_uuid.h"
#include <arm64/b2l_diag.h>
#include "b2l_card_args.h"
#include "b2l_rtc.h"
#include <kern/clock.h>
#include <machine/machine_routines.h>
#if __has_include("b2l_build_epoch.h")
#include "b2l_build_epoch.h"    /* written by scripts/build-kernel.sh */
#else
#define B2L_BUILD_EPOCH 0
#endif

class B2LPlatformExpert : public IODTPlatformExpert {
	OSDeclareDefaultStructors(B2LPlatformExpert);
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	int haltRestart(unsigned int type) APPLE_KEXT_OVERRIDE;
	void processTopLevel(IORegistryEntry *root) APPLE_KEXT_OVERRIDE;
	const char *deleteList(void) APPLE_KEXT_OVERRIDE;
	const char *excludeList(void) APPLE_KEXT_OVERRIDE;
	long getGMTTimeOfDay(void) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(B2LPlatformExpert, IODTPlatformExpert);

/*
 * configd's InterfaceNamer reports nothing until it has opened this service, or
 * until its timeout passes, and everything that lists network interfaces waits for
 * that report: Settings froze behind it. The real class lives in IONetworkingFamily,
 * which this kernel does not have. configd only uses the connection to register
 * interfaces, and this port has none, so the user client has no methods.
 */
class IONetworkStack : public IOService {
	OSDeclareDefaultStructors(IONetworkStack);
};
OSDefineMetaClassAndStructors(IONetworkStack, IOService);

class IONetworkStackUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IONetworkStackUserClient);
public:
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(IONetworkStackUserClient, IOUserClient);

IOReturn
IONetworkStackUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" void b2l_power_init(void);
extern "C" void b2l_usb_start(void);
extern "C" void b2l_wifi_start(void);
extern "C" void b2l_perf_start(void);
extern "C" bool b2l_power_halt_restart(unsigned int type);

int
B2LPlatformExpert::haltRestart(unsigned int type)
{
	return b2l_power_halt_restart(type) ? 0 : IODTPlatformExpert::haltRestart(type);
}

/* What the loader did with the SD card's b2largs partition (b2l_card_args.h).
 * The loader's own messages are on the screen only; this one is in the log. */
static void
b2l_card_args_report(void)
{
	const char *text = NULL;
	unsigned length = 0;
	int status = b2l_card_args_find(PE_boot_args(), &text, &length);

	if (status < 0) {
		b2l_diag_record("B2L ARGS: no card arguments (no SD card handed over, or a loader without them)\n");
	} else if (status == B2L_CARD_ARGS_APPLIED) {
		b2l_diag_record("B2L ARGS: card arguments applied: %.*s\n", (int)length, text);
	} else {
		b2l_diag_record("B2L ARGS: card arguments: %s (status %d)\n", b2l_card_args_status_text(status), status);
	}
}

/* launchd loads wifid only when the device tree has one of the nodes its
 * property list names (_LimitLoadToDeviceTree: wlan, marconi-wifi, ...), and
 * the loader's tree has none. A plain top-level "wlan" without resources, made
 * before IODTPlatformExpert::start publishes the top level, so that it gets its
 * nub like /buttons or /product. HakiosWLANStart finds that nub by its name.
 * The address goes where MobileGestalt reads it first; it is not logged. */
static void
b2l_publish_wlan_node(IOService *root)
{
	IORegistryEntry *node = IORegistryEntry::fromPath("/wlan", gIODTPlane);
	bool made = false;

	if (node == nullptr && (node = OSTypeAlloc(IORegistryEntry)) != nullptr && node->init()) {
		IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
		OSData *mac = chosen ? OSDynamicCast(OSData, chosen->getProperty("mac-address-wifi0")) : nullptr;

		node->setName("wlan");
		node->setProperty("name", (void *)(uintptr_t)"wlan", sizeof("wlan"));
		node->setProperty("compatible", (void *)(uintptr_t)"samsung,brcm-wlan", sizeof("samsung,brcm-wlan"));
		if (mac != nullptr && mac->getLength() == 6) {
			node->setProperty("local-mac-address", mac);
		}
		made = node->attachToParent(root, gIODTPlane);
		OSSafeReleaseNULL(chosen);
	}
	IOLog("B2L: device tree node wlan %s\n", made ? "added" : node != nullptr ? "present or not attached" : "FAILED");
	OSSafeReleaseNULL(node);
}

static uint32_t
b2l_rtc_sram_read(void *ctx, uint32_t offset)
{
	return *(volatile uint32_t *)(((vm_offset_t *)ctx)[0] + offset);
}

static void
b2l_rtc_sram_write(void *ctx, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(((vm_offset_t *)ctx)[0] + offset) = value;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
b2l_rtc_mailbox_write(void *ctx, uint32_t offset, uint32_t value)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint32_t *)(((vm_offset_t *)ctx)[1] + offset) = value;
}

static void
b2l_rtc_delay(void *ctx __unused, uint32_t us)
{
	IODelay(us);
}

/* Seconds since 1970 by the PMIC's clock, 0 if it cannot be read. */
static int64_t
b2l_rtc_seconds(void)
{
	vm_offset_t bases[2] = { ml_io_map(B2L_ACPM_SRAM, B2L_ACPM_SRAM_BYTES), ml_io_map(B2L_ACPM_MAILBOX, B2L_ACPM_MAILBOX_BYTES) };
	const struct b2l_acpm_io io = { bases, b2l_rtc_sram_read, b2l_rtc_sram_write, b2l_rtc_mailbox_write, b2l_rtc_delay };
	uint8_t d[B2L_RTC_NREGS] = { 0 };

	if (bases[0] == 0 || bases[1] == 0) {
		IOLog("B2L RTC: map failed\n");
		return 0;
	}
	int failed = b2l_rtc_read(&io, d);
	if (failed) {
		IOLog("B2L RTC: not read, step %d\n", failed);
		return 0;
	}
	int64_t seconds = b2l_rtc_to_epoch(d);
	IOLog("B2L RTC: PMIC says 20%02u-%02u-%02u %02u:%02u:%02u UTC (%lld)\n", d[6] & 0x7f, d[5] & 0xf, d[4] & 0x1f,
	    d[2] & 0x1f, d[1] & 0x7f, d[0] & 0x7f, seconds);
	return seconds;
}

/*
 * The calendar at boot: the PMIC's clock, but never before this kernel was built, so that certificates are
 * valid even when that clock was never set. Read once; later callers get that time plus the time since.
 * iOS's own corrections are not written back to the PMIC. b2l_rtc=0 leaves the PMIC alone.
 */
long
B2LPlatformExpert::getGMTTimeOfDay(void)
{
	static int64_t base;
	static uint64_t at;
	uint64_t since = 0;

	if (base == 0) {        /* first from IOKitInitializeTime, before user space and any other caller */
		int use = 1;
		PE_parse_boot_argn("b2l_rtc", &use, sizeof(use));
		int64_t rtc = use ? b2l_rtc_seconds() : 0;
		at = mach_absolute_time();
		base = rtc > B2L_BUILD_EPOCH ? rtc : B2L_BUILD_EPOCH;
		IOLog("B2L RTC: the calendar starts at %lld, from the %s\n", base, base == rtc ? "PMIC" : "kernel's build time");
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - at, &since);
	return (long)(base + (int64_t)(since / NSEC_PER_SEC));
}

bool
B2LPlatformExpert::start(IOService *provider)
{
	b2l_card_args_report();
	b2l_power_init();
	b2l_usb_start();
	b2l_wifi_start();
	b2l_perf_start();
	IOLog("B2L: starting device-tree platform expert\n");
	b2l_publish_wlan_node(provider);
	if (!IODTPlatformExpert::start(provider)) {
		return false;
	}
    IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
    OSData *wifi=chosen?OSDynamicCast(OSData,chosen->getProperty("mac-address-wifi0")):nullptr;
    bool wifiPresent=wifi&&wifi->getLength()==6;
    IOLog("B2L: WiFi MAC metadata %s (address redacted)\n",wifiPresent?"present, 6 bytes":"absent");
    if(provider->getProperty(kIOPlatformUUIDKey)==nullptr){
        uint8_t uuid[16];
        uuid_string_t text;
        b2l_platform_uuid(wifiPresent?wifi->getBytesNoCopy():nullptr,wifiPresent?wifi->getLength():0,uuid);
        uuid_unparse(uuid,text);
        OSString *string=OSString::withCString(text);
        provider->setProperty(kIOPlatformUUIDKey,string);
        publishResource(kIOPlatformUUIDKey,string);
        OSSafeReleaseNULL(string);
        IOLog("B2L: IOPlatformUUID published, %s\n",wifiPresent?"unit-specific":"constant");
    }
    if(chosen)chosen->release();
    uint32_t sleepDisabled=0;
    if(PE_get_default("sleep-disabled",&sleepDisabled,sizeof(sleepDisabled)) && sleepDisabled)
        IOLog("B2L PM: system sleep disabled until CPU suspend/resume support is available\n");

	/* The time source is getGMTTimeOfDay below: without this the kernel waits 30 s for one, then starts in 1970. */
	publishResource("IORTC");
	registerService();
	IONetworkStack *stack = OSTypeAlloc(IONetworkStack);
	if (stack != nullptr && stack->init() && stack->attach(this)) {
		stack->setProperty(kIOUserClientClassKey, "IONetworkStackUserClient");
		stack->registerService();
	}
	OSSafeReleaseNULL(stack);
	IOLog("B2L: platform expert registered; software product iPhone17,2, Samsung B2L hardware\n");
	return true;
}

const char *B2LPlatformExpert::deleteList(void) { return "()"; }
const char *B2LPlatformExpert::excludeList(void)
{
	return "('chosen', 'defaults', 'cpus', 'options')";
}

void
B2LPlatformExpert::processTopLevel(IORegistryEntry *root)
{
	/* There is no Apple NVRAM /options service.  Publish the real boot CPU
	 * without fabricating a firmware NVRAM device. */
	IORegistryEntry *cpus = root->childFromPath("cpus", gIODTPlane);
	if (cpus != nullptr) {
		createNubs(this, IODTFindMatchingEntries(cpus, kIODTExclusive, nullptr));
		cpus->release();
	}
	createNubs(this, IODTFindMatchingEntries(root, kIODTExclusive, excludeList()));
    IORegistryEntry *armio=root->childFromPath("arm-io",gIODTPlane);
    if(armio){createNubs(this,IODTFindMatchingEntries(armio,kIODTExclusive,"('gic')"));armio->release();}

}
#endif

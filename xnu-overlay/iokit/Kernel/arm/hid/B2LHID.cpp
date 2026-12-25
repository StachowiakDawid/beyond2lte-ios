/*
 * B2L: HID event services for the iOS userland (backboardd's HID event
 * system).
 *
 * backboardd watches for IOService objects with HIDServiceSupport = true,
 * opens them with IOServiceOpen type 'esuc' (IOHIDEventServiceUserClient,
 * compiled here from IOHIDFamily-1915.140.3, the version the iOS 16.7
 * userland ships) and reads serialized IOHIDEvents from the user client's
 * shared queue. This file has the minimal IOHIDEventService base class and
 * two services:
 *
 *   B2LHIDButtons  consumer-control keys (power, volume, home)
 *   B2LHIDTouch    the built-in touch screen (digitizer collections)
 *
 * Hardware drivers feed them through the C entry points b2l_hid_key()
 * and b2l_hid_touch_frame(). Boot-arg b2lhidtest=N (seconds) presses Home
 * every N seconds, to test the event path without input hardware.
 */
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <libkern/c++/OSArray.h>
#include <pexpert/pexpert.h>

#include "IOHIDEventService.h"
#include "IOHIDEventServiceUserClient.h"
#include "IOHIDEvent.h"
#include "IOHIDKeys.h"
#include "IOHIDPrivateKeys.h"
#include "IOHIDUsageTables.h"
#include "b2l_tap_wake.h"
#include "b2l_touch.h"

extern "C" uint64_t mach_absolute_time(void);

/* One open client: the user client and its event callback. */
class IOHIDEventServiceClient : public OSObject {
	OSDeclareDefaultStructors(IOHIDEventServiceClient);
public:
	bool                       initClient() { return OSObject::init(); }
	IOService                 *client;
	void                      *context;
	IOHIDEventService::Action  action;
};
OSDefineMetaClassAndStructors(IOHIDEventServiceClient, OSObject);

#define super IOService
OSDefineMetaClassAndStructors(IOHIDEventService, IOService);

bool
IOHIDEventService::start(IOService *provider)
{
	if (!super::start(provider)) {
		return false;
	}
	_clientLock = IOLockAlloc();
	_clients = OSArray::withCapacity(2);
	_hidWorkLoop = IOWorkLoop::workLoop();
	if (!_clientLock || !_clients || !_hidWorkLoop) {
		return false;
	}
	_hidGate = IOCommandGate::commandGate(this);
	if (!_hidGate || _hidWorkLoop->addEventSource(_hidGate) != kIOReturnSuccess) {
		return false;
	}

	OSString *transport = getTransport();
	OSString *product = getProduct();
	setProperty(kIOHIDTransportKey, transport);
	setProperty(kIOHIDProductKey, product);
	setProperty(kIOHIDManufacturerKey, "Samsung");
	setProperty(kIOHIDVendorIDKey, getVendorID(), 32);
	setProperty(kIOHIDProductIDKey, getProductID(), 32);
	setProperty(kIOHIDLocationIDKey, (unsigned long long)getProductID(), 32);
	setProperty(kIOHIDReportIntervalKey, getReportInterval(), 32);
	setProperty(kIOHIDPrimaryUsagePageKey, getPrimaryUsagePage(), 32);
	setProperty(kIOHIDPrimaryUsageKey, getPrimaryUsage(), 32);
	setProperty(kIOHIDBuiltInKey, kOSBooleanTrue);
	OSSafeReleaseNULL(transport);
	OSSafeReleaseNULL(product);

	OSDictionary *pair = OSDictionary::withCapacity(2);
	OSArray *pairs = OSArray::withCapacity(1);
	OSNumber *page = OSNumber::withNumber(getPrimaryUsagePage(), 32);
	OSNumber *usage = OSNumber::withNumber(getPrimaryUsage(), 32);
	if (pair && pairs && page && usage) {
		pair->setObject(kIOHIDDeviceUsagePageKey, page);
		pair->setObject(kIOHIDDeviceUsageKey, usage);
		pairs->setObject(pair);
		setProperty(kIOHIDDeviceUsagePairsKey, pairs);
	}
	OSSafeReleaseNULL(pair);
	OSSafeReleaseNULL(pairs);
	OSSafeReleaseNULL(page);
	OSSafeReleaseNULL(usage);

	/* What IOHIDFamily's "IOHIDEventServiceUserClient" personality merges in. */
	setProperty("HIDServiceSupport", kOSBooleanTrue);
	setProperty("IOUserClientClass", "IOHIDEventServiceUserClient");
	return true;
}

void
IOHIDEventService::free(void)
{
	if (_hidGate && _hidWorkLoop) {
		_hidWorkLoop->removeEventSource(_hidGate);
	}
	OSSafeReleaseNULL(_hidGate);
	OSSafeReleaseNULL(_hidWorkLoop);
	OSSafeReleaseNULL(_clients);
	if (_clientLock) {
		IOLockFree(_clientLock);
		_clientLock = NULL;
	}
	super::free();
}

bool
IOHIDEventService::open(IOService *client, IOOptionBits options, void *context, Action action)
{
	IOHIDEventServiceClient *data = OSTypeAlloc(IOHIDEventServiceClient);
	bool ok = false;

	if (data && data->initClient()) {
		data->client = client;
		data->context = context;
		data->action = action;
		ok = super::open(client, options, data);
	}
	OSSafeReleaseNULL(data);
	IOLog("B2L HID: %s open by %s -> %d\n", getName(), client ? client->getName() : "?", ok);
	return ok;
}

void
IOHIDEventService::close(IOService *forClient, IOOptionBits options)
{
	super::close(forClient, options);
}

bool
IOHIDEventService::handleOpen(IOService *client, IOOptionBits options __unused, void *argument)
{
	IOHIDEventServiceClient *data = OSDynamicCast(IOHIDEventServiceClient, (OSObject *)argument);
	bool ok = false;

	if (!data) {
		return false;
	}
	IOLockLock(_clientLock);
	if (!handleIsOpenLocked(client)) {
		/* Copy on write: dispatchEvent iterates a snapshot without the lock. */
		OSArray *next = OSArray::withArray(_clients, _clients->getCount() + 1);
		if (next && next->setObject(data)) {
			_clients->release();
			_clients = next;
			ok = true;
		} else {
			OSSafeReleaseNULL(next);
		}
	}
	IOLockUnlock(_clientLock);
	return ok;
}

void
IOHIDEventService::handleClose(IOService *client, IOOptionBits options __unused)
{
	IOLockLock(_clientLock);
	OSArray *next = OSArray::withCapacity(_clients->getCount());
	if (next) {
		for (unsigned int i = 0; i < _clients->getCount(); i++) {
			IOHIDEventServiceClient *data = (IOHIDEventServiceClient *)_clients->getObject(i);
			if (data->client != client) {
				next->setObject(data);
			}
		}
		_clients->release();
		_clients = next;
	}
	IOLockUnlock(_clientLock);
}

bool
IOHIDEventService::handleIsOpenLocked(const IOService *client) const
{
	for (unsigned int i = 0; i < _clients->getCount(); i++) {
		IOHIDEventServiceClient *data = (IOHIDEventServiceClient *)_clients->getObject(i);
		if (client == NULL || data->client == client) {
			return true;
		}
	}
	return false;
}

bool
IOHIDEventService::handleIsOpen(const IOService *client) const
{
	IOLockLock(_clientLock);
	bool open = handleIsOpenLocked(client);
	IOLockUnlock(_clientLock);
	return open;
}

void
IOHIDEventService::dispatchEvent(IOHIDEvent *event, IOOptionBits options)
{
	OSArray *clients;

	event->setSenderID(getRegistryEntryID());
	IOLockLock(_clientLock);
	clients = _clients;
	clients->retain();
	IOLockUnlock(_clientLock);

	for (unsigned int i = 0; i < clients->getCount(); i++) {
		IOHIDEventServiceClient *data = (IOHIDEventServiceClient *)clients->getObject(i);
		if (data->action) {
			(*data->action)(data->client, this, data->context, event, options);
		}
	}
	clients->release();
}

IOHIDEvent *
IOHIDEventService::copyEvent(IOHIDEventType type __unused, IOHIDEvent *matching __unused, IOOptionBits options __unused)
{
	return NULL;
}

IOHIDEvent *
IOHIDEventService::copyMatchingEvent(OSDictionary *matching __unused)
{
	return NULL;
}

IOReturn
IOHIDEventService::setElementValue(UInt32 usagePage __unused, UInt32 usage __unused, UInt32 value __unused)
{
	return kIOReturnUnsupported;
}

IOReturn
IOHIDEventService::setProperties(OSObject *properties)
{
	/* The event system pushes its settings here; nothing to configure. */
	return OSDynamicCast(OSDictionary, properties) ? kIOReturnSuccess : kIOReturnBadArgument;
}

UInt32
IOHIDEventService::getPrimaryUsagePage()
{
	return 0;
}

UInt32
IOHIDEventService::getPrimaryUsage()
{
	return 0;
}

OSString *
IOHIDEventService::getTransport()
{
	return OSString::withCString("SPU");
}

OSString *
IOHIDEventService::getProduct()
{
	return OSString::withCString(getName());
}

UInt32
IOHIDEventService::getVendorID()
{
	return 0x05ac;
}

UInt32
IOHIDEventService::getProductID()
{
	return 0;
}

UInt32
IOHIDEventService::getReportInterval()
{
	return 10000;	/* us */
}

IOReturn
IOHIDEventService::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	IOUserClient *client;

	if (type != kIOHIDEventServiceUserClientType) {
		IOLog("B2L HID: %s user client type 0x%x unsupported\n", getName(), (unsigned)type);
		return super::newUserClient(owningTask, securityID, type, properties, handler);
	}
	client = OSTypeAlloc(IOHIDEventServiceUserClient);
	if (!client) {
		return kIOReturnNoMemory;
	}
	if (!client->initWithTask(owningTask, securityID, type)) {
		client->release();
		IOLog("B2L HID: %s user client init refused\n", getName());
		return kIOReturnBadArgument;
	}
	if (!client->attach(this)) {
		client->release();
		return kIOReturnUnsupported;
	}
	if (!client->start(this)) {
		client->detach(this);
		client->release();
		return kIOReturnUnsupported;
	}
	*handler = client;
	return kIOReturnSuccess;
}

/*
 * Buttons. iOS takes the side/volume/home buttons as consumer-control
 * keyboard events (AppleM68Buttons publishes the same usage pair).
 */
class B2LHIDButtons : public IOHIDEventService {
	OSDeclareDefaultStructors(B2LHIDButtons);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void key(UInt32 usage, bool down);
protected:
	virtual UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return kHIDPage_Consumer; }
	virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return kHIDUsage_Csmr_ConsumerControl; }
	virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 1; }
private:
	static void testFired(OSObject *owner, IOTimerEventSource *sender);
	IOTimerEventSource *fTest;
	UInt32 fTestSecs;
	UInt32 fTestCount;
};
OSDefineMetaClassAndStructors(B2LHIDButtons, IOHIDEventService);

/*
 * Touch screen: digitizer collection events with finger children,
 * coordinates normalized to 0..1 like IOHIDEventDriver produces for
 * absolute digitizers.
 *
 * iPhone touch firmware tells UIKit which touches came in over a screen
 * edge; the system gestures that start there (home, app switcher) only
 * follow touches marked that way. sec_ts has no such report, so a touch
 * whose first sample lies within a physical distance of the glass edge is
 * marked FromEdgeTip until it lifts. Boot argument b2l_touch_edge_um sets
 * that distance in micrometres (default 4000); 0 marks nothing. It is read
 * when a touch begins, so a test plan's bootarg step can change it.
 */
#define B2L_TOUCH_WIDTH_MM  68
#define B2L_TOUCH_HEIGHT_MM 151
#define B2L_TOUCH_EDGE_UM   4000

/* Does a first sample at x,y (0..4095 on each axis) lie within margin_um of
 * any edge of a width_mm by height_mm surface? */
extern "C" int
b2l_hid_touch_starts_at_edge(int x, int y, uint32_t margin_um, uint32_t width_mm, uint32_t height_mm)
{
	if (!margin_um || !width_mm || !height_mm) return 0;
	uint64_t reach_x = ((uint64_t)margin_um * 4095) / ((uint64_t)width_mm * 1000);
	uint64_t reach_y = ((uint64_t)margin_um * 4095) / ((uint64_t)height_mm * 1000);
	if (reach_x > 2046) reach_x = 2046;   /* the centre is never an edge */
	if (reach_y > 2046) reach_y = 2046;
	if (x < 0) x = 0;
	if (x > 4095) x = 4095;
	if (y < 0) y = 0;
	if (y > 4095) y = 4095;
	return (uint64_t)x <= reach_x || (uint64_t)(4095 - x) <= reach_x ||
	       (uint64_t)y <= reach_y || (uint64_t)(4095 - y) <= reach_y;
}

class B2LHIDTouch : public IOHIDEventService {
	OSDeclareDefaultStructors(B2LHIDTouch);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void frame(const struct b2l_touch_sample *samples, unsigned count);
protected:
	virtual UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return kHIDPage_Digitizer; }
	virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return kHIDUsage_Dig_TouchScreen; }
	virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 2; }
private:
	IOLock *fLock;
	bool fDown[B2L_TOUCH_FINGERS];
	bool fFromEdge[B2L_TOUCH_FINGERS];   /* began at a screen edge; kept until lift */
	IOFixed fX[B2L_TOUCH_FINGERS];
	IOFixed fY[B2L_TOUCH_FINGERS];
};
OSDefineMetaClassAndStructors(B2LHIDTouch, IOHIDEventService);

static B2LHIDButtons *gB2LButtons;
static B2LHIDTouch *gB2LTouch;

bool
B2LHIDButtons::start(IOService *provider)
{
	if (!IOHIDEventService::start(provider)) {
		return false;
	}

	gB2LButtons = this;
	registerService();
	IOLog("B2L HID: buttons registered (physical GPIO)\n");
	return true;
}

void
B2LHIDButtons::key(UInt32 usage, bool down)
{
	IOHIDEvent *event = IOHIDEvent::keyboardEvent(mach_absolute_time(), kHIDPage_Consumer, usage, down);

	if (event) {
		IOLog("B2L HID: key 0x%x %s (%u clients)\n", (unsigned)usage, down ? "down" : "up",
		    _clients ? _clients->getCount() : 0);
		dispatchEvent(event);
		event->release();
	}
}

void
B2LHIDButtons::testFired(OSObject *owner, IOTimerEventSource *sender)
{
	B2LHIDButtons *self = (B2LHIDButtons *)owner;

	/*
	 * Home (Menu) press, then the release 100 ms later; Setup's "Hello"
	 * screen waits for it. Even counts press, odd counts release.
	 */
	bool press = (self->fTestCount & 1) == 0;
	self->key(kHIDUsage_Csmr_Menu, press);
	if (++self->fTestCount < 60) {
		sender->setTimeoutMS(press ? 100 : self->fTestSecs * 1000);
	}
}

bool
B2LHIDTouch::start(IOService *provider)
{
	fLock = IOLockAlloc();
	if (!fLock || !IOHIDEventService::start(provider)) {
		return false;
	}
	/* The digitizer covers the main display (backboardd maps it 1:1). */
	setProperty("DisplayIntegrated", kOSBooleanTrue);
	setProperty("SurfaceWidth", (unsigned long long)(B2L_TOUCH_WIDTH_MM << 16), 32);	/* mm, 16.16 */
	setProperty("SurfaceHeight", (unsigned long long)(B2L_TOUCH_HEIGHT_MM << 16), 32);
	/* An event grows by 188 bytes with each finger; the usual 16 KB queue would
	 * lose lifts when backboardd is late. */
	setProperty(kIOHIDEventServiceQueueSize, 65536ULL, 32);
	gB2LTouch = this;
	registerService();
	IOLog("B2L HID: touch registered\n");
	return true;
}

void
B2LHIDTouch::frame(const struct b2l_touch_sample *samples, unsigned count)
{
	uint64_t now = mach_absolute_time();
	IOHIDEvent *collection;
	UInt32 masks[B2L_TOUCH_FINGERS] = {};
	uint32_t changed = 0, began = 0, edges = 0;
	bool any = false;

	collection = IOHIDEvent::digitizerEvent(now, 0, kIOHIDDigitizerTransducerTypeHand, false, 0, 0, 0);
	if (!collection) {
		return;
	}
	collection->setIntegerValue(kIOHIDEventFieldDigitizerCollection, TRUE);

	IOLockLock(fLock);
	for (unsigned n = 0; n < count; n++) {
		unsigned finger = samples[n].finger;
		bool down = samples[n].down;
		if (finger >= B2L_TOUCH_FINGERS || (changed & (1u << finger))) {
			continue;
		}
		int x = samples[n].x < 0 ? 0 : (samples[n].x > 4095 ? 4095 : samples[n].x);
		int y = samples[n].y < 0 ? 0 : (samples[n].y > 4095 ? 4095 : samples[n].y);
		bool was = fDown[finger];
		IOFixed nx = (IOFixed)(((int64_t)x << 16) / 4095);
		IOFixed ny = (IOFixed)(((int64_t)y << 16) / 4095);
		bool moved = down && (nx != fX[finger] || ny != fY[finger]);
		if (was == down && !moved) {
			continue;
		}
		if (was != down) {
			masks[finger] |= kIOHIDDigitizerEventTouch | kIOHIDDigitizerEventRange;
		}
		if (moved) {
			masks[finger] |= kIOHIDDigitizerEventPosition;
		}
		if (!was && down) {
			uint32_t edgeUM = B2L_TOUCH_EDGE_UM;
			PE_parse_boot_argn("b2l_touch_edge_um", &edgeUM, sizeof(edgeUM));
			fFromEdge[finger] = b2l_hid_touch_starts_at_edge(x, y, edgeUM,
			    B2L_TOUCH_WIDTH_MM, B2L_TOUCH_HEIGHT_MM) != 0;
			masks[finger] |= kIOHIDDigitizerEventIdentity;
			began |= 1u << finger;
		}
		fDown[finger] = down;
		if (down) {
			fX[finger] = nx;
			fY[finger] = ny;
		}
		changed |= 1u << finger;
	}
	if (!changed) {
		IOLockUnlock(fLock);
		collection->release();
		return;
	}

	/* A child for each finger that is down or has just gone up. The hand is
	 * in the middle of those that are down, or where the last ones left. */
	UInt32 cmask = 0;
	int64_t sumX = 0, sumY = 0, liftX = 0, liftY = 0;
	int fingers = 0, lifts = 0;
	for (int i = 0; i < B2L_TOUCH_FINGERS; i++) {
		bool d = fDown[i];
		if (!d && !(changed & (1u << i))) {
			continue;
		}
		if (d) {
			sumX += fX[i]; sumY += fY[i]; fingers++;
		} else {
			liftX += fX[i]; liftY += fY[i]; lifts++;
		}
		any |= d;
		UInt32 mask = masks[i];
		if (fFromEdge[i]) {
			mask |= kIOHIDDigitizerEventFromEdgeTip;   /* on every sample, the lift included */
			edges |= 1u << i;
		}
		if (!d) {
			fFromEdge[i] = false;
		}
		IOHIDEvent *child = IOHIDEvent::digitizerEvent(now, (UInt32)i + 2, kIOHIDDigitizerTransducerTypeFinger,
		    d, d ? 1 : 0, fX[i], fY[i]);
		if (!child) {
			continue;
		}
		child->setIntegerValue(kIOHIDEventFieldDigitizerIndex, i);
		child->setIntegerValue(kIOHIDEventFieldDigitizerIdentity, i + 2);
		child->setIntegerValue(kIOHIDEventFieldDigitizerTouch, d);
		child->setIntegerValue(kIOHIDEventFieldDigitizerEventMask, mask);
		collection->appendChild(child);
		child->release();
		cmask |= mask;
	}
	collection->setFixedValue(kIOHIDEventFieldDigitizerX, (IOFixed)(any ? sumX / fingers : liftX / lifts));
	collection->setFixedValue(kIOHIDEventFieldDigitizerY, (IOFixed)(any ? sumY / fingers : liftY / lifts));
	collection->setIntegerValue(kIOHIDEventFieldDigitizerRange, any);
	collection->setIntegerValue(kIOHIDEventFieldDigitizerTouch, any);
	collection->setIntegerValue(kIOHIDEventFieldDigitizerEventMask, cmask);
	collection->setIntegerValue(kIOHIDEventFieldDigitizerButtonMask, any ? 1 : 0);
	IOLockUnlock(fLock);

	uint64_t ns = 0;
	absolutetime_to_nanoseconds(now, &ns);
	for (unsigned n = 0; n < count; n++) {
		unsigned finger = samples[n].finger;
		if (finger < B2L_TOUCH_FINGERS && (masks[finger] & kIOHIDDigitizerEventTouch)) {
			IOLog("B2L HID: touch %u %s at %d,%d%s t_us=%llu\n", finger, (began & (1u << finger)) ? "down" : "up",
			    samples[n].x, samples[n].y, (edges & (1u << finger)) ? " edge" : "", ns / 1000);
		}
	}
	dispatchEvent(collection);
	uint64_t dispatchNS=0;
	absolutetime_to_nanoseconds(mach_absolute_time()-now,&dispatchNS);
	if(dispatchNS>=50000000){
		static unsigned slowSamples;
		if(__atomic_fetch_add(&slowSamples,1,__ATOMIC_RELAXED)<16)
			IOLog("B2L HID: slow touch dispatch us=%llu sender=0x%llx\n",dispatchNS/1000,getRegistryEntryID());
	}
	collection->release();
}

/* key: 0 power (side button), 1 volume up, 2 volume down, 3 home */
extern "C" void
b2l_hid_key(int key, int down)
{
	static const UInt32 usages[] = {
		kHIDUsage_Csmr_Power, kHIDUsage_Csmr_VolumeIncrement,
		kHIDUsage_Csmr_VolumeDecrement, kHIDUsage_Csmr_Menu,
	};

	if (gB2LButtons && key >= 0 && key < (int)(sizeof(usages) / sizeof(usages[0]))) {
		gB2LButtons->key(usages[key], down != 0);
	}
}

/* Rows of the panel hidden above the presented display (camera band),
 * set once by the framebuffer before userspace runs. */
static uint32_t gB2LTouchInset, gB2LTouchPanelRows;

extern "C" void
b2l_hid_set_display_inset(uint32_t inset_rows, uint32_t panel_rows)
{
	if (panel_rows && inset_rows < panel_rows) {
		gB2LTouchInset = inset_rows;
		gB2LTouchPanelRows = panel_rows;
	}
}

/* Raw 0..4095 panel Y to 0..4095 across the presented area below the band;
 * a touch inside the band lands on the top edge. */
extern "C" int
b2l_hid_touch_display_y(int y, uint32_t inset, uint32_t rows)
{
	if (!inset || !rows || inset >= rows) return y;
	int64_t pixel = ((int64_t)y * (int64_t)rows) / 4095 - (int64_t)inset;
	if (pixel < 0) pixel = 0;
	int64_t out = (pixel * 4095) / (int64_t)(rows - inset);
	return (int)(out > 4095 ? 4095 : out);
}

/* Test plans: x and y already on the 0..4095 scale of the presented area. */
extern "C" void
b2l_hid_touch_display(int finger, int down, int x, int y)
{
	struct b2l_touch_sample sample = { (uint8_t)finger, down != 0, x, y };

	if (gB2LTouch && finger >= 0 && finger < B2L_TOUCH_FINGERS) {
		gB2LTouch->frame(&sample, 1);
	}
}

/* The touch controller's samples (B2LInput.cpp, one thread). With the display
 * off a tap wakes the phone, by the Home press that iOS wakes for; unlike the
 * side button it cannot turn off a display that has just come on. Boot
 * argument b2l_tap_wake=0 passes everything on, as before. */
extern "C" int b2l_fb_display_off(void);

extern "C" void
b2l_hid_touch_frame(const struct b2l_touch_sample *samples, unsigned count)
{
	static struct b2l_tap_wake taps[B2L_TOUCH_FINGERS];
	struct b2l_touch_sample pass[B2L_TOUCH_FINGERS];
	uint32_t enabled = 1;
	unsigned passed = 0;
	bool wake = false;
	uint64_t ns;

	PE_parse_boot_argn("b2l_tap_wake", &enabled, sizeof(enabled));
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	for (unsigned n = 0; n < count; n++) {
		struct b2l_touch_sample s = samples[n];
		if (s.finger >= B2L_TOUCH_FINGERS) {
			continue;
		}
		switch (b2l_tap_wake_finger(taps, B2L_TOUCH_FINGERS, s.finger, enabled && b2l_fb_display_off(), s.down, s.x, s.y, ns / 1000)) {
		case B2L_TAP_SWALLOW:
			break;
		case B2L_TAP_WAKE:
			wake = true;
			break;
		case B2L_TAP_PASS:
			s.y = b2l_hid_touch_display_y(s.y, gB2LTouchInset, gB2LTouchPanelRows);
			if (passed < B2L_TOUCH_FINGERS) {
				pass[passed++] = s;
			}
			break;
		}
	}
	if (passed && gB2LTouch) {
		gB2LTouch->frame(pass, passed);
	}
	if (wake) {
		IOLog("B2L HID: tap with the display off: waking\n");
		b2l_hid_key(3, 1);
		IOSleep(40);
		b2l_hid_key(3, 0);
	}
}

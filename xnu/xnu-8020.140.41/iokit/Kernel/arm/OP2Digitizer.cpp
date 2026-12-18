/*
 * Built-in IOHIDEventService Digitizer for OnePlus 2 (MSM8994).
 *
 * backboardd's BKDigitizerArbiterAccess matches BKIOHIDService devices
 * claiming DeviceUsagePage = 13 (kHIDPage_Digitizer) and
 * DeviceUsage = 4 (kHIDUsage_Dig_TouchScreen), requiring Built-In == YES.
 *
 * This service publishes IOCFPlugInTypes pointing to
 * IOHIDFamily.kext/PlugIns/IOHIDLib.plugin (class IOHIDEventServiceClass).
 * IOHIDEventServiceClass maps an IOSharedDataQueue from this driver
 * via clientMemoryForType(0).
 *
 * Digitizer touch events are packaged as serialized IOHIDEvent packets
 * and enqueued into the IOSharedDataQueue, waking backboardd's event loop.
 *
 * iOS 15 (I9 step D5, 2026-12-05): main's OP2Digitizer (iOS 12) without its test taps, gesture scripts and Home-press
 * recovery, and without OP2Buttons (OP2Buttons.cpp, which also defines IOHIDDevice/IOHIDEventService). Touches come
 * from OP2I2C.cpp through op2_digitizer_post. As on OP2Buttons here, only backboardd opens the service
 * (op2digi_others=1: private empty queues for the others, as on main).
 */

#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_MSM8994)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOSharedDataQueue.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>

#pragma pack(push, 1)
/* IOHIDSystemQueueElement (IOHIDEventData.h, IOHIDFamily-1090/iOS 12) */
struct IOHIDPacketHeader {
	uint64_t timestamp;       /* mach_absolute_time() */
	uint64_t senderID;        /* sender ID */
	uint32_t options;         /* 0 */
	uint32_t attributeLength; /* 0 */
	uint32_t eventCount;      /* 1 (MUST be >= 1 for _IOHIDEventCreateWithBytes) */
};

/* IOHIDDigitizerEventData (IOHIDEventStructDefs.h) + IOHIDEvent::digitizerEvent
 * (IOHIDEvent.cpp): finger => transducerType 2, identity 2, orientation
 * quality w/ major/minor radius 5.0. transducerIndex is the stable path ID. */
struct IOHIDDigitizerRecord {
	uint32_t size;            /* 0x00: 0x68 (104 bytes) */
	uint32_t type;            /* 0x04: 0x0b (11, kIOHIDEventTypeDigitizer) */
	uint32_t options;         /* 0x08: absolute|range|touch */
	uint32_t depth;           /* 0x0c: 0 */
	int32_t  x;               /* 0x10: Fixed 16.16 (fraction of display) */
	int32_t  y;               /* 0x14: Fixed 16.16 */
	int32_t  z;               /* 0x18: 0 */
	uint32_t transducerIndex; /* 0x1c: stable path ID (1) */
	uint32_t transducerType;  /* 0x20: 2 = finger */
	uint32_t identity;        /* 0x24: 2 = finger */
	uint32_t eventMask;       /* 0x28: 0 */
	uint32_t childEventMask;  /* 0x2c: 0 */
	uint32_t buttonMask;      /* 0x30: 1 down / 0 up */
	int32_t  pressure;        /* 0x34: Fixed 16.16 tip pressure */
	int32_t  auxPressure;     /* 0x38: 0 */
	int32_t  twist;           /* 0x3c: 0 */
	uint32_t orientationType; /* 0x40: 2 = quality */
	int32_t  orientation[6];  /* 0x44: [3]=[4]=[5] = major/minor radius 5.0 */
	uint32_t generationCount; /* 0x5c: 0 */
	uint32_t willUpdateMask;  /* 0x60: 0 */
	uint32_t didUpdateMask;   /* 0x64: 0 */
};

/* Multitouch frame: collection parent + 1 transducer child (backboardd's
 * arbiter requires >= 1 child; lone transducer events are dropped).
 * Serialized as header(eventCount=2) + parent + child (IOHIDEvent.cpp). */
struct IOHIDDigitizerPacket {
	IOHIDPacketHeader    hdr;
	IOHIDDigitizerRecord parent;
	IOHIDDigitizerRecord child;
};

struct IOHIDKeyboardRecord {
	uint32_t size;            /* 0x00: 0x18 (24 bytes) */
	uint32_t type;            /* 0x04: 0x03 (kIOHIDEventTypeKeyboard) */
	uint32_t options;         /* 0x08: 0 */
	uint32_t depth;           /* 0x0c: 0 */
	uint16_t usagePage;       /* 0x10: 0x000c (Consumer) */
	uint16_t usage;           /* 0x12: 0x0040 (Menu / Home Button) */
	uint32_t down;            /* 0x14: 1 if pressed, 0 if released */
};

struct IOHIDKeyboardPacket {
	IOHIDPacketHeader   hdr;
	IOHIDKeyboardRecord rec;
};
#pragma pack(pop)
static_assert(sizeof(struct IOHIDPacketHeader) == 28, "IOHIDPacketHeader size mismatch");
static_assert(sizeof(struct IOHIDDigitizerRecord) == 104, "IOHIDDigitizerRecord size mismatch");
static_assert(sizeof(struct IOHIDDigitizerPacket) == 236, "IOHIDDigitizerPacket size mismatch");
static_assert(sizeof(struct IOHIDKeyboardRecord) == 24, "IOHIDKeyboardRecord size mismatch");
static_assert(sizeof(struct IOHIDKeyboardPacket) == 52, "IOHIDKeyboardPacket size mismatch");
#pragma pack(push, 1)
struct IOHIDElementStruct {
	uint32_t cookieMin;          /* 0x00 */
	uint32_t cookieMax;          /* 0x04 */
	uint32_t parentCookie;       /* 0x08 */
	uint32_t type;               /* 0x0c */
	uint32_t collectionType;     /* 0x10 */
	uint32_t flags;              /* 0x14 */
	uint32_t usagePage;          /* 0x18 */
	uint32_t usageMin;           /* 0x1c */
	uint32_t usageMax;           /* 0x20 */
	int32_t  min;                /* 0x24 */
	int32_t  max;                /* 0x28 */
	int32_t  scaledMin;          /* 0x2c */
	int32_t  scaledMax;          /* 0x30 */
	uint32_t size;               /* 0x34 */
	uint32_t reportSize;         /* 0x38 */
	uint32_t reportCount;        /* 0x3c */
	uint32_t reportID;           /* 0x40 */
	uint32_t unit;               /* 0x44 */
	uint32_t unitExponent;       /* 0x48 */
	uint32_t duplicateValueSize; /* 0x4c */
	uint32_t reserved[4];        /* 0x50..0x5f: pad to 96 bytes (0x60) */
};
#pragma pack(pop)
static_assert(sizeof(struct IOHIDElementStruct) == 96, "IOHIDElementStruct size mismatch");

extern "C" void proc_selfname(char * buf, int size);

/* Defined in OP2Buttons.cpp (OSDefineMetaClassAndStructors there) */
class IOHIDDevice : public IOService {
	OSDeclareDefaultStructors(IOHIDDevice);
};

class IOHIDEventService : public IOHIDDevice {
	OSDeclareDefaultStructors(IOHIDEventService);
};

class OP2Digitizer : public IOHIDEventService {
	OSDeclareDefaultStructors(OP2Digitizer);

private:
	IOSharedDataQueue  *fQueue;
	IOLock             *fLock;
	uint64_t            fSenderID;
	bool                fToldDown;   /* the last event in the queue had the finger on the glass (under fLock) */

public:
	uint32_t            fPosts, fDrops;

	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;

	IOSharedDataQueue *getQueue(void) const { return fQueue; }
	void connect(mach_port_t port);
	void postDigitizerEvent(uint32_t touchDown, uint32_t x_fp16, uint32_t y_fp16, uint32_t z_raw = 0, bool quiet = false);
};

OSDefineMetaClassAndStructors(OP2Digitizer, IOHIDEventService);

static OP2Digitizer *gOP2Digitizer = NULL;
uint32_t op2_digi_posts, op2_digi_backboardd;   /* OP2Framebuffer's TL line: touch events queued, backboardd connected */
class OP2DigitizerUserClient : public IOUserClient {
	OSDeclareDefaultStructors(OP2DigitizerUserClient);

private:
	OP2Digitizer *fOwner;
	task_t        fTask;
	IOSharedDataQueue *fPrivate;   /* not backboardd: an empty queue of its own (op2_hid_private_queue) */
	bool fIsBackboardd;

public:
	virtual bool initWithTask(task_t owningTask, void *securityToken, UInt32 type) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, UInt32 refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
	    IOExternalMethodDispatch *dispatch = 0, OSObject *target = 0,
	    void *reference = 0) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(OP2DigitizerUserClient, IOUserClient);

bool
OP2Digitizer::start(IOService *provider)
{
	if (!IOHIDEventService::start(provider)) {
		return false;
	}

	fLock = IOLockAlloc();
	fQueue = IOSharedDataQueue::withCapacity(16384);
	if (!fLock || !fQueue) {
		IOLog("OP2 Digitizer: queue/lock allocation failed\n");
		return false;
	}

	/* Properties required by userland IOHIDEventSystem service matching */
	setProperty("HIDServiceSupport", kOSBooleanTrue);
	setProperty("QueueSize", 16384ULL, 32);

	/* Primary HID usage: Digitizer (13), TouchScreen (4) */
	setProperty("DeviceUsagePage", 13ULL, 32);
	setProperty("DeviceUsage", 4ULL, 32);
	setProperty("PrimaryUsagePage", 13ULL, 32);
	setProperty("PrimaryUsage", 4ULL, 32);
	setProperty("display-integrated", kOSBooleanTrue);

	/* DeviceUsagePairs array required by BKDigitizerArbiterAccess */
	OSArray *pairs = OSArray::withCapacity(1);
	if (pairs) {
		OSDictionary *pair = OSDictionary::withCapacity(2);
		if (pair) {
			OSNumber *numPage = OSNumber::withNumber(13ULL, 32);
			OSNumber *numUsage = OSNumber::withNumber(4ULL, 32);
			pair->setObject("DeviceUsagePage", numPage);
			pair->setObject("DeviceUsage", numUsage);
			OSSafeReleaseNULL(numPage);
			OSSafeReleaseNULL(numUsage);
			pairs->setObject(pair);
			pair->release();
		}
		setProperty("DeviceUsagePairs", pairs);
		pairs->release();
	}

	/* Flags required by backboardd -[BKIOHIDService isBuiltIn] and authentication */
	setProperty("Built-In", kOSBooleanTrue);
	setProperty("Authenticated", kOSBooleanTrue);
	setProperty("Transport", "Built-In");
	setProperty("Product", "OnePlus 2 Touchscreen");
	setProperty("Manufacturer", "Synaptics");
	setProperty("VendorID", 0x06cbULL, 32);
	setProperty("ProductID", 0x3320ULL, 32);

	/* Plugin type UUIDs pointing to stock IOHIDLib.plugin */
	OSDictionary *pluginTypes = OSDictionary::withCapacity(5);
	if (pluginTypes) {
		OSString *libPlugin = OSString::withCString("/System/Library/Extensions/IOHIDFamily.kext/PlugIns/IOHIDLib.plugin");
		pluginTypes->setObject("7DDEECA8-A7B4-11DA-8A0E-0014519758EF", libPlugin);
		pluginTypes->setObject("0516B563-B15B-11DA-96EB-0014519758EF", libPlugin);
		pluginTypes->setObject("0B842ADD-C395-4352-95F6-6585EB515623", libPlugin);
		pluginTypes->setObject("FA12FA38-6F1A-11D4-BA0C-0005028F18D5", libPlugin);
		pluginTypes->setObject("40A57A4E-26A0-11D8-9295-000A958A2C78", libPlugin);
		OSSafeReleaseNULL(libPlugin);
		setProperty("IOCFPlugInTypes", pluginTypes);
		pluginTypes->release();
	}

	setProperty(kIOUserClientClassKey, "OP2DigitizerUserClient");

	fSenderID = getRegistryEntryID();

	gOP2Digitizer = this;
	registerService();
	IOLog("OP2 Digitizer: started and registered as built-in digitizer service (senderID 0x%llx)\n", fSenderID);
	return true;
}


void
OP2Digitizer::stop(IOService *provider)
{
	gOP2Digitizer = NULL;
	IOHIDEventService::stop(provider);
}

void
OP2Digitizer::free(void)
{
	if (fQueue) {
		fQueue->release();
		fQueue = NULL;
	}
	if (fLock) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOService::free();
}

extern "C" void op2_digitizer_post(uint32_t touchDown, uint32_t x_fp16, uint32_t y_fp16, uint32_t z_raw);
extern "C" void op2_ui_activity(int press);   /* OP2Framebuffer.cpp: the idle governor and the frozen-UI watchdog */

extern "C" void
op2_digitizer_post(uint32_t touchDown, uint32_t x_fp16, uint32_t y_fp16, uint32_t z_raw)
{
	static uint32_t sPrevDown;   /* moves come through here too: a press is a finger going down */
	op2_ui_activity(touchDown != 0 && sPrevDown == 0);
	sPrevDown = touchDown;
	if (gOP2Digitizer != NULL) {
		gOP2Digitizer->postDigitizerEvent(touchDown, x_fp16, y_fp16, z_raw, true);
	}
}


/*
 * Touches that start at a screen edge. Apple's touch firmware marks them in the finger's event mask, and UIKit
 * (_UIEventHIDTouchEdgeTypeForHIDEvent, called from _UITouchSetBasicTouchPropertiesFromEvent) turns the mask into
 * -[UITouch _setEdgeType:]: 0x800 FromEdgeTip = 1, 0x1000 FromCorner = 2, 0x2000 = 3, bit 18 = 4, none = 0.
 * SpringBoard's system gestures (Control Center, Notification Center) look at that edge type. The mark is set when the
 * finger goes down within op2edge pixels of an edge (default 48, 0 = off) and stays on every event until it lifts.
 */
#define OP2_DIGI_FROM_EDGE_TIP 0x800u

/* 2026-12-14 diagnostic: while an edge touch is down, ipc_kmsg.c logs the digitizer records backboardd sends on */
extern "C" {
volatile uint32_t op2_digi_edge_on;   /* 1 while a finger that went down at an edge is on the glass */
volatile uint32_t op2_digi_edge_seq;  /* counts edge touches */
}

static uint32_t
op2_digi_edge_px(void)
{
	static int sPx = -1;
	if (sPx < 0) {
		int v = 48;
		PE_parse_boot_argn("op2edge", &v, sizeof(v));
		sPx = v < 0 ? 0 : (v > 400 ? 400 : v);
	}
	return (uint32_t)sPx;
}

void
OP2Digitizer::postDigitizerEvent(uint32_t touchDown, uint32_t x_fp16, uint32_t y_fp16, uint32_t z_raw, bool quiet)
{
	if (!fQueue) return;

	/* Edge mark: decided at finger down, kept until the finger lifts (the lift event carries it too) */
	static bool sDown;
	static uint32_t sEdge, sEdgeLogs;
	if (touchDown && !sDown) {
		uint32_t px = op2_digi_edge_px();
		sEdge = 0;
		if (px != 0) {
			uint32_t ex = px * 65536u / 1080u, ey = px * 65536u / 1920u;
			const char *side = NULL;
			if (y_fp16 < ey) side = "top";
			else if (y_fp16 >= 65536u - ey) side = "bottom";
			else if (x_fp16 < ex) side = "left";
			else if (x_fp16 >= 65536u - ex) side = "right";
			if (side != NULL) {
				sEdge = OP2_DIGI_FROM_EDGE_TIP;
				if (sEdgeLogs++ < 40) {
					IOLog("OP2 Digitizer: touch from the %s edge at (%u, %u)\n", side,
					    (x_fp16 * 1080u) >> 16, (y_fp16 * 1920u) >> 16);
				}
			}
		}
	}
	uint32_t edge = sEdge;
	if (touchDown && !sDown && edge != 0) {
		op2_digi_edge_seq++;
	}
	op2_digi_edge_on = (touchDown && edge != 0) ? 1 : 0;
	sDown = touchDown != 0;
	if (!touchDown) {
		sEdge = 0;
	}

	/*
	 * Update mask (IOHIDDigitizerEventMask): what CHANGED with this event. Range (1) and Touch (2) only when the finger
	 * goes down or lifts, a move is Position (4) alone. 2026-12-17: moves carried 0x07 until now. backboardd (19G71,
	 * 0x1000748cc) takes "Touch changed, and touching" as a new finger and gives it the next touch identifier, so every
	 * move had a new one. UIScreenEdgePanGestureRecognizer keeps one set of checks per identifier
	 * (-[_UISEMuxGestureFeature _incorporateSample:]): each set saw one point only, never a distance, and no edge swipe
	 * was ever recognised. Never 0 ("nothing updated" is dropped), no cancel bit (0x80).
	 * Compared with the last event that really went into the queue: after a full queue, or a new reader, the next event
	 * of a finger still on the glass tells the touch-down again.
	 */
	IOLockLock(fLock);
	bool changed = (touchDown != 0) != fToldDown;
	uint32_t mask = (touchDown ? 0x04 : 0x03) | (changed ? 0x03 : 0);

	IOHIDDigitizerPacket pkt;
	bzero(&pkt, sizeof(pkt));

	pkt.hdr.timestamp = mach_absolute_time();
	pkt.hdr.senderID = fSenderID;
	pkt.hdr.options = 0;
	pkt.hdr.attributeLength = 0;
	pkt.hdr.eventCount = 2; /* parent + 1 child */

	/* Parent: collection frame (centroid = finger pos). Not a transducer:
	 * absolute|collection only, no range/touch, cumulative child mask. */
	pkt.parent.size = sizeof(IOHIDDigitizerRecord);
	pkt.parent.type = 0x0b;
	pkt.parent.options = 0x00000003; /* absolute | collection */
	pkt.parent.depth = 0;
	pkt.parent.x = x_fp16;
	pkt.parent.y = y_fp16;
	/* Parent carries the frame's update mask too: ContainsUpdates is
	 * evaluated on the top-level event. No cancel bit (0x80) ever. */
	pkt.parent.eventMask = mask;
	pkt.parent.childEventMask = mask | edge;

	/* Child: the finger transducer (depth 1). */
	pkt.child.size = sizeof(IOHIDDigitizerRecord);
	pkt.child.type = 0x0b; /* kIOHIDEventTypeDigitizer */
	/* absolute(0x1) | range(0x10000) | touch(0x20000); lift = absolute only */
	pkt.child.options = touchDown ? 0x00030001 : 0x00000001;
	pkt.child.depth = 1;
	pkt.child.x = x_fp16;
	pkt.child.y = y_fp16;
	pkt.child.z = 0;
	pkt.child.transducerIndex = 1;
	pkt.child.transducerType = 2; /* finger */
	pkt.child.identity = 2; /* finger */
	/* down 0x07, move 0x04, lift 0x03 (above) */
	pkt.child.eventMask = mask | edge;
	pkt.child.childEventMask = 0;
	pkt.child.buttonMask = touchDown ? 1 : 0;
	if (touchDown) {
		pkt.child.pressure = (z_raw != 0) ? (int32_t)((z_raw * 65536U) / 255U) : 0x8000;
	} else {
		pkt.child.pressure = 0;
	}
	pkt.child.auxPressure = 0;
	pkt.child.twist = 0;
	pkt.child.orientationType = 2; /* quality */
	pkt.child.orientation[3] = 5 << 16;
	pkt.child.orientation[4] = 5 << 16;
	pkt.child.orientation[5] = 5 << 16;

	bool ok = fQueue->enqueue(&pkt, sizeof(pkt));
	if (ok) {
		fToldDown = touchDown != 0;
	}
	IOLockUnlock(fLock);

	if (ok) {
		fPosts++;
		op2_digi_posts++;
		if (!quiet) {
			IOLog("OP2 Digitizer: posted %s at (%d%%, %d%%) [sender 0x%llx]\n",
			    touchDown ? "TOUCH_DOWN" : "TOUCH_UP",
			    (x_fp16 * 100) >> 16, (y_fp16 * 100) >> 16, fSenderID);
		}
	} else {
		if (fDrops++ < 10) {
			IOLog("OP2 Digitizer: queue full, event dropped\n");
		}
	}
}

/*
 * 2026-12-16: the queue tells backboardd only when it goes from empty to not empty. A finger on the glass before
 * backboardd had set its port left events behind that nobody was told about, so the queue was never empty again and no
 * later touch was announced either: touch was dead for the whole boot, and the queue full after 68 events (3 of 3 logs
 * with "queue full" have a touch before the port, none of the others). So: start empty whenever a reader connects.
 */
void
OP2Digitizer::connect(mach_port_t port)
{
	uint32_t old = 0;
	IOLockLock(fLock);
	while (fQueue->dequeue(NULL, NULL)) {
		old++;
	}
	fToldDown = false;   /* the new reader knows of no finger */
	fQueue->setNotificationPort(port);
	IOLockUnlock(fLock);
	if (old != 0) {
		IOLog("OP2 Digitizer: %u events from before backboardd connected thrown away\n", old);
	}
}

static IOSharedDataQueue *
op2_hid_private_queue(uint32_t capacity)
{
	return IOSharedDataQueue::withCapacity(capacity);
}

bool
OP2DigitizerUserClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityToken, type)) {
		return false;
	}
	fTask = owningTask;
	fOwner = NULL;
	fPrivate = NULL;
	fIsBackboardd = false;
	return true;
}

bool
OP2DigitizerUserClient::start(IOService *provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	fOwner = OSDynamicCast(OP2Digitizer, provider);
	if (!fOwner) {
		return false;
	}
	char name[32] = {0};
	proc_selfname(name, sizeof(name));
	fIsBackboardd = strcmp(name, "backboardd") == 0;
	/* iOS 15: only backboardd, as OP2Buttons here (other clients stalled SpringBoard's start). op2digi_others=1: main. */
	if (!fIsBackboardd) {
		static int sOthers = -1;
		if (sOthers < 0) {
			sOthers = 0;
			PE_parse_boot_argn("op2digi_others", &sOthers, sizeof(sOthers));
		}
		if (!sOthers) {
			static int sRefusedLog;
			if (sRefusedLog++ < 10) {
				IOLog("OP2 Digitizer: refused %s (only backboardd opens the digitizer)\n", name);
			}
			return false;
		}
		fPrivate = op2_hid_private_queue(16384);
	}
	IOLog("OP2 Digitizer: user client started for task %p (%s)%s\n", (void *)fTask, name,
	    fIsBackboardd ? ": the event queue" : fPrivate ? ": a private empty queue" : ": NO queue");
	return true;
}

void
OP2DigitizerUserClient::stop(IOService *provider)
{
	fOwner = NULL;
	IOUserClient::stop(provider);
}

void
OP2DigitizerUserClient::free(void)
{
	OSSafeReleaseNULL(fPrivate);
	IOUserClient::free();
}

IOReturn
OP2DigitizerUserClient::clientClose(void)
{
	char name[32] = {0};
	proc_selfname(name, sizeof(name));
	IOLog("OP2 Digitizer: client close called by %s\n", name);
	terminate();
	return kIOReturnSuccess;
}

IOReturn
OP2DigitizerUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	if (fOwner && fOwner->getQueue()) {
		char name[32] = {0};
		proc_selfname(name, sizeof(name));
		if (fIsBackboardd) {
			IOLog("OP2 Digitizer: backboardd set notification port %p (refCon %llu)\n", (void *)port, refCon);
			fOwner->connect(port);
			op2_digi_backboardd = 1;
		} else {
			if (fPrivate != NULL) {
				fPrivate->setNotificationPort(port);   /* its own empty queue: never backboardd's events */
			}
			IOLog("OP2 Digitizer: %s gets its own empty queue's notifications (backboardd's port kept)\n", name);
		}
		return kIOReturnSuccess;
	}
	return kIOReturnNotReady;
}

IOReturn
OP2DigitizerUserClient::registerNotificationPort(mach_port_t port, UInt32 type, UInt32 refCon)
{
	return registerNotificationPort(port, type, (io_user_reference_t)refCon);
}

IOReturn
OP2DigitizerUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
	IOSharedDataQueue *q = fIsBackboardd ? (fOwner ? fOwner->getQueue() : NULL) : fPrivate;
	if (type == 0 && fOwner && q) {
		IOMemoryDescriptor *md = q->getMemoryDescriptor();
		if (md) {
			md->retain();
			*memory = md;
			char name[32] = {0};
			proc_selfname(name, sizeof(name));
			IOLog("OP2 Digitizer: %s mapped %s (%llu bytes)\n", name, fIsBackboardd ? "the event queue" :
			    "its private empty queue", (uint64_t)md->getLength());
			return kIOReturnSuccess;
		}
	}
	return kIOReturnBadArgument;
}

IOReturn
OP2DigitizerUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	char name[32] = {0};
	proc_selfname(name, sizeof(name));

	switch (selector) {
	case 0: /* kIOHIDLibUserClientOpen */
		IOLog("OP2 Digitizer: %s client open (selector 0)\n", name);
		return kIOReturnSuccess;

	case 1: /* kIOHIDLibUserClientClose */
		IOLog("OP2 Digitizer: %s client close (selector 1)\n", name);
		return kIOReturnSuccess;

	case 2: /* kIOHIDLibUserClientStop */
		IOLog("OP2 Digitizer: %s client stop (selector 2)\n", name);
		return kIOReturnSuccess;

	case 14: /* kIOHIDLibUserClientGetElementCount */
		if (arguments->scalarOutput && arguments->scalarOutputCount >= 2) {
			arguments->scalarOutput[0] = 1; /* 1 element */
			arguments->scalarOutput[1] = 1; /* 1 report handler */
			arguments->scalarOutputCount = 2;
		}
		IOLog("OP2 Digitizer: %s getElementCount (selector 14) -> elements=1 reports=1\n", name);
		return kIOReturnSuccess;

	case 15: /* kIOHIDLibUserClientGetElements */
		if (arguments->structureOutput && arguments->structureOutputSize >= sizeof(struct IOHIDElementStruct)) {
			struct IOHIDElementStruct *elem = (struct IOHIDElementStruct *)arguments->structureOutput;
			bzero(elem, sizeof(struct IOHIDElementStruct));
			uint32_t type = (arguments->scalarInput && arguments->scalarInputCount > 0) ? (uint32_t)arguments->scalarInput[0] : 0;
			if (type == 0) {
				elem->cookieMin = 1;
				elem->cookieMax = 1;
				elem->parentCookie = 0;
				elem->type = 1; /* kIOHIDElementTypeInput_Misc */
				elem->collectionType = 0;
				elem->flags = 0;
				elem->usagePage = 13; /* kHIDPage_Digitizer */
				elem->usageMin = 4;  /* kHIDUsage_Dig_TouchScreen */
				elem->usageMax = 4;
				elem->min = 0;
				elem->max = 65535;
				elem->scaledMin = 0;
				elem->scaledMax = 65535;
				elem->size = 32;
				elem->reportSize = 32;
				elem->reportCount = 1;
				elem->reportID = 0;
			} else {
				elem->cookieMin = 2;
				elem->cookieMax = 2;
				elem->parentCookie = 0;
				elem->type = 1;
				elem->usagePage = 13;
				elem->usageMin = 4;
				elem->usageMax = 4;
				elem->reportID = 0;
			}
			arguments->structureOutputSize = sizeof(struct IOHIDElementStruct);
			IOLog("OP2 Digitizer: %s getElements (selector 15, type %u) -> returned element struct (%lu bytes)\n",
			    name, type, (unsigned long)sizeof(struct IOHIDElementStruct));
		}
		return kIOReturnSuccess;

	case 100: /* kOP2DigitizerPostTouch (touchDown, x_fp16, y_fp16) */
		if (arguments->scalarInputCount >= 3 && fOwner != NULL) {
			fOwner->postDigitizerEvent((uint32_t)arguments->scalarInput[0],
			                           (uint32_t)arguments->scalarInput[1],
			                           (uint32_t)arguments->scalarInput[2]);
			return kIOReturnSuccess;
		}
		return kIOReturnBadArgument;

	default:
		IOLog("OP2 Digitizer: %s method selector %u (inScalars %u, inStruct %lu)\n",
		    name, selector, arguments->scalarInputCount, (unsigned long)arguments->structureInputSize);
		return kIOReturnSuccess;
	}
}

#endif /* ARM64_BOARD_CONFIG_MSM8994 */

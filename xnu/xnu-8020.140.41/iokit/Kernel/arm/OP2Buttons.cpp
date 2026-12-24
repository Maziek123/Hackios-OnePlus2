/*
 * OnePlus 2 Home button for iOS 15 (I9 step D5, first part; 2026-12-04): main's OP2Buttons (iokit/Kernel/arm/
 * OP2Digitizer.cpp, iOS 12) without the touch digitizer. An IOHIDEventService on the Consumer page (12/1) whose
 * events (Home = usage 0x40) go into a shared queue that backboardd maps through IOHIDLib.plugin; every other client
 * gets an empty private queue, as on main. First use: OP2Framebuffer's answer to iOS's display sleep (a Home press
 * 0.3 s later) was a stub on iOS 15, so iOS believed the screen was off and Setup Assistant stopped its greeting.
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
#include <mach/mach_time.h>
#include <kern/thread_call.h>
#include <kern/thread.h>
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#pragma pack(push, 1)
/* IOHIDSystemQueueElement (IOHIDEventData.h, IOHIDFamily-1090/iOS 12) */
struct IOHIDPacketHeader {
	uint64_t timestamp;       /* mach_absolute_time() */
	uint64_t senderID;        /* sender ID */
	uint32_t options;         /* 0 */
	uint32_t attributeLength; /* 0 */
	uint32_t eventCount;      /* 1 (MUST be >= 1 for _IOHIDEventCreateWithBytes) */
};

/*
 * IOHIDKeyboardEventData as iOS 15.6 reads it (2026-12-08, from the 19G71 shared cache): IOKit's event-size table
 * (IOHIDEventCreate, type 3) gives 0x20 bytes, and IOHIDEventCreateKeyboardEvent stores usagePage at +0x10, usage at
 * +0x12, down at +0x14 and pressCount = 1 at +0x1c (byte); the kernel's IOHIDEvent::keyboardEvent also sets options
 * kIOHIDEventOptionIsAbsolute (1) and pressCount 1 (longPress/clickSpeed 0). main's iOS 12 record was 24 bytes
 * (no flags, no pressCount). iOS 15's _IOHIDEventCreateWithBytes sizes the event from the record's own size field
 * (HIDEvent initWithSize:), so with 24 bytes pressCount was read past the end of the event's data. Boot-arg
 * op2keyrec=24: the old 24-byte record (A/B test).
 */
struct IOHIDKeyboardRecord {
	uint32_t size;            /* 0x00: 0x20 (32 bytes; 0x18 with op2keyrec=24) */
	uint32_t type;            /* 0x04: 0x03 (kIOHIDEventTypeKeyboard) */
	uint32_t options;         /* 0x08: 1 (kIOHIDEventOptionIsAbsolute, as IOHIDEvent::keyboardEvent) */
	uint32_t depth;           /* 0x0c: 0 (depth byte + 3 reserved) */
	uint16_t usagePage;       /* 0x10: 0x000c (Consumer) */
	uint16_t usage;           /* 0x12: 0x0040 (Menu / Home Button) */
	uint32_t down;            /* 0x14: 1 if pressed, 0 if released */
	uint32_t flags;           /* 0x18: 0 */
	uint8_t  pressCount;      /* 0x1c: 1 (single press) */
	uint8_t  longPress;       /* 0x1d: 0 */
	uint8_t  clickSpeed;      /* 0x1e: 0 */
	uint8_t  reserved;        /* 0x1f */
};

struct IOHIDKeyboardPacket {
	IOHIDPacketHeader   hdr;
	IOHIDKeyboardRecord rec;
};
#pragma pack(pop)
static_assert(sizeof(struct IOHIDPacketHeader) == 28, "IOHIDPacketHeader size mismatch");
static_assert(sizeof(struct IOHIDKeyboardRecord) == 32, "IOHIDKeyboardRecord size mismatch");
static_assert(sizeof(struct IOHIDKeyboardPacket) == 60, "IOHIDKeyboardPacket size mismatch");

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

class IOHIDDevice : public IOService {
	OSDeclareDefaultStructors(IOHIDDevice);
};

OSDefineMetaClassAndStructors(IOHIDDevice, IOService);

class IOHIDEventService : public IOHIDDevice {
	OSDeclareDefaultStructors(IOHIDEventService);
};

OSDefineMetaClassAndStructors(IOHIDEventService, IOHIDDevice);

/* main: op2_hid_private_queue (OP2Digitizer.cpp) - an empty queue for clients other than backboardd */
static IOSharedDataQueue *
op2_hid_private_queue(uint32_t size)
{
	return IOSharedDataQueue::withCapacity(size);
}

/* Separate Consumer/ConsumerControl button service (Home). backboardd
 * routes keyboard-typed records only from keyboard-typed services;
 * Menu packets posted on the digitizer queue never had UI effect
 * (46+ AUTOHOMEs and AT-Home all dead). Mirrors the proven ios-sweet
 * SweetHIDButtons split. */
class OP2Buttons : public IOHIDEventService {
	OSDeclareDefaultStructors(OP2Buttons);

private:
	IOSharedDataQueue  *fQueue;
	IOLock             *fLock;
	uint64_t            fSenderID;
	bool                fHasNotificationPort;
	uint32_t            fRecSize;      /* keyboard record size sent: 32 (iOS 15) or 24 (op2keyrec=24) */
	thread_call_t       fDrainCall;    /* 0.5 s after a key: did backboardd read the queue? */

public:
	bool                fPublished;
	uint32_t            fPosted;       /* key records enqueued */
	uint32_t            fDrainLogs;    /* drain-check lines logged (capped) */
	void drainCheck(void);

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;

	IOSharedDataQueue *getQueue(void) const { return fQueue; }
	bool hasNotificationPort(void) const { return fHasNotificationPort; }
	void setHasNotificationPort(bool v) { fHasNotificationPort = v; }
	void connect(mach_port_t port);
	void key(uint32_t usage, uint32_t down);
};

OSDefineMetaClassAndStructors(OP2Buttons, IOHIDEventService);

static OP2Buttons *gOP2Buttons = NULL;

/*
 * 2026-12-08: 0.5 s after a key record, read the shared queue's head/tail (IODataQueueMemory: queueSize, head, tail).
 * head == tail: backboardd's IOHIDLib dequeued the record (it reached backboardd's event system); otherwise it never
 * read the queue (no notification, connection gone). "OP2 Buttons: queue ..." lines, 40 max.
 */
static void
op2_buttons_drain_check(__unused thread_call_param_t a, __unused thread_call_param_t b)
{
	if (gOP2Buttons != NULL) {
		gOP2Buttons->drainCheck();
	}
}

class OP2ButtonsUserClient : public IOUserClient {
	OSDeclareDefaultStructors(OP2ButtonsUserClient);

private:
	OP2Buttons *fOwner;
	task_t      fTask;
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

OSDefineMetaClassAndStructors(OP2ButtonsUserClient, IOUserClient);

extern "C" void op2_home_button_post(uint32_t down);
extern "C" uint64_t op2_kernel_secs(void);   /* pexpert: since the kernel's start, without the boot menu's time */
extern "C" void op2_ui_activity(int press);   /* OP2Framebuffer.cpp */

/* A Home press (down + up) 3 s after the service was first published, once backboardd has connected to it */
static thread_call_t op2_buttons_late_call;
static uint32_t op2_buttons_late_usage = 0x40;   /* the held press: Home (0x40) or Power (0x30) */
static volatile bool op2_buttons_late_wait = false;   /* a press is held: later ones are the same press (2026-12-13) */
extern "C" bool op2_fb_ios_asleep(void);        /* OP2Framebuffer.cpp: iOS has the display asleep */
extern "C" bool op2_fb_ui_up(void);             /* OP2Framebuffer.cpp: OP2_UI_UP frames presented since boot */
extern "C" bool op2_fb_lock_up(void);           /* OP2Framebuffer.cpp: the lock screen has been up for 5 s */
extern "C" void op2_keep(const char *fmt, ...) __printflike(1, 2);   /* bsd/dev/op2_keeplog.c */

/*
 * 2026-12-13: may the Home service be published now? OP2_UI_UP (150 frames) is out of reach on a still lock screen, so
 * every boot waited for 150 s and dropped the presses before it. The lock screen being up is enough; presses before that
 * are held. Boot-arg op2homeearly=0: as before.
 */
static bool
op2_buttons_home_early(void)
{
	static int sOn = -1;
	if (sOn < 0) {
		int v = 1;
		PE_parse_boot_argn("op2homeearly", &v, sizeof(v));
		sOn = v != 0;
	}
	return sOn != 0;
}

static bool
op2_buttons_ui_ready(void)
{
	return op2_fb_ui_up() || (op2_buttons_home_early() && op2_fb_lock_up());
}

static void
op2_buttons_late_press(__unused thread_call_param_t a, __unused thread_call_param_t b)
{
	if (gOP2Buttons == NULL) {
		return;
	}
	uint32_t usage = op2_buttons_late_usage;
	if (!gOP2Buttons->fPublished) {   /* a press queued before the UI was up: publish now, the press 3 s later */
		uint64_t now_s = op2_kernel_secs();
		bool ui = op2_buttons_ui_ready();
		if (!ui && now_s < 150) {
			/* 2026-12-08: not yet; look again in 0.5 s (publishes when the UI draws, at 150 s at the latest) */
			uint64_t deadline;
			clock_interval_to_deadline(500, kMillisecondScale, &deadline);
			thread_call_enter_delayed(op2_buttons_late_call, deadline);
			return;
		}
		gOP2Buttons->fPublished = true;
		gOP2Buttons->registerService();
		IOLog("OP2 Buttons: published at %llu s for the queued Home press (%s)\n", now_s,
		    ui ? "the UI is drawing" : "150 s");
		IOSleep(3000);
	}
	usage = op2_buttons_late_usage;   /* a Home press while this one was held wins over a wake press */
	if (usage == 0x30 && !op2_fb_ios_asleep()) {
		op2_buttons_late_wait = false;
		IOLog("OP2 Buttons: held Power press dropped: iOS has the display on (a press now would lock it)\n");
		return;
	}
	IOLog("OP2 Buttons: late %s press (backboardd %s)\n", usage == 0x30 ? "Power" : "Home",
	    gOP2Buttons->hasNotificationPort() ? "connected" : "NOT connected yet");
	gOP2Buttons->key(usage, 1);
	IOSleep(80);
	gOP2Buttons->key(usage, 0);
	op2_buttons_late_wait = false;
}

static void op2_button_post(uint32_t usage, uint32_t down);

/* 2026-12-08: the Home service is published (OP2Framebuffer's display-sleep answer sends no press before that) */
extern "C" bool op2_buttons_published(void);
bool
op2_buttons_published(void)
{
	return gOP2Buttons != NULL && gOP2Buttons->fPublished;
}

extern "C" void
op2_home_button_post(uint32_t down)
{
	op2_button_post(0x40, down);
}

/*
 * 2026-12-05: the answer to iOS's display sleep (OP2Framebuffer op2_fb_nosleep_run). A Home press there acted on Setup's
 * Hello screen (camera: the screen went white, then grey with white text, then black; with op2nosleep=0 it never did):
 * the Power (lock) button only wakes a display iOS has asleep. Sent only while iOS still has it asleep.
 */
extern "C" void op2_power_button_post(uint32_t down);
extern "C" void
op2_power_button_post(uint32_t down)
{
	op2_button_post(0x30, down);
}

static void
op2_button_post(uint32_t usage, uint32_t down)
{
	op2_ui_activity(down != 0);
	if (gOP2Buttons == NULL) {
		IOLog("OP2 Buttons: key 0x%x %s dropped, no button service\n", usage, down ? "DOWN" : "UP");
		return;
	}
	static volatile bool sSwallowed;   /* the last DOWN joined the held press: its UP goes nowhere either */
	if (op2_buttons_late_wait) {
		if (down && usage == 0x40) {
			op2_buttons_late_usage = usage;
		}
		sSwallowed = down != 0;
		return;
	}
	if (sSwallowed && !down) {
		sSwallowed = false;
		return;
	}
	sSwallowed = false;
	if (!gOP2Buttons->fPublished) {
		if (!down) {
			return;   /* the press is replayed whole once backboardd has the service */
		}
		/*
		 * Published while SpringBoard starts, the service stalled it (CoreMedia): not before 150 s. 2026-12-05: a press
		 * before then was dropped, and with the faster boot iOS's display-sleep request (answered with a Home press)
		 * came at 116 s: the wake was lost, iOS believed the screen off and stopped drawing. Now the service is
		 * published at 150 s and the press follows 3 s later, as for a press after 150 s.
		 */
		/*
		 * 2026-12-08: once the UI is drawing (OP2_UI_UP frames: SpringBoard is past its start, Setup's Hello is up)
		 * the service is published at once instead of waiting for 150 s: with cpus=3 the user pressed Home from 123 s
		 * and every press but the first was dropped until 150 s. 150 s stays the latest.
		 */
		uint64_t now_s = op2_kernel_secs();
		uint32_t delay_ms = 3000;
		if (now_s < 150 && !op2_buttons_ui_ready()) {
			/*
			 * 2026-12-08 (greyprobe): no Home press at all before the UI draws, to see whether the grey Hello needs
			 * one. The last boot skipped the display-sleep press, but the user's touch at 143 s (tap-to-wake) was
			 * held and sent at 150 s, before Hello's first frame. op2wakeearly=1 holds it as before.
			 */
			static int sEarly = -1;
			if (sEarly < 0) {
				sEarly = op2_buttons_home_early() ? 1 : 0;   /* 2026-12-13: held, not dropped */
				PE_parse_boot_argn("op2wakeearly", &sEarly, sizeof(sEarly));
			}
			if (!sEarly) {
				static uint32_t sDropped;
				if (++sDropped <= 5) {
					IOLog("OP2 Buttons: %s press at %llu s dropped: the UI is not drawing yet (op2wakeearly=1 holds it)\n",
					    usage == 0x30 ? "Power" : "Home", now_s);
					op2_keep("OP2 Buttons: press at %llu s dropped before the UI draws", now_s);
				}
				return;
			}
			op2_buttons_late_usage = usage;
			delay_ms = 500;   /* the handler publishes once the UI draws (150 s at the latest), presses 3 s later */
			IOLog("OP2 Buttons: %s press at %llu s: held until the UI draws (150 s at the latest), sent 3 s after\n",
			    usage == 0x30 ? "Power" : "Home", now_s);
			op2_buttons_late_call = thread_call_allocate(op2_buttons_late_press, NULL);
			if (op2_buttons_late_call != NULL) {
				op2_buttons_late_wait = true;
				uint64_t deadline;
				clock_interval_to_deadline(delay_ms, kMillisecondScale, &deadline);
				thread_call_enter_delayed(op2_buttons_late_call, deadline);
			}
			return;
		}
		gOP2Buttons->fPublished = true;
		gOP2Buttons->registerService();
		op2_buttons_late_usage = usage;
		IOLog("OP2 Buttons: published at %llu s on the first %s press (%s); the press follows in 3 s\n", now_s,
		    usage == 0x30 ? "Power" : "Home", now_s < 150 ? "the UI is drawing" : "after 150 s");
		op2_buttons_late_call = thread_call_allocate(op2_buttons_late_press, NULL);
		if (op2_buttons_late_call != NULL) {
			op2_buttons_late_wait = true;
			uint64_t deadline;
			clock_interval_to_deadline(delay_ms, kMillisecondScale, &deadline);
			thread_call_enter_delayed(op2_buttons_late_call, deadline);
		}
		return;
	}
	gOP2Buttons->key(usage, down);
}

/*
 * Physical Home key (2026-12-04): the chin key is the FPC1150 fingerprint sensor; its touch line (GPIO 90) is high
 * while a finger rests on the key. Same pins and values as main's OP2I2C (iOS 12): GPIO 41 = the sensor's 1.8 V rail
 * enable (output high), GPIO 89 = its reset (output high), GPIO 90 = input, polled every 20 ms; each change is a Home
 * down/up through this service. Boot-arg op2homekey=0: off.
 */
#define OP2_HK_TLMM_PHYS   0xfd510000ULL
#define OP2_HK_TLMM_SIZE   0x4000
#define OP2_HK_CFG(pin)    (0x1000 + (pin) * 0x10)
#define OP2_HK_INOUT(pin)  (0x1000 + (pin) * 0x10 + 0x4)

static volatile uint32_t *op2_hk_tlmm;
uint32_t op2_hk_level = 2, op2_hk_changes;   /* GPIO 90 now (2: not polled) and changes seen: OP2Framebuffer's TL line */

static inline uint32_t
op2_hk_rd(uint32_t off)
{
	return op2_hk_tlmm[off / 4];
}

static inline void
op2_hk_wr(uint32_t off, uint32_t v)
{
	op2_hk_tlmm[off / 4] = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void op2_homekey_thread(void *param, wait_result_t wr) __attribute__((noreturn));

static void
op2_homekey_thread(__unused void *param, __unused wait_result_t wr)
{
	thread_set_thread_name(current_thread(), "op2.homekey");
	/* the level at start is "not pressed" (a high idle level read as a press published the service before the UI
	 * was up, 2026-12-04); a change counts after two equal samples (40 ms) */
	uint32_t idle = op2_hk_rd(OP2_HK_INOUT(90)) & 1, last = idle;
	bool prev = false;
	uint32_t presses = 0;
	op2_hk_level = idle;
	IOLog("OP2 HOMEKEY: polling GPIO 90 every 20 ms (idle level %u)\n", idle);
	uint32_t ticks = 0;
	for (;;) {
		IOSleep(20);
		if (++ticks % 3000 == 1) {   /* once a minute: the pins as they are, so every log has them */
			IOLog("OP2 HOMEKEY: state gpio41 %x/%x gpio74 %x/%x gpio89 %x/%x gpio90 %x/%x gpio91 %x/%x gpio94 %x/%x "
			    "(cfg/io), idle %u, changes %u\n",
			    op2_hk_rd(OP2_HK_CFG(41)), op2_hk_rd(OP2_HK_INOUT(41)), op2_hk_rd(OP2_HK_CFG(74)),
			    op2_hk_rd(OP2_HK_INOUT(74)), op2_hk_rd(OP2_HK_CFG(89)), op2_hk_rd(OP2_HK_INOUT(89)),
			    op2_hk_rd(OP2_HK_CFG(90)), op2_hk_rd(OP2_HK_INOUT(90)), op2_hk_rd(OP2_HK_CFG(91)),
			    op2_hk_rd(OP2_HK_INOUT(91)), op2_hk_rd(OP2_HK_CFG(94)), op2_hk_rd(OP2_HK_INOUT(94)), idle, op2_hk_changes);
		}
		uint32_t v = op2_hk_rd(OP2_HK_INOUT(90)) & 1;
		op2_hk_level = v;
		bool stable = (v == last);
		last = v;
		if (!stable) {
			continue;
		}
		bool down = (v != idle);
		if (down != prev) {
			prev = down;
			op2_hk_changes++;
			if (down) {
				presses++;
			}
			if (presses <= 40 || (presses % 50) == 0) {
				IOLog("OP2 HOMEKEY: Home %s (press #%u)\n", down ? "DOWN" : "UP", presses);
			}
			op2_home_button_post(down ? 1 : 0);
		}
	}
}

static void
op2_homekey_start(void)
{
	int on = 1;
	PE_parse_boot_argn("op2homekey", &on, sizeof(on));
	if (!on) {
		IOLog("OP2 HOMEKEY: off (op2homekey=0)\n");
		return;
	}
	op2_hk_tlmm = (volatile uint32_t *)ml_io_map(OP2_HK_TLMM_PHYS, OP2_HK_TLMM_SIZE);
	if (op2_hk_tlmm == NULL) {
		IOLog("OP2 HOMEKEY: TLMM not mapped\n");
		return;
	}
	IOLog("OP2 HOMEKEY: before setup gpio41 %x/%x gpio74 %x/%x gpio89 %x/%x gpio90 %x/%x (cfg/io)\n",
	    op2_hk_rd(OP2_HK_CFG(41)), op2_hk_rd(OP2_HK_INOUT(41)), op2_hk_rd(OP2_HK_CFG(74)), op2_hk_rd(OP2_HK_INOUT(74)),
	    op2_hk_rd(OP2_HK_CFG(89)), op2_hk_rd(OP2_HK_INOUT(89)), op2_hk_rd(OP2_HK_CFG(90)), op2_hk_rd(OP2_HK_INOUT(90)));
	/* GPIO 74: the touch controller's 1.8 V enable, switched on by main's touch driver (OP2I2C) before the key; the
	 * sensor may share it. Same writes as main: output, high, 10 ms. */
	op2_hk_wr(OP2_HK_CFG(74), op2_hk_rd(OP2_HK_CFG(74)) | (1U << 9));        /* DIR = output */
	op2_hk_wr(OP2_HK_INOUT(74), op2_hk_rd(OP2_HK_INOUT(74)) | (1U << 1));    /* OUT = 1 */
	IOSleep(10);
	op2_hk_wr(OP2_HK_CFG(41), op2_hk_rd(OP2_HK_CFG(41)) | (1U << 9));        /* DIR = output */
	op2_hk_wr(OP2_HK_INOUT(41), op2_hk_rd(OP2_HK_INOUT(41)) | (1U << 1));    /* OUT = 1: 1.8 V on */
	op2_hk_wr(OP2_HK_CFG(89), op2_hk_rd(OP2_HK_CFG(89)) | (1U << 9));        /* DIR = output */
	op2_hk_wr(OP2_HK_INOUT(89), op2_hk_rd(OP2_HK_INOUT(89)) | (1U << 1));    /* OUT = 1: out of reset */
	/* input with pull-DOWN (2026-12-04): with the pull-up it read 1 untouched (nothing drives it); the Android driver's
	 * interrupt is rising-edge (high = finger), so idle should read 0 */
	op2_hk_wr(OP2_HK_CFG(90), (op2_hk_rd(OP2_HK_CFG(90)) & ~((1U << 9) | 0x3u)) | 0x1u);   /* DIR = input, PULL = down */
	/*
	 * 2026-12-04: GPIO 90 sat at 1 (pull-up) with no change on presses, where main read 0 after its setup (the sensor
	 * driving it). A sensor left powered from an earlier boot may hold its interrupt latched: reset it once (GPIO 89
	 * low 10 ms, high, 50 ms) and log the level before and after.
	 */
	/*
	 * 2026-12-05: with the pull-down GPIO 90 still read 1, so the sensor drives it (a latched interrupt that a reset
	 * did not clear). Cold-start the sensor: reset low and 1.8 V off (GPIO 41 low) for 100 ms, then 1.8 V on, 10 ms,
	 * and the reset sequence below. Logs GPIO 90 while off and after power-on.
	 */
	{
		uint32_t pre = op2_hk_rd(OP2_HK_INOUT(90)) & 1;
		op2_hk_wr(OP2_HK_INOUT(89), op2_hk_rd(OP2_HK_INOUT(89)) & ~(1U << 1));   /* reset held low */
		op2_hk_wr(OP2_HK_INOUT(41), op2_hk_rd(OP2_HK_INOUT(41)) & ~(1U << 1));   /* 1.8 V off */
		IOSleep(100);
		uint32_t off = op2_hk_rd(OP2_HK_INOUT(90)) & 1;
		op2_hk_wr(OP2_HK_INOUT(41), op2_hk_rd(OP2_HK_INOUT(41)) | (1U << 1));    /* 1.8 V on */
		IOSleep(10);
		IOLog("OP2 HOMEKEY: power cycle: GPIO 90 %u, off %u, on %u\n", pre, off, op2_hk_rd(OP2_HK_INOUT(90)) & 1);
	}
	{
		uint32_t before = op2_hk_rd(OP2_HK_INOUT(90)) & 1;
		/* Android fpc1020_tee probe: high 100 us, low 1000 us, high, 1250 us */
		op2_hk_wr(OP2_HK_INOUT(89), op2_hk_rd(OP2_HK_INOUT(89)) | (1U << 1));
		IODelay(100);
		op2_hk_wr(OP2_HK_INOUT(89), op2_hk_rd(OP2_HK_INOUT(89)) & ~(1U << 1));   /* OUT = 0: reset */
		IODelay(1000);
		op2_hk_wr(OP2_HK_INOUT(89), op2_hk_rd(OP2_HK_INOUT(89)) | (1U << 1));    /* OUT = 1 */
		IODelay(1250);
		IOSleep(50);
		IOLog("OP2 HOMEKEY: sensor reset: GPIO 90 %u -> %u\n", before, op2_hk_rd(OP2_HK_INOUT(90)) & 1);
	}
	IOLog("OP2 HOMEKEY: chin key (GPIO 90) CFG=%08x IO=%08x\n", op2_hk_rd(OP2_HK_CFG(90)), op2_hk_rd(OP2_HK_INOUT(90)));
	thread_t t = THREAD_NULL;
	if (kernel_thread_start(op2_homekey_thread, NULL, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	}
}

/*
 * Power, Volume Up and Volume Down (2026-12-15). They sit on the PM8994 (SPMI slave 0), as TWRP's kernel shows: Power on
 * the power-on block (0x800, "qpnp_kpdpwr_status"), Volume Down on its GPIO 2 and Volume Up on its GPIO 3 (both inputs with
 * a pull-up, 0 while pressed). Only the real-time status bytes are read, nothing is written. iOS gets them on the Consumer
 * page as the Home key: Power 0x30, Volume Up 0xe9, Volume Down 0xea. A change counts after two equal samples. Presses
 * before the button service is published are ignored. Boot-arg op2keys=0: off.
 */
extern "C" bool op2_spmi_read(uint8_t sid, uint16_t addr, uint8_t *buf, uint32_t len);   /* OP2Battery.cpp */
extern "C" void op2_screen_power_key(void);   /* OP2Framebuffer.cpp: this press may turn the screen off */
extern "C" void op2_screen_user_input(void);
extern "C" void op2_audio_volume_step(int delta);      /* op2_audio.c */
extern "C" void op2_audio_set_slider_mode(uint32_t mode);

static const struct {
	const char *name;
	uint16_t status;     /* interrupt real-time status, bit 0 = the line */
	uint8_t pressed;     /* bit 0 while pressed */
	uint32_t usage;
} op2_keys[] = {
	{ "Power", 0x0810, 1, 0x30 },
	{ "Volume Down", 0xc110, 0, 0xea },
	{ "Volume Up", 0xc210, 0, 0xe9 },
};
#define OP2_KEYS (sizeof(op2_keys) / sizeof(op2_keys[0]))

static void op2_keys_thread(void *param, wait_result_t wr) __attribute__((noreturn));

static void
op2_keys_thread(__unused void *param, __unused wait_result_t wr)
{
	thread_set_thread_name(current_thread(), "op2.keys");
	bool last[OP2_KEYS] = {}, down[OP2_KEYS] = {}, sent[OP2_KEYS] = {};
	uint32_t presses = 0, fails = 0;
	uint8_t v = 0, cfg2[7] = {}, cfg3[7] = {};

	while (!op2_spmi_read(0, op2_keys[0].status, &v, 1)) {   /* until OP2Battery has mapped the bus */
		IOSleep(500);
	}
	/* a key that reads "pressed" now is a wrong setup or a stuck key: it counts once it has been released */
	bool usable[OP2_KEYS] = {};
	op2_spmi_read(0, 0xc140, cfg2, 7);
	op2_spmi_read(0, 0xc240, cfg3, 7);
	IOLog("OP2 KEYS: polling Power and Volume every 25 ms; GPIO 2 mode %02x pull %02x en %02x, GPIO 3 mode %02x pull %02x "
	    "en %02x\n", cfg2[0], cfg2[2], cfg2[6], cfg3[0], cfg3[2], cfg3[6]);
	uint32_t upTicks = 0;
	for (;;) {
		IOSleep(25);
		/*
		 * 2026-12-16: after a power-off by the user iOS starts on the home screen, and the automatic Home press that
		 * used to publish the service never comes: Volume and Power were dead until the user pressed Home (182 s in
		 * the 19:18 boot). So publish it without a press once iOS has been drawing for 10 s more.
		 */
		if (upTicks != ~0U && gOP2Buttons != NULL) {
			if (gOP2Buttons->fPublished) {
				upTicks = ~0U;
			} else if (op2_buttons_ui_ready() && !op2_buttons_late_wait && ++upTicks >= 400) {
				upTicks = ~0U;
				gOP2Buttons->fPublished = true;
				gOP2Buttons->registerService();
				IOLog("OP2 Buttons: published at %llu s, iOS is up and no Home press came\n", op2_kernel_secs());
			}
		}
		for (uint32_t i = 0; i < OP2_KEYS; i++) {
			if (!op2_spmi_read(0, op2_keys[i].status, &v, 1)) {
				if (++fails <= 5) {
					IOLog("OP2 KEYS: %s: status read failed (#%u)\n", op2_keys[i].name, fails);
				}
				continue;
			}
			bool now = (v & 1) == op2_keys[i].pressed;
			bool stable = now == last[i];
			last[i] = now;
			if (!stable) {
				continue;
			}
			if (!usable[i]) {
				usable[i] = !now;
				continue;
			}
			if (now == down[i]) {
				continue;
			}
			down[i] = now;
			if (now) {
				presses++;
				sent[i] = op2_buttons_published();
			}
			if (presses <= 100 || (presses % 50) == 0) {
				IOLog("OP2 KEYS: %s %s (press #%u)%s\n", op2_keys[i].name, now ? "DOWN" : "UP", presses,
				    sent[i] ? "" : ", ignored: the button service is not up yet");
			}
			/* Kernel master volume on DOWN press: VirtualAudio's HardwareOnly volume path never reaches the
			 * plug-in, so the kernel scales samples itself (2026-12-24). */
			if (now && i == 2) {
				op2_audio_volume_step(50);
			} else if (now && i == 1) {
				op2_audio_volume_step(-50);
			}
			if (sent[i]) {
				op2_screen_user_input();
				if (now && op2_keys[i].usage == 0x30) {
					op2_screen_power_key();
				}
				op2_button_post(op2_keys[i].usage, now ? 1 : 0);
			}
		}
	}
}

/*
 * Physical 3-position Alert Slider (2026-12-24): TLMM GPIO 34 (key1) and GPIO 77 (key2) with internal pull-ups
 * and DIR=input (no other pin config writes). Pin-to-position mapping from OnePlus's own tri_state_key.c (drivers/input/misc): keyCode_slider_top /
 * middle / bottom map to (key1=0, key2=1) / (1, 1) / (key2=0).
 * In iOS the user wants: top = normal sound, middle = silence (speaker muted by the kernel), bottom = Focus mode on
 * (kern.op2slidermode = 2; userland op2sliderd turns Focus on and off). Raw pin pairs are logged on every change so
 * the encoding is verified against real flips.
 */
#define OP2_SLIDER_GPIO1   34
#define OP2_SLIDER_GPIO2   77

static void op2_slider_thread(void *param, wait_result_t wr) __attribute__((noreturn));

static void
op2_slider_thread(__unused void *param, __unused wait_result_t wr)
{
	thread_set_thread_name(current_thread(), "op2.slider");
	volatile uint32_t *tlmm = (volatile uint32_t *)ml_io_map(OP2_HK_TLMM_PHYS, OP2_HK_TLMM_SIZE);
	if (tlmm == NULL) {
		IOLog("OP2 SLIDER: TLMM not mapped\n");
		return;
	}
	uint32_t cfg1 = tlmm[OP2_HK_CFG(OP2_SLIDER_GPIO1) / 4], io1 = tlmm[OP2_HK_INOUT(OP2_SLIDER_GPIO1) / 4];
	uint32_t cfg2 = tlmm[OP2_HK_CFG(OP2_SLIDER_GPIO2) / 4], io2 = tlmm[OP2_HK_INOUT(OP2_SLIDER_GPIO2) / 4];
	char initline[160];
	snprintf(initline, sizeof(initline), "OP2 SLIDER: pins 34/77 before cfg/io %08x/%08x, %08x/%08x", cfg1, io1, cfg2, io2);
	IOLog("%s\n", initline);
	op2_keep("%s", initline);
	/* Internal pull-ups (PULL bits [1:0] = 3, DIR bit 9 = input): without them the switch pins float and GPIO 77 read
	 * constant 0 with GPIO 34 bouncing, which made bottom mode flicker and re-trigger Focus. */
	tlmm[OP2_HK_CFG(OP2_SLIDER_GPIO1) / 4] = (cfg1 & ~((1U << 9) | 0x3u)) | 0x3u;
	tlmm[OP2_HK_CFG(OP2_SLIDER_GPIO2) / 4] = (cfg2 & ~((1U << 9) | 0x3u)) | 0x3u;
	IOSleep(5);
	cfg1 = tlmm[OP2_HK_CFG(OP2_SLIDER_GPIO1) / 4]; io1 = tlmm[OP2_HK_INOUT(OP2_SLIDER_GPIO1) / 4];
	cfg2 = tlmm[OP2_HK_CFG(OP2_SLIDER_GPIO2) / 4]; io2 = tlmm[OP2_HK_INOUT(OP2_SLIDER_GPIO2) / 4];
	snprintf(initline, sizeof(initline), "OP2 SLIDER: pull-ups on, after cfg/io %08x/%08x, %08x/%08x", cfg1, io1, cfg2, io2);
	IOLog("%s\n", initline);
	op2_keep("%s", initline);

	uint32_t last_pair = (io1 & 1) | ((io2 & 1) << 1), cur_raw = ~0u;
	for (;;) {
		IOSleep(25);
		uint32_t a = tlmm[OP2_HK_INOUT(OP2_SLIDER_GPIO1) / 4] & 1;
		uint32_t b = tlmm[OP2_HK_INOUT(OP2_SLIDER_GPIO2) / 4] & 1;
		uint32_t pair = a | (b << 1);
		if (pair != last_pair) {
			last_pair = pair;
			continue;                       /* need two equal samples (50 ms) */
		}
		if (pair == cur_raw) {
			continue;
		}
		cur_raw = pair;
		uint32_t k1 = a, k2 = b, mode;
		const char *pos;
		if (k2 == 0) {
			mode = 2;
			pos = "bottom (Focus)";
		} else if (k1 == 1) {
			mode = 1;
			pos = "middle (silence)";
		} else {
			mode = 0;
			pos = "top (normal)";
		}
		char line[128];
		snprintf(line, sizeof(line), "OP2 SLIDER: key1=%u key2=%u (raw %u) -> %s", k1, k2, pair, pos);
		IOLog("%s\n", line);
		op2_keep("%s", line);
		op2_audio_set_slider_mode(mode);
	}
}

static void
op2_slider_start(void)
{
	static bool started;
	int on = 1;
	PE_parse_boot_argn("op2slider", &on, sizeof(on));
	if (!on || started) {
		return;
	}
	started = true;
	thread_t th;
	if (kernel_thread_start(op2_slider_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}

static void
op2_keys_start(void)
{
	int on = 1;
	thread_t th;
	PE_parse_boot_argn("op2keys", &on, sizeof(on));
	if (!on) {
		IOLog("OP2 KEYS: off (op2keys=0)\n");
		return;
	}
	if (kernel_thread_start(op2_keys_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}

bool
OP2Buttons::start(IOService *provider)
{
	if (!IOHIDEventService::start(provider)) {
		return false;
	}

	fLock = IOLockAlloc();
	fQueue = IOSharedDataQueue::withCapacity(4096);
	if (!fLock || !fQueue) {
		IOLog("OP2 Buttons: queue/lock allocation failed\n");
		return false;
	}

	/* Properties required by userland IOHIDEventSystem service matching */
	setProperty("HIDServiceSupport", kOSBooleanTrue);
	setProperty("QueueSize", 4096ULL, 32);

	/* Primary HID usage: Consumer (12), ConsumerControl (1) */
	setProperty("DeviceUsagePage", 12ULL, 32);
	setProperty("DeviceUsage", 1ULL, 32);
	setProperty("PrimaryUsagePage", 12ULL, 32);
	setProperty("PrimaryUsage", 1ULL, 32);

	OSArray *pairs = OSArray::withCapacity(1);
	if (pairs) {
		OSDictionary *pair = OSDictionary::withCapacity(2);
		if (pair) {
			OSNumber *numPage = OSNumber::withNumber(12ULL, 32);
			OSNumber *numUsage = OSNumber::withNumber(1ULL, 32);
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

	setProperty("Built-In", kOSBooleanTrue);
	setProperty("Authenticated", kOSBooleanTrue);
	setProperty("Transport", "Built-In");
	setProperty("Product", "OnePlus 2 Buttons");
	setProperty("Manufacturer", "OnePlus");
	setProperty("VendorID", 0x05c6ULL, 32);
	setProperty("ProductID", 0x3321ULL, 32);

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

	setProperty(kIOUserClientClassKey, "OP2ButtonsUserClient");

	{
		uint32_t rec = 32;
		PE_parse_boot_argn("op2keyrec", &rec, sizeof(rec));
		fRecSize = (rec == 24) ? 24 : 32;
	}
	fDrainCall = thread_call_allocate(op2_buttons_drain_check, NULL);
	fHasNotificationPort = false;
	fSenderID = getRegistryEntryID();
	gOP2Buttons = this;
	op2_homekey_start();
	op2_keys_start();
	op2_slider_start();
	/*
	 * iOS 15 (2026-12-04): registered only when the first Home press is needed (op2_home_button_post). Visible from
	 * boot, it sent SpringBoard into CoreMedia, where it waited on the crash-looping mediaserverd and the UI never
	 * came up (also with SpringBoard refused). Boot-arg op2buttons_early=1: register at boot as on main.
	 */
	{
		int early = 0;
		PE_parse_boot_argn("op2buttons_early", &early, sizeof(early));
		if (early) {
			fPublished = true;
			registerService();
		}
	}
	IOLog("OP2 Buttons: started and registered as built-in consumer service (senderID 0x%llx, key record %u bytes)\n",
	    fSenderID, fRecSize);
	return true;
}

void
OP2Buttons::stop(IOService *provider)
{
	IOLog("OP2 Buttons: service stop (gOP2Buttons cleared)\n");
	gOP2Buttons = NULL;
	IOHIDEventService::stop(provider);
}

void
OP2Buttons::free(void)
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

void
OP2Buttons::key(uint32_t usage, uint32_t down)
{
	if (!fQueue) {
		IOLog("OP2 Buttons: key 0x%x dropped, no queue (service stopped?) down=%u\n", usage, down);
		return;
	}

	IOHIDKeyboardPacket pkt;
	bzero(&pkt, sizeof(pkt));

	pkt.hdr.timestamp = mach_absolute_time();
	pkt.hdr.senderID = fSenderID;
	pkt.hdr.options = 0;
	pkt.hdr.attributeLength = 0;
	pkt.hdr.eventCount = 1;

	bool full = (fRecSize == sizeof(IOHIDKeyboardRecord));
	pkt.rec.size = fRecSize;
	pkt.rec.type = 0x03; /* kIOHIDEventTypeKeyboard */
	pkt.rec.options = full ? 1 : 0; /* kIOHIDEventOptionIsAbsolute, as IOHIDEvent::keyboardEvent (main: 0) */
	pkt.rec.depth = 0;
	pkt.rec.usagePage = 0x000c; /* kHIDPage_Consumer */
	pkt.rec.usage = (uint16_t)usage;
	pkt.rec.down = down ? 1 : 0;
	pkt.rec.flags = 0;
	pkt.rec.pressCount = 1;   /* not sent with op2keyrec=24 (the record ends at +0x18) */

	IOLockLock(fLock);
	bool ok = fQueue->enqueue(&pkt, (UInt32)(sizeof(IOHIDPacketHeader) + fRecSize));
	if (ok) {
		fPosted++;
	}
	IOLockUnlock(fLock);

	if (ok) {
		IOLog("OP2 Buttons: posted key 0x%x %s [sender 0x%llx, record %u bytes, pressCount %u, backboardd %s]\n",
		    usage, down ? "DOWN" : "UP", fSenderID, fRecSize, full ? 1u : 0u,
		    fHasNotificationPort ? "connected" : "NOT connected");
		if (fDrainCall != NULL) {
			uint64_t deadline;
			clock_interval_to_deadline(500, kMillisecondScale, &deadline);
			thread_call_enter_delayed(fDrainCall, deadline);
		}
	} else {
		IOLog("OP2 Buttons: queue full, key event dropped (backboardd is not reading the queue)\n");
	}
}

/* a reader connects: start with an empty queue, or no later key is announced (OP2Digitizer::connect has the story) */
void
OP2Buttons::connect(mach_port_t port)
{
	uint32_t old = 0;
	IOLockLock(fLock);
	while (fQueue->dequeue(NULL, NULL)) {
		old++;
	}
	fQueue->setNotificationPort(port);
	fHasNotificationPort = true;
	IOLockUnlock(fLock);
	if (old != 0) {
		IOLog("OP2 Buttons: %u key records from before backboardd connected thrown away\n", old);
	}
}

void
OP2Buttons::drainCheck(void)
{
	if (fQueue == NULL || fDrainLogs >= 40) {
		return;
	}
	struct {
		uint32_t queueSize, head, tail;
	} q = { 0, 0, 0 };
	IOMemoryDescriptor *md = fQueue->getMemoryDescriptor();
	if (md == NULL) {
		return;
	}
	md->readBytes(0, &q, sizeof(q));
	md->release();
	fDrainLogs++;
	IOLog("OP2 Buttons: queue after %u key records: head %u tail %u size %u -> %s\n", fPosted, q.head, q.tail,
	    q.queueSize, q.head == q.tail ? "drained (backboardd read it)" : "NOT drained (backboardd has not read the queue)");
}

bool
OP2ButtonsUserClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type)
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
OP2ButtonsUserClient::start(IOService *provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	fOwner = OSDynamicCast(OP2Buttons, provider);
	if (!fOwner) {
		return false;
	}
	char name[32] = {0};
	proc_selfname(name, sizeof(name));
	fIsBackboardd = strcmp(name, "backboardd") == 0;
	/*
	 * iOS 15 (2026-12-04): only backboardd may open the button service. With SpringBoard connected (main gave it a
	 * private empty queue) SpringBoard's main thread blocked in CoreMedia waiting on the crash-looping mediaserverd
	 * and the UI never came up. Boot-arg op2buttons_others=1: the main behaviour (private queues for the others).
	 */
	if (!fIsBackboardd) {
		static int sOthers = -1;
		if (sOthers < 0) {
			sOthers = 0;
			PE_parse_boot_argn("op2buttons_others", &sOthers, sizeof(sOthers));
		}
		if (!sOthers) {
			static int sRefusedLog;
			if (sRefusedLog++ < 10) {
				IOLog("OP2 Buttons: refused %s (only backboardd opens the button service)\n", name);
			}
			return false;
		}
		fPrivate = op2_hid_private_queue(4096);
	}
	IOLog("OP2 Buttons: user client %p started for task %p (%s)%s\n", (void *)this, (void *)fTask, name,
	    fIsBackboardd ? ": the event queue" : fPrivate ? ": a private empty queue" : ": NO queue");
	return true;
}

void
OP2ButtonsUserClient::stop(IOService *provider)
{
	fOwner = NULL;
	IOUserClient::stop(provider);
}

void
OP2ButtonsUserClient::free(void)
{
	OSSafeReleaseNULL(fPrivate);
	IOUserClient::free();
}

IOReturn
OP2ButtonsUserClient::clientClose(void)
{
	char name[32] = {0};
	proc_selfname(name, sizeof(name));
	IOLog("OP2 Buttons: client close called by %s (user client %p%s)\n", name, (void *)this,
	    (fOwner != NULL && fIsBackboardd && fOwner->hasNotificationPort()) ? "; the queue keeps backboardd's port" : "");
	terminate();
	return kIOReturnSuccess;
}

IOReturn
OP2ButtonsUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	if (fOwner && fOwner->getQueue()) {
		char name[32] = {0};
		proc_selfname(name, sizeof(name));
		if (fIsBackboardd) {
			IOLog("OP2 Buttons: backboardd set notification port %p (refCon %llu)\n", (void *)port, refCon);
			fOwner->connect(port);
		} else {
			if (fPrivate != NULL) {
				fPrivate->setNotificationPort(port);   /* its own empty queue: never backboardd's events */
			}
			IOLog("OP2 Buttons: %s gets its own empty queue's notifications (backboardd's port kept)\n", name);
		}
		return kIOReturnSuccess;
	}
	return kIOReturnNotReady;
}

IOReturn
OP2ButtonsUserClient::registerNotificationPort(mach_port_t port, UInt32 type, UInt32 refCon)
{
	return registerNotificationPort(port, type, (io_user_reference_t)refCon);
}

IOReturn
OP2ButtonsUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
	IOSharedDataQueue *q = fIsBackboardd ? (fOwner ? fOwner->getQueue() : NULL) : fPrivate;
	if (!fOwner || !q) {
		return kIOReturnNotReady;
	}
	IOMemoryDescriptor *md = q->getMemoryDescriptor();
	if (!md) {
		return kIOReturnNoMemory;
	}
	md->retain();
	*memory = md;
	{
		static int sMapLogs;
		if (sMapLogs++ < 10) {
			IOLog("OP2 Buttons: user client %p maps %s (type %u, %llu bytes)\n", (void *)this,
			    fIsBackboardd ? "the event queue" : "its private queue", type, (unsigned long long)md->getLength());
		}
	}
	if (options) {
		*options = 0;
	}
	return kIOReturnSuccess;
}

IOReturn
OP2ButtonsUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	char name[32] = {0};
	proc_selfname(name, sizeof(name));

	switch (selector) {
	case 0: /* kIOHIDLibUserClientOpen */
		IOLog("OP2 Buttons: %s client open (selector 0, user client %p)\n", name, (void *)this);
		return kIOReturnSuccess;

	case 1: /* kIOHIDLibUserClientClose */
		IOLog("OP2 Buttons: %s client close (selector 1, user client %p)\n", name, (void *)this);
		return kIOReturnSuccess;

	case 2: /* kIOHIDLibUserClientStop */
		IOLog("OP2 Buttons: %s client stop (selector 2, user client %p)\n", name, (void *)this);
		return kIOReturnSuccess;

	case 14: /* kIOHIDLibUserClientGetElementCount */
		if (arguments->scalarOutput && arguments->scalarOutputCount >= 2) {
			arguments->scalarOutput[0] = 1; /* 1 element */
			arguments->scalarOutput[1] = 1; /* 1 report handler */
			arguments->scalarOutputCount = 2;
		}
		IOLog("OP2 Buttons: %s getElementCount (selector 14) -> elements=1 reports=1\n", name);
		return kIOReturnSuccess;

	case 15: /* kIOHIDLibUserClientGetElements */
		if (arguments->structureOutput && arguments->structureOutputSize >= sizeof(struct IOHIDElementStruct)) {
			struct IOHIDElementStruct *elem = (struct IOHIDElementStruct *)arguments->structureOutput;
			bzero(elem, sizeof(struct IOHIDElementStruct));
			elem->cookieMin = 1;
			elem->cookieMax = 1;
			elem->parentCookie = 0;
			elem->type = 2; /* kIOHIDElementTypeInput_Button */
			elem->collectionType = 0;
			elem->flags = 0;
			elem->usagePage = 12; /* kHIDPage_Consumer */
			elem->usageMin = 0x30;  /* kHIDUsage_Csmr_Power (display wake, 2026-12-05) .. */
			elem->usageMax = 0x40;  /* .. kHIDUsage_Csmr_Menu (Home) */
			elem->min = 0;
			elem->max = 1;
			elem->scaledMin = 0;
			elem->scaledMax = 1;
			elem->size = 8;
			elem->reportSize = 8;
			elem->reportCount = 1;
			elem->reportID = 0;
			arguments->structureOutputSize = sizeof(struct IOHIDElementStruct);
			IOLog("OP2 Buttons: %s getElements (selector 15) -> consumer/menu button element (%lu bytes)\n",
			    name, (unsigned long)sizeof(struct IOHIDElementStruct));
		}
		return kIOReturnSuccess;

	case 100: /* kOP2ButtonsPostKey (usage, down) */
		if (arguments->scalarInputCount >= 2 && fOwner != NULL) {
			fOwner->key((uint32_t)arguments->scalarInput[0], (uint32_t)arguments->scalarInput[1]);
			return kIOReturnSuccess;
		}
		return kIOReturnBadArgument;

	default:
		IOLog("OP2 Buttons: %s method selector %u (inScalars %u, inStruct %lu)\n",
		    name, selector, arguments->scalarInputCount, (unsigned long)arguments->structureInputSize);
		return kIOReturnSuccess;
	}
}

#endif /* ARM64_BOARD_CONFIG_MSM8994 */

/*
 * OP2Wifid: toward the status-bar Wi-Fi icon and Settings' Wi-Fi switch (README "The status-bar Wi-Fi icon").
 */
#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_MSM8994)

#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSNumber.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IODeviceTreeSupport.h>   /* gIODTPlane */
#include "op2_ath10k.h"

extern "C" uint32_t op2_wifi_mode(void);   /* OP2Wifi.cpp: boot-arg wifi, 0 when Wi-Fi is not armed */
extern "C" int op2_wifid_on(void);
extern "C" void op2_wifi_dt_wlan(void);

/*
 * Whether Apple's wifid is given a Wi-Fi device: boot-arg op2wifid=2, or the Wi-Fi manager (wifi=12) unless
 * op2wifid=0. (The command line has no room for op2wifid=2 next to wifi=12.)
 */
extern "C" int
op2_wifid_on(void)
{
	static int v = -1;
	if (v < 0) {
		uint32_t b = 1;
		(void)PE_parse_boot_argn("op2wifid", &b, sizeof(b));
		v = b >= 2 || (b != 0 && op2_wifi_mode() >= 12);
	}
	return v;
}

/*
 * A stand-in for IONetworkingFamily's IONetworkStack (not in this kernel). configd's InterfaceNamer opens it at start
 * and says "the network interfaces are known" only once it has it and IOKit is quiet; without it, after 300 s
 * (WaitStackTimeout). Everyone who lists the interfaces (SCNetworkInterfaceCopyAll) waits for that: wifid stood still
 * until 325 s, and Settings' Wi-Fi page with it (measured 2026-12-15: 300.00 s). configd would use the connection to
 * name interfaces that have no BSD name yet; wl0 has one, so nothing is implemented.
 */
class IONetworkStack : public IOService {
	OSDeclareDefaultStructors(IONetworkStack);
};
class IONetworkStackUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IONetworkStackUserClient);
public:
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IONetworkStack, IOService);
OSDefineMetaClassAndStructors(IONetworkStackUserClient, IOUserClient);

IOReturn
IONetworkStackUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

static void
op2_publish_network_stack(void)
{
	IONetworkStack *s = OSTypeAlloc(IONetworkStack);
	IOService *res = IOService::getResourceService();
	bool ok = s != NULL && res != NULL && s->init() && s->attach(res);
	if (ok) {
		s->setName("IONetworkStack");
		s->setProperty("IOUserClientClass", "IONetworkStackUserClient");
		s->registerService();
	}
	OSSafeReleaseNULL(s);   /* the registry keeps it */
	IOLog("OP2 WIFID: IONetworkStack stand-in %s\n", ok ? "published: configd need not wait 300 s" : "NOT published");
}

/*
 * launchd starts wifid (com.apple.wifid.plist: _LimitLoadToDeviceTree "wlan" or "marconi-wifi") only if the device
 * tree has an entry of that name (io_device_tree_entry_exists_with_name, IODTFindMatchingEntries on "name"). Our
 * device tree has none: with op2_wifid_on(), an empty /arm-io/wlan is added at kernel start, before launchd runs.
 * Nothing matches it; it only says "this phone has Wi-Fi".
 */
extern "C" void
op2_wifi_dt_wlan(void)
{
	static bool done;
	if (done || !op2_wifid_on()) {
		return;
	}
	IORegistryEntry *dtroot = IORegistryEntry::fromPath("/", gIODTPlane);
	IORegistryEntry *armio = dtroot != NULL ? dtroot->childFromPath("arm-io", gIODTPlane) : NULL;
	IORegistryEntry *e = new IORegistryEntry;
	if (armio == NULL || e == NULL || !e->init()) {
		IOLog("OP2 WIFID: /arm-io/wlan not added (%s): launchd will not start wifid\n",
		    armio == NULL ? "no /arm-io" : "allocation failed");
		OSSafeReleaseNULL(e);
		OSSafeReleaseNULL(armio);
		OSSafeReleaseNULL(dtroot);
		return;
	}
	e->setName("wlan");
	e->setProperty("name", (void *)"wlan", 5);
	e->setProperty("device_type", (void *)"wlan", 5);
	bool ok = e->attachToParent(armio, gIODTPlane);
	e->release();
	armio->release();
	dtroot->release();
	done = ok;
	op2_publish_network_stack();
	IOLog("OP2 WIFID: /arm-io/wlan %s: launchd may start wifid\n", ok ? "added" : "NOT added (attach failed)");
}

/*
 * A stand-in for Apple's IO80211Interface (IO80211Family, not in this kernel). Apple's wifid waits for a service of
 * this class to be published (seen on the phone 2026-11-27: "IOServicePublish ... IO80211Interface -> waiting") and
 * draws the status-bar Wi-Fi icon and Settings' Wi-Fi switch from what it learns from it. This one only carries the
 * names wifid may look for (BSD Name wl0, the chip's MAC); what wifid asks of it next shows in the "IOK wifid:" and
 * "OP2 A80211:" lines (op2_wlan.c). Published with wifi=12 (or op2wifid=2), when the Wi-Fi manager comes up
 * (OP2Ath10k.cpp run_manager). Same pattern as OP2Digitizer's IOHIDDevice stand-in.
 */
/*
 * IONetworkInterface (IONetworkingFamily, not in this kernel either) is its parent class: configd and every program that
 * lists the interfaces (SCNetworkInterfaceCopyAll) look for that class, and call it Wi-Fi when the provider is an
 * IO80211Controller. Without it iOS had no network service for wl0: no address for apps, no route, no check mark.
 */
class IONetworkInterface : public IOService {
	OSDeclareDefaultStructors(IONetworkInterface);
};

OSDefineMetaClassAndStructors(IONetworkInterface, IOService);

class IO80211Interface : public IONetworkInterface {
	OSDeclareDefaultStructors(IO80211Interface);
};

OSDefineMetaClassAndStructors(IO80211Interface, IONetworkInterface);

/*
 * And its controller: wifid's WiFiDeviceCreate looks for a service of class IO80211Controller before it opens wl0, and
 * gives up without one (seen 2026-12-15: "WiFiDeviceCreate: Error: IOServiceGetMatchingService failed"). It only asks
 * for general-interest messages from it; every driver request goes to wl0 (bsd/dev/op2_a80211.c).
 */
class IO80211Controller : public IOService {
	OSDeclareDefaultStructors(IO80211Controller);
};

OSDefineMetaClassAndStructors(IO80211Controller, IOService);

extern "C" void
op2_wifi_publish_80211(const uint8_t mac[6], char *out, size_t n)
{
	static bool done;
	if (!op2_wifid_on()) {
		snprintf(out, n, "wifid: no IO80211Interface for it (wifi=12 or op2wifid=2 publishes one; op2wifid=0 is off)");
		return;
	}
	if (done) {
		snprintf(out, n, "wifid: IO80211Interface already published");
		return;
	}
	/* wl0 must exist when wifid looks up the name it reads here (2026-11-27: it read "BSD Name" and stopped; wl0
	 * only appeared at step 8). Down and without an address until a network is joined. */
	int werr = op2_wlan_attach(mac);
	if (werr != 0) {
		snprintf(out, n, "wifid: wl0 could not be created early (error %d): no IO80211Interface", werr);
		return;
	}
	IO80211Interface *nub = OSTypeAlloc(IO80211Interface);
	IOService *res = IOService::getResourceService();
	if (nub == NULL || res == NULL || !nub->init()) {
		OSSafeReleaseNULL(nub);
		snprintf(out, n, "wifid: IO80211Interface: allocation failed");
		return;
	}
	nub->setName("wl0");
	nub->setProperty("BSD Name", "wl0");
	nub->setProperty("IOInterfaceName", "wl");
	nub->setProperty("IOInterfaceUnit", 0ULL, 32);
	nub->setProperty("IOInterfaceNamePrefix", "wl");   /* what SystemConfiguration reads: this and the next three */
	nub->setProperty("IOInterfaceType", 6ULL, 32);     /* IFT_ETHER */
	nub->setProperty("IOBuiltin", kOSBooleanTrue);
	nub->setProperty("IOPrimaryInterface", kOSBooleanTrue);
	nub->setProperty("IOMACAddress", (void *)mac, 6);
	/* the controller first: wifid asks for it as soon as the interface appears */
	IO80211Controller *ctl = OSTypeAlloc(IO80211Controller);
	if (ctl == NULL || !ctl->init() || !ctl->attach(res)) {
		OSSafeReleaseNULL(ctl);
		nub->release();
		snprintf(out, n, "wifid: IO80211Controller: allocation or attach failed");
		return;
	}
	ctl->setName("wlan");
	ctl->setProperty("IOMACAddress", (void *)mac, 6);
	ctl->registerService(kIOServiceSynchronous);
	if (!nub->attach(ctl)) {
		ctl->release();
		nub->release();
		snprintf(out, n, "wifid: IO80211Interface: attach failed");
		return;
	}
	ctl->release();   /* the registry keeps it */
	nub->registerService();
	nub->release();   /* the registry keeps it */
	done = true;
	snprintf(out, n, "wifid: wl0 created (down, Wi-Fi subfamily, 802.11 media) and IO80211Interface published (%02x:%02x:"
	    "%02x:%02x:%02x:%02x): wifid's next requests show as \"IOK wifid:\" and \"OP2 WIFID:\" lines", mac[0], mac[1],
	    mac[2], mac[3], mac[4], mac[5]);
}

#endif /* ARM64_BOARD_CONFIG_MSM8994 */

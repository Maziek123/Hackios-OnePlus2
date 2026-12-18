/*
 * OP2KeyStore.cpp - Built-in AppleKeyStore for OnePlus 2
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_MSM8994)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSString.h>
#include <sys/proc.h>

/* libaks selectors (AppleKeyStore.framework). */
enum {
	kAKSOpen              = 0,
	kAKSCreateBag         = 2,
	kAKSSaveBag           = 3,
	kAKSUnloadBag         = 4,
	kAKSSetSystem         = 5,
	kAKSLoadBag           = 6,
	kAKSGetLockState      = 7,
	kAKSUnlockDevice      = 9,
	kAKSWrapKey           = 10,
	kAKSUnwrapKey         = 11,
	kAKSUnlockBag         = 12,
	kAKSLockBag           = 13,
	kAKSGetSystem         = 14,
	kAKSGetDeviceState    = 17,
	kAKSAssertHold        = 26,
	kAKSAssertDrop        = 27,
	kAKSUnloadSessionBags = 55,
	kAKSNotifyStateSet    = 102,
};

#define OP2_AKS_SYSTEM_HANDLE 0
/*
 * keybag_state bitmask (libaks):
 *   keybag_state_unlocked       = 0,
 *   keybag_state_locked         = 1 << 0 (0x1),
 *   keybag_state_no_pin         = 1 << 1 (0x2),
 *   keybag_state_been_unlocked  = 1 << 2 (0x4)
 * Setting 0x6 indicates no PIN/passcode configured and unlocked since boot.
 */
#define OP2_AKS_LOCK_STATE    0x6
/*
 * The device state's "sls" is what MobileKeyBag hands on as "ls", the lock state: 0 unlocked (a passcode exists), 1 locked,
 * 2 locking, 3 disabled (no passcode). SpringBoard's -[SBFMobileKeyBag hasPasscodeSet] is "ls != 3". It was 0 until
 * 2026-12-16: iOS believed in a passcode, and the power-off slider ended in "Enter Passcode".
 */
#define OP2_AKS_MKB_STATE     3

class AppleKeyStore : public IOService {
	OSDeclareDefaultStructors(AppleKeyStore);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleKeyStore, IOService);

bool
AppleKeyStore::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "AppleKeyStoreUserClient");
	registerService();
	IOLog("OP2 AKS: AppleKeyStore registered (no passcode, unlocked)\n");
	return true;
}

class AppleKeyStoreUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AppleKeyStoreUserClient);

public:
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient);

IOReturn
AppleKeyStoreUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

static IOReturn
op2_aks_struct_out(IOExternalMethodArguments *args, const void *buf, uint32_t len)
{
	if (args->structureOutputDescriptor != NULL) {
		if (len > args->structureOutputDescriptor->getLength()) {
			return kIOReturnNoSpace;
		}
		args->structureOutputDescriptor->writeBytes(0, buf, len);
		args->structureOutputDescriptorSize = len;
		return kIOReturnSuccess;
	}
	if (args->structureOutput == NULL || len > args->structureOutputSize) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, buf, len);
	args->structureOutputSize = len;
	return kIOReturnSuccess;
}

static uint32_t
op2_aks_der_pair(uint8_t *p, const char *key, uint8_t value)
{
	uint32_t klen = (uint32_t)strlen(key);
	uint32_t n = 0;
	p[n++] = 0x30;
	p[n++] = (uint8_t)(2 + klen + 3);
	p[n++] = 0x0c;
	p[n++] = (uint8_t)klen;
	memcpy(p + n, key, klen);
	n += klen;
	p[n++] = 0x02;
	p[n++] = 0x01;
	p[n++] = value;
	return n;
}

static IOReturn
op2_aks_device_state(IOExternalMethodArguments *args)
{
	static const struct {
		const char *key;
		uint8_t value;
	} fields[] = {
		{ "ss", OP2_AKS_LOCK_STATE }, { "sls", OP2_AKS_MKB_STATE }, { "sb", 0 }, { "sfa", 0 },
		{ "sgs", 0 }, { "sas", 0 }, { "sgpe", 0 }, { "srcd", 0 },
	};
	uint8_t buf[128];
	uint32_t n = 2;
	for (unsigned int i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		n += op2_aks_der_pair(buf + n, fields[i].key, fields[i].value);
	}
	buf[0] = 0x31;
	buf[1] = (uint8_t)(n - 2);
	return op2_aks_struct_out(args, buf, n);
}

static uint32_t
op2_aks_struct_out_size(IOExternalMethodArguments *args)
{
	return args->structureOutputDescriptor != NULL ?
	       (uint32_t)args->structureOutputDescriptor->getLength() : args->structureOutputSize;
}

/*
 * Wrap and unwrap (2026-12-15). securityd has each keychain item's key wrapped here before it stores it, and unwrapped to
 * read the item again: in {keybag, class} + key, out {class} + key and 8 more bytes; unwrap the other way round. Both used
 * to answer "done" without giving a key back: the keychain held six all-zero class keys, and no saved password could be
 * read again (Settings asked for the Wi-Fi password at every boot).
 * This only puts a mark in front and masks the key with a constant. It is NOT protection: the real chip's secret does not
 * exist here, the phone has no passcode, and whoever reads the disk can undo it.
 * A blob without the mark (the old zeros) answers kIOReturnError. securityd takes that as "can never be decrypted"
 * (errSecDecode): it makes new class keys and drops the unreadable items.
 */
#define OP2_AKS_WRAP_EXTRA    8
#define OP2_AKS_KEY_MAX       128
static const uint8_t op2_aks_mark[OP2_AKS_WRAP_EXTRA] = { 'O', 'P', '2', 'W', 'R', 'A', 'P', '1' };

static void
op2_aks_mask(uint8_t *p, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		p[i] ^= (uint8_t)(0xa5 + 29 * i);
	}
}

static IOReturn
op2_aks_wrap(IOExternalMethodArguments *args, bool wrap)
{
	uint8_t buf[OP2_AKS_KEY_MAX + OP2_AKS_WRAP_EXTRA];
	uint32_t n = args->structureInputSize;
	IOReturn ret;

	if (args->structureInput == NULL || args->scalarInputCount < 2) {
		return kIOReturnBadArgument;
	}
	if (wrap) {
		if (n == 0 || n > OP2_AKS_KEY_MAX || args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		memcpy(buf, op2_aks_mark, OP2_AKS_WRAP_EXTRA);
		memcpy(buf + OP2_AKS_WRAP_EXTRA, args->structureInput, n);
		op2_aks_mask(buf + OP2_AKS_WRAP_EXTRA, n);
		ret = op2_aks_struct_out(args, buf, n + OP2_AKS_WRAP_EXTRA);
		args->scalarOutput[0] = args->scalarInput[1];   /* the class used: the one asked for */
		args->scalarOutputCount = 1;
	} else {
		if (n <= OP2_AKS_WRAP_EXTRA || n > sizeof(buf) ||
		    memcmp(args->structureInput, op2_aks_mark, OP2_AKS_WRAP_EXTRA) != 0) {
			return kIOReturnError;
		}
		n -= OP2_AKS_WRAP_EXTRA;
		memcpy(buf, (const uint8_t *)args->structureInput + OP2_AKS_WRAP_EXTRA, n);
		op2_aks_mask(buf, n);
		ret = op2_aks_struct_out(args, buf, n);
		args->scalarOutputCount = 0;
	}
	bzero(buf, sizeof(buf));
	return ret;
}

IOReturn
AppleKeyStoreUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	IOReturn ret = kIOReturnSuccess;
	uint32_t in_scalars = args->scalarInputCount;
	uint32_t in_struct = args->structureInputDescriptor != NULL ?
	    (uint32_t)args->structureInputDescriptor->getLength() : args->structureInputSize;
	uint32_t out_scalars = args->scalarOutputCount;
	uint32_t out_struct = op2_aks_struct_out_size(args);
	uint64_t arg0 = in_scalars > 0 ? args->scalarInput[0] : 0;

	switch (selector) {
	case kAKSOpen:
	case kAKSUnloadBag:
	case kAKSSetSystem:
	case kAKSUnlockDevice:
	case kAKSUnlockBag:
	case kAKSLockBag:
	case kAKSAssertHold:
	case kAKSAssertDrop:
	case kAKSUnloadSessionBags:
	case kAKSNotifyStateSet:
		args->scalarOutputCount = 0;
		break;
	case kAKSGetSystem:
		if (out_scalars < 1) {
			ret = kIOReturnBadArgument;
			break;
		}
		args->scalarOutput[0] = OP2_AKS_SYSTEM_HANDLE;
		args->scalarOutputCount = 1;
		break;
	case kAKSGetLockState:
		if (out_scalars < 1) {
			ret = kIOReturnBadArgument;
			break;
		}
		args->scalarOutput[0] = OP2_AKS_LOCK_STATE;
		args->scalarOutputCount = 1;
		break;
	case kAKSGetDeviceState:
	case 35: /* kAKSGetExtendedDeviceState */
		args->scalarOutputCount = 0;
		ret = op2_aks_device_state(args);
		break;
	case kAKSWrapKey:
	case kAKSUnwrapKey:
		ret = op2_aks_wrap(args, selector == kAKSWrapKey);
		break;
	case 34:
		if (out_scalars >= 1) {
			args->scalarOutput[0] = 0;
			args->scalarOutputCount = 1;
		} else {
			args->scalarOutputCount = 0;
		}
		break;
	case 97:
		args->scalarOutputCount = 0;
		break;
	default:
		args->scalarOutputCount = 0;
		ret = kIOReturnSuccess;
		break;
	}

	char name[32] = {0};
	proc_selfname(name, sizeof(name));
	IOLog("OP2 AKS: %s sel %u arg0 %llu in %u/%u out %u/%u -> 0x%x\n", name, selector,
	    arg0, in_scalars, in_struct, out_scalars, out_struct, ret);
	return ret;
}
#endif /* ARM64_BOARD_CONFIG_MSM8994 */

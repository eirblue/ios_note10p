/*
 * Built-in AppleKeyStore for SWEET: a device without a passcode whose
 * system keybag is always loaded and unlocked.
 *
 * Apple's AppleKeyStore kext (closed, SEP-backed) owns the keybags behind
 * data protection. libaks (AppleKeyStore.framework, statically in keybagd)
 * opens IOServiceMatching("AppleKeyStore") with type 0, calls selector 0,
 * then one selector per aks_* function (iOS 16.7 numbering below). keybagd
 * --init asks for the system bag (14) and only loads systembag.kb when the
 * answer is kIOReturnNotFound; answering with a handle is the path a
 * userspace reboot takes, so no bag file is needed.
 *
 * Every call is logged (selector, caller, argument shapes, result) so the
 * next selectors the system needs show up on the console; unknown ones fail
 * with kIOReturnUnsupported.
 */
#include <pexpert/arm64/board_config.h>

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSString.h>
#include <sys/proc.h>

/*
 * v514 (0180). N514F_AKSWRAP: aks_wrap_key (selector 10) and aks_unwrap_key (selector 11). There is no SEP and no hardware key here, so the "wrapped" blob is the key itself behind an 8 byte header
 * ("N10W" + class): the keychain works, its item keys are as readable as the rest of the unencrypted data partition. N514F_DIAG: counters printed at the window end by bsd/net/n10_wlan_if.c (N514A).
 * Both 0 = v513 text.
 */
#ifndef N514F_AKSWRAP
#define N514F_AKSWRAP   1
#endif
#ifndef N514F_DIAG
#define N514F_DIAG      1
#endif
#if N514F_DIAG
extern "C" uint32_t n514_now(void);             /* bsd/net/n10_wlan_if.c */
extern "C" uint32_t n514_pb(const char *name);
extern "C" {
uint32_t n514_aw[2], n514_au[2];                /* selector 10 / 11: ok, fail */
uint32_t n514_am43, n514_am43t0, n514_am43t1;   /* mobileactivationd selector 43: count, first, last */
uint32_t n514_amop = 999u;                      /* first DER INTEGER of its last input */
uint32_t n514_aot, n514_aot1;                   /* other unsupported selectors != 43: count, last */
}
#endif

/* libaks selectors (AppleKeyStore.framework, iOS 16.7). */
enum {
	kAKSOpen             = 0,
	kAKSCreateBag        = 2,
	kAKSSaveBag          = 3,
	kAKSUnloadBag        = 4,
	kAKSSetSystem        = 5,
	kAKSLoadBag          = 6,
	kAKSGetLockState     = 7,
	kAKSUnlockDevice     = 9,
	kAKSWrapKey          = 10,
	kAKSUnwrapKey        = 11,
	kAKSUnlockBag        = 12,
	kAKSLockBag          = 13,
	kAKSGetSystem        = 14,
	kAKSGetDeviceState   = 17,
	kAKSGetExtDeviceState = 35,      /* aks_get_extended_device_state */
	kAKSAssertHold       = 26,
	kAKSAssertDrop       = 27,
	kAKSUnloadSessionBags = 55,
	kAKSNotifyStateSet   = 102,
	kAKSNotifyStateIsSet = 103,
	kAKSAssertConsume    = 101,      /* aks_assert_consume */
};

/* The system (device) bag handle. */
#define AKS_SYSTEM_HANDLE 0

/*
 * aks lock state bits (aks_get_lock_state): bit 2 is "unlocked since boot"
 * (MobileKeyBag MKBDeviceUnlockedSinceBoot); clear lock bits = unlocked.
 */
#define AKS_LOCK_STATE    0x4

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
	IOLog("SWEET AKS: AppleKeyStore registered (no passcode, unlocked)\n");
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

/* Copy len bytes to the caller's output structure (inband or descriptor). */
static IOReturn
aks_struct_out(IOExternalMethodArguments *args, const void *buf, uint32_t len)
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

/* Append SEQUENCE { UTF8String key, INTEGER value } (short forms only). */
static uint32_t
aks_der_pair(uint8_t *p, const char *key, uint8_t value)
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

/*
 * Device state (selector 17): a DER SET of key/INTEGER pairs that libaks
 * decode_extended_state reads: ss state, sls lock state (MKBGetDeviceLockState:
 * 0 = unlocked), sb backoff, sfa failed attempts, sgs generation, sas
 * assertions, sgpe grace period, srcd recovery countdown.
 */
static IOReturn
aks_device_state(IOExternalMethodArguments *args)
{
	static const struct {
		const char *key;
		uint8_t value;
	} fields[] = {
		{ "ss", AKS_LOCK_STATE }, { "sls", 0 }, { "sb", 0 }, { "sfa", 0 },
		{ "sgs", 0 }, { "sas", 0 }, { "sgpe", 0 }, { "srcd", 0 },
	};
	uint8_t buf[128];
	uint32_t n = 2;
	for (unsigned int i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		n += aks_der_pair(buf + n, fields[i].key, fields[i].value);
	}
	buf[0] = 0x31;
	buf[1] = (uint8_t)(n - 2);
	return aks_struct_out(args, buf, n);
}

static uint32_t
aks_struct_out_size(IOExternalMethodArguments *args)
{
	return args->structureOutputDescriptor != NULL ?
	       (uint32_t)args->structureOutputDescriptor->getLength() : args->structureOutputSize;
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
	uint32_t out_struct = aks_struct_out_size(args);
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
	case kAKSAssertConsume:
	case kAKSUnloadSessionBags:
	case kAKSNotifyStateSet:
		args->scalarOutputCount = 0;
		break;
	case kAKSGetSystem:
		if (out_scalars < 1) {
			ret = kIOReturnBadArgument;
			break;
		}
		args->scalarOutput[0] = AKS_SYSTEM_HANDLE;
		args->scalarOutputCount = 1;
		break;
	case kAKSGetLockState:
		if (out_scalars < 1) {
			ret = kIOReturnBadArgument;
			break;
		}
		args->scalarOutput[0] = AKS_LOCK_STATE;
		args->scalarOutputCount = 1;
		break;
	case kAKSNotifyStateIsSet:
		/* Nothing was ever set: answer "not set". */
		if (out_scalars < 1) {
			ret = kIOReturnBadArgument;
			break;
		}
		args->scalarOutput[0] = 0;
		args->scalarOutputCount = 1;
		break;
	case kAKSGetDeviceState:
	case kAKSGetExtDeviceState:
		args->scalarOutputCount = 0;
		ret = aks_device_state(args);
		break;
#if N514F_AKSWRAP
	case kAKSWrapKey:                     /* scalars {handle, class}; struct in = key; scalar out = class; struct out = wrapped */
		if (in_scalars < 2 || out_scalars < 1 || args->structureInputDescriptor != NULL ||
		    args->structureInput == NULL || in_struct == 0 || in_struct > 64) {
			ret = kIOReturnBadArgument;
			break;
		}
		{
			uint8_t w[72];
			uint32_t c = (uint32_t)args->scalarInput[1];

			memcpy(w, "N10W", 4);
			memcpy(w + 4, &c, 4);
			memcpy(w + 8, args->structureInput, in_struct);
			ret = aks_struct_out(args, w, in_struct + 8);   /* kIOReturnNoSpace if the caller's buffer is short */
			if (ret == kIOReturnSuccess) {
				args->scalarOutput[0] = c;
				args->scalarOutputCount = 1;
			} else {
				args->scalarOutputCount = 0;
			}
			bzero(w, sizeof(w));
		}
		break;
	case kAKSUnwrapKey:                   /* scalars {handle, class}; struct in = wrapped; struct out = key; no scalar out */
		args->scalarOutputCount = 0;
		if (in_scalars < 2 || args->structureInputDescriptor != NULL || args->structureInput == NULL ||
		    in_struct < 9 || in_struct > 72 || memcmp(args->structureInput, "N10W", 4) != 0) {
			ret = kIOReturnBadArgument;
			break;
		}
		ret = aks_struct_out(args, (const uint8_t *)args->structureInput + 8, in_struct - 8);
		break;
#endif
	default:
		ret = kIOReturnUnsupported;
		break;
	}

	char name[32];
	proc_selfname(name, sizeof(name));
#if N514F_DIAG
	if (selector == kAKSWrapKey) {
		(void)__atomic_fetch_add(&n514_aw[ret == kIOReturnSuccess ? 0 : 1], 1u, __ATOMIC_RELAXED);
	} else if (selector == kAKSUnwrapKey) {
		(void)__atomic_fetch_add(&n514_au[ret == kIOReturnSuccess ? 0 : 1], 1u, __ATOMIC_RELAXED);
	}
	if (selector != 43u) {
		if (ret == kIOReturnUnsupported) {
			(void)__atomic_fetch_add(&n514_aot, 1u, __ATOMIC_RELAXED);
			__atomic_store_n(&n514_aot1, n514_now(), __ATOMIC_RELAXED);
		}
	} else if (n514_pb(name) == 1u) {                 /* mobileactivationd: ref / system key multiplexer */
		uint32_t t = n514_now(), zero = 0, op = 999;
		const uint8_t *in = (const uint8_t *)args->structureInput;

		if (in != NULL && args->structureInputDescriptor == NULL) {
			uint32_t lim = args->structureInputSize < 64 ? args->structureInputSize : 64;

			for (uint32_t i = 0; i + 2 < lim; i++) {
				if (in[i] == 0x02 && in[i + 1] == 0x01) {
					op = in[i + 2];
					break;
				}
			}
		}
		(void)__atomic_fetch_add(&n514_am43, 1u, __ATOMIC_RELAXED);
		(void)__atomic_compare_exchange_n(&n514_am43t0, &zero, t, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
		__atomic_store_n(&n514_am43t1, t, __ATOMIC_RELAXED);
		__atomic_store_n(&n514_amop, op, __ATOMIC_RELAXED);
	}
#endif
	IOLog("SWEET AKS: %s sel %u arg0 %llu in %u/%u out %u/%u -> 0x%x\n", name, selector,
	    arg0, in_scalars, in_struct, out_scalars, out_struct, ret);
	return ret;
}
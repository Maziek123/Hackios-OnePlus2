/*
 * OP2NullAudio: a silent built-in audio device for iOS 12 on the OnePlus 2 (AudioServerPlugIn).
 *
 * The phone has no audio driver yet (the real codec is a Qualcomm WCD9330 behind the ADSP), and iOS's own
 * built-in device stack (VirtualAudio over AppleEmbeddedAudio/IOAudio2 kernel drivers) has nothing under it, so
 * mediaserverd never got a usable device. This plug-in, loaded by CoreAudio from
 * /Library/Audio/Plug-Ins/HAL/OP2NullAudio.driver, publishes one built-in output device: 48 kHz, stereo,
 * 32-bit float. It keeps time from the host clock (the sound hardware runs from the same crystal). Everything else in
 * the system (audio sessions, AVPlayer clocks) can then run as if there were a speaker.
 * 2026-12-16 (iOS 15): the samples go to /dev/op2audio (kernel: bsd/dev/op2_audio.c), 16 bit. Without that device they
 * are thrown away, as before.
 *
 * Objects: plug-in (1) -> device (2) -> output stream (3). No controls.
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <fcntl.h>
#include <math.h>
#include <unistd.h>

/* Hardware volume as far as VirtualAudio's OutputVolumeControl is concerned: it checks HasProperty('vdb#') on the
 * physical device (its "+0xb7 supports HW volume" flag), reads the AudioValueRange { min dB, max dB } from 'vdb#',
 * then sets 'vold' (Float32 dB). VirtualAudio's own DSP chain is empty here, so applying the gain to the samples
 * ourselves is what makes its VolumeMode 0 (HardwareOnly) path audible and keeps its software-volume path unused. */
#define kVolumeRangeDb   0x76646223u              /* 'vdb#' */
#define kVolumeDb        0x766f6c64u              /* 'vold' */
#define kVolumeScalar    0x766f6c6du              /* 'volm' */
#define kMinVolumeDb     (-60.0)
static _Atomic float gVolumeDb = 0.0f;
static _Atomic float gGain = 1.0f;

#define kPlugIn       kAudioObjectPlugInObject   /* 1 */
#define kDevice       2
#define kStream       3
#define kRate         48000.0
#define kChannels     2
#define kPeriod       512                         /* zero time stamp period, frames */
#define kLatency      2880                        /* frames from here to the speaker: 5 buffers of 10 ms, 10 ms of reserve */
#ifdef OP2_IOS15
/* 2026-12-16: iOS 15's VirtualAudio knows its devices by UID: "Speaker" becomes the built-in speaker (virtualaudio/) */
#define kDeviceUID    "Speaker"
#include "op2log.h"
#else
#define kDeviceUID    "OP2NullAudio_Device"
#define op2_log(...)  ((void)0)
#endif
#define kModelUID     "OP2NullAudio_Model"

static void
setVolumeDb(float db)
{
	if (db < (float)kMinVolumeDb)
		db = (float)kMinVolumeDb;
	if (db > 0.0f)
		db = 0.0f;
	atomic_store(&gVolumeDb, db);
	atomic_store(&gGain, db <= (float)kMinVolumeDb ? 0.0f : powf(10.0f, db / 20.0f));
	op2_log("speaker: volume %.1f dB (gain %.3f)", (double)db, (double)atomic_load(&gGain));
}

static AudioServerPlugInHostRef gHost;
static atomic_uint gRefs = 1;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static UInt32 gIORunning;
static UInt64 gAnchorHost, gTimestampCount;
static Float64 gHostTicksPerFrame;

/* ---------------------------------------------------------------- format */

static AudioStreamBasicDescription
fmt(void)
{
	AudioStreamBasicDescription d = { 0 };
	d.mSampleRate = kRate;
	d.mFormatID = kAudioFormatLinearPCM;
	d.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
	d.mBytesPerPacket = 4 * kChannels;
	d.mFramesPerPacket = 1;
	d.mBytesPerFrame = 4 * kChannels;
	d.mChannelsPerFrame = kChannels;
	d.mBitsPerChannel = 32;
	return d;
}

/* ---------------------------------------------------------------- COM boilerplate */

static HRESULT
QueryInterface(void *self, REFIID iid, LPVOID *out)
{
	CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, iid);
	Boolean ok = CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID);
	CFRelease(req);
	if (!ok) {
		*out = NULL;
		return E_NOINTERFACE;
	}
	atomic_fetch_add(&gRefs, 1);
	*out = self;
	return S_OK;
}

static ULONG
AddRef(void *self)
{
	(void)self;
	return atomic_fetch_add(&gRefs, 1) + 1;
}

static ULONG
Release(void *self)
{
	(void)self;
	return atomic_fetch_sub(&gRefs, 1) - 1;
}

static OSStatus
Initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef host)
{
	(void)d;
	gHost = host;
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	Float64 hostHz = 1e9 * (Float64)tb.denom / (Float64)tb.numer;
	gHostTicksPerFrame = hostHz / kRate;
	return 0;
}

static OSStatus
CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *ci, AudioObjectID *out)
{
	(void)d; (void)desc; (void)ci; (void)out;
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus
DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID dev)
{
	(void)d; (void)dev;
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus
AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID dev, const AudioServerPlugInClientInfo *ci)
{
	(void)d; (void)dev; (void)ci;
	return 0;
}

static OSStatus
RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID dev, const AudioServerPlugInClientInfo *ci)
{
	(void)d; (void)dev; (void)ci;
	return 0;
}

static OSStatus
PerformConfigChange(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt64 action, void *info)
{
	(void)d; (void)dev; (void)action; (void)info;
	return 0;
}

static OSStatus
AbortConfigChange(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt64 action, void *info)
{
	(void)d; (void)dev; (void)action; (void)info;
	return 0;
}

/* ---------------------------------------------------------------- properties */

/* Size of a property, or 0 when the object does not have it. */
static UInt32
propSize(AudioObjectID obj, const AudioObjectPropertyAddress *a)
{
	switch (obj) {
	case kPlugIn:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
			return sizeof(AudioClassID);
		case kAudioObjectPropertyOwner:
			return sizeof(AudioObjectID);
		case kAudioObjectPropertyManufacturer:
		case kAudioPlugInPropertyResourceBundle:
			return sizeof(CFStringRef);
		case kAudioObjectPropertyOwnedObjects:
		case kAudioPlugInPropertyDeviceList:
		case kAudioPlugInPropertyTranslateUIDToDevice:
			return sizeof(AudioObjectID);
		}
		return 0;
	case kDevice:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
			return sizeof(AudioClassID);
		case kAudioObjectPropertyOwner:
		case kAudioDevicePropertyRelatedDevices:
			return sizeof(AudioObjectID);
		case kAudioObjectPropertyName:
		case kAudioObjectPropertyManufacturer:
		case kAudioDevicePropertyDeviceUID:
		case kAudioDevicePropertyModelUID:
			return sizeof(CFStringRef);
		case kAudioObjectPropertyOwnedObjects:
			return (a->mScope == kAudioObjectPropertyScopeInput) ? 1 : sizeof(AudioObjectID);   /* input: none */
		case kAudioDevicePropertyStreams:
			return (a->mScope == kAudioObjectPropertyScopeInput) ? 1 : sizeof(AudioObjectID);   /* input: none */
		case kAudioObjectPropertyControlList:
			return 0 + 1;   /* present, empty: handled below */
		case kAudioDevicePropertyTransportType:
		case kAudioDevicePropertyClockDomain:
		case kAudioDevicePropertyDeviceIsAlive:
		case kAudioDevicePropertyDeviceIsRunning:
		case kAudioDevicePropertyDeviceCanBeDefaultDevice:
		case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
		case kAudioDevicePropertyLatency:
		case kAudioDevicePropertySafetyOffset:
		case kAudioDevicePropertyIsHidden:
		case kAudioDevicePropertyZeroTimeStampPeriod:
			return sizeof(UInt32);
		case kAudioDevicePropertyNominalSampleRate:
			return sizeof(Float64);
		case kAudioDevicePropertyAvailableNominalSampleRates:
			return sizeof(AudioValueRange);
		case kAudioDevicePropertyPreferredChannelsForStereo:
			return 2 * sizeof(UInt32);
		case kVolumeRangeDb:
			return sizeof(AudioValueRange);
		case kVolumeDb:
		case kVolumeScalar:
			return sizeof(Float32);
		}
		return 0;
	case kStream:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
			return sizeof(AudioClassID);
		case kAudioObjectPropertyOwner:
			return sizeof(AudioObjectID);
		case kAudioObjectPropertyOwnedObjects:
			return 0 + 1;   /* present, empty */
		case kAudioStreamPropertyIsActive:
		case kAudioStreamPropertyDirection:
		case kAudioStreamPropertyTerminalType:
		case kAudioStreamPropertyStartingChannel:
		case kAudioStreamPropertyLatency:
			return sizeof(UInt32);
		case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyPhysicalFormat:
			return sizeof(AudioStreamBasicDescription);
		case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyAvailablePhysicalFormats:
			return sizeof(AudioStreamRangedDescription);
		}
		return 0;
	}
	return 0;
}

/* what is asked of us and we do not have, once each: the list of what VirtualAudio still misses */
static void
missing(const char *how, AudioObjectID obj, const AudioObjectPropertyAddress *a)
{
	static struct { UInt32 obj, sel, scope; } seen[96];
	static unsigned n;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	pthread_mutex_lock(&lock);
	unsigned i;
	for (i = 0; i < n; i++)
		if (seen[i].obj == obj && seen[i].sel == a->mSelector && seen[i].scope == a->mScope)
			break;
	if (i == n && n < 96) {
		seen[n].obj = obj; seen[n].sel = a->mSelector; seen[n].scope = a->mScope;
		n++;
		op2_log("speaker: %s '%c%c%c%c' scope '%c%c%c%c' element %u of object %u: not there", how,
		    (char)(a->mSelector >> 24), (char)(a->mSelector >> 16), (char)(a->mSelector >> 8), (char)a->mSelector,
		    (char)(a->mScope >> 24), (char)(a->mScope >> 16), (char)(a->mScope >> 8), (char)a->mScope,
		    (unsigned)a->mElement, (unsigned)obj);
	}
	pthread_mutex_unlock(&lock);
}

static Boolean
HasProperty(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a)
{
	(void)d; (void)pid;
	if (propSize(obj, a) != 0)
		return true;
	missing("asked for", obj, a);
	return false;
}

static OSStatus
IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
    Boolean *out)
{
	(void)d; (void)pid;
	if (propSize(obj, a) == 0)
		return kAudioHardwareUnknownPropertyError;
	/* sample rate and formats accept their only value */
	*out = (obj == kDevice && (a->mSelector == kAudioDevicePropertyNominalSampleRate ||
	    a->mSelector == kVolumeDb || a->mSelector == kVolumeScalar)) ||
	    (obj == kStream && (a->mSelector == kAudioStreamPropertyVirtualFormat ||
	    a->mSelector == kAudioStreamPropertyPhysicalFormat));
	return 0;
}

static OSStatus
GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
    UInt32 qs, const void *q, UInt32 *out)
{
	(void)d; (void)pid; (void)qs; (void)q;
	UInt32 n = propSize(obj, a);
	if (n == 0) {
		missing("size of", obj, a);
		return kAudioHardwareUnknownPropertyError;
	}
	*out = (n == 1) ? 0 : n;   /* 1 = present but empty */
	return 0;
}

#define PUT(type, value) do { if (inSize < sizeof(type)) return kAudioHardwareBadPropertySizeError; \
	*(type *)out = (value); *outSize = sizeof(type); return 0; } while (0)

static OSStatus
GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
    UInt32 qs, const void *q, UInt32 inSize, UInt32 *outSize, void *out)
{
	(void)d; (void)pid;
	if (propSize(obj, a) == 0)
		return kAudioHardwareUnknownPropertyError;
	switch (obj) {
	case kPlugIn:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
		case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioPlugInClassID);
		case kAudioObjectPropertyOwner: PUT(AudioObjectID, kAudioObjectUnknown);
		case kAudioObjectPropertyManufacturer: PUT(CFStringRef, CFSTR("OnePlus 2 port"));
		case kAudioPlugInPropertyResourceBundle: PUT(CFStringRef, CFSTR(""));
		case kAudioObjectPropertyOwnedObjects:
		case kAudioPlugInPropertyDeviceList: PUT(AudioObjectID, kDevice);
		case kAudioPlugInPropertyTranslateUIDToDevice: {
			CFStringRef uid = (qs == sizeof(CFStringRef) && q) ? *(const CFStringRef *)q : NULL;
			PUT(AudioObjectID, (uid && CFEqual(uid, CFSTR(kDeviceUID))) ? kDevice : kAudioObjectUnknown);
		}
		}
		break;
	case kDevice:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
		case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioDeviceClassID);
		case kAudioObjectPropertyOwner: PUT(AudioObjectID, kPlugIn);
		case kAudioObjectPropertyName: PUT(CFStringRef, CFSTR("Speaker"));
		case kAudioObjectPropertyManufacturer: PUT(CFStringRef, CFSTR("OnePlus 2 port"));
		case kAudioDevicePropertyDeviceUID: PUT(CFStringRef, CFSTR(kDeviceUID));
		case kAudioDevicePropertyModelUID: PUT(CFStringRef, CFSTR(kModelUID));
		case kAudioDevicePropertyRelatedDevices: PUT(AudioObjectID, kDevice);
		case kAudioObjectPropertyOwnedObjects:
		case kAudioDevicePropertyStreams:
			if (a->mScope == kAudioObjectPropertyScopeInput) {
				*outSize = 0;
				return 0;
			}
			PUT(AudioObjectID, kStream);
		case kAudioObjectPropertyControlList: *outSize = 0; return 0;
		case kAudioDevicePropertyTransportType: PUT(UInt32, kAudioDeviceTransportTypeBuiltIn);
		case kAudioDevicePropertyClockDomain: PUT(UInt32, 0);
		case kAudioDevicePropertyDeviceIsAlive: PUT(UInt32, 1);
		case kAudioDevicePropertyDeviceIsRunning: PUT(UInt32, gIORunning > 0);
		case kAudioDevicePropertyDeviceCanBeDefaultDevice:
		case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: PUT(UInt32, 1);
		case kAudioDevicePropertyLatency: PUT(UInt32, kLatency);
		case kAudioDevicePropertySafetyOffset:
		case kAudioDevicePropertyIsHidden: PUT(UInt32, 0);
		case kAudioDevicePropertyZeroTimeStampPeriod: PUT(UInt32, kPeriod);
		case kAudioDevicePropertyNominalSampleRate: PUT(Float64, kRate);
		case kAudioDevicePropertyAvailableNominalSampleRates: {
			AudioValueRange r = { kRate, kRate };
			PUT(AudioValueRange, r);
		}
		case kAudioDevicePropertyPreferredChannelsForStereo:
			if (inSize < 2 * sizeof(UInt32))
				return kAudioHardwareBadPropertySizeError;
			((UInt32 *)out)[0] = 1;
			((UInt32 *)out)[1] = 2;
			*outSize = 2 * sizeof(UInt32);
			return 0;
		case kVolumeRangeDb: {
			AudioValueRange r = { kMinVolumeDb, 0.0 };
			PUT(AudioValueRange, r);
		}
		case kVolumeDb: PUT(Float32, atomic_load(&gVolumeDb));
		case kVolumeScalar: {
			float s = (float)((atomic_load(&gVolumeDb) - kMinVolumeDb) / -kMinVolumeDb);
			PUT(Float32, s < 0.0f ? 0.0f : s > 1.0f ? 1.0f : s);
		}
		}
		break;
	case kStream:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
		case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioStreamClassID);
		case kAudioObjectPropertyOwner: PUT(AudioObjectID, kDevice);
		case kAudioObjectPropertyOwnedObjects: *outSize = 0; return 0;
		case kAudioStreamPropertyIsActive: PUT(UInt32, 1);
		case kAudioStreamPropertyDirection: PUT(UInt32, 0);   /* 0 = output */
		case kAudioStreamPropertyTerminalType: PUT(UInt32, kAudioStreamTerminalTypeSpeaker);
		case kAudioStreamPropertyStartingChannel: PUT(UInt32, 1);
		case kAudioStreamPropertyLatency: PUT(UInt32, 0);
		case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyPhysicalFormat: PUT(AudioStreamBasicDescription, fmt());
		case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyAvailablePhysicalFormats: {
			AudioStreamRangedDescription r;
			r.mFormat = fmt();
			r.mSampleRateRange.mMinimum = r.mSampleRateRange.mMaximum = kRate;
			PUT(AudioStreamRangedDescription, r);
		}
		}
		break;
	}
	return kAudioHardwareUnknownPropertyError;
}

static OSStatus
SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
    UInt32 qs, const void *q, UInt32 inSize, const void *in)
{
	(void)d; (void)pid; (void)qs; (void)q;
	if (obj == kDevice && a->mSelector == kVolumeDb && inSize >= sizeof(Float32)) {
		setVolumeDb(*(const Float32 *)in);
		return 0;
	}
	if (obj == kDevice && a->mSelector == kVolumeScalar && inSize >= sizeof(Float32)) {
		float s = *(const Float32 *)in;
		if (s < 0.0f) s = 0.0f;
		if (s > 1.0f) s = 1.0f;
		setVolumeDb((float)(kMinVolumeDb * (1.0 - (double)s)));
		return 0;
	}
	if (obj == kDevice && a->mSelector == kAudioDevicePropertyNominalSampleRate && inSize == sizeof(Float64))
		return (*(const Float64 *)in == kRate) ? 0 : kAudioHardwareIllegalOperationError;
	if (obj == kStream && (a->mSelector == kAudioStreamPropertyVirtualFormat ||
	    a->mSelector == kAudioStreamPropertyPhysicalFormat) && inSize == sizeof(AudioStreamBasicDescription)) {
		const AudioStreamBasicDescription *f = in;
		return (f->mSampleRate == kRate && f->mChannelsPerFrame == kChannels) ? 0 : kAudioDeviceUnsupportedFormatError;
	}
	return kAudioHardwareUnsupportedOperationError;
}

/* ---------------------------------------------------------------- IO: keep time, pass the samples on */

static int gDev = -1;                             /* /dev/op2audio, only the IO thread uses it */
static UInt64 gDevTry;                            /* when it may be tried again */

static void
passOn(const float *in, UInt32 frames)
{
	static int16_t out[2 * 1024];
	if (gDev < 0) {
		UInt64 now = mach_absolute_time();
		if (now < gDevTry)
			return;
		gDevTry = now + (UInt64)(gHostTicksPerFrame * kRate);   /* once a second: it appears some time after the start */
		gDev = open("/dev/op2audio", O_WRONLY | O_CLOEXEC);
		if (gDev < 0)
			return;
	}
	float gain = atomic_load(&gGain);
	while (frames) {
		UInt32 n = frames < 1024 ? frames : 1024;
		for (UInt32 i = 0; i < 2 * n; i++) {
			float v = in[i] * gain * 32767.0f;
			out[i] = v >= 32767.0f ? 32767 : v <= -32767.0f ? -32767 : v == v ? (int16_t)v : 0;
		}
		if (write(gDev, out, n * 4) < 0) {
			close(gDev);
			gDev = -1;
			return;
		}
		in += 2 * n;
		frames -= n;
	}
}

static OSStatus
StartIO(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client)
{
	(void)d; (void)dev; (void)client;
	op2_log("speaker: start (client %u)", (unsigned)client);
	pthread_mutex_lock(&gLock);
	if (gIORunning++ == 0) {
		gAnchorHost = mach_absolute_time();
		gTimestampCount = 0;
	}
	pthread_mutex_unlock(&gLock);
	return 0;
}

static OSStatus
StopIO(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client)
{
	(void)d; (void)dev; (void)client;
	op2_log("speaker: stop (client %u)", (unsigned)client);
	pthread_mutex_lock(&gLock);
	if (gIORunning > 0)
		gIORunning--;
	pthread_mutex_unlock(&gLock);
	return 0;
}

static OSStatus
GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, Float64 *sampleTime,
    UInt64 *hostTime, UInt64 *seed)
{
	(void)d; (void)dev; (void)client;
	pthread_mutex_lock(&gLock);
	UInt64 now = mach_absolute_time();
	Float64 ticksPerPeriod = gHostTicksPerFrame * kPeriod;
	/* advance to the latest period boundary not after now */
	while ((Float64)(now - gAnchorHost) >= ticksPerPeriod * (Float64)(gTimestampCount + 1))
		gTimestampCount++;
	*sampleTime = (Float64)gTimestampCount * kPeriod;
	*hostTime = gAnchorHost + (UInt64)(ticksPerPeriod * (Float64)gTimestampCount);
	*seed = 1;
	pthread_mutex_unlock(&gLock);
	return 0;
}

static OSStatus
WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, Boolean *will,
    Boolean *inPlace)
{
	(void)d; (void)dev; (void)client;
	*will = (op == kAudioServerPlugInIOOperationWriteMix);
	*inPlace = true;
	return 0;
}

static OSStatus
BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, UInt32 frames,
    const AudioServerPlugInIOCycleInfo *ci)
{
	(void)d; (void)dev; (void)client; (void)op; (void)frames; (void)ci;
	return 0;
}

static OSStatus
DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, AudioObjectID stream, UInt32 client, UInt32 op,
    UInt32 frames, const AudioServerPlugInIOCycleInfo *ci, void *main, void *secondary)
{
	(void)d; (void)dev; (void)stream; (void)client; (void)ci; (void)secondary;
	if (op == kAudioServerPlugInIOOperationWriteMix && main)
		passOn(main, frames);
	return 0;
}

static OSStatus
EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, UInt32 frames,
    const AudioServerPlugInIOCycleInfo *ci)
{
	(void)d; (void)dev; (void)client; (void)op; (void)frames; (void)ci;
	return 0;
}

/* ---------------------------------------------------------------- factory */

static AudioServerPlugInDriverInterface gInterface = {
	NULL, QueryInterface, AddRef, Release, Initialize, CreateDevice, DestroyDevice, AddDeviceClient,
	RemoveDeviceClient, PerformConfigChange, AbortConfigChange, HasProperty, IsPropertySettable,
	GetPropertyDataSize, GetPropertyData, SetPropertyData, StartIO, StopIO, GetZeroTimeStamp, WillDoIOOperation,
	BeginIOOperation, DoIOOperation, EndIOOperation
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;

__attribute__((visibility("default"))) void *
OP2NullAudio_Create(CFAllocatorRef alloc, CFUUIDRef type)
{
	(void)alloc;
	if (!CFEqual(type, kAudioServerPlugInTypeUUID))
		return NULL;
	return &gInterfacePtr;
}

/*
 * mediaserverd is where iOS 12 decodes video for apps (remote VideoToolbox sessions), and it loads this plug-in at
 * startup: bring the software H.264 decoder along (userland/op2video, registers itself for 'avc1' when loaded).
 */
__attribute__((constructor)) static void
op2_load_video_decoders(void)
{
	const char *p = getprogname();
	if (p && strcmp(p, "mediaserverd") == 0)
		dlopen("/usr/local/lib/libop2h264.dylib", RTLD_NOW);
}

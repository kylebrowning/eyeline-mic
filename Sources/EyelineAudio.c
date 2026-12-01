// Eyeline Mic: a Core Audio Audio Server Plug-in with one input device.
//
// The device is the microphone of an iPhone or iPad, for example "Kyle's iPhone (Eyeline Mic)".
// The Eyeline Mac app decodes the audio from the device and sends the PCM samples to this plug-in.
//
// Transport from the app to the plug-in:
// Core Audio loads this plug-in in a sandboxed host process. The sandbox lets the plug-in read only
// its own bundle and the system libraries. It cannot open the files or the shared memory of the app.
// The plug-in can use a Mach service only if its Info.plist names the service
// ("AudioServerPlugIn_MachServices"). See the overview in <CoreAudio/AudioServerPlugIn.h>.
// The host process is in the system bootstrap namespace, and a sandboxed app can register a Mach
// service only in the namespace of the user. Thus a Mach service would need an extra launch daemon.
//
// Core Audio already carries data between its clients and a plug-in: custom properties.
// A plug-in declares them in kAudioObjectPropertyCustomPropertyInfoList, and Core Audio copies
// a CFString or a CFPropertyList between the processes. The app sets two custom properties on the
// plug-in object. See EyelineAudioProtocol.h. Background Music uses custom properties in the same way
// for control data from its app to its driver (https://github.com/kyleneideck/BackgroundMusic,
// BGM_Types.h). This transport needs no daemon, no entitlement, and no Info.plist exception.
//
// Each set is one message to the Core Audio server. The app sends one message for each 20 ms packet.
//
// The plug-in shows the device only while the app sends audio. The app sets the device name to show
// the device and an empty name to remove it. If no samples arrive for 10 seconds, the plug-in removes
// the device itself. This covers an app that stops without a goodbye.
//
// The structure follows the NullAudio sample from Apple ("Creating an Audio Server Driver Plug-in",
// https://developer.apple.com/documentation/coreaudio/creating-an-audio-server-driver-plug-in).

#include <CoreAudio/AudioServerPlugIn.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>

#include "EyelineAudioProtocol.h"
#include "SampleRing.h"

// MARK: - Constants

enum {
    kObjectID_PlugIn = kAudioObjectPlugInObject,
    kObjectID_Device = 2,
    kObjectID_Stream_Input = 3,
};

#define kDeviceUID "com.grasscove.eyeline.mac.audio.device"
#define kDeviceModelUID "com.grasscove.eyeline.mac.audio.model"
#define kManufacturer "Grass Cove"
#define kDefaultDeviceName "Eyeline Mic"

// The number of frames between two zero time stamps. It is the size of the ring that the host assumes.
static const UInt32 kZeroTimeStampPeriod = 16384;
// The reader keeps 30 ms of samples after each read. The app writes in packets of 20 ms,
// so this covers one packet and 10 ms of scheduling delay. Keep the same value as
// `AudioLatency.addOnBufferNanoseconds` in the app.
static const UInt32 kTargetFrames = 1440;
// If more than 40 ms of extra samples wait, the reader drops the oldest samples.
static const UInt32 kExcessFrames = 1920;
// If no samples arrive for this time, the plug-in removes the device.
static const UInt64 kIdleTimeoutNanoseconds = 10ull * NSEC_PER_SEC;

// MARK: - State

static os_log_t gLog;
static AudioServerPlugInHostRef gHost = NULL;
static _Atomic UInt32 gRefCount = 0;

// Guards the device name, the published flag, and the IO state.
static pthread_mutex_t gStateMutex = PTHREAD_MUTEX_INITIALIZER;
// Guards the writer side of the ring. Core Audio can set properties from more than one thread.
static pthread_mutex_t gWriteMutex = PTHREAD_MUTEX_INITIALIZER;

static CFStringRef gDeviceName = NULL;
static bool gDevicePublished = false;
static bool gStreamIsActive = true;

static UInt32 gIOCount = 0;
static Float64 gHostTicksPerFrame = 0;
static UInt64 gAnchorHostTime = 0;
static UInt64 gNumberTimeStamps = 0;

static SampleRing gRing;
static _Atomic UInt64 gLastWriteHostTime = 0;

static dispatch_queue_t gQueue = NULL;
static dispatch_source_t gIdleTimer = NULL;

// MARK: - Interface

static HRESULT Eyeline_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface);
static ULONG Eyeline_AddRef(void *inDriver);
static ULONG Eyeline_Release(void *inDriver);
static OSStatus Eyeline_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost);
static OSStatus Eyeline_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription, const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID);
static OSStatus Eyeline_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID);
static OSStatus Eyeline_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus Eyeline_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus Eyeline_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo);
static OSStatus Eyeline_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo);
static Boolean Eyeline_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress);
static OSStatus Eyeline_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable);
static OSStatus Eyeline_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *outDataSize);
static OSStatus Eyeline_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData);
static OSStatus Eyeline_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, const void *inData);
static OSStatus Eyeline_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus Eyeline_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus Eyeline_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed);
static OSStatus Eyeline_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace);
static OSStatus Eyeline_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);
static OSStatus Eyeline_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo, void *ioMainBuffer, void *ioSecondaryBuffer);
static OSStatus Eyeline_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    Eyeline_QueryInterface,
    Eyeline_AddRef,
    Eyeline_Release,
    Eyeline_Initialize,
    Eyeline_CreateDevice,
    Eyeline_DestroyDevice,
    Eyeline_AddDeviceClient,
    Eyeline_RemoveDeviceClient,
    Eyeline_PerformDeviceConfigurationChange,
    Eyeline_AbortDeviceConfigurationChange,
    Eyeline_HasProperty,
    Eyeline_IsPropertySettable,
    Eyeline_GetPropertyDataSize,
    Eyeline_GetPropertyData,
    Eyeline_SetPropertyData,
    Eyeline_StartIO,
    Eyeline_StopIO,
    Eyeline_GetZeroTimeStamp,
    Eyeline_WillDoIOOperation,
    Eyeline_BeginIOOperation,
    Eyeline_DoIOOperation,
    Eyeline_EndIOOperation,
};
static AudioServerPlugInDriverInterface *gInterfacePointer = &gInterface;
static AudioServerPlugInDriverRef gDriverRef = &gInterfacePointer;

// MARK: - Factory

// The name of this function is in CFPlugInFactories in the Info.plist.
void *EyelineAudio_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID);

void *EyelineAudio_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    (void)inAllocator;
    if (!CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) return NULL;
    return gDriverRef;
}

static HRESULT Eyeline_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
    if (inDriver != gDriverRef || outInterface == NULL) return kAudioHardwareBadObjectError;
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    if (requested == NULL) return kAudioHardwareIllegalOperationError;
    HRESULT result = E_NOINTERFACE;
    if (CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID)) {
        atomic_fetch_add(&gRefCount, 1);
        *outInterface = gDriverRef;
        result = S_OK;
    }
    CFRelease(requested);
    return result;
}

static ULONG Eyeline_AddRef(void *inDriver) {
    if (inDriver != gDriverRef) return 0;
    return atomic_fetch_add(&gRefCount, 1) + 1;
}

static ULONG Eyeline_Release(void *inDriver) {
    if (inDriver != gDriverRef) return 0;
    UInt32 count = atomic_load(&gRefCount);
    while (count > 0 && !atomic_compare_exchange_weak(&gRefCount, &count, count - 1)) {}
    return count > 0 ? count - 1 : 0;
}

// MARK: - Device list changes

static void NotifyDeviceListChanged(void) {
    if (gHost == NULL) return;
    AudioObjectPropertyAddress addresses[] = {
        { kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
        { kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
    };
    gHost->PropertiesChanged(gHost, kObjectID_PlugIn, 2, addresses);
}

static void NotifyDeviceNameChanged(void) {
    if (gHost == NULL) return;
    AudioObjectPropertyAddress address = { kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    gHost->PropertiesChanged(gHost, kObjectID_Device, 1, &address);
}

// Sets the device name and the published flag. Sends the notifications on gQueue,
// because the host must not get a notification from inside one of its own calls.
static void SetDeviceName(CFStringRef name) {
    bool publish = name != NULL && CFStringGetLength(name) > 0;
    pthread_mutex_lock(&gStateMutex);
    bool wasPublished = gDevicePublished;
    bool nameChanged = false;
    if (publish) {
        nameChanged = gDeviceName == NULL || !CFEqual(gDeviceName, name);
        if (nameChanged) {
            if (gDeviceName != NULL) CFRelease(gDeviceName);
            gDeviceName = CFStringCreateCopy(NULL, name);
        }
    }
    gDevicePublished = publish;
    pthread_mutex_unlock(&gStateMutex);

    if (publish) {
        atomic_store(&gLastWriteHostTime, mach_absolute_time());
    }
    if (wasPublished != publish) {
        os_log(gLog, "The device is now %{public}s.", publish ? "visible" : "hidden");
        if (gQueue != NULL) dispatch_async(gQueue, ^{ NotifyDeviceListChanged(); });
    } else if (publish && nameChanged) {
        if (gQueue != NULL) dispatch_async(gQueue, ^{ NotifyDeviceNameChanged(); });
    }
}

static UInt64 NanosecondsSince(UInt64 hostTime) {
    static mach_timebase_info_data_t timebase;
    if (timebase.denom == 0) mach_timebase_info(&timebase);
    UInt64 now = mach_absolute_time();
    if (now <= hostTime) return 0;
    return (now - hostTime) * timebase.numer / timebase.denom;
}

static void CheckIdle(void) {
    pthread_mutex_lock(&gStateMutex);
    bool published = gDevicePublished;
    pthread_mutex_unlock(&gStateMutex);
    if (published && NanosecondsSince(atomic_load(&gLastWriteHostTime)) > kIdleTimeoutNanoseconds) {
        os_log(gLog, "No samples arrived for 10 seconds. The plug-in hides the device.");
        SetDeviceName(NULL);
    }
}

// MARK: - Basic operations

static OSStatus Eyeline_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    gHost = inHost;
    gLog = os_log_create(kEyelineAudioBundleID, "PlugIn");

    mach_timebase_info_data_t timebase;
    mach_timebase_info(&timebase);
    Float64 ticksPerSecond = 1000000000.0 * (Float64)timebase.denom / (Float64)timebase.numer;
    gHostTicksPerFrame = ticksPerSecond / kEyelineAudioSampleRate;

    SampleRingReset(&gRing);

    gQueue = dispatch_queue_create("com.grasscove.eyeline.mac.audio", DISPATCH_QUEUE_SERIAL);
    gIdleTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gQueue);
    dispatch_source_set_timer(gIdleTimer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 10);
    dispatch_source_set_event_handler(gIdleTimer, ^{ CheckIdle(); });
    dispatch_resume(gIdleTimer);

    os_log(gLog, "The Eyeline Mic add-on started.");
    return kAudioHardwareNoError;
}

static OSStatus Eyeline_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription, const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID) {
    (void)inDriver; (void)inDescription; (void)inClientInfo; (void)outDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus Eyeline_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID) {
    (void)inDriver; (void)inDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus Eyeline_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo) {
    (void)inClientInfo;
    if (inDriver != gDriverRef || inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    return kAudioHardwareNoError;
}

static OSStatus Eyeline_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo) {
    (void)inClientInfo;
    if (inDriver != gDriverRef || inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    return kAudioHardwareNoError;
}

static OSStatus Eyeline_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo) {
    (void)inChangeAction; (void)inChangeInfo;
    if (inDriver != gDriverRef || inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    return kAudioHardwareNoError;
}

static OSStatus Eyeline_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo) {
    (void)inChangeAction; (void)inChangeInfo;
    if (inDriver != gDriverRef || inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    return kAudioHardwareNoError;
}

// MARK: - Formats

static AudioStreamBasicDescription StreamFormat(void) {
    AudioStreamBasicDescription format = {
        .mSampleRate = kEyelineAudioSampleRate,
        .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
        .mBytesPerPacket = sizeof(Float32),
        .mFramesPerPacket = 1,
        .mBytesPerFrame = sizeof(Float32),
        .mChannelsPerFrame = 1,
        .mBitsPerChannel = 32,
    };
    return format;
}

// MARK: - Property helpers

// Checks the size of the output buffer and returns from the calling function if it is too small.
#define REQUIRE_SIZE(type) \
    do { if (inDataSize < sizeof(type)) return kAudioHardwareBadPropertySizeError; } while (0)

static CFStringRef CopyDeviceName(void) {
    pthread_mutex_lock(&gStateMutex);
    CFStringRef name = gDeviceName != NULL ? CFRetain(gDeviceName) : CFSTR(kDefaultDeviceName);
    pthread_mutex_unlock(&gStateMutex);
    return name;
}

static bool IsPublished(void) {
    pthread_mutex_lock(&gStateMutex);
    bool published = gDevicePublished;
    pthread_mutex_unlock(&gStateMutex);
    return published;
}

static bool IsCustomSelector(AudioObjectPropertySelector selector) {
    return selector == kEyelineAudioPropertyDeviceName || selector == kEyelineAudioPropertySamples;
}

// MARK: - HasProperty

static Boolean PlugInHasProperty(const AudioObjectPropertyAddress *inAddress) {
    switch (inAddress->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyManufacturer:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyDeviceList:
    case kAudioPlugInPropertyTranslateUIDToDevice:
    case kAudioPlugInPropertyResourceBundle:
    case kAudioObjectPropertyCustomPropertyInfoList:
        return true;
    default:
        return IsCustomSelector(inAddress->mSelector);
    }
}

static Boolean DeviceHasProperty(const AudioObjectPropertyAddress *inAddress) {
    switch (inAddress->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyManufacturer:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioDevicePropertyDeviceUID:
    case kAudioDevicePropertyModelUID:
    case kAudioDevicePropertyTransportType:
    case kAudioDevicePropertyRelatedDevices:
    case kAudioDevicePropertyClockDomain:
    case kAudioDevicePropertyDeviceIsAlive:
    case kAudioDevicePropertyDeviceIsRunning:
    case kAudioObjectPropertyControlList:
    case kAudioDevicePropertyNominalSampleRate:
    case kAudioDevicePropertyAvailableNominalSampleRates:
    case kAudioDevicePropertyIsHidden:
    case kAudioDevicePropertyZeroTimeStampPeriod:
    case kAudioDevicePropertyStreams:
        return true;
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
    case kAudioDevicePropertyLatency:
    case kAudioDevicePropertySafetyOffset:
    case kAudioDevicePropertyPreferredChannelsForStereo:
        return inAddress->mScope == kAudioObjectPropertyScopeInput || inAddress->mScope == kAudioObjectPropertyScopeOutput;
    default:
        return false;
    }
}

static Boolean StreamHasProperty(const AudioObjectPropertyAddress *inAddress) {
    switch (inAddress->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioStreamPropertyIsActive:
    case kAudioStreamPropertyDirection:
    case kAudioStreamPropertyTerminalType:
    case kAudioStreamPropertyStartingChannel:
    case kAudioStreamPropertyLatency:
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat:
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats:
        return true;
    default:
        return false;
    }
}

static Boolean Eyeline_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress) {
    (void)inClientProcessID;
    if (inDriver != gDriverRef || inAddress == NULL) return false;
    switch (inObjectID) {
    case kObjectID_PlugIn: return PlugInHasProperty(inAddress);
    case kObjectID_Device: return DeviceHasProperty(inAddress);
    case kObjectID_Stream_Input: return StreamHasProperty(inAddress);
    default: return false;
    }
}

static OSStatus Eyeline_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable) {
    if (inDriver != gDriverRef || inAddress == NULL || outIsSettable == NULL) return kAudioHardwareIllegalOperationError;
    if (!Eyeline_HasProperty(inDriver, inObjectID, inClientProcessID, inAddress)) return kAudioHardwareUnknownPropertyError;
    // The format is fixed at 48 kHz Float32 mono, so only the custom properties and the active flag are settable.
    *outIsSettable = (inObjectID == kObjectID_PlugIn && IsCustomSelector(inAddress->mSelector))
        || (inObjectID == kObjectID_Stream_Input && inAddress->mSelector == kAudioStreamPropertyIsActive);
    return kAudioHardwareNoError;
}

// MARK: - GetPropertyDataSize

static OSStatus Eyeline_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *outDataSize) {
    (void)inQualifierDataSize; (void)inQualifierData;
    if (inDriver != gDriverRef || inAddress == NULL || outDataSize == NULL) return kAudioHardwareIllegalOperationError;
    if (!Eyeline_HasProperty(inDriver, inObjectID, inClientProcessID, inAddress)) return kAudioHardwareUnknownPropertyError;

    AudioObjectPropertySelector selector = inAddress->mSelector;
    switch (selector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
        *outDataSize = sizeof(AudioClassID);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyOwner:
        *outDataSize = sizeof(AudioObjectID);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyManufacturer:
    case kAudioDevicePropertyDeviceUID:
    case kAudioDevicePropertyModelUID:
    case kAudioPlugInPropertyResourceBundle:
        *outDataSize = sizeof(CFStringRef);
        return kAudioHardwareNoError;
    default:
        break;
    }

    if (inObjectID == kObjectID_PlugIn) {
        switch (selector) {
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
            *outDataSize = IsPublished() ? sizeof(AudioObjectID) : 0;
            return kAudioHardwareNoError;
        case kAudioPlugInPropertyTranslateUIDToDevice:
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outDataSize = 2 * sizeof(AudioServerPlugInCustomPropertyInfo);
            return kAudioHardwareNoError;
        case kEyelineAudioPropertyDeviceName:
        case kEyelineAudioPropertySamples:
            *outDataSize = sizeof(CFTypeRef);
            return kAudioHardwareNoError;
        }
    } else if (inObjectID == kObjectID_Device) {
        switch (selector) {
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
            *outDataSize = inAddress->mScope == kAudioObjectPropertyScopeOutput ? 0 : sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices:
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyControlList:
            *outDataSize = 0;
            return kAudioHardwareNoError;
        case kAudioDevicePropertyNominalSampleRate:
            *outDataSize = sizeof(Float64);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates:
            *outDataSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelsForStereo:
            *outDataSize = 2 * sizeof(UInt32);
            return kAudioHardwareNoError;
        default:
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        }
    } else if (inObjectID == kObjectID_Stream_Input) {
        switch (selector) {
        case kAudioObjectPropertyOwnedObjects:
            *outDataSize = 0;
            return kAudioHardwareNoError;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            *outDataSize = sizeof(AudioStreamBasicDescription);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            *outDataSize = sizeof(AudioStreamRangedDescription);
            return kAudioHardwareNoError;
        default:
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        }
    }
    return kAudioHardwareUnknownPropertyError;
}

// MARK: - GetPropertyData

static OSStatus GetPlugInProperty(const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    switch (inAddress->mSelector) {
    case kAudioObjectPropertyBaseClass:
        REQUIRE_SIZE(AudioClassID);
        *(AudioClassID *)outData = kAudioObjectClassID;
        *outDataSize = sizeof(AudioClassID);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyClass:
        REQUIRE_SIZE(AudioClassID);
        *(AudioClassID *)outData = kAudioPlugInClassID;
        *outDataSize = sizeof(AudioClassID);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyOwner:
        REQUIRE_SIZE(AudioObjectID);
        *(AudioObjectID *)outData = kAudioObjectUnknown;
        *outDataSize = sizeof(AudioObjectID);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyManufacturer:
        REQUIRE_SIZE(CFStringRef);
        *(CFStringRef *)outData = CFSTR(kManufacturer);
        *outDataSize = sizeof(CFStringRef);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyDeviceList:
        if (IsPublished() && inDataSize >= sizeof(AudioObjectID)) {
            *(AudioObjectID *)outData = kObjectID_Device;
            *outDataSize = sizeof(AudioObjectID);
        } else {
            *outDataSize = 0;
        }
        return kAudioHardwareNoError;
    case kAudioPlugInPropertyTranslateUIDToDevice: {
        REQUIRE_SIZE(AudioObjectID);
        AudioObjectID device = kAudioObjectUnknown;
        if (inQualifierDataSize == sizeof(CFStringRef) && inQualifierData != NULL && IsPublished()) {
            CFStringRef uid = *(const CFStringRef *)inQualifierData;
            if (uid != NULL && CFStringCompare(uid, CFSTR(kDeviceUID), 0) == kCFCompareEqualTo) {
                device = kObjectID_Device;
            }
        }
        *(AudioObjectID *)outData = device;
        *outDataSize = sizeof(AudioObjectID);
        return kAudioHardwareNoError;
    }
    case kAudioPlugInPropertyResourceBundle:
        REQUIRE_SIZE(CFStringRef);
        *(CFStringRef *)outData = CFSTR("");
        *outDataSize = sizeof(CFStringRef);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyCustomPropertyInfoList: {
        AudioServerPlugInCustomPropertyInfo infos[2] = {
            { kEyelineAudioPropertyDeviceName, kAudioServerPlugInCustomPropertyDataTypeCFString, kAudioServerPlugInCustomPropertyDataTypeNone },
            { kEyelineAudioPropertySamples, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, kAudioServerPlugInCustomPropertyDataTypeNone },
        };
        UInt32 count = inDataSize / sizeof(AudioServerPlugInCustomPropertyInfo);
        if (count > 2) count = 2;
        memcpy(outData, infos, count * sizeof(AudioServerPlugInCustomPropertyInfo));
        *outDataSize = count * sizeof(AudioServerPlugInCustomPropertyInfo);
        return kAudioHardwareNoError;
    }
    case kEyelineAudioPropertyDeviceName: {
        REQUIRE_SIZE(CFStringRef);
        // The caller releases the value.
        CFStringRef name = IsPublished() ? CopyDeviceName() : CFStringCreateCopy(NULL, CFSTR(""));
        *(CFStringRef *)outData = name;
        *outDataSize = sizeof(CFStringRef);
        return kAudioHardwareNoError;
    }
    case kEyelineAudioPropertySamples:
        // The samples property is for writes only. A read gives empty data.
        REQUIRE_SIZE(CFDataRef);
        *(CFDataRef *)outData = CFDataCreate(NULL, NULL, 0);
        *outDataSize = sizeof(CFDataRef);
        return kAudioHardwareNoError;
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus GetDeviceProperty(const AudioObjectPropertyAddress *inAddress, UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    bool isInputOrGlobal = inAddress->mScope != kAudioObjectPropertyScopeOutput;
    switch (inAddress->mSelector) {
    case kAudioObjectPropertyBaseClass:
        REQUIRE_SIZE(AudioClassID);
        *(AudioClassID *)outData = kAudioObjectClassID;
        *outDataSize = sizeof(AudioClassID);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyClass:
        REQUIRE_SIZE(AudioClassID);
        *(AudioClassID *)outData = kAudioDeviceClassID;
        *outDataSize = sizeof(AudioClassID);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyOwner:
        REQUIRE_SIZE(AudioObjectID);
        *(AudioObjectID *)outData = kObjectID_PlugIn;
        *outDataSize = sizeof(AudioObjectID);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyName:
        REQUIRE_SIZE(CFStringRef);
        *(CFStringRef *)outData = CopyDeviceName();
        *outDataSize = sizeof(CFStringRef);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyManufacturer:
        REQUIRE_SIZE(CFStringRef);
        *(CFStringRef *)outData = CFSTR(kManufacturer);
        *outDataSize = sizeof(CFStringRef);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyOwnedObjects:
    case kAudioDevicePropertyStreams:
        if (isInputOrGlobal && inDataSize >= sizeof(AudioObjectID)) {
            *(AudioObjectID *)outData = kObjectID_Stream_Input;
            *outDataSize = sizeof(AudioObjectID);
        } else {
            *outDataSize = 0;
        }
        return kAudioHardwareNoError;
    case kAudioDevicePropertyDeviceUID:
        REQUIRE_SIZE(CFStringRef);
        *(CFStringRef *)outData = CFSTR(kDeviceUID);
        *outDataSize = sizeof(CFStringRef);
        return kAudioHardwareNoError;
    case kAudioDevicePropertyModelUID:
        REQUIRE_SIZE(CFStringRef);
        *(CFStringRef *)outData = CFSTR(kDeviceModelUID);
        *outDataSize = sizeof(CFStringRef);
        return kAudioHardwareNoError;
    case kAudioDevicePropertyTransportType:
        REQUIRE_SIZE(UInt32);
        *(UInt32 *)outData = kAudioDeviceTransportTypeVirtual;
        *outDataSize = sizeof(UInt32);
        return kAudioHardwareNoError;
    case kAudioDevicePropertyRelatedDevices:
        REQUIRE_SIZE(AudioObjectID);
        *(AudioObjectID *)outData = kObjectID_Device;
        *outDataSize = sizeof(AudioObjectID);
        return kAudioHardwareNoError;
    case kAudioDevicePropertyClockDomain:
    case kAudioDevicePropertyLatency:
    case kAudioDevicePropertySafetyOffset:
    case kAudioDevicePropertyIsHidden:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        REQUIRE_SIZE(UInt32);
        *(UInt32 *)outData = 0;
        *outDataSize = sizeof(UInt32);
        return kAudioHardwareNoError;
    case kAudioDevicePropertyDeviceIsAlive:
        REQUIRE_SIZE(UInt32);
        *(UInt32 *)outData = 1;
        *outDataSize = sizeof(UInt32);
        return kAudioHardwareNoError;
    case kAudioDevicePropertyDeviceIsRunning:
        REQUIRE_SIZE(UInt32);
        pthread_mutex_lock(&gStateMutex);
        *(UInt32 *)outData = gIOCount > 0 ? 1 : 0;
        pthread_mutex_unlock(&gStateMutex);
        *outDataSize = sizeof(UInt32);
        return kAudioHardwareNoError;
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        REQUIRE_SIZE(UInt32);
        // The device can be the default input. It has no output.
        *(UInt32 *)outData = inAddress->mScope == kAudioObjectPropertyScopeInput ? 1 : 0;
        *outDataSize = sizeof(UInt32);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyControlList:
        *outDataSize = 0;
        return kAudioHardwareNoError;
    case kAudioDevicePropertyNominalSampleRate:
        REQUIRE_SIZE(Float64);
        *(Float64 *)outData = kEyelineAudioSampleRate;
        *outDataSize = sizeof(Float64);
        return kAudioHardwareNoError;
    case kAudioDevicePropertyAvailableNominalSampleRates: {
        if (inDataSize < sizeof(AudioValueRange)) {
            *outDataSize = 0;
            return kAudioHardwareNoError;
        }
        AudioValueRange range = { kEyelineAudioSampleRate, kEyelineAudioSampleRate };
        *(AudioValueRange *)outData = range;
        *outDataSize = sizeof(AudioValueRange);
        return kAudioHardwareNoError;
    }
    case kAudioDevicePropertyZeroTimeStampPeriod:
        REQUIRE_SIZE(UInt32);
        *(UInt32 *)outData = kZeroTimeStampPeriod;
        *outDataSize = sizeof(UInt32);
        return kAudioHardwareNoError;
    case kAudioDevicePropertyPreferredChannelsForStereo: {
        if (inDataSize < 2 * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        // A mono device uses channel 1 for left and right.
        UInt32 *channels = (UInt32 *)outData;
        channels[0] = 1;
        channels[1] = 1;
        *outDataSize = 2 * sizeof(UInt32);
        return kAudioHardwareNoError;
    }
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus GetStreamProperty(const AudioObjectPropertyAddress *inAddress, UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    switch (inAddress->mSelector) {
    case kAudioObjectPropertyBaseClass:
        REQUIRE_SIZE(AudioClassID);
        *(AudioClassID *)outData = kAudioObjectClassID;
        *outDataSize = sizeof(AudioClassID);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyClass:
        REQUIRE_SIZE(AudioClassID);
        *(AudioClassID *)outData = kAudioStreamClassID;
        *outDataSize = sizeof(AudioClassID);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyOwner:
        REQUIRE_SIZE(AudioObjectID);
        *(AudioObjectID *)outData = kObjectID_Device;
        *outDataSize = sizeof(AudioObjectID);
        return kAudioHardwareNoError;
    case kAudioObjectPropertyOwnedObjects:
        *outDataSize = 0;
        return kAudioHardwareNoError;
    case kAudioStreamPropertyIsActive:
        REQUIRE_SIZE(UInt32);
        pthread_mutex_lock(&gStateMutex);
        *(UInt32 *)outData = gStreamIsActive ? 1 : 0;
        pthread_mutex_unlock(&gStateMutex);
        *outDataSize = sizeof(UInt32);
        return kAudioHardwareNoError;
    case kAudioStreamPropertyDirection:
        REQUIRE_SIZE(UInt32);
        // 1 means input.
        *(UInt32 *)outData = 1;
        *outDataSize = sizeof(UInt32);
        return kAudioHardwareNoError;
    case kAudioStreamPropertyTerminalType:
        REQUIRE_SIZE(UInt32);
        *(UInt32 *)outData = kAudioStreamTerminalTypeMicrophone;
        *outDataSize = sizeof(UInt32);
        return kAudioHardwareNoError;
    case kAudioStreamPropertyStartingChannel:
        REQUIRE_SIZE(UInt32);
        *(UInt32 *)outData = 1;
        *outDataSize = sizeof(UInt32);
        return kAudioHardwareNoError;
    case kAudioStreamPropertyLatency:
        REQUIRE_SIZE(UInt32);
        *(UInt32 *)outData = kTargetFrames;
        *outDataSize = sizeof(UInt32);
        return kAudioHardwareNoError;
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat:
        REQUIRE_SIZE(AudioStreamBasicDescription);
        *(AudioStreamBasicDescription *)outData = StreamFormat();
        *outDataSize = sizeof(AudioStreamBasicDescription);
        return kAudioHardwareNoError;
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats: {
        if (inDataSize < sizeof(AudioStreamRangedDescription)) {
            *outDataSize = 0;
            return kAudioHardwareNoError;
        }
        AudioStreamRangedDescription description = {
            .mFormat = StreamFormat(),
            .mSampleRateRange = { kEyelineAudioSampleRate, kEyelineAudioSampleRate },
        };
        *(AudioStreamRangedDescription *)outData = description;
        *outDataSize = sizeof(AudioStreamRangedDescription);
        return kAudioHardwareNoError;
    }
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus Eyeline_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)inClientProcessID;
    if (inDriver != gDriverRef || inAddress == NULL || outDataSize == NULL || outData == NULL) return kAudioHardwareIllegalOperationError;
    switch (inObjectID) {
    case kObjectID_PlugIn: return GetPlugInProperty(inAddress, inQualifierDataSize, inQualifierData, inDataSize, outDataSize, outData);
    case kObjectID_Device: return GetDeviceProperty(inAddress, inDataSize, outDataSize, outData);
    case kObjectID_Stream_Input: return GetStreamProperty(inAddress, inDataSize, outDataSize, outData);
    default: return kAudioHardwareBadObjectError;
    }
}

// MARK: - SetPropertyData

// Reads one write from the app. See EyelineAudioProtocol.h for the layout.
static OSStatus WriteSamples(CFTypeRef value) {
    if (value == NULL || CFGetTypeID(value) != CFDataGetTypeID()) return kAudioHardwareIllegalOperationError;
    CFDataRef data = (CFDataRef)value;
    CFIndex length = CFDataGetLength(data);
    if (length < kEyelineAudioSamplesHeaderSize) return kAudioHardwareBadPropertySizeError;

    const UInt8 *bytes = CFDataGetBytePtr(data);
    UInt32 version = (UInt32)bytes[0] | (UInt32)bytes[1] << 8 | (UInt32)bytes[2] << 16 | (UInt32)bytes[3] << 24;
    UInt32 count = (UInt32)bytes[4] | (UInt32)bytes[5] << 8 | (UInt32)bytes[6] << 16 | (UInt32)bytes[7] << 24;
    if (version != kEyelineAudioSamplesVersion) return kAudioHardwareIllegalOperationError;
    if (count > kEyelineAudioMaxSamplesPerWrite || (CFIndex)(kEyelineAudioSamplesHeaderSize + count * sizeof(float)) > length) {
        return kAudioHardwareBadPropertySizeError;
    }

    float samples[kEyelineAudioMaxSamplesPerWrite];
    memcpy(samples, bytes + kEyelineAudioSamplesHeaderSize, count * sizeof(float));
    pthread_mutex_lock(&gWriteMutex);
    SampleRingWrite(&gRing, samples, count);
    pthread_mutex_unlock(&gWriteMutex);
    atomic_store(&gLastWriteHostTime, mach_absolute_time());
    return kAudioHardwareNoError;
}

static OSStatus Eyeline_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, const void *inData) {
    (void)inClientProcessID; (void)inQualifierDataSize; (void)inQualifierData;
    if (inDriver != gDriverRef || inAddress == NULL || inData == NULL) return kAudioHardwareIllegalOperationError;

    if (inObjectID == kObjectID_PlugIn) {
        if (inDataSize < sizeof(CFTypeRef)) return kAudioHardwareBadPropertySizeError;
        CFTypeRef value = *(const CFTypeRef *)inData;
        switch (inAddress->mSelector) {
        case kEyelineAudioPropertyDeviceName:
            if (value == NULL || CFGetTypeID(value) != CFStringGetTypeID()) return kAudioHardwareIllegalOperationError;
            SetDeviceName((CFStringRef)value);
            return kAudioHardwareNoError;
        case kEyelineAudioPropertySamples:
            return WriteSamples(value);
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }
    if (inObjectID == kObjectID_Stream_Input && inAddress->mSelector == kAudioStreamPropertyIsActive) {
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        pthread_mutex_lock(&gStateMutex);
        gStreamIsActive = *(const UInt32 *)inData != 0;
        pthread_mutex_unlock(&gStateMutex);
        return kAudioHardwareNoError;
    }
    if (inObjectID == kObjectID_Device || inObjectID == kObjectID_Stream_Input) return kAudioHardwareUnsupportedOperationError;
    return kAudioHardwareBadObjectError;
}

// MARK: - IO

static OSStatus Eyeline_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    (void)inClientID;
    if (inDriver != gDriverRef || inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gStateMutex);
    if (gIOCount == UINT32_MAX) {
        pthread_mutex_unlock(&gStateMutex);
        return kAudioHardwareIllegalOperationError;
    }
    if (gIOCount == 0) {
        gNumberTimeStamps = 0;
        gAnchorHostTime = mach_absolute_time();
        // The reader waits for a full target fill level before it plays.
        gRing.playing = false;
    }
    gIOCount += 1;
    pthread_mutex_unlock(&gStateMutex);
    return kAudioHardwareNoError;
}

static OSStatus Eyeline_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    (void)inClientID;
    if (inDriver != gDriverRef || inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gStateMutex);
    if (gIOCount > 0) gIOCount -= 1;
    pthread_mutex_unlock(&gStateMutex);
    return kAudioHardwareNoError;
}

// The device clock runs at 48 kHz on the host clock. The time stamps follow the NullAudio sample.
static OSStatus Eyeline_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed) {
    (void)inClientID;
    if (inDriver != gDriverRef || inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gStateMutex);
    UInt64 now = mach_absolute_time();
    Float64 ticksPerPeriod = gHostTicksPerFrame * (Float64)kZeroTimeStampPeriod;
    UInt64 nextHostTime = gAnchorHostTime + (UInt64)((Float64)(gNumberTimeStamps + 1) * ticksPerPeriod);
    if (nextHostTime <= now) gNumberTimeStamps += 1;
    *outSampleTime = (Float64)(gNumberTimeStamps * kZeroTimeStampPeriod);
    *outHostTime = gAnchorHostTime + (UInt64)((Float64)gNumberTimeStamps * ticksPerPeriod);
    *outSeed = 1;
    pthread_mutex_unlock(&gStateMutex);
    return kAudioHardwareNoError;
}

static OSStatus Eyeline_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace) {
    (void)inClientID;
    if (inDriver != gDriverRef || inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    bool willDo = inOperationID == kAudioServerPlugInIOOperationReadInput;
    if (outWillDo != NULL) *outWillDo = willDo;
    if (outWillDoInPlace != NULL) *outWillDoInPlace = true;
    return kAudioHardwareNoError;
}

static OSStatus Eyeline_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    if (inDriver != gDriverRef || inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    return kAudioHardwareNoError;
}

// Runs on the real-time IO thread. It takes no lock and allocates no memory.
static OSStatus Eyeline_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo, void *ioMainBuffer, void *ioSecondaryBuffer) {
    (void)inClientID; (void)inIOCycleInfo; (void)ioSecondaryBuffer;
    if (inDriver != gDriverRef || inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    if (inStreamObjectID != kObjectID_Stream_Input) return kAudioHardwareBadObjectError;
    if (inOperationID == kAudioServerPlugInIOOperationReadInput && ioMainBuffer != NULL) {
        SampleRingRead(&gRing, (float *)ioMainBuffer, inIOBufferFrameSize, kTargetFrames, kExcessFrames);
    }
    return kAudioHardwareNoError;
}

static OSStatus Eyeline_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    if (inDriver != gDriverRef || inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    return kAudioHardwareNoError;
}

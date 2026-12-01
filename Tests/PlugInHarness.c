// Tests the Eyeline Mic plug-in without Core Audio.
//
// The harness loads the driver interface from EyelineAudio.c, gives it a fake host, and calls it as
// the Core Audio server does. It does not install anything. Run it with scripts/test.sh.

#include <CoreAudio/AudioServerPlugIn.h>
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "../Sources/EyelineAudioProtocol.h"

void *EyelineAudio_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID);

static int gFailures = 0;
static int gDeviceListChanges = 0;

#define CHECK(condition, message) \
    do { \
        if (condition) { printf("PASS: %s\n", message); } \
        else { printf("FAIL: %s (line %d)\n", message, __LINE__); gFailures += 1; } \
    } while (0)

static OSStatus FakePropertiesChanged(AudioServerPlugInHostRef inHost, AudioObjectID inObjectID, UInt32 inNumberAddresses, const AudioObjectPropertyAddress *inAddresses) {
    (void)inHost;
    for (UInt32 i = 0; i < inNumberAddresses; i++) {
        if (inObjectID == kAudioObjectPlugInObject && inAddresses[i].mSelector == kAudioPlugInPropertyDeviceList) {
            gDeviceListChanges += 1;
        }
    }
    return 0;
}

static AudioServerPlugInHostInterface gHost = {
    .PropertiesChanged = FakePropertiesChanged,
};

static AudioObjectPropertyAddress Address(AudioObjectPropertySelector selector, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress address = { selector, scope, kAudioObjectPropertyElementMain };
    return address;
}

static UInt32 DeviceCount(AudioServerPlugInDriverRef driver) {
    AudioObjectPropertyAddress address = Address(kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal);
    UInt32 size = 0;
    (*driver)->GetPropertyDataSize(driver, kAudioObjectPlugInObject, 0, &address, 0, NULL, &size);
    return size / sizeof(AudioObjectID);
}

static OSStatus SetCF(AudioServerPlugInDriverRef driver, AudioObjectPropertySelector selector, CFTypeRef value) {
    AudioObjectPropertyAddress address = Address(selector, kAudioObjectPropertyScopeGlobal);
    return (*driver)->SetPropertyData(driver, kAudioObjectPlugInObject, 0, &address, 0, NULL, sizeof(CFTypeRef), &value);
}

static CFDataRef SamplesData(UInt32 version, const float *samples, UInt32 count, UInt32 claimedCount) {
    CFMutableDataRef data = CFDataCreateMutable(NULL, 0);
    UInt8 header[8] = {
        (UInt8)version, (UInt8)(version >> 8), (UInt8)(version >> 16), (UInt8)(version >> 24),
        (UInt8)claimedCount, (UInt8)(claimedCount >> 8), (UInt8)(claimedCount >> 16), (UInt8)(claimedCount >> 24),
    };
    CFDataAppendBytes(data, header, 8);
    CFDataAppendBytes(data, (const UInt8 *)samples, (CFIndex)(count * sizeof(float)));
    return data;
}

static void WaitForQueue(void) {
    // The plug-in sends notifications on its own queue. Give it time to run.
    usleep(50000);
}

int main(void) {
    AudioServerPlugInDriverRef driver = EyelineAudio_Create(NULL, kAudioServerPlugInTypeUUID);
    CHECK(driver != NULL, "The factory makes the driver for the Audio Server Plug-in type.");
    CHECK(EyelineAudio_Create(NULL, kAudioServerPlugInDriverInterfaceUUID) == NULL, "The factory rejects other types.");

    void *interface = NULL;
    CFUUIDBytes interfaceID = CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID);
    CHECK((*driver)->QueryInterface(driver, interfaceID, &interface) == S_OK && interface == driver, "QueryInterface gives the driver interface.");

    AudioServerPlugInHostRef host = &gHost;
    CHECK((*driver)->Initialize(driver, host) == 0, "Initialize succeeds.");

    // Custom properties.
    AudioObjectPropertyAddress customList = Address(kAudioObjectPropertyCustomPropertyInfoList, kAudioObjectPropertyScopeGlobal);
    AudioServerPlugInCustomPropertyInfo infos[2];
    UInt32 size = 0;
    (*driver)->GetPropertyData(driver, kAudioObjectPlugInObject, 0, &customList, 0, NULL, sizeof(infos), &size, infos);
    CHECK(size == sizeof(infos), "The plug-in declares two custom properties.");
    CHECK(infos[0].mSelector == kEyelineAudioPropertyDeviceName && infos[0].mPropertyDataType == kAudioServerPlugInCustomPropertyDataTypeCFString, "The device name is a CFString.");
    CHECK(infos[1].mSelector == kEyelineAudioPropertySamples && infos[1].mPropertyDataType == kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, "The samples are a property list.");
    AudioObjectPropertyAddress nameAddress = Address(kEyelineAudioPropertyDeviceName, kAudioObjectPropertyScopeGlobal);
    Boolean settable = false;
    (*driver)->IsPropertySettable(driver, kAudioObjectPlugInObject, 0, &nameAddress, &settable);
    CHECK(settable, "The device name is settable.");

    // The device is hidden until the app sets a name.
    CHECK(DeviceCount(driver) == 0, "No device shows before the app sends audio.");
    CHECK(SetCF(driver, kEyelineAudioPropertyDeviceName, CFSTR("Kyle's iPhone (Eyeline Mic)")) == 0, "The plug-in accepts the device name.");
    WaitForQueue();
    CHECK(DeviceCount(driver) == 1, "The device shows after the app sets a name.");
    CHECK(gDeviceListChanges == 1, "The plug-in tells the host that the device list changed.");

    CFStringRef name = NULL;
    AudioObjectPropertyAddress deviceName = Address(kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal);
    (*driver)->GetPropertyData(driver, 2, 0, &deviceName, 0, NULL, sizeof(name), &size, &name);
    CHECK(name != NULL && CFEqual(name, CFSTR("Kyle's iPhone (Eyeline Mic)")), "The device has the name from the app.");
    if (name != NULL) CFRelease(name);

    AudioObjectPropertyAddress inputStreams = Address(kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput);
    AudioObjectPropertyAddress outputStreams = Address(kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput);
    (*driver)->GetPropertyDataSize(driver, 2, 0, &inputStreams, 0, NULL, &size);
    CHECK(size == sizeof(AudioObjectID), "The device has one input stream.");
    (*driver)->GetPropertyDataSize(driver, 2, 0, &outputStreams, 0, NULL, &size);
    CHECK(size == 0, "The device has no output stream.");

    AudioStreamBasicDescription format;
    AudioObjectPropertyAddress formatAddress = Address(kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal);
    (*driver)->GetPropertyData(driver, 3, 0, &formatAddress, 0, NULL, sizeof(format), &size, &format);
    CHECK(format.mSampleRate == 48000 && format.mChannelsPerFrame == 1 && format.mBitsPerChannel == 32, "The stream is 48 kHz Float32 mono.");

    UInt32 direction = 0;
    AudioObjectPropertyAddress directionAddress = Address(kAudioStreamPropertyDirection, kAudioObjectPropertyScopeGlobal);
    (*driver)->GetPropertyData(driver, 3, 0, &directionAddress, 0, NULL, sizeof(direction), &size, &direction);
    CHECK(direction == 1, "The stream is an input.");

    // Malformed samples.
    float samples[960];
    for (int i = 0; i < 960; i++) samples[i] = (float)i / 960.0f;
    CFDataRef wrongVersion = SamplesData(2, samples, 960, 960);
    CHECK(SetCF(driver, kEyelineAudioPropertySamples, wrongVersion) != 0, "The plug-in rejects a different version.");
    CFRelease(wrongVersion);
    CFDataRef shortData = SamplesData(1, samples, 100, 960);
    CHECK(SetCF(driver, kEyelineAudioPropertySamples, shortData) != 0, "The plug-in rejects data that is shorter than its count.");
    CFRelease(shortData);
    CHECK(SetCF(driver, kEyelineAudioPropertySamples, CFSTR("text")) != 0, "The plug-in rejects a value that is not data.");

    // IO: the reader waits for 30 ms plus one buffer, then plays the samples in order.
    CHECK((*driver)->StartIO(driver, 2, 0) == 0, "StartIO succeeds.");
    Boolean willDo = false, inPlace = false;
    (*driver)->WillDoIOOperation(driver, 2, 0, kAudioServerPlugInIOOperationReadInput, &willDo, &inPlace);
    CHECK(willDo, "The device reads input.");

    float output[512];
    AudioServerPlugInIOCycleInfo cycle = { 0 };
    (*driver)->DoIOOperation(driver, 2, 3, 0, kAudioServerPlugInIOOperationReadInput, 512, &cycle, output, NULL);
    CHECK(output[0] == 0 && output[511] == 0, "The device plays silence before samples arrive.");

    CFDataRef good = SamplesData(1, samples, 960, 960);
    CHECK(SetCF(driver, kEyelineAudioPropertySamples, good) == 0, "The plug-in accepts 20 ms of samples.");
    (*driver)->DoIOOperation(driver, 2, 3, 0, kAudioServerPlugInIOOperationReadInput, 512, &cycle, output, NULL);
    CHECK(output[0] == 0, "The device waits until 30 ms and one buffer of samples wait.");
    SetCF(driver, kEyelineAudioPropertySamples, good);
    (*driver)->DoIOOperation(driver, 2, 3, 0, kAudioServerPlugInIOOperationReadInput, 512, &cycle, output, NULL);
    // 1,920 samples wait. The reader needs 1,440 + 512 = 1,952 samples before it starts.
    CHECK(output[0] == 0, "The device still waits with 1,920 samples.");
    SetCF(driver, kEyelineAudioPropertySamples, good);
    (*driver)->DoIOOperation(driver, 2, 3, 0, kAudioServerPlugInIOOperationReadInput, 512, &cycle, output, NULL);
    // 2,880 samples wait. The read starts at 2,880 - 1,440 - 512 = 928, which is sample 928 of the first packet.
    CHECK(output[0] == samples[928] && output[31] == samples[959] && output[32] == samples[0], "The device plays the samples in order, 30 ms behind the newest.");
    (*driver)->DoIOOperation(driver, 2, 3, 0, kAudioServerPlugInIOOperationReadInput, 512, &cycle, output, NULL);
    CHECK(output[0] == samples[480], "The next read continues where the last read ended.");
    CFRelease(good);

    CHECK((*driver)->StopIO(driver, 2, 0) == 0, "StopIO succeeds.");

    // The app removes the device.
    CHECK(SetCF(driver, kEyelineAudioPropertyDeviceName, CFSTR("")) == 0, "The plug-in accepts an empty name.");
    WaitForQueue();
    CHECK(DeviceCount(driver) == 0, "The device goes away after the app sets an empty name.");
    CHECK(gDeviceListChanges == 2, "The plug-in tells the host again.");

    printf("%s: %d failures\n", gFailures == 0 ? "PASSED" : "FAILED", gFailures);
    return gFailures == 0 ? 0 : 1;
}

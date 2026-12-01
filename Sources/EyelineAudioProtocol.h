// The contract between the Eyeline Mac app and the Eyeline Mic add-on.
//
// The Eyeline Mac app has the other side of this contract in `AudioAddOnProtocol`.
// Do not change these values. A change breaks every installed copy of the app or the add-on.
// The README describes the contract in full.
//
// The app finds the plug-in object with `kAudioHardwarePropertyTranslateBundleIDToPlugIn`.
// Then it sets two custom properties on the plug-in object. Core Audio copies the
// CF objects from the app process to the plug-in. The plug-in declares the properties in
// `kAudioObjectPropertyCustomPropertyInfoList`, so that Core Audio can copy them.

#ifndef EyelineAudioProtocol_h
#define EyelineAudioProtocol_h

#define kEyelineAudioBundleID "com.grasscove.eyeline.mac.audio"

// A CFString. A name that is not empty shows the device with that name. An empty string removes the device.
#define kEyelineAudioPropertyDeviceName 0x65794E6D // 'eyNm'

// A CFData: a header of two little-endian UInt32 values (version, sample count),
// then the samples as Float32, 48 kHz, mono.
#define kEyelineAudioPropertySamples 0x65795043 // 'eyPC'

#define kEyelineAudioSamplesVersion 1
#define kEyelineAudioSamplesHeaderSize 8
#define kEyelineAudioMaxSamplesPerWrite 4800

#define kEyelineAudioSampleRate 48000.0

#endif

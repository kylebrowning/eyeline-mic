# Eyeline Mic

Eyeline Mic adds a microphone to your Mac that plays the sound from your iPhone or iPad.

Eyeline turns an iPhone or iPad into a camera and microphone for a Mac. The Eyeline Mac app from the Mac App Store gives you the camera. This free add-on gives you the microphone. After you install it, your device shows up in FaceTime, Zoom, QuickTime Player, and other apps as a microphone, for example "Kyle's iPhone (Eyeline Mic)".

Eyeline Mic is free and open source under the MIT license.

## Why is it a separate download?

A Mac app can add a microphone to macOS only with an audio driver in `/Library/Audio/Plug-Ins/HAL`. Only an administrator can put a file there, and apps from the Mac App Store are not allowed to do it. So the Eyeline Mac app stays in the App Store for the camera, and the microphone comes in this small installer. You install it one time.

## Privacy

Your audio stays on your Mac.

- The Eyeline Mac app receives the audio from your iPhone or iPad. The app gives the audio to this plug-in on the same Mac. The plug-in gives it to the apps that use the microphone. That is the complete path.
- The plug-in has no network access. macOS runs audio plug-ins in a sandbox, and a plug-in can use the network only if its `Info.plist` has the key `AudioServerPlugIn_Network`. [Our `Info.plist`](Sources/Info.plist) does not have it. It also does not have `AudioServerPlugIn_MachServices`, so the plug-in cannot talk to other services.
- The plug-in has no other inputs. It does not read your Mac's microphone or any other device. The only way in is the two properties in [The contract with the Eyeline app](#the-contract-with-the-eyeline-app). See `Eyeline_SetPropertyData` and `WriteSamples` in [`Sources/EyelineAudio.c`](Sources/EyelineAudio.c).
- The plug-in does not record, store, or analyze audio. It keeps at most a fraction of a second in memory, in the ring buffer in [`Sources/SampleRing.h`](Sources/SampleRing.h), so that playback stays smooth.
- The plug-in does not check which app sets its properties. Like any Core Audio device, an other app on your Mac could also send audio to it. No app can read audio from it except through the normal microphone permission of macOS.

The full plug-in is about 1,000 lines of C. You can read all of it.

## Install

1. Download `EyelineMic.pkg` from the [latest release](https://github.com/kylebrowning/eyeline-mic/releases/latest).
2. Open the file and follow the steps.
3. When the installer asks, enter your Mac password.

The installer restarts the Mac audio system at the end. If you are in a call, the sound stops for a few seconds.

To check the install, open the Eyeline Mac app and go to Settings > Microphone. It shows "Installed".

### When does the microphone show up?

The microphone appears only while the Eyeline app on your iPhone or iPad sends audio. When no device is connected, or when you turn off "Send the phone microphone" in the Eyeline settings, the microphone goes away. This is normal. Connect your device, and select the microphone in your call app.

## Uninstall

Pick one of these:

- Download `EyelineMicUninstaller.pkg` from the [latest release](https://github.com/kylebrowning/eyeline-mic/releases/latest), open it, and enter your Mac password.
- Or, in Terminal, run `scripts/uninstall.sh` from this repository. It asks for your password.

Both remove `/Library/Audio/Plug-Ins/HAL/EyelineAudio.driver` and restart the Mac audio system. To do it by hand, delete that folder as an administrator, then run `sudo killall coreaudiod`.

## Build from source

You need macOS 14 or later, Xcode, and an Apple Developer account for code signing.

| Task | Command |
| --- | --- |
| Run the tests | `scripts/test.sh` |
| Make a debug build | `xcodebuild -project EyelineMic.xcodeproj -scheme EyelineMic -destination 'platform=macOS' -derivedDataPath build/DerivedData build` |
| Make the installer packages | `scripts/build-pkg.sh` |
| Notarize the packages | `scripts/notarize.sh <keychain profile>` |
| Remove the plug-in from this Mac | `scripts/uninstall.sh` |

The project file comes from `project.yml`. If you change `project.yml`, run `xcodegen generate` and commit both files.

To sign with your own team, change `DEVELOPMENT_TEAM` in `project.yml` and `team` in `scripts/build-pkg.sh`.

### Tests

`scripts/test.sh` compiles the plug-in with a test harness, [`Tests/PlugInHarness.c`](Tests/PlugInHarness.c), and runs it. The harness gives the plug-in a fake Core Audio host. It tests the factory, the properties, the device list changes, and the IO path. It uses the address sanitizer and the undefined behavior sanitizer. The last line of the output must be `PASSED: 0 failures`. The tests do not install anything.

### Packages

`scripts/build-pkg.sh` builds a universal release (Apple silicon and Intel). Then it makes two packages in `build/`:

- `EyelineMic.pkg` installs `EyelineAudio.driver` in `/Library/Audio/Plug-Ins/HAL`. Its `preinstall` script removes an earlier copy. Its `postinstall` script runs `killall coreaudiod`. See [`Installer/scripts`](Installer/scripts).
- `EyelineMicUninstaller.pkg` has no payload. Its `postinstall` script is [`scripts/uninstall.sh`](scripts/uninstall.sh).

The script selects the signing identities from your keychain:

- If a "Developer ID Application" identity for the team is available, the script signs the plug-in with it. If not, it uses "Apple Development". Use an Apple Development build only on your own Mac.
- If a "Developer ID Installer" identity for the team is available, the script signs the packages with it. If not, the packages are not signed.

Only a package with both Developer ID signatures can be notarized.

### Notarization

Make a keychain profile for the notary service one time:

```sh
xcrun notarytool store-credentials eyeline-notary --apple-id <your Apple Account email> --team-id ABBM6U9RM5
```

The command asks for an app-specific password. Make one at [account.apple.com](https://account.apple.com). The password stays in your keychain.

Then run `scripts/notarize.sh eyeline-notary`. The script sends each package to the notary service, waits for the result, and staples the ticket to the package.

### Test a local build

1. Close calls and recordings.
2. Run `scripts/build-pkg.sh`.
3. Open `build/EyelineMic.pkg` and enter your password. If macOS blocks an unsigned package, Control-click the file and select Open.
4. Read the log in Terminal: `log stream --predicate 'subsystem == "com.grasscove.eyeline.mac.audio"'`. When Core Audio loads the plug-in, the log shows "The Eyeline Mic add-on started."
5. Connect a device in the Eyeline app. Open Audio MIDI Setup. The microphone shows as an input with 1 channel at 48 kHz.

## How it works

Eyeline Mic is a Core Audio Audio Server Plug-in. Its structure follows the NullAudio sample from Apple, ["Creating an Audio Server Driver Plug-in"](https://developer.apple.com/documentation/coreaudio/creating-an-audio-server-driver-plug-in).

- The bundle is `EyelineAudio.driver`, with the bundle ID `com.grasscove.eyeline.mac.audio`.
- The factory function is `EyelineAudio_Create`. Its UUID is `73D66505-FD97-47E0-943C-5DFE21FCE2E5`.
- The plug-in has one input device with one mono stream at 48 kHz, Float32. The device has no controls.
- The plug-in keeps 30 ms of samples in its ring after each read and reports this as the stream latency.

The device shows only while audio streams:

1. At the start, the plug-in publishes no device.
2. When the app sets a device name that is not empty, the plug-in publishes the device with that name.
3. When the app sets an empty name, the plug-in removes the device.
4. If no samples arrive for 10 seconds, the plug-in removes the device. This covers an app that stops without an empty name.

## The contract with the Eyeline app

The Eyeline Mac app and this plug-in share a small contract. The values are in [`Sources/EyelineAudioProtocol.h`](Sources/EyelineAudioProtocol.h). The Eyeline Mac app has the same values in `AudioAddOnProtocol`. Do not change them. A change breaks every installed copy of the app or the plug-in.

The app finds the plug-in object with `kAudioHardwarePropertyTranslateBundleIDToPlugIn` and the bundle ID `com.grasscove.eyeline.mac.audio`. The same lookup tells the app that the plug-in is installed. Then the app sets two custom properties on the plug-in object. The plug-in declares them in `kAudioObjectPropertyCustomPropertyInfoList`, so that Core Audio copies the values from the app process to the plug-in.

| Selector | Four-char code | Data type | Meaning |
| --- | --- | --- | --- |
| `0x65794E6D` | `'eyNm'` | `CFString` | The device name. A name that is not empty shows the device with that name. An empty string removes the device. |
| `0x65795043` | `'eyPC'` | `CFData` | One block of PCM samples. |

Both properties use the scope `kAudioObjectPropertyScopeGlobal` and the element `kAudioObjectPropertyElementMain`.

The `'eyPC'` data has this layout:

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 4 | Version, `UInt32` little-endian. The value is 1. |
| 4 | 4 | Sample count, `UInt32` little-endian. The maximum is 4,800 (100 ms). |
| 8 | 4 × count | Samples, `Float32` in the native byte order, 48 kHz, mono, from -1.0 to 1.0. |

The plug-in rejects data with a different version, a count larger than 4,800, or fewer bytes than the count needs. The app sends one block for each 20 ms packet, so 50 writes each second.

## License

MIT. See [LICENSE](LICENSE). Copyright 2026 Grasscove LLC.

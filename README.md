# DAC Volume

Sets a USB DAC's own hardware volume from an unrooted Android phone, so Android's volume
steps, including the lowest one, can go quieter than usual (or louder, for DACs that start
below full volume).

Rewrite of [polhdez/usbDacVolumeAndroid](https://github.com/polhdez/usbDacVolumeAndroid)
(itself built on [ibaiGorordo/libusbAndroidTest](https://github.com/ibaiGorordo/libusbAndroidTest)):

- A dB slider and presets replace typing four hex digits.
- It reads the DAC's descriptors to find its playback volume control (UAC1 or UAC2),
  rather than hardcoding the Apple dongle's unit ID, and asks the DAC for its range and step.
- "When plugged in, set this volume and close" only closes the app when it was launched by
  plugging the DAC in. Opening it yourself always shows the UI.
- Only USB audio devices trigger it, instead of every USB device.

## Why it needs microphone permission

Since Android 10, an app can only open a USB audio device that has an audio input (the
Apple USB-C dongle has a mic input) if it holds `RECORD_AUDIO`. Without that rule, raw USB
access would be a way around the mic permission. The app never records, and it has no
`INTERNET` permission.

## How it works

`app/src/main/cpp/uac.h` finds the playback Feature Unit: from the class-specific descriptors
for UAC1/UAC2/UAC3, or at the fixed ID 2 for UAC3 BADD devices, which have no such
descriptors. The Apple USB-C adapter's UAC3 configuration, which Pixels select, is one of those.

`dac_volume.cpp` first tries the volume requests addressed to the device rather than the
interface. usbfs doesn't block those, so nothing gets interrupted, but many DACs reject them;
the Apple adapter does. Otherwise it detaches the kernel audio driver from all the audio
interfaces, sends the requests, and re-attaches the driver to the control interface. That
rebuilds the ALSA card the way a fresh plug-in does, and sound drops out for about a second.

The original app reset the device instead. On a Pixel 9a (Android 17) that brought the card
back without its PCM device, so playback stayed dead until the DAC was replugged. The
DAC forgets its volume when unplugged.

Tested: Pixel 9a + Apple USB-C to 3.5mm adapter (05ac:110a), range -60..0 dB in 0.5 dB steps.

## Building

```sh
git submodule update --init          # libusb
JAVA_HOME=/path/to/jdk17 ./gradlew assembleRelease
adb install -r app/build/outputs/apk/release/app-release.apk
```

The release build is signed with the local debug key.

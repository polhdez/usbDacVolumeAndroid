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

`app/src/main/cpp/uac.h` finds the Feature Unit fed by the USB streaming input terminal.
`dac_volume.cpp` detaches the kernel audio driver from the Audio Control interface, sends
the class `GET`/`SET_CUR` volume requests with libusb, then resets the device so Android's
audio stack takes it back. The DAC keeps its volume across the reset, so sound drops out
for about a second each time. The setting is lost when the DAC is unplugged.

## Building

```sh
git submodule update --init          # libusb
JAVA_HOME=/path/to/jdk17 ./gradlew assembleRelease
adb install -r app/build/outputs/apk/release/app-release.apk
```

The release build is signed with the local debug key.

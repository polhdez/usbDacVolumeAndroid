// Reads and sets a USB DAC's own (hardware) playback volume over USB Audio Class requests.
//
// Volumes are signed 16-bit values in 1/256 dB, as the USB Audio spec defines them.
// The Audio Control interface is normally bound to the kernel's audio driver, so each
// operation detaches it, sends the requests, then resets the device so Android's audio
// stack picks the DAC back up. The DAC keeps its volume across that reset, so sound
// drops out for about a second.

#include <jni.h>
#include <android/log.h>
#include <libusb.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "uac.h"

#define LOG_TAG "DacVolume"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

constexpr uint8_t REQ_OUT = 0x21;  // host-to-device | class | interface
constexpr uint8_t REQ_IN = 0xA1;   // device-to-host | class | interface
constexpr unsigned TIMEOUT_MS = 500;
constexpr uint8_t NOT_AUDIO = 0xFF;

// Result codes; DacVolume.java mirrors these.
enum Status {
    OK = 0,
    ERR_OPEN = -1,
    ERR_NO_AUDIO_CONTROL = -2,
    ERR_NO_VOLUME = -3,
    ERR_CLAIM = -4,
    ERR_READ_RANGE = -5,
    ERR_WRITE = -6,
};

bool ensureLibusb() {
    static bool ready = false;
    if (ready) return true;
    // Android apps can't enumerate USB; we only ever wrap fds that UsbManager hands us.
    libusb_set_option(nullptr, LIBUSB_OPTION_NO_DEVICE_DISCOVERY);
    ready = libusb_init(nullptr) == 0;
    return ready;
}

uac::VolumeTarget findTarget(libusb_device *dev) {
    uac::VolumeTarget result;
    result.interfaceNumber = NOT_AUDIO;
    libusb_config_descriptor *config = nullptr;
    if (libusb_get_active_config_descriptor(dev, &config) != 0 &&
        libusb_get_config_descriptor(dev, 0, &config) != 0)
        return result;

    for (int i = 0; i < config->bNumInterfaces && !result.found; i++) {
        const libusb_interface &intf = config->interface[i];
        for (int a = 0; a < intf.num_altsetting && !result.found; a++) {
            const libusb_interface_descriptor &alt = intf.altsetting[a];
            if (alt.bInterfaceClass != LIBUSB_CLASS_AUDIO || alt.bInterfaceSubClass != 1) continue;
            result = uac::findPlaybackVolume(alt.extra, size_t(alt.extra_length),
                                             alt.bInterfaceNumber, alt.bInterfaceProtocol);
        }
    }
    libusb_free_config_descriptor(config);
    return result;
}

uint16_t wValue(uint8_t channel) { return uint16_t(uac::VOLUME_CONTROL << 8 | channel); }
uint16_t wIndex(const uac::VolumeTarget &t) { return uint16_t(t.unitId << 8 | t.interfaceNumber); }

bool get16(libusb_device_handle *h, const uac::VolumeTarget &t, uint8_t req, uint8_t ch, int &out) {
    uint8_t buf[2];
    if (libusb_control_transfer(h, REQ_IN, req, wValue(ch), wIndex(t), buf, 2, TIMEOUT_MS) != 2)
        return false;
    out = int16_t(buf[0] | (buf[1] << 8));
    return true;
}

bool getCur(libusb_device_handle *h, const uac::VolumeTarget &t, uint8_t ch, int &out) {
    return get16(h, t, t.uacVersion == 2 ? 0x01 /*CUR*/ : 0x81 /*GET_CUR*/, ch, out);
}

bool setCur(libusb_device_handle *h, const uac::VolumeTarget &t, uint8_t ch, int v) {
    uint8_t buf[2] = {uint8_t(v & 0xFF), uint8_t((v >> 8) & 0xFF)};
    return libusb_control_transfer(h, REQ_OUT, 0x01 /*SET_CUR, or CUR in UAC2*/, wValue(ch),
                                   wIndex(t), buf, 2, TIMEOUT_MS) == 2;
}

bool getRange(libusb_device_handle *h, const uac::VolumeTarget &t, uint8_t ch, int &mn, int &mx,
              int &res) {
    if (t.uacVersion == 2) {
        // RANGE: wNumSubRanges, then {wMIN, wMAX, wRES} per subrange.
        uint8_t hdr[2];
        if (libusb_control_transfer(h, REQ_IN, 0x02, wValue(ch), wIndex(t), hdr, 2, TIMEOUT_MS) != 2)
            return false;
        int n = std::clamp(hdr[0] | (hdr[1] << 8), 1, 16);
        uint8_t buf[2 + 6 * 16];
        int got = libusb_control_transfer(h, REQ_IN, 0x02, wValue(ch), wIndex(t), buf,
                                          uint16_t(2 + 6 * n), TIMEOUT_MS);
        if (got < 8) return false;
        n = std::min(n, (got - 2) / 6);
        auto at = [&](int off) { return int(int16_t(buf[off] | (buf[off + 1] << 8))); };
        // Use the overall span; real DACs' subranges are contiguous.
        mn = at(2);
        res = std::max(1, std::abs(at(6)));
        mx = at(2 + 6 * (n - 1) + 2);
        return mn < mx;
    }
    if (!get16(h, t, 0x82 /*GET_MIN*/, ch, mn) || !get16(h, t, 0x83 /*GET_MAX*/, ch, mx))
        return false;
    if (!get16(h, t, 0x84 /*GET_RES*/, ch, res)) res = 256;
    res = std::max(1, std::abs(res));
    return mn < mx;
}

// One detach/claim -> requests -> reset cycle. With `write`, first sets `target` (clamped to
// the DAC's range and snapped to its step) on every volume channel.
// out = {status, min, max, step, current}, volumes in 1/256 dB.
void run(int fd, bool write, int target, jint out[5]) {
    out[0] = ERR_OPEN;
    if (!ensureLibusb()) return;

    libusb_device_handle *h = nullptr;
    if (libusb_wrap_sys_device(nullptr, intptr_t(fd), &h) != 0 || !h) return;

    uac::VolumeTarget t = findTarget(libusb_get_device(h));
    if (!t.found) {
        out[0] = t.interfaceNumber == NOT_AUDIO ? ERR_NO_AUDIO_CONTROL : ERR_NO_VOLUME;
        libusb_close(h);
        return;
    }
    LOGI("UAC%d, feature unit %d on interface %d, %zu channel(s)", t.uacVersion, t.unitId,
         t.interfaceNumber, t.channels.size());

    libusb_detach_kernel_driver(h, t.interfaceNumber);  // fails harmlessly if nothing is bound
    if (libusb_claim_interface(h, t.interfaceNumber) != 0) {
        out[0] = ERR_CLAIM;
        libusb_reset_device(h);
        libusb_close(h);
        return;
    }

    int mn = 0, mx = 0, res = 0, cur = 0;
    if (!getRange(h, t, t.channels[0], mn, mx, res)) {
        out[0] = ERR_READ_RANGE;
    } else {
        out[0] = OK;
        int v = mx;
        if (write) {
            v = std::clamp(target, mn, mx);
            v = std::clamp(mn + int(std::lround(double(v - mn) / res)) * res, mn, mx);
            for (uint8_t ch : t.channels)
                if (!setCur(h, t, ch, v)) out[0] = ERR_WRITE;
        }
        if (!getCur(h, t, t.channels[0], cur)) cur = v;
        out[1] = mn;
        out[2] = mx;
        out[3] = res;
        out[4] = cur;
        LOGI("range %d..%d step %d, now %d (1/256 dB)", mn, mx, res, cur);
    }

    libusb_release_interface(h, t.interfaceNumber);
    libusb_reset_device(h);  // hand the DAC back to Android's audio driver
    libusb_close(h);         // leaves the fd open; it belongs to the UsbDeviceConnection
}

jintArray call(JNIEnv *env, int fd, bool write, int target) {
    jint out[5] = {0, 0, 0, 0, 0};
    run(fd, write, target, out);
    jintArray arr = env->NewIntArray(5);
    env->SetIntArrayRegion(arr, 0, 5, out);
    return arr;
}

}  // namespace

extern "C" JNIEXPORT jintArray JNICALL
Java_dev_local_dacvolume_DacVolume_nativeProbe(JNIEnv *env, jclass, jint fd) {
    return call(env, fd, false, 0);
}

extern "C" JNIEXPORT jintArray JNICALL
Java_dev_local_dacvolume_DacVolume_nativeSetVolume(JNIEnv *env, jclass, jint fd, jint value) {
    return call(env, fd, true, value);
}

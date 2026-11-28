// Reads and sets a USB DAC's own (hardware) playback volume over USB Audio Class requests.
//
// Volumes are signed 16-bit values in 1/256 dB, as the USB Audio spec defines them.
//
// The volume requests are addressed to the Audio Control interface, which the kernel's
// audio driver owns, and usbfs refuses interface requests unless we claim the interface.
// Two ways round that:
//
//  1. "Direct": send the same class requests with the *device* as recipient. usbfs doesn't
//     police device-recipient requests, and many DACs (Apple's included, we hope) only look
//     at wIndex to route them. Nothing is detached, so audio keeps playing.
//  2. "Detach": detach the kernel driver, claim the interface, send the requests, then
//     re-attach the driver (see run()). Sound drops out for about a second.

#include <jni.h>
#include <android/log.h>
#include <libusb.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "uac.h"

#define LOG_TAG "DacVolume"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

constexpr uint8_t REQ_OUT_INTERFACE = 0x21;  // host-to-device | class | interface
constexpr uint8_t REQ_IN_INTERFACE = 0xA1;   // device-to-host | class | interface
constexpr uint8_t REQ_OUT_DEVICE = 0x20;     // host-to-device | class | device
constexpr uint8_t REQ_IN_DEVICE = 0xA0;      // device-to-host | class | device

// Set per operation by run(); DacVolume.java serializes calls.
uint8_t REQ_OUT = REQ_OUT_INTERFACE;
uint8_t REQ_IN = REQ_IN_INTERFACE;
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

void logHex(int iface, int protocol, const unsigned char *p, int n) {
    std::string s;
    char b[4];
    for (int i = 0; i < n; i++) {
        snprintf(b, sizeof b, "%02x ", p[i]);
        s += b;
    }
    LOGI("audio control interface %d, protocol 0x%02x, %d descriptor bytes: %s", iface, protocol,
         n, s.c_str());
}

// BADD devices don't describe their channel count; like Linux, infer it from the playback
// endpoint's wMaxPacketSize, which the BADD spec fixes per format.
bool baddPlaybackIsMono(const libusb_config_descriptor *config) {
    for (int i = 0; i < config->bNumInterfaces; i++) {
        const libusb_interface &intf = config->interface[i];
        for (int a = 0; a < intf.num_altsetting; a++) {
            const libusb_interface_descriptor &alt = intf.altsetting[a];
            if (alt.bInterfaceClass != LIBUSB_CLASS_AUDIO || alt.bInterfaceSubClass != 2) continue;
            for (int e = 0; e < alt.bNumEndpoints; e++) {
                const libusb_endpoint_descriptor &ep = alt.endpoint[e];
                if ((ep.bEndpointAddress & LIBUSB_ENDPOINT_IN) != 0) continue;
                if (uac::isBaddMonoPacketSize(ep.wMaxPacketSize)) return true;
                if (uac::isBaddStereoPacketSize(ep.wMaxPacketSize)) return false;
            }
        }
    }
    return false;  // assume stereo; a mono device just rejects channel 2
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
            logHex(alt.bInterfaceNumber, alt.bInterfaceProtocol, alt.extra, alt.extra_length);
            if (alt.bInterfaceProtocol == 0x30 && alt.extra_length == 0) {
                result = uac::baddPlaybackVolume(alt.bInterfaceNumber, baddPlaybackIsMono(config));
            } else {
                result = uac::findPlaybackVolume(alt.extra, size_t(alt.extra_length),
                                                 alt.bInterfaceNumber, alt.bInterfaceProtocol);
            }
        }
    }
    libusb_free_config_descriptor(config);
    return result;
}

// Interface numbers of all USB Audio interfaces (control and streaming), control first.
std::vector<uint8_t> audioInterfaces(libusb_device *dev) {
    std::vector<uint8_t> control, streaming;
    libusb_config_descriptor *config = nullptr;
    if (libusb_get_active_config_descriptor(dev, &config) != 0 &&
        libusb_get_config_descriptor(dev, 0, &config) != 0)
        return control;
    for (int i = 0; i < config->bNumInterfaces; i++) {
        const libusb_interface &intf = config->interface[i];
        if (intf.num_altsetting < 1) continue;
        const libusb_interface_descriptor &alt = intf.altsetting[0];
        if (alt.bInterfaceClass != LIBUSB_CLASS_AUDIO) continue;
        (alt.bInterfaceSubClass == 1 ? control : streaming).push_back(alt.bInterfaceNumber);
    }
    libusb_free_config_descriptor(config);
    control.insert(control.end(), streaming.begin(), streaming.end());
    return control;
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
    return get16(h, t, t.uacVersion >= 2 ? 0x01 /*CUR*/ : 0x81 /*GET_CUR*/, ch, out);
}

bool setCur(libusb_device_handle *h, const uac::VolumeTarget &t, uint8_t ch, int v) {
    uint8_t buf[2] = {uint8_t(v & 0xFF), uint8_t((v >> 8) & 0xFF)};
    return libusb_control_transfer(h, REQ_OUT, 0x01 /*SET_CUR, or CUR in UAC2*/, wValue(ch),
                                   wIndex(t), buf, 2, TIMEOUT_MS) == 2;
}

bool getRange(libusb_device_handle *h, const uac::VolumeTarget &t, uint8_t ch, int &mn, int &mx,
              int &res) {
    if (t.uacVersion >= 2) {  // UAC3 uses the same CUR/RANGE layout as UAC2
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

// Reads the range, optionally sets `target` (clamped to the range and snapped to its step) on
// every volume channel, and reads back the current value.
// out = {status, min, max, step, current}, volumes in 1/256 dB.
void transact(libusb_device_handle *h, const uac::VolumeTarget &t, bool write, int target,
              jint out[5]) {
    int mn = 0, mx = 0, res = 0, cur = 0;
    if (!getRange(h, t, t.channels[0], mn, mx, res)) {
        out[0] = ERR_READ_RANGE;
        return;
    }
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

    // 1. Direct, without touching the kernel driver.
    REQ_IN = REQ_IN_DEVICE;
    REQ_OUT = REQ_OUT_DEVICE;
    transact(h, t, write, target, out);
    REQ_IN = REQ_IN_INTERFACE;
    REQ_OUT = REQ_OUT_INTERFACE;
    bool directWorked = out[0] == OK && (!write || std::abs(out[4] - target) <= out[3] ||
                                         out[4] == out[1] || out[4] == out[2]);
    LOGI("direct (device-recipient) requests: %s (status %d)", directWorked ? "worked" : "failed",
         out[0]);
    if (directWorked) {
        libusb_close(h);
        return;
    }

    // 2. Detach the audio driver from every audio interface, claim the control interface, send
    //    the requests, then re-attach the driver to the control interface. That re-runs the
    //    driver's probe exactly as on plug-in: it rebuilds the ALSA card and claims the
    //    streaming interfaces itself. (A plain USB reset instead rebinds the streaming
    //    interface first, which yields a card with no PCM device; Pixels' audio HAL never
    //    recovers from that.)
    std::vector<uint8_t> audioIfaces = audioInterfaces(libusb_get_device(h));
    for (uint8_t i : audioIfaces) {
        int r = libusb_detach_kernel_driver(h, i);
        LOGI("detach interface %d: %s", i, libusb_error_name(r));
    }
    int claimed = libusb_claim_interface(h, t.interfaceNumber);
    if (claimed != 0) {
        out[0] = ERR_CLAIM;
    } else {
        transact(h, t, write, target, out);
        libusb_release_interface(h, t.interfaceNumber);
    }
    int r = libusb_attach_kernel_driver(h, t.interfaceNumber);
    LOGI("re-attach interface %d: %s", t.interfaceNumber, libusb_error_name(r));
    if (r != 0 && r != LIBUSB_ERROR_NOT_FOUND) {
        libusb_reset_device(h);  // last resort to get the driver back
        LOGI("fell back to a device reset");
    }
    libusb_close(h);  // leaves the fd open; it belongs to the UsbDeviceConnection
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

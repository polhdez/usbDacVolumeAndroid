// Finds the playback volume control in a USB Audio Class (UAC1 or UAC2) device's
// Audio Control interface descriptors. No libusb or Android dependencies, so it can be
// unit-tested on a desktop against real descriptors.
#pragma once

#include <cstdint>
#include <cstddef>
#include <vector>

namespace uac {

constexpr uint8_t CS_INTERFACE = 0x24;
constexpr uint8_t AC_INPUT_TERMINAL = 0x02;
constexpr uint8_t AC_FEATURE_UNIT = 0x06;     // UAC1 and UAC2
constexpr uint8_t AC3_FEATURE_UNIT = 0x07;    // UAC3
constexpr uint16_t TERMINAL_USB_STREAMING = 0x0101;
constexpr uint8_t VOLUME_CONTROL = 0x02;

struct FeatureUnit {
    uint8_t unitId = 0;
    uint8_t sourceId = 0;
    std::vector<uint8_t> volumeChannels;  // logical channels (0 = master) with a settable volume
    bool masterHasVolume = false;
};

struct VolumeTarget {
    bool found = false;
    int uacVersion = 1;
    uint8_t interfaceNumber = 0;
    uint8_t unitId = 0;
    std::vector<uint8_t> channels;  // the channels to read and write
};

// Parses one Feature Unit descriptor. `d` points at bLength.
inline bool parseFeatureUnit(const uint8_t *d, size_t len, int uacVersion, FeatureUnit &fu) {
    if (len < 6) return false;
    fu.unitId = d[3];
    fu.sourceId = d[4];
    fu.volumeChannels.clear();
    fu.masterHasVolume = false;

    if (uacVersion >= 2) {
        // bmaControls: 4 bytes per channel starting at offset 5, then iFeature (UAC2, 1 byte)
        // or wFeatureDescrStr (UAC3, 2 bytes).
        size_t trailer = uacVersion == 3 ? 2 : 1;
        if (len < 5 + 4 + trailer) return false;
        size_t count = (len - 5 - trailer) / 4;  // master + logical channels
        for (size_t ch = 0; ch < count; ch++) {
            const uint8_t *c = d + 5 + ch * 4;
            uint32_t bits = c[0] | (c[1] << 8) | (c[2] << 16) | (uint32_t(c[3]) << 24);
            // Volume is bits 2..3; 0b11 means host-programmable.
            if (((bits >> 2) & 0x3) == 0x3) {
                if (ch == 0) fu.masterHasVolume = true;
                else fu.volumeChannels.push_back(uint8_t(ch));
            }
        }
    } else {
        // bControlSize at offset 5, bmaControls (bControlSize bytes each) from 6, then iFeature.
        if (len < 7) return false;
        uint8_t controlSize = d[5];
        if (controlSize == 0) return false;
        size_t count = (len - 7) / controlSize;
        for (size_t ch = 0; ch < count; ch++) {
            uint8_t first = d[6 + ch * controlSize];
            if (first & 0x02) {  // D1 = Volume
                if (ch == 0) fu.masterHasVolume = true;
                else fu.volumeChannels.push_back(uint8_t(ch));
            }
        }
    }
    return fu.masterHasVolume || !fu.volumeChannels.empty();
}

// `extra` holds the class-specific descriptors that follow the Audio Control interface
// descriptor; `protocol` is that interface's bInterfaceProtocol (0x20 = UAC2, 0x30 = UAC3).
// UAC3 keeps terminal and unit descriptors in the configuration (only cluster descriptors
// need a separate request), and its Feature Unit and Input Terminal start like UAC2's.
inline VolumeTarget findPlaybackVolume(const uint8_t *extra, size_t extraLen,
                                       uint8_t interfaceNumber, uint8_t protocol) {
    VolumeTarget t;
    t.interfaceNumber = interfaceNumber;
    t.uacVersion = protocol == 0x30 ? 3 : protocol == 0x20 ? 2 : 1;
    if (protocol != 0x00 && protocol != 0x20 && protocol != 0x30) return t;
    const uint8_t featureSubtype = t.uacVersion == 3 ? AC3_FEATURE_UNIT : AC_FEATURE_UNIT;

    std::vector<std::pair<uint8_t, uint16_t>> inputTerminals;  // id, type
    std::vector<FeatureUnit> units;

    for (size_t i = 0; i + 2 < extraLen;) {
        uint8_t len = extra[i];
        if (len < 3 || i + len > extraLen) break;
        const uint8_t *d = extra + i;
        if (d[1] == CS_INTERFACE) {
            if (d[2] == AC_INPUT_TERMINAL && len >= 6) {
                inputTerminals.emplace_back(d[3], uint16_t(d[4] | (d[5] << 8)));
            } else if (d[2] == featureSubtype) {
                FeatureUnit fu;
                if (parseFeatureUnit(d, len, t.uacVersion, fu)) units.push_back(fu);
            }
        }
        i += len;
    }

    auto sourceType = [&](uint8_t id) -> int {
        for (auto &it : inputTerminals) if (it.first == id) return it.second;
        return -1;  // not an input terminal (mixer, selector, ...)
    };

    // Best: a feature unit fed straight from the USB streaming input (what the phone plays).
    // Otherwise: the first one not fed from a physical input such as a microphone (0x02xx).
    const FeatureUnit *chosen = nullptr;
    for (auto &fu : units)
        if (sourceType(fu.sourceId) == TERMINAL_USB_STREAMING) { chosen = &fu; break; }
    if (!chosen)
        for (auto &fu : units) {
            int type = sourceType(fu.sourceId);
            if (type < 0 || (type & 0xFF00) != 0x0200) { chosen = &fu; break; }
        }
    if (!chosen) return t;

    t.found = true;
    t.unitId = chosen->unitId;
    // Per-channel controls if there are any (setting master as well would stack the attenuation).
    t.channels = chosen->volumeChannels.empty() ? std::vector<uint8_t>{0} : chosen->volumeChannels;
    return t;
}

// UAC3 BADD ("Basic Audio Device Definition") devices, such as Apple's current USB-C
// headphone adapter in its UAC3 configuration, ship no class-specific descriptors at all:
// the profile fixes the topology. Playback volume is always Feature Unit 2, on logical
// channel 1 (mono) or 1 and 2 (stereo). This matches Linux's snd_usb_mixer_controls_badd().
constexpr uint8_t BADD_PLAYBACK_FU = 2;

inline bool isBaddMonoPacketSize(uint16_t size) {
    return size == 0x0060 || size == 0x0062 || size == 0x0090 || size == 0x0093;
}

inline bool isBaddStereoPacketSize(uint16_t size) {
    return size == 0x00C0 || size == 0x00C4 || size == 0x0120 || size == 0x0126;
}

inline VolumeTarget baddPlaybackVolume(uint8_t interfaceNumber, bool mono) {
    VolumeTarget t;
    t.found = true;
    t.uacVersion = 3;
    t.interfaceNumber = interfaceNumber;
    t.unitId = BADD_PLAYBACK_FU;
    t.channels = mono ? std::vector<uint8_t>{1} : std::vector<uint8_t>{1, 2};
    return t;
}

}  // namespace uac

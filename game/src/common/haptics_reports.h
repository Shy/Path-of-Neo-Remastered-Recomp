// LOCAL (PON) agent/haptics: DualSense output bytes, as pure functions (unit tested: game/tests/haptics_report_test.cpp).
//
// Layouts (the same ones the user's Shinobi port sends, ps2_dualsense.cpp, which follow Linux hid-playstation and the
// SAxense / dualsense-bt-haptics reverse engineering):
//  - effects block, 47 bytes (hid-playstation dualsense_output_report_common, SDL's DS5EffectsState_t): [0] valid flags 0
//    (0x01 rumble emulation, 0x02 "no audio haptics", 0x04 right trigger, 0x08 left trigger), [2] right motor, [3] left
//    motor, [10..20] right trigger (R2) effect, [21..31] left trigger (L2) effect, [38] valid flags 2 (0x04 improved
//    rumble). SDL wraps it in USB report 0x02 (48 bytes) or Bluetooth 0x31 (78 bytes + CRC) itself.
//  - Bluetooth HD haptics, report 0x32, 142 bytes: [1] sequence << 4, [2] 0x11|0x80 packet (7 bytes: FE 00 00 00 00 FF,
//    counter), [11] 0x12|0x80 packet of 64 bytes = 32 stereo frames of signed 8-bit samples at 3 kHz (left, right),
//    [138..141] CRC32 over bytes 0..137, seeded with the HID header byte 0xA2.
//  - trigger effects, 11 bytes (Nielk1's TriggerEffectGenerator, the layout DSX and hid-playstation users share): mode
//    0x05 off, 0x21 feedback (zones from a position, 3-bit strength each), 0x25 weapon (resistance from a start zone that
//    snaps at an end zone), 0x26 vibration (zones, 3-bit amplitude, frequency in Hz). 10 zones over the trigger's travel.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace hxr {

inline uint32_t Crc32(const uint8_t* data, size_t size, uint32_t crc = 0xFFFFFFFFu) {
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc;
}
// the CRC a Bluetooth output report carries: seeded with the HID header 0xA2, over the report without its last 4 bytes
inline uint32_t BtCrc(const uint8_t* report, size_t size_without_crc) {
    const uint8_t seed = 0xA2;
    return ~Crc32(report, size_without_crc, Crc32(&seed, 1));
}

// ---- trigger effects (11 bytes) ----
inline void TriggerOff(uint8_t out[11]) {
    std::memset(out, 0, 11);
    out[0] = 0x05;
}
// resistance from zone `position` (0..9) to the end, strength 1..8
inline void TriggerFeedback(uint8_t out[11], int position, int strength) {
    std::memset(out, 0, 11);
    position = std::clamp(position, 0, 9);
    strength = std::clamp(strength, 1, 8);
    uint32_t force = 0;
    uint16_t active = 0;
    for (int i = position; i < 10; i++) {
        force |= uint32_t((strength - 1) & 7) << (3 * i);
        active |= uint16_t(1u << i);
    }
    out[0] = 0x21;
    out[1] = uint8_t(active & 0xFF);
    out[2] = uint8_t(active >> 8);
    out[3] = uint8_t(force & 0xFF);
    out[4] = uint8_t((force >> 8) & 0xFF);
    out[5] = uint8_t((force >> 16) & 0xFF);
    out[6] = uint8_t((force >> 24) & 0xFF);
}
// a trigger's break: resistance from zone `start` (2..7) that gives way at zone `end` (start+1..8), strength 1..8
inline void TriggerWeapon(uint8_t out[11], int start, int end, int strength) {
    std::memset(out, 0, 11);
    start = std::clamp(start, 2, 7);
    end = std::clamp(end, start + 1, 8);
    strength = std::clamp(strength, 1, 8);
    const uint16_t zones = uint16_t((1u << start) | (1u << end));
    out[0] = 0x25;
    out[1] = uint8_t(zones & 0xFF);
    out[2] = uint8_t(zones >> 8);
    out[3] = uint8_t(strength - 1);
}
// the trigger itself shakes from zone `position` on: amplitude 1..8, frequency 1..255 Hz
inline void TriggerVibration(uint8_t out[11], int position, int amplitude, int frequency) {
    std::memset(out, 0, 11);
    position = std::clamp(position, 0, 9);
    amplitude = std::clamp(amplitude, 1, 8);
    frequency = std::clamp(frequency, 1, 255);
    uint32_t amp = 0;
    uint16_t active = 0;
    for (int i = position; i < 10; i++) {
        amp |= uint32_t((amplitude - 1) & 7) << (3 * i);
        active |= uint16_t(1u << i);
    }
    out[0] = 0x26;
    out[1] = uint8_t(active & 0xFF);
    out[2] = uint8_t(active >> 8);
    out[3] = uint8_t(amp & 0xFF);
    out[4] = uint8_t((amp >> 8) & 0xFF);
    out[5] = uint8_t((amp >> 16) & 0xFF);
    out[6] = uint8_t((amp >> 24) & 0xFF);
    out[9] = uint8_t(frequency);
}

// ---- the 47-byte effects block with both trigger effects (what SDL_SendGamepadEffect takes for a DualSense) ----
// Only the trigger valid bits are set: motors, lights and the audio haptics stay as they are (0x02 is NOT set, so the
// actuators keep playing the HD haptics stream).
inline void EffectsTriggers(uint8_t s[47], const uint8_t r2[11], const uint8_t l2[11]) {
    std::memset(s, 0, 47);
    s[0] = 0x04 | 0x08;
    std::memcpy(s + 10, r2, 11);
    std::memcpy(s + 21, l2, 11);
}

// ---- Bluetooth HD haptics report 0x32 (142 bytes) from 32 stereo frames (left, right) of -1..1 ----
constexpr unsigned kBtFrames = 32u;
constexpr double kBtRate = 3000.0;
constexpr size_t kBtHapticsSize = 142;
inline void BtHapticsReport(uint8_t report[kBtHapticsSize], const float lr[kBtFrames * 2], uint8_t sequence,
                            uint8_t packet_counter) {
    std::memset(report, 0, kBtHapticsSize);
    report[0] = 0x32;
    report[1] = uint8_t((sequence & 15u) << 4);
    report[2] = 0x11 | 0x80;  // packet 0x11, sized
    report[3] = 7;
    report[4] = 0xFE;
    report[9] = 0xFF;
    report[10] = packet_counter;
    report[11] = 0x12 | 0x80;  // packet 0x12, sized
    report[12] = uint8_t(kBtFrames * 2u);
    for (unsigned i = 0; i < kBtFrames * 2u; ++i)
        report[13 + i] = uint8_t(int8_t(std::clamp(lr[i] * 127.0f, -128.0f, 127.0f)));
    const uint32_t crc = BtCrc(report, 138);
    std::memcpy(report + 138, &crc, 4);
}

}  // namespace hxr

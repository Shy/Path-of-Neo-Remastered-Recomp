// LOCAL (PON) agent/haptics: controller feedback engine. Game events (src/game/haptics.cpp) play short patterns of
// "parts" (a tone or noise burst with its own envelope) on a port's controller:
//  - DualSense over USB: as sound on the controller's haptic channels 3 and 4 (WASAPI), the voice coils play the waveform
//  - DualSense over Bluetooth: the same waveform as 3 kHz samples in output report 0x32 (haptics_reports.h)
//  - any other pad (and a DualSense before its HD path is up): the motors (and an Xbox pad's impulse triggers)
//  - a simulated pad (ETM_PAD_FAKE, self tests): a dry run, nothing is opened or sent, every report is logged
// Adaptive triggers (R2 / L2 resistance) go to a DualSense through SDL (input::SendPadEffect).
// Setting haptic_strength (0..150 %, default 100; 0 = no haptics, no trigger resistance).
#pragma once
#include <cstdint>

extern uint32_t pon_haptic_strength;

namespace hx {

struct Part {
    float freq = 150.0f;      // Hz
    float freq_end = 0.0f;    // > 0: the pitch slides to this by the end (a sweep)
    float ms = 50.0f;         // length
    float attack_ms = 2.0f;   // linear rise
    float decay = 4.0f;       // then exp(-decay * t / length)
    float left = 1.0f, right = 1.0f;  // actuator gains (left grip, right grip)
    float noise = 0.0f;       // share of low-passed noise, 0..1 (grit, a crack)
    float delay_ms = 0.0f;    // start after the event
    float trigger = 0.0f;     // pads without HD haptics: Xbox right impulse trigger share, 0..1
};

enum class Output { None, DryRun, UsbAudio, Bluetooth, Rumble };
const char* OutputName(Output o);

void Start();                                       // the worker thread (once; Play starts it too)
Output OutputOf(int port);                          // what a port's events go to now
void Play(int port, const Part* parts, int count, float gain);
// the resting adaptive trigger effects of a port (11 bytes each, haptics_reports.h); `why` goes to the log
void SetTriggers(int port, const uint8_t r2[11], const uint8_t l2[11], const char* why);
// a short R2 effect (a gun's kick) for `ms`, then back to the resting one
void KickR2(int port, const uint8_t r2[11], float ms);
// GameInfo::rumble: the game's own rumble. On a DualSense with HD haptics it is played as a low tone through the
// actuators (ducked under the engine's own patterns) and SDL gets 0, so SDL never switches the audio haptics off.
void GameRumble(int port, uint16_t& left, uint16_t& right);
float Strength();                                   // pon_haptic_strength as 0..1.5
bool AdaptiveTriggers(int port);                    // a DualSense (or a simulated one) with trigger effects on
int ScaledTrigger(int strength);                    // 1..8 trigger force scaled by the setting (0 = off)

// what a pattern is, for the log: rendered at 3 kHz offline (peak per side, energy, length)
struct Stats { float peak_left, peak_right, energy, ms; };
Stats Measure(const Part* parts, int count, float gain);

}  // namespace hx

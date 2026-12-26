#pragma once
#include <atomic>
#include <cstdint>

namespace input {

// the console controller's report, analog buttons are 0-255
struct Pad {
    bool connected = false;
    uint16_t buttons = 0;  // dpad up/down/left/right, start, back, left thumb, right thumb
    uint8_t analog[8] = {};  // A B X Y black white left trigger right trigger
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
};

void SetScriptAnchor();  // LOCAL (PON): XBE_PAD_SCRIPT_ANCHOR=1: script times count from this call (fr60 tests)
void Init();  // window thread, before boot; the game code window starts it earlier
uint16_t HeldOnAnyController();  // face buttons as XINPUT_GAMEPAD_A/B/X/Y masks, GameInfo::pad left out
// the controller on that port, then GameInfo::pad
Pad Poll(int port);
// whose button names the pad on that port has: 0 none, 1 Xbox or unknown, 2 PS3/PS4, 3 PS5, 4 Switch
int Family(int port);
// LOCAL (PON): the buttons the console pad has no place for, as held on that port's controller (the launcher's controller
// drawing): 1 guide / PS, 2 touchpad, 4 mute / share, 8 right back button, 16 left back button, 32 right Fn, 64 left Fn
uint32_t Extras(int port);
// LOCAL (ETM): true = Poll gives the buttons as they are on the pad, without the player's own assignments (the launcher)
void SetRaw(bool on);
void Swap(int a, int b);  // LOCAL (PON): two ports trade controllers (coop::BindPads)
double ScriptSeconds();  // LOCAL (PON): XBE_PAD_SCRIPT clock, -1 before it starts
bool Raw();  // LOCAL (PON): the launcher is reading (pad_latch.cpp leaves its reads alone)
// LOCAL (ETM): set by the quick-save code (research/quicksave.md); null until then
inline void (*g_quick_save)() = nullptr;
inline void (*g_quick_load)() = nullptr;
void Rumble(int port, uint16_t left, uint16_t right);
// LOCAL (PON) agent/haptics: what the haptics engine (src/common/haptics_engine.cpp) needs of a port's controller.
// real = an SDL controller this process opened (never true in self tests: NoRealPads); fake = ETM_PAD_FAKE.
struct PadKind {
    int family = 0;  // as Family()
    bool real = false, fake = false, bluetooth = false;
    uint16_t vendor = 0, product = 0;
};
PadKind Kind(int port);
// a raw DualSense effects block (47 bytes, SDL's DS5EffectsState_t: adaptive triggers) to a real PlayStation 5 pad
bool SendPadEffect(int port, const uint8_t* state, int size);
// motor values added on top of the game's own rumble (max of the two), plus Xbox impulse-trigger rumble; for pads
// without HD haptics. All 0 = only the game's rumble.
void SetExtraRumble(int port, uint16_t low, uint16_t high, uint16_t trig_left, uint16_t trig_right);
// LOCAL (PON): all rumble and trigger effects off, for good (crash handler, exit, relaunch); waits wait_ms for SDL to send
void StopAllFeedback(const char* why, uint32_t wait_ms = 0);
// LOCAL (ETM): the player's health 0..1, written by src/game/pad_feedback.cpp each time the HUD updates; the light bar
// follows it while it keeps coming (input.cpp), and goes back to Matrix green when it stops (menus, movies)
inline std::atomic<float> g_health{-1.0f};
inline std::atomic<uint32_t> g_health_seq{0};
inline void SetHealth(float fraction) {
    g_health.store(fraction, std::memory_order_relaxed);
    g_health_seq.fetch_add(1, std::memory_order_release);
}

}  // namespace input

// LOCAL (PON) agent/haptics: the game's events for controller feedback (engine: src/common/haptics_engine.cpp).
//
// Hooks (research/log_haptics.md has the reverse engineering):
//  - 0x3175A  weapon update (cdecl: ?, weapon object, ?, weapon state), runs each logic tick for every weapon. The shot is
//             inside: it decrements the clip (state+0x9C, int16, at 0x31DF2) and counts the shot on the owner
//             (owner+0x460, 0x31E26). Owner = [weapon+0x3F4]. A rise of owner+0x460 across the call = shots fired in
//             this tick, so the haptic starts in the same logic tick as the bullet.
//             Weapon type = ([state+0x128] - [0x2EB714]) / 0xF4, clip size [type+0x30].
//  - 0x697FE  take a hit (thiscall victim combat component, float damage, attacker component, int hit type; ret 0xC):
//             the hit resolution that applies the damage (0xB3F36 inside). Component = [actor+0x178], actor = [comp+0x41C].
//             Called from the melee attack code (0x72858), bullets / blasts (0xB0A01), throws and specials (0xB8A73...).
//  - frame end (hooks.cpp 0x161208 calls PonHapticsFrame): Neo's weapon in hand -> trigger profile; Focus on / off.
//  - XInputSetState (input::Rumble -> GameInfo::rumble -> hx::GameRumble): the game's own rumble.
// Neo = [[0x2EEC54]+0x144]; health +0x3C0 (max +0x3C4), position +0x70, right axis row +0x40; right hand weapon +0x420,
// left hand +0x41C (research/movement.md, AmmoInArmedWeapon 0x11FF6E).
//
// Log: PON_HAPTIC_LOG=1 (or XBE_PERF, every self test): "haptic: ..." per event with tick, frame, weapon, strength and
// the rendered pattern (peak left / right, energy); "haptic-src: ..." for what the frame end saw change (ammo, health),
// to line the two up (scripts/haptics_timing.py). PON_HAPTIC_DISCOVER=1: every hit and weapon type in detail.
#include "xdk/hle.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "app/app.h"
#include "app/coop_settings.h"  // LOCAL (PON)
#include "common/haptics_engine.h"
#include "common/haptics_reports.h"
#include "core/log.h"
#include "coop.h"

namespace pon_net { bool PeerGone(); }  // LOCAL (PON) overlay: netplay.cpp
extern uint32_t pon_pad_layout;  // movement.cpp: 0 Original, 1 Modern

namespace {

float RF(uint32_t a) { uint32_t v = kernel::R32(a); float f; std::memcpy(&f, &v, 4); return f; }
int16_t R16s(uint32_t a) { return int16_t(kernel::R16(a)); }
uint32_t Neo() {
    if (app::coop::OnlineSide() == 1) return coop::PlayerEntity(1);  // LOCAL (PON): online, joined: this PC's controller is Trinity's
    const uint32_t gs = kernel::R32(0x2EEC54);
    return gs ? kernel::R32(gs + 0x144) : 0;
}

bool Log() {
    static const bool on = [] {
        const char* v = std::getenv("PON_HAPTIC_LOG");
        if (v && *v) return v[0] != '0';
        return std::getenv("XBE_PERF") != nullptr;
    }();
    return on;
}
bool Discover() { static const bool on = std::getenv("PON_HAPTIC_DISCOVER") != nullptr; return on; }
double Ms() {
    static const auto t0 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}
unsigned long long Tick() { return (unsigned long long)app::g_game_ticks.load(std::memory_order_relaxed); }
uint32_t Frame() { return kernel::R32(0x2EEC8C); }

// ---- weapons ----
enum class Gun { None, Pistol, HeavyPistol, Smg, Shotgun, Rifle, Heavy, Other };
const char* GunName(Gun g) {
    switch (g) {
        case Gun::Pistol: return "pistol";
        case Gun::HeavyPistol: return "heavy pistol";
        case Gun::Smg: return "SMG";
        case Gun::Shotgun: return "shotgun";
        case Gun::Rifle: return "assault rifle";
        case Gun::Heavy: return "heavy gun";
        case Gun::Other: return "other gun";
        default: return "none";
    }
}

struct WeaponFeel {
    Gun gun;
    // resting R2: 0 off, 1 feedback(pos, str), 2 weapon(start, end, str)
    int rest_mode, a, b, c;
    // kick: R2 vibration(position, amplitude, frequency) for kick_ms after each shot
    int kick_pos, kick_amp, kick_freq;
    float kick_ms;
    hx::Part parts[4];
    int count;
    float gain;
};

// One shot of each gun. Parts: {freq, freq_end, ms, attack_ms, decay, left, right, noise, delay_ms, trigger}.
// The right grip carries the crack (the trigger hand), both grips the body; heavier guns go lower and longer.
const WeaponFeel kFeels[] = {
    {Gun::Pistol, 2, 3, 5, 6, 3, 6, 35, 60,
     {{185, 0, 30, 1, 5.0f, 0.35f, 1.0f, 0.50f, 0, 0.7f}, {70, 0, 70, 2, 4.0f, 0.75f, 0.80f, 0.10f, 0, 0.3f}}, 2, 0.85f},
    {Gun::HeavyPistol, 2, 3, 6, 8, 3, 8, 25, 90,
     {{160, 0, 36, 1, 4.5f, 0.50f, 1.0f, 0.60f, 0, 0.9f}, {55, 0, 110, 2, 3.5f, 1.0f, 0.90f, 0.15f, 0, 0.5f},
      {40, 0, 160, 10, 3.0f, 0.6f, 0.6f, 0.0f, 25, 0.0f}}, 3, 1.0f},
    {Gun::Smg, 1, 2, 3, 0, 2, 5, 45, 75,
     {{205, 0, 24, 1, 5.0f, 0.35f, 1.0f, 0.45f, 0, 0.6f}, {95, 0, 38, 1, 4.0f, 0.60f, 0.65f, 0.10f, 0, 0.2f}}, 2, 0.85f},
    {Gun::Shotgun, 2, 2, 6, 8, 2, 8, 20, 120,
     {{45, 0, 190, 2, 3.0f, 1.0f, 1.0f, 0.20f, 0, 0.8f}, {140, 0, 55, 1, 4.0f, 0.8f, 1.0f, 0.80f, 0, 0.6f},
      {230, 0, 18, 1, 5.0f, 0.15f, 0.55f, 0.30f, 380, 0.0f}, {210, 0, 22, 1, 5.0f, 0.55f, 0.20f, 0.30f, 470, 0.0f}}, 4, 1.0f},
    {Gun::Rifle, 2, 3, 5, 5, 3, 6, 40, 70,
     {{170, 0, 28, 1, 5.0f, 0.45f, 1.0f, 0.50f, 0, 0.6f}, {75, 0, 55, 1, 4.0f, 0.70f, 0.70f, 0.10f, 0, 0.3f}}, 2, 0.80f},
    {Gun::Heavy, 1, 2, 6, 0, 2, 8, 60, 90,
     {{60, 0, 45, 1, 3.5f, 0.85f, 0.85f, 0.30f, 0, 0.7f}, {150, 0, 20, 1, 5.0f, 0.4f, 0.7f, 0.5f, 0, 0.3f}}, 2, 0.85f},
    {Gun::Other, 2, 3, 5, 5, 3, 5, 35, 60,
     {{175, 0, 30, 1, 5.0f, 0.40f, 1.0f, 0.50f, 0, 0.6f}, {70, 0, 65, 2, 4.0f, 0.75f, 0.75f, 0.10f, 0, 0.3f}}, 2, 0.80f},
};
const WeaponFeel& FeelOf(Gun g) {
    for (const WeaponFeel& f : kFeels)
        if (f.gun == g) return f;
    return kFeels[std::size(kFeels) - 1];
}

// the type table entry's name, if it has one (the first printable run in the entry, or a pointer to one)
std::string TypeName(uint32_t type) {
    if (!type) return {};
    auto printable = [](uint32_t a, size_t max) {
        std::string s;
        for (size_t i = 0; i < max; i++) {
            const uint8_t c = uint8_t(kernel::R32(a + uint32_t(i)) & 0xFF);
            if (c < 0x20 || c > 0x7E) break;
            s += char(c);
        }
        return s;
    };
    for (uint32_t off = 0; off < 0x40; off += 4) {
        std::string s = printable(type + off, 40);
        if (s.size() >= 4) return s;
        const uint32_t p = kernel::R32(type + off);
        if (p > 0x10000 && p < 0x08000000) {
            s = printable(p, 40);
            if (s.size() >= 4) return s;
        }
    }
    return {};
}

struct TypeInfo { int id = -1; Gun gun = Gun::None; std::string name; int clip = 0; };
TypeInfo g_types[64];

Gun Classify(const std::string& name, int clip) {
    std::string n = name;
    std::transform(n.begin(), n.end(), n.begin(), [](char c) { return char(std::tolower(uint8_t(c))); });
    if (n.find("shotgun") != std::string::npos) return Gun::Shotgun;
    if (n.find("smg") != std::string::npos || n.find("mp5") != std::string::npos || n.find("uzi") != std::string::npos ||
        n.find("mac") != std::string::npos)
        return Gun::Smg;
    if (n.find("m16") != std::string::npos || n.find("rifle") != std::string::npos || n.find("ak") != std::string::npos ||
        n.find("assault") != std::string::npos)
        return Gun::Rifle;
    if (n.find("mini") != std::string::npos || n.find("gatling") != std::string::npos || n.find("lightning") != std::string::npos ||
        n.find("m60") != std::string::npos)
        return Gun::Heavy;
    if (n.find("agent") != std::string::npos || n.find("desert") != std::string::npos || n.find("heavy") != std::string::npos ||
        n.find("magnum") != std::string::npos)
        return Gun::HeavyPistol;
    if (n.find("pistol") != std::string::npos || n.find("beretta") != std::string::npos || n.find("glock") != std::string::npos)
        return Gun::Pistol;
    if (!name.empty() || clip > 0) {  // no name we know: by clip size
        if (clip >= 60) return Gun::Heavy;
        if (clip >= 25) return Gun::Smg;
        if (clip > 0 && clip <= 8) return Gun::Shotgun;
        return Gun::Pistol;
    }
    return Gun::Other;
}

// a weapon state (weapon object +0x43C) -> its type
const TypeInfo* TypeOf(uint32_t state) {
    if (!state) return nullptr;
    const uint32_t type = kernel::R32(state + 0x128), table = kernel::R32(0x2EB714);
    if (!type || !table || type < table) return nullptr;
    const uint32_t id = (type - table) / 0xF4;
    if (id >= std::size(g_types)) return nullptr;
    TypeInfo& t = g_types[id];
    if (t.id < 0) {
        t.id = int(id);
        t.name = TypeName(type);
        t.clip = int(kernel::R32(type + 0x30));
        t.gun = Classify(t.name, t.clip);
        if (Log() || Discover()) {
            LOGI("haptic: weapon type %u '%s' clip %d -> %s", id, t.name.c_str(), t.clip, GunName(t.gun));
            if (Discover()) {
                char line[0x40 * 3 + 1];
                for (uint32_t row = 0; row < 0xF4; row += 0x40) {
                    int o = 0;
                    for (uint32_t i = row; i < std::min<uint32_t>(row + 0x40, 0xF4); i++)
                        o += std::snprintf(line + o, sizeof line - o, "%02X", unsigned(kernel::R32(type + i) & 0xFF));
                    LOGI("haptic-discover: type %u +%02X %s", id, row, line);
                }
            }
        }
    }
    return &t;
}

// the fire point: the game counts RT (slot 13) as held from its action threshold [0x2EB738 + 13*4] of max [0x2EB808 + 13*4]
constexpr int kNeoPort = 0;

void PlayLogged(const char* what, int port, const hx::Part* parts, int n, float gain, const char* detail) {
    hx::Play(port, parts, n, gain);
    if (!Log()) return;
    const hx::Stats s = hx::Measure(parts, n, gain);
    LOGI("haptic: t %.1f ms tick %llu frame %u ev %s %s | gain %.2f peak L %.2f R %.2f energy %.4f len %.0f ms -> %s", Ms(), Tick(),
         Frame(), what, detail, gain, s.peak_left, s.peak_right, s.energy, s.ms, hx::OutputName(hx::OutputOf(port)));
}

void Kick(int port, const WeaponFeel& f) {
    uint8_t r2[11];
    const int amp = hx::ScaledTrigger(f.kick_amp);
    if (!amp) return;
    hxr::TriggerVibration(r2, f.kick_pos, amp, f.kick_freq);
    hx::KickR2(port, r2, f.kick_ms);
}

void RestTriggers(int port, Gun gun) {
    uint8_t r2[11], l2[11];
    hxr::TriggerOff(l2);
    hxr::TriggerOff(r2);
    std::string why = "no gun";
    if (gun != Gun::None) {
        const WeaponFeel& f = FeelOf(gun);
        const int c = hx::ScaledTrigger(f.rest_mode == 1 ? f.b : f.c);
        if (c && f.rest_mode == 1) hxr::TriggerFeedback(r2, f.a, c);
        if (c && f.rest_mode == 2) hxr::TriggerWeapon(r2, f.a, f.b, c);
        why = GunName(gun);
    }
    // Original layout: Focus is on LT; a light, even resistance makes holding it a deliberate act
    if (pon_pad_layout == 0) {
        const int c = hx::ScaledTrigger(2);
        if (c) hxr::TriggerFeedback(l2, 3, c);
    }
    hx::SetTriggers(port, r2, l2, why.c_str());
}

// The game fires on any RT travel (its action threshold for slot 13, [0x2EB738 + 13*4], is 0 of 255). With a DualSense's
// trigger resistance the shot belongs where the wall gives way, so while a gun is in hand the threshold follows the gun's
// break (zone z of 10 = trigger value ~25.5 z): pistol and rifle break at zone 5, heavy pistol 6, shotgun 6; the SMG and
// heavy guns (feedback, no break) fire a little way into their resistance. Other pads and no gun: the game's own 0.
void FireThreshold(Gun gun) {
    static uint32_t original = ~0u;
    const uint32_t addr = 0x2EB738 + 13 * 4;
    const uint32_t cur = kernel::R32(addr);
    if (original == ~0u) original = cur;
    uint32_t want = original;
    // LOCAL (PON): online never: it is the game's own memory, and a PC with a DualSense would shoot at another trigger depth than
    // the other PC computes (desync)
    if (gun != Gun::None && app::coop::OnlineSide() < 0 && (!std::getenv("PON_NET") || pon_net::PeerGone()) && hx::AdaptiveTriggers(kNeoPort)) {
        const WeaponFeel& f = FeelOf(gun);
        want = f.rest_mode == 2 ? uint32_t(f.b * 25 - 8) : f.rest_mode == 1 ? uint32_t(f.a * 25 + 25) : original;
    }
    if (cur != want) {
        kernel::W32(addr, want);
        if (Log()) LOGI("haptic: RT fire threshold %u -> %u (%s)", cur, want, GunName(gun));
    }
}

// ---- melee and hits ----
struct HitFeel { const char* name; hx::Part parts[4]; int count; float gain; };
const HitFeel kLight = {"light", {{125, 0, 34, 1, 5.0f, 0.6f, 0.6f, 0.25f, 0, 0}, {62, 0, 50, 1, 4.5f, 0.5f, 0.5f, 0.05f, 0, 0}}, 2, 0.65f};
const HitFeel kMedium = {"medium", {{105, 0, 44, 1, 4.5f, 0.8f, 0.8f, 0.30f, 0, 0}, {52, 0, 80, 1, 4.0f, 0.8f, 0.8f, 0.05f, 0, 0}}, 2, 0.85f};
const HitFeel kHeavy = {"heavy", {{150, 0, 22, 1, 5.0f, 0.6f, 0.6f, 0.80f, 0, 0}, {80, 0, 62, 1, 4.0f, 1.0f, 1.0f, 0.35f, 0, 0},
                                  {40, 0, 140, 2, 3.0f, 1.0f, 1.0f, 0.0f, 0, 0}}, 3, 1.0f};
const HitFeel kFinisher = {"finisher", {{150, 0, 24, 1, 5.0f, 0.7f, 0.7f, 0.85f, 0, 0}, {75, 0, 70, 1, 3.5f, 1.0f, 1.0f, 0.35f, 0, 0},
                                        {38, 0, 170, 2, 2.8f, 1.0f, 1.0f, 0.0f, 0, 0}, {30, 0, 230, 8, 2.5f, 0.8f, 0.8f, 0.0f, 35, 0}}, 4, 1.15f};
const HitFeel kTaken = {"taken", {{140, 0, 30, 1, 5.0f, 0.6f, 0.6f, 0.70f, 0, 0}, {62, 0, 95, 2, 4.0f, 0.9f, 0.9f, 0.40f, 0, 0}}, 2, 0.9f};

bool g_focus = false;
int g_in_take_hit = 0;  // 0x697FE is running (its own 0xB3F36 call is not a second event)

// victim on Neo's left or right: -1 .. 1 (his x axis row +0x40 points right)
float SideOf(uint32_t neo, uint32_t other) {
    if (!neo || !other) return 0.0f;
    const float dx = RF(other + 0x70) - RF(neo + 0x70), dy = RF(other + 0x74) - RF(neo + 0x74), dz = RF(other + 0x78) - RF(neo + 0x78);
    const float ax = RF(neo + 0x40), ay = RF(neo + 0x44), az = RF(neo + 0x48);
    const float len = std::sqrt(dx * dx + dy * dy + dz * dz), alen = std::sqrt(ax * ax + ay * ay + az * az);
    if (len < 1e-3f || alen < 1e-3f) return 0.0f;
    return std::clamp((dx * ax + dy * ay + dz * az) / (len * alen), -1.0f, 1.0f);
}

void PlayHit(const char* what, const HitFeel& h, float gain, float side, bool focus, const char* detail) {
    hx::Part p[4];
    for (int i = 0; i < h.count; i++) {
        p[i] = h.parts[i];
        // pan: the side the blow lands on gets it all, the other grip 55 %
        p[i].left *= side > 0.25f ? 0.55f + 0.45f * (1.0f - side) : 1.0f;
        p[i].right *= side < -0.25f ? 0.55f + 0.45f * (1.0f + side) : 1.0f;
        if (focus) { p[i].ms *= 1.35f; p[i].decay *= 0.8f; }  // Focus: slower time, a longer, rounder blow
    }
    char d[200];
    std::snprintf(d, sizeof d, "%s side %+.2f%s %s", h.name, side, focus ? " focus" : "", detail);
    PlayLogged(what, kNeoPort, p, h.count, gain * h.gain * (focus ? 1.2f : 1.0f), d);
}

// recently hit actors, so the frame end can report when their health really fell (timing evidence)
struct Watch { uint32_t actor; float health; unsigned long long tick; };
Watch g_watch[16];
int g_watch_n = 0;
void WatchActor(uint32_t a, float before) {  // before: its health before this hit (the frame end compares with it)
    if (!Log() || !a) return;
    for (int i = 0; i < g_watch_n; i++)
        if (g_watch[i].actor == a) return;
    Watch w{a, before, Tick()};
    if (g_watch_n < 16) g_watch[g_watch_n++] = w;
    else { std::memmove(g_watch, g_watch + 1, sizeof(Watch) * 15); g_watch[15] = w; }
}

}  // namespace

// ---- 0x3175A weapon update ----
X86_EXTERN_FUNC(__imp__sub_0003175A);
X86_FUNC(sub_0003175A) {
    const uint32_t weapon = kernel::R32(ctx.esp + 8);
    const uint32_t owner = weapon ? kernel::R32(weapon + 0x3F4) : 0;
    const uint32_t neo = Neo();
    if (!owner || owner != neo) {
        __imp__sub_0003175A(ctx, base);
        return;
    }
    const uint32_t shots = kernel::R32(owner + 0x460);
    const uint32_t state = kernel::R32(weapon + 0x43C);
    const int16_t ammo = state ? R16s(state + 0x9C) : 0;
    __imp__sub_0003175A(ctx, base);
    const uint32_t fired = kernel::R32(owner + 0x460) - shots;
    if (!fired || fired > 8) return;
    const TypeInfo* t = TypeOf(state);
    const Gun gun = t ? t->gun : Gun::Other;
    const WeaponFeel& f = FeelOf(gun);
    char d[160];
    std::snprintf(d, sizeof d, "weapon %d '%s' %s ammo %d -> %d shots %u%s", t ? t->id : -1, t ? t->name.c_str() : "", GunName(gun), ammo,
                  state ? R16s(state + 0x9C) : 0, fired, weapon == kernel::R32(owner + 0x41C) ? " left hand" : "");
    hx::Part p[4];
    for (int i = 0; i < f.count; i++) {
        p[i] = f.parts[i];
        if (weapon == kernel::R32(owner + 0x41C) && weapon != kernel::R32(owner + 0x420)) std::swap(p[i].left, p[i].right);  // left hand gun
    }
    PlayLogged("fire", kNeoPort, p, f.count, f.gain * (g_focus ? 1.1f : 1.0f), d);
    Kick(kNeoPort, f);
}

// ---- 0x697FE take a hit ----
X86_EXTERN_FUNC(__imp__sub_000697FE);
bool PonFriendlyHit(uint32_t victim, uint32_t attacker);  // LOCAL (PON) agent/split60: p2cam.cpp: one co-op player hits the other
uint32_t g_pon_last_hit_kind = 0;  // LOCAL (PON): for the test PON_P2_FRIENDLY_TEST (coop.cpp)
X86_FUNC(sub_000697FE) {
    if (const uint32_t k = kernel::R32(ctx.esp + 12)) g_pon_last_hit_kind = k;
    if (PonFriendlyHit(ctx.ecx, kernel::R32(ctx.esp + 8))) {  // LOCAL (PON) agent/split60: the game's own way out (0x6985B), 0 damage
        const uint32_t sw = kernel::R32(0x2EF594) + 0xB0, old = kernel::R32(sw);
        kernel::W32(ctx.esp + 4, 0);
        kernel::W32(sw, 1);
        __imp__sub_000697FE(ctx, base);
        kernel::W32(sw, old);
        return;
    }
    const uint32_t victim_comp = ctx.ecx, attacker_comp = kernel::R32(ctx.esp + 8), type = kernel::R32(ctx.esp + 12);
    const float damage = RF(ctx.esp + 4);
    const uint32_t ret = kernel::R32(ctx.esp);
    const uint32_t victim = victim_comp ? kernel::R32(victim_comp + 0x41C) : 0;
    const uint32_t attacker = attacker_comp ? kernel::R32(attacker_comp + 0x41C) : 0;
    const float before = victim ? RF(victim + 0x3C0) : 0.0f, max = victim ? RF(victim + 0x3C4) : 0.0f;
    g_in_take_hit++;
    __imp__sub_000697FE(ctx, base);
    g_in_take_hit--;
    // LOCAL (PON) agent/coopsweep test PON_FIGHT_LOG=1: every hit of the game, who on whom (co-op independence)
    if (static const bool fl = std::getenv("PON_FIGHT_LOG") != nullptr; fl && victim) {
        const uint32_t p1 = coop::RealP1(), p2 = coop::PlayerEntity(1);
        const auto who = [&](uint32_t a) { return !a ? 0 : a == p1 ? 1 : a == p2 ? 2 : 3; };  // 0 world, 1 Neo, 2 P2, 3 other
        LOGI("fight: hit %d>%d type %u dmg %.1f hp %.1f->%.1f ids %d>%d", who(attacker), who(victim), type, damage, before, RF(victim + 0x3C0),
             attacker ? int(kernel::R32(attacker + 0x14C)) : -1, int(kernel::R32(victim + 0x14C)));
    }
    const uint32_t neo = Neo();
    if (!neo || !victim) return;
    const float after = RF(victim + 0x3C0), dealt = std::max(0.0f, before - after);
    if (Discover())
        LOGI("haptic-discover: hit tick %llu from %08X victim %08X%s attacker %08X%s type %u damage %.2f health %.1f -> %.1f of %.1f",
             Tick(), ret, victim, victim == neo ? " (Neo)" : "", attacker, attacker == neo ? " (Neo)" : "", type, damage, before, after, max);
    char d[200];
    if (attacker == neo && victim != neo) {
        // what kind of blow (hit types seen in tests, research/log_haptics.md): 0..3 the steps of a combo, 8 a combo's
        // heavy last blow, 48 / 54 the rapid multi-hit specials (0xB8C46), 57 throws and slams (0xB8A78 / 0xB8B24);
        // else by the damage against the victim's full health. A kill is the finisher.
        const float frac = max > 0.0f ? std::max(dealt, damage) / max : 0.0f;
        const bool kill = before > 0.0f && after <= 0.0f;
        const bool slam = type == 57 || ret == 0xB8A78 || ret == 0xB8B24;
        const HitFeel* h = frac >= 0.10f ? &kHeavy : frac >= 0.04f ? &kMedium : &kLight;
        if (type <= 2) h = frac >= 0.06f ? &kMedium : &kLight;
        else if (type == 3) h = &kMedium;
        else if (type == 8 || slam) h = &kHeavy;
        else if (type == 48 || type == 54) h = frac >= 0.10f ? &kHeavy : &kMedium;
        if (kill) h = &kFinisher;
        // a combo builds: each hit within 0.6 s of the last lands 6 % harder (up to +30 %)
        static double last_ms = -1e9;
        static int chain = 0;
        const double now = Ms();
        chain = now - last_ms < 600.0 ? std::min(chain + 1, 5) : 0;
        last_ms = now;
        const float gain = std::clamp(0.75f + frac * 2.5f, 0.75f, 1.25f) * (1.0f + 0.06f * float(chain));
        std::snprintf(d, sizeof d, "type %u damage %.1f dealt %.1f of %.0f (%.1f%%) chain %d%s via %08X", type, damage, dealt, max,
                      frac * 100.0f, chain, kill ? " KO" : slam ? " slam" : "", ret);
        PlayHit("melee", *h, gain, SideOf(neo, victim), g_focus, d);
        WatchActor(victim, before);
    } else if (victim == neo) {
        const float frac = max > 0.0f ? std::max(dealt, damage) / max : 0.0f;
        if (frac <= 0.0f) return;
        const float gain = std::clamp(0.55f + frac * 3.0f, 0.55f, 1.3f);
        std::snprintf(d, sizeof d, "type %u damage %.1f dealt %.1f of %.0f (%.0f%%) from %08X via %08X", type, damage, dealt, max, frac * 100.0f,
                      attacker, ret);
        PlayHit("hit-taken", kTaken, gain, SideOf(neo, attacker), false, d);
    }
}

// ---- frame end (hooks.cpp sub_00161208) ----
void PonHapticsFrame() {
    static bool started = false;
    if (!started) {
        started = true;
        hx::Start();
        if (std::getenv("PON_HAPTIC_TABLE")) {  // the profiles as rendered (3 kHz, strength 100 %): distinct guns, graded hits
            for (const WeaponFeel& f : kFeels) {
                const hx::Stats st = hx::Measure(f.parts, f.count, f.gain);
                LOGI("haptic-table: gun %-13s peak L %.2f R %.2f energy %.4f len %3.0f ms | R2 rest mode %d (%d,%d,%d) kick vib pos %d amp %d %d Hz %.0f ms",
                     GunName(f.gun), st.peak_left, st.peak_right, st.energy, st.ms, f.rest_mode, f.a, f.b, f.c, f.kick_pos, f.kick_amp,
                     f.kick_freq, f.kick_ms);
            }
            for (const HitFeel* h : {&kLight, &kMedium, &kHeavy, &kFinisher, &kTaken}) {
                const hx::Stats st = hx::Measure(h->parts, h->count, h->gain);
                LOGI("haptic-table: hit %-9s peak L %.2f R %.2f energy %.4f len %3.0f ms", h->name, st.peak_left, st.peak_right, st.energy, st.ms);
            }
        }
    }
    const uint32_t neo = Neo();
    // the gun in Neo's right hand (else left) -> the resting trigger profile
    Gun gun = Gun::None;
    uint32_t w = 0, state = 0;
    if (neo) {
        w = kernel::R32(neo + 0x420);
        if (!w) w = kernel::R32(neo + 0x41C);
        state = w ? kernel::R32(w + 0x43C) : 0;
        if (const TypeInfo* t = TypeOf(state)) gun = t->gun;
    }
    static Gun last_gun = Gun::Other;
    static uint32_t last_layout = ~0u, last_strength = ~0u;
    if (gun != last_gun || pon_pad_layout != last_layout || pon_haptic_strength != last_strength) {
        if (Log() && gun != last_gun)
            LOGI("haptic-src: tick %llu frame %u weapon in hand %08X -> %s", Tick(), Frame(), w, GunName(gun));
        static bool told = false;
        if (Log() && gun != Gun::None && !told) {
            told = true;
            LOGI("haptic: RT fire threshold %d of %d (slot 13), LT %d of %d", int(kernel::R32(0x2EB738 + 13 * 4)),
                 int(kernel::R32(0x2EB808 + 13 * 4)), int(kernel::R32(0x2EB738 + 10 * 4)), int(kernel::R32(0x2EB808 + 10 * 4)));
        }
        last_gun = gun;
        last_layout = pon_pad_layout;
        last_strength = pon_haptic_strength;
        RestTriggers(kNeoPort, gun);
    }
    FireThreshold(gun);
    if (Log() && state) {  // the clip as the frame end sees it (timing evidence for the fire events)
        static uint32_t last_state = 0;
        static int16_t last_ammo = 0;
        const int16_t a = R16s(state + 0x9C);
        if (state == last_state && a < last_ammo) LOGI("haptic-src: tick %llu frame %u ammo %d -> %d", Tick(), Frame(), last_ammo, a);
        last_state = state;
        last_ammo = a;
    }
    // Focus: the game's speed drops to 0.4 while it is held
    const uint32_t gc = kernel::R32(0x2EEC5C);
    const float unit = RF(0x2EECA4);
    const float speed = gc && unit > 0.0f ? RF(gc + 0x2B0) / unit : 1.0f;
    // ... but cutscene starts slow it too: Focus is the slow time while Neo's Focus energy (+0x3D0) drains
    static float last_energy = -1.0f;
    static int drain_frames = 0;
    const float energy = neo ? RF(neo + 0x3D0) : 0.0f;
    if (neo && energy < last_energy - 1e-3f) drain_frames = 12; else if (drain_frames > 0) drain_frames--;
    last_energy = energy;
    const bool focus = neo && speed < 0.9f && drain_frames > 0;
    if (focus != g_focus) {
        g_focus = focus;
        static const hx::Part kOn[] = {{90, 32, 380, 60, 1.6f, 0.9f, 0.9f, 0.1f, 0, 0}, {45, 0, 300, 120, 2.0f, 0.5f, 0.5f, 0.0f, 60, 0}};
        static const hx::Part kOff[] = {{35, 95, 230, 30, 2.5f, 0.7f, 0.7f, 0.05f, 0, 0}};
        char d[64];
        std::snprintf(d, sizeof d, "speed %.2f", speed);
        if (focus) PlayLogged("focus-on", kNeoPort, kOn, 2, 0.55f, d);
        else PlayLogged("focus-off", kNeoPort, kOff, 1, 0.35f, d);
    }
    // health of the actors Neo hit, as the frame end sees it
    for (int i = 0; i < g_watch_n; i++) {
        Watch& wa = g_watch[i];
        const float h = RF(wa.actor + 0x3C0);
        if (h < wa.health - 0.01f) LOGI("haptic-src: tick %llu frame %u health %08X %.1f -> %.1f", Tick(), Frame(), wa.actor, wa.health, h);
        wa.health = h;
    }
}

// ---- 0xB3F36 damage (hooks.cpp calls this after the original): damage that does not come through 0x697FE ----
void PonHapticsDamage(uint32_t self, float amount, float before, float after, uint32_t ret, uint32_t up) {
    if (!self || g_in_take_hit) return;
    const uint32_t neo = Neo();
    if (Discover())
        LOGI("haptic-discover: damage tick %llu actor %08X%s amount %.2f health %.1f -> %.1f of %.1f from %08X up %08X", Tick(), self,
             self == neo ? " (Neo)" : "", amount, before, after, RF(self + 0x3C4), ret, up);
}

// ---- 0x2746D damage message (actor, float amount; ret 8): difficulty-scaled damage sent to an actor's component. Callers
// 0x30F71 / 0x32627 (bullets), 0x1978A, 0x1A305, 0x1A335, 0x23164. Discovery only: who damages whom outside 0x697FE.
X86_EXTERN_FUNC(__imp__sub_0002746D);
X86_FUNC(sub_0002746D) {
    const uint32_t actor = kernel::R32(ctx.esp + 4), ret = kernel::R32(ctx.esp);
    const float amount = RF(ctx.esp + 8);
    __imp__sub_0002746D(ctx, base);
    if (Discover() && !g_in_take_hit)
        LOGI("haptic-discover: damage-msg tick %llu actor %08X%s amount %.2f from %08X", Tick(), actor, actor == Neo() ? " (Neo)" : "", amount, ret);
}

// LOCAL (PON) agent/coopsweep: does this player hold a gun (keyboard.cpp: the PC game's "strike / draw and fire")? A clip of one is
// left out (not known to be a gun).
bool PonGunInHand(int player) {
    const auto ok = [](uint32_t a) { return (a >= 0x10000 && a < 0x04000000) || (a >= 0x80000000u && a < mem::PhysicalEnd()); };
    if (!ok(kernel::R32(0x2EEC54))) return false;
    const uint32_t actor = coop::PlayerEntity(player);
    const uint32_t w = ok(actor) ? kernel::R32(actor + 0x420) : 0;
    const uint32_t state = ok(w) ? kernel::R32(w + 0x43C) : 0;
    const uint32_t type = ok(state) ? kernel::R32(state + 0x128) : 0;
    return ok(type) && int(kernel::R32(type + 0x30)) >= 2;
}

// LOCAL (PON): movement research and options (agent/movement).
// PON_MOVELOG=<file>: after every pad update of the game (sub_00155E8F, once per game frame) append one record to <file>:
//   u32 magic 'MOVE', u32 ms since start, u32 game frame [0x2EEC8C], u32 player, f32 time scales [0x2EECC4] [0x2EECC8],
//   u32 scheme [0x2FBE10], u32 0, 0x2A4 bytes of player 1's control
//   block (0x2EB870: action values +0x18, slot intensities +0x7C, previous actions +0xE0), 0x800 bytes of the player.
// Once at the start: the controller schemes (count [0x2FBE18], base [0x2FBE0C], 0x40 bytes each, current [0x2FBE10]),
// the slot table 0x310108 and the action thresholds 0x2EB738 go to the log.
#include "xdk/hle.h"
#include "kernel/memory.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "app/app.h"  // LOCAL (PON): CutsceneFreshMs
#include "core/log.h"

extern uint32_t g_turn_why;  // LOCAL (PON): TurnBoost below, last gate (movelog)

namespace {
void Bytes(uint32_t a, uint8_t* out, uint32_t n) {
    for (uint32_t i = 0; i < n; i += 4) {
        const uint32_t v = kernel::R32(a + i);
        std::memcpy(out + i, &v, 4);
    }
}

void DumpOnce() {
    static bool done = false;
    if (done || !kernel::R32(0x2FBE0C)) return;
    done = true;
    const uint32_t base = kernel::R32(0x2FBE0C), count = kernel::R32(0x2FBE18), cur = kernel::R32(0x2FBE10);
    LOGI("movelog: schemes base %08X count %u current %08X (index %d)", base, count, cur, int((cur - base) / 0x40) - 3);
    for (uint32_t s = 0; s < count && s < 16; s++) {
        char line[600] = {};
        int o = 0;
        for (uint32_t i = 0; i < 0x40; i += 4) o += std::snprintf(line + o, sizeof line - o, " %08X", kernel::R32(base + s * 0x40 + i));
        LOGI("movelog: scheme %u:%s", s, line);
    }
    char line[600] = {};
    int o = 0;
    for (uint32_t i = 0; i < 25; i++) o += std::snprintf(line + o, sizeof line - o, " %d", int(kernel::R32(0x2EB738 + i * 4)));
    LOGI("movelog: thresholds:%s", line);
    o = 0;
    for (uint32_t i = 0; i < 25; i++) o += std::snprintf(line + o, sizeof line - o, " %d", int(kernel::R32(0x310108 + i * 4)));
    LOGI("movelog: slots:%s", line);
}

void Record() {
    static const char* path = std::getenv("PON_MOVELOG");
    if (!path) return;
    static FILE* f = std::fopen(path, "wb");
    static const auto t0 = std::chrono::steady_clock::now();
    if (!f) return;
    DumpOnce();
    const uint32_t gs = kernel::R32(0x2EEC54);
    const uint32_t pl = gs ? kernel::R32(gs + 0x144) : 0;
    // LOCAL (PON): record 'MOV2' = the old record + 0x390 bytes: player 1's input command 0x2EED68 (0x140), 16 bytes of the
    // player's state object [pl+0x178]+0x5D0, 0x100 bytes of each weapon object [pl+0x41C] and [pl+0x420], 0x40 bytes of
    // the weapon inventory [[0x2CF220]+0xD8] (count +0x28). head[7] = ms since the last letterbox / film picture
    // (cutscene), capped at 0xFFFF, high half = the turn boost's last gate (g_turn_why: 1 boosted).
    static std::vector<uint8_t> rec(32 + 0x2A4 + 0x800 + 0x390);
    const int64_t cs = app::CutsceneFreshMs();
    const uint32_t head[8] = {0x32564F4D, uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                       std::chrono::steady_clock::now() - t0).count()),
                              kernel::R32(0x2EEC8C), pl, kernel::R32(0x2EECC4), kernel::R32(0x2EECC8), kernel::R32(0x2FBE10),
                              uint32_t(std::clamp<int64_t>(cs, 0, 0xFFFF)) | (g_turn_why << 16)};
    std::memcpy(rec.data(), head, 32);
    Bytes(0x2EB870, rec.data() + 32, 0x2A4);
    if (pl) Bytes(pl, rec.data() + 32 + 0x2A4, 0x800);
    else std::memset(rec.data() + 32 + 0x2A4, 0, 0x800);
    uint8_t* x = rec.data() + 32 + 0x2A4 + 0x800;
    std::memset(x, 0, 0x390);
    Bytes(0x2EED68, x, 0x140);
    auto ok = [](uint32_t a) { return (a >= 0x10000 && a < 0x04000000) || (a >= 0x80000000u && a < mem::PhysicalEnd()); };
    if (ok(pl)) {
        const uint32_t st = kernel::R32(pl + 0x178), w0 = kernel::R32(pl + 0x41C), w1 = kernel::R32(pl + 0x420);
        if (ok(st)) Bytes(st + 0x5D0, x + 0x140, 0x10);
        if (ok(w0)) Bytes(w0, x + 0x150, 0x100);
        if (ok(w1)) Bytes(w1, x + 0x250, 0x100);
    }
    const uint32_t g = kernel::R32(0x2CF220), inv = ok(g) ? kernel::R32(g + 0xD8) : 0;
    if (ok(inv)) Bytes(inv, x + 0x350, 0x40);
    std::fwrite(rec.data(), 1, rec.size(), f);
    std::fflush(f);
}
}  // namespace

bool pon_responsive_movement = true;  // settings key responsive_movement
uint32_t pon_pad_layout = 1;          // settings key pad_layout: 0 Original, 1 Modern

namespace {
void WF(uint32_t a, float f) { uint32_t v; std::memcpy(&v, &f, 4); kernel::W32(a, v); }

// The game's stick chain (0x155BB1, 0x155C34, 0x3A92E), per axis: an axis at or under 48 % of full is zeroed, the rest
// becomes a slot value (|axis| / 128 - 100) * 255 / 155, and an action reads (value - 76) / (max - 76). Together an axis
// does nothing under about 57 % of the stick, so a push off a straight line snaps to it until the other axis passes
// that (one of the "heavy" feelings). Responsive: 12 % per axis (our radial dead zone already took the drift), no curve
// offset, threshold 31 on the stick slots 16..23 (12 % of 256), so the move vector follows the stick.
void StickChain() {
    static int applied = -1;
    const int want = pon_responsive_movement ? 1 : 0;
    if (want) {
        WF(0x2D898C, 0.12f);
        kernel::W32(0x2D89B0, 0);
        for (uint32_t s = 16; s < 24; s++) kernel::W32(0x2EB738 + s * 4, 31);
    } else if (applied != 0) {  // back to the original values once
        WF(0x2D898C, 0.48f);
        kernel::W32(0x2D89B0, 100);
        for (uint32_t s = 16; s < 24; s++) kernel::W32(0x2EB738 + s * 4, 76);
    }
    if (want != applied) LOGI("movement: responsive stick %s", want ? "on" : "off");
    applied = want;
}

// Button layout through the game's own controller schemes (6 entries at [0x2FBE0C]; the options' scheme n is entry n + 3,
// the default is entry 3, 16 slot numbers each, the current one at
// [0x2FBE10], picked in the game's options; ControllerSettingsV2.bin). Every action and every button prompt reads its slot
// there, so changing the scheme moves the action AND its on-screen button icon.
// Default scheme (entry 3): R3 R3 Y B X A LT RT Black Dup A B Ddown. What the entries are (input builder 0x8228F and the
// game's CONTROLS page "FIRE / THROW", "FOCUS", "CENTER CAMERA", "TARGET LOCK", "SWAP / HOLSTER WEAPON"):
//   entry 0 R3: target lock (draws the guns, command flag 0x800000; TESTED, the tutorial tip says "Click R3 to draw
//   firearms and lock onto targets"); entry 6 LT: Focus (TESTED by agent/movement: LT drains [player+0x3D0]; needs the
//   Focus ability, 0x47D78(0x1B), so a --warp level without it ignores it); entry 7 RT: Fire / Throw (TESTED 2026-12-22:
//   RT with the pistol drawn took the HUD ammo 15 -> 14 -> 13 -> 12, flags 0x1040000; the Gunrunners tip "Fire: [RT]");
//   entry 8 Black: ACTION / LINK UP (flag 0x1000; see below). The game has no block button: agent/movement took
//   entry 8 as Shoot and RT as Block, which moved Fire onto L2 in the Modern layout (the tip read "Fire: [LT]").
// Modern (LOCAL (PON), 2026-12-26, the user: "L1 to be focus, L2 can be take cover and other things"): Focus -> L1 / LB
// (slot 11), Fire stays on R2 / RT (13), Action -> L2 / LT (10). Action is entry 8 (Black, R1 in the original layout): the
// game's "ACTION / LINK UP" (text code 09: "Press <09> to Link-Up with wall" / "activate objects" / "start a lift"),
// command flag 0x1000. TESTED on level 4:0: R1 puts Neo's back to the cabinet, circle / B does not (B = entry 3 is
// "SPECIAL ATTACK", code 11, and is left alone). So that R1 / RB still does the action too, Black is also written into
// the left trigger (sub_00155BB1 below) when no other in-game entry of the current scheme sits on Black.
// The scheme is changed entry by entry (not as a slot permutation): entries 10 / 11 (menu A / B) stay.
// Slots: 6 Y, 7 B, 8 A, 9 X, 10 LT, 11 White (LB), 12 L3, 13 RT, 14 Black (RB), 15 R3, 2 / 4 d-pad up / down, 24 none.
constexpr int kLockEntry = 0, kFocusEntry = 6, kFireEntry = 7, kActionEntry = 8;
constexpr uint32_t kSlotL2 = 10, kSlotL1 = 11, kSlotR2 = 13, kSlotR1 = 14, kSlotR3 = 15;
constexpr uint32_t kActionThreshold = 32;  // of 255: a finger resting on L2 does not throw Neo into cover (the game's: 0)
uint32_t g_orig[16][16];
uint32_t g_new[16][16];
uint32_t g_count = 0;
int g_cur = -1;          // the current scheme's table index
bool g_mirror_r1 = false;  // Black also acts as the left trigger (= Action) under the current scheme

// o: a scheme's 16 slot numbers, n: the Modern version; unchanged if the scheme is unusual
void ModernMap(const uint32_t (&o)[16], uint32_t (&n)[16]) {
    std::memcpy(n, o, sizeof n);
    static const struct { int entry; uint32_t slot; } kWant[3] = {{kFocusEntry, kSlotL1}, {kFireEntry, kSlotR2},
                                                                   {kActionEntry, kSlotL2}};
    for (const auto& w : kWant)
        if (o[w.entry] >= 24) return;
    for (const auto& w : kWant) n[w.entry] = w.slot;
    // another in-game entry (0..5) that sat on one of those buttons takes a button one of the three left. Target lock
    // goes to R3 (where the default scheme has it).
    for (int e = 0; e < 6; e++) {
        bool taken = false;
        for (const auto& w : kWant) taken |= o[e] == w.slot;
        if (!taken) continue;
        if (e == kLockEntry) { n[e] = kSlotR3; continue; }
        for (const auto& w : kWant) {
            const uint32_t s = o[w.entry];
            bool used = false;
            for (int k = 0; k < 9; k++) used |= k != e && n[k] == s;
            if (!used) { n[e] = s; break; }
        }
    }
}

void PadLayout() {
    const uint32_t base = kernel::R32(0x2FBE0C), count = std::min<uint32_t>(kernel::R32(0x2FBE18), 16);
    if (!base || !count) return;
    if (!g_count) {
        g_count = count;
        for (uint32_t s = 0; s < count; s++)
            for (uint32_t i = 0; i < 16; i++) g_orig[s][i] = kernel::R32(base + s * 0x40 + i * 4);
    }
    const uint32_t cur = kernel::R32(0x2FBE10);
    g_cur = -1;
    g_mirror_r1 = false;
    for (uint32_t s = 0; s < g_count; s++) {
        if (pon_pad_layout == 1) ModernMap(g_orig[s], g_new[s]);
        else std::memcpy(g_new[s], g_orig[s], sizeof g_new[s]);
        for (uint32_t i = 0; i < 16; i++)
            if (kernel::R32(base + s * 0x40 + i * 4) != g_new[s][i]) kernel::W32(base + s * 0x40 + i * 4, g_new[s][i]);
        if (cur == base + s * 0x40) g_cur = int(s);
    }
    if (g_cur >= 0 && pon_pad_layout == 1 && g_new[g_cur][kActionEntry] == kSlotL2) {
        g_mirror_r1 = true;
        for (int e = 0; e < 9; e++) g_mirror_r1 &= g_new[g_cur][e] != kSlotR1;
    }
    const uint32_t thr = 0x2EB738 + kSlotL2 * 4, want = pon_pad_layout == 1 ? kActionThreshold : 0;
    if (kernel::R32(thr) != want) kernel::W32(thr, want);
    static int logged = -1;
    if (g_cur >= 0 && logged != int(pon_pad_layout) * 100 + g_cur) {
        logged = int(pon_pad_layout) * 100 + g_cur;
        LOGI("movement: button layout %s (scheme %d: focus slot %u, fire slot %u, action slot %u, R1 also action %d)",
             pon_pad_layout ? "Modern" : "Original", g_cur - 3, g_new[g_cur][kFocusEntry], g_new[g_cur][kFireEntry],
             g_new[g_cur][kActionEntry], int(g_mirror_r1));
    }
}

// PON_MOVE_TEST="t:deg:mag:secs,...": the left stick at an angle (0 = up, 90 = right) and magnitude (0..1) for that
// long, written into the pad state before the game reads it (self-test of partial and diagonal pushes).
void StickTest(uint32_t state) {
    static const char* spec = std::getenv("PON_MOVE_TEST");
    if (!spec || !state) return;
    static const auto t0 = std::chrono::steady_clock::now();
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    for (const char* q = spec; q && *q; q = std::strchr(q, ',') ? std::strchr(q, ',') + 1 : nullptr) {
        double at = 0, deg = 0, mag = 0, secs = 0;
        if (std::sscanf(q, "%lf:%lf:%lf:%lf", &at, &deg, &mag, &secs) < 4 || now < at || now >= at + secs) continue;
        const double r = deg * 3.14159265358979 / 180.0;
        const int x = int(std::sin(r) * mag * 32767.0), y = int(std::cos(r) * mag * 32767.0);
        const uint32_t w = kernel::R32(state + 0xC);  // +0xE lx, +0x10 ly (words)
        kernel::W32(state + 0xC, (w & 0xFFFF) | (uint32_t(uint16_t(int16_t(x))) << 16));
        const uint32_t w2 = kernel::R32(state + 0x10);
        kernel::W32(state + 0x10, (w2 & 0xFFFF0000u) | uint16_t(int16_t(y)));
        return;
    }
}
}  // namespace

// keyboard.cpp: the console button a key should press under the current layout (analog index 0..7 = A B X Y black
// white LT RT), so a key keeps its action when the layout moves that action to another button
int PonLayoutAnalog(int analog) {
    static const uint8_t kSlotOf[8] = {8, 7, 9, 6, 14, 11, 10, 13};
    if (analog < 0 || analog > 7 || pon_pad_layout != 1 || g_cur < 0) return analog;
    for (int e = 0; e < 9; e++) {
        if (g_orig[g_cur][e] != kSlotOf[analog]) continue;
        for (int i = 0; i < 8; i++)
            if (kSlotOf[i] == g_new[g_cur][e]) return i;
        break;
    }
    return analog;
}

// LOCAL (PON): turn speed (settings key turn_speed: 0 Normal x1, 1 Fast x2, 2 Very fast x4; PON_TURNBOOST=<factor> for tests).
// When the stick asks for a new direction the game eases Neo's heading (the rows +0x40 / +0x50 / +0x60 of the player) to
// the heading the input command holds (0x2EED68 +0x20, degrees, set on the first frame of the push; TESTED: the heading a
// turn ends on equals it). Each frame the turn the game made since our last look is multiplied by the factor, clamped so
// the heading never passes that target (the first version had no clamp: a x4 overshoot made the game turn back, and the
// heading swung +-100 degrees for half a second). The game keeps the heading in two more copies of the matrix, +0x540 and
// +0x580, and rebuilds +0x40 from them on each logic tick (TESTED 2026-12-22: turning +0x40 alone was undone the next tick,
// a one-frame flicker with no faster turn), so all three are turned.
// Only plain on-foot movement under player control is boosted (g_turn_why):
//   no cutscene (letterbox / film in the last 0.5 s), the input command built this frame (it is zeroed when the player has
//   no control), the left stick held, no target lock / guns drawn (flag 0x800000), no fire / focus / attack flags, and the
//   player's state words [pl+0x178]+0x5D0..0x5D8 inside what plain walking and running shows (a fight sets s1 0x8004, guns
//   s1 0x80000 / s2 0x40000, a lock s2 0x20000; wall runs and other moves are left alone by this whitelist, NOT seen in a test).
uint32_t pon_turn_speed = 1;  // settings key turn_speed
namespace { float RFm(uint32_t a); bool Ok(uint32_t a); }
uint32_t g_turn_why = 0;  // last frame: 1 boosted, 2+ the gate that stopped it (movelog head[7] high half)
float YawDeg(uint32_t pl) { return std::atan2(RFm(pl + 0x48), RFm(pl + 0x40)) * 57.29578f; }
float Wrap180(float d) {
    while (d > 180.0f) d -= 360.0f;
    while (d < -180.0f) d += 360.0f;
    return d;
}
float TurnFactor() {
    static const char* env = std::getenv("PON_TURNBOOST");
    if (env) return float(std::atof(env));
    static const float kFactor[3] = {1.0f, 2.0f, 4.0f};
    return kFactor[std::min(pon_turn_speed, 2u)];
}
uint32_t TurnGate(uint32_t pl) {
    if (app::CutsceneFreshMs() < 500) return 2;
    bool stick = false;
    for (uint32_t sl = 16; sl < 20; sl++) stick |= int32_t(kernel::R32(0x2EB870 + 0x7C + sl * 4)) > 0;
    if (!stick) return 3;
    const uint32_t cmd = kernel::R32(0x2EED68);
    if (!cmd) return 4;                      // no input command this frame: not under player control
    if (cmd & ~0x0400A1FFu) return 5;        // lock / fire / focus / attack / jump ... (walking shows 0x41 0x51 0x92 0x182 ..., 0x2000 after a holster)
    const uint32_t st = kernel::R32(pl + 0x178);
    if (!Ok(st)) return 6;
    const uint32_t s0 = kernel::R32(st + 0x5D0), s1 = kernel::R32(st + 0x5D4), s2 = kernel::R32(st + 0x5D8);
    // walking seen (TESTED): 6:0 s0 0 / s1 0x800001 / s2 0x04010000; 7:0 Lobby s0 0x08008041 / s1 0x810001 / s2 0x06010000.
    // Not walking: a fight s1 0x8004; guns drawn s1 0x880001 or 0x8008A, s2 0x04050000
    if (s0 & ~0x0C00A1FFu) return 7;
    if ((s1 & ~0x00810000u) != 1) return 8;
    if ((s2 & ~0x02008000u) != 0x04010000u) return 9;
    return 0;
}
void TurnBoost() {
    static float prev = 0;
    static uint32_t prev_pl = 0;
    const uint32_t gs = kernel::R32(0x2EEC54), pl = gs ? kernel::R32(gs + 0x144) : 0;
    if (!Ok(pl)) { prev_pl = 0; g_turn_why = 10; return; }
    const float k = TurnFactor();
    const float yaw = YawDeg(pl);
    float now = yaw;
    g_turn_why = k <= 1.0f ? 11 : prev_pl != pl ? 12 : TurnGate(pl);
    if (!g_turn_why) {
        const float d = Wrap180(yaw - prev);                         // the game's turn since our last look
        const float rem = Wrap180(RFm(0x2EED68 + 0x20) - yaw);       // left to the target
        if (std::fabs(d) > 0.3f && std::fabs(d) < 45.0f && d * rem > 0.0f) {  // a smooth step toward the target
            float e = d * (k - 1.0f);
            if (std::fabs(e) > std::fabs(rem)) e = rem;              // never past the target
            const float r = e / 57.29578f, c = std::cos(r), sn = std::sin(r);
            for (uint32_t m : {0x40u, 0x540u, 0x580u})  // the drawn matrix and the two the game turns from each tick
                for (uint32_t row = m; row <= m + 0x20; row += 0x10) {
                    const float x = RFm(pl + row), z = RFm(pl + row + 8);
                    WF(pl + row, x * c - z * sn);
                    WF(pl + row + 8, x * sn + z * c);
                }
            now = YawDeg(pl);
            g_turn_why = 1;
        } else {
            g_turn_why = 13;  // no turn this frame (or away from the target)
        }
    }
    static const bool log = std::getenv("PON_TURNLOG") != nullptr;
    if (log) {
        static uint32_t n[16] = {}, frames = 0;
        n[std::min(g_turn_why, 15u)]++;
        if (++frames % 600 == 0) {
            LOGI("turnboost: x%.1f last 600 frames: boosted %u, cutscene %u, no stick %u, no command %u, command flags %u, state %u/%u/%u/%u, "
                 "no turn %u", k, n[1], n[2], n[3], n[4], n[5], n[6], n[7], n[8], n[9], n[13]);
            std::memset(n, 0, sizeof n);
        }
    }
    prev = now;
    prev_pl = pl;
}

// per-frame pad update of the game: XInputGetState for every port, dead zone, slots, actions
X86_EXTERN_FUNC(__imp__sub_00155E8F);
X86_FUNC(sub_00155E8F) {
    StickChain();
    PadLayout();
    __imp__sub_00155E8F(ctx, base);
    static const bool god = std::getenv("PON_GOD") != nullptr;  // self-test only: Neo's health stays full
    if (god) {
        const uint32_t gs = kernel::R32(0x2EEC54), pl = gs ? kernel::R32(gs + 0x144) : 0;
        if ((pl >= 0x10000 && pl < 0x04000000) || (pl >= 0x80000000u && pl < mem::PhysicalEnd())) kernel::W32(pl + 0x3C0, kernel::R32(pl + 0x3C4));
    }
    // LOCAL (PON): self-test only: PON_TEST_FOCUS gives the Focus ability (ability 0x1B, bit 27 of [[0x2CF220]+0x98], the
    // test 0x47D78 the input builder makes before it reads the Focus button), which a level warp does not give
    static const bool focus = std::getenv("PON_TEST_FOCUS") != nullptr;
    if (focus) {
        const uint32_t ab = kernel::R32(0x2CF220);
        if (Ok(ab)) kernel::W32(ab + 0x98, kernel::R32(ab + 0x98) | 0x08000000u);
    }
    TurnBoost();
    Record();
}

// the game's stick dead zone on a pad state (cdecl, XINPUT_STATE*): the self-test stick goes in first
X86_EXTERN_FUNC(__imp__sub_00155BB1);
X86_FUNC(sub_00155BB1) {
    const uint32_t state = kernel::R32(ctx.esp + 4);
    StickTest(state);
    // Modern: R1 / RB is a second Action button (XINPUT analog: Black at +0xA, left trigger at +0xC)
    if (g_mirror_r1 && state) {
        const uint32_t b = (kernel::R32(state + 8) >> 16) & 0xFF, t = kernel::R32(state + 0xC);
        if (b > (t & 0xFF)) kernel::W32(state + 0xC, (t & 0xFFFFFF00u) | b);
    }
    __imp__sub_00155BB1(ctx, base);
}

// ---- turn / start gate research (PON_ACTLOG=1) ----------------------------------------------------------------------
// Actor action starts (thiscall, 4 args, ret 0x10): 0x8000B and 0x8016C. The current action is [actor+0x6D4], its frame
// float at +0x54, its length (frames) word at [[+0x60]+8]; a start that is not forced is refused while frame < length + 2.
namespace {
float RFm(uint32_t a) { uint32_t v = kernel::R32(a); float f; std::memcpy(&f, &v, 4); return f; }
// a guest pointer that can be read (64 MB of RAM, also seen through its 0x80000000 mirror)
bool Ok(uint32_t a) { return (a >= 0x10000 && a < 0x04000000) || (a >= 0x80000000u && a < mem::PhysicalEnd()); }
uint32_t Player() { const uint32_t gs = kernel::R32(0x2EEC54); return gs ? kernel::R32(gs + 0x144) : 0; }
void ActLog(const char* fn, uint32_t self, uint32_t esp, uint32_t result, uint32_t cur_before) {
    static const bool on = std::getenv("PON_ACTLOG") != nullptr;
    static const bool all = on && std::getenv("PON_ACTLOG")[0] == '2';  // 2: every actor (find which one Neo is), first 300 lines
    static int n = 0;
    if (!on || !Ok(self) || (self != Player() && !(all && n < 300))) return;
    if (self != Player()) n++;
    static const auto t0 = std::chrono::steady_clock::now();
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (!Ok(cur_before)) cur_before = 0;
    uint32_t def = cur_before ? kernel::R32(cur_before + 0x60) : 0;
    if (!Ok(def)) def = 0;
    LOGI("actlog: t %.3f %s id %d args %X %X %X -> %u | cur %08X frame %.1f len %d w0 %X w1 %X | now %08X | slots %d %d %d %d",
         t, fn, int(kernel::R32(esp + 4)), kernel::R32(esp + 8), kernel::R32(esp + 12), kernel::R32(esp + 16), result & 0xFF,
         cur_before, cur_before ? RFm(cur_before + 0x54) : 0.f, def ? int(int16_t(kernel::R32(def + 8))) : -1,
         cur_before ? kernel::R32(cur_before) : 0, cur_before ? kernel::R32(cur_before + 4) : 0, Ok(self) ? kernel::R32(self + 0x6D4) : 0,
         int(kernel::R32(0x2EB870 + 0x7C + 16 * 4)), int(kernel::R32(0x2EB870 + 0x7C + 17 * 4)),
         int(kernel::R32(0x2EB870 + 0x7C + 18 * 4)), int(kernel::R32(0x2EB870 + 0x7C + 19 * 4)));
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_0008000B);
X86_FUNC(sub_0008000B) {
    const uint32_t self = ctx.ecx, esp = ctx.esp, cur = self ? kernel::R32(self + 0x6D4) : 0;
    __imp__sub_0008000B(ctx, base);
    ActLog("A", self, esp, ctx.eax, cur);
}

X86_EXTERN_FUNC(__imp__sub_0008016C);
X86_FUNC(sub_0008016C) {
    const uint32_t self = ctx.ecx, esp = ctx.esp, cur = self ? kernel::R32(self + 0x6D4) : 0;
    __imp__sub_0008016C(ctx, base);
    ActLog("B", self, esp, ctx.eax, cur);
}

// LOCAL (PON): co-op camera 2 collision and "respawn beside the partner" (agent/p2cam, research/log_p2cam.md).
//
// Found in default.xbe (USA):
// - Ray / sweep query 0x47263(from*, to*, float radius, a4, a5, a6, query obj, mask, flags, 0, 0, 0, 0) (cdecl, 13 args):
//   returns the query object; [r+0xBC] & 1 = hit, r+0x64 = hit point, r+0xCC = hit fraction. Query object 0 = the shared one
//   0x2F2F38 (0x46F44). Callers: actor line of sight 0x85879 (Rim HasLOSToTarget: mask 0xF001, flags 0x20001000), the camera
//   code 0x4D4EE.. / 0x4DB6F / 0x4E308 (mask 0xF000, flags 0x401000, own query objects): that is the camera's collision.
// - Teleport (Rim "RIM Teleport", 0x118EA9(actor, marker)): for a character (+0x498 != 0) body reset 0x70A4C (ecx = body),
//   set position 0xAC5DF(actor, &pos, 1, 1, 1) (moves the body: shifts every body / physics position by the delta), body sync
//   0x6FA41 (ecx = body), body +0x6AC = [0x27EAE4], then actor +0xCC copied to +0x108 / +0xD8 / +0xF0 (+0xF4 raised by body
//   +0x2E8 + [0x27ED08], +0xFC), body velocity +0x208 = 0, actor sector +0x1A0 = the marker's, and for THE player the camera
//   reset 0x5544B. Writing actor +0x70/+0x78 alone does not move a body (seen in run n2).
#include "xdk/hle.h"
#include "kernel/memory.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "app/app.h"
#include "app/coop_settings.h"
#include "coop.h"
#include "core/log.h"
#include "gpu/backend.h"

namespace pon_net { bool Active(); }  // netplay.cpp
int PonFaction(uint32_t actor);  // coop.cpp: the game's side of a character
void PonSetFaction(X86Context& ctx, uint32_t actor, uint32_t faction);

namespace {
constexpr uint32_t kGs = 0x2EEC54;
bool Ok(uint32_t a) { return (a >= 0x10000 && a < 0x04000000) || (a >= 0x80000000u && a < mem::PhysicalEnd()); }
float RF(uint32_t a) { uint32_t v = kernel::R32(a); float f; std::memcpy(&f, &v, 4); return f; }
void WF(uint32_t a, float f) { uint32_t v; std::memcpy(&v, &f, 4); kernel::W32(a, v); }
uint32_t FB(float f) { uint32_t v; std::memcpy(&v, &f, 4); return v; }
bool Log() { static const bool on = std::getenv("PON_P2LOG") != nullptr; return on; }
double Now() {
    static const auto t0 = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

struct Hit { bool hit = false; float x = 0, y = 0, z = 0, frac = 1; };

// one ray through the game's own query (the camera's mask): from -> to
Hit Ray(X86Context& ctx, const float* from, const float* to, uint32_t mask = 0xF000, uint32_t flags = 0x401000) {
    Hit h;
    const uint32_t esp0 = ctx.esp;
    const uint32_t buf = (esp0 - 0x400) & ~0xFu;
    for (int i = 0; i < 3; i++) WF(buf + 4 * i, from[i]), WF(buf + 0x10 + 4 * i, to[i]);
    ctx.esp = buf - 0x40;
    const uint32_t r = kernel::CallGuest(ctx, 0x47263, {buf, buf + 0x10, FB(0.0f), 0, 0, 0, 0, mask, flags, 0, 0, 0, 0});
    ctx.esp = esp0;
    if (Ok(r) && (kernel::R32(r + 0xBC) & 1)) {
        h.hit = true;
        h.x = RF(r + 0x64), h.y = RF(r + 0x68), h.z = RF(r + 0x6C), h.frac = RF(r + 0xCC);
    }
    return h;
}

// camera 2: the eye split.cpp wants (no collision) and the head it looks from, the allowed head -> eye distance (smoothed)
float g_want[3] = {0, 0, 0};
bool g_want_ok = false;
float g_head[3] = {0, 0, 0};
float g_allow = -1;   // < 0: no limit
float g_full = 0;     // head -> wanted eye distance (no collision)
// LOCAL (PON): swing: when the space behind her is too short (a wall right behind her, run cpB 001026 / cb1 003030: the camera
// ended on top of her head), the boom turns about the vertical through the pivot toward free space, smoothed (radians)
float g_swing = 0, g_swing_to = 0;
int g_fresh = 0;  // ticks after a teleport: the boom takes the measured length at once (no easing from the old place)
void RotY(float& x, float& z, float a) { const float c = std::cos(a), s = std::sin(a), nx = x * c - z * s; z = x * s + z * c, x = nx; }
float g_aim[3] = {0, 0, 0};  // where a pulled-in camera 2 looks: her upper body
bool g_head_ok = false;
bool g_last_hit = false;
uint32_t g_ticks = 0;
// after a teleport: log where the moved actor really is for 2 s (does the body stay, or snap back to where it died?)
uint32_t g_watch = 0, g_watch_left = 0;
float g_watch_to[3] = {0, 0, 0};

void HeadOf(uint32_t a, float* h) {
    const uint32_t body = kernel::R32(a + 0x178);
    if (Ok(body) && RF(body + 0x764) > RF(a + 0x74) + 1.0f) {  // the head point the line of sight 0x85879 uses
        h[0] = RF(body + 0x760), h[1] = RF(body + 0x764), h[2] = RF(body + 0x768);
    } else {
        h[0] = RF(a + 0x70), h[1] = RF(a + 0x74) + 150.0f, h[2] = RF(a + 0x78);
    }
}
}  // namespace

namespace p2cam {

// split.cpp FakeCamera: camera 2's eye as computed (Neo's camera moved to player 2), before collision
void Desired(float x, float y, float z) { g_want[0] = x, g_want[1] = y, g_want[2] = z; g_want_ok = true; }

// split.cpp FakeCamera: the eye after collision (pulled toward player 2's head). False = unchanged.
bool Adjust(float& x, float& y, float& z) {
    static const bool off = std::getenv("PON_P2CAM_OFF") != nullptr;
    if (off || !g_head_ok || g_allow < 0 || !coop::Active()) return false;
    float dx = x - g_head[0], dy = y - g_head[1], dz = z - g_head[2];
    if (std::fabs(g_swing) > 1e-3f) RotY(dx, dz, g_swing);
    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (d < 1e-3f) return false;
    if (d <= g_allow && std::fabs(g_swing) <= 1e-3f) return false;
    const float k = std::min(1.0f, g_allow / d);
    x = g_head[0] + dx * k, y = g_head[1] + dy * k, z = g_head[2] + dz * k;
    return true;
}

// split.cpp FakeCamera, after the move: when camera 2 is pulled in, turn it toward her upper body (weight grows with the pull-in)
// so a tight camera (a wall right behind her, run cpB 001026) still shows her. Rotation only, the eye stays. p1v / p1 eye = player
// 1's view matrix and eye, used for the matrix's sign conventions (player 1's camera looks toward Neo).
using V3 = float[3];
void Cross(const float* a, const float* b, float* o) { o[0] = a[1] * b[2] - a[2] * b[1], o[1] = a[2] * b[0] - a[0] * b[2], o[2] = a[0] * b[1] - a[1] * b[0]; }
float Dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
bool Norm(float* a) { const float l = std::sqrt(Dot(a, a)); if (l < 1e-5f) return false; a[0] /= l, a[1] /= l, a[2] /= l; return true; }
void Aim(const float (*p1v)[4], float p1x, float p1y, float p1z, float (*out)[4], float x, float y, float z) {
    static const bool off = std::getenv("PON_P2CAM_OFF") != nullptr || std::getenv("PON_P2CAM_NOAIM") != nullptr;
    if (off || !g_head_ok || g_allow < 0 || g_full < 1 || !coop::Active()) return;
    const float pull = 1.0f - std::min(1.0f, g_allow / g_full);
    float a = std::max(0.0f, std::min(1.0f, (pull - 0.1f) / 0.5f));  // none until 10 % pulled in, full at 60 %
    a = std::max(a, std::min(1.0f, std::fabs(g_swing) / 0.8f));          // a swung boom looks at her too
    if (a <= 0) return;
    const uint32_t neo = coop::PlayerEntity(0);
    if (!Ok(neo)) return;
    // sign of the forward column: player 1's camera looks toward Neo
    V3 c0 = {p1v[0][0], p1v[1][0], p1v[2][0]}, c1 = {p1v[0][1], p1v[1][1], p1v[2][1]}, c2 = {p1v[0][2], p1v[1][2], p1v[2][2]};
    V3 tn = {RF(neo + 0x70) - p1x, RF(neo + 0x74) + 100.0f - p1y, RF(neo + 0x78) - p1z};
    const float fs = Dot(c2, tn) >= 0 ? 1.0f : -1.0f;
    const V3 up = {0, 1, 0};
    V3 f0 = {fs * c2[0], fs * c2[1], fs * c2[2]}, t;
    Cross(up, f0, t);
    const float s0 = Dot(c0, t) >= 0 ? 1.0f : -1.0f;
    Cross(f0, c0, t);
    const float s1 = Dot(c1, t) >= 0 ? 1.0f : -1.0f;
    // this camera's forward (same sign) and the direction to her
    V3 f = {fs * out[0][2], fs * out[1][2], fs * out[2][2]};
    V3 d = {g_aim[0] - x, g_aim[1] - y, g_aim[2] - z};
    if (!Norm(f) || !Norm(d)) return;
    V3 nf = {f[0] + (d[0] - f[0]) * a, f[1] + (d[1] - f[1]) * a, f[2] + (d[2] - f[2]) * a};
    if (!Norm(nf)) return;
    if (nf[1] < -0.92f || nf[1] > 0.92f) {  // never straight down / up (the right vector needs a horizontal part)
        const float h = std::sqrt(std::max(1e-6f, nf[0] * nf[0] + nf[2] * nf[2])), k = std::sqrt(1 - 0.92f * 0.92f) / h;
        nf[0] *= k, nf[2] *= k, nf[1] = nf[1] < 0 ? -0.92f : 0.92f;
    }
    V3 r, u;
    Cross(up, nf, r);
    if (!Norm(r)) return;
    r[0] *= s0, r[1] *= s0, r[2] *= s0;
    Cross(nf, r, u);
    Norm(u);
    u[0] *= s1, u[1] *= s1, u[2] *= s1;
    for (int i = 0; i < 3; i++) out[i][0] = r[i], out[i][1] = u[i], out[i][2] = fs * nf[i], out[i][3] = 0;
    const V3 e = {x, y, z};
    for (int c = 0; c < 3; c++) { const V3 col = {out[0][c], out[1][c], out[2][c]}; out[3][c] = -Dot(e, col); }
    out[3][3] = 1;
    static uint32_t n = 0;
    if (Log() && n++ % 120 == 0) LOGI("p2cam: aim weight %.2f (allow %.1f of %.1f) forward %.2f %.2f %.2f -> %.2f %.2f %.2f (signs %.0f %.0f %.0f)", a, g_allow, g_full, f[0], f[1], f[2], nf[0], nf[1], nf[2], fs, s0, s1);
}

void RespawnBeside(X86Context& ctx, uint32_t who, uint32_t partner, const char* name);
void AreaTick(X86Context& ctx);  // area.cpp
void ResetArea();
void ResetShare();
int ScriptToucher();  // area.cpp: the player a script trigger was true for in this tick or the last, else -1
bool OnFloor(uint32_t a) { return kernel::R32(a + 0x88) & 0x200; }

// LOCAL (PON): a hit that would kill a co-op player while the partner lives. Restoring health AFTER the game saw 0 is too late
// (run rs4: a real enemy kill: health went back to 0 every tick for 6.7 s, then "Mission failed"), so the killing hit
// (damage 0xB3F36, thiscall actor, float amount at [esp+4]) is cut to leave 1, and the next tick moves the player beside the
// partner with full health. PON_P2CAM_NODOWN=1: off.
//
// LOCAL (PON) agent/split60, the user's rule (24 Dec): a player who dies comes back for free after 30 SECONDS beside the living one
// (coop_respawn 30 / 10 / off; online always 30, so both PCs do the same). Counted in game ticks, never clock time. Until then the
// FALLEN player keeps 1 health the game never sees go to 0 (its own death fails the mission), takes no damage, has no input, is on the
// side everybody is friendly to (faction 8: enemies leave the body), and is hidden after 2 s; the half shows the living player's view
// with the seconds left. Both down at once: the game's own death of Neo (mission failed), no respawn.
bool g_down[2] = {false, false};
struct Fallen { uint32_t actor = 0; uint32_t age = 0, wait = 0; int faction = -1; };
Fallen g_fallen[2];
int g_both_age = 0;
bool g_both = false;  // both down: Neo dies the game's own way
bool IsFallen(int i) { return i >= 0 && i < 2 && g_fallen[i].actor; }
bool MissionLost() { return g_both; }
int FallenSeconds(int i) { return !IsFallen(i) || !g_fallen[i].wait ? -1 : int((g_fallen[i].wait - std::min(g_fallen[i].age, g_fallen[i].wait) + 29) / 30); }  // -1: no respawn
void ResetFallen() { g_fallen[0] = g_fallen[1] = {}; g_down[0] = g_down[1] = g_both = false; g_both_age = 0; ResetArea(); ResetShare(); }
uint32_t RespawnTicks() {  // 0 = never
    static const int test = [] { const char* v = std::getenv("PON_COOP_RESPAWN"); return v && *v ? std::atoi(v) : -1; }();
    if (test >= 0) return uint32_t(test) * 30;
    static const uint32_t secs[] = {30, 10, 0};
    return pon_net::Active() ? 900 : secs[std::min(app::coop::Get().respawn, 2u)] * 30;
}
// the game's own script fade of an actor (command ActorFade, 0x11DC68): frames left +0x138, now +0x13C, target +0x140 (0..128). The "not
// drawn" flag (+0x8C bit 0x100) only leaves out the solid pass: near a camera he stayed as a pale ghost (run rs1 20:46)
void Hide(uint32_t a, bool on, uint32_t age = 0) {
    // LOCAL (PON): the fade is only applied to an actor with +0x8C bit 0x400 (the script command sets it, 0x11DD7A): without it a fallen
    // player stayed standing, only the shine gone (run tr8 143759)
    if (on) kernel::W32(a + 0x8C, kernel::R32(a + 0x8C) | 0x400u);
    WF(a + 0x140, on ? 0.0f : 128.0f);
    if (!on || age >= 90) WF(a + 0x138, 0.0f), WF(a + 0x13C, on ? 0.0f : 128.0f);
    else if (age == 60) WF(a + 0x138, 20.0f);
    if (std::getenv("PON_HIDE_LOG") && age % 30 == 0) LOGI("p2cam: hide %08X on %d age %u: flags %08X fade %.0f -> %.0f, %.0f frames", a, int(on), age, kernel::R32(a + 0x8C), RF(a + 0x13C), RF(a + 0x140), RF(a + 0x138));
}
void Fall(X86Context& ctx, int i) {
    const uint32_t who = coop::PlayerEntity(i);
    if (!Ok(who) || IsFallen(i) || g_both) return;
    if (IsFallen(1 - i)) { g_both = true; LOGI("p2cam: %s falls while the other is down", i ? "P2" : "Neo"); return; }  // nobody left: the mission is lost
    g_fallen[i] = {who, 0, RespawnTicks(), PonFaction(who)};
    WF(who + 0x3C0, 1.0f);
    PonSetFaction(ctx, who, 8);
    LOGR("p2cam: FALLEN %s at %.1f %.1f %.1f: back in %u ticks beside the partner (0 = not)", i ? "P2" : "Neo", RF(who + 0x70), RF(who + 0x74), RF(who + 0x78), g_fallen[i].wait);
}
// the game's own death of THE player, mission failure included: its script command KILL 0x11B8AC (cdecl: the command, script id at +0x1C;
// body +0x5D4 |= 0x400000, health 0, AI and mission told). The damage 0xB3F36 alone only lowers the health (run fa1: Neo stood at 0, healed
// again, no failure). Nothing if he is dying already (+0x5D4 & 0x400200).
void KillNeo(X86Context& ctx, uint32_t neo) {
    const uint32_t body = kernel::R32(neo + 0x178);
    if (!Ok(body) || (kernel::R32(body + 0x5D4) & 0x400200)) return;
    LOGI("p2cam: BOTH down: the game's own end");
    const X86Context keep = ctx;
    const uint32_t cmd = ctx.esp - 0x100;
    for (uint32_t o = 0; o < 0x40; o += 4) kernel::W32(cmd + o, 0);
    kernel::W32(cmd + 0x1C, kernel::R32(neo + 0x494));
    ctx.esp = cmd - 0x20;
    kernel::CallGuest(ctx, 0x11B8AC, {cmd});
    ctx = keep;
}
// LOCAL (PON) agent/coopsweep: the train of 8:1: player 2 could end up on a floor under the carriages (the user's picture: standing on the
// tracks while Neo was on board). In that stretch only: more than 150 under Neo, who stands, for 4 s -> she is put beside him.
void TrainRescue(X86Context& ctx) {
    static uint32_t below = 0;
    const uint32_t gs = kernel::R32(kGs), neo = coop::PlayerEntity(0), p2 = coop::PlayerEntity(1);
    if (!Ok(gs) || !Ok(neo) || !Ok(p2) || IsFallen(0) || IsFallen(1) || kernel::R32(gs + 0x120) != 8 || kernel::R32(gs + 0x124) != 1) { below = 0; return; }
    const float x = RF(neo + 0x70), z = RF(neo + 0x78);
    const bool on_train = x > 3900.0f && x < 11500.0f && z > -2500.0f && z < -100.0f;
    const bool under = on_train && OnFloor(neo) && RF(neo + 0x74) - RF(p2 + 0x74) > 150.0f;
    below = under ? below + 1 : 0;
    if (below < 120) return;
    below = 0;
    LOGR("p2cam: TRAIN: P2 at %.0f %.0f %.0f is under Neo at %.0f %.0f %.0f: brought back", RF(p2 + 0x70), RF(p2 + 0x74), RF(p2 + 0x78), x, RF(neo + 0x74), z);
    RespawnBeside(ctx, p2, neo, "P2 (train)");
}
void FallenTick(X86Context& ctx) {
    if (g_both) {  // player 2 was the last one standing: Neo's own death through the game's damage, once
        const uint32_t neo = coop::PlayerEntity(0);
        if (IsFallen(0) && Ok(neo)) {
            Hide(neo, false);
            if (g_fallen[0].faction >= 0) PonSetFaction(ctx, neo, uint32_t(g_fallen[0].faction));
            g_fallen[0] = {};
            KillNeo(ctx, neo);
        } else if (Ok(neo) && ++g_both_age == 15) {  // Neo was the last one: the hit that felled him starts his death; if it did not, end it here
            KillNeo(ctx, neo);
        }
        return;
    }
    for (int i = 0; i < 2; i++) {
        Fallen& f = g_fallen[i];
        if (!f.actor) continue;
        const uint32_t who = coop::PlayerEntity(i), partner = coop::PlayerEntity(1 - i);
        if (who != f.actor || !Ok(partner)) { f = {}; continue; }  // another level, another actor
        f.age++;
        WF(who + 0x3C0, 1.0f);
        if (f.age >= 60) Hide(who, true, f.age);
        // LOCAL (PON) agent/split60: a body that fell out of the world does not fall on for 30 s: hidden, beside the partner (run ld1: at -80000)
        if (f.age == 90 && !OnFloor(who) && OnFloor(partner)) RespawnBeside(ctx, who, partner, i ? "P2 (body)" : "Neo (body)");
        if (!f.wait || f.age < f.wait) continue;
        if (!OnFloor(partner)) continue;  // never beside someone who is falling (run ld1: Neo came back in the void)
        const float mx = RF(who + 0x3C4);
        if (mx > 0) WF(who + 0x3C0, mx);
        Hide(who, false);
        if (f.faction >= 0) PonSetFaction(ctx, who, uint32_t(f.faction));
        f = {};
        RespawnBeside(ctx, who, partner, i ? "P2" : "Neo");
        LOGR("p2cam: BACK %s with %.0f health", i ? "P2" : "Neo", mx);
    }
}
// LOCAL (PON) agent/split60: PON_COOP_FIGHT_LOG=1 (test): once a second, whom the enemies fight: brain [+0x16C] +0x1B4 = the actor's present
// target (0x92CEC, 0x92D0A; chosen by 0x9C7CC, a draw weighted by closeness, among all actors hostile to him), and the damage each player got.
struct FightCount { uint32_t hits = 0; float damage = 0; uint32_t target_seconds = 0; };
FightCount g_fight[2];
bool FightLog() { static const bool on = std::getenv("PON_COOP_FIGHT_LOG") != nullptr; return on; }
void FightHit(int me, uint32_t self, float amount, uint32_t ret) {
    if (!FightLog()) return;
    g_fight[me].hits++, g_fight[me].damage += std::fabs(amount);
    const uint32_t brain = kernel::R32(self + 0x16C), by = Ok(brain) ? kernel::R32(brain + 0x1D8) : 0;
    LOG_FIRST(200, "fight: %s hit for %.1f (code %06X, last attacker %08X id %d faction %d)", me ? "P2" : "Neo", std::fabs(amount), ret, by,
              Ok(by) ? int(kernel::R32(by + 0x14C)) : 0, Ok(by) ? PonFaction(by) : -1);
}
// LOCAL (PON) agent/coopsweep test PON_FIGHT_NEAR=1|2|12: every 5 s the named player with no enemy within 200 is put beside the nearest one
void FightNear(X86Context& ctx) {
    static const char* want = std::getenv("PON_FIGHT_NEAR");
    static uint32_t n = 0;
    if (!want || !coop::PlayerEntity(1) || ++n % 150) return;
    const uint32_t gs = kernel::R32(kGs);
    if (!Ok(gs)) return;
    for (int i = 0; i < 2; i++) {
        const uint32_t who = coop::PlayerEntity(i);
        if (!Ok(who) || !std::strchr(want, '1' + i) || IsFallen(i)) continue;
        uint32_t best = 0;
        float bd = 1e9f;
        int guard = 0;
        for (uint32_t a = kernel::R32(gs + 0x14C); Ok(a) && guard < 512; a = kernel::R32(a + 0x80), guard++) {
            const int f = PonFaction(a);
            if (!(kernel::R32(a + 0x88) & 0x20000000) || (kernel::R32(a + 0x88) & 4) || RF(a + 0x3C0) <= 0 || f < 2 || f > 4) continue;
            const float d = std::hypot(RF(a + 0x70) - RF(who + 0x70), RF(a + 0x74) - RF(who + 0x74), RF(a + 0x78) - RF(who + 0x78));
            if (d < bd) bd = d, best = a;
        }
        if (!best || bd < 200.0f) continue;
        LOGI("fight: test: %s put beside enemy id %d (was %.0f away)", i ? "P2" : "Neo", int(kernel::R32(best + 0x14C)), bd);
        RespawnBeside(ctx, who, best, i ? "P2 (near)" : "Neo (near)");
    }
}
void FightTick() {
    static uint32_t n = 0;
    if (!FightLog() || ++n % 30) return;
    const uint32_t gs = kernel::R32(kGs), who[2] = {coop::PlayerEntity(0), coop::PlayerEntity(1)};
    if (!Ok(gs)) return;
    int enemies = 0, on[2] = {0, 0}, near_of[2] = {0, 0}, other = 0, none = 0, guard = 0;
    for (uint32_t a = kernel::R32(gs + 0x14C); Ok(a) && guard < 512; a = kernel::R32(a + 0x80), guard++) {
        if (a == who[0] || a == who[1] || !(kernel::R32(a + 0x88) & 0x20000000) || (kernel::R32(a + 0x88) & 4) || RF(a + 0x3C0) <= 0) continue;
        const int f = PonFaction(a);
        const uint32_t brain = kernel::R32(a + 0x16C);
        if (f < 2 || f > 4 || !Ok(brain)) continue;
        enemies++;
        const uint32_t t = kernel::R32(brain + 0x1B4);
        if (t == who[0]) on[0]++; else if (t && t == who[1]) on[1]++; else if (t) other++; else none++;
        if (Ok(who[0]) && Ok(who[1])) {
            const auto d = [&](uint32_t p) { return std::hypot(RF(a + 0x70) - RF(p + 0x70), RF(a + 0x74) - RF(p + 0x74), RF(a + 0x78) - RF(p + 0x78)); };
            near_of[d(who[1]) < d(who[0]) ? 1 : 0]++;
        }
    }
    for (int i = 0; i < 2; i++) g_fight[i].target_seconds += uint32_t(on[i]);
    LOGI("fight: enemies %d: on Neo %d, on P2 %d, on others %d, no target %d | nearer to Neo %d, to P2 %d | sum on Neo %u, on P2 %u | damage Neo %.0f in %u, P2 %.0f in %u",
         enemies, on[0], on[1], other, none, near_of[0], near_of[1], g_fight[0].target_seconds, g_fight[1].target_seconds, g_fight[0].damage, g_fight[0].hits,
         g_fight[1].damage, g_fight[1].hits);
}
// LOCAL (PON) agent/split60: the enemies are shared between the players. The game chooses a target once (0x9C7CC) and keeps it: run pf1c, one
// enemy 34 s on Neo with player 2 nearer. Twice a second, for enemies on one player: he turns to the other one when that one hit him
// last (brain +0x1D8), is much nearer, or has two fewer on him and is not much further, or he has been on
// the same one for 10 s with the other one about as near (a single enemy: 39 s on Neo, 0 on player 2 in run pf3c). At most one turn in 4 s each, only if the game itself
// says he may attack that player (0x8DB0C: distance, sight) and he is not told to keep his target (AI flags bit 10, as at 0x92D5B). The turn is the
// game's own: make him known (0x9C457), then set the target (0x87D92, which refuses in the middle of an attack). Counted in ticks only (online: the
// same on both PCs). PON_COOP_SHARE=0: off.
// The turn alone did not hold: a single agent was back on Neo about 1 s after each turn, so player 2 got two shots every 11 s (run ec1
// 150054). So he is held for 10 s with the set-target's own lock (AI object +8 bit 13, 0x87DF9: a choice without the force argument is
// refused); it comes off early when that player falls, or when this rule turns him again. PON_COOP_LOCK=0: no hold (as before).
struct Turned { uint32_t actor, tick, hit_by, since; int on; uint32_t locked; };  // tick = his last turn (0 = none), since = how long he is on this one
Turned g_turned[64];
uint32_t g_share_tick = 0;
void ResetShare() { for (auto& t : g_turned) t = {}; g_share_tick = 0; }  // a new level: the actors are others
void Unlock(Turned& t) {  // LOCAL (PON): take our hold off, if the actor and his AI object are still the ones we held
    if (!t.locked) return;
    const uint32_t brain = Ok(t.actor) ? kernel::R32(t.actor + 0x16C) : 0;
    if (Ok(brain) && kernel::R32(brain + 0x5C) == t.locked) kernel::W32(t.locked + 8, kernel::R32(t.locked + 8) & ~0x2000u);
    t.locked = 0;
}
void ShareEnemies(X86Context& ctx) {
    static const bool off = [] { const char* v = std::getenv("PON_COOP_SHARE"); return v && *v == '0'; }();
    if (off || !coop::Active() || ++g_share_tick % 15) return;
    for (auto& t : g_turned) if (t.locked && (g_share_tick - t.tick >= 300 || IsFallen(t.on))) Unlock(t);
    const uint32_t gs = kernel::R32(kGs), who[2] = {coop::PlayerEntity(0), coop::PlayerEntity(1)}, rules = kernel::R32(0x2EF594);
    if (!Ok(gs) || !Ok(who[0]) || !Ok(who[1]) || IsFallen(0) || IsFallen(1) || coop::CutsceneMode() || (Ok(rules) && kernel::R32(rules + 0xF4))) return;
    struct E { uint32_t actor, brain; int on; float d[2]; };
    E list[64];
    int n = 0, on[2] = {0, 0}, guard = 0;
    for (uint32_t a = kernel::R32(gs + 0x14C); Ok(a) && guard < 512 && n < 64; a = kernel::R32(a + 0x80), guard++) {
        if (a == who[0] || a == who[1] || !(kernel::R32(a + 0x88) & 0x20000000) || (kernel::R32(a + 0x88) & 4) || RF(a + 0x3C0) <= 0) continue;
        const uint32_t brain = kernel::R32(a + 0x16C);
        if (!Ok(brain) || !Ok(kernel::R32(brain + 0x5C))) continue;
        const uint32_t t = kernel::R32(brain + 0x1B4);
        if (t != who[0] && t != who[1]) continue;
        E& e = list[n++];
        e.actor = a, e.brain = brain, e.on = t == who[1];
        for (int i = 0; i < 2; i++) {
            const float x = RF(a + 0x70) - RF(who[i] + 0x70), y = RF(a + 0x74) - RF(who[i] + 0x74), z = RF(a + 0x78) - RF(who[i] + 0x78);
            e.d[i] = std::sqrt(x * x + y * y + z * z);
        }
        on[e.on]++;
    }
    for (int k = 0; k < n; k++) {
        const E& e = list[k];
        const int to = 1 - e.on;
        const uint32_t ai = kernel::R32(e.brain + 0x5C), last = kernel::R32(e.brain + 0x1D8);
        Turned* s = nullptr;
        for (auto& t : g_turned) if (t.actor == e.actor) { s = &t; break; }
        if (!s) for (auto& t : g_turned) if (!t.actor || !Ok(t.actor) || g_share_tick - t.since > 3000) { s = &t; *s = {e.actor, 0, 0, g_share_tick, e.on, 0}; break; }
        if (s && s->on != e.on) s->on = e.on, s->since = g_share_tick;  // the game itself turned him
        const bool fresh_hit = last == who[to] && (!s || s->hit_by != last);
        const char* why = fresh_hit ? "hit him last" : e.d[to] < 0.6f * e.d[e.on] ? "much nearer" : on[e.on] - on[to] >= 2 && e.d[to] < 1.5f * e.d[e.on] ? "fewer on that one"
                        : s && g_share_tick - s->since >= 300 && e.d[to] < 1.3f * e.d[e.on] ? "10 s on the same one" : nullptr;
        if (s && last != who[to]) s->hit_by = last;
        if (!why || (s && s->tick && g_share_tick - s->tick < 120)) continue;
        const bool keep_target = ((kernel::R32(ai + 0x8C) | kernel::R32(ai + 0x84)) >> 10) & 1;
        const uint32_t held = s ? s->locked : 0;
        if (s) Unlock(*s);
        const X86Context keep = ctx;
        const uint32_t buf = (ctx.esp - 0x200) & ~0xFu;
        ctx.esp = buf, ctx.ecx = e.brain;
        const bool may = !keep_target && (kernel::CallGuest(ctx, 0x8DB0C, {who[to]}) & 0xFF);
        if (may) {
            ctx.esp = buf, ctx.ecx = ai + 0xA0;
            kernel::CallGuest(ctx, 0x9C457, {kernel::R32(who[to] + 0x16C), kernel::R32(who[to] + 0xCC), kernel::R32(who[to] + 0xD0), kernel::R32(who[to] + 0xD4), 10u, 0u});
            ctx.esp = buf, ctx.ecx = e.brain;
            kernel::CallGuest(ctx, 0x87D92, {who[to], 0u});
        }
        ctx = keep;
        const bool done = kernel::R32(e.brain + 0x1B4) == who[to];
        LOG_FIRST(60, "fight: enemy id %d on %s -> %s (%s, %.0f / %.0f away): %s", int(kernel::R32(e.actor + 0x14C)), e.on ? "P2" : "Neo", to ? "P2" : "Neo", why, e.d[e.on], e.d[to],
                  done ? "turned" : keep_target ? "told to keep his target" : may ? "in an attack" : "may not (sight, distance)");
        if (!done) {
            if (held == ai) kernel::W32(ai + 8, kernel::R32(ai + 8) | 0x2000u), s->locked = ai;
            continue;
        }
        on[e.on]--, on[to]++;
        static const bool nolock = [] { const char* v = std::getenv("PON_COOP_LOCK"); return v && *v == '0'; }();
        if (s) {
            *s = {e.actor, g_share_tick, last, g_share_tick, to, 0};
            if (!nolock && !(kernel::R32(ai + 8) & 0x2000u)) kernel::W32(ai + 8, kernel::R32(ai + 8) | 0x2000u), s->locked = ai;
        }
    }
}
void BeforeDamage(X86Context& ctx) {
    static const bool off = std::getenv("PON_P2CAM_NODOWN") != nullptr;
    if (off || !coop::Active()) return;
    // LOCAL (PON) agent/split60: the script command "damage" (return 0x11D4A6) for Neo, because PLAYER 2 is in the trigger (a pit, a fire):
    // it hits her, not him (run ld1: she fell out of the world and Neo, standing at the start, got the 100000)
    if (kernel::R32(ctx.esp) == 0x11D4A6 && ctx.ecx == coop::RealP1() && ScriptToucher() == 1 && Ok(coop::PlayerEntity(1))) {
        LOGI("p2cam: script damage %.0f for Neo goes to P2, who is in the trigger", RF(ctx.esp + 4));
        ctx.ecx = coop::PlayerEntity(1);
    }
    const uint32_t self = ctx.ecx;
    const int me = self && self == coop::RealP1() ? 0 : self && self == coop::PlayerEntity(1) ? 1 : -1;
    if (me < 0) {  // LOCAL (PON) agent/coopsweep: an enemy was hurt: by whom (its last attacker, brain +0x1D8)
        if (FightLog() && Ok(self)) {
            const uint32_t brain = kernel::R32(self + 0x16C), by = Ok(brain) ? kernel::R32(brain + 0x1D8) : 0;
            const int k = by && by == coop::RealP1() ? 1 : by && by == coop::PlayerEntity(1) ? 2 : 0;
            if (k) LOG_FIRST(300, "fight: enemy id %d hit for %.1f by P%d (code %06X)", int(kernel::R32(self + 0x14C)), std::fabs(RF(ctx.esp + 4)), k, kernel::R32(ctx.esp));
        }
        return;
    }
    FightHit(me, self, RF(ctx.esp + 4), kernel::R32(ctx.esp));
    if (static const bool god2 = std::getenv("PON_GOD2") != nullptr; god2 && me == 1) WF(ctx.esp + 4, 0.0f);  // LOCAL (PON) agent/coopsweep test only
    if (IsFallen(me)) { WF(ctx.esp + 4, 0.0f); return; }  // LOCAL (PON) agent/split60: nothing hurts a fallen player
    const uint32_t other = me ? coop::RealP1() : coop::PlayerEntity(1);
    // LOCAL (PON) agent/split60: a shot of the other player (the damage event in 0xB65AB, return 0xB8FC6, does not name the shooter; the game
    // itself credits a kill to the victim's last attacker, AI object [+0x16C] +0x1D8, 0xB908E). NOT RUN: an old value there could also take
    // away damage nobody is named for, so every case is logged.
    if (const uint32_t brain = kernel::R32(self + 0x16C); kernel::R32(ctx.esp) == 0xB8FC6 && Ok(brain) && Ok(other) && kernel::R32(brain + 0x1D8) == other &&
        !std::getenv("PON_P2_FIGHT")) {
        LOG_FIRST(40, "p2cam: shot of %s on %s left out (%.1f)", me ? "Neo" : "P2", me ? "P2" : "Neo", RF(ctx.esp + 4));
        WF(ctx.esp + 4, 0.0f);
        return;
    }
    if (IsFallen(1 - me) || g_down[1 - me]) {  // the last one standing (g_down: the other was felled in this same tick): a killing hit ends it for both
        const float hp = RF(self + 0x3C0);
        if (hp > 0 && hp - std::fabs(RF(ctx.esp + 4)) <= 0) g_both = true;
        return;
    }
    if (!Ok(other) || RF(other + 0x3C0) <= 0) return;  // both down: the game's own death (mission fails)
    const float hp = RF(self + 0x3C0), amount = std::fabs(RF(ctx.esp + 4));
    if (hp <= 0 || hp - amount > 0) return;
    WF(ctx.esp + 4, std::max(0.0f, hp - 1.0f));
    if (!g_down[me]) LOGI("p2cam: DOWN %s: hit %.1f on health %.1f cut to leave 1", me ? "P2" : "Neo", amount, hp);
    g_down[me] = true;
}

// the script command KILL for Neo, straight after a player touched a script trigger (a pit): that player falls like by any killing hit while the
// other one lives. True: the command is not run. A KILL without a touched trigger (the story) stays the game's own.
bool ScriptKill(X86Context& ctx, uint32_t cmd) {
    const uint32_t neo = coop::RealP1(), p2 = coop::PlayerEntity(1);
    if (g_both || !coop::Active() || !Ok(neo) || !Ok(p2) || !Ok(cmd) || kernel::R32(cmd + 0x1C) != kernel::R32(neo + 0x494)) return false;
    const int who = ScriptToucher();
    if (who < 0) return false;
    if (IsFallen(who)) return true;
    if (IsFallen(1 - who) || g_down[1 - who]) { if (who == 0) return false; g_both = true; return true; }
    LOGI("p2cam: script KILL for Neo: %s is in the trigger and falls", who ? "P2" : "Neo");
    g_down[who] = true;
    return true;
}

// LOCAL (PON) overlay: online, the other player is gone and `gone` (player 2's actor) is about to be taken out: a fallen Neo gets
// up (nobody is left to come back beside), our enemy holds come off, and whoever was fighting her turns to Neo.
void PartnerLeft(X86Context& ctx, uint32_t neo, uint32_t gone) {
    for (auto& t : g_turned) Unlock(t);
    if (!Ok(neo) || !Ok(gone)) { ResetFallen(); return; }
    if (IsFallen(0)) {
        if (g_fallen[0].faction >= 0) PonSetFaction(ctx, neo, uint32_t(g_fallen[0].faction));
        Hide(neo, false);
        if (g_both) KillNeo(ctx, neo);  // both were down: the mission was lost already
        else {
            const float mx = RF(neo + 0x3C4);
            if (mx > 0) WF(neo + 0x3C0, mx);
            if (!OnFloor(neo) && OnFloor(gone)) RespawnBeside(ctx, neo, gone, "Neo (left)");
            LOGR("p2cam: Neo was down when the other player left: up again with %.0f health", mx);
        }
    } else if (g_both) KillNeo(ctx, neo);
    ResetFallen();
    g_watch_left = 0, g_head_ok = false, g_allow = -1;
    const uint32_t gs = kernel::R32(kGs);
    int turned = 0, guard = 0;
    for (uint32_t a = Ok(gs) ? kernel::R32(gs + 0x14C) : 0; Ok(a) && guard < 512; a = kernel::R32(a + 0x80), guard++) {
        const uint32_t brain = a == neo || a == gone ? 0 : kernel::R32(a + 0x16C), ai = Ok(brain) ? kernel::R32(brain + 0x5C) : 0;
        if (!Ok(ai) || kernel::R32(brain + 0x1B4) != gone) continue;
        const X86Context keep = ctx;
        const uint32_t buf = (ctx.esp - 0x200) & ~0xFu;
        ctx.esp = buf, ctx.ecx = brain;
        if (kernel::CallGuest(ctx, 0x8DB0C, {neo}) & 0xFF) {
            ctx.esp = buf, ctx.ecx = ai + 0xA0;
            kernel::CallGuest(ctx, 0x9C457, {kernel::R32(neo + 0x16C), kernel::R32(neo + 0xCC), kernel::R32(neo + 0xD0), kernel::R32(neo + 0xD4), 10u, 0u});
            ctx.esp = buf, ctx.ecx = brain;
            kernel::CallGuest(ctx, 0x87D92, {neo, 0u});
        }
        ctx = keep;
        turned += kernel::R32(brain + 0x1B4) == neo;
    }
    LOGR("p2cam: player 2 leaves: %d of the characters on her turned to Neo", turned);
}

// once per logic tick (coop.cpp Tick, game thread): ray from player 2's head to the wanted eye
void CamTick(X86Context& ctx) {
    const uint32_t p2 = coop::PlayerEntity(1);
    for (int i = 0; i < 2; i++) {  // LOCAL (PON): a player downed by a killing hit (BeforeDamage)
        if (!g_down[i]) continue;
        g_down[i] = false;
        Fall(ctx, i);  // LOCAL (PON) agent/split60: 30 s (was: back at once)
    }
    FallenTick(ctx);
    TrainRescue(ctx);
    ShareEnemies(ctx);
    FightNear(ctx);
    FightTick();
    AreaTick(ctx);  // LOCAL (PON) agent/split60: a new area: both together (area.cpp)
    if (g_watch_left && Ok(g_watch)) {
        if (g_watch_left-- % 10 == 0) {
            const uint32_t b = kernel::R32(g_watch + 0x178);
            LOGI("p2cam: after teleport %08X pos %.1f %.1f %.1f body %.1f %.1f %.1f (target %.1f %.1f %.1f) hp %.0f", g_watch, RF(g_watch + 0x70),
                 RF(g_watch + 0x74), RF(g_watch + 0x78), Ok(b) ? RF(b + 0x70) : 0.f, Ok(b) ? RF(b + 0x74) : 0.f, Ok(b) ? RF(b + 0x78) : 0.f,
                 g_watch_to[0], g_watch_to[1], g_watch_to[2], RF(g_watch + 0x3C0));
        }
    }
    {  // test aid: PON_P2CAM_SHOTS="6,12" renderer captures that many seconds after player 2 is first active (load times vary)
        static const char* shots = std::getenv("PON_P2CAM_SHOTS");
        static double t0 = -1;
        static size_t pos = 0;
        if (shots && coop::Active() && Ok(p2)) {
            if (t0 < 0) t0 = Now();
            if (pos < std::strlen(shots) && Now() - t0 >= std::atof(shots + pos)) {
                gpu::g_capture = true;
                LOGI("p2cam: SHOT at %.1f s after player 2 (P2 %.1f %.1f %.1f allow %.1f)", Now() - t0, RF(p2 + 0x70), RF(p2 + 0x74), RF(p2 + 0x78), g_allow);
                const char* c = std::strchr(shots + pos, ',');
                pos = c ? size_t(c - shots) + 1 : std::strlen(shots);
            }
        }
    }
    if (!coop::Active() || !Ok(p2) || !g_want_ok || !Ok(kernel::R32(kGs)) || !Ok(kernel::R32(kernel::R32(kGs) + 0x1BC))) {
        g_head_ok = false, g_allow = -1;
        return;
    }
    float head[3];
    HeadOf(p2, head);
    // the pivot is a little above the head: fully pulled in (wall right behind her), camera 2 sits over her head and does not
    // end up inside her neck (run pc6on 19 s shot, pivot at the head)
    static const float lift = std::getenv("PON_P2CAM_LIFT") ? float(std::atof(std::getenv("PON_P2CAM_LIFT"))) : 45.0f;
    head[1] += lift;
    float dx = g_want[0] - head[0], dy = g_want[1] - head[1], dz = g_want[2] - head[2];
    const float dx0 = dx, dz0 = dz;  // unswung
    RotY(dx, dz, g_swing);
    const float want[3] = {head[0] + dx, head[1] + dy, head[2] + dz};  // the wanted eye, swung
    const float full = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (full < 1.0f || full > 5000.0f) { g_head_ok = false, g_allow = -1; return; }
    static const float margin = std::getenv("PON_P2CAM_MARGIN") ? float(std::atof(std::getenv("PON_P2CAM_MARGIN"))) : 30.0f;
    // P1's camera (0x4D4EE: three queries +0xC0/+0xC4/+0xC8, mask 0xF000, the target and two points beside it toward the eye,
    // pushed out by the hit point +0x64 and normal +0x70) casts three side by side rays. Same here, plus two line of sight rays
    // (mask 0xF001, flags 0x20001000 as 0x85879): the Lobby pillars are not in the camera mask (run cpA: a pillar hid her, no hit),
    // one from the pivot, one from her chest, both toward the wanted eye. The closest hit (as a fraction of the way) wins.
    float chest[3] = {head[0], head[1] - lift - 50.0f, head[2]};
    float side[3] = {-dz, 0, dx};
    { const float l = std::sqrt(side[0] * side[0] + side[2] * side[2]); if (l > 1e-3f) side[0] *= 25.0f / l, side[2] *= 25.0f / l; }
    struct R { const float* o; float off; uint32_t mask, flags; } rays[5] = {
        {head, 0, 0xF000, 0x401000}, {head, 1, 0xF000, 0x401000}, {head, -1, 0xF000, 0x401000},
        {head, 0, 0xF001, 0x20001000}, {chest, 0, 0xF001, 0x20001000}};
    float frac = 1.0f;
    int which = -1;
    Hit h;
    for (int i = 0; i < 5; i++) {
        const float o[3] = {rays[i].o[0] + side[0] * rays[i].off, rays[i].o[1], rays[i].o[2] + side[2] * rays[i].off};
        const float e[3] = {want[0] + side[0] * rays[i].off, want[1], want[2] + side[2] * rays[i].off};
        const Hit hi = Ray(ctx, o, e, rays[i].mask, rays[i].flags);
        if (hi.hit && hi.frac >= 0 && hi.frac < frac) frac = hi.frac, which = i, h = hi;
    }
    float target = full;
    if (which >= 0) target = std::min(full, std::max(20.0f, frac * full - margin));
    {   // swing: free length (camera + sight ray from the pivot) in a direction turned by `ang` from the unswung one
        // the same rays as the boom itself (three side by side camera rays + sight), or a swing along a wall looks free to the
        // centre ray while the side ray then keeps the boom at 27 units (run ca1)
        auto Free = [&](float ang) {
            float ex = dx0, ez = dz0;
            RotY(ex, ez, ang);
            float sx = -ez, sz = ex;
            { const float l = std::sqrt(sx * sx + sz * sz); if (l > 1e-3f) sx *= 25.0f / l, sz *= 25.0f / l; }
            float f = 1.0f;
            for (int k = 0; k < 4; k++) {
                const float off = k == 1 ? 1.0f : k == 2 ? -1.0f : 0.0f;
                const float o[3] = {head[0] + sx * off, head[1], head[2] + sz * off};
                const float e[3] = {head[0] + ex + sx * off, head[1] + dy, head[2] + ez + sz * off};
                const Hit hi = Ray(ctx, o, e, k == 3 ? 0xF001 : 0xF000, k == 3 ? 0x20001000 : 0x401000);
                if (hi.hit && hi.frac >= 0) f = std::min(f, hi.frac);
            }
            return f * full;
        };
        static const bool noswing = std::getenv("PON_P2CAM_NOSWING") != nullptr;
        // the chosen swing stays while its own direction is free (cp5: it hopped 35 -> -35 -> 70 while the boom was half way)
        const float cur = g_swing_to != 0.0f && !noswing && target < 0.45f * full ? Free(g_swing_to) - margin : target;
        if (!noswing && target < 0.45f * full && !(g_swing_to != 0.0f && cur >= 0.6f * full)) {
            float best = cur, best_a = g_swing_to;
            for (float deg : {35.f, -35.f, 70.f, -70.f, 105.f, -105.f, 140.f, -140.f}) {
                const float ang = deg * 0.0174533f, fr = Free(ang) - margin;
                if (fr - std::fabs(deg) * 1.2f > best - std::fabs(best_a) * 57.3f * 1.2f + 60.0f) best = fr, best_a = ang;
            }
            if (best_a != g_swing_to) { LOGI("p2cam: SWING to %.0f deg (free %.1f, straight back %.1f of %.1f)", best_a * 57.2958f, best, target, full); g_swing_to = best_a; }
        } else if (g_swing_to != 0.0f && Free(0.0f) - margin >= 0.75f * full) {
            LOGI("p2cam: SWING back to 0 (straight back free again)");
            g_swing_to = 0.0f;
        }
        g_swing += (g_swing_to - g_swing) * 0.3f;  // about 0.3 s to swing (it was 0.15: tight frames at the pillar, cp5 14-15 s)
    }
    g_full = full;
    g_aim[0] = head[0], g_aim[1] = head[1] - lift - 25.0f, g_aim[2] = head[2];
    std::memcpy(g_head, head, sizeof head);
    g_head_ok = true;
    if (g_allow < 0 || g_fresh > 0) { g_allow = target; if (g_fresh > 0) g_fresh--; }
    else if (target < g_allow) g_allow = std::min(g_allow + (target - g_allow) * 0.5f, target + margin);  // in fast, never past the hit
    else g_allow += (target - g_allow) * (std::fabs(g_swing_to - g_swing) > 0.05f ? 0.3f : 0.12f);  // out slowly (faster while swinging: cp2 13 s was tight)
    g_ticks++;
    if (Log() && (h.hit != g_last_hit || g_ticks % 15 == 0)) {
        if (which >= 0) LOGI("p2cam: ray %d (%s) hit first, frac %.3f", which, which < 3 ? "camera" : which == 3 ? "sight" : "sight from chest", frac);
        LOGI("p2cam: t %.2f head %.1f %.1f %.1f (pos y %.1f) want %.1f %.1f %.1f dist %.1f hit %d at %.1f %.1f %.1f frac %.3f target %.1f allow %.1f",
             Now(), head[0], head[1], head[2], RF(p2 + 0x74), g_want[0], g_want[1], g_want[2], full, int(h.hit), h.x, h.y, h.z, h.frac, target, g_allow);
    }
    g_last_hit = h.hit;
}

// the game's own teleport sequence (0x118EA9, character path) to (x, y, z); sector = the partner's +0x1A0 (0 = keep)
void Teleport(X86Context& ctx, uint32_t actor, float x, float y, float z, uint32_t sector) {
    if (!Ok(actor)) return;
    const uint32_t body = kernel::R32(actor + 0x178);
    const uint32_t esp0 = ctx.esp, ecx0 = ctx.ecx;
    const uint32_t buf = (esp0 - 0x400) & ~0xFu;
    WF(buf, x), WF(buf + 4, y), WF(buf + 8, z);
    ctx.esp = buf - 0x40;
    if (Ok(body)) { ctx.ecx = body; kernel::CallGuest(ctx, 0x70A4C, {}); }
    kernel::CallGuest(ctx, 0xAC5DF, {actor, buf, 1u, Ok(body) ? 1u : 0u, 1u});
    if (Ok(body)) {
        ctx.ecx = body; kernel::CallGuest(ctx, 0x6FA41, {});
        kernel::W32(body + 0x6AC, kernel::R32(0x27EAE4));
    } else {
        for (uint32_t i = 0; i < 12; i += 4) kernel::W32(actor + 0xCC + i, kernel::R32(buf + i)), kernel::W32(actor + 0x70 + i, kernel::R32(buf + i));
    }
    for (uint32_t i = 0; i < 12; i += 4) {
        const uint32_t v = kernel::R32(actor + 0xCC + i);
        kernel::W32(actor + 0x108 + i, v), kernel::W32(actor + 0xD8 + i, v), kernel::W32(actor + 0xF0 + i, v);
    }
    if (Ok(body)) {
        ctx.ecx = body; kernel::CallGuest(ctx, 0x6FA41, {});
        for (uint32_t i = 0; i < 12; i += 4) kernel::W32(body + 0x208 + i, 0);
        WF(actor + 0xF4, RF(actor + 0xF4) + RF(body + 0x2E8) + RF(0x27ED08));
        for (uint32_t i = 0; i < 12; i += 4) kernel::W32(actor + 0xFC + i, kernel::R32(actor + 0xF0 + i));
    }
    if (sector) kernel::W32(actor + 0x1A0, sector);
    const uint32_t gs = kernel::R32(kGs);
    if (Ok(gs) && kernel::R32(gs + 0x144) == actor) kernel::CallGuest(ctx, 0x5544B, {});
    ctx.esp = esp0, ctx.ecx = ecx0;
    if (actor == coop::PlayerEntity(1)) cam2::Snap(ctx);  // LOCAL (PON) agent/split60: her own camera straight behind her
}

// LOCAL (PON) agent/split60: where player 2 enters the level: beside Neo (his matrix rows 0 = side, 2 = forward), never in front of or
// behind him, where she hides player 1's view (coordinator's look at 15:0). First place that is free from the body's middle (camera and
// sight walls, with room for her body) and has floor at his height. False = none free.
bool SpotBeside(X86Context& ctx, uint32_t p1, float* out) {
    const float px = RF(p1 + 0x70), py = RF(p1 + 0x74), pz = RF(p1 + 0x78);
    float sx = RF(p1 + 0x40), sz = RF(p1 + 0x48), fx = RF(p1 + 0x60), fz = RF(p1 + 0x68);
    const float sl = std::hypot(sx, sz), fl = std::hypot(fx, fz);
    if (sl < 0.1f || fl < 0.1f) return false;
    sx /= sl, sz /= sl, fx /= fl, fz /= fl;
    // {side, forward}: beside him, then closer, then beside and a step ahead or back, last ahead and behind
    static const float at[][2] = {{110, 0}, {-110, 0}, {75, 0}, {-75, 0}, {90, 90}, {-90, 90}, {90, -90}, {-90, -90}, {0, 110}, {0, -110}};
    int i = 0;
    for (const auto& c : at) {
        const float dx = sx * c[0] + fx * c[1], dz = sz * c[0] + fz * c[1], l = std::hypot(dx, dz), room = (l + 45.0f) / l;
        const float x = px + dx, z = pz + dz;
        const float a[3] = {px, py + 60.0f, pz}, b[3] = {px + dx * room, py + 60.0f, pz + dz * room};
        const float t[3] = {x, py + 60.0f, z}, d[3] = {x, py - 40.0f, z};
        const bool wall = Ray(ctx, a, b).hit || Ray(ctx, a, b, 0xF001, 0x20001000).hit;
        const Hit floor = wall ? Hit() : Ray(ctx, t, d);
        LOGI("p2cam: place %d (side %.0f forward %.0f): %s", i++, c[0], c[1], wall ? "wall" : floor.hit ? "free" : "no floor");
        if (wall || !floor.hit) continue;
        out[0] = x, out[1] = py, out[2] = z;
        return true;
    }
    return false;
}

// is there something solid between the two (chest height, camera and sight rays)
bool WallBetween(X86Context& ctx, uint32_t a, uint32_t b) {
    const float p[3] = {RF(a + 0x70), RF(a + 0x74) + 60.0f, RF(a + 0x78)}, q[3] = {RF(b + 0x70), RF(b + 0x74) + 60.0f, RF(b + 0x78)};
    return Ray(ctx, p, q).hit || Ray(ctx, p, q, 0xF001, 0x20001000).hit;
}

// height of the floor below a point (area.cpp's trigger list: is that part of the level loaded), -1e9: none
float FloorBelow(X86Context& ctx, float x, float y, float z) {
    const float from[3] = {x, y + 40.0f, z}, to[3] = {x, y - 600.0f, z};
    const Hit h = Ray(ctx, from, to);
    return h.hit ? h.y : -1e9f;
}

// put `who` beside `partner`: the first of four sides (70 units) the ray from the partner's chest reaches without a wall
void RespawnBeside(X86Context& ctx, uint32_t who, uint32_t partner, const char* name) {
    if (!Ok(who) || !Ok(partner)) return;
    const float px = RF(partner + 0x70), py = RF(partner + 0x74), pz = RF(partner + 0x78);
    const float off = 70.0f;
    float side[6][2] = {{off, 0}, {-off, 0}, {0, off}, {0, -off}, {0, 0}, {0, 0}};
    int n = 4;
    float eye[3];
    if (partner == coop::PlayerEntity(1) && cam2::Eye(eye)) g_want[0] = eye[0], g_want[1] = eye[1], g_want[2] = eye[2], g_want_ok = true;
    if (partner == coop::PlayerEntity(1) && g_want_ok) {
        // LOCAL (PON): beside player 2 = across camera 2's line, not on it (m_r2B 011053..011129: Neo landed at +70 x, right
        // between camera 2 and her, and hid her). The two sides square to the line from her to camera 2 come first.
        const float cx = g_want[0] - px, cz = g_want[2] - pz, cl = std::sqrt(cx * cx + cz * cz);
        if (cl > 1.0f) {
            for (int i = 3; i >= 0; i--) side[i + 2][0] = side[i][0], side[i + 2][1] = side[i][1];
            side[0][0] = -cz / cl * off, side[0][1] = cx / cl * off, side[1][0] = cz / cl * off, side[1][1] = -cx / cl * off;
            n = 6;
        }
    }
    float bx = px, bz = pz;  // LOCAL (PON) agent/split60: all blocked: on the partner's own place (was: the first side, maybe in a wall or over a drop)
    int chosen = -1;
    for (int i = 0; i < n; i++) {
        const float from[3] = {px, py + 60.0f, pz};
        const float to[3] = {px + side[i][0] * 1.6f, py + 60.0f, pz + side[i][1] * 1.6f};  // room for the body too
        const float over[3] = {px + side[i][0], py + 60.0f, pz + side[i][1]}, under[3] = {over[0], py - 60.0f, over[2]};
        if (!Ray(ctx, from, to).hit && !Ray(ctx, from, to, 0xF001, 0x20001000).hit && Ray(ctx, over, under).hit) { bx = px + side[i][0], bz = pz + side[i][1], chosen = i; break; }
    }
    const float ox = RF(who + 0x70), oy = RF(who + 0x74), oz = RF(who + 0x78);
    // LOCAL (PON) agent/coopsweep: facing as the partner, so the camera behind the one put there looks along his way, not into a carriage
    // wall. The body holds the facing (the actor's matrix is copied from it every tick): 0x680A4 (ecx = body +0x40) reads the yaw, the
    // game's turn command 0xACA6C(actor, yaw, absolute, 1) sets it.
    if (const uint32_t pb = kernel::R32(partner + 0x178); Ok(pb)) {
        X86Context c = ctx;
        c.ecx = pb + 0x40;
        kernel::CallGuest(c, 0x680A4, {});
        const float yaw = float(c.st[c.top & 7]);
        uint32_t bits;
        std::memcpy(&bits, &yaw, 4);
        c = ctx;
        kernel::CallGuest(c, 0xACA6C, {who, bits, 1u, 1u});
    }
    Teleport(ctx, who, bx, py, bz, kernel::R32(partner + 0x1A0));
    g_watch = who, g_watch_left = 61, g_watch_to[0] = bx, g_watch_to[1] = py, g_watch_to[2] = bz;
    // LOCAL (PON): like the game's camera reset 0x5544B for THE player: camera 2 starts fresh after a teleport (no smoothed boom
    // length or swing left from the old place; r2B 005851: camera 2 pressed against the back of her head right after her respawn)
    g_allow = -1, g_swing = g_swing_to = 0, g_fresh = 4;
    if (static const bool burst = std::getenv("PON_TELE_BURST") != nullptr; burst) gpu::g_capture = true;  // test: with PON_BURST=32 the frames right after the jump
    LOGR("p2cam: TELEPORT %s from %.1f %.1f %.1f to %.1f %.1f %.1f (side %d) partner at %.1f %.1f %.1f -> now %.1f %.1f %.1f",
         name, ox, oy, oz, bx, py, bz, chosen, px, py, pz, RF(who + 0x70), RF(who + 0x74), RF(who + 0x78));
    LOGR("p2cam: facing after it: %.0f, partner %.0f", std::atan2(RF(who + 0x48), RF(who + 0x40)) * 57.29578f, std::atan2(RF(partner + 0x48), RF(partner + 0x40)) * 57.29578f);
}

}  // namespace p2cam

// LOCAL (PON) agent/split60: script command KILL (cdecl: the command)
X86_EXTERN_FUNC(__imp__sub_0011B8AC);
X86_FUNC(sub_0011B8AC) {
    if (p2cam::ScriptKill(ctx, kernel::R32(ctx.esp + 4))) { ctx.eax = 0; ctx.esp += 4; return; }
    __imp__sub_0011B8AC(ctx, base);
}

// LOCAL (PON) agent/split60, the user's report (25 Dec): the players must not be able to fight each other. A hit of one body on another
// (0x697FE, thiscall victim body: damage, attacker body, kind; five callers: punches, throws, shots) from one player to the other does
// nothing. Locking on is left out by the game's own friendly test (she is in the companions' faction). PON_P2_FIGHT=1: allowed (test).
// Called by the hook in haptics.cpp. True: this hit counts for nothing (the hook then runs the function with the game's own "nobody is hurt"
// switch [[0x2EF594]+0xB0] on and 0 damage, its early way out).
bool PonFriendlyHit(uint32_t victim, uint32_t attacker) {
    static const bool allowed = std::getenv("PON_P2_FIGHT") != nullptr;
    if (allowed || !coop::Active() || !Ok(victim) || !Ok(attacker)) return false;
    const uint32_t v = kernel::R32(victim + 0x41C), a = kernel::R32(attacker + 0x41C), neo = coop::RealP1(), p2 = coop::PlayerEntity(1);
    if (v == a || (v != neo && v != p2) || (a != neo && a != p2)) return false;
    LOG_FIRST(20, "p2cam: hit of %s on %s left out", a == p2 ? "P2" : "Neo", v == p2 ? "P2" : "Neo");
    return true;
}

// LOCAL (PON) agent/split60: the game's own "friendly" (0x9C298) and "hostile" (0x9C2D5) tests, both thiscall (AI object, other AI object),
// answer for lock-on, attack partners, grabs, throws and AI targets. The two players are friends in them whatever a script does to their
// factions; everybody else sees both as before. AI object -> actor: [+0x280], [+0x60]. PON_P2_FIGHT=1: the game's answer (test).
namespace {
bool BothPlayers(uint32_t ai, uint32_t other) {
    static const bool allowed = std::getenv("PON_P2_FIGHT") != nullptr;
    if (allowed || !coop::Active() || !Ok(ai) || !Ok(other) || ai == other) return false;
    const auto actor = [](uint32_t o) { const uint32_t b = kernel::R32(o + 0x280); return Ok(b) ? kernel::R32(b + 0x60) : 0u; };
    const uint32_t a = actor(ai), b = actor(other), neo = coop::RealP1(), p2 = coop::PlayerEntity(1);
    return a != b && (a == neo || a == p2) && (b == neo || b == p2);
}
}  // namespace
X86_EXTERN_FUNC(__imp__sub_0009C298);
X86_FUNC(sub_0009C298) {
    if (BothPlayers(ctx.ecx, kernel::R32(ctx.esp + 4))) { ctx.eax = 1; ctx.esp += 8; return; }  // ret 4
    __imp__sub_0009C298(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_0009C2D5);
X86_FUNC(sub_0009C2D5) {
    if (BothPlayers(ctx.ecx, kernel::R32(ctx.esp + 4))) { ctx.eax = 0; ctx.esp += 8; return; }  // ret 4
    __imp__sub_0009C2D5(ctx, base);
}

// LOCAL (PON) agent/split60: "may I attack this one" (0x8DB0C, thiscall brain, target; ret 4) refuses THE player while a script has the enemies ignore
// him ([0x2EF594]+0xF4): the same for player 2, or they would attack her alone in a scene meant to be quiet.
X86_EXTERN_FUNC(__imp__sub_0008DB0C);
X86_FUNC(sub_0008DB0C) {
    const uint32_t target = kernel::R32(ctx.esp + 4), p2 = coop::PlayerEntity(1), rules = kernel::R32(0x2EF594);
    if (coop::Active() && target && target == p2 && Ok(rules) && kernel::R32(rules + 0xF4)) { ctx.eax &= ~0xFFu; ctx.esp += 8; return; }
    __imp__sub_0008DB0C(ctx, base);
}

// LOCAL (PON) agent/split60: co-op, the user's rule: when EITHER player gets into a new area, the other one is put beside him.
//
// "New area" is what the GAME treats as one, never plain distance (Shinobi's lesson):
//  - a level load / unload trigger (resource manager 0x14ECBF; its two tests 0x14EEC8 / 0x14EFA9 ask 0x12A113 "is THE player in this trigger");
//  - a script teleport of Neo (0x118EA9);
//  - a checkpoint set right after a player touched a script trigger (0x48414);
//  - the end of a cutscene (both together);
//  - a door that shuts between them: the script command "collision on" 0x122077 for an object near the line from one to the other,
//    which was free before and is blocked after (the command is also used for every broken piece that is swapped in).
// The CROSSER is the one who touched it and is never moved; the partner is moved only if still behind (another sector, or far). The move
// waits until no cutscene runs, nobody is held in a throw or finisher and the crosser stands on the ground, and the side test is made again
// then. A part of the level is unloaded only when no player is in it (KeepPack), so no sector goes away with a player in it. Distance and height only as a rescue (fell out of the
// world, or in a sector that is not loaded).
// Player 2 counts for the triggers: where a script (TriggerTouched 0x12A50C, TriggerTouchedGroup 0x12A455) or the resource manager asks for
// Neo and he is not in it, player 2 being in it is enough.
// Everything counts in game ticks, so both PCs do the same online. PON_COOP_AREA=0: off.
#include "xdk/hle.h"
#include "kernel/memory.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "app/app.h"
#include "coop.h"
#include "core/log.h"

void PonSetFaction(X86Context& ctx, uint32_t actor, uint32_t faction);  // coop.cpp
namespace pon_net { bool Active(); }  // netplay.cpp
namespace p2cam {
bool IsFallen(int i);
bool WallBetween(X86Context& ctx, uint32_t a, uint32_t b);
void RespawnBeside(X86Context& ctx, uint32_t who, uint32_t partner, const char* name);
void Teleport(X86Context& ctx, uint32_t actor, float x, float y, float z, uint32_t sector);
float FloorBelow(X86Context& ctx, float x, float y, float z);
uint32_t RoomAt(X86Context& ctx, uint32_t self, float x, float y, float z);
}
namespace packs { void LogState(const char* what); void LogLevel(); bool Listed(uint32_t manager, uint32_t pack); extern bool (*g_keep)(uint32_t, uint32_t); extern bool (*g_load)(uint32_t, uint32_t); }  // packs.cpp

namespace {
constexpr uint32_t kGs = 0x2EEC54;
bool Ok(uint32_t a) { return (a >= 0x10000 && a < 0x04000000) || (a >= 0x80000000u && a < mem::PhysicalEnd()); }
float RF(uint32_t a) { uint32_t v = kernel::R32(a); float f; std::memcpy(&f, &v, 4); return f; }
void WF(uint32_t a, float f) { uint32_t v; std::memcpy(&v, &f, 4); kernel::W32(a, v); }
bool On() { static const bool on = [] { const char* v = std::getenv("PON_COOP_AREA"); return !(v && *v == '0'); }(); return on && coop::Active(); }

uint32_t g_tick = 0;
int g_cross = -1;             // who got into the new area (-1: nothing waits)
const char* g_why = "";
uint32_t g_since = 0;
int g_toucher = -1;           // the last player a script trigger was true for
uint32_t g_touch_tick = 0;
std::unordered_set<uint32_t> g_seen;   // load triggers and checkpoints that counted already in this level
std::unordered_map<uint32_t, uint32_t> g_kept; // (pack, manager) packs the game wants to unload while a player is still in them
uint32_t g_lost[2] = {0, 0};
bool g_cut = false;
int g_door = 0;               // ticks until the line between the players is looked at again after a door shut
bool g_force = false;         // a door shut between them: move the partner even if he is near

bool InCutscene() { return coop::CutsceneMode() || (pon_net::Active() ? app::CutsceneFreshMs() < 1500 : app::CutsceneActive()); }  // online: lockstep frames
// the partner is still on the old side: another sector and not next to the crosser, or far away
bool Behind(uint32_t crosser, uint32_t partner) {
    const float dx = RF(crosser + 0x70) - RF(partner + 0x70), dy = RF(crosser + 0x74) - RF(partner + 0x74), dz = RF(crosser + 0x78) - RF(partner + 0x78);
    const float d = std::sqrt(dx * dx + dz * dz);
    return d > 1000.0f || std::fabs(dy) > 400.0f || (kernel::R32(crosser + 0x1A0) != kernel::R32(partner + 0x1A0) && d > 300.0f);
}
bool Held(uint32_t a) { const uint32_t b = kernel::R32(a + 0x178); return Ok(b) && (kernel::R32(b + 0x5D8) & 0x484000); }  // throw, grab, finisher
bool OnGround(uint32_t a) { return kernel::R32(a + 0x88) & 0x200; }
void Cross(int who, const char* why) {
    static const bool none = std::getenv("PON_COOP_NOCROSS") != nullptr;  // control for the tests: nobody is brought along
    if (g_cross >= 0 || none || !On()) return;
    const uint32_t c = coop::PlayerEntity(who), p = coop::PlayerEntity(1 - who);
    // LOCAL (PON) agent/coopsweep: a script that PUTS Neo somewhere (onto the train of 8:1) stages the next scene: a partner who is lower or
    // higher by more than 120, or 500 away, comes too (the user's picture: she was left on the tracks under the carriage, less than 400 down)
    const bool placed = (!std::strcmp(why, "script teleport") || !std::strcmp(why, "end of a cutscene")) && Ok(c) && Ok(p) &&
                        (std::fabs(RF(c + 0x74) - RF(p + 0x74)) > 120.0f || std::hypot(RF(c + 0x70) - RF(p + 0x70), RF(c + 0x78) - RF(p + 0x78)) > 500.0f);
    if (!Ok(c) || !Ok(p) || !(Behind(c, p) || placed)) return;
    g_cross = who, g_why = why, g_since = g_tick; g_force = placed;
    LOGR("area: %s got into a new area (%s) at %.0f %.0f %.0f; the other is behind at %.0f %.0f %.0f", who ? "P2" : "Neo", why, RF(c + 0x70), RF(c + 0x74), RF(c + 0x78),
         RF(p + 0x70), RF(p + 0x74), RF(p + 0x78));
}
struct Mid { uint32_t t; float x, y, z; };
std::vector<Mid> g_mids;  // for the floor check of the trigger list
// PON_COOP_AREA_LOG=1: every trigger the game asks for Neo, once: flags +0x30 (low 4 bits: 1 ball, 2 box, 4 quad; 0x200 spent), middle, size
void LogTrigger(uint32_t t, uint32_t ret) {
    static const bool log = std::getenv("PON_COOP_AREA_LOG") != nullptr;
    static std::unordered_set<uint64_t> seen;
    if (!log || !Ok(t) || !seen.insert(uint64_t(ret) << 32 | t).second) return;
    const uint32_t flags = kernel::R32(t + 0x30), kind = flags & 0xF, pl = kernel::R32(t + 0x5C);
    float c[3] = {RF(t + 0x38), RF(t + 0x3C), RF(t + 0x40)}, size[3] = {RF(t + 0x54), 0, 0};
    if (kind == 2 && Ok(pl)) {  // six planes n.p + d <= 0: the middle from the opposite pairs
        c[0] = c[1] = c[2] = 0;
        int k = 0;
        for (int i = 0; i < 6; i++) for (int j = i + 1; j < 6; j++) {
            const float n[3] = {RF(pl + i * 16), RF(pl + i * 16 + 4), RF(pl + i * 16 + 8)}, d1 = RF(pl + i * 16 + 12), d2 = RF(pl + j * 16 + 12);
            if (n[0] * RF(pl + j * 16) + n[1] * RF(pl + j * 16 + 4) + n[2] * RF(pl + j * 16 + 8) > -0.99f) continue;
            for (int m = 0; m < 3; m++) c[m] += n[m] * (d2 - d1) * 0.5f;
            if (k < 3) size[k++] = -(d1 + d2);
        }
    }
    g_mids.push_back({t, c[0], c[1], c[2]});
    const char* use = ret == 0x14EECD ? "LOAD" : ret == 0x14EFAE ? "UNLOAD" : ret == 0x12A562 || ret == 0x12A4DC ? "script" : "other";
    LOGI("area: trigger %08X %s (from %06X) id %08X flags %08X at %.0f %.0f %.0f size %.0f %.0f %.0f normal %.2f %.2f %.2f", t, use, ret, kernel::R32(t + 0x34), flags, c[0], c[1],
         c[2], size[0], size[1], size[2], RF(t + 0x38), RF(t + 0x3C), RF(t + 0x40));
}
bool Lost(uint32_t a, uint32_t other) {  // fell out of the world, or in a sector that is not loaded (0x45ECE skips those: flag byte +1 bit 0)
    const uint32_t s = kernel::R32(a + 0x1A0);
    return !Ok(s) || (kernel::R32(s) & 0x100) || RF(a + 0x74) < RF(other + 0x74) - 5000.0f;
}
}  // namespace

namespace p2cam {
// Parts of the level (packs.cpp). The scripts load and unload them by "touching" marker triggers outside the streets (0x12A976, names like
// STREAM_region02, UNLOAD_region03), so the trigger test 0x12A113 does not see it. A pack is unloaded only when no player stands in a room that
// would go with it (a part that no other pack uses); until then it is kept, and Release() does the unload later.
bool StandsIn(uint32_t pack) {
    const uint32_t parts = kernel::R32(pack + 0x3C);
    for (int i = 0; i < 2; i++) {
        const uint32_t a = coop::PlayerEntity(i), room = Ok(a) ? kernel::R32(a + 0x1A0) : 0;
        if (!Ok(room) || IsFallen(i)) continue;
        for (uint32_t k = 0; Ok(parts) && k < kernel::R32(pack + 0x38) && k < 64; k++) {
            const uint32_t part = kernel::R32(parts + 4 * k);
            if (!Ok(part) || (kernel::R32(part + 0x24) >> 16) > 1) continue;
            const uint32_t names = kernel::R32(part + 0x38), n = kernel::R32(part + 0x24) & 0xFFFF;  // room names, 0x20 each (0x14EDAE)
            for (uint32_t r = 0; Ok(names) && r < n; r++)
                if (!std::strncmp(static_cast<const char*>(static_cast<const void*>(kernel::HostPtr(names + r * 0x20))),
                                  static_cast<const char*>(static_cast<const void*>(kernel::HostPtr(room + 0x10))), 0x20)) return true;
        }
    }
    return false;
}
bool KeepPack(uint32_t manager, uint32_t pack) {
    if (!On() || (kernel::R32(pack + 0x20) & 8) || !packs::Listed(manager, pack)) return false;
    if (!StandsIn(pack)) { g_kept.erase(pack); return false; }
    if (g_kept.emplace(pack, manager).second) LOGI("area: part %08X of the level is kept: a player is still in it", pack);
    return true;
}
void PartStreams();
bool LoadPack(uint32_t manager, uint32_t pack) {
    if (!On()) return false;
    if (!packs::Listed(manager, pack)) PartStreams();
    const bool there = packs::Listed(manager, pack), kept = g_kept.erase(pack) != 0;
    if (!there && g_seen.insert(pack).second) Cross(g_toucher >= 0 && g_tick - g_touch_tick <= 300 ? g_toucher : 0, "a new part of the level is loaded");
    return kept && there;  // it was to be unloaded, but never was
}
void Release(X86Context& ctx) {  // before the game's own check
    for (auto it = g_kept.begin(); it != g_kept.end();) {
        const uint32_t pack = it->first, m = it->second;
        if (kernel::R32(m + 0x13C) || StandsIn(pack)) { ++it; continue; }
        it = g_kept.erase(it);
        LOGI("area: part %08X of the level goes now", pack);
        const X86Context keep = ctx;
        ctx.ecx = m;
        const bool pending = kernel::CallGuest(ctx, 0x14D1AE, {pack, 0u}) & 0xFF;
        ctx = keep;
        if (pending) kernel::W32(m + 0x13C, 1);  // as 0x14F020
    }
}
int ScriptToucher() { return g_toucher >= 0 && g_tick - g_touch_tick <= 1 ? g_toucher : -1; }
void ResetArea() { g_cross = g_toucher = -1, g_seen.clear(), g_kept.clear(), g_lost[0] = g_lost[1] = 0, g_cut = g_force = false, g_door = 0; }
// once per logic tick, in Neo's update (CamTick)
// test (PON_COOP_PUT): the room of a point: from the nearest other actor's own room the game's portal walk 0x44F93 (cdecl from, to, room, 0) to it
uint32_t RoomAt(X86Context& ctx, uint32_t self, float x, float y, float z) {
    const uint32_t gs = kernel::R32(0x2EEC54);
    uint32_t best = 0, guard = 0;
    float bd = 1e30f;
    for (uint32_t o = kernel::R32(gs + 0x14C); Ok(o) && guard < 512; o = kernel::R32(o + 0x80), guard++) {
        if (o == self || !Ok(kernel::R32(o + 0x1A0))) continue;
        const float dx = RF(o + 0x70) - x, dy = RF(o + 0x74) - y, dz = RF(o + 0x78) - z, d = dx * dx + dy * dy + dz * dz;
        if (d < bd) bd = d, best = o;
    }
    if (!best) return 0;
    const X86Context keep = ctx;
    const uint32_t buf = (ctx.esp - 0x200) & ~0xFu;
    for (int i = 0; i < 3; i++) kernel::W32(buf + 4 * i, kernel::R32(best + 0x70 + 4 * i));
    WF(buf + 0x10, x), WF(buf + 0x14, y + 60.0f), WF(buf + 0x18, z);
    ctx.esp = buf - 0x40;
    const uint32_t start = kernel::R32(best + 0x1A0), room = kernel::CallGuest(ctx, 0x44F93, {buf, buf + 0x10, start, 0u});
    ctx = keep;
    const uint32_t table = kernel::R32(kernel::R32(gs + 0x13C) + 0x9C);
    LOGI("area: TEST room of the point: %d (from actor id %d in room %d, %.0f away)", Ok(room) ? int((room - table) / 0xF0) : -1, int(kernel::R32(best + 0x14C)), int((start - table) / 0xF0), std::sqrt(bd));
    return Ok(room) ? room : start;
}
void AreaTick(X86Context& ctx) {
    g_tick++;
    if (!On()) return;
    const uint32_t a[2] = {coop::PlayerEntity(0), coop::PlayerEntity(1)};
    if (!Ok(a[0]) || !Ok(a[1])) return;
    const bool cut = InCutscene();
    if (g_cut && !cut) Cross(0, "end of a cutscene");
    g_cut = cut;
    if (cut) return;
    if (IsFallen(0) || IsFallen(1)) {
        // the one left crossed: the hidden body goes along, so no sector is unloaded under it (his own crossing ends with his fall)
        if (g_cross >= 0 && !IsFallen(g_cross) && OnGround(a[g_cross])) RespawnBeside(ctx, a[1 - g_cross], a[g_cross], g_cross ? "Neo (body, area)" : "P2 (body, area)");
        else if (g_cross >= 0 && !IsFallen(g_cross)) return;
        g_cross = -1, g_force = false;
        return;
    }
    for (int i = 0; i < 2; i++) {
        g_lost[i] = Lost(a[i], a[1 - i]) && !Lost(a[1 - i], a[i]) ? g_lost[i] + 1 : 0;
        if (g_lost[i] == 60) Cross(1 - i, "the other is lost");
    }
    {   // test: PON_COOP_AREA_AT=<ticks after player 2 appeared>:<crosser 0/1>: a crossing without a trigger
        static const char* at = std::getenv("PON_COOP_AREA_AT");
        static uint32_t t0 = 0;
        if (at && !t0) t0 = g_tick;
        if (at && g_tick - t0 == uint32_t(std::atoi(at))) { const char* c = std::strchr(at, ':'); Cross(c ? std::atoi(c + 1) & 1 : 0, "test"); }
    }
    if (!g_mids.empty() && g_tick % 4 == 0) {  // PON_COOP_AREA_LOG only
        const Mid m = g_mids.back();
        g_mids.pop_back();
        const float f = p2cam::FloorBelow(ctx, m.x, m.y, m.z);
        LOGI("area: floor under trigger %08X at %.0f %.0f: %s %.0f", m.t, m.x, m.z, f > -1e8f ? "yes" : "NONE", f > -1e8f ? f : 0.0f);
    }
    {   // test: PON_COOP_PUT=<ticks after player 2 appeared>:<player 0/1>:<x>:<y>:<z>: puts ONE player there (in front of a trigger of the game); he
        // then walks into it by the pad script, so the trigger and all that follows are the game's own
        static const char* put = std::getenv("PON_COOP_PUT");
        static uint32_t t0 = 0;
        if (put && !t0) t0 = g_tick;
        for (const char* p = put; p; p = std::strchr(p, '/'), p = p ? p + 1 : p) {  // several, split by '/'
            int at = 0, who = 0; float x = 0, y = 0, z = 0, yaw = -99;  // yaw in radians, optional: some triggers (flags 0x1C000) test the facing
            if (std::sscanf(p, "%d:%d:%f:%f:%f:%f", &at, &who, &x, &y, &z, &yaw) < 5 || g_tick - t0 != uint32_t(at)) continue;
            LOGI("area: TEST puts %s at %.0f %.0f %.0f", who ? "P2" : "Neo", x, y, z);
            p2cam::Teleport(ctx, a[who & 1], x, y, z, RoomAt(ctx, a[who & 1], x, y, z));
            if (yaw > -90) {  // the turn of the script teleport (0x118FE2)
                const X86Context keep = ctx;
                uint32_t bits; std::memcpy(&bits, &yaw, 4);
                kernel::CallGuest(ctx, 0xACA6C, {a[who & 1], bits, 1u, 1u});
                ctx = keep;
            }
        }
    }
    // test: PON_COOP_CALM=1: everybody else with a brain is put on the side nobody fights (faction 8), so that tests of the two players
    // against each other are not disturbed by enemies
    if (static const bool calm = std::getenv("PON_COOP_CALM") != nullptr; calm && g_tick % 30 == 0) {
        uint32_t n = 0;
        for (uint32_t o = kernel::R32(kernel::R32(0x2EEC54) + 0x14C); Ok(o) && n < 256; o = kernel::R32(o + 0x80), n++)
            if (o != a[0] && o != a[1] && Ok(kernel::R32(o + 0x16C))) PonSetFaction(ctx, o, 8);
    }
    {   // test: PON_COOP_BESIDE=<ticks after player 2 appeared>:<player 0/1>[/...]: brings that player beside the other, as after 30 s or a new area
        static const char* beside = std::getenv("PON_COOP_BESIDE");
        static uint32_t t0 = 0;
        if (beside && !t0) t0 = g_tick;
        for (const char* p = beside; p; p = std::strchr(p, '/'), p = p ? p + 1 : p) {
            int at = 0, who = 0;
            if (std::sscanf(p, "%d:%d", &at, &who) == 2 && g_tick - t0 == uint32_t(at)) RespawnBeside(ctx, a[who & 1], a[1 - (who & 1)], who ? "P2 (test)" : "Neo (test)");
        }
    }
    if (g_door > 0 && --g_door == 0 && g_cross < 0 && WallBetween(ctx, a[0], a[1])) {
        // the one who touched the last script trigger is on the right side; without one, Neo (the scripts are written for him)
        g_cross = g_toucher >= 0 && g_tick - g_touch_tick <= 300 ? g_toucher : 0;
        g_why = "a door shut", g_since = g_tick, g_force = true;
        LOGI("area: a door shut between the players; %s is on the right side", g_cross ? "P2" : "Neo");
    }
    if (g_cross < 0) return;
    const uint32_t crosser = a[g_cross], partner = a[1 - g_cross];
    if (Held(crosser) || Held(partner)) return;
    if (!OnGround(crosser) && g_tick - g_since < 150) return;
    if (g_force || Behind(crosser, partner)) RespawnBeside(ctx, partner, crosser, g_cross ? "Neo (area)" : "P2 (area)");
    else LOGI("area: the other came along (%s)", g_why);
    g_cross = -1, g_force = false;
}
}  // namespace p2cam

// is this actor in this trigger (cdecl, returns al)
X86_EXTERN_FUNC(__imp__sub_0012A113);
X86_FUNC(sub_0012A113) {
    const uint32_t ret = kernel::R32(ctx.esp), actor = kernel::R32(ctx.esp + 4), trig = kernel::R32(ctx.esp + 8);
    const bool load = ret == 0x14EECD, unload = ret == 0x14EFAE, script = ret == 0x12A562 || ret == 0x12A4DC;
    LogTrigger(trig, ret);
    const uint32_t neo = (load || unload || script) && On() ? coop::PlayerEntity(0) : 0, p2 = neo ? coop::PlayerEntity(1) : 0;
    if (!neo || actor != neo || !Ok(p2)) { __imp__sub_0012A113(ctx, base); return; }
    const X86Context keep = ctx;
    __imp__sub_0012A113(ctx, base);
    int who = (ctx.eax & 0xFF) && !p2cam::IsFallen(0) ? 0 : -1;
    if (who < 0 && !p2cam::IsFallen(1)) {
        ctx = keep;
        kernel::W32(ctx.esp + 4, p2), kernel::W32(ctx.esp + 8, trig);  // the test writes a float over its trigger argument (0x12A16A)
        __imp__sub_0012A113(ctx, base);
        kernel::W32(keep.esp + 4, actor);
        if (ctx.eax & 0xFF) who = 1;
    }
    static const bool alog = std::getenv("PON_COOP_AREA_LOG") != nullptr;
    if (alog && (load || unload)) for (uint32_t w : {neo, p2}) {  // near it: what its facing test (0x12A13D) sees
        if (std::hypot(RF(w + 0x70) - RF(trig + 0x38), RF(w + 0x78) - RF(trig + 0x40)) > 150.0f || (kernel::R32(trig + 0x30) & 0xF) != 1) continue;
        const float dot = RF(w + 0x58) * RF(trig + 0x4C) + RF(w + 0x48) * RF(trig + 0x48) - RF(w + 0x68) * RF(trig + 0x50);
        LOGI("area: %s near %08X flags %08X facing %.3f (needs %.3f) middle %.0f against %.0f", w == p2 ? "P2" : "Neo", trig, kernel::R32(trig + 0x30), dot, RF(0x2828EC), RF(w + 0xF4), RF(trig + 0x3C));
    }
    if (alog && who >= 0 && (load || unload)) LOGI("area: %s is in %s trigger %08X id %08X (height of his middle %.0f)", who ? "P2" : "Neo", load ? "LOAD" : "UNLOAD", trig, kernel::R32(trig + 0x34), RF((who ? p2 : neo) + 0xF4));
    if (who >= 0) g_toucher = who, g_touch_tick = g_tick;
    ctx.eax = (ctx.eax & ~0xFFu) | (who >= 0 ? 1u : 0u);
}

// the script command that puts an actor on a marker (cdecl: actor, marker, ...)
X86_EXTERN_FUNC(__imp__sub_00118EA9);
X86_FUNC(sub_00118EA9) {
    const uint32_t actor = kernel::R32(ctx.esp + 4);
    __imp__sub_00118EA9(ctx, base);
    if (On() && Ok(actor) && actor == coop::PlayerEntity(0)) Cross(0, "script teleport");
}

// the script set a checkpoint (0x48414, hooked in checkpoint.cpp)
namespace p2cam {
void AreaCheckpoint(uint32_t id, uint32_t sub) {
    if (On() && g_toucher >= 0 && g_tick - g_touch_tick <= 60 && g_seen.insert((id * 31 + sub) | 1).second) Cross(g_toucher, "checkpoint");
}
}  // namespace p2cam

// script command "collision on" of a level object (cdecl: node, object, args, result): a door that shuts behind a player, but also every
// broken piece that is swapped in. PON_COOP_AREA_LOG=1 lists them.
X86_EXTERN_FUNC(__imp__sub_00122077);
X86_FUNC(sub_00122077) {
    const uint32_t obj = kernel::R32(ctx.esp + 8);
    const bool was_off = Ok(obj) && (kernel::R32(obj + 0x50) & 0x1000);
    if (was_off && On() && !g_door && !InCutscene()) {
        const uint32_t a = coop::PlayerEntity(0), b = coop::PlayerEntity(1);
        if (Ok(a) && Ok(b) && !p2cam::IsFallen(0) && !p2cam::IsFallen(1)) {
            const float ax = RF(a + 0x70), az = RF(a + 0x78), dx = RF(b + 0x70) - ax, dz = RF(b + 0x78) - az, ox = RF(obj + 0x30) - ax, oz = RF(obj + 0x38) - az;
            const float l2 = dx * dx + dz * dz, t = l2 > 1.0f ? std::fmin(1.0f, std::fmax(0.0f, (ox * dx + oz * dz) / l2)) : 0.0f;
            if (std::hypot(ox - t * dx, oz - t * dz) < 300.0f) {
                const X86Context keep = ctx;
                const bool blocked = p2cam::WallBetween(ctx, a, b);
                ctx = keep;
                if (!blocked) g_door = 6;
            }
        }
    }
    __imp__sub_00122077(ctx, base);
    static const bool log = std::getenv("PON_COOP_AREA_LOG") != nullptr;
    if (!log || !was_off) return;
    char name[48] = {};
    const uint32_t n = kernel::R32(obj + 0x6C);
    if (Ok(n)) for (int i = 0; i < 47 && (name[i] = char(kernel::R32(n + 4 + (i & ~3)) >> ((i & 3) * 8))); i++) {}
    char f[600]; int k = 0;
    for (uint32_t o = 0; o < 0x90 && k < 560; o += 4) {
        const uint32_t v = kernel::R32(obj + o); const float x = RF(obj + o);
        k += (std::fabs(x) > 0.001f && std::fabs(x) < 100000.0f) ? std::snprintf(f + k, sizeof f - k, " %X:%.2f", o, x) : v ? std::snprintf(f + k, sizeof f - k, " %X:%08X", o, v) : 0;
    }
    LOGI("area: solid '%s'%s", name, f);
}

// LOCAL (PON) agent/split60, the user's rule (split screen stays): while a PART of the level streams in during co-op the game's loading picture
// (green, "Loading") covered the whole screen, and its frames counted as a cutscene, so the split stayed off for 1.5 s more (run tb1, 25 Dec:
// frames 3..39 after the jump). That picture is drawn by its own thread (0x1C: 0x16AF83 calls 0x16AE1E every 25 ms, which draws while game flag
// 0x2000 is up). It is left out when a level pack was loaded just before, in the same level with the same Neo: the last picture stays.
// A level load (another level, another Neo, no pack of this level asked for) shows it as before. PON_COOP_LOADSCREEN=1: always shown.
namespace {
std::atomic<uint64_t> g_part_level{0};  // level id << 32 | Neo at the last part load in co-op
std::atomic<int64_t> g_part_ms{-1000000};
int64_t NowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
uint64_t LevelAndNeo() {
    const uint32_t gs = kernel::R32(kGs);
    if (!Ok(gs)) return 0;
    const uint32_t id = (kernel::R32(gs + 0x120) << 16) | (kernel::R32(gs + 0x124) & 0xFFFF);
    return uint64_t(id) << 32 | kernel::R32(gs + 0x144);
}
}  // namespace
namespace p2cam {
void PartStreams() {
    if (On()) g_part_level = LevelAndNeo(), g_part_ms = NowMs();
}
}  // namespace p2cam
X86_EXTERN_FUNC(__imp__sub_0016AE1E);
X86_FUNC(sub_0016AE1E) {
    static const bool show = std::getenv("PON_COOP_LOADSCREEN") != nullptr;
    const uint32_t gs = kernel::R32(kGs);
    if (!show && coop::Active() && Ok(gs) && (kernel::R32(gs) & 0x2000) && NowMs() - g_part_ms.load() < 5000 && g_part_level.load() == LevelAndNeo()) {
        LOG_FIRST(40, "area: a part of the level streams in: no loading picture (the last picture stays)");
        ctx.esp += 4;
        return;
    }
    __imp__sub_0016AE1E(ctx, base);
}

// The level packs' own LOAD / UNLOAD (0x14E967, 0x14D1AE): packs.cpp.

// Tests, single player too (the streaming check 0x14ECBF runs every frame with THE player in a level):
// PON_PACK_PUT=<frames after the first check of the level>:<x>:<y>:<z>[/...] puts Neo there, with the right room;
// PON_PACK_TOUR=<level>:<section>[,...] goes through these levels, 4 s of checks in each (with PON_PACK_LOG=1: every level's packs and triggers).
namespace pon_ls { void Request(int level, int section); }
namespace stream { void TestAll(X86Context& ctx); }  // stream.cpp
void PonPackTest(X86Context& ctx) {  // called by the hook of 0x14ECBF in fr60_probe.cpp
    stream::TestAll(ctx);
    static const bool now = std::getenv("PON_COOP_UNLOAD_NOW") != nullptr;  // control for the tests: unload at once, as in single player
    if (On()) {
        if (!now) packs::g_keep = p2cam::KeepPack;
        packs::g_load = p2cam::LoadPack;
        if (!now) p2cam::Release(ctx);
    }
    static const char* put = std::getenv("PON_PACK_PUT");
    static const char* tour = std::getenv("PON_PACK_TOUR");
    static const bool list = std::getenv("PON_PACK_LOG") != nullptr;
    if (put || tour || list) {
        static uint32_t level = ~0u, n = 0, step = 0;
        const uint32_t gs = kernel::R32(kGs), neo = Ok(gs) ? kernel::R32(gs + 0x144) : 0;
        if (Ok(neo) && kernel::R32(neo + 0x1A0)) {
            const uint32_t id = (kernel::R32(gs + 0x120) << 16) | (kernel::R32(gs + 0x124) & 0xFFFF);
            if (id != level) level = id, n = 0;
            if (tour && id == ((19u << 16) | 2)) return;
            // test: PON_FINDOBJ=<part of a node's name>: where the level's objects of that name are (name [obj+0x6C]+4, position +0x30)
            if (static const char* fo = std::getenv("PON_FINDOBJ"); fo && n == 100) {
                const size_t len = std::strlen(fo);
                std::unordered_set<uint32_t> names;
                auto each = [](auto&& fn) { for (uint32_t a = 0x84000000u; a + 0x100 < mem::PhysicalEnd(); a += 4) fn(a); };
                each([&](uint32_t a) { if (!std::strncmp(reinterpret_cast<const char*>(kernel::HostPtr(a)), fo, len)) names.insert(a - 4); });
                int found = 0;
                each([&](uint32_t a) {
                    const uint32_t v = kernel::R32(a);
                    if (found >= 200 || a < 0x84000070u || !names.count(v)) return;
                    const uint32_t o = a - 0x6C;
                    char name[64] = {};
                    std::strncpy(name, reinterpret_cast<const char*>(kernel::HostPtr(v + 4)), 63);
                    found++, LOGI("findobj: %08X '%s' at %.0f %.0f %.0f flags %08X", o, name, RF(o + 0x30), RF(o + 0x34), RF(o + 0x38), kernel::R32(o + 0x50));
                });
                LOGI("findobj: %d objects", found);
            }
            if (++n == 200) packs::LogLevel();
            for (const char* p = id == ((19u << 16) | 2) ? nullptr : put; p; p = std::strchr(p, '/'), p = p ? p + 1 : p) {
                uint32_t at = 0; float x = 0, y = 0, z = 0, yaw = -99;
                if (std::sscanf(p, "%u:%f:%f:%f:%f", &at, &x, &y, &z, &yaw) < 4 || n != at) continue;
                LOGI("pack: TEST puts Neo at %.0f %.0f %.0f", x, y, z);
                packs::LogState("before");
                const X86Context keep = ctx;
                p2cam::Teleport(ctx, neo, x, y, z, p2cam::RoomAt(ctx, neo, x, y, z));
                if (yaw > -90) {
                    uint32_t bits; std::memcpy(&bits, &yaw, 4);
                    kernel::CallGuest(ctx, 0xACA6C, {neo, bits, 1u, 1u});
                    kernel::CallGuest(ctx, 0x5544B, {});  // the camera behind him
                }
                ctx = keep;
            }
            static const char* touch = std::getenv("PON_PACK_TOUCH");  // <frame>:<trigger id, hex>[/...]: what the level script's command 0x12A976 does
            for (const char* p = id == ((19u << 16) | 2) ? nullptr : touch; p; p = std::strchr(p, '/'), p = p ? p + 1 : p) {
                uint32_t at = 0, trig = 0;
                if (std::sscanf(p, "%u:%x", &at, &trig) != 2 || n != at) continue;
                const X86Context keep = ctx;
                const uint32_t t = kernel::CallGuest(ctx, 0x118C5F, {trig, 0u});
                ctx = keep;
                if (Ok(t)) kernel::W32(t + 0x30, kernel::R32(t + 0x30) | 0x4000000);
                LOGI("pack: TEST touches %08X (%08X)", trig, t);
            }
            if (list && n % 60 == 0) LOGI("pack: Neo at %.0f %.0f %.0f facing %.2f %.2f room %08X", RF(neo + 0x70), RF(neo + 0x74), RF(neo + 0x78), RF(neo + 0x60), RF(neo + 0x68), kernel::R32(neo + 0x1A0));
            static const uint32_t stay = [] { const char* v = std::getenv("PON_PACK_TOUR_STAY"); return v ? uint32_t(std::atoi(v)) : 240u; }();
            if (tour && n >= stay && n % stay == 0) {
                const char* p = tour;
                for (uint32_t k = 0; p && k < step; k++) p = std::strchr(p, ','), p = p ? p + 1 : p;
                int l = 0, sec = 0;
                if (p && std::sscanf(p, "%d:%d", &l, &sec) == 2) { step++; LOGI("pack: TOUR to %d:%d", l, sec); pon_ls::Request(l, sec); } else LOGI("pack: TOUR done");
            }
        }
    }
}

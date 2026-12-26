// LOCAL (PON) agent/split60: PLAYER 2'S OWN CAMERA (co-op). Before: Neo's camera moved to her and turned by the difference of the two
// facings, so Neo turning swung her view, her right stick / mouse did nothing and she walked by Neo's camera.
//
// The game's camera (read from default.xbe): the view object [0x2EEC5C] holds a camera record at +0x234 (0x7C bytes): +0 an override
// callback, +4 the view matrix, +0x44 the actor it follows, +0x48 the eye (= view +0x27C), +0x64 the field of view, +0x78 the camera
// manager (0xE0 bytes, ctor 0x4FDD2; view +0x2AC). The manager holds the camera modes (chase = type 0, lock-on, aim ...; 0x54C97 finds or
// adds one, the player code asks for them) and its world matrix at +8. 0x4B2F8 (thiscall, the record) runs the modes once a logic tick with
// the followed actor's body and input command 0, then builds the view matrix. The input builder 0x8228F takes the walking direction from
// the manager's matrix. 0x5544B puts the chase camera straight behind its actor.
//
// So player 2 has her own record and her own manager, made by the game's own constructor. Wherever the game sees her as THE player
// (coop.cpp: her update, her body, her HUD) the record is in the view object too, so walking, attacks, aiming and lock-on read HER camera;
// her camera update is the game's own 0x4B2F8 in that same context (right stick / mouse, distance, walls, combat framing, invert and
// sensitivity are all the game's). Player 1's record is put back afterwards. Everything comes from guest state and the shared pads, once a
// tick, so both PCs do the same online. PON_P2_CAM=0: the old way.
#include "xdk/hle.h"
#include "kernel/memory.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

#include "coop.h"
#include "core/log.h"

void PonCoopRunAsP2(X86Context& ctx, void (*fn)(X86Context&));  // coop.cpp

namespace {
constexpr uint32_t kCurView = 0x2EEC5C, kMainView = 0x2EF590, kGs = 0x2EEC54;
constexpr uint32_t kRec = 0x234, kRecSize = 0x7C, kMgrSize = 0xE0;
bool Ok(uint32_t a) { return (a >= 0x10000 && a < 0x04000000) || (a >= 0x80000000u && a < mem::PhysicalEnd()); }
float RF(uint32_t a) { const uint32_t v = kernel::R32(a); float f; std::memcpy(&f, &v, 4); return f; }
bool On() { static const bool on = [] { const char* v = std::getenv("PON_P2_CAM"); return !(v && *v == '0'); }(); return on; }

uint8_t g_hers[kRecSize], g_neos[kRecSize];
uint32_t g_mgr = 0;        // her camera manager (guest)
uint32_t g_for = 0;        // the Neo it was made for (another level: another one)
uint32_t g_view = 0;       // the view object the record is swapped in, while g_depth > 0
int g_depth = 0;
bool g_shown = false;      // her record has been built by 0x4B2F8 at least once
bool g_updating = false;

void Out(uint32_t a, uint8_t* d, uint32_t n) { std::memcpy(d, kernel::HostPtr(a), n); }
void In(uint32_t a, const uint8_t* s, uint32_t n) { std::memcpy(kernel::HostPtr(a), s, n); }
uint32_t Word(const uint8_t* rec, uint32_t o) { uint32_t v; std::memcpy(&v, rec + o, 4); return v; }
void Put(uint8_t* rec, uint32_t o, uint32_t v) { std::memcpy(rec + o, &v, 4); }
float Flt(const uint8_t* rec, uint32_t o) { float f; std::memcpy(&f, rec + o, 4); return f; }
}  // namespace

namespace cam2 {
bool Ready() { return On() && g_mgr && g_shown && g_for == coop::PlayerEntity(0) && coop::Active(); }

// her record in the view object (nested calls count)
void Enter() {
    if (!On()) return;
    if (g_depth) { g_depth++; return; }
    const uint32_t view = kernel::R32(kCurView);
    // coop.cpp calls this with player 2 as THE player already, so coop::PlayerEntity(0) is her there
    const uint32_t the = coop::PlayerEntity(0);
    if (!g_mgr || (the != g_for && the != coop::PlayerEntity(1)) || !Ok(view) || view != kernel::R32(kMainView)) return;
    g_view = view, g_depth = 1;
    Out(view + kRec, g_neos, kRecSize);
    In(view + kRec, g_hers, kRecSize);
}
void Leave() {
    if (!g_depth || --g_depth) return;
    Out(g_view + kRec, g_hers, kRecSize);
    In(g_view + kRec, g_neos, kRecSize);
}

// straight behind her (the game's own camera reset), after a teleport
void Snap(X86Context& ctx) {
    Enter();
    if (!g_depth) return;
    const X86Context keep = ctx;
    ctx.esp -= 0x40;
    kernel::CallGuest(ctx, 0x5544B, {});
    ctx = keep;
    Leave();
}

// split.cpp: her matrix, eye and field of view into the view object the picture is drawn from
bool Apply(uint32_t view) {
    if (!Ready() || g_depth) return false;
    std::memcpy(kernel::HostPtr(view + kRec + 4), g_hers + 4, 64);
    std::memcpy(kernel::HostPtr(view + kRec + 0x48), g_hers + 0x48, 12);
    std::memcpy(kernel::HostPtr(view + kRec + 0x64), g_hers + 0x64, 4);
    return true;
}
// test (PON_YAWLOG): her camera's matrix as it stands in her record
bool Matrix(float* m) {
    if (!Ready()) return false;
    std::memcpy(m, g_hers + 4, 64);
    return true;
}
bool Eye(float* e) {
    if (!Ready()) return false;
    for (int i = 0; i < 3; i++) e[i] = Flt(g_hers, 0x48 + 4 * i);
    return true;
}

namespace {
void Make(X86Context& ctx, uint32_t view, uint32_t neo) {
    const X86Context keep = ctx;
    ctx.esp -= 0x80;
    const uint32_t mgr = kernel::CallGuest(ctx, 0x46D5B, {kMgrSize, 0x284BD4u, 0x18u});  // the game's allocator, as 0x4B22B does
    ctx = keep;
    if (!Ok(mgr)) { LOGI("cam2: no memory for player 2's camera"); return; }
    ctx.esp -= 0x80, ctx.ecx = mgr;
    kernel::CallGuest(ctx, 0x4FDD2, {});
    ctx = keep;
    ctx.esp -= 0x80, ctx.ecx = mgr;
    const uint32_t chase = kernel::CallGuest(ctx, 0x54C97, {0u, 1u, 0u});  // the chase camera
    ctx = keep;
    Out(view + kRec, g_hers, kRecSize);
    Put(g_hers, 0, 0);                              // no script override
    Put(g_hers, 0x44, coop::PlayerEntity(1));
    Put(g_hers, 0x78, mgr);
    g_mgr = mgr, g_for = neo, g_shown = false;
    LOGI("cam2: player 2's camera made: manager %08X, chase mode %08X", mgr, chase);
    Snap(ctx);
}

void UpdateHers(X86Context& ctx) {  // inside player 2's context: her record is in the view object
    if (!g_depth) return;
    Put(static_cast<uint8_t*>(kernel::HostPtr(g_view + kRec)), 0x44, coop::PlayerEntity(1));
    const X86Context keep = ctx;
    ctx.esp -= 0x80, ctx.ecx = g_view + kRec;
    g_updating = true;
    kernel::CallGuest(ctx, 0x4B2F8, {});
    g_updating = false;
    ctx = keep;
    g_shown = true;
    static const bool full = std::getenv("PON_CAM_TRACE") != nullptr;  // test: her whole camera, to be put into single player (PON_CAM_SET)
    static uint32_t fn = 0;
    if (full && fn++ % 30 == 0) {
        std::string v;
        for (int i = 0; i < 16; i++) v += std::to_string(RF(g_view + kRec + 4 + 4 * i)) + ",";
        for (int i = 0; i < 3; i++) v += std::to_string(RF(g_view + kRec + 0x48 + 4 * i)) + ",";
        v += std::to_string(RF(g_view + kRec + 0x64));
        const uint32_t p2 = coop::PlayerEntity(1);
        LOGI("camhers: fc %u at %.2f:%.2f:%.2f face %.4f cam %s", kernel::R32(0x2EEC8C), RF(p2 + 0x70), RF(p2 + 0x74), RF(p2 + 0x78), std::atan2(RF(p2 + 0x68), RF(p2 + 0x60)), v.c_str());
    }
    static const bool log = std::getenv("PON_CAM2_LOG") != nullptr;
    static uint32_t n = 0;
    if (log && n++ % 15 == 0) {
        const uint32_t p2 = coop::PlayerEntity(1), neo = g_for, m = kernel::R32(g_view + kRec + 0x78);
        const auto yaw = [](uint32_t a) { return std::atan2(RF(a + 0x68), RF(a + 0x60)) * 57.29578f; };
        const float ex = RF(g_view + kRec + 0x48), ez = RF(g_view + kRec + 0x50), nx = Flt(g_neos, 0x48), nz = Flt(g_neos, 0x50);
        std::string modes;
        for (uint32_t c = kernel::R32(m), i = 0; Ok(c) && i < 8; c = kernel::R32(c + 0x10), i++) modes += " " + std::to_string(kernel::R32(c + 8));
        LOGI("cam2: tick %u P2 at %.0f %.0f %.0f face %.0f; her eye %.0f %.0f %.0f looks %.0f from %.0f; Neo face %.0f, his camera looks %.0f; cmd %08X stick %.2f %.2f; modes%s",
             kernel::R32(0x2EEC88), RF(p2 + 0x70), RF(p2 + 0x74), RF(p2 + 0x78), yaw(p2), ex, RF(g_view + kRec + 0x4C), ez,
             std::atan2(RF(p2 + 0x78) - ez, RF(p2 + 0x70) - ex) * 57.29578f, std::hypot(RF(p2 + 0x70) - ex, RF(p2 + 0x78) - ez), yaw(neo),
             std::atan2(RF(neo + 0x78) - nz, RF(neo + 0x70) - nx) * 57.29578f, kernel::R32(coop::InputCommand(0)), RF(coop::InputCommand(0) + 0x18), RF(coop::InputCommand(0) + 0x20), modes.c_str());
    }
}
}  // namespace
}  // namespace cam2

// the camera update of a view (thiscall: the record at view +0x234): after player 1's, player 2's
X86_EXTERN_FUNC(__imp__sub_0004B2F8);
X86_FUNC(sub_0004B2F8) {
    const uint32_t rec = ctx.ecx;
    __imp__sub_0004B2F8(ctx, base);
    if (g_updating) return;  // hers
    const uint32_t view = kernel::R32(kMainView);
    // test: PON_CAM_SET="<fc>:<16 matrix>,<3 eye>,<fov>": from that frame on player 1's view is this camera (the single player reference
    // picture for a picture of player 2's half)
    static const char* cs = std::getenv("PON_CAM_SET");
    if (cs && Ok(view) && rec == view + kRec) {
        float f[20];
        bool have = false;
        for (const char* e = cs; e; e = std::strchr(e, '|'), e = e ? e + 1 : e) {  // several, in frame order: "<fc>:...|<fc>:..."
            if (kernel::R32(0x2EEC8C) < uint32_t(std::atoi(e))) break;
            float g[20];
            int n = 0;
            const char* p = std::strchr(e, ':');
            for (p = p ? p + 1 : nullptr; p && n < 20; p = std::strchr(p, ','), p = p ? p + 1 : p) g[n++] = float(std::atof(p));
            if (n == 20) std::memcpy(f, g, sizeof f), have = true;
        }
        if (have) {
            std::memcpy(kernel::HostPtr(rec + 4), f, 64);
            std::memcpy(kernel::HostPtr(rec + 0x48), f + 16, 12);
            std::memcpy(kernel::HostPtr(rec + 0x64), f + 19, 4);
            kernel::W32(view + 0x290, 0);
        }
    }
    static const bool trace = std::getenv("PON_CAM_TRACE") != nullptr;  // test: player 1's camera after every update, any mode
    if (trace && Ok(view) && rec == view + kRec) {
        const uint32_t who = kernel::R32(rec + 0x44);
        if (Ok(who)) LOGI("camtrace: fc %u at %.2f %.2f %.2f eye %.2f %.2f %.2f fwd %.3f %.3f %.3f", kernel::R32(0x2EEC8C), RF(who + 0x70), RF(who + 0x74), RF(who + 0x78),
                          RF(rec + 0x48), RF(rec + 0x4C), RF(rec + 0x50), RF(rec + 4 + 0x20), RF(rec + 4 + 0x24), RF(rec + 4 + 0x28));
    }
    if (!On() || !Ok(view) || rec != view + kRec || !coop::Active() || coop::CutsceneMode()) return;
    const uint32_t neo = coop::PlayerEntity(0), p2 = coop::PlayerEntity(1), gs = kernel::R32(kGs);
    if (!Ok(neo) || !Ok(p2) || !Ok(gs) || !Ok(kernel::R32(p2 + 0x178))) return;
    const X86Context keep = ctx;
    if (!g_mgr || g_for != neo) cam2::Make(ctx, view, neo);
    PonCoopRunAsP2(ctx, cam2::UpdateHers);
    ctx = keep;
}

// the camera modes of a manager are thrown out (level load and end, 0x4470B): hers with Neo's, she gets a new camera in the next level
X86_EXTERN_FUNC(__imp__sub_0004CF2E);
X86_FUNC(sub_0004CF2E) {
    const uint32_t mgr = ctx.ecx, view = kernel::R32(kCurView);
    const bool theirs = On() && g_mgr && mgr != g_mgr && Ok(view) && mgr == kernel::R32(view + 0x2AC);
    __imp__sub_0004CF2E(ctx, base);
    if (!theirs) return;
    const X86Context keep = ctx;
    ctx.esp -= 0x40, ctx.ecx = g_mgr;
    __imp__sub_0004CF2E(ctx, base);
    ctx = keep;
    g_mgr = g_for = 0, g_shown = false;
    LOGI("cam2: the cameras were cleared");
}

// LOCAL (PON) agent/split60: the game's target lock step (0x25708: picks THE player's target, sets the lock state and puts the lock
// camera into the view's manager, which the reticle reads) runs once a tick from the game's own tick (0xB1A7C), outside player 2's
// update: it only ran for player 1, so she had no lock camera and no reticle. Run it again as her, with her command, camera and
// weapons. The lock state [[0x2CF220]+0x1A8] and [0x2EB584] are one for the whole game: hers are swapped in by the
// context swap (coop.cpp LockIn / LockOut).
namespace p2cam { bool IsFallen(int who); }
namespace {
bool g_lock_hers = false;
void LockStepHers(X86Context& ctx) {
    ctx.esp -= 0x80;  // room below the live frame
    kernel::CallGuest(ctx, 0x25708, {});
}
}  // namespace
X86_EXTERN_FUNC(__imp__sub_00025708);
X86_FUNC(sub_00025708) {
    __imp__sub_00025708(ctx, base);
    static const bool off = getenv("PON_P2_NO_LOCKSTEP") != nullptr;  // control runs
    if (off || g_lock_hers || !coop::Active() || !coop::PlayerEntity(1) || p2cam::IsFallen(1)) return;
    // not until she has been in play for a second with her camera made (first tick after her entry: crash in the target pick)
    static uint32_t who = 0, ready = 0;
    if (who != coop::PlayerEntity(1) || !cam2::Ready()) who = coop::PlayerEntity(1), ready = 0;
    if (!cam2::Ready() || ++ready < 30) return;
    const X86Context keep = ctx;
    g_lock_hers = true;
    PonCoopRunAsP2(ctx, LockStepHers);
    g_lock_hers = false;
    ctx = keep;
}

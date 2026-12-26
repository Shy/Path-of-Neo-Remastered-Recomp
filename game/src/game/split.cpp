// LOCAL (PON): split screen for local co-op (research\split_status.md).
//
// How the game draws (measured, PON_SPLIT_LOG): the render 0xA8647 only QUEUES the frame (0 Direct3D draws inside it,
// 1900+ between two renders): each view is made current in [0x2EEC5C] and prepared by 0x41F84 (frustum, projection +0x94,
// view x projection +0x0 from the view matrix +0x238, portal sectors), 0xA82FC queues the scene; the Direct3D draws come
// later in the frame end (the renderer's method 0x161A4F: 0x1602DA, then 0x161208 with the swap), with the camera state as
// it is then. So two cameras in one frame cannot work (a first try drew pass B and pass A from one queue with one camera).
//
// What is done instead (the "two-frame" way of the Shinobi port): frames alternate between the players' views. Player 2's
// view is drawn on frames without a logic tick: the main view's matrix +0x238 is replaced at the frame start
// (PonSplitFrameStart, from the tick hook) and checked again before the render prepares it (0x41F84 from 0xA87F2); the
// whole view object is put back at the frame end (0x161208, hooks.cpp calls PonSplitFrameEnd), so the logic only ever sees
// player 1's camera. The renderer keeps each view's latest picture after the post effects and joins the two under the HUD
// (gpu::g_split_view, Op::Split in render_thread.cpp, D3D12Backend::SplitMark). The logic ticks 30 times a second whatever
// the frame rate, so at 60 frames a second each view is drawn 30 times a second: every tick, in both halves.
//
// PON_SPLIT = 1 / lr (left / right), tb (top / bottom); unset or 0 = off.
// PON_SPLIT_CAM = the second camera until player 2 has one: orbit:<deg> (turned about Neo, default orbit:180),
// yaw:<deg> (turned where it stands), shift:<dx>,<dz> (moved by a world offset), same (the main camera).
#include <algorithm>  // LOCAL (PON) agent/split60
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

#include "app/app.h"
#include "app/coop_settings.h"
#include "coop.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "xdk/hle.h"

namespace p2cam { bool IsFallen(int i);  void Desired(float x, float y, float z); bool Adjust(float& x, float& y, float& z);
void Aim(const float (*p1v)[4], float p1x, float p1y, float p1z, float (*out)[4], float x, float y, float z); }  // LOCAL (PON): p2cam.cpp
extern int g_pon_s60_phase;  // LOCAL (PON) agent/split60 diag: xdk/d3d8.cpp
namespace pon_net { bool Active(); uint32_t Frame(); }  // LOCAL (PON): netplay.cpp
// LOCAL (PON) agent/netdiff: netplay split screen in game frames (see InGameplay); PON_NET_SPLITFIX=0 = the old wall-clock way
static bool NetSplitFix() {
    static const bool on = [] { const char* v = std::getenv("PON_NET_SPLITFIX"); return !(v && *v == '0'); }();
    return on && pon_net::Active();
}

namespace {

constexpr uint32_t kCurView = 0x2EEC5C, kMainView = 0x2EF590, kGame = 0x2EEC54;
constexpr uint32_t kViewSize = 0x4CC, kViewMatrix = 0x238;  // the view object's size (0xA7310 allocates it)
constexpr uint32_t kPrepareRetMain = 0xA87F7;

struct Config {
    int mode = 0;  // 0 off, 1 left / right, 2 top / bottom
    int cam = 0;   // 0 orbit, 1 yaw, 2 same, 3 shift
    float deg = 180.0f, dx = 0, dz = 0;
};

const Config& Cfg() {
    static const Config c = [] {
        Config c;
        const char* v = std::getenv("PON_SPLIT");
        if (v && *v && std::strcmp(v, "0") != 0) c.mode = (std::strcmp(v, "tb") == 0) ? 2 : 1;
        if (const char* k = std::getenv("PON_SPLIT_CAM"); k && *k) {
            std::string s = k;
            if (s.rfind("yaw", 0) == 0) c.cam = 1;
            else if (s == "same") c.cam = 2;
            else if (s.rfind("shift", 0) == 0) c.cam = 3;
            if (auto p = s.find(':'); p != std::string::npos) {
                c.deg = c.dx = float(std::atof(s.c_str() + p + 1));
                if (auto q = s.find(',', p); q != std::string::npos) c.dz = float(std::atof(s.c_str() + q + 1));
            }
        }
        if (c.mode) LOGR("split: %s, second camera %s %.0f deg", c.mode == 2 ? "top / bottom" : "left / right",
                         c.cam == 0 ? "orbit" : c.cam == 1 ? "yaw" : c.cam == 2 ? "same" : "shift", c.deg);
        return c;
    }();
    return c;
}

bool Log() {
    static const bool on = std::getenv("PON_SPLIT_LOG") != nullptr;
    return on;
}

// LOCAL (PON) agent/split60: PON_SPLIT60=1: both views every present (off by default until proven). Otherwise the old alternate frames (player 1 on tick frames,
// player 2 on the frames between, 30 pictures a second per half, smooth_60 off under split).
extern "C" __declspec(dllimport) char* __stdcall GetCommandLineA();  // LOCAL (PON) agent/split60 (kernel32)
bool TwoPassSetting() {
    static const bool on = [] {
        const char* v = std::getenv("PON_SPLIT60");
        // LOCAL (PON) agent/split60: never in netplay / deterministic runs (any --net... argument): player 2's pass sets the
        // actors' "in view" bits the next tick reads, and two-pass is a per-PC setting, so lockstep keeps the alternate frames
        // (agent/online's NetSplitFix rule wins there); pon_net::Active() is tested on every call as well.
        const char* cl = GetCommandLineA();
        const bool net = cl && std::strstr(cl, "--net");
        const bool r = v && *v == '1' && !net;  // OFF by default until proven (s60_v1..v4: a second queue or draw in a frame crashes)
        LOGI("split60: split screen draws %s", r ? "both views every frame" : net ? "the views on alternate frames (netplay)" : "the views on alternate frames (PON_SPLIT60=1 for both views)");
        return r;
    }();
    if (pon_net::Active()) return false;  // LOCAL (PON) agent/split60: netplay (any PON_NET_SPLITFIX) keeps the lockstep views
    return on;
}
bool g_two_pass = false;   // this frame draws both views (set at the frame start)
bool g_in_pass2 = false;   // the extra (player 2) iteration of the main loop is running (its E4 must not swap)
bool g_extra = false;      // route B: this game frame is player 2's extra frame (no logic)
uint32_t g_loop_obj = 0;   // route B: this of the main loop body 0x159438 (the frame object)
uint32_t g_frame_no = 0;   // frames since start (the camera 2 follow steps once a frame)
uint32_t g_pass2_done = 0; // player 2 passes since the last frame start (log)
uint64_t g_pass2_draws = 0; // their draw calls (log)

float RF(uint32_t a) { uint32_t v = kernel::R32(a); float f; std::memcpy(&f, &v, 4); return f; }

// in a level with Neo, no cutscene or film (app::CutsceneActive: letterbox bars / films). The level / game words gpu
// CameraTurn reads (0x376FD0, 0x376EF0) are ETM's and stay 0 in this game.
// LOCAL (PON) agent/netdiff, 3rd lockstep divergence (pu4/pu5, ps3/ps5, t=388-398): app::CutsceneActive() ends 1.5 s of
// WALL CLOCK after the last letterbox bars, so the frame on which the split came on (and with it the 4-frame phase of
// player 2's view) differed by one frame between two PCs. Player 2's view is a real render: its frustum sets the actors'
// "in view" bits (0xB2AD7: player 2's [+0x88] bit 0x40000) that the next frame's logic reads -> the game states split.
// Netplay: the same test in game frames (app::CutsceneFreshMs counts lockstep frames there), the same on every PC.
bool InGameplay() {
    if (coop::CutsceneMode()) return false;  // LOCAL (PON) agent/split60: the script's own word, before the first bars
    if (NetSplitFix() ? app::CutsceneFreshMs() < 1500 : app::CutsceneActive()) return false;
    const uint32_t gs = kernel::R32(kGame);
    // LOCAL (PON) agent/split60: the main menu is a level of its own (19:2): Extras and Movies were drawn in the left half only
    return gs && kernel::R32(gs + 0x144) && !(kernel::R32(gs + 0x120) == 19 && kernel::R32(gs + 0x124) == 2);
}

using M4 = float[4][4];
void Mul(const M4 a, const M4 b, M4 out) {
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) out[r][c] = a[r][0] * b[0][c] + a[r][1] * b[1][c] + a[r][2] * b[2][c] + a[r][3] * b[3][c];
}

void WF(uint32_t a, float f) { uint32_t v; std::memcpy(&v, &f, 4); kernel::W32(a, v); }

// rows: p' = p * M
M4* Translate(M4& m, float x, float y, float z) {
    m[0][0] = 1, m[0][1] = 0, m[0][2] = 0, m[0][3] = 0;
    m[1][0] = 0, m[1][1] = 1, m[1][2] = 0, m[1][3] = 0;
    m[2][0] = 0, m[2][1] = 0, m[2][2] = 1, m[2][3] = 0;
    m[3][0] = x, m[3][1] = y, m[3][2] = z, m[3][3] = 1;
    return &m;
}
// about the world's vertical (y) axis
void TurnY(M4& m, float rad) {
    const float c = std::cos(rad), s = std::sin(rad);
    Translate(m, 0, 0, 0);
    m[0][0] = c, m[0][2] = -s, m[2][0] = s, m[2][2] = c;
}
// W = T(-pivot) * Ry(rad) * T(pivot): turns world points about the vertical line through the pivot
void TurnAbout(M4& w, float px, float py, float pz, float rad) {
    M4 a, r, b, t;
    Translate(a, -px, -py, -pz);
    TurnY(r, rad);
    Translate(b, px, py, pz);
    Mul(a, r, t);
    Mul(t, b, w);
}

// PON_SPLIT_LOG: which rooms each half is drawn from, every 2 s or when the number changes a lot
void RoomLog(const char* half, uint32_t actor, uint32_t view) {
    if (!Log() || !actor || !view) return;
    const uint32_t gs = kernel::R32(kGame), world = gs ? kernel::R32(gs + 0x13C) : 0;
    if (!world) return;
    const uint32_t tab = kernel::R32(world + 0x9C), count = kernel::R32(world + 0x4C), drawn = kernel::R32(view + 0x2E4);
    static uint32_t n[2] = {0, 0}, last[2] = {0, 0};
    const int k = half[0] == 'N' ? 0 : 1;
    if (n[k]++ % 60 && (drawn > last[k] ? drawn - last[k] : last[k] - drawn) < 4) return;
    last[k] = drawn;
    const auto room = [&](uint32_t s) { return s >= tab && (s - tab) / 0xF0 < count ? int((s - tab) / 0xF0) : -1; };
    LOGI("split: rooms: half of %s: stands in %d, camera in %d, %u of %u rooms drawn; at %.0f %.0f %.0f", half, room(kernel::R32(actor + 0x1A0)),
         room(kernel::R32(view + 0x2E8)), drawn, count, RF(actor + 0x70), RF(actor + 0x74), RF(actor + 0x78));
}

// Player 2's camera, made from player 1's (the main view object, before the frame changes it): a world transform W
// moves the camera; the view matrix becomes W^-1 * V (world -> view: undo the move, then player 1's view) and the eye
// +0x27C (read by the portal sector search 0x45ECE) becomes eye * W. The camera's sector +0x290 is cleared, so the
// prepare 0x41F84 finds it again from Neo's sector and position (its own path when +0x290 is 0).
// Fake cameras until player 2 has one: orbit (about Neo), yaw (about the eye), shift (moved by a world offset), same.
void FakeCamera(uint32_t view) {
    Config c = Cfg();
    // LOCAL (PON) agent/split60: player 2's own camera (cam2.cpp), made and moved by the game's camera code
    if (c.cam != 2 && coop::Active() && !std::getenv("PON_SPLIT_CAM") && !p2cam::IsFallen(1) && cam2::Apply(view)) {
        kernel::W32(view + 0x290, 0);  // its room is found again from where she stands
        return;
    }
    // LOCAL (PON): player 2's actor exists: its camera is Neo's, moved by the offset between the two characters
    if (c.cam != 2 && coop::Active() && !std::getenv("PON_SPLIT_CAM")) {
        const uint32_t neo = kernel::R32(kernel::R32(kGame) + 0x144), p2 = coop::PlayerEntity(1);
        if (p2cam::IsFallen(1)) return;  // LOCAL (PON) agent/split60: player 2 is down: her half shows player 1's view
        if (neo && p2) {
            c.cam = 3;
            c.dx = RF(p2 + 0x70) - RF(neo + 0x70), c.dz = RF(p2 + 0x78) - RF(neo + 0x78);
            // camera 2 turns with Trinity's facing relative to Neo's (smoothed), about Neo, then moves to her
            // LOCAL (PON): sign -1: TurnY(rad) maps a facing (cos a, sin a) (x, z) to angle a - rad (rows, p' = p * M), so turning the
            // camera by +d (her yaw - Neo's) turned it the wrong way; walks straight ahead/back (d 0 / 180) hid it, left walks put
            // camera 2 on the side she walks toward (p2cam finding). PON_SPLIT_YAWSIGN=1: the old sign.
            static const float sgn = std::getenv("PON_SPLIT_YAWSIGN") ? float(std::atof(std::getenv("PON_SPLIT_YAWSIGN"))) : -1.0f;
            static float smooth = 0;
            // knocked down: her facing vector is near vertical, the yaw is garbage: keep the last yaw
            const float fl = std::hypot(RF(p2 + 0x40), RF(p2 + 0x48));
            if (!std::getenv("PON_SPLIT_NOYAW")) {
                float d = fl < 0.6f ? smooth : std::atan2(RF(p2 + 0x48), RF(p2 + 0x40)) - std::atan2(RF(neo + 0x48), RF(neo + 0x40));
                while (d > 3.14159265f) d -= 6.2831853f;
                while (d < -3.14159265f) d += 6.2831853f;
                float e = d - smooth;
                while (e > 3.14159265f) e -= 6.2831853f;
                while (e < -3.14159265f) e += 6.2831853f;
                // netplay: one smoothing step per lockstep frame (this can run twice in a frame, and again on a held
                // frame of one PC only; the turned camera feeds the "in view" bits, so it must be the same on both PCs)
                static uint32_t smooth_frame = ~0u;
                if (NetSplitFix()) {
                    if (pon_net::Frame() != smooth_frame) smooth += e * 0.1f;
                    smooth_frame = pon_net::Frame();
                } else if (g_two_pass) {
                    // LOCAL (PON) agent/split60: with both views every frame camera 2 is made once a frame (not on every other
                    // frame): the same 0.1-per-30 Hz follow, as a time constant, and once per frame even if made twice
                    static uint32_t last_frame = ~0u;
                    if (last_frame != g_frame_no) {
                        last_frame = g_frame_no;
                        const double fps = std::max(30.0, app::GameFps());
                        smooth += e * float(1.0 - std::pow(0.9, 30.0 / fps));
                    }
                } else {
                    smooth += e * 0.1f;
                }                c.cam = 5;
                c.deg = sgn * smooth * 57.29578f;
            }
            static uint32_t n = 0;
            if (Log() && n++ % 150 == 0) LOGI("split: camera 2 follows player 2 (offset %.1f, %.1f)", c.dx, c.dz);
        }
    }
    if (c.cam == 2) return;
    M4 v;
    std::memcpy(v, kernel::HostPtr(view + kViewMatrix), sizeof v);
    const float ex = RF(view + 0x27C), ey = RF(view + 0x280), ez = RF(view + 0x284);
    const float rad = c.deg * 3.14159265f / 180.0f;
    M4 w, inv;  // the camera's move and its inverse
    if (c.cam == 5) {  // LOCAL (PON): turn about Neo, then move to player 2
        const uint32_t neo = kernel::R32(kernel::R32(kGame) + 0x144);
        const float px = RF(neo + 0x70), py = RF(neo + 0x74), pz = RF(neo + 0x78);
        M4 t, ti, r, ri;
        TurnAbout(r, px, py, pz, rad);
        TurnAbout(ri, px, py, pz, -rad);
        Translate(t, c.dx, 0, c.dz);
        Translate(ti, -c.dx, 0, -c.dz);
        Mul(r, t, w);
        Mul(ti, ri, inv);
    } else if (c.cam == 3) {
        Translate(w, c.dx, 0, c.dz);
        Translate(inv, -c.dx, 0, -c.dz);
    } else {
        float px = ex, py = ey, pz = ez;
        if (c.cam == 0) {
            const uint32_t neo = kernel::R32(kernel::R32(kGame) + 0x144);
            px = RF(neo + 0x70), py = RF(neo + 0x74), pz = RF(neo + 0x78);
        }
        TurnAbout(w, px, py, pz, rad);
        TurnAbout(inv, px, py, pz, -rad);
    }
    if (c.cam == 5 || c.cam == 3) {  // LOCAL (PON): camera 2 collision (p2cam.cpp): pull the eye in toward player 2's head
        float ex2 = ex * w[0][0] + ey * w[1][0] + ez * w[2][0] + w[3][0];
        float ey2 = ex * w[0][1] + ey * w[1][1] + ez * w[2][1] + w[3][1];
        float ez2 = ex * w[0][2] + ey * w[1][2] + ez * w[2][2] + w[3][2];
        const float ox = ex2, oy = ey2, oz = ez2;
        p2cam::Desired(ex2, ey2, ez2);
        if (p2cam::Adjust(ex2, ey2, ez2)) {
            M4 t, ti, w2, inv2;
            Translate(t, ex2 - ox, ey2 - oy, ez2 - oz);
            Translate(ti, ox - ex2, oy - ey2, oz - ez2);
            Mul(w, t, w2);
            Mul(ti, inv, inv2);
            std::memcpy(w, w2, sizeof w);
            std::memcpy(inv, inv2, sizeof inv);
        }
    }
    M4 out;
    Mul(inv, v, out);
    if (c.cam == 5 || c.cam == 3) {  // LOCAL (PON): a pulled-in camera 2 turns toward player 2 so she stays in frame (p2cam.cpp)
        const float ax = ex * w[0][0] + ey * w[1][0] + ez * w[2][0] + w[3][0];
        const float ay = ex * w[0][1] + ey * w[1][1] + ez * w[2][1] + w[3][1];
        const float az = ex * w[0][2] + ey * w[1][2] + ez * w[2][2] + w[3][2];
        p2cam::Aim(v, ex, ey, ez, out, ax, ay, az);
    }
    std::memcpy(kernel::HostPtr(view + kViewMatrix), out, sizeof out);
    const float nx = ex * w[0][0] + ey * w[1][0] + ez * w[2][0] + w[3][0];
    const float ny = ex * w[0][1] + ey * w[1][1] + ez * w[2][1] + w[3][1];
    const float nz = ex * w[0][2] + ey * w[1][2] + ez * w[2][2] + w[3][2];
    WF(view + 0x27C, nx), WF(view + 0x280, ny), WF(view + 0x284, nz);
    kernel::W32(view + 0x290, 0);
    static uint32_t n = 0;
    if (Log() && n++ % 300 == 0) {
        // check: the eye from the new matrix (rows 0..2 orthonormal: eye = -t * R^T) must equal the moved eye
        const float mx = -(out[3][0] * out[0][0] + out[3][1] * out[0][1] + out[3][2] * out[0][2]);
        const float my = -(out[3][0] * out[1][0] + out[3][1] * out[1][1] + out[3][2] * out[1][2]);
        const float mz = -(out[3][0] * out[2][0] + out[3][1] * out[2][1] + out[3][2] * out[2][2]);
        LOGI("split: eye %.1f %.1f %.1f -> %.1f %.1f %.1f (from the matrix %.1f %.1f %.1f)", ex, ey, ez, nx, ny, nz, mx, my, mz);
    }
}

uint32_t g_saved_view = 0;      // the main view object changed for player 2's frame (put back at the frame end)
uint8_t g_saved[kViewSize];
float g_written[16];            // the view matrix put in for player 2
int g_view = -1;                // this frame's view: -1 off, 0 player 1, 1 player 2
int g_since_b = 0;              // frames since player 2's view was last drawn

// LOCAL (PON) agent/split60: which half is drawn with player 2's camera: hers, and Neo's too while he is down
bool Cam2(int view) { return view == 1 || (view == 0 && p2cam::IsFallen(0)); }

void ApplyCamera(uint32_t main) {
    if (!g_saved_view) {
        std::memcpy(g_saved, kernel::HostPtr(main), kViewSize);
        g_saved_view = main;
    }
    // from player 1's matrix as the frame started, never from one already turned
    std::memcpy(kernel::HostPtr(main + kViewMatrix), g_saved + kViewMatrix, sizeof g_written);
    // LOCAL (PON): the eye too (+0x27C, 12 bytes): a second ApplyCamera in the frame (0x41F84) moved the already moved eye again
    // (log 'split: eye A -> B (from the matrix C)' with B != C; camera 2 collision got a wrong wanted eye every other call)
    std::memcpy(kernel::HostPtr(main + 0x27C), g_saved + 0x27C, 12);
    FakeCamera(main);
    std::memcpy(g_written, kernel::HostPtr(main + kViewMatrix), sizeof g_written);
}

}  // namespace

// hooks.cpp sub_00040D80, once a frame right after the tick count (before the frame's logic, queueing and draws).
// Player 2's view is drawn on frames without a logic tick (at 60 fps every other frame), so the logic never sees its
// camera; its view matrix goes in here, before anything of the frame reads the camera (the world's portal sectors are
// chosen before the render: putting the matrix in only at the render's prepare left parts of the world undrawn).
// If no frame without a tick came for 3 frames (the game below 60 fps), a tick frame is drawn for player 2, its matrix
// put in only at the render's prepare (the logic keeps player 1's camera).
void PonSplitFrameStart(bool tick) {
    Config c = Cfg();
    // LOCAL (PON): local co-op with player 2 driven turns the split on by itself (coop_split: side by side / top bottom)
    if (!c.mode && coop::Active()) c.mode = app::coop::Get().split == app::coop::kTopBottom ? 2 : 1;
    const bool on = c.mode && InGameplay();
    // LOCAL (PON) agent/split60: the session flag (app.h SplitSession: no temporal upscaler / frame generation under split), from the
    // split setting alone, not the per-frame "on" (menus and cutscenes would switch the render scale back and forth)
    app::g_split_session.store(c.mode != 0, std::memory_order_relaxed);
    int view = -1;
    g_frame_no++;
    // LOCAL (PON) agent/split60: both views every present (route B, sub_00044A41 below): the extra frame draws player 2's view,
    // the normal frame player 1's. Never in netplay (lockstep rules: NetSplitFix below, TwoPassSetting is off with --net).
    if (!g_extra) g_two_pass = on && !NetSplitFix() && TwoPassSetting();  // decided on the normal frames; the extra frame follows it
    gpu::g_split_two_pass.store(g_two_pass, std::memory_order_relaxed);
    if (g_extra) {  // route B: her frame (no tick), her camera from the frame start
        view = on ? 1 : -1;
        const uint32_t main = kernel::R32(kMainView);
        static const bool nocam = std::getenv("PON_S60_NOCAM") != nullptr;  // s60diag: her frame with player 1's camera
        if (on && main && !nocam) ApplyCamera(main);
    } else if (on && NetSplitFix()) {
        // netplay: the view from the lockstep frame number (every 4th frame, as the old count gave at one tick a frame), never
        // from this PC's history: a frame one PC holds (netdc stall: the same frame number) repeats that frame's view
        // and its matrix goes in only at the render's prepare (0x41F84 below), as on a tick frame: a held frame must draw
        // exactly as the real one did (the frame start's portal sectors would differ), so its "in view" bits stay the same
        // agent/mp: every 2nd frame (was every 4th: player 2's half at 7.5 fps, player 1's at 22.5). Netplay runs one tick a
        // frame at 30, so each half now updates 15 times a second. PON_NET_SPLIT_EVERY=4 = the old rate (test knob: it must
        // be the same on both PCs, the view decides the actors' "in view" bits the logic reads).
        static const uint32_t every = [] { const char* v = std::getenv("PON_NET_SPLIT_EVERY"); const int n = v ? std::atoi(v) : 2; return uint32_t(n >= 2 && n <= 8 ? n : 2); }();
        view = (pon_net::Frame() % every == every - 1) ? 1 : 0;
        g_since_b = 0;
    } else if (g_two_pass) {
        view = 0;        g_since_b = 0;
    } else if (on) {
        view = (!tick || g_since_b >= 3) ? 1 : 0;
        g_since_b = view == 1 ? 0 : g_since_b + 1;
        const uint32_t main = kernel::R32(kMainView);
        if (Cam2(view) && !tick && main) ApplyCamera(main);
    } else {
        g_since_b = 0;
    }
    g_view = view;
    // LOCAL (PON) agent/split60: test PON_YAWLOG=1: the direction each player's camera looks: player 1's from the view as the logic left
    // it (frames drawn for him), player 2's from her own record
    if (static const bool yaw = std::getenv("PON_YAWLOG") != nullptr; yaw && view >= 0) {
        const uint32_t mv = kernel::R32(kMainView);
        float m[16], h[16];
        if (mv && cam2::Matrix(h)) {
            if (view == 0) std::memcpy(m, kernel::HostPtr(mv + kViewMatrix), sizeof m), LOGI("yaw: P1 %.5f eye %.2f %.2f", std::atan2(m[2], m[10]), RF(mv + 0x27C), RF(mv + 0x284));
            LOGI("yaw: P2 %.5f", std::atan2(h[2], h[10]));
        }
    }
    if (g_two_pass && Log()) {  // LOCAL (PON) agent/split60 diag: the main view's eye per frame kind
        static uint32_t dn = 0;
        const uint32_t mv = kernel::R32(kMainView);
        if (mv && dn++ % 97 < 4) {
            float e[3];
            std::memcpy(e, kernel::HostPtr(mv + 0x27C), 12);
            LOGI("s60diag: extra %d tick %d view %d eye %.1f %.1f %.1f saved %d", int(g_extra), int(tick), view, e[0], e[1], e[2], int(g_saved_view != 0));
        }
    }
    {  // LOCAL (PON): logic ticks per second while split is on (must hold 30), frames per second, views drawn
        static uint64_t t0 = 0, ticks = 0, frames = 0, v1 = 0;
        static uint64_t d0 = 0, p2d = 0;  // LOCAL (PON) agent/split60: draw calls at the window start, player 2 pass draws
        const auto ms = [] { return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); };
        // LOCAL (PON) agent/split60: PON_DRAWLOG=1 also logs draws per frame with split off (single-player comparison)
        static const bool drawlog = std::getenv("PON_DRAWLOG") != nullptr;
        if (view >= 0 || drawlog) {
            if (!t0) t0 = ms(), d0 = gpu::g_title_draws.load(std::memory_order_relaxed);
            ticks += tick, frames++, v1 += view == 1;
            v1 += g_pass2_done, g_pass2_done = 0;  // LOCAL (PON) agent/split60: player 2 passes drawn since the last frame start
            p2d += g_pass2_draws, g_pass2_draws = 0;
            const uint64_t now = ms();
            if (now - t0 >= 5000) {
                const uint64_t d = gpu::g_title_draws.load(std::memory_order_relaxed);
                LOGI("split: ticks %.1f/s, frames %.1f/s, player 2 views %.1f/s (over %.1f s); draws %.0f/frame, player 2 pass %.0f/frame, view %d, two-pass %d",
                     ticks * 1000.0 / (now - t0), frames * 1000.0 / (now - t0), v1 * 1000.0 / (now - t0), (now - t0) / 1000.0,
                     frames ? double(d - d0) / frames : 0.0, frames ? double(p2d) / frames : 0.0, view, int(g_two_pass));
                t0 = now, ticks = frames = v1 = p2d = 0, d0 = d;
            }
        } else {
            t0 = 0, ticks = frames = v1 = p2d = 0;
        }
    }
    gpu::g_split_layout.store(c.mode == 2 ? 1u : 0u, std::memory_order_relaxed);
    const int was = gpu::g_split_view.exchange(view, std::memory_order_relaxed);
    if (Log() && (was < 0) != (view < 0)) LOGI("split: %s", view < 0 ? "off (menu, cutscene or no Neo)" : "on");
}

// hooks.cpp, after the frame end 0x161208 (the frame's draws and swap are done): the main view object as the logic had it
void PonSplitFrameEnd() {
    if (g_pon_s60_phase == 6) g_pon_s60_phase = 7;  // LOCAL (PON) agent/split60 diag: the normal body after its present
    if (!g_saved_view) return;
    std::memcpy(kernel::HostPtr(g_saved_view), g_saved, kViewSize);
    g_saved_view = 0;
}

// 0x41F84: prepare the current view (frustum, projection, view x projection, portal sectors). From 0xA87F2 it is the
// main view's, right before the main scene is queued: player 2's matrix is made sure of (put in if the frame start
// could not, or if something rebuilt the matrix since).
X86_EXTERN_FUNC(__imp__sub_00041F84);
X86_FUNC(sub_00041F84) {
    if (g_two_pass && Log() && kernel::R32(ctx.esp) == kPrepareRetMain) {  // s60diag: the eye the main scene is prepared with
        static uint32_t pn = 0;
        const uint32_t cv = kernel::R32(kCurView), mv = kernel::R32(kMainView);
        if (cv && pn++ % 97 < 4) {
            float e[3];
            std::memcpy(e, kernel::HostPtr(cv + 0x27C), 12);
            float m[4][4];
            std::memcpy(m, kernel::HostPtr(cv + kViewMatrix), sizeof m);
            const float mx = -(m[3][0] * m[0][0] + m[3][1] * m[0][1] + m[3][2] * m[0][2]);
            const float my = -(m[3][0] * m[1][0] + m[3][1] * m[1][1] + m[3][2] * m[1][2]);
            const float mz = -(m[3][0] * m[2][0] + m[3][1] * m[2][1] + m[3][2] * m[2][2]);
            LOGI("s60diag: prepare extra %d view %d cur %08X main %08X eye %.1f %.1f %.1f matrix eye %.1f %.1f %.1f", int(g_extra), g_view, cv, mv, e[0], e[1], e[2], mx, my, mz);
        }
    }
    if (Cam2(g_view) && kernel::R32(ctx.esp) == kPrepareRetMain) {
        const uint32_t main = kernel::R32(kCurView);
        if (main && (!g_saved_view || std::memcmp(kernel::HostPtr(main + kViewMatrix), g_written, sizeof g_written) != 0)) {
            static uint32_t n = 0;
            if (Log() && g_saved_view && n++ < 8) LOGI("split: the view matrix was rebuilt during the frame: put in again");
            ApplyCamera(main);
        }
        // LOCAL (PON) agent/split60: point 4 of the user's report (25 Dec): the rooms of HER half. The prepare takes the room to start from
        // (+0x1A0), the line to the eye (+0xF0), the outdoor flag (0x45DB0) and the room that is always drawn (0x42156) from THE player
        // [gs+0x144]: with Neo far away her half lost the world around her. For this one call THE player is player 2, and the camera's own
        // room is cleared, so the game searches from her room exactly as it does for Neo. PON_SPLIT_SECTOR=0: the old way.
        static const bool old = [] { const char* v = std::getenv("PON_SPLIT_SECTOR"); return v && v[0] == '0'; }();
        const uint32_t gs = kernel::R32(kGame), p2 = coop::PlayerEntity(1), neo = gs ? kernel::R32(gs + 0x144) : 0;
        if (main && g_saved_view && !old && coop::Active() && neo && p2 && kernel::R32(p2 + 0x1A0) && !std::getenv("PON_SPLIT_CAM")) {
            kernel::W32(main + 0x290, 0);
            kernel::W32(gs + 0x144, p2);
            __imp__sub_00041F84(ctx, base);
            kernel::W32(gs + 0x144, neo);
            RoomLog("player 2", p2, main);
            return;
        }
        if (main) {
            __imp__sub_00041F84(ctx, base);
            RoomLog("player 2 (old search)", p2, main);
            return;
        }
    }
    const bool neo_half = g_view == 0 && kernel::R32(ctx.esp) == kPrepareRetMain;
    __imp__sub_00041F84(ctx, base);
    if (neo_half) RoomLog("Neo", coop::PlayerEntity(0), kernel::R32(kCurView));
}

// LOCAL (PON) agent/split60: 0xA8647 = the frame's render (after the logic). Its FIRST prepare (0xA866E, then 0x15F444) puts
// the matrix the whole frame is drawn with into the scene's table; the second (0xA87F2) only picks the portal sectors and
// queues. On a tick frame (every netplay frame; local below 60 fps) camera 2 went in at the second one, so player 2's half
// showed camera 2's rooms through PLAYER 1's camera: Neo, the world mostly black. Now camera 2 goes in before the first.
// The logic of the frame is done here, so it still never sees camera 2. PON_SPLIT_EARLYCAM=0: the old way.
// Called by netdiff.cpp sub_000A8647, before the game's function.
void PonSplitRenderStart() {
    static const bool early = [] { const char* v = std::getenv("PON_SPLIT_EARLYCAM"); return !(v && *v == '0'); }();
    if (early && Cam2(g_view) && !g_saved_view) {
        if (const uint32_t main = kernel::R32(kCurView)) ApplyCamera(main);
    }
}

// LOCAL (PON) agent/split60: BOTH VIEWS EVERY FRAME (route B: two game frames per present).
// Found (s60_probe runs, guest stack sampled at the D3D draws): the frame 0x15B7F1 (main loop vtable +0x10) queues the scene
// in its logic part (0xA8647 resets + refills the queue) and draws it in its tail (0x15B290, layers via 0x157966 -> 0x15F134 ->
// renderer +0x94), then the HUD. A second queue or draw inside one frame crashes the frame end (s60_v1..v4), so player 2's
// view gets a whole game frame of its own: the main loop body 0x159438 runs twice per present.
//   1. extra iteration (g_extra): the game's skip-swap byte [0x32C539] makes its E4 (0x161A4F -> 0x161208) end without the
//      blank wait, swap or next-frame setup, and hooks.cpp skips the host's frame-end bookkeeping (PonSplitPass2): no present.
//      Its tick count is forced to 0 (hooks.cpp TickCount, as the settings menu does: no logic, scales 0), its view is 1
//      (her camera from the frame start, as on the alternate frames) and the frame draws her view; the renderer stashes it.
//   2. normal iteration: E4 presents (the renderer joined player 1's newest picture with hers under the HUD), then player 1's
//      frame (view 0) with the game's own tick decision; its frame end puts the view object back.
// Each present shows both views drawn since the last one. PON_SPLIT60=1 turns it on (default off until proven).
constexpr uint32_t kSkipSwap = 0x32C539;
constexpr uint32_t kFrameNo = 0x2EEC88;
// The outer frame loop (0x44F66 / 0x44F86) calls 0x44A41 (tick count 0x40D80 -> PonSplitFrameStart, logic, the queue 0xA8647)
// and then the main loop body 0x159438 (E4 = present of the frame before, the frame 0x15B7F1 = draw of the queue + HUD, E8).
// s60_rb2..rb4: a body alone (no 0x44A41) drew player 1's camera, so the extra frame is a whole one: 0x44A41 with the tick
// forced to 0 (hooks.cpp TickCount) and view 1 (PonSplitFrameStart puts her camera in, as the alternate frames do), then the
// body's lock, E4 without the swap, the frame, E8, unlock (the whole body twice crashed in 0x1593E3, s60_rb1).
//
// Found 2026-12-24 (PON_S60_DRAWDIAG): the wrong camera in the left half. The scene object ([0x374E28], vtable 0x2ACDBC, this of the
// main loop body) keeps a table of view matrices for the queued draws: +0xCC + 64 * index, count +0x15ECC; 0x15F444 (from the
// render 0xA8647) adds the frame's view x projection and the level's draws use index 0. The count and every layer's queue are
// emptied by the scene's "begin" 0x157BCA (vtable +4), which the outer loop calls ONCE (0x44EDA -> 0x177ED5), before 0x44A41. So
// player 1's frame was queued behind player 2's and drew with her matrix at index 0. The extra frame now ends as the body does
// (0x16F7ED, 0x1797A2: two more lists emptied) and begins the scene again for player 1.
// The begin also moves last frame's matrices (+0x2AFD8, +0x2B018, copies at 0x3679A0 / 0x3679E0) and steps a fade (0x326F50):
// each view keeps its own matrices and the fade steps once a present.
constexpr uint32_t kScenePrev = 0x2AFD8, kPrevCopy = 0x3679A0, kPrevDirty = 0x2E209C, kSceneFade = 0x326F50, kSceneVP = 0x2AED4;
struct PrevViews { uint8_t m[0x80]; };  // the last frame's view x projection and the one before
X86_EXTERN_FUNC(__imp__sub_00044A41);
X86_FUNC(sub_00044A41) {
    if (g_two_pass && !g_extra && g_loop_obj) {
        const uint32_t scene = g_loop_obj;
        static PrevViews hers;
        static uint32_t hers_frame = 0;  // g_frame_no of her last frame: older ones are of another place
        PrevViews p1s;
        const auto put_prev = [&](const PrevViews& v) {
            std::memcpy(kernel::HostPtr(scene + kScenePrev), v.m, sizeof v.m);
            std::memcpy(kernel::HostPtr(kPrevCopy), v.m, sizeof v.m);
            kernel::W32(kPrevDirty, 1);
        };
        std::memcpy(p1s.m, kernel::HostPtr(scene + kScenePrev), sizeof p1s.m);
        const uint32_t fade = kernel::R32(kSceneFade);
        if (hers_frame && g_frame_no - hers_frame < 8) put_prev(hers);
        const uint32_t self_ecx = ctx.ecx;
        g_extra = true;
        g_in_pass2 = true;
        // The frame number [0x2EEC88] (the outer loop adds 1 after each body) stamps what was queued / prepared this frame
        // (+0x1BC == frame): with one number for both frames player 1's frame reused her queued views (s60_rb6: both halves
        // her camera). Her frame gets a number of its own, far from the real ones; the real count is put back after.
        const uint32_t frame_no = kernel::R32(kFrameNo);
        kernel::W32(kFrameNo, frame_no ^ 0x40000000u);
        // her frame's logic part: no tick, her camera, her queue. Through CallGuest (own return address): a second direct
        // __imp__ call would run with esp 4 off, as the first one's ret popped the caller's return address (s60_rb5 crash)
        g_pon_s60_phase = 1;
        kernel::CallGuest(ctx, 0x44A41, {});
        const uint32_t loop = kernel::R32(0x30FDE8), rend = kernel::R32(0x3282D8), game = kernel::R32(0x2EEC54);
        const uint32_t body = g_loop_obj;
        if (body && loop && rend && game && !(kernel::R32(game) & 0x2000) && g_view == 1) {
            ctx.ecx = loop;
            if (kernel::CallGuest(ctx, 0x16AACE, {1u}) & 0xFF) {
                *static_cast<uint8_t*>(kernel::HostPtr(kSkipSwap)) = 1;
                ctx.ecx = rend;
                g_pon_s60_phase = 2;
                kernel::CallGuest(ctx, kernel::R32(kernel::R32(rend) + 0xE4), {});
                *static_cast<uint8_t*>(kernel::HostPtr(kSkipSwap)) = 0;  // 0x161208 clears it; never left set
                ctx.ecx = body;
                g_pon_s60_phase = 3;
                kernel::CallGuest(ctx, kernel::R32(kernel::R32(body) + 0x10), {});
                ctx.ecx = rend;
                g_pon_s60_phase = 4;
                kernel::CallGuest(ctx, kernel::R32(kernel::R32(rend) + 0xE8), {});
                ctx.ecx = loop;
                kernel::CallGuest(ctx, 0x16AB06, {1u});
                g_pass2_done++;
            }
        }
        std::memcpy(hers.m + 0x40, kernel::HostPtr(scene + kScenePrev), 0x40);
        std::memcpy(hers.m, kernel::HostPtr(scene + kSceneVP), 0x40);
        hers_frame = g_frame_no;
        PonSplitFrameEnd();  // the view object as the logic has it
        kernel::W32(kFrameNo, frame_no);
        // a clean scene for player 1's frame (see above)
        kernel::CallGuest(ctx, 0x16F7ED, {});
        kernel::CallGuest(ctx, 0x1797A2, {});
        ctx.ecx = scene;
        kernel::CallGuest(ctx, kernel::R32(kernel::R32(scene) + 4), {});
        put_prev(p1s);
        kernel::W32(kSceneFade, fade);
        g_in_pass2 = false;
        g_extra = false;
        ctx.ecx = self_ecx;
    }
    g_pon_s60_phase = 5;
    __imp__sub_00044A41(ctx, base);
}
// the main loop body's object (this of 0x159438), for the extra frame
// LOCAL (PON) agent/objsmooth: 0x159438 is hooked in objsmooth.cpp, which calls this first
void PonSplitDrawStart(uint32_t loop_obj) {
    g_loop_obj = loop_obj;
    g_pon_s60_phase = 6;
}
// hooks.cpp sub_00161208: the frame end of player 2's pass (no swap): skip the host's frame-end bookkeeping
bool PonSplitPass2() { return g_in_pass2; }
// hooks.cpp TickCount: the extra frame of a two-view present runs no logic
bool PonSplitExtraFrame() { return g_extra; }

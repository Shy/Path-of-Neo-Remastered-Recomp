// LOCAL (PON) agent/objsmooth: interpolation inside the engine (research/log_objsmooth.md). Off by default.
// The logic runs 30 ticks a second. For each presented frame the camera, the props' matrices and the characters' skin palettes
// are set to a point between the last two ticks (alpha, hooks.cpp TickCount -> app::SmoothNoteFrame), the game's own code queues
// and draws them, and the tick's values are put back before the logic runs again.
//   PON_ENGINE_SMOOTH=1        camera + characters + props; =cam, =neo (camera + Neo), =chars (camera + characters): parts of it
//   PON_OBJS_LOG=1             logs\objs[-instance].csv: one row a frame (works with the feature off too: the baseline)
//   PON_OBJS_WATCH=1           which fields of the actors / bodies / view the queue and draw code writes (tick and other frames)
// What stays on the tick's camera: the actors' visible test and pose computation (0xB2CD0), because they write logic state.
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "xdk/hle.h"
#include "kernel/memory.h"

namespace pon_net { bool Active(); }  // netplay.cpp
namespace pon_netdiff { void ViewWatchHook(X86Context& ctx, const char* name, bool after); }  // netdiff.cpp

namespace {
constexpr uint32_t kGame = 0x2EEC54, kCurView = 0x2EEC5C, kViewSize = 0x4CC;
constexpr uint32_t kView = 0x238, kEye = 0x27C, kProj = 0x94, kFov = 0x298;
constexpr uint32_t kRetMainScene = 0xA867A;  // 0x15F444 called from the render for the main view

uint32_t U(uint32_t a) { return kernel::R32(a); }
float F(uint32_t a) { const uint32_t v = U(a); float f; std::memcpy(&f, &v, 4); return f; }
bool Ptr(uint32_t p) { return (p >= 0x10000 && p < 0x04000000) || (p >= 0x80000000u && p < mem::PhysicalEnd()); }
void Get(uint32_t a, void* p, size_t n) { std::memcpy(p, kernel::HostPtr(a), n); }
void Put(uint32_t a, const void* p, size_t n) { std::memcpy(kernel::HostPtr(a), p, n); }
double Us() {
    static const double k = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return 1e6 / double(f.QuadPart); }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * k;
}

int Mode() { return app::EngineSmoothMode(); }  // 0 off, 1 camera, 2 + Neo, 3 + characters, 4 + props
bool EnvOn(const char* n) { const char* v = std::getenv(n); return v && *v && *v != '0'; }
bool LogOn() { static const bool on = EnvOn("PON_OBJS_LOG"); return on; }
bool WatchOn() { static const bool on = EnvOn("PON_OBJS_WATCH"); return on; }

// ---- in-place writes, put back after the frame's draws ----------------------------------------------------------------
struct Patch { uint32_t addr, size, at; };
std::vector<Patch> g_patch;
std::vector<uint8_t> g_old, g_new;
uint64_t g_clobbered = 0;  // bytes ranges somebody else wrote while ours were in: the design's assumption, counted
void Write(uint32_t addr, const void* p, uint32_t n) {
    const uint32_t at = uint32_t(g_old.size());
    g_patch.push_back({addr, n, at});
    g_old.resize(at + n), g_new.resize(at + n);
    Get(addr, &g_old[at], n);
    std::memcpy(&g_new[at], p, n);
    Put(addr, p, n);
}
void Restore() {
    for (size_t i = g_patch.size(); i-- > 0;) {
        const Patch& p = g_patch[i];
        bool hit = false;
        for (uint32_t o = 0; o + 4 <= p.size; o += 4) {  // a dword changed since keeps its new value
            uint32_t now = U(p.addr + o), ours, old;
            std::memcpy(&ours, &g_new[p.at + o], 4);
            std::memcpy(&old, &g_old[p.at + o], 4);
            if (now == ours) kernel::W32(p.addr + o, old);
            else hit = true;
        }
        if (hit && g_clobbered++ < 10) LOGI("objs: %08X (%u bytes) was written by the game while interpolated", p.addr, p.size);
    }
    g_patch.clear(), g_old.clear(), g_new.clear();
}

// ---- the camera ---------------------------------------------------------------------------------------------------------
struct Cam { float v[16], eye[3], proj[16], fov; };
void ForgetExtra();
Cam g_prev{}, g_cur{}, g_shown{};
bool g_have_prev = false, g_have_cur = false, g_cut = false, g_blend = false;
bool g_ticked = false, g_tick_seen = false;
float g_alpha = 1.0f, g_move_ema = 0;
uint64_t g_backs = 0;
uint64_t g_frames = 0, g_cuts = 0, g_cam_off_tick = 0;

Cam ReadCam(uint32_t view) {
    Cam c;
    Get(view + kView, c.v, 64), Get(view + kEye, c.eye, 12), Get(view + kProj, c.proj, 64);
    c.fov = F(view + kFov);
    return c;
}
struct Q { float x, y, z, w; };
Q ToQ(const float* m) {  // the rotation of a 4x4 row matrix
    const float t = m[0] + m[5] + m[10];
    Q q;
    if (t > 0) { const float s = std::sqrt(t + 1) * 2; q = {(m[6] - m[9]) / s, (m[8] - m[2]) / s, (m[1] - m[4]) / s, s / 4}; }
    else if (m[0] > m[5] && m[0] > m[10]) { const float s = std::sqrt(std::max(1e-9f, 1 + m[0] - m[5] - m[10])) * 2; q = {s / 4, (m[1] + m[4]) / s, (m[8] + m[2]) / s, (m[6] - m[9]) / s}; }
    else if (m[5] > m[10]) { const float s = std::sqrt(std::max(1e-9f, 1 + m[5] - m[0] - m[10])) * 2; q = {(m[1] + m[4]) / s, s / 4, (m[6] + m[9]) / s, (m[8] - m[2]) / s}; }
    else { const float s = std::sqrt(std::max(1e-9f, 1 + m[10] - m[0] - m[5])) * 2; q = {(m[8] + m[2]) / s, (m[6] + m[9]) / s, s / 4, (m[1] - m[4]) / s}; }
    return q;
}
float Dot(const Q& a, const Q& b) { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; }
Q Slerp(Q p, const Q& q, float t) {
    float d = Dot(p, q);
    if (d < 0) p = {-p.x, -p.y, -p.z, -p.w}, d = -d;
    float wa = 1 - t, wb = t;
    if (d < 0.9995f) { const float th = std::acos(std::min(d, 1.0f)), s = std::sin(th); wa = std::sin((1 - t) * th) / s, wb = std::sin(t * th) / s; }
    const Q r{p.x * wa + q.x * wb, p.y * wa + q.y * wb, p.z * wa + q.z * wb, p.w * wa + q.w * wb};
    const float n = 1 / std::sqrt(Dot(r, r));
    return {r.x * n, r.y * n, r.z * n, r.w * n};
}
void FromQ(const Q& r, float* m) {  // the 3x3 part of a 4x4 row matrix
    m[0] = 1 - 2 * (r.y * r.y + r.z * r.z), m[1] = 2 * (r.x * r.y + r.w * r.z), m[2] = 2 * (r.x * r.z - r.w * r.y);
    m[4] = 2 * (r.x * r.y - r.w * r.z), m[5] = 1 - 2 * (r.x * r.x + r.z * r.z), m[6] = 2 * (r.y * r.z + r.w * r.x);
    m[8] = 2 * (r.x * r.z + r.w * r.y), m[9] = 2 * (r.y * r.z - r.w * r.x), m[10] = 1 - 2 * (r.x * r.x + r.y * r.y);
}
float Degrees(const Q& a, const Q& b) { return 2 * std::acos(std::min(1.0f, std::fabs(Dot(a, b)))) * 57.29578f; }
Cam Between(const Cam& a, const Cam& b, float t) {
    Cam c = b;
    FromQ(Slerp(ToQ(a.v), ToQ(b.v), t), c.v);
    for (int i = 0; i < 3; i++) c.eye[i] = a.eye[i] + (b.eye[i] - a.eye[i]) * t;
    // the translation from the matrices' own eyes (a shake is in the matrix, not in +0x27C)
    float ea[3], eb[3], e[3];
    for (int i = 0; i < 3; i++) {
        ea[i] = -(a.v[12] * a.v[i * 4] + a.v[13] * a.v[i * 4 + 1] + a.v[14] * a.v[i * 4 + 2]);
        eb[i] = -(b.v[12] * b.v[i * 4] + b.v[13] * b.v[i * 4 + 1] + b.v[14] * b.v[i * 4 + 2]);
        e[i] = ea[i] + (eb[i] - ea[i]) * t;
    }
    for (int j = 0; j < 3; j++) c.v[12 + j] = -(e[0] * c.v[j] + e[1] * c.v[4 + j] + e[2] * c.v[8 + j]);
    for (int i = 0; i < 16; i++) c.proj[i] = a.proj[i] + (b.proj[i] - a.proj[i]) * t;
    c.fov = a.fov + (b.fov - a.fov) * t;
    return c;
}
bool g_cut_ahead = false;
float g_cam_dir[3] = {};
float g_cam_deg = 0, g_cam_move = 0;  // the camera's last tick
uint32_t g_cut_tick = 0;              // the last cut (g_tick)
bool IsCut(const Cam& a, const Cam& b, bool peek = false) {
    const float d = std::fabs(Dot(ToQ(a.v), ToQ(b.v)));
    const float deg = 2 * std::acos(std::min(1.0f, d)) * 57.29578f;
    const float move = std::hypot(b.eye[0] - a.eye[0], b.eye[1] - a.eye[1], b.eye[2] - a.eye[2]);
    // a fast dolly (7:0's intro: up to 700 units and 50% FOV in a tick, under 2 degrees) is no cut: real ones there turn or move more
    const float most = std::max(100 + 4 * g_move_ema, deg < 3 ? 800.0f : 0.0f);
    // a steady flight at any speed is no cut either: 3:0's intro falls out of the sky at 4158 units a tick, each tick a little slower, same direction
    const float dir[3] = {b.eye[0] - a.eye[0], b.eye[1] - a.eye[1], b.eye[2] - a.eye[2]};
    const float along = dir[0] * g_cam_dir[0] + dir[1] * g_cam_dir[1] + dir[2] * g_cam_dir[2];
    const bool steady = deg < 3 && move < 2 * g_cam_move && move > 0.3f * g_cam_move && along > 0.95f * move * g_cam_move;
    // a sudden one: out of line with the tick before. 15:0's intro changes the shot by 14.9 degrees and 77 units (tick 539) from a camera at rest;
    // in play on 15:0 and 7:0 (stick turns, runs, the intro's dolly) nothing came near this (scripts\obj_cams.py)
    const bool sudden = (deg > 10 && deg > 4 * g_cam_deg + 5) || (move > 60 && move > 4 * g_cam_move + 40);
    const bool cut = sudden || !(deg < 40) || (!(move < most) && !steady) || std::max(a.fov, b.fov) > 1.7f * std::min(a.fov, b.fov);
    if (peek) return cut;
    g_cam_deg = deg, g_cam_move = move;
    std::copy(dir, dir + 3, g_cam_dir);
    if (!cut) g_move_ema = g_move_ema * 0.8f + std::min(move, 800.0f) * 0.2f;
    if (cut && g_cuts < 40) LOGI("objs: camera cut: %.1f deg, %.1f units, fov %.3f -> %.3f", deg, move, a.fov, b.fov);
    return cut;
}

// ---- characters: the skin palettes ----------------------------------------------------------------------------------------
struct Pose {
    uint32_t id = 0, model = 0, ptr = 0, tick = 0;
    bool snap = true;
    float at[3] = {};  // the bounds' centre
    float from[3] = {};
    float move[3]{};  // the body's way in the last tick
    std::vector<float> prev, cur;
    // the title has two palette buffers per actor and writes only the bones it animates: others keep what that buffer had two ticks ago (15:0:
    // Smith on the TV, bones 60..84 = his face while he does not talk). Blended with the other buffer's leftovers the face blew up for one picture
    std::vector<uint8_t> wrote, wrote_prev;   // per bone: written this tick / the tick before
    std::vector<float> before;                // the buffer to be written, as it was before the tick's queue
    uint32_t before_ptr = 0;
    std::vector<int16_t> follow;              // a bone written now but not before: the bone it moves with (-1: shown as made)
    float swing = 0;                          // how far the bones went in the last tick, median (see PoseStep)
    // the body's turn in the last tick (PoseTurn): the point c0 went to c1 while everything turned by q around it. 0 degrees: not used
    Q q{0, 0, 0, 1};
    float c0[3] = {}, c1[3] = {}, deg = 0, rest = 0;
    float much = 0;                           // all of the last tick's motion in one number (CapturePoses)
    // the blend by joints (JointPrepare): each bone's matrix relative to its parent's, before and now
    struct Joint {
        int16_t par = -1;             // palette index of the bone it hangs on, -1: the world
        uint8_t how = 0;              // 0 as the tick made it, 1 rigid on its parent as now, 2 turned between, 3 between the matrices (no clean rotation)
        Q q0{0, 0, 0, 1}, q1{0, 0, 0, 1};
        float s0[3], s1[3], t0[3], t1[3], at[3];  // the rows' lengths, where the joint is in the parent's space, the joint in the model
        float r0[16], r1[16];
    };
    std::vector<Joint> joint;
    std::vector<int16_t> par, rec, rec_prev;  // per palette entry (Skeleton): parent entry, record in the model (-1: a part not worn, nobody draws it)
    std::vector<uint32_t> place;              // where the joint's place is
    std::vector<int16_t> order;               // parents first
    uint32_t joint_tick = 0;
};
std::unordered_map<uint32_t, Pose> g_pose;  // by actor
uint32_t g_tick = 0;
uint32_t g_n_actors = 0, g_n_blended = 0, g_n_snapped = 0, g_n_props = 0;
uint64_t g_teleports = 0;
template <class Fn> void Actors(Fn fn) {
    const uint32_t gs = U(kGame);
    if (!Ptr(gs)) return;
    uint32_t a = U(gs + 0x14C);
    for (int n = 0; Ptr(a) && n < 512; n++, a = U(a + 0x80)) fn(a, a == U(gs + 0x144));
}
uint32_t Bones(uint32_t a) {
    const uint32_t p = U(a + 0x180), q = U(a + 0x184);
    if (!Ptr(p) || !Ptr(q)) return 0;
    const uint32_t n = (p > q ? p - q : q - p) / 64;
    return n <= 256 ? n : 0;
}
void BeforePoses() {  // tick frame, before the queue
    Actors([](uint32_t a, bool) {
        const uint32_t n = Bones(a), cur = U(a + 0x17C), p0 = U(a + 0x180), p1 = U(a + 0x184);
        auto it = g_pose.find(a);
        if (!n || it == g_pose.end()) return;
        Pose& p = it->second;
        p.before_ptr = cur == p0 ? p1 : p0;
        if (!Ptr(p.before_ptr)) { p.before.clear(); return; }
        p.before.resize(n * 16);
        Get(p.before_ptr, p.before.data(), n * 64);
    });
}
bool Invert(const float* m, float* o) {  // affine 4x4, row vectors
    const float c0 = m[5] * m[10] - m[6] * m[9], c1 = m[6] * m[8] - m[4] * m[10], c2 = m[4] * m[9] - m[5] * m[8];
    const float det = m[0] * c0 + m[1] * c1 + m[2] * c2;
    if (!(std::fabs(det) > 1e-9f)) return false;
    const float k = 1 / det;
    o[0] = c0 * k, o[1] = (m[2] * m[9] - m[1] * m[10]) * k, o[2] = (m[1] * m[6] - m[2] * m[5]) * k, o[3] = 0;
    o[4] = c1 * k, o[5] = (m[0] * m[10] - m[2] * m[8]) * k, o[6] = (m[2] * m[4] - m[0] * m[6]) * k, o[7] = 0;
    o[8] = c2 * k, o[9] = (m[1] * m[8] - m[0] * m[9]) * k, o[10] = (m[0] * m[5] - m[1] * m[4]) * k, o[11] = 0;
    for (int i = 0; i < 3; i++) o[12 + i] = -(m[12] * o[i] + m[13] * o[4 + i] + m[14] * o[8 + i]);
    o[15] = 1;
    return true;
}
void Mul(const float* a, const float* b, float* o) {
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) o[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
}
// how far each bone went in one tick: it carries the point that is now the body's centre, where was that point a tick ago. Gives the median
std::vector<float> g_steps;  // per bone, -1: not known
float PoseStep(const Pose& p, const float* at) {
    static std::vector<float> v;
    v.clear(), g_steps.assign(p.cur.size() / 16, -1.0f);
    for (size_t b = 0; b * 16 < p.cur.size(); b++) {
        if (!p.wrote[b] || !p.wrote_prev[b]) continue;
        float inv[16], x[3], y[3];
        if (!Invert(&p.cur[b * 16], inv)) continue;
        const float* u = &p.prev[b * 16];
        for (int j = 0; j < 3; j++) x[j] = at[0] * inv[j] + at[1] * inv[4 + j] + at[2] * inv[8 + j] + inv[12 + j];
        for (int j = 0; j < 3; j++) y[j] = x[0] * u[j] + x[1] * u[4 + j] + x[2] * u[8 + j] + u[12 + j];
        v.push_back(g_steps[b] = std::hypot(at[0] - y[0], at[1] - y[1], at[2] - y[2]));
    }
    if (v.empty()) return 0;
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
}
// how the body as a whole turned in one tick: the turn of the bone that agrees best with all the others. What is left per bone (limbs against the body)
// goes to g_rest. PoseStep does not see a turn on the spot: an Agent turned about 180 degrees in one tick (15:0's intro) was blended into a collapsed pose
bool NearShot() { return g_tick - g_cut_tick <= 2 || app::CutsceneFreshMs() < 2000; }  // the actors change with the shot, some a tick before or after the camera
struct Turn { Q q{0, 0, 0, 1}; int bone = -1; float deg = 0, half = 0, most = 0; };  // half / most: median and 90 % of the rest
std::vector<float> g_rest;  // per bone, -1: not known
Turn PoseTurn(const Pose& p) {
    static std::vector<Q> d;
    static std::vector<int> at;
    static std::vector<float> rest;
    d.clear(), at.clear(), rest.clear(), g_rest.assign(p.cur.size() / 16, -1.0f);
    for (size_t b = 0; b * 16 < p.cur.size(); b++) {
        if (!p.wrote[b] || !p.wrote_prev[b]) continue;
        const float *u = &p.prev[b * 16], *v = &p.cur[b * 16];
        float m[16] = {}, lu[3], lv[3];
        for (int r = 0; r < 3; r++) lu[r] = std::hypot(u[r * 4], u[r * 4 + 1], u[r * 4 + 2]), lv[r] = std::hypot(v[r * 4], v[r * 4 + 1], v[r * 4 + 2]);
        if (!(std::min({lu[0], lu[1], lu[2], lv[0], lv[1], lv[2]}) > 1e-4f)) continue;
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++)
                for (int r = 0; r < 3; r++) m[i * 4 + j] += u[r * 4 + i] / lu[r] * v[r * 4 + j] / lv[r];
        Q q = ToQ(m);
        const float n = Dot(q, q);
        if (!(n > 0.25f && n < 4)) continue;
        const float k = 1 / std::sqrt(n);
        d.push_back({q.x * k, q.y * k, q.z * k, q.w * k}), at.push_back(int(b));
    }
    Turn t;
    float best = -1;
    size_t c = 0;
    for (size_t i = 0; i < d.size(); i += 1 + d.size() / 32) {
        float s = 0;
        for (const Q& q : d) s += std::fabs(Dot(d[i], q));
        if (s > best) best = s, c = i;
    }
    if (d.empty()) return t;
    t.q = d[c], t.bone = at[c], t.deg = Degrees(t.q, {0, 0, 0, 1});
    for (size_t i = 0; i < d.size(); i++) rest.push_back(g_rest[at[i]] = Degrees(d[i], t.q));
    auto nth = [](size_t i) { std::nth_element(rest.begin(), rest.begin() + i, rest.end()); return rest[i]; };
    t.half = nth(rest.size() / 2), t.most = nth(rest.size() * 9 / 10);
    return t;
}
// PON_OBJS_POSES=<file>: one row per character and tick: how it moved and turned (the data behind the limits below)
void PoseRow(uint32_t a, uint32_t id, bool neo, uint32_t n, float jump, float step, const Turn& t, const Pose& p, int cut) {
    static FILE* f = [] { const char* v = std::getenv("PON_OBJS_POSES"); FILE* f = v && *v ? std::fopen(v, "w") : nullptr; if (f) std::fputs("tick,actor,id,neo,bones,jump,step,laststep,turn,lastturn,bone,resthalf,rest90,lastrest,cut\n", f); return f; }();
    if (!f) return;
    std::fprintf(f, "%llu,%08X,%u,%d,%u,%.1f,%.1f,%.1f,%.1f,%.1f,%d,%.1f,%.1f,%.1f,%d\n", (unsigned long long)app::g_game_ticks.load(), a, id, int(neo), n, jump, step, p.swing, t.deg, p.deg, t.bone, t.half, t.most, p.rest, cut);
    static uint32_t rows = 0;
    if (++rows % 100 == 0) std::fflush(f);
}
// The skeleton (read in 0x760AD's end): model M = [body +0x6EC]: +0 all bones but the cloth's, +4 the basic ones, +0xC optional parts (coat, gear), a record of 0x7C a bone
// whose +0x88 (from M) is the parent. The joint's place in the model: [[body +0x5B8] +0x20], 12 bytes a bone: 0x760AD makes a palette matrix as
// (bind rotation x world), moved so that the joint lands on the bone. Palette entries are packed: parts not worn ([body +0x6F0] bits) are left out.
// Between two ticks each bone turns around its joint on its parent. Straight between the matrices (all versions before 24.12. 20:40) a head or a chest
// that turned d degrees in a tick shrank to cos(d / 2): the squashed Agent of 15:0's intro
uint64_t g_joint_steps = 0, g_joint_bones = 0;
bool Skeleton(uint32_t a, uint32_t n, std::vector<int16_t>& par, std::vector<uint32_t>& at, std::vector<int16_t>& of) {
    const uint32_t body = U(a + 0x178), model = Ptr(body) ? U(body + 0x6EC) : 0, set = Ptr(body) ? U(body + 0x5B8) : 0;
    const uint32_t places = Ptr(set) ? U(set + 0x20) : 0;
    if (!Ptr(model) || !Ptr(places)) return false;
    const uint32_t cloth = Ptr(U(body + 0x5FC)) ? U(U(body + 0x5FC)) : 0;  // simulated bones: their records follow the model's own
    const uint32_t all = U(model) + (cloth <= 128 ? cloth : 0), basic = U(model + 4), parts = U(model + 0xC), worn = U(body + 0x6F0), table = U(body + 0x850);
    if (!all || all > 256 || basic > all || parts > 32 || (parts && !Ptr(table))) return false;
    // which record each palette entry has (as 0x769F4..0x76A7A): the basic bones, the worn parts, then those at the end of the model (cloth)
    static std::vector<int> rec, slot;
    rec.clear();
    for (uint32_t i = 0; i < basic; i++) rec.push_back(int(i));
    uint32_t r = basic;
    for (uint32_t k = 0; k < parts; k++) {
        const uint32_t len = uint32_t(int16_t(U(table + k * 4) >> 16));
        if (len > all) return false;
        if (worn >> k & 1) for (uint32_t i = 0; i < len; i++) rec.push_back(int(r + i));
        r += len;
    }
    for (r = U(model); r < all; r++) rec.push_back(int(r));
    if (rec.size() > n) rec.resize(n);
    slot.assign(all, -1);
    for (size_t i = 0; i < rec.size(); i++) if (rec[i] < int(all)) slot[rec[i]] = int(i);
    par.assign(n, -1), at.assign(n, 0), of.assign(n, -1);  // at 0: an entry nobody draws (a part not worn: the face of a far character), it keeps what it has
    for (size_t i = 0; i < rec.size(); i++) {
        if (rec[i] >= int(all)) continue;
        at[i] = places + uint32_t(rec[i]) * 12, of[i] = int16_t(rec[i]);
        int q = int16_t(U(model + uint32_t(rec[i]) * 0x7C + 0x88) & 0xFFFF);
        for (int g = 0; g < 64 && q >= 0 && q < int(all) && slot[q] < 0; g++) q = int16_t(U(model + uint32_t(q) * 0x7C + 0x88) & 0xFFFF);
        par[i] = int16_t(q >= 0 && q < int(all) && slot[q] != int(i) ? slot[q] : -1);
    }
    return true;
}
uint64_t g_pose_cuts = 0, g_followed = 0, g_pose_ticks = 0, g_away = 0;
void CapturePoses() {  // after the tick frame's queue: 0x760AD has made this tick's palettes
    static const bool jl = EnvOn("PON_OBJS_JUMP");
    Actors([](uint32_t a, bool neo) {
        const uint32_t n = Bones(a), ptr = U(a + 0x17C);
        if (!n || !Ptr(ptr)) return;
        Pose& p = g_pose[a];
        const uint32_t id = U(a + 0x14C), model = U(a + 0x144);
        const bool same = p.id == id && p.model == model && p.cur.size() == n * 16;
        const float* now = reinterpret_cast<const float*>(kernel::HostPtr(ptr));
        const bool fresh = !same || p.ptr != ptr || std::memcmp(p.cur.data(), now, n * 64) != 0;
        float at[3];
        Get(a + 0x120, at, 12);
        const float jump = std::hypot(at[0] - p.at[0], at[1] - p.at[1], at[2] - p.at[2]);
        // a jump, not a fast mover: that one goes on the way it went the tick before (Market: a fighter put 170 units off and back again)
        const float d[3] = {at[0] - p.at[0], at[1] - p.at[1], at[2] - p.at[2]};
        const bool leap = !(jump < 150 || std::hypot(d[0] - p.move[0], d[1] - p.move[1], d[2] - p.move[2]) < 60 + 0.5f * jump);
        std::memcpy(p.move, d, 12);
        const bool seen = same && p.tick + 1 == g_tick;
        p.snap = !seen || leap;
        if (seen && leap && g_teleports++ < 20) LOGI("objs: actor %08X id %u jumped %.0f units: snapped", a, id, jump);
        if (!seen) p.wrote.assign(n, 0);
        std::swap(p.wrote, p.wrote_prev);
        p.wrote.assign(n, 1);
        const bool known = p.before.size() == n * 16 && p.before_ptr == ptr;
        if (p.snap || !fresh) p.prev.assign(now, now + n * 16);
        else std::swap(p.prev, p.cur);
        p.cur.assign(now, now + n * 16);
        if (known)
            for (uint32_t b = 0; b < n; b++)
                p.wrote[b] = std::memcmp(&p.cur[b * 16], &p.before[b * 16], 64) != 0 || std::memcmp(&p.cur[b * 16], &p.prev[b * 16], 64) == 0;
        p.follow.assign(n, -1);
        // with the skeleton it is known, not guessed: an entry counts when it was the same bone in both ticks. (The face of a character that comes near
        // starts in entries that held old leftovers, the same in both buffers: Morpheus's face tore for one picture, 15:0 tick 675)
        std::swap(p.rec, p.rec_prev);
        if (!Skeleton(a, n, p.par, p.place, p.rec)) p.rec.clear();
        else for (uint32_t b = 0; b < n; b++) p.wrote[b] = p.rec[b] >= 0, p.wrote_prev[b] = p.rec[b] >= 0 && p.rec_prev.size() == n && p.rec_prev[b] == p.rec[b];
        if (!p.snap && fresh) {
            // the whole pose out of line with its own motion (a new shot, a pose set from outside): shown as made. A fast start of a move is far below
            // or an acrobatic one's median. Under 8 bones it is a thing (a shell, a bit of wall): thrown from rest it is no cut, the jump test above has it
            const float step = PoseStep(p, at);
            const Turn turn = PoseTurn(p);
            // a new pose, not a motion: much more than the tick before. Measured (scripts\obj_poses.py): the 16 shot changes of 15:0's intro 35..290 out of
            // 0..30, 600 ticks of fights and jumps on 7:0 at most 56 out of 1. Near a shot change the limit is low: a motion taken for a cut there costs
            // one tick shown as made, no more. Nothing real turns 100 degrees or moves half its bones by 45 in 1/30 s
            const float much = turn.deg + turn.half + turn.most / 3 + step / 3;
            const bool fresh_pose = much > 4 * p.much + (NearShot() ? 20 : 55) && (n >= 8 || NearShot());
            const bool spun = n >= 8 && (turn.deg > 100 || turn.half > 45);
            const bool cut = fresh_pose || spun || (n >= 8 && step > 75 && step > 5 * p.swing + 20 && step > jump + 40);  // measured in play: take-offs 45, stick spins 43, a dash 81 with the body
            // single bones away from the rest (a face not computed for a while and put right: the TV on 15:0, 25 of 85 bones over thousands of units).
            // A limb's swing carries the centre point at most ~2 x its length, so 300 is out of reach for it
            uint32_t away = 0;
            for (uint32_t b = 0; b < n && !cut; b++)
                if (g_steps[b] > 300 && g_steps[b] > 5 * step + 100) p.wrote_prev[b] = 0, away++;
                else if (n >= 8 && g_rest[b] > 100 && !Ptr(U(a + 0x178))) p.wrote_prev[b] = 0;  // (no skeleton) turned nearly round against the body: straight between it would fold up
            g_pose_ticks++, g_away += away;
            if (jl && (step > 25 || cut || away)) LOGI("objs pose: tick %llu actor %08X id %u%s bones went %.1f (last %.1f), body %.1f, %u of %u bones away%s", (unsigned long long)app::g_game_ticks.load(), a, id, neo ? " NEO" : "", step, p.swing, jump, away, n, cut ? ": CUT" : "");
            PoseRow(a, id, neo, n, jump, step, turn, p, fresh_pose ? 2 : spun ? 3 : int(cut));
            if (jl && (spun || fresh_pose)) LOGI("objs pose: tick %llu actor %08X id %u%s turned %.0f deg (last %.0f), the rest %.0f (last %.0f): CUT", (unsigned long long)app::g_game_ticks.load(), a, id, neo ? " NEO" : "", turn.deg, p.deg, turn.half, p.rest);
            p.much = much, p.swing = step, p.deg = turn.deg, p.rest = turn.half, p.q = turn.q;
            float inv[16], x[3];
            if (turn.bone >= 0 && Invert(&p.cur[turn.bone * 16], inv)) {  // the body's centre now, and where that point of the body was
                const float* u = &p.prev[turn.bone * 16];
                std::memcpy(p.c1, at, 12);
                for (int j = 0; j < 3; j++) x[j] = at[0] * inv[j] + at[1] * inv[4 + j] + at[2] * inv[8 + j] + inv[12 + j];
                for (int j = 0; j < 3; j++) p.c0[j] = x[0] * u[j] + x[1] * u[4 + j] + x[2] * u[8 + j] + u[12 + j];
            } else {
                p.deg = 0;
            }
            if (cut) p.snap = true, g_pose_cuts++;
            for (uint32_t b = 0; b < n && !p.snap; b++) {
                if (!p.wrote[b] || p.wrote_prev[b]) continue;
                float best = 1e30f;  // a palette matrix is bind^-1 x world: a face bone at rest has the head's own
                for (uint32_t c = 0; c < n; c++) {
                    if (!p.wrote[c] || !p.wrote_prev[c]) continue;
                    float d = 0;
                    for (int i = 0; i < 12; i++) d += std::fabs(p.cur[b * 16 + i] - p.cur[c * 16 + i]) * 100;
                    for (int i = 12; i < 15; i++) d += std::fabs(p.cur[b * 16 + i] - p.cur[c * 16 + i]);
                    if (d < best) best = d, p.follow[b] = int16_t(c);
                }
                g_followed++;
            }
        } else {
            p.swing = p.deg = p.rest = p.much = 0;
        }
        std::memcpy(p.from, p.snap ? at : p.at, 12);
        std::memcpy(p.at, at, 12);
        // seen this tick only when its palette was made (bit 0x20: 0xAF5B3 ran); one not drawn has an old palette
        const bool drawn = U(a + 0x8C) & 0x20;
        p.id = id, p.model = model, p.ptr = ptr, p.tick = drawn ? g_tick : 0;
    });
    if (g_tick % 300 == 0)
        for (auto it = g_pose.begin(); it != g_pose.end();) it = it->second.tick + 300 < g_tick ? g_pose.erase(it) : std::next(it);
}
bool Clean(const float* m, float* s, Q& q) {  // rows' lengths and rotation; false: mirrored, sheared or flat
    float r[16] = {};
    for (int i = 0; i < 3; i++) {
        s[i] = std::hypot(m[i * 4], m[i * 4 + 1], m[i * 4 + 2]);
        if (!(s[i] > 1e-4f)) return false;
        for (int j = 0; j < 3; j++) r[i * 4 + j] = m[i * 4 + j] / s[i];
    }
    const float x = r[0] * r[4] + r[1] * r[5] + r[2] * r[6], y = r[0] * r[8] + r[1] * r[9] + r[2] * r[10], z = r[4] * r[8] + r[5] * r[9] + r[6] * r[10];
    const float det = r[0] * (r[5] * r[10] - r[6] * r[9]) - r[1] * (r[4] * r[10] - r[6] * r[8]) + r[2] * (r[4] * r[9] - r[5] * r[8]);
    if (!(det > 0.9f) || std::fabs(x) > 0.05f || std::fabs(y) > 0.05f || std::fabs(z) > 0.05f) return false;
    q = ToQ(r);
    const float k = 1 / std::sqrt(Dot(q, q));
    q = {q.x * k, q.y * k, q.z * k, q.w * k};
    return true;
}
void Place(const float* p, const float* m, float* o) { for (int j = 0; j < 3; j++) o[j] = p[0] * m[j] + p[1] * m[4 + j] + p[2] * m[8 + j] + m[12 + j]; }
void JointPrepare(uint32_t a, Pose& p) {
    p.joint_tick = g_tick, p.joint.clear(), p.order.clear();
    const uint32_t n = uint32_t(p.cur.size() / 16);
    const std::vector<int16_t>& par = p.par;
    const std::vector<uint32_t>& at = p.place;
    if (n < 2 || p.rec.size() != n) return;
    p.joint.resize(n);
    static std::vector<uint8_t> done;
    done.assign(n, 0);
    auto good = [&](int b) { return p.wrote[b] && p.wrote_prev[b]; };
    float gap = 0;
    static std::vector<std::array<float, 32>> inv;  // a parent's inverses, before and now: many bones share one
    static std::vector<uint8_t> have;
    inv.resize(n), have.assign(n, 0);
    for (uint32_t b = 0; b < n; b++) {
        Pose::Joint& j = p.joint[b];
        int q = par[b];
        for (int g = 0; q >= 0 && !good(q); q = par[q]) if (++g > 64) { q = -1; break; }  // a bone not made in both ticks is no hold
        j.par = int16_t(q);
        if (at[b]) Get(at[b], j.at, 12);
        if (!p.wrote[b] || !at[b]) { j.how = 0, j.par = -1; continue; }
        const float *c0 = &p.prev[b * 16], *c1 = &p.cur[b * 16];
        if (q >= 0) {
            float *i0 = inv[q].data(), *i1 = i0 + 16;
            if (!have[q] && (!Invert(&p.prev[q * 16], i0) || !Invert(&p.cur[q * 16], i1))) { p.joint.clear(); return; }
            have[q] = 1;
            Mul(c0, i0, j.r0), Mul(c1, i1, j.r1);
            float x[3], y[3];
            Place(j.at, c1, x), Place(j.at, &p.cur[q * 16], y);
            gap = std::max(gap, std::hypot(x[0] - y[0], x[1] - y[1], x[2] - y[2]));
        } else {
            std::memcpy(j.r0, c0, 64), std::memcpy(j.r1, c1, 64);
        }
        j.how = 1;
        g_joint_bones++;
        if (!p.wrote_prev[b]) continue;
        Place(j.at, j.r0, j.t0), Place(j.at, j.r1, j.t1);
        if (!Clean(j.r0, j.s0, j.q0) || !Clean(j.r1, j.s1, j.q1)) { j.how = 3; continue; }
        if (Degrees(j.q0, j.q1) > 120) { g_joint_steps++; continue; }  // which way round is not known: the bone takes its new place on its parent at once
        j.how = 2;
    }
    // parents first
    for (uint32_t b = 0; b < n; b++) {
        int16_t chain[64];
        int k = 0;
        for (int q = int(b); q >= 0 && !done[q]; q = p.joint[q].par) { if (k == 64) { p.joint.clear(); return; } chain[k++] = int16_t(q); done[q] = 1; }
        while (k) p.order.push_back(chain[--k]);
    }
    static std::map<uint32_t, int> told;  // once a model: the evidence that parents and joints are read right (the gap of a true joint is about 0)
    const uint32_t model = U(U(a + 0x178) + 0x6EC);
    if (LogOn() && told[model]++ == 0) {
        std::string l;
        for (uint32_t b = 0; b < n; b++) {
            float x[3], y[3], d = -1;
            if (const int q = p.joint[b].par; q >= 0) Place(p.joint[b].at, &p.cur[b * 16], x), Place(p.joint[b].at, &p.cur[q * 16], y), d = std::hypot(x[0] - y[0], x[1] - y[1], x[2] - y[2]);
            char t[48];
            std::snprintf(t, sizeof t, " %u<%d:%.1f/%u", b, p.joint[b].par, d, p.joint[b].how);
            l += t;
        }
        LOGI("objs joints: actor %08X id %u model %08X bones %u (all %u basic %u parts %u worn %X), largest gap %.1f; bone<parent:gap/how%s", a, p.id, model, n, U(model), U(model + 4), U(model + 0xC), U(U(a + 0x178) + 0x6F0), gap, l.c_str());
    }
}
bool JointBlend(const Pose& p, float t, float* m) {
    if (p.joint.empty()) return false;
    for (const int16_t b : p.order) {
        const Pose::Joint& j = p.joint[b];
        float r[16] = {};
        const float* rel = r;
        if (j.how == 0) { std::memcpy(&m[b * 16], &p.cur[b * 16], 64); continue; }
        if (j.how == 1) rel = j.r1;
        else if (j.how == 3) for (int i = 0; i < 16; i++) r[i] = j.r0[i] + (j.r1[i] - j.r0[i]) * t;
        else {
            FromQ(Slerp(j.q0, j.q1, t), r);
            for (int i = 0; i < 3; i++) { const float s = j.s0[i] + (j.s1[i] - j.s0[i]) * t; for (int k = 0; k < 3; k++) r[i * 4 + k] *= s; }
            for (int k = 0; k < 3; k++) r[12 + k] = j.t0[k] + (j.t1[k] - j.t0[k]) * t - (j.at[0] * r[k] + j.at[1] * r[4 + k] + j.at[2] * r[8 + k]);
            r[15] = 1;
        }
        if (j.par >= 0) Mul(rel, &m[j.par * 16], &m[b * 16]);
        else std::memcpy(&m[b * 16], rel, 64);
    }
    return true;
}
void BlendPoses(bool neo_only) {
    static std::vector<float> m;
    Actors([&](uint32_t a, bool neo) {
        g_n_actors++;
        if (neo_only && !neo) return;
        auto it = g_pose.find(a);
        if (it == g_pose.end()) return;
        Pose& p = it->second;
        if (p.tick != g_tick || p.id != U(a + 0x14C) || p.ptr != U(a + 0x17C)) return;
        if (p.snap) { g_n_snapped++; return; }
        if (p.prev.size() != p.cur.size()) return;
        m.resize(p.cur.size());
        const size_t n = m.size() / 16;
        static const bool by_joints = [] { const char* v = std::getenv("PON_OBJS_JOINTS"); return !(v && *v == '0'); }();  // =0: the way before (tests)
        if (by_joints) {
            if (p.joint_tick != g_tick) JointPrepare(a, p);
            if (JointBlend(p, g_alpha, m.data())) {
                Write(p.ptr, m.data(), uint32_t(m.size() * 4));
                g_n_blended++;
                return;
            }
        }
        // no skeleton found: the body's own turn is blended as a turn: both poses are turned to where the body is at alpha and then blended. That stays linear in the
        // matrices, so bones that share a joint keep it. (Straight between the matrices a body turning by d degrees shrinks to cos(d / 2))
        const bool turned = p.deg > 2;
        float ga[16] = {}, gb[16] = {}, u[16], v[16];
        if (turned) {
            const Q none{0, 0, 0, 1}, back{-p.q.x, -p.q.y, -p.q.z, p.q.w};
            FromQ(Slerp(none, p.q, g_alpha), ga), FromQ(Slerp(none, back, 1 - g_alpha), gb);
            for (int j = 0; j < 3; j++) {
                const float c = p.c0[j] + (p.c1[j] - p.c0[j]) * g_alpha;
                ga[12 + j] = c - (p.c0[0] * ga[j] + p.c0[1] * ga[4 + j] + p.c0[2] * ga[8 + j]);
                gb[12 + j] = c - (p.c1[0] * gb[j] + p.c1[1] * gb[4 + j] + p.c1[2] * gb[8 + j]);
            }
            ga[15] = gb[15] = 1;
        }
        for (size_t b = 0; b < n; b++) {
            const bool lerp = p.wrote[b] && p.wrote_prev[b];
            if (turned && lerp) {
                Mul(&p.prev[b * 16], ga, u), Mul(&p.cur[b * 16], gb, v);
                for (size_t i = 0; i < 16; i++) m[b * 16 + i] = u[i] + (v[i] - u[i]) * g_alpha;
                continue;
            }
            for (size_t i = b * 16; i < b * 16 + 16; i++) m[i] = lerp ? p.prev[i] + (p.cur[i] - p.prev[i]) * g_alpha : p.cur[i];
        }
        for (size_t b = 0; b < n; b++) {
            const int c = p.follow[b];
            float inv[16], rel[16];
            if (c < 0 || !Invert(&p.cur[c * 16], inv)) continue;
            Mul(&p.cur[b * 16], inv, rel);
            Mul(rel, &m[c * 16], &m[b * 16]);
        }
        Write(p.ptr, m.data(), uint32_t(m.size() * 4));
        g_n_blended++;
    });
}

// ---- props (BG instances, 0x90 bytes: matrix +0, sphere +0x40) ---------------------------------------------------------------
struct Section { uint32_t base = 0, count = 0; std::vector<std::array<float, 20>> cur; };
struct Moving { uint32_t addr, section; std::array<float, 20> prev, cur; };
struct PropLast { uint32_t type, tick; float way, turn; };
std::unordered_map<uint32_t, PropLast> g_prop_last;  // a moving instance's model (+0x6C) and how far it went at its last move
std::vector<Section> g_sections;
std::vector<Moving> g_moving;
template <class Fn> void Sections(Fn fn) {
    const uint32_t gs = U(kGame), w = Ptr(gs) ? U(gs + 0x13C) : 0;
    if (!Ptr(w)) return;
    const uint32_t n = U(w + 0x4C), s = U(w + 0x9C);
    if (n > 4096 || !Ptr(s)) return;
    for (uint32_t i = 0; i < n; i++) fn(i, s + i * 0xF0);
}
void CaptureProps() {
    g_moving.clear();
    Sections([](uint32_t i, uint32_t s) {
        if (g_sections.size() <= i) g_sections.resize(i + 1);
        Section& k = g_sections[i];
        const uint32_t n = U(s + 0x30), base = U(s + 0x68);
        if (n > 20000 || !Ptr(base)) { k = {}; return; }
        if (k.base != base || k.count != n) {
            k.base = base, k.count = n, k.cur.resize(n);
            for (uint32_t j = 0; j < n; j++) Get(base + j * 0x90, k.cur[j].data(), 80);
            return;
        }
        for (uint32_t j = 0; j < n; j++) {
            const uint32_t at = base + j * 0x90;
            if (std::memcmp(kernel::HostPtr(at), k.cur[j].data(), 80) == 0) continue;
            Moving m{at, i, k.cur[j], {}};
            Get(at, m.cur.data(), 80);
            k.cur[j] = m.cur;
            if (static const bool jl = EnvOn("PON_OBJS_JUMP"); jl)
                LOGI("objs prop: tick %llu section %u instance %u flags %08X type %08X: moved %.1f, row0 %.2f %.2f %.2f -> %.2f %.2f %.2f, radius %.1f -> %.1f", (unsigned long long)app::g_game_ticks.load(), i, j,
                     U(at + 0x50), U(at + 0x6C), std::hypot(m.cur[12] - m.prev[12], m.cur[13] - m.prev[13], m.cur[14] - m.prev[14]), m.prev[0], m.prev[1], m.prev[2], m.cur[0], m.cur[1], m.cur[2], m.prev[19], m.cur[19]);
            const uint32_t type = U(at + 0x6C);
            const auto [seen, first] = g_prop_last.try_emplace(at, PropLast{type, 0, 0, 0});
            PropLast& l = seen->second;
            const bool other = !first && l.type != type;  // the slot got another model
            if (l.tick + 1 != g_tick) l.way = l.turn = 0;
            float turn = 0;
            for (int r = 0; r < 12; r++) turn = std::max(turn, std::fabs(m.cur[r] - m.prev[r]));
            const float way = std::hypot(m.cur[12] - m.prev[12], m.cur[13] - m.prev[13], m.cur[14] - m.prev[14]);
            // put somewhere else (a new shot), not moved: much more than the tick before. A thing thrown from rest starts one tick later in the picture
            const bool put = way > 4 * l.way + 25 || turn > 4 * l.turn + 0.35f;
            l = {type, g_tick, way, turn};
            if (way < 150 && turn < 0.7f && !other && !put) g_moving.push_back(m);
        }
    });
}
void BlendProps() {
    // the list is the last tick's: a section whose props are elsewhere now (a level unloaded or loaded between two ticks) is left alone, and so is
    // a prop that no longer holds what the tick left there
    static std::vector<uint8_t> valid;
    valid.assign(g_sections.size(), 0);
    Sections([](uint32_t i, uint32_t s) { if (i < valid.size()) valid[i] = g_sections[i].base && U(s + 0x68) == g_sections[i].base && U(s + 0x30) == g_sections[i].count; });
    for (const Moving& m : g_moving) {
        if (m.section >= valid.size() || !valid[m.section] || std::memcmp(kernel::HostPtr(m.addr), m.cur.data(), 80) != 0) continue;
        std::array<float, 20> v;
        for (int i = 0; i < 20; i++) v[i] = m.prev[i] + (m.cur[i] - m.prev[i]) * g_alpha;
        Write(m.addr, v.data(), 80);
        g_n_props++;
    }
}

// ---- which fields the queue and draw code writes (evidence for "does drawing write logic state") --------------------------------
struct Snap { uint32_t addr, size; const char* what; std::vector<uint8_t> b; };
std::vector<Snap> g_snap;
std::map<std::string, uint32_t> g_watch[2];
uint32_t g_watch_frames[2];
void WatchStart() {
    g_snap.clear();
    auto add = [](uint32_t a, uint32_t n, const char* w) { Snap s{a, n, w, {}}; s.b.resize(n); Get(a, s.b.data(), n); g_snap.push_back(std::move(s)); };
    Actors([&](uint32_t a, bool) { add(a, 0x4EC, "actor"); if (Ptr(U(a + 0x178))) add(U(a + 0x178), 0x860, "body"); });
    if (Ptr(U(kCurView))) add(U(kCurView), kViewSize, "view");
    if (Ptr(U(kGame))) add(U(kGame), 0x6BC, "game");
}
void WatchEnd() {
    const int t = g_ticked;
    g_watch_frames[t]++;
    for (const Snap& s : g_snap)
        for (uint32_t o = 0; o + 4 <= s.size; o += 4)
            if (std::memcmp(&s.b[o], kernel::HostPtr(s.addr + o), 4) != 0) {
                char k[32];
                std::snprintf(k, sizeof k, "%s+%X", s.what, o);
                g_watch[t][k]++;
            }
    g_snap.clear();
    if ((g_watch_frames[0] + g_watch_frames[1]) % 600 == 0)
        for (int i = 0; i < 2; i++) {
            std::string line;
            for (const auto& [k, n] : g_watch[i]) line += " " + k + ":" + std::to_string(n);
            for (size_t at = 0; at < line.size(); at += 3000)
                LOGI("objs watch: %s frames %u:%s", i ? "TICK" : "other", g_watch_frames[i], line.substr(at, 3000).c_str());
        }
}

// ---- the frame -------------------------------------------------------------------------------------------------------------
bool g_open = false;  // between the queue and the end of the draws
double g_us = 0, g_us_sum = 0, g_us_max = 0;
// the thread's own work beside the clock: a slow blend with few cycles was the thread waiting for a core (or a page), not our work
uint64_t g_cyc = 0;
uint64_t Cycles() { ULONG64 c = 0; QueryThreadCycleTime(GetCurrentThread(), &c); return c; }
uint32_t g_us_n = 0;
std::vector<std::pair<uint32_t, uint32_t>> g_sector_flags;
bool g_bg_view = false;
std::vector<uint8_t> g_view0, g_view1;
uint32_t g_view_at = 0;

bool InLevel() {
    const uint32_t gs = U(kGame);
    return Ptr(gs) && Ptr(U(gs + 0x144)) && Ptr(U(kCurView));
}
void EndDraws() {
    if (!g_open) return;
    g_open = false;
    const double t0 = Us();
    const uint64_t c0 = LogOn() ? Cycles() : 0;
    if (g_bg_view) {  // the view object: what we changed goes back, what the draw changed stays
        for (uint32_t o = 0; o + 4 <= kViewSize; o += 4) {
            uint32_t v0, v1;
            std::memcpy(&v0, &g_view0[o], 4), std::memcpy(&v1, &g_view1[o], 4);
            if (v0 != v1 && U(g_view_at + o) == v1) kernel::W32(g_view_at + o, v0);
        }
        // only "wanted this frame" (1 | 4, made by 0x41F84 / 0x4BE58) goes back. Bit 2 "was shown" and 0x20000 / 0x1C0000 go with real
        // buffers at +0xB0 (0xC3509 shows and makes them, 0xC351E hides and frees them): put back, they leaked (7:0) or crashed (15:0 at 144)
        for (const auto& [a, v] : g_sector_flags) kernel::W32(a, (U(a) & ~5u) | (v & 5u));
        g_bg_view = false;
    }
    Restore();
    g_us += Us() - t0;
    if (LogOn()) g_cyc += Cycles() - c0;
    if (WatchOn()) WatchEnd();
    if (g_blend) {
        g_us_sum += g_us, g_us_max = std::max(g_us_max, g_us);
        if (static int told = 0; LogOn() && g_us > 3000 && told < 40) told++, LOGI("objs: slow blend, tick %llu: %.0f us, %.2f million cycles of this thread, actors %u", (unsigned long long)app::g_game_ticks.load(), g_us, double(g_cyc) / 1e6, g_n_actors);
        if (++g_us_n == 600) {
            LOGI("objs: last 600 blended frames: %.0f us a frame (max %.0f); actors %u blended %u snapped %u props %u; camera cuts %llu, "
                 "jumps %llu, camera changed off tick %llu, written meanwhile %llu; poses cut %llu of %llu, bones that came alive %llu, away %llu; joints stepped %llu of %llu", g_us_sum / g_us_n, g_us_max, g_n_actors, g_n_blended,
                 g_n_snapped, g_n_props, (unsigned long long)g_cuts, (unsigned long long)g_teleports, (unsigned long long)g_cam_off_tick, (unsigned long long)g_clobbered, (unsigned long long)g_pose_cuts, (unsigned long long)g_pose_ticks, (unsigned long long)g_followed, (unsigned long long)g_away, (unsigned long long)g_joint_steps, (unsigned long long)g_joint_bones);
            g_us_sum = g_us_max = 0, g_us_n = 0;
        }
    }
}
uint32_t g_views = 0;  // further views asked for this frame (monitors, mirrors: 7 view objects at 0x303E04, cleared by 0xA8647)
void LogRow() {
    static FILE* f = [] {
        std::string n = "objs";
        if (app::Instance() > 1) n += "-" + std::to_string(app::Instance());
        FILE* f = _wfopen((app::ExeDir() / "logs" / (n + ".csv")).wstring().c_str(), L"w");
        if (f) std::fprintf(f, "us,ticked,alpha,blend,cut,eyex,eyey,eyez,neox,neoy,neoz,sx,sy,actors,blended,snapped,props,offtick,cost_us,rowx,rowy,rowz,tick,rightx,righty,rightz,views,gametick\n");
        return f;
    }();
    if (!f) return;
    // Neo's drawn place: the bounds' centre between the ticks; on the screen with the shown camera (-1..1)
    float n[3] = {};
    const uint32_t neo = U(U(kGame) + 0x144);
    Get(neo + 0x120, n, 12);
    const auto it = g_pose.find(neo);
    if (g_blend && Mode() >= 2 && it != g_pose.end() && it->second.tick == g_tick && !it->second.snap)
        for (int i = 0; i < 3; i++) n[i] = it->second.from[i] + (it->second.at[i] - it->second.from[i]) * g_alpha;
    const Cam& c = g_shown;
    float v[3];
    for (int j = 0; j < 3; j++) v[j] = n[0] * c.v[j] + n[1] * c.v[4 + j] + n[2] * c.v[8 + j] + c.v[12 + j];
    const float w = -v[2];
    std::fprintf(f, "%.0f,%d,%.4f,%d,%d,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.6f,%.6f,%u,%u,%u,%u,%llu,%.0f,%.6f,%.6f,%.6f,%u,%.6f,%.6f,%.6f,%u,%llu\n", Us(), int(g_ticked), double(g_alpha), int(g_blend), int(g_cut),
                 c.eye[0], c.eye[1], c.eye[2], n[0], n[1], n[2], v[0] * c.proj[0] / w, v[1] * c.proj[5] / w, g_n_actors, g_n_blended, g_n_snapped,
                 g_n_props, (unsigned long long)g_cam_off_tick, g_us, c.v[2], c.v[6], c.v[10], g_tick, c.v[0], c.v[4], c.v[8], g_views, (unsigned long long)app::g_game_ticks.load());
    static uint32_t rows = 0;
    if (++rows % 120 == 0) std::fflush(f);
}
}  // namespace

// PON_OBJS_HASH=<file>: what the logic is about to see, per frame start: every actor (0x4EC bytes, its allocation), body (0x860), current palette, the
// view object, every prop's 80 bytes, each hashed apart. With PON_DET_REDRAW the last row of a tick count is the one before the tick
static void HashState() {
    static FILE* f = [] { const char* v = std::getenv("PON_OBJS_HASH"); return v && *v ? std::fopen(v, "w") : nullptr; }();
    if (!f || !InLevel()) return;
    struct H { uint64_t h = 1469598103934665603ull; void Add(uint32_t a, uint32_t n) { for (uint32_t o = 0; o < n; o += 4) h = (h ^ U(a + o)) * 1099511628211ull, h ^= h >> 29; } };
    H act, pos, body, pal, view, prop, norm, want, shown, rnd;
    static uint32_t fields[0x140];  // per actor dword offset: which field differs
    std::memset(fields, 0, sizeof fields);
    uint32_t n = 0;
    Actors([&](uint32_t a, bool) {
        n++;
        for (uint32_t o = 0; o < 0x140; o++) fields[o] = (fields[o] ^ U(a + o * 4)) * 16777619u + n;
        for (uint32_t o = 0; o < 0x4EC; o += 4) { const uint32_t v = U(a + o); norm.h = (norm.h ^ (Ptr(v) ? 1u : v)) * 1099511628211ull, norm.h ^= norm.h >> 29; }  // a heap address counts as "a pointer"
        act.Add(a, 0x4EC), pos.Add(a + 0x40, 64), pos.Add(a + 0x3C0, 4), pos.Add(a + 0x88, 8);
        if (Ptr(U(a + 0x178))) body.Add(U(a + 0x178), 0x860);
        if (const uint32_t b = Bones(a); b && Ptr(U(a + 0x17C))) pal.Add(U(a + 0x17C), b * 64);
    });
    view.Add(U(kCurView), kViewSize);
    rnd.Add(0x2D7D44, 8);  // 0x12D4BA's state: particles
    Sections([&](uint32_t, uint32_t s) {
        want.h = (want.h ^ (U(s) & 5)) * 1099511628211ull, shown.h = (shown.h ^ (U(s) & ~5u)) * 1099511628211ull;
        const uint32_t c = U(s + 0x30), at = U(s + 0x68);
        if (c <= 20000 && Ptr(at)) for (uint32_t j = 0; j < c; j++) prop.Add(at + j * 0x90, 80);
    });
    std::fprintf(f, "t=%llu n=%u pos=%016llx actor=%016llx body=%016llx pal=%016llx view=%016llx prop=%016llx norm=%016llx want=%016llx shown=%016llx rnd=%016llx f=", (unsigned long long)app::g_game_ticks.load(), n,
                 (unsigned long long)pos.h, (unsigned long long)act.h, (unsigned long long)body.h, (unsigned long long)pal.h, (unsigned long long)view.h, (unsigned long long)prop.h, (unsigned long long)norm.h, (unsigned long long)want.h, (unsigned long long)shown.h, (unsigned long long)rnd.h);
    for (uint32_t v : fields) std::fprintf(f, "%08x", v);
    static const bool more = EnvOn("PON_OBJS_HASH_VIEW");  // the view object and every section's flags in full
    if (more) {
        std::fputs(" vw=", f);
        for (uint32_t o = 0; o < kViewSize; o += 4) std::fprintf(f, "%08x", U(U(kCurView) + o));
        std::fputs(" sf=", f);
        Sections([&](uint32_t, uint32_t s) { std::fprintf(f, "%08x", U(s)); });
        static uint32_t body_fields[0x218];  // per body dword offset over all actors; then per actor its id, palette and the bones' own hashes
        std::memset(body_fields, 0, sizeof body_fields);
        Actors([&](uint32_t a, bool) {
            if (const uint32_t q = U(a + 0x178); Ptr(q)) for (uint32_t o = 0; o < 0x218; o++) body_fields[o] = (body_fields[o] ^ U(q + o * 4)) * 16777619u;
        });
        std::fputs(" bf=", f);
        for (uint32_t v : body_fields) std::fprintf(f, "%08x", v);
        std::fputs(" pl=", f);
        Actors([&](uint32_t a, bool) {
            const uint32_t b = Bones(a), q = U(a + 0x17C);
            if (!b || !Ptr(q)) return;
            std::fprintf(f, "%u:%X:%u:", U(a + 0x14C), a, unsigned((U(a + 0x8C) >> 5) & 1));  // id, address, drawn
            for (uint32_t i = 0; i < b; i++) { uint32_t h = 0; for (uint32_t o = 0; o < 64; o += 4) h = (h ^ U(q + i * 64 + o)) * 16777619u; std::fprintf(f, "%04x", (h ^ h >> 16) & 0xFFFF); }
            std::fputc(',', f);
        });
    }
    std::fputc(10, f);
    static uint32_t rows = 0;
    if (++rows % 30 == 0) std::fflush(f);
}
// hooks.cpp TickCount: the frame starts (the logic may run next): nothing of ours may still be in place
// PON_OBJS_LOAD="a,b,period" (test): every frame is held up by a..b ms, back and forth over period seconds: a falling and swinging frame rate
// PON_OBJS_HITCH="ms,every" (test): one frame of that length every so many seconds
static void TestHitch() {
    static const std::array<double, 2> c = [] { std::array<double, 2> c{}; if (const char* e = std::getenv("PON_OBJS_HITCH")) std::sscanf(e, "%lf,%lf", &c[0], &c[1]); return c; }();
    if (!(c[1] > 0) || !InLevel()) return;
    static double next = Us() + c[1] * 1e6;
    const double t0 = Us();
    if (t0 < next) return;
    next = t0 + c[1] * 1e6;
    while (Us() - t0 < c[0] * 1000) YieldProcessor();
}
static void TestLoad() {
    static const std::array<double, 3> c = [] { std::array<double, 3> c{}; if (const char* e = std::getenv("PON_OBJS_LOAD")) std::sscanf(e, "%lf,%lf,%lf", &c[0], &c[1], &c[2]); return c; }();
    if (!(c[2] > 0) || !InLevel()) return;
    const double t0 = Us(), ms = c[0] + (c[1] - c[0]) * (0.5 - 0.5 * std::cos(t0 / 1e6 * 6.283185307 / c[2]));
    while (Us() - t0 < ms * 1000) YieldProcessor();
}
void PonObjsFrameStart() {
    EndDraws();
    TestLoad(), TestHitch();
    HashState();
    // PON_OBJS_BURST_TICKS="700,760": a PON_BURST burst starts when that many logic ticks have run (with --net-det: the same moment in every run)
    static const std::vector<uint64_t> at = [] { std::vector<uint64_t> v; const char* e = std::getenv("PON_OBJS_BURST_TICKS"); while (e && *e) { char* q; const uint64_t n = std::strtoull(e, &q, 10); if (q == e) break; v.push_back(n); e = *q ? q + 1 : q; } return v; }();
    static size_t next = 0;
    if (next < at.size() && app::g_game_ticks.load() >= at[next]) next++, gpu::g_capture = true;
}

// the renderer takes the camera for everything queued after it (scene +0x2AED4 = view x projection)
X86_EXTERN_FUNC(__imp__sub_0015F444);
// LOCAL (PON): the light's eye. The shaders take view matrix and eye from [0x367894] (+0x1C, +0x10), and 0x17333F fills that only in the scene's begin (0x157BCA),
// before the frame's logic: every picture was lit from where the camera stood a picture ago, and the first one after a camera cut from the other shot's place
// (white patches on a face, a bright floor: 5:4 ticks 410, 846, 951). Filled again here with the camera this picture is drawn with. PON_EYE_FIX=0: as the title does it
static void LightEye(X86Context& ctx, uint32_t view, const Cam& shown) {
    static const bool on = [] { const char* v = std::getenv("PON_EYE_FIX"); return !(v && *v == '0'); }();
    const uint32_t at = U(0x367894);
    if (!on || !Ptr(at)) return;
    float v[16], e[3];
    Get(view + kView, v, 64), Get(view + kEye, e, 12);
    Put(view + kView, shown.v, 64), Put(view + kEye, shown.eye, 12);
    const X86Context keep = ctx;
    ctx.ecx = at;
    kernel::CallGuest(ctx, 0x17333F, {});
    ctx = keep;
    Put(view + kView, v, 64), Put(view + kEye, e, 12);
}
X86_FUNC(sub_0015F444) {
    pon_netdiff::ViewWatchHook(ctx, "15F444", false);
    const uint32_t view = U(kCurView);
    const bool main_scene = kernel::R32(ctx.esp) == kRetMainScene;  // before the call: it pops its return address
    const bool main = main_scene && g_open;
    if (main) {
        const Cam now = ReadCam(view);
        if (g_ticked && !g_tick_seen) {
            g_tick_seen = true;
            g_prev = g_cur, g_have_prev = g_have_cur, g_cur = now, g_have_cur = true;
            g_cut = !g_have_prev || IsCut(g_prev, g_cur);
            if (g_cut) g_cuts++, g_cut_tick = g_tick;
        } else if (!g_ticked && g_have_cur && std::memcmp(now.v, g_cur.v, 64) != 0) {
            g_cam_off_tick++;
        }
        g_shown = g_blend && !g_cut ? Between(g_prev, g_cur, g_alpha) : now;
        if (g_blend && !g_cut) {
            float v[16], p[16];
            Get(view + kView, v, 64), Get(view + kProj, p, 64);
            Put(view + kView, g_shown.v, 64), Put(view + kProj, g_shown.proj, 64);
            __imp__sub_0015F444(ctx, base);
            Put(view + kView, v, 64), Put(view + kProj, p, 64);
            LightEye(ctx, view, g_shown);
            pon_netdiff::ViewWatchHook(ctx, "15F444", true);
            return;
        }
    }
    __imp__sub_0015F444(ctx, base);
    if (main_scene) LightEye(ctx, view, ReadCam(view));
    pon_netdiff::ViewWatchHook(ctx, "15F444", true);
}

// the further views (monitors: the TV wall on 15:0). 0xA83C9 makes each view object anew every frame from its own keyed camera path (matrix +0x238, eye
// +0x27C, fov +0x80 / +0x298), so nothing has to go back. Each has its own cut test, a tight one: a shot change on a screen is often a small move
struct Extra { Cam prev, cur; uint32_t tick = 0; bool cut = true; };
Extra g_extra[7];
uint64_t g_extra_cuts = 0;
namespace { void ForgetExtra() { for (Extra& e : g_extra) e.tick = 0; } }
X86_EXTERN_FUNC(__imp__sub_000A83C9);
X86_FUNC(sub_000A83C9) {
    pon_netdiff::ViewWatchHook(ctx, "A83C9", false);
    __imp__sub_000A83C9(ctx, base);
    pon_netdiff::ViewWatchHook(ctx, "A83C9", true);
    if (LogOn()) { g_views = 0; for (uint32_t i = 0; i < 7; i++) g_views += U(0x303E04 + i * 4) != 0; }  // here: 0xA8647 empties the slots before this and may after
    if (!g_open || Mode() < 1) return;
    for (uint32_t i = 0; i < 7; i++) {
        const uint32_t view = U(0x303E04 + i * 4);
        if (!view) continue;
        Extra& e = g_extra[i];
        if (g_ticked) {
            const bool seen = e.tick && e.tick + 1 == g_tick;
            e.prev = e.cur, e.cur = ReadCam(view), e.tick = g_tick;
            const float deg = 2 * std::acos(std::min(1.0f, std::fabs(Dot(ToQ(e.prev.v), ToQ(e.cur.v))))) * 57.29578f;
            const float move = std::hypot(e.cur.eye[0] - e.prev.eye[0], e.cur.eye[1] - e.prev.eye[1], e.cur.eye[2] - e.prev.eye[2]);
            e.cut = !seen || !(deg < 10) || !(move < 40) || std::max(e.prev.fov, e.cur.fov) > 1.15f * std::min(e.prev.fov, e.cur.fov);
            if (seen && e.cut && g_extra_cuts++ < 60) LOGI("objs: view %u cut: tick %llu, %.1f deg, %.1f units, fov %.3f -> %.3f", i, (unsigned long long)app::g_game_ticks.load(), deg, move, e.prev.fov, e.cur.fov);
        }
        if (!g_blend || e.cut || e.tick != g_tick) continue;
        const Cam c = Between(e.prev, e.cur, g_alpha);
        Put(view + kView, c.v, 64), Put(view + kEye, c.eye, 12), Put(view + 0x80, &c.fov, 4), Put(view + kFov, &c.fov, 4);
    }
}

// the BG pass: visible test 0xC3AE9, draw 0xC3A1A. The main view's gets its own prepare with the shown camera; the shown view
// object then stays in for the draws (0x159583, 0x17334C read it) until EndDraws
X86_EXTERN_FUNC(__imp__sub_000C3AE9);
X86_FUNC(sub_000C3AE9) {
    const uint32_t view = U(kCurView), gs = U(kGame);
    if (g_open && g_blend && !g_cut && !g_bg_view && !(U(gs) & 0x800)) {
        const double t0 = Us();
        g_view_at = view;
        g_view0.resize(kViewSize), g_view1.resize(kViewSize);
        Get(view, g_view0.data(), kViewSize);
        g_sector_flags.clear();
        Sections([](uint32_t, uint32_t s) { g_sector_flags.push_back({s, U(s)}); });
        Put(view + kView, g_shown.v, 64), Put(view + kEye, g_shown.eye, 12);
        kernel::W32(view + kFov, [] { uint32_t v; std::memcpy(&v, &g_shown.fov, 4); return v; }());
        const X86Context keep = ctx;
        // each section counts the visibility calls since it was last seen (+8, 0x45EB7) and stays on the list for 250 of them (0x45E5E): ours is not one
        static std::vector<uint32_t> age;
        age.clear();
        for (const auto& [a, v] : g_sector_flags) age.push_back(U(a + 8));
        kernel::CallGuest(ctx, 0x41F84, {});
        size_t i = 0;
        for (const auto& [a, v] : g_sector_flags) kernel::W32(a + 8, age[i++]);
        ctx = keep;
        Put(view + kView, g_shown.v, 64);  // the prepare added the shake once more; the shown matrix has it
        g_us += Us() - t0;
        g_bg_view = true;
        __imp__sub_000C3AE9(ctx, base);
        Get(view, g_view1.data(), kViewSize);
        return;
    }
    __imp__sub_000C3AE9(ctx, base);
}

// the queue (cull + pose computation + queue)
void PonSplitRenderStart();  // LOCAL (PON) agent/split60: split.cpp: player 2's camera before the render's first prepare
X86_EXTERN_FUNC(__imp__sub_000A8647);
X86_FUNC(sub_000A8647) {
    pon_netdiff::ViewWatchHook(ctx, "render A8647", false);
    PonSplitRenderStart();
    EndDraws();
    static const bool toggled = EnvOn("PON_ENGINE_SMOOTH_TOGGLE");
    const bool use = (Mode() > 0 || (!toggled && (LogOn() || WatchOn()))) && InLevel() && gpu::g_split_view.load(std::memory_order_relaxed) < 0 && (!pon_net::Active() || EnvOn("PON_DET_REDRAW"));
    app::EngineSmoothHold(!use);  // off in netplay and split screen (not tested there); --net-det tests on one PC keep it
    if (!use) {
        g_have_cur = g_have_prev = false;
        g_blend = false;
        if (!g_pose.empty()) g_pose.clear();  // g_tick stands still meanwhile: what is kept would look like the last tick's when it comes on again
        g_moving.clear(), g_sections.clear();
        ForgetExtra();
        if (toggled && LogOn() && InLevel()) {  // test: rows while off, the picture is the tick's
            g_ticked = app::SmoothNoted(g_alpha), g_alpha = 1, g_n_actors = g_n_blended = g_n_snapped = g_n_props = 0, g_us = 0;
            g_shown = ReadCam(U(kCurView));
            LogRow();
        }
        __imp__sub_000A8647(ctx, base);
        pon_netdiff::ViewWatchHook(ctx, "render A8647", true);
        return;
    }
    const double t0 = Us();
    const uint64_t c0 = LogOn() ? Cycles() : 0;
    g_us = 0, g_cyc = 0;
    g_frames++;
    float alpha = 1;
    g_ticked = app::SmoothNoted(alpha);
    // the shown time (ticks + alpha) never goes back: an alpha below the last one inside the same tick keeps the last one
    if (!g_ticked && alpha < g_alpha - 1e-4f) {
        if (g_backs++ < 20) LOGI("objs: the place went back inside a tick (%.3f -> %.3f): kept", g_alpha, alpha);
        alpha = g_alpha;
    }
    g_alpha = alpha;
    g_blend = Mode() > 0 && alpha < 0.9999f;
    g_n_actors = g_n_blended = g_n_snapped = g_n_props = 0;
    g_tick_seen = false;
    g_open = true;
    if (g_ticked) g_tick++;
    if (WatchOn()) WatchStart();
    if (g_ticked && Mode() >= 2) BeforePoses();
    if (Mode() >= 4) {
        if (g_ticked) CaptureProps();
        // the main camera's cut is known only at 0x15F444, after the props are queued from: look at it now (the logic has moved it already)
        if (g_ticked) g_cut_ahead = g_have_cur && IsCut(g_cur, ReadCam(U(kCurView)), true);
        if (g_blend && !g_cut_ahead) BlendProps();
    }
    g_views = 0;
    g_us += Us() - t0;
    if (LogOn()) g_cyc += Cycles() - c0;
    __imp__sub_000A8647(ctx, base);
    const double t1 = Us();
    const uint64_t c1 = LogOn() ? Cycles() : 0;
    if (g_ticked) CapturePoses();
    if (g_blend && !g_cut && Mode() >= 2) BlendPoses(Mode() == 2);
    g_us += Us() - t1;
    if (LogOn()) g_cyc += Cycles() - c1;
    if (LogOn()) LogRow();
    pon_netdiff::ViewWatchHook(ctx, "render A8647", true);
}

// the main loop's body: present of the last picture, this frame's draws. After it the tick's values go back
void PonSplitDrawStart(uint32_t loop_obj);  // split.cpp
X86_EXTERN_FUNC(__imp__sub_00159438);
X86_FUNC(sub_00159438) {
    PonSplitDrawStart(ctx.ecx);
    __imp__sub_00159438(ctx, base);
    EndDraws();
}

// PON_OBJS_ALLOC=<file>: every call of the title's two allocators: tick, inside queue..draw or not, size, callers, address
static void NoteAlloc(int which, uint32_t size, uint32_t ret, uint32_t ret2, uint32_t p) {
    static FILE* f = [] { const char* v = std::getenv("PON_OBJS_ALLOC"); return v && *v ? std::fopen(v, "w") : nullptr; }();
    if (f) std::fprintf(f, "%llu %d %d %X %08X %08X %08X\n", (unsigned long long)app::g_game_ticks.load(), int(g_open), which, size, ret, ret2, p);
}
#define PON_ALLOC_HOOK(addr, n) \
    X86_EXTERN_FUNC(__imp__sub_##addr); \
    X86_FUNC(sub_##addr) { \
        static const bool on = std::getenv("PON_OBJS_ALLOC") != nullptr; \
        if (!on) return __imp__sub_##addr(ctx, base); \
        const uint32_t sp = ctx.esp, ret = U(sp), size = U(sp + 4), ret2 = U(sp + 16); \
        __imp__sub_##addr(ctx, base); \
        NoteAlloc(n, size, ret, ret2, ctx.eax); \
    }
PON_ALLOC_HOOK(00046AC8, 1)
PON_ALLOC_HOOK(00046B8A, 2)

// the particle systems' step (virtual, 0x13489A). Measured (j15): called in the DRAW phase, 0x159438 > 0x1593E3 > 0x166203 > 0x137F38
X86_EXTERN_FUNC(__imp__sub_0013489A);
X86_FUNC(sub_0013489A) {
    // it emits by what the current view sees (0x134B77, 0x134BA9, 0x134C1A) and draws from the particles' random numbers: it gets the tick's
    // own view and sections, so the emission does not depend on the interpolation. The particles are drawn with the shown camera (0x15F444)
    if (!g_bg_view) return __imp__sub_0013489A(ctx, base);
    static std::vector<uint8_t> shown(kViewSize);
    static std::vector<uint32_t> want;
    Get(g_view_at, shown.data(), kViewSize);
    std::vector<uint8_t> tick = shown;
    for (uint32_t o = 0; o + 4 <= kViewSize; o += 4)  // what we changed, unless the draw has written it since
        if (std::memcmp(&g_view0[o], &g_view1[o], 4) != 0 && std::memcmp(&shown[o], &g_view1[o], 4) == 0) std::memcpy(&tick[o], &g_view0[o], 4);
    Put(g_view_at, tick.data(), kViewSize);
    want.clear();
    for (const auto& [a, v] : g_sector_flags) want.push_back(U(a)), kernel::W32(a, (U(a) & ~5u) | (v & 5u));
    __imp__sub_0013489A(ctx, base);
    for (uint32_t o = 0; o + 4 <= kViewSize; o += 4)  // back to the shown view; what the step wrote stays
        if (std::memcmp(&tick[o], &shown[o], 4) != 0 && std::memcmp(kernel::HostPtr(g_view_at + o), &tick[o], 4) == 0) std::memcpy(kernel::HostPtr(g_view_at + o), &shown[o], 4);
    size_t i = 0;
    for (const auto& [a, v] : g_sector_flags) kernel::W32(a, (U(a) & ~5u) | (want[i++] & 5u));
}

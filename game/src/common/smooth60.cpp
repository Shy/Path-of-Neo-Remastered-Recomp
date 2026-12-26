// LOCAL (PON) agent/pace60 + agent/smooth: smooth_60 and the pacing log (research/HANDOFF_smooth.md, research/pace60_status.md).
//
// The game's logic runs 30 ticks a second at any frame rate (src/game/hooks.cpp, 0x40D80); the frames in between redraw
// the same tick, so 60 presents a second carry only 30 different pictures. smooth_60 makes every present a new picture
// without touching the logic: each draw's vertex constants (the camera's view-projection, world matrices, bone palettes)
// are matched with the same draw on the frame before; a register the game changed ramps from its old value to the new
// one (agent/smooth: per register, see SmoothBeforeDraw), the draw made with old + (new - old) * alpha, alpha being the frame's place between the two ticks (0.5 on the tick frame and 1.0 on the
// redraw at 60 fps; 0.25, 0.5, 0.75, 1.0 at 120). The picture trails the logic by part of a tick (half a tick on the tick
// frame at 60). Draws with no match, and draws whose constants jump (a teleport, a fast spin), are drawn as the game made
// them; a jump of the camera rows (a camera cut) turns the blend off for the rest of the tick (agent/smooth).
//
// agent/smooth changes: one pass over the 192 registers per draw (was up to three), the record buffers keep their memory
// from tick to tick (no map rebuild every tick), the camera-cut latch, and telemetry for the proofs: the camera rows as
// drawn and the pad-poll / swap times of each frame in the "g" rows of the pacing log (scripts/smooth_stat.py).
//
// PON_PACELOG=1: logs\pace[-instance].csv. "g" rows (one per game present): us, ticked, alpha (-1: not blending), draws
// blended, matched, all, title blanks, us of the frame's first pad poll (-1 none), us at the swap, cut, then the camera's
// rows c-94..c-91 as drawn (16 floats, all 0 when no camera draw was seen). "p" rows (render thread, after Present): us,
// us inside Present, DXGI present count, refresh count, flags, game fps.
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "gpu/backend.h"  // LOCAL (PON) agent/coop: gpu::g_split_view

namespace app {
namespace {

using Regs = std::array<std::array<float, 4>, 192>;

// one draw's constants as the game made them on the last frame it was drawn, and (agent/smooth) per register the value
// before its last change and when that change came: each register ramps from its old value to its new one on its own
// timeline. The game moves the camera rows on the frame AFTER the logic tick (camera 0x148C1F runs per frame and follows
// the new tick a frame later; base60 run: the camera changed only on redraw frames), so one alpha for every register
// put the camera of a tick frame half a tick backwards (new60 run 2026-12-23: steps 3:1 with a back-step).
struct Rec {
    Regs made;                 // as the game made them, last frame
    Regs from;                 // per register: the value before its last change (== made when not ramping)
    uint32_t change[192];      // per register: frame number of that change
    uint8_t off[192];          // per register: frames after the tick frame the change came (0 objects, 1 the camera)
    uint64_t ramp[3];          // registers still ramping
    uint32_t seen = 0;         // frame number it was last drawn on
};
struct Bucket {
    std::vector<Rec> recs;  // slots in draw order, updated in place
    uint32_t cursor = 0;    // this frame's draws of the key so far
    uint32_t frame = 0;     // frame number the cursor belongs to
};
using Map = std::unordered_map<uint64_t, Bucket>;

// what changed between a recorded draw and this one (agent/smooth: one pass)
struct Diff {
    uint8_t idx[192];
    uint32_t n = 0;
    float moved = 0, size = 0, cam_moved = 0, cam_size = 0;
    bool finite = true, cam = false;
    float Ratio() const { return size > 0 ? moved / size : 0.0f; }
    float CamRatio() const { return cam_size > 0 ? cam_moved / cam_size : 0.0f; }  // rows c-94..c-91 alone
};
void DiffRegs(const Regs& p, const Regs& c, Diff& d) {
    d.n = 0;
    d.moved = d.size = d.cam_moved = d.cam_size = 0;
    d.finite = true;
    d.cam = false;
    for (uint32_t r = 0; r < 192; r++) {
        if (std::memcmp(p[r].data(), c[r].data(), 16) == 0) continue;
        d.idx[d.n++] = uint8_t(r);
        if (r >= 2 && r <= 5) d.cam = true;  // c-94..c-91: the scene camera's view-projection
        for (int j = 0; j < 4; j++) {
            if (!(std::isfinite(p[r][j]) && std::isfinite(c[r][j]))) {
                d.finite = false;
                continue;
            }
            d.moved += std::fabs(c[r][j] - p[r][j]);
            d.size += std::fabs(c[r][j]) + std::fabs(p[r][j]);
            if (r >= 2 && r <= 5) d.cam_moved += std::fabs(c[r][j] - p[r][j]), d.cam_size += std::fabs(c[r][j]) + std::fabs(p[r][j]);
        }
    }
}

struct Smooth {
    // set by the frame's tick decision (hooks.cpp), read at its first draw
    std::atomic<bool> noted{false}, note_ticked{false};
    std::atomic<float> note_alpha{1.0f};
    // the frame being drawn
    bool open = false, active = false, frame_ticked = false;
    bool cut = false;  // agent/smooth: the camera jumped this tick: no blending until the next tick
    bool cam_judged = false;  // agent/smooth: this frame's scene camera draw (its first perspective-camera draw) was seen
    uint32_t judged = 0, judge_jumped = 0;  // LOCAL (PON) agent/smooth: perspective draws judged / jumped this frame (the cut vote)
    float cam_ema = 0;        // agent/smooth: the scene camera's usual change (L1 of rows c-94..c-91), cuts left out
    float alpha = 1.0f, last_alpha = 1.0f;
    Map recs;                    // every draw of the last frames, by key, in draw order
    uint32_t frame = 1;          // frame number (each frame with draws)
    uint32_t since_tick = 1000;  // frames since the last tick frame
    float alpha_hist[64];        // the alpha of frame n at [n % 64] (1: not blending)
    // the draw being made: registers changed, to put back
    std::vector<std::pair<uint32_t, std::array<float, 4>>> saved;
    uint64_t saved_pieces = 0;  // LOCAL (PON): a bit per 4 registers in saved (agent/opt's vsc dirty bits)
    // counts for the log
    uint32_t draws = 0, matched = 0, blended = 0, jumped = 0;
    uint64_t sum_draws = 0, sum_blended = 0, sum_jumped = 0, frames = 0, frames_blended = 0, cuts = 0;
    // telemetry (agent/smooth)
    bool cam_have = false;
    float cam[16] = {};
    long long poll_us = -1, swap_us = -1;
    Smooth() {
        for (float& v : alpha_hist) v = 1.0f;
    }
    float AlphaAt(uint32_t n) const { return frame - n < 64 ? alpha_hist[n % 64] : 1.0f; }
};
Smooth g_s;

bool EnvSet(const char* n, bool& v) {
    const char* e = std::getenv(n);
    if (!e || !*e) return false;
    v = *e != '0';
    return true;
}

// the pacing log
struct PaceLog {
    std::mutex lock;
    FILE* f = nullptr;
    LARGE_INTEGER freq{}, t0{};
    bool on = false;
    PaceLog() {
        const char* v = std::getenv("PON_PACELOG");
        on = v && *v && *v != '0';
        if (!on) return;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        std::string name = "pace";
        if (Instance() > 1) name += "-" + std::to_string(Instance());
        const auto path = ExeDir() / "logs" / (name + ".csv");
        f = _wfopen(path.wstring().c_str(), L"w");
        if (f) std::fprintf(f, "kind,us,a,b,c,d,e,f\n");
        LOGI("pacelog: %s %s", path.string().c_str(), f ? "open" : "could not be opened");
    }
    long long Us() const {
        LARGE_INTEGER n;
        QueryPerformanceCounter(&n);
        return (long long)((n.QuadPart - t0.QuadPart) * 1000000 / freq.QuadPart);
    }
};
PaceLog& Log() {
    static PaceLog l;
    return l;
}

}  // namespace

// LOCAL (PON) agent/coop: split screen (local co-op) draws player 1's view on tick frames and player 2's on the frames between,
// so each draw's "frame before" is the OTHER player's view: run cpA2 logged a camera cut on every other frame (300 of 600) and
// blended the rest against the other camera. Each view is drawn 30 times a second anyway, so nothing is lost: no blending while
// split is on (the old path); single player is unchanged. PON_SMOOTH60_SPLIT=1 keeps blending under split (for tests).
bool SplitBlocksSmooth() {
    static const bool keep = std::getenv("PON_SMOOTH60_SPLIT") && std::atoi(std::getenv("PON_SMOOTH60_SPLIT")) == 1;
    // LOCAL (PON) agent/split60: both views drawn every frame (gpu::g_split_two_pass): each view has its own records (the key
    // per view in SmoothBeforeDraw), so each draw's frame before is its own view's: blending stays on
    const bool split = gpu::g_split_view.load(std::memory_order_relaxed) >= 0 && !keep && !gpu::g_split_two_pass.load(std::memory_order_relaxed);
    static bool was = false;
    if (split != was) { was = split; LOGI("smooth60: %s while split screen is %s", split ? "off" : "back on", split ? "on" : "off"); }
    return split;
}

// LOCAL (PON) agent/cutfix, 2026-12-24: no in-between pictures in cutscenes and films: characters step to a new pose at a cut,
// some a tick before or after the camera, and both smoothers drew a torn picture between (15:0 intro, 16 cuts). The game's own
// pictures are shown, as on the console. Stopgap until the smoothers know such steps. PON_CUT_SMOOTH=1: smooth cutscenes too.
static bool CutsceneNoSmooth() {
    static const bool keep = std::getenv("PON_CUT_SMOOTH") != nullptr;
    return !keep && CutsceneActive();
}
bool SmoothSetting() {
    if (CutsceneNoSmooth()) return false;  // LOCAL (PON) agent/cutfix
    static const int env = [] {
        bool v;
        return EnvSet("PON_SMOOTH60", v) ? int(v) : -1;
    }();
    return env >= 0 ? env == 1 : Get().smooth_60;
}

// LOCAL (PON) agent/objsmooth
int EngineSmoothMode() {
    static const int m = [] {
        const char* v = std::getenv("PON_ENGINE_SMOOTH");
        const std::string s = v ? v : "";
        if (s.empty()) return -1;
        return s == "0" ? 0 : s == "cam" ? 1 : s == "neo" ? 2 : s == "chars" ? 3 : 4;
    }();
    if (CutsceneNoSmooth()) return 0;  // LOCAL (PON) agent/cutfix
    if (m < 0) return Get().engine_smooth ? 4 : 0;
    static const double toggle = [] { const char* v = std::getenv("PON_ENGINE_SMOOTH_TOGGLE"); return v ? std::atof(v) : 0.0; }();  // test: on and off, seconds each
    if (toggle > 0 && int(std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() / toggle) & 1) return 0;
    return m;  // on its own, not tied to smooth_60 (agent/logic60: 60 Hz moves with smooth_60 off, this between them above 60)
}
static bool g_objs_held = false;
void EngineSmoothHold(bool off) { g_objs_held = off; }
bool EngineSmoothHeld() { return g_objs_held; }
static bool g_objs_ticked = false;
static float g_objs_alpha = 1.0f;
bool SmoothNoted(float& alpha) {  // once per frame; a frame without a note (the settings menu holds the logic): no tick, the state as it is
    alpha = g_objs_alpha;
    const bool ticked = g_objs_ticked;
    g_objs_ticked = false, g_objs_alpha = 1.0f;
    return ticked;
}

void SmoothNoteFrame(bool ticked, float alpha) {
    g_objs_ticked = ticked, g_objs_alpha = std::clamp(alpha, 0.0f, 1.0f);  // LOCAL (PON) agent/objsmooth
    g_s.note_ticked = ticked;
    g_s.note_alpha = std::clamp(alpha, 0.0f, 1.0f);
    g_s.noted = true;
    // a new picture for the motion vectors (agent/mv, objmv) and FSR: a tick, or (smooth_60) a new place between ticks
    static const bool det = std::getenv("PON_DET_REDRAW") != nullptr;  // LOCAL (PON) agent/objsmooth: tests with K frames a tick, as in SmoothFrameActive
    const bool on = (SmoothSetting() || EngineSmoothMode()) && (GameFps() > 30.0 || det) && !SplitBlocksSmooth();
    if (ticked || (on && std::fabs(g_s.note_alpha - g_s.last_alpha) > 1e-4f)) g_visual_ticks.fetch_add(1, std::memory_order_relaxed);
    g_s.last_alpha = on ? g_s.note_alpha.load() : 1.0f;
}

bool SmoothFrameActive() {
    Smooth& s = g_s;
    if (s.open) return s.active;
    s.open = true;
    s.active = false;
    s.frame++;
    s.draws = s.matched = s.blended = s.jumped = 0;
    s.cam_judged = false;
    s.judged = s.judge_jumped = 0;  // LOCAL (PON)
    const bool noted = s.noted.exchange(false);
    s.frame_ticked = noted && s.note_ticked;
    if (!noted || !SmoothSetting() || (EngineSmoothMode() && !g_objs_held) || (GameFps() <= 30.0 && !std::getenv("PON_DET_REDRAW")) || SplitBlocksSmooth()) {  // LOCAL (PON) agent/objsmooth: the engine does it
        s.since_tick = 1000;
        s.alpha = 1.0f;
        s.alpha_hist[s.frame % 64] = 1.0f;
        return false;
    }
    s.alpha = s.note_alpha;
    if (s.note_ticked) {
        s.since_tick = 0;
        s.cut = false;
    } else {
        s.since_tick = std::min(s.since_tick + 1, 1000u);
    }
    s.alpha_hist[s.frame % 64] = s.alpha;
    // keys not drawn for 2 s go; a map that keeps growing starts again
    if (s.frame % 512 == 0) {
        if (s.recs.size() > 8192) {
            s.recs.clear();
        } else {
            for (auto it = s.recs.begin(); it != s.recs.end();)
                it = s.frame - it->second.frame > 120 ? s.recs.erase(it) : std::next(it);
        }
    }
    s.active = true;
    return true;
}

// agent/smooth: each draw is matched every frame with the same draw on the frame before (same key, same place in the
// draw order; a few draws of one mesh whose order changed: the nearest). A register the game changed starts a ramp from
// the value shown last frame to the new one; it is shown at the alpha the tick timeline had "off" frames earlier, off being
// how many frames after the tick frame the change came. So the objects (changed on the tick frame) show 0.5 then 1.0 at
// 60 fps as before, and the camera rows (changed one frame later) show 0.5 on the frame after the tick and 1.0 on the next
// tick frame: every present moves the camera by the same half tick, none goes back. A jump (teleport, camera cut) ends the
// ramps at once; a camera cut stops all blending until the next tick.
// LOCAL (PON) agent/flicker: why the last draw was drawn as made: 1 new slot, 2 not drawn last frame, 3 another draw
// (slot far off), 4 not finite, 5 camera cut / own jump, 6 nothing ramping; 0 blended
static int g_reason = 0;
static Rec* g_last_r = nullptr;  // LOCAL (PON) agent/flicker: the record of the last draw that reached the blend
static int SmoothBeforeDrawImpl(float (*vsc)[4], uint64_t key) {
    Smooth& s = g_s;
    if (!s.active) return 0;
    g_last_r = nullptr;  // LOCAL (PON) agent/flicker
    s.draws++;
    // LOCAL (PON) agent/split60: player 2's pass (drawn first in the frame) keeps its own record set: a draw of her view is
    // matched only with the same draw of her view on the frame before, never with player 1's
    if (gpu::g_split_view.load(std::memory_order_relaxed) == 1 && gpu::g_split_two_pass.load(std::memory_order_relaxed))
        key ^= 0x9E3779B97F4A7C15ull;
    Regs& cur = *reinterpret_cast<Regs*>(vsc);
    const uint32_t f = s.frame;
    Bucket& b = s.recs[key];
    if (b.frame != f) b.frame = f, b.cursor = 0;
    const uint32_t i = b.cursor++;
    auto init = [&](Rec& r) {
        r.made = cur;
        r.from = cur;
        r.ramp[0] = r.ramp[1] = r.ramp[2] = 0;
        r.seen = f;
    };
    if (i >= b.recs.size()) {
        b.recs.emplace_back();
        init(b.recs.back());
        return g_reason = 1, 0;  // LOCAL (PON) agent/flicker: reason code
    }
    Rec* r = &b.recs[i];
    if (r->seen != f - 1) {  // not drawn last frame: nothing to ramp from
        init(*r);
        return g_reason = 2, 0;  // LOCAL (PON) agent/flicker: reason code
    }
    Diff d;
    DiffRegs(r->made, cur, d);
    // several draws of one key and this slot is far off: the nearest of the later slots drawn last frame (order changed)
    if (b.recs.size() > 1 && b.recs.size() <= 24 && d.Ratio() >= 0.1f) {
        auto dist = [&](const Rec& x) {
            float t = 0;
            const float* pa = &x.made[0][0];
            const float* pb = &cur[0][0];
            for (size_t n = 0; n < 192 * 4; n++) {
                const float v = std::fabs(pa[n] - pb[n]);
                t += v == v ? v : 1e6f;
            }
            return t;
        };
        float best = dist(*r);
        uint32_t bj = i;
        for (uint32_t j = i + 1; j < b.recs.size(); j++) {
            if (b.recs[j].seen != f - 1) continue;
            const float dj = dist(b.recs[j]);
            if (dj < best) best = dj, bj = j;
        }
        if (bj != i) {
            std::swap(b.recs[i], b.recs[bj]);
            r = &b.recs[i];
            DiffRegs(r->made, cur, d);
        }
    }
    // several draws of one key and the slot is still far off (or too many to search): not the same draw. Start again
    // from this one, no blend, and it is no camera cut (agent/smooth round 2: 276 false cuts a minute from these)
    if (b.recs.size() > 1 && d.Ratio() >= 0.1f) {
        init(*r);
        return g_reason = 3, 0;  // LOCAL (PON) agent/flicker: reason code
    }
    if (!d.finite) {
        init(*r);
        return g_reason = 4, 0;  // LOCAL (PON) agent/flicker: reason code
    }
    s.matched++;
    static const float limit = [] {
        const char* v = std::getenv("PON_SMOOTH60_JUMP");
        return v && *v ? float(std::atof(v)) : 0.35f;
    }();
    const bool jump = d.n && d.Ratio() > limit;
    if (jump) s.jumped++;
    // a camera cut. LOCAL (PON) agent/smooth, round 4: EVERY draw with a perspective camera in c-94..c-91 (the PonCamNote
    // test) whose camera rows jump (turn > limit relative, or move > PON_SMOOTH60_CUT_X times the scene camera's usual
    // change and > PON_SMOOTH60_CUT_MIN) snaps itself: no blend, every ramp ended. At a real cut that is every draw of the
    // scene (no picture half way between the shots: suite run new60d); a key that is another object this frame (combat 7:0,
    // same rotation, world translation 222 vs 500: 320 false cuts in 45 s when one draw decided for all) snaps alone.
    // The tick-long cut (no blending until the next tick) is voted at the frame end: most of the judged draws jumped.
    bool self_jump = false;
    {
        const auto &z = cur[4], &w = cur[5];
        if (std::fabs(z[0] - w[0]) + std::fabs(z[1] - w[1]) + std::fabs(z[2] - w[2]) < 0.01f && std::fabs(w[0]) + std::fabs(w[2]) > 0.1f) {
            static const float kTimes = [] { const char* v = std::getenv("PON_SMOOTH60_CUT_X"); return v && *v ? float(std::atof(v)) : 8.0f; }();
            static const float kFloor = [] { const char* v = std::getenv("PON_SMOOTH60_CUT_MIN"); return v && *v ? float(std::atof(v)) : 60.0f; }();
            const bool first = !s.cam_judged;
            s.cam_judged = true;
            s.judged++;
            if (d.cam) {
                const float moved = d.cam_moved;
                if (d.CamRatio() > limit || (moved > kFloor && moved > kTimes * s.cam_ema)) {
                    self_jump = true;
                    s.judge_jumped++;
                } else if (first && !s.cut) {  // the scene camera's usual change: the frame's first perspective draw
                    s.cam_ema = s.cam_ema == 0 ? moved : s.cam_ema * 0.8f + moved * 0.2f;
                }
            }
        }
    }
    const uint8_t off = uint8_t(std::min<uint32_t>(s.since_tick, 255));
    for (uint32_t k = 0; k < d.n; k++) {
        const uint32_t reg = d.idx[k];
        const uint64_t bit = 1ull << (reg & 63);
        uint64_t& word = r->ramp[reg >> 6];
        if (jump || s.cut || self_jump) {
            r->from[reg] = cur[reg];
            word &= ~bit;
        } else {
            // from: what was shown last frame (the end of the last ramp, or a point on it)
            if (word & bit) {
                const float pa = s.AlphaAt(f - 1 - r->off[reg]);
                for (int j = 0; j < 4; j++) r->from[reg][j] += (r->made[reg][j] - r->from[reg][j]) * pa;
            } else {
                r->from[reg] = r->made[reg];
            }
            r->off[reg] = off;
            r->change[reg] = f;
            word |= bit;
        }
        r->made[reg] = cur[reg];
    }
    r->seen = f;
    if (s.cut || self_jump) {  // a camera cut this tick (or this draw's camera jumped): show what the game made, end every ramp
        if (r->ramp[0] | r->ramp[1] | r->ramp[2]) {
            r->from = r->made;
            r->ramp[0] = r->ramp[1] = r->ramp[2] = 0;
        }
        return g_reason = 5, 0;  // LOCAL (PON) agent/flicker: reason code
    }
    g_last_r = r;  // LOCAL (PON) agent/flicker
    s.saved.clear();
    s.saved_pieces = 0;
    for (uint32_t w = 0; w < 3; w++) {
        for (uint64_t bits = r->ramp[w]; bits; bits &= bits - 1) {
            const uint32_t reg = w * 64 + uint32_t(__builtin_ctzll(bits));
            const float a = s.AlphaAt(f - r->off[reg]);
            if (a >= 0.9999f) {  // the ramp is done
                r->from[reg] = r->made[reg];
                r->ramp[w] &= ~(1ull << (reg & 63));
                continue;
            }
            auto& c = cur[reg];
            s.saved.push_back({reg, c});
            s.saved_pieces |= 1ull << (reg >> 2);
            for (int j = 0; j < 4; j++) c[j] = r->from[reg][j] + (r->made[reg][j] - r->from[reg][j]) * a;
        }
    }
    if (!s.saved.empty()) s.blended++;
    g_reason = s.saved.empty() ? 6 : 0;  // LOCAL (PON) agent/flicker
    return int(s.saved.size());
}

// LOCAL (PON) agent/flicker diagnosis: PON_FLK_SMOOTHCHK=1. Within one frame, draws whose vertex constants were made the
// same (per group of 4 registers) must be drawn the same, or two passes over one surface (a wall's base and its lightmap,
// detail, decal or shadow pass) land at different places: z-fighting and swimming layers. Counts the draws that broke this
// and logs examples: the group, and whether this draw and the first draw of that value were blended.
namespace {
struct ChkEntry { uint64_t drawn; uint64_t key; bool blended; int reason; };
std::unordered_map<uint64_t, ChkEntry> g_chk;
uint32_t g_chk_frame = 0;
uint64_t g_chk_bad = 0, g_chk_draws = 0, g_chk_frames_bad = 0, g_chk_group[48] = {};
uint32_t g_chk_logged = 0, g_chk_bad_frame = 0;
uint64_t g_chk_why[2][8] = {};
uint32_t g_chk_logged_frame = 0;  // [first draw of the value blended?][the as-made side's reason]
uint64_t Fnv(const void* p, size_t n, uint64_t h = 1469598103934665603ull) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}
}  // namespace
static void SmoothCheck(const Regs& made, const Regs& drawn, uint64_t key, bool blended) {
    Smooth& s = g_s;
    if (g_chk_frame != s.frame) {
        if (g_chk_bad_frame) g_chk_frames_bad++;
        g_chk.clear();
        g_chk_frame = s.frame;
        g_chk_bad_frame = 0;
        if (s.frame % 600 == 0)
            LOGI("flk smoothchk why (as-made side): first blended: new %llu notlast %llu far %llu nan %llu cut %llu noramp %llu | first as made: new %llu notlast %llu far %llu nan %llu cut %llu noramp %llu",
                 (unsigned long long)g_chk_why[1][1], (unsigned long long)g_chk_why[1][2], (unsigned long long)g_chk_why[1][3], (unsigned long long)g_chk_why[1][4], (unsigned long long)g_chk_why[1][5], (unsigned long long)g_chk_why[1][6],
                 (unsigned long long)g_chk_why[0][1], (unsigned long long)g_chk_why[0][2], (unsigned long long)g_chk_why[0][3], (unsigned long long)g_chk_why[0][4], (unsigned long long)g_chk_why[0][5], (unsigned long long)g_chk_why[0][6]);
        if (s.frame % 600 == 0)
            LOGI("flk smoothchk: %llu of %llu draws drawn other than an earlier draw of the same constants this frame, in %llu frames; groups c%d:%llu c%d:%llu c%d:%llu (by count: first 3)",
                 (unsigned long long)g_chk_bad, (unsigned long long)g_chk_draws, (unsigned long long)g_chk_frames_bad,
                 [] { int b = 0; for (int i = 1; i < 48; i++) if (g_chk_group[i] > g_chk_group[b]) b = i; return b * 4 - 96; }(), (unsigned long long)*std::max_element(g_chk_group, g_chk_group + 48), -96, (unsigned long long)g_chk_group[0], -92, (unsigned long long)g_chk_group[1]);
    }
    g_chk_draws++;
    bool bad = false;
    for (int g = 0; g < 48; g++) {
        const uint64_t hm = Fnv(&made[g * 4], 64, uint64_t(g) * 0x9E3779B97F4A7C15ull);
        const uint64_t hd = Fnv(&drawn[g * 4], 64);
        auto [it, fresh] = g_chk.try_emplace(hm, ChkEntry{hd, key, blended, g_reason});
        if (fresh || it->second.drawn == hd) continue;
        if (!bad) g_chk_bad++, g_chk_bad_frame++;
        bad = true;
        g_chk_group[g]++;
        g_chk_why[it->second.blended][blended ? it->second.reason : g_reason]++;
        if (g_chk_logged < 40 && g >= 0 && g_chk_logged_frame != s.frame + g) {
            g_chk_logged_frame = s.frame + g;
            g_chk_logged++;
            LOGI("flk smoothchk: frame %u alpha %.3f draw %u key %016llX group c%d: drawn %s (why %d), the first draw of this value (key %016llX) %s (why %d); made row0 %.4f %.4f %.4f %.4f drawn %.4f %.4f %.4f %.4f",
                 s.frame, double(s.alpha), s.draws, (unsigned long long)key, g * 4 - 96, blended ? "blended" : "as made", g_reason,
                 (unsigned long long)it->second.key, it->second.blended ? "blended" : "as made", it->second.reason, made[g * 4][0], made[g * 4][1], made[g * 4][2], made[g * 4][3],
                 drawn[g * 4][0], drawn[g * 4][1], drawn[g * 4][2], drawn[g * 4][3]);
        }
    }
}

// LOCAL (PON) agent/flicker: one blend per value per frame (PON_SMOOTH_SYNC=0: the old per-draw blend). smooth_60 blends
// each draw on its own history (matched by key and place in the draw order), so draws whose vertex constants the game made
// the same could be drawn with different constants in one frame: one draw ramped a register from last frame's value while
// another draw of the same value had no ramp (its record already held the value, it was new, not drawn last frame, or
// another draw took its slot) and was drawn as made. Measured (PON_FLK_SMOOTHCHK, research/log_flicker.md): a third of
// all draws in Lobby 7:0, over half in Market 12:2. Two passes over one wall (base, lightmap, detail, decal, shadow) or
// one mesh drawn in pieces with one palette then land a fraction of a tick apart: z-fighting, shimmering wall textures,
// shadows that swim, worst while the camera turns. Now, per group of 4 registers, the first draw of the frame that
// blended a made value decides what every later draw of that made value in that group is drawn with. Groups whose 16
// floats are all 0 or +-1 are left out (identity rows and zeros mean different things in different shaders).
namespace {
struct SyncSlot {
    uint64_t h;
    uint32_t gen;
    uint32_t idx;
};
constexpr uint32_t kSyncSlots = 8192;
SyncSlot g_sync[kSyncSlots];
std::vector<std::array<float, 16>> g_sync_vals;
uint32_t g_sync_gen = 0, g_sync_frame = 0;
uint64_t g_sync_mask = 0;  // groups some draw registered this frame
// per group: the made value last looked up and what it found (-1 nothing, -2 trivial): consecutive draws mostly share a
// group's value (the camera, a mesh's palette), so most look-ups are one 64 byte compare
float g_sync_last[48][16];
int32_t g_sync_last_idx[48];
uint32_t g_sync_last_gen[48];
uint64_t g_sync_draws = 0, g_sync_fixed = 0, g_sync_groups = 0, g_sync_us_x100 = 0, g_sync_full = 0, g_blend_us_x100 = 0;
inline uint64_t GroupHash(const float* p, uint32_t g) {
    uint64_t v[8];
    std::memcpy(v, p, 64);
    uint64_t h = (uint64_t(g) + 1) * 0x9E3779B97F4A7C15ull;
    for (uint64_t x : v) h = (h ^ x) * 0xFF51AFD7ED558CCDull, h ^= h >> 32;
    return h | 1;
}
inline bool Trivial(const float* p) {
    for (int i = 0; i < 16; i++)
        if (p[i] != 0.0f && p[i] != 1.0f && p[i] != -1.0f) return false;
    return true;
}
// the slot of h this frame, or the empty slot where it goes (nullptr: table full)
inline SyncSlot* SyncFind(uint64_t h, bool& found) {
    for (uint32_t i = 0, at = uint32_t(h) & (kSyncSlots - 1); i < 64; i++, at = (at + 1) & (kSyncSlots - 1)) {
        SyncSlot& sl = g_sync[at];
        if (sl.gen != g_sync_gen) return found = false, &sl;
        if (sl.h == h) return found = true, &sl;
    }
    return found = false, nullptr;
}
}  // namespace

static int SyncDraw(float (*vsc)[4], const float (*made)[4], int n) {
    Smooth& s = g_s;
    if (g_sync_frame != s.frame) {
        g_sync_frame = s.frame;
        g_sync_gen++;
        g_sync_vals.clear();
        g_sync_mask = 0;
        if (s.frame % 600 == 0 && g_sync_draws)
            LOGI("smooth60 sync: %llu draws, %llu made consistent (%llu groups), table full %llu, %.1f us a frame (the blend itself %.1f us)",
                 (unsigned long long)g_sync_draws, (unsigned long long)g_sync_fixed, (unsigned long long)g_sync_groups,
                 (unsigned long long)g_sync_full, g_sync_us_x100 / 100.0 / 600.0, g_blend_us_x100 / 100.0 / 600.0),
                g_sync_us_x100 = 0, g_blend_us_x100 = 0;
    }
    if (s.cut) return n;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    g_sync_draws++;
    const uint64_t mine = n ? s.saved_pieces : 0;  // groups this draw blended
    uint64_t todo = (g_sync_mask | mine) & ((1ull << 48) - 1);
    bool fixed = false;
    uint64_t have_bits[3] = {0, 0, 0};  // registers already in s.saved
    bool have_built = false;
    for (; todo; todo &= todo - 1) {
        const uint32_t g = uint32_t(__builtin_ctzll(todo));
        const float* m = &made[g * 4][0];
        float* cur = &vsc[g * 4][0];
        int32_t idx;
        SyncSlot* sl = nullptr;
        uint64_t h = 0;
        if (g_sync_last_gen[g] == g_sync_gen && std::memcmp(g_sync_last[g], m, 64) == 0 && (!(mine >> g & 1) || g_sync_last_idx[g] >= 0)) {
            idx = g_sync_last_idx[g];
        } else {
            if (Trivial(m)) {
                idx = -2;
            } else {
                bool found;
                h = GroupHash(m, g);
                sl = SyncFind(h, found);
                idx = found ? int32_t(sl->idx) : -1;
            }
            std::memcpy(g_sync_last[g], m, 64);
            g_sync_last_idx[g] = idx;
            g_sync_last_gen[g] = g_sync_gen;
        }
        if (idx == -2) continue;
        if (idx >= 0) {
            const float* want = g_sync_vals[size_t(idx)].data();
            if (std::memcmp(cur, want, 64) == 0) continue;
            // drawn as the first draw of this made value was: save the made registers to put back after the draw
            if (!have_built) {
                for (const auto& sv : s.saved) have_bits[sv.first >> 6] |= 1ull << (sv.first & 63);
                have_built = true;
            }
            for (uint32_t reg = g * 4; reg < g * 4 + 4; reg++) {
                const bool have = have_bits[reg >> 6] >> (reg & 63) & 1;
                if (!have) {
                    if (s.saved.empty()) s.saved_pieces = 0;
                    std::array<float, 4> o;
                    std::memcpy(o.data(), made[reg], 16);
                    s.saved.push_back({reg, o});
                }
            }
            s.saved_pieces |= 1ull << g;
            std::memcpy(cur, want, 64);
            g_sync_groups++;
            fixed = true;
        } else if (mine >> g & 1) {
            if (!sl) { g_sync_full++; continue; }
            g_sync_last_idx[g] = int32_t(g_sync_vals.size());
            sl->h = h;
            sl->gen = g_sync_gen;
            sl->idx = uint32_t(g_sync_vals.size());
            g_sync_vals.emplace_back();
            std::memcpy(g_sync_vals.back().data(), cur, 64);
            g_sync_mask |= 1ull << g;
        }
    }
    if (fixed) g_sync_fixed++, n = int(s.saved.size());
    LARGE_INTEGER t1, fq;
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&fq);
    g_sync_us_x100 += uint64_t((t1.QuadPart - t0.QuadPart) * 100000000 / fq.QuadPart);
    return n;
}

int SmoothBeforeDraw(float (*vsc)[4], uint64_t key) {
    static const bool chk = std::getenv("PON_FLK_SMOOTHCHK") != nullptr;
    static const bool sync = [] { const char* v = std::getenv("PON_SMOOTH_SYNC"); return !(v && *v == '0'); }();
    if (!g_s.active || (!chk && !sync)) return SmoothBeforeDrawImpl(vsc, key);
    static Regs made;
    LARGE_INTEGER b0, b1, fq;
    QueryPerformanceCounter(&b0);
    made = *reinterpret_cast<Regs*>(vsc);
    int n = SmoothBeforeDrawImpl(vsc, key);
    QueryPerformanceCounter(&b1);
    QueryPerformanceFrequency(&fq);
    g_blend_us_x100 += uint64_t((b1.QuadPart - b0.QuadPart) * 100000000 / fq.QuadPart);
    if (sync) n = SyncDraw(vsc, reinterpret_cast<const float (*)[4]>(made.data()), n);
    if (chk) SmoothCheck(made, *reinterpret_cast<Regs*>(vsc), key, n > 0);
    return n;
}

void SmoothAfterDraw(float (*vsc)[4]) {
    Regs& cur = *reinterpret_cast<Regs*>(vsc);
    for (const auto& [r, v] : g_s.saved) cur[r] = v;
    g_s.saved.clear();
}
uint64_t SmoothSavedPieces() { return g_s.saved_pieces; }  // LOCAL (PON)

// agent/smooth: telemetry. The camera rows of the frame as drawn (after any blend): the first draw whose c-92 and c-91
// rows are the same direction (a perspective camera; the test of PonCamNote in xdk/d3d8.cpp).
void SmoothNoteDrawn(const float (*vsc)[4]) {
    Smooth& s = g_s;
    if (s.cam_have || !Log().on) return;
    const float *z = vsc[4], *w = vsc[5];
    if (std::fabs(z[0] - w[0]) + std::fabs(z[1] - w[1]) + std::fabs(z[2] - w[2]) < 0.01f && std::fabs(w[0]) + std::fabs(w[2]) > 0.1f) {
        std::memcpy(s.cam, vsc[2], sizeof(s.cam));
        s.cam_have = true;
    }
}
void SmoothNotePoll() {
    Smooth& s = g_s;
    if (s.poll_us < 0 && Log().on) s.poll_us = Log().Us();
}
void SmoothNoteSwap() {
    if (Log().on) g_s.swap_us = Log().Us();
}

void SmoothEndFrame() {
    Smooth& s = g_s;
    if (!s.open) SmoothFrameActive();
    const bool was_active = s.active;
    // LOCAL (PON) agent/smooth: the cut vote. Most of the frame's perspective draws jumped (at least 3 judged): a camera
    // cut, no blending until the next tick (each of those draws has already snapped itself)
    if (was_active && !s.cut && s.judged >= 3 && s.judge_jumped * 2 > s.judged) s.cut = true, s.cuts++;
    s.open = false;
    s.frames++;
    s.sum_draws += s.draws;
    s.sum_blended += s.blended;
    s.sum_jumped += s.jumped;
    if (s.blended) s.frames_blended++;
    if (s.frames % 600 == 0 && was_active)
        LOGI("smooth60: last 600 frames: %llu with blended draws, %.0f draws/frame, %.0f blended, %.1f not blended (jump), %llu camera cuts so far",
             (unsigned long long)s.frames_blended, s.sum_draws / 600.0, s.sum_blended / 600.0, s.sum_jumped / 600.0,
             (unsigned long long)s.cuts);
    if (s.frames % 600 == 0) s.sum_draws = s.sum_blended = s.sum_jumped = s.frames_blended = 0;
    PaceLog& l = Log();
    if (l.on && l.f) {
        std::lock_guard<std::mutex> g(l.lock);
        const float* c = s.cam;
        std::fprintf(l.f,
                     "g,%lld,%d,%.4f,%u,%u,%u,%u,%lld,%lld,%d,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f\n",
                     l.Us(), int(s.frame_ticked), double(was_active ? s.alpha : -1.0f), s.blended, s.matched, s.draws,
                     g_title_blanks.load(std::memory_order_relaxed), s.poll_us, s.swap_us, int(s.cut), c[0], c[1], c[2], c[3], c[4],
                     c[5], c[6], c[7], c[8], c[9], c[10], c[11], c[12], c[13], c[14], c[15]);
    }
    s.cam_have = false;
    std::memset(s.cam, 0, sizeof(s.cam));
    s.poll_us = -1;
    s.swap_us = -1;
}

void PaceLogPresent(long long present_us, uint32_t present_count, uint32_t refresh_count, uint32_t flags) {
    PaceLog& l = Log();
    if (!l.on || !l.f) return;
    std::lock_guard<std::mutex> g(l.lock);
    std::fprintf(l.f, "p,%lld,%lld,%u,%u,%u,%u\n", l.Us(), present_us, present_count, refresh_count, flags, unsigned(GameFps()));
    static uint32_t n = 0;
    if (++n % 300 == 0) std::fflush(l.f);
}

bool PaceLogOn() { return Log().on; }

}  // namespace app

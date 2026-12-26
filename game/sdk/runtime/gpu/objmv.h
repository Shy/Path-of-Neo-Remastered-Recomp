// LOCAL (PON): motion vectors of moving things (Stage B) and the reactive / transparency mask (Stage C) for DLSS and FSR.
// research/dlss_plan.md section 4, research/objmv_status.md. The D3D12 renderer draws each matched scene draw a second
// time into a motion target: the same translated vertex program run with this frame's vertex constants and again with
// the constants the same draw had on the last real game frame (30 a second), so skinned characters (bones in the
// constants), moving enemies and debris get their own motion. Draws with no match write "no object motion" (the
// sentinel) and keep the camera motion of agent/mv's full screen pass. See-through draws (blended, no depth write) mark
// the reactive mask instead.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace gpu {

// the game's logic tick count as the draws in the render stream see it (render_thread.cpp Op::ObjMvTick). A frame whose
// draws see the same count as the last real frame is a redraw of the same moment (research/framerate_audit.md section 2)
inline std::atomic<uint64_t> g_objmv_tick{0};
inline std::atomic<bool> g_objmv_tick_fed{false};  // the threaded backend feeds it; without it the renderer reads app::g_game_ticks

// motion texels that hold this (either channel) mean "no object motion here": the camera motion stays
inline constexpr float kObjMvSentinel = 32768.0f;

struct ObjMvConfig {
    bool on = true;        // PON_OBJMV=0 turns the whole thing off
    bool debug = false;    // PON_OBJMVDEBUG=1: the motion drawn over the scene in colour
    bool reactive = true;  // PON_OBJMV_REACTIVE=0
    bool zequal = true;    // PON_OBJMV_ZFUNC=ge: depth test greater-equal (reversed depth) instead of equal
    float max_px = 0.25f;  // motion longer than this share of the target's width is not trusted (sentinel)
    static const ObjMvConfig& Get();
};

// The draw's vertex program as HLSL (VertexHlsl, before ReversedDepthHlsl) made into the motion pass's: the program
// body run a second time with the previous constants (cbuffer register b2, cprev[192] then mvp), its screen position
// and this frame's handed to the pixel shader in TEXCOORD6/7. Empty when the source does not have the expected shape.
std::string ObjMvVertexHlsl(const std::string& vs);
// the motion pass's pixel shader for ObjMvVertexHlsl's output; dump: also SV_Target1 (RGBA32F guest pixel x, y, w, draw id)
std::string ObjMvPixelHlsl(bool dump);
// a pixel shader that writes the sentinel (a draw with no match covers what was there), for the draw's own VOut
std::string ObjMvSentinelHlsl(bool dump);
// the draw's own pixel shader made to write its see-through amount to an R8 target (MAX blended).
// mode 0: alpha blended (the alpha), 1: additive (brightest channel, times alpha when alpha_scaled)
std::string ObjMvReactiveHlsl(const std::string& ps, int mode, bool alpha_scaled);

// the constant buffer at b2
struct ObjMvConstants {
    float cprev[192][4];
    float mvp[4];  // x, y: host pixels per guest pixel; z: longest trusted motion in host pixels; w: draw id + 1 (dump)
};

// Draws matched to the same draw on the last real frame.
class ObjMvMatcher {
public:
    using Regs = std::array<std::array<float, 4>, 192>;
    // a draw of the current frame; returns last real frame's constants for it, or null (first sight, or no match)
    const Regs* Match(uint64_t key, const Regs& vsc, uint32_t& ordinal, float& distance);
    // the frame ends: real keeps this frame's draws as "last real frame" for the next one, else they are dropped
    void EndFrame(bool real);
    void Reset();
    struct Stats {
        uint32_t draws = 0, matched = 0, unmatched = 0, multi = 0, reordered = 0;
    };
    Stats stats, last_stats;

private:
    struct Entry {
        Regs vsc;
        bool used = false;
    };
    std::unordered_map<uint64_t, std::vector<Entry>> prev_, cur_;
};

}  // namespace gpu

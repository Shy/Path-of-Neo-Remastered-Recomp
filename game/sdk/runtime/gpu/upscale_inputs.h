// LOCAL (PON): shared contract between the motion-vector work (agent/mv, agent/objmv) and the DLSS / FSR backends
// (agent/dlss, agent/fsr). research/dlss_plan.md. The renderer fills one UpscaleInputs per real game frame (30 a second,
// the frames the game's logic actually advanced); a backend reads it and either upscales, generates frames, or both.
// Fields may be null/zero while a producer is not built yet: a backend must check `valid` bits and fall back.
#pragma once
#include <cstdint>

struct ID3D12Resource;
struct ID3D12GraphicsCommandList;

namespace gpu {

struct UpscaleInputs {
    enum Valid : uint32_t {
        kColor = 1u << 0,         // scene colour before the HUD (render size)
        kDepth = 1u << 1,         // scene depth (render size), D3D convention: 0 near, 1 far unless depth_inverted
        kMotion = 1u << 2,        // motion vectors (render size), RG16F, in render pixels, current -> previous position
        kHud = 1u << 3,           // HUD / UI layer with alpha (output size), premultiplied
        kHudless = 1u << 4,       // final picture without HUD (output size), for frame generation
        kReactive = 1u << 5,      // R8 mask (render size): 1 = see-through / particle, do not trust history
        kMatrices = 1u << 6,      // view_proj and prev_view_proj filled
        kObjectMotion = 1u << 7,  // motion includes moving objects (agent/objmv), not camera only
    };
    // LOCAL (PON) agent/hud: hud = premultiplied RGBA16F (rgb = HUD colour, a = 1 - its see-through share, the mean of
    // the per-channel share), output size: final = hud.rgb + (1 - hud.a) * hudless. hudless = the scene with its post
    // effects and no HUD at output size (the upscaler's output when one ran, else the scene scaled), R8G8B8A8 or the
    // scene's format. Both filled at Present (after the HUD draws), so read them from Present on, not at SceneMotion.
    uint32_t valid = 0;

    ID3D12Resource* color = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* motion = nullptr;
    ID3D12Resource* hud = nullptr;
    ID3D12Resource* hudless = nullptr;
    ID3D12Resource* reactive = nullptr;
    // D3D12_RESOURCE_STATES each resource is in when handed over (the backend must return it to this state)
    uint32_t color_state = 0, depth_state = 0, motion_state = 0, hud_state = 0, hudless_state = 0, reactive_state = 0;

    uint32_t render_w = 0, render_h = 0;  // size the game scene was drawn at
    uint32_t output_w = 0, output_h = 0;  // swap chain size

    // row-major, as the guest vertex constants hold them (d3d8.cpp g_pon_vp: rows x, y, z, w)
    float view_proj[4][4] = {};
    float prev_view_proj[4][4] = {};
    float jitter_x = 0, jitter_y = 0;  // sub-pixel offset applied this frame, in render pixels (0 when no upscaler asks)
    float motion_scale_x = 1, motion_scale_y = 1;  // multiply motion texels by these to get render pixels
    bool depth_inverted = false;
    bool reset = false;          // camera cut, level load, pause exit: drop history
    bool cutscene = false;       // app::CutsceneActive(): frame generation must be off
    bool menu_or_load = false;   // menus, loading, paused: frame generation off
    double frame_time_ms = 0;    // real time since the last real game frame
    uint64_t frame_index = 0;    // counts real game frames
};

// Producer side (renderer + motion work) fills this once per real frame, before the HUD is drawn.
// Returns null when no real frame was finished this present (a redraw of the same tick).
const UpscaleInputs* CurrentUpscaleInputs();

// Jitter requested by the active upscaler for the next frame (render pixels). The renderer adds it to the projection.
void SetUpscaleJitter(float x, float y);

// LOCAL (PON): HUD split (agent/hud, research/hud_status.md). While on, the HUD / UI the game draws over its 3D scene goes
// into its own layer at output size instead of onto the scene; at Present the scene (upscaled by the SceneUpscaler when one
// is set) and the layer are put together again. With no upscaler the picture is the same as without the split.
// PON_HUDSPLIT=1 turns it on from the start; SetSceneUpscaler(fn) turns it on while fn is set. Any thread.
void SetHudSplit(bool on);
bool HudSplit();

// What the renderer hands the upscaler once per present, on the render thread, at Present, after every draw of the frame
// and before the HUD goes on (the scene then holds everything the game drew in 3D, including smoke drawn after the glow).
// Record into cl. Descriptor heaps, root signature and pipeline may be changed: the renderer sets its own again after.
struct SceneUpscaleArgs {
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12Resource* scene = nullptr;     // the game's scene target itself (render size), no HUD on it
    uint32_t scene_state = 0;            // D3D12_RESOURCE_STATES on hand-over; leave it in this state
    uint32_t scene_format = 0;           // DXGI_FORMAT (B8G8R8A8_UNORM in Path of Neo)
    uint32_t render_w = 0, render_h = 0;
    ID3D12Resource* output = nullptr;    // write the upscaled scene here (output size, R8G8B8A8_UNORM, UAV + RTV allowed)
    uint32_t output_state = 0;           // D3D12_RESOURCE_STATES on hand-over; leave it in this state
    uint32_t output_format = 0;
    uint32_t output_w = 0, output_h = 0;
    const UpscaleInputs* inputs = nullptr;  // this frame's (depth, motion, jitter, reset...), null on a redraw of the same tick
    bool hud_in_scene = false;           // part of the HUD had to go onto the scene this frame (see hud_status.md): no clean split
    uint64_t present = 0;                // present counter
};
// Returns true when it wrote output; false = not this frame (the scene is then scaled to output size, as today).
using SceneUpscaler = bool (*)(const SceneUpscaleArgs& args, void* user);
// null fn removes it. fn runs on the render thread; set it from any thread.
void SetSceneUpscaler(SceneUpscaler fn, void* user);

}  // namespace gpu

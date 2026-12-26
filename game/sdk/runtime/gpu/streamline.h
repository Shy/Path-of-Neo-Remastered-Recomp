// LOCAL (PON): NVIDIA Streamline (DLSS Frame Generation, DLSS Super Resolution / DLAA, Reflex) for the Direct3D 12
// renderer. research/dlss_plan.md, research/dlss_status.md, research/dlss_license.md.
//
// Streamline is loaded at run time from the official signed DLLs beside the exe (sl.interposer.dll and its plugins,
// copied from the SDK by the build). No DLLs, a bad signature, a card without support: every call here does nothing and
// the renderer runs as before. Manual hooking (ProgrammingGuideManualHooking.md): the renderer keeps its native device;
// only the swap chain is made through Streamline's factory proxy, and the queue through its device proxy.
#pragma once
#include <cstdint>

struct ID3D12Device;
struct ID3D12Resource;
struct ID3D12GraphicsCommandList;
struct IDXGIAdapter1;

namespace gpu::nvsl {

// what the card and driver can do, from slIsFeatureSupported on the adapter and slDLSSGGetState
struct Support {
    bool loaded = false;  // Streamline started
    bool dlss = false;    // Super Resolution / DLAA (RTX 20+)
    bool dlssg = false;   // Frame Generation (RTX 40+)
    bool reflex = false;
    bool pcl = false;
    uint32_t fg_max = 0;  // generated frames per real one the card allows (1 = 2x only, 3 = up to 4x on RTX 50...)
    bool fg_vsync = false;
    bool fg_dynamic = false;
};

// Once per process, before the device is made. False: Streamline is not there or not usable (logged once).
bool Startup();
// After CreateDevice: the adapter's support; then the native device. False: nothing of Streamline is used this run.
void CheckAdapter(IDXGIAdapter1* adapter);
bool SetDevice(ID3D12Device* native);
const Support& Supported();
bool Active();  // started and the device is set
// slUpgradeInterface: *iface becomes Streamline's proxy (it keeps its own reference to the base). False: unchanged.
bool Upgrade(void** iface);
// DLSS-G plugin loaded or not; the swap chain must be made again after a change (DLSS-G guide section 18)
void SetFgLoaded(bool on);
bool FgLoaded();
void FreeFg();  // LOCAL (PON) agent/int: slFreeResources(DLSS-G) with the GPU idle, before its swap chain goes for good
void Shutdown();  // before the device goes
// LOCAL (PON): gpu_caps.txt beside the exe for the launcher (app/gpu_caps.h): the adapter (null: the one seen last) and
// what Streamline said about it. Called after the device is set and again when DLSS-G's limits are known.
void SaveCaps(IDXGIAdapter1* adapter);

// --- per frame -------------------------------------------------------------------------------------------------------
// The title's thread: the start and the end of a game frame (Reflex sleep, PC latency markers). frame counts presents.
void TitleFrameStart(uint32_t frame);
void TitleFrameEnd(uint32_t frame);
// The render thread: the frame now being drawn (set at each present by the threaded renderer, else counted here)
void SetRenderFrame(uint32_t frame);
uint32_t RenderFrame();
void RenderSubmitStart();
void RenderSubmitEnd();
void PresentStart();
void PresentEnd();  // also moves RenderFrame on

// common constants of this frame (row-major, row vectors: p_clip = p_world * M)
struct Camera {
    bool valid = false;  // false: identity matrices (no camera motion known)
    float view_proj[4][4] = {};
    float prev_view_proj[4][4] = {};
    float jitter_x = 0, jitter_y = 0;  // render pixels
    float mvec_scale_x = 1, mvec_scale_y = 1;  // multiply the motion texels by these to get [-1,1] of the frame
    uint32_t render_w = 0, render_h = 0;
    bool depth_inverted = true;
    bool reset = false;
};
void SetConstants(const Camera& c);   // once per frame; a second call in the same frame is dropped
bool ConstantsSet();                  // this frame already has them

// Frame generation inputs, at the end of the 3D scene (before the HUD), on the render thread's list. Null resources
// clear the tags (menus, films, loading). Extents: x, y, w, h.
struct FgTags {
    ID3D12Resource* depth = nullptr;
    uint32_t depth_state = 0;
    ID3D12Resource* motion = nullptr;
    uint32_t motion_state = 0;
    ID3D12Resource* hudless = nullptr;
    uint32_t hudless_state = 0;
    uint32_t render[4] = {};   // depth / motion extent
    uint32_t output[4] = {};   // hudless extent, the picture's place in the back buffer
    bool subrect = false;      // the picture covers only part of the back buffer
};
void TagFg(ID3D12GraphicsCommandList* cl, const FgTags& t);
void ClearFgTags();

// DLSS-G on (multiplier 2..6, 0 off) or dynamic; called on the presenting thread before Present. Logs changes.
void SetFg(uint32_t multiplier, bool dynamic);
uint32_t FgMultiplier();  // what is on now (0 off)
bool FgVsyncOk();
// Statistics every few seconds into the log: real and generated frames from slDLSSGGetState, Reflex latency
void Poll();
// LOCAL (PON): window closing (WM_CLOSE, UI thread): DLSS-G is switched off on the next present and the call waits for that
// present (at most `ms`), so its pacer thread never runs against a destroyed window (crash in _nvngx.dll at exit, run
// 20261223_032442). Quitting() is read by the renderer; QuitPresented() is called after a present with DLSS-G off.
void QuitBeforeWindowGone(unsigned ms);
bool Quitting();
void QuitPresented();
// LOCAL (PON) agent/int: after that present the renderer holds its presents (QuitHold) and says so (QuitHeld); the window
// goes only then (QuitBeforeWindowGone waits for it)
bool QuitHold();
void QuitHeld();

// --- DLSS Super Resolution / DLAA ------------------------------------------------------------------------------------
// mode: 0 off, 1 DLAA, 2 quality, 3 balanced, 4 performance, 5 ultra performance. Returns the render size for an output.
bool DlssRenderSize(uint32_t mode, uint32_t out_w, uint32_t out_h, uint32_t& rw, uint32_t& rh);
struct DlssInputs {
    ID3D12Resource* color = nullptr;  uint32_t color_state = 0;
    ID3D12Resource* output = nullptr; uint32_t output_state = 0;
    ID3D12Resource* depth = nullptr;  uint32_t depth_state = 0;
    ID3D12Resource* motion = nullptr; uint32_t motion_state = 0;
    // LOCAL (PON) agent/int: optional R8 mask (render size), 1 = trust the current frame (agent/objmv's reactive mask), tagged
    // as kBufferTypeBiasCurrentColorHint
    ID3D12Resource* bias = nullptr;   uint32_t bias_state = 0;
    uint32_t render_w = 0, render_h = 0, out_w = 0, out_h = 0;
};
// Runs DLSS on cl (state of the list is the caller's to restore afterwards). False: not run, output untouched.
bool DlssEvaluate(ID3D12GraphicsCommandList* cl, uint32_t mode, const DlssInputs& in);

// Halton(2,3) jitter for frame n, in pixels within [-0.5, 0.5)
void Halton(uint32_t n, float& x, float& y);

}  // namespace gpu::nvsl

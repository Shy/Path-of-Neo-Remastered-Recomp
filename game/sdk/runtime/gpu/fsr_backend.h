// LOCAL (PON): AMD FidelityFX (FSR) upscaling and frame generation for the Direct3D 12 renderer, through AMD's official
// FidelityFX SDK (signed DLLs loaded at run time: amd_fidelityfx_loader_dx12.dll beside the exe). research/fsr_status.md.
// Kept out of d3d12.cpp on purpose (agent/dlss adds the same kind of backend): d3d12.cpp only calls into this.
#pragma once
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>

namespace gpu::fsr {

enum class Upscale : int { Off = -1, NativeAA = 0, Quality = 1, Balanced = 2, Performance = 3 };

struct Config {
    Upscale upscale = Upscale::Off;  // settings key upscaler = "fsr_native" | "fsr_quality" | "fsr_balanced" | "fsr_performance"
    bool framegen = false;           // frame_generation_mode = "fsr" (on/off stays frame_generation, F3)
    float sharpness = 0.2f;          // fsr_sharpness 0..100 (RCAS)
    bool debug_lines = false;        // PON_FSR_DEBUG=1: FSR's tear lines / reset markers on generated frames
};
const Config& Settings();  // the settings file and the PON_FSR_* test overrides, read once
bool Wanted();             // upscaling or FSR frame generation chosen: the renderer keeps the scene before the HUD and its depth
float RenderScaleFactor(); // multiply the render scale by this when upscaling (1 / FSR's ratio)
void SaveSettings(void* toml_table);  // app/settings.cpp Table(): writes the keys back so a launcher save keeps them

// the HUD back over the upscaled scene: t0 FSR's output, t1 the final picture (render size, HUD on it), t2 the scene
// before the HUD (render size). Where the final differs from the scene, the HUD is there: that pixel comes from t1.
// p0.x threshold, p0.y gain
inline constexpr const char* kHudHlsl = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; };
Texture2D up : register(t0);
Texture2D fin : register(t1);
Texture2D scn : register(t2);
SamplerState ls : register(s0);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float4 psmain(O i) : SV_Target {
    float4 u = up.SampleLevel(ls, i.uv, 0);
    float4 f = fin.SampleLevel(ls, i.uv, 0);
    float3 d = abs(f.rgb - scn.SampleLevel(ls, i.uv, 0).rgb);
    float m = saturate((max(d.r, max(d.g, d.b)) - p0.x) * p0.y);
    if (p1.x > 0) return float4(m, u.g * 0.5, u.b * 0.5, 1);
    return float4(lerp(u.rgb, f.rgb, m), 1);
}
)";

class Backend {
public:
    struct Image {
        ID3D12Resource* res = nullptr;
        DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
        D3D12_RESOURCE_STATES* state = nullptr;  // tracked here, shared with the renderer's Transition
    };
    // null when the SDK's DLLs are missing or nothing is wanted
    static std::unique_ptr<Backend> Create(ID3D12Device* dev, ID3D12CommandQueue* queue);
    virtual ~Backend() = default;

    virtual bool Upscaling() const = 0;
    virtual bool FrameGenSwapChain() const = 0;  // the swap chain is FSR's frame generation proxy
    // FSR frame generation mode: the renderer's swap chain is replaced by FSR's proxy (before its back buffers are taken)
    virtual bool WrapSwapChain(Microsoft::WRL::ComPtr<IDXGISwapChain3>& swap) = 0;
    virtual void BeforeResize() = 0;  // the contexts sized to the back buffer go (made again on use)
    // LOCAL (PON) agent/int: live switch away from FSR frame generation: its context and the proxy's context go (call before
    // the renderer releases its swap chain and back buffers; the GPU must be idle)
    virtual void UnwrapSwapChain() = 0;

    // the scene is done, the HUD not drawn yet: colour (render size) and depth (same size, may be null), both in COPY_SOURCE
    virtual void SceneDone(ID3D12GraphicsCommandList* cl, ID3D12Resource* colour, ID3D12Resource* depth, uint32_t w,
                           uint32_t h, uint32_t guest_h) = 0;
    virtual void SceneSize(uint32_t& w, uint32_t& h) const = 0;  // the last scene's
    virtual bool Scene(Image& out) = 0;                           // this frame's scene snapshot
    // FSR upscaling of this frame's scene to ow x oh: out (no HUD) left in PIXEL_SHADER_RESOURCE
    virtual bool Upscale(ID3D12GraphicsCommandList* cl, uint32_t ow, uint32_t oh, Image& out) = 0;
    // render targets of the renderer's passes (own RTV heap)
    virtual bool Composite(uint32_t w, uint32_t h, Image& out, D3D12_CPU_DESCRIPTOR_HANDLE& rtv) = 0;
    virtual bool Hudless(uint32_t w, uint32_t h, Image& out, D3D12_CPU_DESCRIPTOR_HANDLE& rtv) = 0;
    // once per present, before the list is submitted: FSR frame generation configured (on or off) and prepared
    struct Rect {
        int32_t x, y, w, h;
    };
    virtual void FrameGen(ID3D12GraphicsCommandList* cl, IDXGISwapChain* swap, bool on, ID3D12Resource* hudless,
                          uint32_t bb_w, uint32_t bb_h, Rect rect) = 0;
    virtual void EndFrame() = 0;  // after present: the next frame's jitter
};

}  // namespace gpu::fsr

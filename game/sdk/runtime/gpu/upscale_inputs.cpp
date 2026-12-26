// LOCAL (PON): the upscale inputs' shared state (upscale_inputs.h, research/dlss_plan.md, research/mv_status.md). The D3D12
// renderer fills one UpscaleInputs per real game frame at the end of the 3D scene (d3d12.cpp SceneMotion) and publishes it
// here until that present ends; DLSS / FSR read it with CurrentUpscaleInputs() on the render thread.
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>  // LOCAL (PON) agent/hud

#include "gpu/backend.h"
#include "gpu/upscale_inputs.h"

namespace gpu {
namespace {
std::atomic<bool> g_asked{false};
std::atomic<const UpscaleInputs*> g_current{nullptr};
std::atomic<float> g_jitter_x{0}, g_jitter_y{0};

bool EnvSet(const char* name) {
    const char* v = std::getenv(name);
    return v && *v && std::strcmp(v, "0") != 0;
}

// LOCAL (PON) agent/hud: the HUD split switch and the scene upscaler hook
std::atomic<int> g_hud_split{-1};  // -1 = not decided yet (PON_HUDSPLIT)
std::mutex g_upscaler_lock;
SceneUpscaler g_upscaler = nullptr;
void* g_upscaler_user = nullptr;
std::atomic<bool> g_have_upscaler{false};
}  // namespace

void SetHudSplit(bool on) { g_hud_split.store(on ? 1 : 0, std::memory_order_relaxed); }

bool HudSplit() {
    int v = g_hud_split.load(std::memory_order_relaxed);
    if (v < 0) {
        int want = EnvSet("PON_HUDSPLIT") ? 1 : 0;
        g_hud_split.compare_exchange_strong(v, want);
        v = g_hud_split.load(std::memory_order_relaxed);
    }
    return v > 0 || g_have_upscaler.load(std::memory_order_relaxed);
}

void SetSceneUpscaler(SceneUpscaler fn, void* user) {
    std::lock_guard lock(g_upscaler_lock);
    g_upscaler = fn;
    g_upscaler_user = user;
    g_have_upscaler.store(fn != nullptr, std::memory_order_relaxed);
}

bool CallSceneUpscaler(const SceneUpscaleArgs& a) {
    std::lock_guard lock(g_upscaler_lock);
    return g_upscaler && g_upscaler(a, g_upscaler_user);
}

bool HaveSceneUpscaler() { return g_have_upscaler.load(std::memory_order_relaxed); }

bool UpscaleInputsWanted() {
    static const bool env = [] {
        if (EnvSet("PON_MVDEBUG")) g_mv_debug.store(true);
        return EnvSet("PON_MV") || EnvSet("PON_MVDEBUG") || EnvSet("PON_MVDUMP");
    }();
    return env || g_asked.load(std::memory_order_relaxed) || g_mv_debug.load(std::memory_order_relaxed) || HudSplit();
}

const UpscaleInputs* CurrentUpscaleInputs() {
    g_asked.store(true, std::memory_order_relaxed);
    return g_current.load(std::memory_order_acquire);
}

void SetUpscaleJitter(float x, float y) {
    g_asked.store(true, std::memory_order_relaxed);
    g_jitter_x.store(x, std::memory_order_relaxed);
    g_jitter_y.store(y, std::memory_order_relaxed);
}

void PublishUpscaleInputs(const UpscaleInputs* in) { g_current.store(in, std::memory_order_release); }

void UpscaleJitter(float& x, float& y) {
    x = g_jitter_x.load(std::memory_order_relaxed);
    y = g_jitter_y.load(std::memory_order_relaxed);
}

}  // namespace gpu

// LOCAL (PON): NVIDIA Streamline for the Direct3D 12 renderer, see streamline.h. Without the SDK at build time
// (PON_STREAMLINE undefined) every function is an empty stub.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>

#include "app/app.h"
#include "app/gpu_caps.h"  // LOCAL (PON)
#include "core/log.h"
#include "gpu/streamline.h"

#ifdef PON_STREAMLINE
#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_helpers.h>
#include <sl_hooks.h>
#include <sl_matrix_helpers.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <sl_security.h>

// The core API, taken from sl.interposer.dll at run time (it is never linked, so the exe starts without it). The SDK's
// feature helpers (slDLSSGSetOptions, slReflexSleep...) call slGetFeatureFunction by name: these definitions serve them.
namespace {
HMODULE g_mod = nullptr;
PFun_slInit* p_slInit = nullptr;
PFun_slShutdown* p_slShutdown = nullptr;
PFun_slIsFeatureSupported* p_slIsFeatureSupported = nullptr;
PFun_slIsFeatureLoaded* p_slIsFeatureLoaded = nullptr;
PFun_slSetFeatureLoaded* p_slSetFeatureLoaded = nullptr;
PFun_slEvaluateFeature* p_slEvaluateFeature = nullptr;
PFun_slAllocateResources* p_slAllocateResources = nullptr;
PFun_slFreeResources* p_slFreeResources = nullptr;
PFun_slSetTagForFrame* p_slSetTagForFrame = nullptr;
PFun_slGetFeatureRequirements* p_slGetFeatureRequirements = nullptr;
PFun_slGetFeatureVersion* p_slGetFeatureVersion = nullptr;
PFun_slUpgradeInterface* p_slUpgradeInterface = nullptr;
PFun_slSetConstants* p_slSetConstants = nullptr;
PFun_slGetNativeInterface* p_slGetNativeInterface = nullptr;
PFun_slGetFeatureFunction* p_slGetFeatureFunction = nullptr;
PFun_slGetNewFrameToken* p_slGetNewFrameToken = nullptr;
PFun_slSetD3DDevice* p_slSetD3DDevice = nullptr;
}  // namespace

#define PON_SL_FWD(name, params, args)                                         \
    extern "C" sl::Result name params {                                        \
        return p_##name ? p_##name args : sl::Result::eErrorNotInitialized;    \
    }
PON_SL_FWD(slInit, (const sl::Preferences& pref, uint64_t v), (pref, v))
PON_SL_FWD(slShutdown, (), ())
PON_SL_FWD(slIsFeatureSupported, (sl::Feature f, const sl::AdapterInfo& a), (f, a))
PON_SL_FWD(slIsFeatureLoaded, (sl::Feature f, bool& l), (f, l))
PON_SL_FWD(slSetFeatureLoaded, (sl::Feature f, bool l), (f, l))
PON_SL_FWD(slEvaluateFeature, (sl::Feature f, const sl::FrameToken& t, const sl::BaseStructure** in, uint32_t n, sl::CommandBuffer* cb), (f, t, in, n, cb))
PON_SL_FWD(slAllocateResources, (sl::CommandBuffer* cb, sl::Feature f, const sl::ViewportHandle& v), (cb, f, v))
PON_SL_FWD(slFreeResources, (sl::Feature f, const sl::ViewportHandle& v), (f, v))
PON_SL_FWD(slSetTagForFrame, (const sl::FrameToken& t, const sl::ViewportHandle& v, const sl::ResourceTag* r, uint32_t n, sl::CommandBuffer* cb), (t, v, r, n, cb))
PON_SL_FWD(slGetFeatureRequirements, (sl::Feature f, sl::FeatureRequirements& r), (f, r))
PON_SL_FWD(slGetFeatureVersion, (sl::Feature f, sl::FeatureVersion& v), (f, v))
PON_SL_FWD(slUpgradeInterface, (void** i), (i))
PON_SL_FWD(slSetConstants, (const sl::Constants& c, const sl::FrameToken& t, const sl::ViewportHandle& v), (c, t, v))
PON_SL_FWD(slGetNativeInterface, (void* p, void** b), (p, b))
PON_SL_FWD(slGetFeatureFunction, (sl::Feature f, const char* n, void*& fn), (f, n, fn))
PON_SL_FWD(slGetNewFrameToken, (sl::FrameToken * &t, const uint32_t* i), (t, i))
PON_SL_FWD(slSetD3DDevice, (void* d), (d))
#undef PON_SL_FWD
#endif  // PON_STREAMLINE

namespace gpu::nvsl {

namespace {
Support g_support;
std::atomic<bool> g_started{false};
std::atomic<bool> g_device{false};
std::atomic<bool> g_fg_loaded{false};
std::atomic<uint32_t> g_render_frame{0};
std::atomic<bool> g_render_frame_given{false};
uint32_t g_const_frame = UINT32_MAX;  // render thread
uint32_t g_fg_mult = 0;
bool g_fg_dynamic = false;
bool g_fg_set_once = false;
app::GpuCaps g_caps;  // LOCAL (PON): adapter name / vendor / NGX versions for SaveCaps
}  // namespace

// LOCAL (PON): app/gpu_caps.h
void SaveCaps(IDXGIAdapter1* adapter) {
    if (adapter) {
        DXGI_ADAPTER_DESC1 d{};
        adapter->GetDesc1(&d);
        char name[256] = {};
        WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof name - 1, nullptr, nullptr);
        g_caps.adapter = name;
        g_caps.vendor = d.VendorId;
    }
    if (g_caps.adapter.empty()) return;
    g_caps.from_game = true;
    g_caps.dlss = g_support.dlss;
    g_caps.dlssg = g_support.dlssg;
    g_caps.fg_max = g_support.fg_max;
    g_caps.fg_dynamic = g_support.fg_dynamic;
    g_caps.reflex = g_support.reflex;
    app::WriteCaps(g_caps);
}

void Halton(uint32_t n, float& x, float& y) {
    auto h = [](uint32_t i, uint32_t b) {
        float f = 1, r = 0;
        while (i > 0) {
            f /= float(b);
            r += f * float(i % b);
            i /= b;
        }
        return r;
    };
    x = h((n % 32) + 1, 2) - 0.5f;
    y = h((n % 32) + 1, 3) - 0.5f;
}

#ifndef PON_STREAMLINE

bool Startup() {
    LOG_FIRST(1, "Streamline: not in this build (no SDK at build time): DLSS / Reflex off");
    return false;
}
void CheckAdapter(IDXGIAdapter1*) {}
bool SetDevice(ID3D12Device*) { return false; }
const Support& Supported() { return g_support; }
bool Active() { return false; }
bool Upgrade(void**) { return false; }
void SetFgLoaded(bool) {}
bool FgLoaded() { return false; }
void FreeFg() {}
void Shutdown() {}
void QuitBeforeWindowGone(unsigned) {}
bool Quitting() { return false; }
void QuitPresented() {}
bool QuitHold() { return false; }
void QuitHeld() {}
void TitleFrameStart(uint32_t) {}
void TitleFrameEnd(uint32_t) {}
void SetRenderFrame(uint32_t) {}
uint32_t RenderFrame() { return 0; }
void RenderSubmitStart() {}
void RenderSubmitEnd() {}
void PresentStart() {}
void PresentEnd() {}
void SetConstants(const Camera&) {}
bool ConstantsSet() { return true; }
void TagFg(ID3D12GraphicsCommandList*, const FgTags&) {}
void ClearFgTags() {}
void SetFg(uint32_t, bool) {}
uint32_t FgMultiplier() { return 0; }
bool FgVsyncOk() { return false; }
void Poll() {}
bool DlssRenderSize(uint32_t, uint32_t, uint32_t, uint32_t&, uint32_t&) { return false; }
bool DlssEvaluate(ID3D12GraphicsCommandList*, uint32_t, const DlssInputs&) { return false; }

#else

namespace {

const sl::ViewportHandle kViewport{0u};

void OnSlLog(sl::LogType type, const char* msg) {
    if (!msg) return;
    std::string m(msg);
    while (!m.empty() && (m.back() == '\n' || m.back() == '\r')) m.pop_back();
    if (type == sl::LogType::eError) LOGE("sl: %s", m.c_str());
    else if (type == sl::LogType::eWarn) LOGW("sl: %s", m.c_str());
    else LOGD("sl: %s", m.c_str());  // its info lines are many: debug level
}

template <typename F>
bool Get(F*& out, const char* name) {
    out = reinterpret_cast<F*>(reinterpret_cast<void*>(GetProcAddress(g_mod, name)));
    return out != nullptr;
}

sl::FrameToken* Token(uint32_t frame) {
    sl::FrameToken* t = nullptr;
    if (slGetNewFrameToken(t, &frame) != sl::Result::eOk) return nullptr;
    return t;
}

const char* Res(sl::Result r) { return sl::getResultAsStr(r); }

std::wstring g_dir;

}  // namespace

bool Startup() {
    static std::mutex m;
    static bool failed = false;
    std::lock_guard lock(m);
    if (g_started) return true;
    if (failed) return false;
    failed = true;  // set back below once slInit worked (a later renderer may start it again after Shutdown)
    auto load = [] {
        if (const char* off = std::getenv("PON_NO_STREAMLINE"); off && *off && *off != '0') {
            LOGR("Streamline: off (PON_NO_STREAMLINE)");
            return;
        }
        g_dir = app::ExeDir().wstring();
        std::wstring path = g_dir + L"\\sl.interposer.dll";
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) {
            LOGR("Streamline: sl.interposer.dll not beside the exe: DLSS / Reflex off");
            return;
        }
        // ProgrammingGuide 2.1.1: only an NVIDIA-signed interposer is loaded (it checks its plugins the same way)
        if (!sl::security::verifyEmbeddedSignature(path.c_str())) {
            LOGE("Streamline: sl.interposer.dll is not signed by NVIDIA: not loaded, DLSS / Reflex off");
            return;
        }
        g_mod = LoadLibraryW(path.c_str());
        if (!g_mod) {
            LOGE("Streamline: LoadLibrary(sl.interposer.dll) failed %lu", GetLastError());
            return;
        }
        bool ok = Get(p_slInit, "slInit") && Get(p_slShutdown, "slShutdown") &&
                  Get(p_slIsFeatureSupported, "slIsFeatureSupported") && Get(p_slIsFeatureLoaded, "slIsFeatureLoaded") &&
                  Get(p_slSetFeatureLoaded, "slSetFeatureLoaded") && Get(p_slEvaluateFeature, "slEvaluateFeature") &&
                  Get(p_slAllocateResources, "slAllocateResources") && Get(p_slFreeResources, "slFreeResources") &&
                  Get(p_slSetTagForFrame, "slSetTagForFrame") &&
                  Get(p_slGetFeatureRequirements, "slGetFeatureRequirements") &&
                  Get(p_slGetFeatureVersion, "slGetFeatureVersion") && Get(p_slUpgradeInterface, "slUpgradeInterface") &&
                  Get(p_slSetConstants, "slSetConstants") && Get(p_slGetNativeInterface, "slGetNativeInterface") &&
                  Get(p_slGetFeatureFunction, "slGetFeatureFunction") && Get(p_slGetNewFrameToken, "slGetNewFrameToken") &&
                  Get(p_slSetD3DDevice, "slSetD3DDevice");
        if (!ok) {
            LOGE("Streamline: sl.interposer.dll lacks an export: DLSS / Reflex off");
            g_mod = nullptr;
            return;
        }
    };
    if (!g_mod) load();
    if (!g_mod) return false;
    [&] {
        static const wchar_t* plugin_paths[] = {g_dir.c_str()};
        static const sl::Feature features[] = {sl::kFeatureDLSS, sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
        sl::Preferences pref{};
        pref.showConsole = false;
        const char* verbose = std::getenv("PON_SL_VERBOSE");
        pref.logLevel = verbose && *verbose == '1' ? sl::LogLevel::eVerbose : sl::LogLevel::eDefault;
        pref.pathsToPlugins = plugin_paths;
        pref.numPathsToPlugins = 1;
        pref.pathToLogsAndData = g_dir.c_str();
        pref.logMessageCallback = OnSlLog;
        // manual hooking: the renderer's native device stays; no over-the-air plugin downloads (a run is what was built)
        pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking |
                     sl::PreferenceFlags::eUseFrameBasedResourceTagging;
        pref.featuresToLoad = features;
        pref.numFeaturesToLoad = uint32_t(std::size(features));
        pref.engine = sl::EngineType::eCustom;  // no NVIDIA application id: engine type, version and project id instead
        pref.engineVersion = "PathOfNeoRemastered 1";
        pref.projectId = "6f3b0e2a-1c4d-4e5f-9a8b-7c6d5e4f3a2b";
        pref.renderAPI = sl::RenderAPI::eD3D12;
        sl::Result r = slInit(pref, sl::kSDKVersion);
        if (r != sl::Result::eOk) {
            LOGE("Streamline: slInit failed: %s: DLSS / Reflex off", Res(r));
            return;
        }
        g_started = true;
        failed = false;
        g_support.loaded = true;
        LOGR("Streamline %d.%d.%d started (manual hooking, plugins from the exe folder)", SL_VERSION_MAJOR, SL_VERSION_MINOR,
             SL_VERSION_PATCH);
    }();
    return g_started;
}

void CheckAdapter(IDXGIAdapter1* adapter) {
    if (!g_started || !adapter) return;
    DXGI_ADAPTER_DESC1 d{};
    adapter->GetDesc1(&d);
    sl::AdapterInfo ai{};
    ai.deviceLUID = reinterpret_cast<uint8_t*>(&d.AdapterLuid);
    ai.deviceLUIDSizeInBytes = sizeof(LUID);
    auto check = [&](sl::Feature f, bool& out) {
        sl::Result r = slIsFeatureSupported(f, ai);
        out = r == sl::Result::eOk;
        sl::FeatureVersion v{};
        std::string ver;
        if (slGetFeatureVersion(f, v) == sl::Result::eOk) {
            ver = ", plugin " + v.versionSL.toStr() + ", NGX " + v.versionNGX.toStr();
            if (f == sl::kFeatureDLSS && out) g_caps.ngx = v.versionNGX.toStr();  // LOCAL (PON): for the launcher's text
            if (f == sl::kFeatureDLSS_G && out) g_caps.dlssg_ngx = v.versionNGX.toStr();
        }
        LOGR("Streamline: %s on %ls: %s%s%s", sl::getFeatureAsStr(f), d.Description, out ? "supported" : "NOT supported: ",
             out ? "" : Res(r), ver.c_str());
    };
    check(sl::kFeatureDLSS, g_support.dlss);
    check(sl::kFeatureDLSS_G, g_support.dlssg);
    check(sl::kFeatureReflex, g_support.reflex);
    check(sl::kFeaturePCL, g_support.pcl);
    sl::FeatureRequirements req{};
    if (slGetFeatureRequirements(sl::kFeatureDLSS_G, req) == sl::Result::eOk) {
        LOGR("Streamline: DLSS-G needs OS %s (have %s), driver %s (have %s), flags %X", req.osVersionRequired.toStr().c_str(),
             req.osVersionDetected.toStr().c_str(), req.driverVersionRequired.toStr().c_str(),
             req.driverVersionDetected.toStr().c_str(), unsigned(req.flags));
    }
}

bool SetDevice(ID3D12Device* native) {
    if (!g_started || !native) return false;
    sl::Result r = slSetD3DDevice(native);
    if (r != sl::Result::eOk) {
        LOGE("Streamline: slSetD3DDevice failed: %s: DLSS / Reflex off", Res(r));
        return false;
    }
    g_device = true;
    auto loaded = [](sl::Feature f) {
        bool l = false;
        return slIsFeatureLoaded(f, l) == sl::Result::eOk && l;
    };
    g_support.dlss = g_support.dlss && loaded(sl::kFeatureDLSS);
    g_support.dlssg = g_support.dlssg && loaded(sl::kFeatureDLSS_G);
    g_support.reflex = g_support.reflex && loaded(sl::kFeatureReflex);
    g_support.pcl = g_support.pcl && loaded(sl::kFeaturePCL);
    g_fg_loaded = g_support.dlssg;
    LOGR("Streamline: device set; loaded: DLSS %s, DLSS-G %s, Reflex %s, PCL %s", g_support.dlss ? "yes" : "no",
         g_support.dlssg ? "yes" : "no", g_support.reflex ? "yes" : "no", g_support.pcl ? "yes" : "no");
    if (g_support.reflex) {
        sl::ReflexOptions ro{};
        const char* env = std::getenv("PON_REFLEX");
        uint32_t m = env ? uint32_t(std::atoi(env)) : app::Get().reflex;
        ro.mode = m == 0 ? sl::ReflexMode::eOff : m == 2 ? sl::ReflexMode::eLowLatencyWithBoost : sl::ReflexMode::eLowLatency;
        sl::Result rr = slReflexSetOptions(ro);
        LOGR("Streamline: Reflex mode %s (%s)", m == 0 ? "off" : m == 2 ? "on + boost" : "on", Res(rr));
    }
    return true;
}

const Support& Supported() { return g_support; }
bool Active() { return g_started && g_device; }

bool Upgrade(void** iface) {
    if (!g_started || !iface || !*iface) return false;
    void* before = *iface;
    sl::Result r = slUpgradeInterface(iface);
    if (r != sl::Result::eOk) {
        LOGE("Streamline: slUpgradeInterface failed: %s", Res(r));
        *iface = before;
        return false;
    }
    return *iface != before;
}

void SetFgLoaded(bool on) {
    if (!Active() || !g_support.dlssg || g_fg_loaded == on) return;
    sl::Result r = slSetFeatureLoaded(sl::kFeatureDLSS_G, on);
    LOGR("Streamline: DLSS-G plugin %s (%s)", on ? "loaded" : "unloaded", Res(r));
    if (r == sl::Result::eOk) g_fg_loaded = on;
    g_fg_mult = 0;
    g_fg_set_once = false;
}

bool FgLoaded() { return Active() && g_fg_loaded; }

// LOCAL (PON) agent/int: DLSS-G's memory let go (DLSS-G guide 6.4: mode off, then slFreeResources) before its swap chain
// goes and the plugin is unloaded for FSR; without it a stale DLSS-G feature crashed _nvngx.dll after Exit (runs
// 20261223_081244_int_fgcycle4, 20261223_124431_int_fgcycle5)
void FreeFg() {
    if (!Active() || !g_fg_loaded) return;
    sl::Result r = slFreeResources(sl::kFeatureDLSS_G, kViewport);
    LOGR("Streamline: DLSS-G resources freed (%s)", Res(r));
}

void Shutdown() {
    if (!g_started) return;
    sl::Result r = slShutdown();
    LOGR("Streamline: shut down (%s)", Res(r));
    g_started = false;
    g_device = false;
    g_fg_loaded = false;
    g_support = {};
}

// --- frames --------------------------------------------------------------------------------------------------------

void TitleFrameStart(uint32_t frame) {
    if (!Active()) return;
    sl::FrameToken* t = Token(frame);
    if (!t) return;
    if (g_support.reflex) slReflexSleep(*t);
    if (g_support.pcl) slPCLSetMarker(sl::PCLMarker::eSimulationStart, *t);
}

void TitleFrameEnd(uint32_t frame) {
    if (!Active() || !g_support.pcl) return;
    if (sl::FrameToken* t = Token(frame)) slPCLSetMarker(sl::PCLMarker::eSimulationEnd, *t);
}

void SetRenderFrame(uint32_t frame) {
    g_render_frame = frame;
    g_render_frame_given = true;
}
uint32_t RenderFrame() { return g_render_frame; }

static void RenderMarker(sl::PCLMarker m) {
    if (!Active() || !g_support.pcl) return;
    if (sl::FrameToken* t = Token(g_render_frame)) slPCLSetMarker(m, *t);
}
void RenderSubmitStart() { RenderMarker(sl::PCLMarker::eRenderSubmitStart); }
void RenderSubmitEnd() { RenderMarker(sl::PCLMarker::eRenderSubmitEnd); }
void PresentStart() { RenderMarker(sl::PCLMarker::ePresentStart); }
void PresentEnd() {
    RenderMarker(sl::PCLMarker::ePresentEnd);
    if (!g_render_frame_given) g_render_frame++;
}

// --- constants -----------------------------------------------------------------------------------------------------

namespace {
sl::float4x4 ToSl(const float (&m)[4][4]) {
    sl::float4x4 r;
    for (int i = 0; i < 4; i++) r[i] = sl::float4(m[i][0], m[i][1], m[i][2], m[i][3]);
    return r;
}
sl::float4x4 Identity() {
    sl::float4x4 r;
    for (int i = 0; i < 4; i++) r[i] = sl::float4(float(i == 0), float(i == 1), float(i == 2), float(i == 3));
    return r;
}
sl::float3 Norm(sl::float3 v) {
    float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (l < 1e-20f) return v;
    return sl::float3(v.x / l, v.y / l, v.z / l);
}
float Dot(const sl::float3& a, const sl::float3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
}  // namespace

void SetConstants(const Camera& c) {
    if (!Active()) return;
    const uint32_t frame = g_render_frame;
    if (g_const_frame == frame) return;  // DLSS-G guide 17: never twice in one frame
    sl::FrameToken* t = Token(frame);
    if (!t) return;
    sl::Constants k{};
    if (c.valid) {
        sl::float4x4 vp = ToSl(c.view_proj), pvp = ToSl(c.prev_view_proj), ivp, ipvp;
        sl::matrixFullInvert(ivp, vp);
        sl::matrixFullInvert(ipvp, pvp);
        // row vectors: clip -> world (inverse of this frame's) -> previous clip
        sl::matrixMul(k.clipToPrevClip, ivp, pvp);
        sl::matrixMul(k.prevClipToClip, ipvp, vp);
        // the game hands its shaders one matrix: no separate view and projection, view = world here
        k.cameraViewToClip = vp;
        k.clipToCameraView = ivp;
        sl::float3 right = Norm(sl::float3(ivp[0].x, ivp[0].y, ivp[0].z));
        sl::float3 up = sl::float3(ivp[1].x, ivp[1].y, ivp[1].z);
        float d = Dot(up, right);
        up = Norm(sl::float3(up.x - d * right.x, up.y - d * right.y, up.z - d * right.z));
        sl::float3 fwd;
        sl::vectorCrossProduct(fwd, right, up);
        k.cameraRight = right;
        k.cameraUp = up;
        k.cameraFwd = Norm(fwd);
        float w = std::fabs(ivp[3].w) > 1e-20f ? ivp[3].w : 1.0f;
        k.cameraPos = sl::float3(ivp[3].x / w, ivp[3].y / w, ivp[3].z / w);
    } else {
        k.cameraViewToClip = k.clipToCameraView = k.clipToPrevClip = k.prevClipToClip = Identity();
        k.cameraPos = sl::float3(0, 0, 0);
        k.cameraUp = sl::float3(0, 1, 0);
        k.cameraRight = sl::float3(1, 0, 0);
        k.cameraFwd = sl::float3(0, 0, 1);
    }
    k.clipToLensClip = Identity();
    k.jitterOffset = sl::float2(c.jitter_x, c.jitter_y);
    k.mvecScale = sl::float2(c.mvec_scale_x, c.mvec_scale_y);
    k.cameraPinholeOffset = sl::float2(0, 0);
    k.cameraNear = 1.0f;
    k.cameraFar = 10000.0f;
    k.cameraFOV = 1.2f;
    k.cameraAspectRatio = c.render_h ? float(c.render_w) / float(c.render_h) : 1.0f;
    k.motionVectorsInvalidValue = sl::INVALID_FLOAT;
    k.depthInverted = c.depth_inverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    k.cameraMotionIncluded = sl::Boolean::eTrue;
    k.motionVectors3D = sl::Boolean::eFalse;
    k.reset = c.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    k.orthographicProjection = sl::Boolean::eFalse;
    k.motionVectorsDilated = sl::Boolean::eFalse;
    k.motionVectorsJittered = sl::Boolean::eFalse;
    sl::Result r = slSetConstants(k, *t, kViewport);
    if (r != sl::Result::eOk) LOG_FIRST(8, "Streamline: slSetConstants frame %u failed: %s", frame, Res(r));
    g_const_frame = frame;
}

bool ConstantsSet() { return !Active() || g_const_frame == g_render_frame; }

// --- frame generation ----------------------------------------------------------------------------------------------

void TagFg(ID3D12GraphicsCommandList* cl, const FgTags& f) {
    if (!FgLoaded()) return;
    sl::FrameToken* t = Token(g_render_frame);
    if (!t) return;
    sl::Resource depth(sl::ResourceType::eTex2d, f.depth, f.depth_state);
    sl::Resource mvec(sl::ResourceType::eTex2d, f.motion, f.motion_state);
    sl::Resource hudless(sl::ResourceType::eTex2d, f.hudless, f.hudless_state);
    sl::Extent re{f.render[1], f.render[0], f.render[2], f.render[3]};
    sl::Extent oe{f.output[1], f.output[0], f.output[2], f.output[3]};
    // depth may be cleared or drawn on by the HUD before the present: Streamline copies it now. The motion and the
    // hud-less picture are the renderer's own and stay as they are until the present.
    sl::ResourceTag tags[] = {
        sl::ResourceTag(f.depth ? &depth : nullptr, sl::kBufferTypeDepth, sl::eOnlyValidNow, &re),
        sl::ResourceTag(f.motion ? &mvec : nullptr, sl::kBufferTypeMotionVectors, sl::eValidUntilPresent, &re),
        sl::ResourceTag(f.hudless ? &hudless : nullptr, sl::kBufferTypeHUDLessColor, sl::eValidUntilPresent, &oe),
        sl::ResourceTag(nullptr, sl::kBufferTypeBackbuffer, sl::eValidUntilPresent, &oe),
    };
    sl::Result r = slSetTagForFrame(*t, kViewport, tags, f.subrect ? 4u : 3u, reinterpret_cast<sl::CommandBuffer*>(cl));
    if (r != sl::Result::eOk) LOG_FIRST(8, "Streamline: slSetTagForFrame frame %u failed: %s", g_render_frame.load(), Res(r));
}

void ClearFgTags() {
    if (!FgLoaded()) return;
    sl::FrameToken* t = Token(g_render_frame);
    if (!t) return;
    sl::ResourceTag tags[] = {
        sl::ResourceTag(nullptr, sl::kBufferTypeDepth, sl::eValidUntilPresent),
        sl::ResourceTag(nullptr, sl::kBufferTypeMotionVectors, sl::eValidUntilPresent),
        sl::ResourceTag(nullptr, sl::kBufferTypeHUDLessColor, sl::eValidUntilPresent),
    };
    slSetTagForFrame(*t, kViewport, tags, 3, nullptr);
}

namespace {
struct FgStats {
    uint64_t real = 0, shown = 0, on_frames = 0;
    uint32_t last_status = 0;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
} g_fs;
std::atomic<uint64_t> g_total_real{0}, g_total_shown{0};

void ReadFgState(bool log_caps) {
    sl::DLSSGState st{};
    sl::Result r = slDLSSGGetState(kViewport, st, nullptr);
    if (r != sl::Result::eOk) {
        LOG_FIRST(4, "Streamline: slDLSSGGetState failed: %s", Res(r));
        return;
    }
    if (log_caps) {
        g_support.fg_max = st.numFramesToGenerateMax;
        g_support.fg_vsync = st.bIsVsyncSupportAvailable == sl::Boolean::eTrue;
        g_support.fg_dynamic = st.bIsDynamicMFGSupported == sl::Boolean::eTrue;
        LOGR("Streamline: DLSS-G state: up to %u generated frames per real one (%ux max), min size %u, vsync %s, dynamic "
             "MFG %s, status %X",
             st.numFramesToGenerateMax, st.numFramesToGenerateMax + 1, st.minWidthOrHeight,
             g_support.fg_vsync ? "yes" : "no", g_support.fg_dynamic ? "yes" : "no", unsigned(st.status));
        SaveCaps(nullptr);  // LOCAL (PON): the launcher learns the multipliers
    }
    if (g_fg_mult) {
        g_fs.on_frames++;
        g_fs.real++;
        g_fs.shown += st.numFramesActuallyPresented;
        g_total_real++;
        g_total_shown += st.numFramesActuallyPresented;
        // LOCAL (PON): the stats panel / title bar count pictures shown (app::g_frames_shown); the game's own present adds one
        // per real frame (d3d12.cpp), so add the generated ones here and "shown N (frame gen)" appears next to the FPS
        if (st.numFramesActuallyPresented > 1) app::g_frames_shown.fetch_add(st.numFramesActuallyPresented - 1, std::memory_order_relaxed);
    }
    if (uint32_t(st.status) != g_fs.last_status) {
        g_fs.last_status = uint32_t(st.status);
        LOGR("Streamline: DLSS-G status %X%s%s%s%s%s", unsigned(st.status), st.status == sl::DLSSGStatus::eOk ? " ok" : "",
             (st.status & sl::DLSSGStatus::eFailResolutionTooLow) ? " resolution-too-low" : "",
             (st.status & sl::DLSSGStatus::eFailReflexNotDetectedAtRuntime) ? " reflex-not-detected" : "",
             (st.status & sl::DLSSGStatus::eFailCommonConstantsInvalid) ? " constants-invalid" : "",
             (st.status & sl::DLSSGStatus::eFailGetCurrentBackBufferIndexNotCalled) ? " no-GetCurrentBackBufferIndex" : "");
    }
}
}  // namespace

void SetFg(uint32_t mult, bool dynamic) {
    if (!FgLoaded()) {
        g_fg_mult = 0;
        return;
    }
    if (!g_fg_set_once) ReadFgState(true);
    if (mult) {
        uint32_t maxm = g_support.fg_max ? g_support.fg_max + 1 : 2;
        mult = std::min<uint32_t>(std::max<uint32_t>(mult, 2), maxm);
    } else {
        dynamic = false;
    }
    // dynamic multi frame generation (DLSS 4) where the driver has it, else Auto mode (fixed multiplier, switched off by
    // the driver when it would cost frames): ProgrammingGuideDLSS_G.md 6.3
    const bool autom = dynamic && !g_support.fg_dynamic;
    if (g_fg_set_once && mult == g_fg_mult && dynamic == g_fg_dynamic) return;
    sl::DLSSGOptions o{};
    o.mode = !mult ? sl::DLSSGMode::eOff : autom ? sl::DLSSGMode::eAuto : dynamic ? sl::DLSSGMode::eDynamic : sl::DLSSGMode::eOn;
    o.numFramesToGenerate = mult ? mult - 1 : 1;
    o.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;  // films / menus switch it often: no stutter on the way back
    o.dynamicTargetFrameRate = 0;
    sl::Result r = slDLSSGSetOptions(kViewport, o);
    LOGR("Streamline: DLSS Frame Generation %s %ux, driver max %ux (%s)", !mult ? "off" : autom ? "auto" : dynamic ? "dynamic" : "on",
         mult, g_support.fg_max + 1, Res(r));
    g_fg_set_once = true;
    g_fg_mult = mult;
    g_fg_dynamic = dynamic;
}

uint32_t FgMultiplier() { return g_fg_mult; }

namespace {
std::atomic<int> g_quit{0};  // 1 asked, 2 a present with DLSS-G off went out
}
void QuitBeforeWindowGone(unsigned ms) {
    if (!Active() || !FgLoaded() || !g_fg_set_once) return;
    g_quit.store(1);
    // LOCAL (PON) agent/int: 2 = a present with DLSS-G off went out, 3 = the renderer holds its presents from then on
    for (unsigned t = 0; t < ms && g_quit.load() != 3; t += 5) Sleep(5);
    const int q = g_quit.load();
    LOGR("Streamline: window closing, DLSS-G %s, presents %s", q >= 2 ? "off" : "not confirmed off (timeout)", q == 3 ? "held" : "not confirmed held");
}
bool Quitting() { return g_quit.load() != 0; }
void QuitPresented() {
    if (g_quit.load() == 1 && !g_fg_mult) g_quit.store(2);
}
bool QuitHold() { return g_quit.load() >= 2; }
void QuitHeld() {
    int two = 2;
    g_quit.compare_exchange_strong(two, 3);
}
bool FgVsyncOk() { return g_support.fg_vsync; }

// LOCAL (PON) agent/int: Reflex follows the settings live (H menu); called from Poll each present
// With DLSS frame generation on, the frame rate cap is for the frames shown: Reflex's limiter holds the real frames to
// cap / multiplier (our own pacing only ever limits real frames). Caps of 30 and 60 are the game's own pace (the game
// logic makes 30 real frames a second either way): no limit then, nor for unlimited / screen refresh.
void ApplyReflex() {
    static uint32_t set = ~0u, set_us = 0;
    if (!g_support.reflex) return;
    const char* env = std::getenv("PON_REFLEX");
    const uint32_t m = env ? uint32_t(std::atoi(env)) : std::min(app::Get().reflex, 2u);
    const uint32_t cap = app::Get().fps_cap;
    // LOCAL (PON): never limit the real frames below 32 a second (the game's logic is 30): 120 shown at 6x would be 20 real = slow game
    const double realFps = g_fg_mult >= 2 && cap > 60 && cap != app::kFpsCapRefresh ? std::max(32.0, double(cap) / g_fg_mult) : 0.0;
    uint32_t us = realFps > 0 ? uint32_t(1000000.0 / realFps) : 0u;
    // LOCAL (PON) agent/pace60: the game's own clock already holds the real frames at that rate (30 with frame generation):
    // a second limiter at the same rate with its own phase only adds uneven frames (a 33 ms frame, then a short one)
    if (us && std::fabs(1000000.0 / us - app::GameFps()) < 0.5) us = 0;
    if (set == ~0u) set = m;  // SetDevice set the start mode
    if (m == set && us == set_us) return;
    sl::ReflexOptions ro{};
    ro.mode = m == 0 ? sl::ReflexMode::eOff : m == 2 ? sl::ReflexMode::eLowLatencyWithBoost : sl::ReflexMode::eLowLatency;
    ro.frameLimitUs = us;
    sl::Result rr = slReflexSetOptions(ro);
    LOGR("Streamline: Reflex mode %s, frame limit %s (%s, live)", m == 0 ? "off" : m == 2 ? "on + boost" : "on",
         us ? (std::to_string(1000000.0 / us).substr(0, 5) + " real fps (cap " + std::to_string(cap) + " shown / " + std::to_string(g_fg_mult) + "x)").c_str() : "none",
         Res(rr));
    set = m, set_us = us;
}

void Poll() {
    if (!Active()) return;
    ApplyReflex();
    if (FgLoaded() && g_fg_set_once) ReadFgState(false);
    auto now = std::chrono::steady_clock::now();
    double el = std::chrono::duration<double>(now - g_fs.t0).count();
    if (el < 5.0) return;
    if (FgLoaded() && g_fs.on_frames) {
        LOGR("Streamline: DLSS-G last %.1f s: %llu real frames, %llu shown (%llu generated), %.1f real fps, %.1f shown fps, "
             "x%.2f; run total %llu real / %llu shown",
             el, (unsigned long long)g_fs.real, (unsigned long long)g_fs.shown,
             (unsigned long long)(g_fs.shown > g_fs.real ? g_fs.shown - g_fs.real : 0), g_fs.real / el, g_fs.shown / el,
             g_fs.real ? double(g_fs.shown) / double(g_fs.real) : 0.0, (unsigned long long)g_total_real.load(),
             (unsigned long long)g_total_shown.load());
    }
    if (g_support.reflex) {
        static sl::ReflexState rs{};
        if (slReflexGetState(rs) == sl::Result::eOk && rs.latencyReportAvailable) {
            const sl::ReflexReport* best = nullptr;
            for (const auto& rep : rs.frameReport)
                if (rep.simStartTime && rep.gpuRenderEndTime > rep.simStartTime && (!best || rep.frameID > best->frameID)) best = &rep;
            if (best)
                LOGR("Streamline: Reflex frame %llu: sim %.2f ms, submit %.2f ms, present %.2f ms, sim start to GPU end "
                     "%.2f ms, GPU active %.2f ms (low latency %s)",
                     (unsigned long long)best->frameID, (best->simEndTime - best->simStartTime) / 1000.0,
                     (best->renderSubmitEndTime - best->renderSubmitStartTime) / 1000.0,
                     (best->presentEndTime - best->presentStartTime) / 1000.0,
                     (best->gpuRenderEndTime - best->simStartTime) / 1000.0, best->gpuActiveRenderTimeUs / 1000.0,
                     rs.lowLatencyAvailable ? "available" : "not available");
            else LOG_FIRST(2, "Streamline: Reflex report has no complete frame yet");
        } else {
            LOG_FIRST(2, "Streamline: Reflex latency report not available yet");
        }
    }
    g_fs.real = g_fs.shown = g_fs.on_frames = 0;
    g_fs.t0 = now;
}

// --- DLSS Super Resolution / DLAA ----------------------------------------------------------------------------------

namespace {
sl::DLSSMode DlssMode(uint32_t m) {
    switch (m) {
        case 1: return sl::DLSSMode::eDLAA;
        case 2: return sl::DLSSMode::eMaxQuality;
        case 3: return sl::DLSSMode::eBalanced;
        case 4: return sl::DLSSMode::eMaxPerformance;
        case 5: return sl::DLSSMode::eUltraPerformance;
        default: return sl::DLSSMode::eOff;
    }
}
uint32_t g_dlss_mode_set = 0, g_dlss_w = 0, g_dlss_h = 0;

// LOCAL (PON): the DLSS 4 transformer presets, set explicitly (never eDefault): ProgrammingGuideDLSS.md section on
// render presets and sl_dlss.h: K = transformer, default for DLAA / Quality / Balanced; M = Performance; L = Ultra
// Performance (A-D removed, E/F deprecated CNN, G-I and N/O reserved). PON_DLSS_PRESET=J|K|L|M forces one for all modes.
sl::DLSSPreset PresetFor(uint32_t mode, char& letter) {
    static const char forced = [] {
        const char* e = std::getenv("PON_DLSS_PRESET");
        const char c = e && *e ? char(*e & ~0x20) : 0;
        return (c == 'J' || c == 'K' || c == 'L' || c == 'M') ? c : char(0);
    }();
    letter = forced ? forced : (mode == 4 ? 'M' : mode == 5 ? 'L' : 'K');
    return sl::DLSSPreset(uint32_t(sl::DLSSPreset::ePresetJ) + uint32_t(letter - 'J'));
}
void SetPresets(sl::DLSSOptions& o, uint32_t mode, char& letter) {
    char l = 0;
    o.dlaaPreset = PresetFor(1, l);
    o.qualityPreset = PresetFor(2, l);
    o.balancedPreset = PresetFor(3, l);
    o.performancePreset = PresetFor(4, l);
    o.ultraPerformancePreset = PresetFor(5, l);
    o.ultraQualityPreset = PresetFor(2, l);
    PresetFor(mode, letter);
}
}  // namespace

bool DlssRenderSize(uint32_t mode, uint32_t out_w, uint32_t out_h, uint32_t& rw, uint32_t& rh) {
    if (!Active() || !g_support.dlss || !mode) return false;
    sl::DLSSOptions o{};
    o.mode = DlssMode(mode);
    o.outputWidth = out_w;
    o.outputHeight = out_h;
    char letter = 0;
    SetPresets(o, mode, letter);
    sl::DLSSOptimalSettings s{};
    sl::Result r = slDLSSGetOptimalSettings(o, s);
    if (r != sl::Result::eOk || !s.optimalRenderWidth || !s.optimalRenderHeight) {
        LOG_FIRST(4, "Streamline: slDLSSGetOptimalSettings failed: %s", Res(r));
        return false;
    }
    rw = s.optimalRenderWidth;
    rh = s.optimalRenderHeight;
    return true;
}

bool DlssEvaluate(ID3D12GraphicsCommandList* cl, uint32_t mode, const DlssInputs& in) {
    if (!Active() || !g_support.dlss || !mode || !in.color || !in.output || !in.depth || !in.motion) return false;
    sl::FrameToken* t = Token(g_render_frame);
    if (!t) return false;
    if (mode != g_dlss_mode_set || in.out_w != g_dlss_w || in.out_h != g_dlss_h) {
        sl::DLSSOptions o{};
        o.mode = DlssMode(mode);
        o.outputWidth = in.out_w;
        o.outputHeight = in.out_h;
        o.colorBuffersHDR = sl::Boolean::eFalse;  // the game's pictures are 8-bit display colour
        char letter = 0;
        SetPresets(o, mode, letter);
        sl::Result r = slDLSSSetOptions(kViewport, o);
        static const char* const names[] = {"off", "DLAA", "Quality", "Balanced", "Performance", "Ultra Performance"};
        LOGR("Streamline: DLSS %s %s %ux%u -> %ux%u, preset %c (transformer) (%s)", mode == 1 ? "DLAA" : "Super Resolution",
             names[std::min(mode, 5u)], in.render_w, in.render_h, in.out_w, in.out_h, letter, Res(r));
        if (r != sl::Result::eOk) return false;
        g_dlss_mode_set = mode;
        g_dlss_w = in.out_w;
        g_dlss_h = in.out_h;
    }
    sl::Resource color(sl::ResourceType::eTex2d, in.color, in.color_state);
    sl::Resource out(sl::ResourceType::eTex2d, in.output, in.output_state);
    sl::Resource depth(sl::ResourceType::eTex2d, in.depth, in.depth_state);
    sl::Resource mvec(sl::ResourceType::eTex2d, in.motion, in.motion_state);
    sl::Extent re{0, 0, in.render_w, in.render_h};
    sl::Extent oe{0, 0, in.out_w, in.out_h};
    sl::Resource bias(sl::ResourceType::eTex2d, in.bias, in.bias_state);  // LOCAL (PON) agent/int
    sl::ResourceTag tags[] = {
        sl::ResourceTag(&color, sl::kBufferTypeScalingInputColor, sl::eValidUntilEvaluate, &re),
        sl::ResourceTag(&out, sl::kBufferTypeScalingOutputColor, sl::eValidUntilEvaluate, &oe),
        sl::ResourceTag(&depth, sl::kBufferTypeDepth, sl::eValidUntilEvaluate, &re),
        sl::ResourceTag(&mvec, sl::kBufferTypeMotionVectors, sl::eValidUntilEvaluate, &re),
        sl::ResourceTag(&bias, sl::kBufferTypeBiasCurrentColorHint, sl::eValidUntilEvaluate, &re),
    };
    auto* cb = reinterpret_cast<sl::CommandBuffer*>(cl);
    const uint32_t ntags = in.bias ? 5u : 4u;  // LOCAL (PON) agent/int: the bias mask only when there is one
    sl::Result r = slSetTagForFrame(*t, kViewport, tags, ntags, cb);
    if (r != sl::Result::eOk) {
        LOG_FIRST(4, "Streamline: DLSS tags failed: %s", Res(r));
        return false;
    }
    const sl::BaseStructure* inputs[] = {&kViewport};
    r = slEvaluateFeature(sl::kFeatureDLSS, *t, inputs, 1, cb);
    if (r != sl::Result::eOk) {
        LOG_FIRST(4, "Streamline: DLSS evaluate failed: %s", Res(r));
        return false;
    }
    static uint64_t n = 0;
    if (n++ == 0) LOGR("Streamline: DLSS first evaluate ok, frame %u", g_render_frame.load());
    return true;
}

#endif  // PON_STREAMLINE

}  // namespace gpu::nvsl

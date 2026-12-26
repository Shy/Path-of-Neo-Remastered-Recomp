// LOCAL (PON) agent/perflow: perf_presets.h
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include <toml++/toml.hpp>

#include "app/app.h"
#include "app/gpu_caps.h"
#include "app/perf_presets.h"
#include "core/log.h"
#include "gpu/backend.h"

namespace app::perf {

const char* const kPresetKeys[kPresets] = {"custom", "low", "medium", "high", "ultra", "auto"};
const char* const kPresetNames[kPresets] = {"Custom", "Low", "Medium", "High", "Ultra", "Auto"};

namespace {

uint32_t g_setting = kCustom;  // graphics_preset
uint32_t g_hd_max = 0;         // hd_texture_max
Preset g_auto = kHigh;         // what Auto picked this run
std::string g_auto_hw;         // auto_hardware as read / written
std::string g_auto_why;

// Upscaler values (settings.cpp kUpscalers): 0 off, 1 dlaa, 2 dlss_quality, 3 dlss_balanced, 4 dlss_performance,
// 5 dlss_ultra_performance, 6 fsr_native, 7 fsr_quality, 8 fsr_balanced, 9 fsr_performance
struct Values {
    uint32_t render;      // render_percent
    uint32_t up_rtx;      // upscaler on a card with DLSS
    uint32_t up_other;    // upscaler on any other card (FSR 3.1 runs everywhere)
    uint32_t aniso;       // anisotropic_filtering
    bool textures;        // custom_textures (HD pack)
    uint32_t hd_max;      // hd_texture_max
    uint32_t bloom, ssao, sharpen;
    bool fxaa;
    bool shafts, beams, haze;
    uint32_t dof;         // depth_of_field: 0 off, 1 light, 2 original, 3 strong
};

// the measured costs behind these: research\perflow_status.md ("Knob costs" and "Presets")
// LOCAL (PON): light shafts and beams off in every preset (the user's default, 2026-12-26); the player turns them on.
Values Of(Preset p) {
    switch (p) {
        case kLow:    return {100, 1, 9, 4, true, 512, 0, 0, 0, false, false, false, false, 0};
        case kMedium: return {100, 1, 7, 8, true, 1024, 30, 0, 20, true, false, false, false, 0};
        case kUltra:  return {100, 1, 6, 16, true, 0, 30, 50, 30, true, false, false, true, 0};
        default:      return {100, 1, 0, 16, true, 2048, 30, 50, 30, true, false, false, true, 0};  // High
    }
}

uint32_t Upscaler(const Values& v) { return Caps().dlss ? v.up_rtx : v.up_other; }

std::string Lower(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

}  // namespace

std::string Hardware::Signature() const {
    char b[96];
    std::snprintf(b, sizeof b, "%04X:%04X:%llu:%u:%u", vendor, device, static_cast<unsigned long long>(vram_mb), cores, threads);
    return b;
}

Hardware Detect() {
    static Hardware h;
    static std::once_flag once;
    std::call_once(once, [] {
        Microsoft::WRL::ComPtr<IDXGIFactory6> f6;
        Microsoft::WRL::ComPtr<IDXGIAdapter1> a;
        const DXGI_GPU_PREFERENCE pref = std::getenv("PON_ADAPTER_MIN_POWER") ? DXGI_GPU_PREFERENCE_MINIMUM_POWER : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f6)))) {
            for (UINT i = 0; f6->EnumAdapterByGpuPreference(i, pref, IID_PPV_ARGS(&a)) == S_OK; i++) {
                DXGI_ADAPTER_DESC1 d{};
                a->GetDesc1(&d);
                if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
                char name[256] = {};
                WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof name - 1, nullptr, nullptr);
                h.gpu = name;
                h.vendor = d.VendorId;
                h.device = d.DeviceId;
                h.vram_mb = d.DedicatedVideoMemory >> 20;
                h.shared_mb = d.SharedSystemMemory >> 20;
                break;
            }
        }
        // physical cores: one entry per core in the processor relationship list
        DWORD len = 0;
        GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
        std::vector<uint8_t> buf(len);
        if (len && GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data()), &len)) {
            for (DWORD off = 0; off < len;) {
                auto* e = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
                h.cores++;
                for (WORD g = 0; g < e->Processor.GroupCount; g++) {
                    for (KAFFINITY m = e->Processor.GroupMask[g].Mask; m; m &= m - 1) h.threads++;
                }
                off += e->Size;
            }
        }
        // a test can stand in for a smaller processor: the process affinity counts (boot_test PON_TEST_AFFINITY)
        DWORD_PTR proc = 0, sys = 0;
        if (GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys) && proc != sys) {
            uint32_t n = 0;
            for (DWORD_PTR m = proc; m; m &= m - 1) n++;
            h.threads = n;
            h.cores = std::min(h.cores, n);
        }
        MEMORYSTATUSEX ms{sizeof(ms)};
        if (GlobalMemoryStatusEx(&ms)) h.ram_mb = ms.ullTotalPhys >> 20;
        // an APU / iGPU: little dedicated memory (the BIOS carve-out, 128-512 MB), or a known integrated name
        const std::string n = Lower(h.gpu);
        auto has = [&](const char* s) { return n.find(s) != std::string::npos; };
        h.integrated = h.vram_mb < 1024 || (h.vendor == 0x8086 && !has("arc")) ||
                       (h.vendor == 0x1002 && (n == "amd radeon(tm) graphics" || has("vega") && !has("rx") || has("custom gpu") || has("780m") ||
                                               has("760m") || has("680m") || has("660m") || has("890m") || has("880m")));
    });
    return h;
}

uint32_t GpuTier(const Hardware& h) {
    const std::string n = Lower(h.gpu);
    auto has = [&](const char* s) { return n.find(s) != std::string::npos; };
    // the Steam Deck (AMD Custom GPU 0405 / 0932) and the strong APUs (780M, 880M, 890M) are entry level, not tier 0
    if (has("custom gpu") || has("780m") || has("880m") || has("890m") || has("arc a3") || has("arc(tm) a3")) return 1;
    if (h.integrated) return 0;
    const uint64_t gb = (h.vram_mb + 512) / 1024;
    uint32_t t = gb <= 2 ? 1 : gb <= 4 ? 2 : gb <= 8 ? 3 : 4;  // by memory, then corrected by the model where it is known
    if (h.vendor == 0x10DE) {
        if (has("rtx 50") || has("rtx 40") || has("rtx 308") || has("rtx 309") || has("rtx pro")) t = 4;
        else if (has("rtx 30") || has("rtx 20")) t = 3;
        else if (has("gtx 16") || has("gtx 1070") || has("gtx 1080") || has("gtx 1060") || has("gtx 980") || has("gtx 970")) t = 2;
        else if (has("gtx 1050") || has("gtx 960") || has("gtx 950") || has("mx")) t = 1;
        else if (has("gt ") || has("gtx 7") || has("gtx 6")) t = 0;
    } else if (h.vendor == 0x1002) {
        if (has("rx 9") || has("rx 78") || has("rx 79") || has("rx 68") || has("rx 69")) t = 4;
        else if (has("rx 76") || has("rx 66") || has("rx 67") || has("rx 57")) t = 3;
        else if (has("rx 56") || has("rx 55") || has("rx 580") || has("rx 590") || has("rx 570") || has("rx 480") || has("rx 470") || has("vega 56") || has("vega 64")) t = 2;
        else if (has("rx 560") || has("rx 550") || has("rx 460") || has("rx 6500") || has("rx 6400")) t = 1;
    } else if (h.vendor == 0x8086) {
        if (has("b580") || has("a770") || has("a750")) t = 3;
        else if (has("b570") || has("a580")) t = 2;
    }
    return t;
}

Preset Pick(const Hardware& h, std::string* why) {
    const uint32_t tier = GpuTier(h);
    // GPU class -> preset. The scene costs this game ~1 ms on an RTX 5080 at 1080p, so most cards hold 60 at High; Low is for
    // integrated graphics, Medium for entry cards (2 GB, Steam Deck class)
    Preset p = tier == 0 ? kLow : tier == 1 ? kMedium : tier <= 3 ? kHigh : kUltra;
    // memory: the HD pack sizes in each preset fit in about 1 / 2 / 4 GB of video memory (research\perflow_status.md)
    const uint64_t mem = h.integrated ? std::min<uint64_t>(h.shared_mb / 2, 2048) : h.vram_mb;
    if (mem && mem < 1536 && p > kLow) p = kLow;
    else if (mem && mem < 3072 && p > kMedium) p = kMedium;
    else if (mem && mem < 6144 && p > kHigh) p = kHigh;
    // the processor: the game's own thread and the renderer's are the cost here, not the graphics settings; a 4-thread
    // processor gets no Ultra (its supersampling and effects add render-thread work), 2 threads Low
    if (h.threads && h.threads <= 2) p = kLow;
    else if (h.threads && h.threads <= 4 && p > kMedium) p = kMedium;
    else if (h.threads && h.threads <= 6 && p > kHigh) p = kHigh;
    if (why) {
        char b[256];
        std::snprintf(b, sizeof b, "%s (%s%.1f GB), %u cores / %u threads: %s", h.gpu.empty() ? "unknown graphics" : h.gpu.c_str(),
                      h.integrated ? "integrated, " : "", double(h.integrated ? mem : h.vram_mb) / 1024.0, h.cores, h.threads, kPresetNames[p]);
        *why = b;
    }
    return p;
}

uint32_t& Setting() { return g_setting; }
uint32_t& HdTextureMax() { return g_hd_max; }

Preset Effective() {
    if (g_setting == kAuto) return g_auto;
    return g_setting < kPresets ? Preset(g_setting) : kCustom;
}

void Apply(Preset p) {
    if (p == kAuto) {
        g_auto = Pick(Detect(), &g_auto_why);
        g_auto_hw = Detect().Signature();
        p = g_auto;
    }
    if (p == kCustom || p >= kPresets) return;
    const Values v = Of(p);
    Settings& s = Get();
    s.render_percent = v.render;
    s.upscaler = Upscaler(v);
    s.aniso = v.aniso;
    s.custom_textures = v.textures;
    g_hd_max = v.hd_max;
    s.fx_bloom = v.bloom;
    s.fx_ssao = v.ssao;
    s.fx_sharpen = v.sharpen;
    s.fx_antialiasing = v.fxaa;
    s.light_shafts = v.shafts;
    s.light_beams = v.beams;
    s.depth_haze = v.haze;
    gpu::g_dof = v.dof;
}

std::vector<std::string> Differences(Preset p) {
    if (p == kAuto) p = g_auto;
    std::vector<std::string> d;
    if (p == kCustom || p >= kPresets) return d;
    const Values v = Of(p);
    const Settings& s = Get();
    if (s.render_percent != v.render) d.push_back("Render resolution");
    if (s.upscaler != Upscaler(v)) d.push_back("Upscaler");
    if (s.aniso != v.aniso) d.push_back("Texture filtering");
    if (s.custom_textures != v.textures) d.push_back("HD textures");
    if (g_hd_max != v.hd_max) d.push_back("HD texture size");
    if (s.fx_bloom != v.bloom) d.push_back("Bloom");
    if (s.fx_ssao != v.ssao) d.push_back("Ambient occlusion");
    if (s.fx_sharpen != v.sharpen) d.push_back("Sharpening");
    if (s.fx_antialiasing != v.fxaa) d.push_back("Anti-aliasing");
    if (s.light_shafts != v.shafts) d.push_back("Light shafts");
    if (s.light_beams != v.beams) d.push_back("Light beams");
    if (s.depth_haze != v.haze) d.push_back("Depth haze");
    if (gpu::g_dof != v.dof) d.push_back("Depth of field");
    return d;
}

std::string Describe() {
    if (g_setting == kAuto) return std::string("Auto (") + kPresetNames[g_auto] + ")";
    return kPresetNames[g_setting < kPresets ? g_setting : 0];
}

void OnLoad(const void* table) {
    const toml::table* t = static_cast<const toml::table*>(table);
    if (!t) {
        g_setting = kAuto;  // no settings file: the first run on this PC
    } else {
        g_setting = kCustom;  // a settings file from before presets: the player's own choices stay
        const std::string key = (*t)["graphics_preset"].value_or(std::string());
        for (uint32_t i = 0; i < kPresets; i++)
            if (key == kPresetKeys[i]) g_setting = i;
        g_hd_max = uint32_t(std::clamp<int64_t>((*t)["hd_texture_max"].value_or(int64_t(g_hd_max)), 0, 16384));
        g_auto_hw = (*t)["auto_hardware"].value_or(std::string());
    }
    if (const char* e = std::getenv("PON_PRESET")) {  // tests: PON_PRESET=low|medium|high|ultra|auto applies it over the file
        for (uint32_t i = 1; i < kPresets; i++)
            if (!std::strcmp(e, kPresetKeys[i])) {
                g_setting = i;
                g_auto_hw.clear();  // auto: choose again
                if (i != kAuto) Apply(Preset(i));
            }
    }
    if (const char* e = std::getenv("PON_HD_TEXTURE_MAX")) g_hd_max = uint32_t(std::atoi(e));
    const Hardware& h = Detect();
    g_auto = Pick(h, &g_auto_why);
    if (g_setting == kAuto) {
        // the first run, or another PC / graphics card since Auto last chose: choose again; else the file's values stay
        // (the player may have changed a row without leaving Auto in an old launcher)
        if (g_auto_hw != h.Signature()) {
            Apply(kAuto);
            LOGR("graphics preset: Auto chose %s for %s", kPresetNames[g_auto], g_auto_why.c_str());
        } else {
            LOGR("graphics preset: Auto (%s, chosen before for this PC)", kPresetNames[g_auto]);
        }
    } else {
        LOGR("graphics preset: %s (Auto would choose: %s)", kPresetNames[g_setting], g_auto_why.c_str());
    }
}

void OnSave(void* table) {
    toml::table& t = *static_cast<toml::table*>(table);
    t.insert_or_assign("graphics_preset", kPresetKeys[g_setting < kPresets ? g_setting : 0]);
    if (g_setting == kAuto) t.insert_or_assign("auto_hardware", g_auto_hw.empty() ? Detect().Signature() : g_auto_hw);
    t.insert_or_assign("hd_texture_max", int64_t(g_hd_max));
}

}  // namespace app::perf

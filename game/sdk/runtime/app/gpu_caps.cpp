// LOCAL (PON): gpu_caps.h
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

#include "app/app.h"
#include "app/gpu_caps.h"
#include "core/log.h"

namespace app {

namespace {

std::filesystem::path CapsFile() { return ExeDir() / "gpu_caps.txt"; }

bool ReadFile(GpuCaps& c) {
    std::ifstream f(CapsFile());
    if (!f) return false;
    std::string line;
    bool any = false;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        const bool b = v == "1";
        if (k == "adapter") c.adapter = v, any = true;
        else if (k == "vendor") c.vendor = uint32_t(std::strtoul(v.c_str(), nullptr, 0));
        else if (k == "dlss") c.dlss = b;
        else if (k == "dlssg") c.dlssg = b;
        else if (k == "fg_max") c.fg_max = uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "fg_dynamic") c.fg_dynamic = b;
        else if (k == "reflex") c.reflex = b;
        else if (k == "ngx") c.ngx = v;
        else if (k == "dlssg_ngx") c.dlssg_ngx = v;
    }
    c.from_game = any;
    return any;
}

// the first hardware adapter (the one the renderer asks for first: high performance); a guess from its name
void Guess(GpuCaps& c) {
    Microsoft::WRL::ComPtr<IDXGIFactory6> f6;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> a;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f6)))) {
        for (UINT i = 0; f6->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)) == S_OK; i++) {
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            char name[256] = {};
            WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof name - 1, nullptr, nullptr);
            c.adapter = name;
            c.vendor = d.VendorId;
            break;
        }
    }
    if (!c.Nvidia()) return;
    const std::string& n = c.adapter;
    auto has = [&](const char* s) { return n.find(s) != std::string::npos; };
    c.dlss = has("RTX");
    c.reflex = true;  // GeForce 900 and later
    // RTX 40: 2x; RTX 50: multi frame generation (the driver tells the real maximum once the game has run)
    const bool rtx50 = has("RTX 50") || has("RTX PRO") , rtx40 = has("RTX 40");
    c.dlssg = rtx40 || rtx50;
    c.fg_max = rtx50 ? 3 : rtx40 ? 1 : 0;
    c.fg_dynamic = false;
}

}  // namespace

const GpuCaps& Caps() {
    static GpuCaps c;
    static std::once_flag once;
    std::call_once(once, [] {
        if (!ReadFile(c)) Guess(c);
    });
    return c;
}

void WriteCaps(const GpuCaps& in) {
    if (std::getenv("PON_NO_STREAMLINE")) return;  // a test with Streamline held off says nothing about the card
    GpuCaps c = in;
    GpuCaps old;
    if (ReadFile(old) && old.adapter == c.adapter) {  // what this run did not learn (DLSS-G not loaded) is kept
        if (!c.fg_max) c.fg_max = old.fg_max, c.fg_dynamic = c.fg_dynamic || old.fg_dynamic;
        if (c.ngx.empty()) c.ngx = old.ngx;
        if (c.dlssg_ngx.empty()) c.dlssg_ngx = old.dlssg_ngx;
    }
    const std::filesystem::path p = CapsFile();
    std::ofstream f(p, std::ios::trunc);
    if (!f) return;
    char vendor[16];
    std::snprintf(vendor, sizeof vendor, "0x%04X", c.vendor);
    f << "# written by the game (DLSS / FSR support of this PC's graphics card) for the launcher\n";
    f << "adapter=" << c.adapter << "\nvendor=" << vendor << "\ndlss=" << int(c.dlss) << "\ndlssg=" << int(c.dlssg)
      << "\nfg_max=" << c.fg_max << "\nfg_dynamic=" << int(c.fg_dynamic) << "\nreflex=" << int(c.reflex) << "\nngx=" << c.ngx
      << "\ndlssg_ngx=" << c.dlssg_ngx << "\n";
    LOGR("gpu caps: %s, DLSS %d, DLSS-G %d (max %ux, dynamic %d), Reflex %d, NGX %s -> gpu_caps.txt", c.adapter.c_str(), int(c.dlss),
         int(c.dlssg), c.fg_max ? c.fg_max + 1 : 0, int(c.fg_dynamic), int(c.reflex), c.ngx.empty() ? "?" : c.ngx.c_str());
}

}  // namespace app

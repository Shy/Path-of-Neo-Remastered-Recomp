// LOCAL (ETM): statistics in the window title, once a second, from a thread of their own (the GPU counters can take
// milliseconds), in the Shinobi port's format. Off with title_stats = false in settings.toml or ETM_TITLE_STATS=0.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_6.h>
#include <dbghelp.h>  // LOCAL (PON) agent/perflow: PON_SAMPLE
#include <map>
#include <cstdio>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <functional>
#include <mutex>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <thread>
#include <vector>

#include "app/app.h"
#include "app/pace_stats.h"  // LOCAL (ETM)
#include "core/diag.h"
#include "core/log.h"
#include "cpu/x86_context.h"  // LOCAL (PON) agent/opt: X86FuncMapping for PON_PROFILE names
#include "gpu/backend.h"

#pragma comment(lib, "pdh.lib")
#pragma comment(lib, "dbghelp.lib")

namespace app {

namespace {

// LOCAL (ETM): the last frames' times (present to present, microseconds), written by the title's thread in RecordFrame,
// read once a second here for the frame time, the 1% low and the worst frame
constexpr uint32_t kRing = 1024;
std::atomic<uint32_t> g_ring[kRing];
std::atomic<uint64_t> g_ring_count{0};

std::mutex g_live_mu;
LiveStats g_live;

struct FrameStats {
    double avg_ms = 0, p99_ms = 0, max_ms = 0;
    uint32_t n = 0, stalls = 0;  // stalls: frames over 50 ms
};

// the frames since `since` (a ring count), at most the ring's size
FrameStats ReadFrames(uint64_t since) {
    FrameStats r;
    uint64_t end = g_ring_count.load(std::memory_order_acquire);
    if (end - since > kRing) since = end - kRing;
    std::vector<uint32_t> v;
    v.reserve(size_t(end - since));
    for (uint64_t i = since; i < end; i++) v.push_back(g_ring[i % kRing].load(std::memory_order_relaxed));
    if (v.empty()) return r;
    r.n = uint32_t(v.size());
    double sum = 0;
    for (uint32_t us : v) {
        sum += us;
        r.max_ms = std::max(r.max_ms, us / 1000.0);
        if (us > 50000) r.stalls++;
    }
    r.avg_ms = sum / v.size() / 1000.0;
    std::sort(v.begin(), v.end());
    r.p99_ms = v[std::min<size_t>(v.size() - 1, size_t(v.size() * 0.99))] / 1000.0;
    return r;
}

// LOCAL (ETM): the usual 1% low: the average frame rate of the slowest 1% of the last kRing frames (about 17 s at 60).
// The per second p99 above has only 60 samples, so it is the second's worst frame, not a 1% low.
double RollingOnePercentLow(uint32_t& frames) {
    uint64_t end = g_ring_count.load(std::memory_order_acquire);
    uint64_t begin = end > kRing ? end - kRing : 0;
    std::vector<uint32_t> v;
    v.reserve(size_t(end - begin));
    for (uint64_t i = begin; i < end; i++) v.push_back(g_ring[i % kRing].load(std::memory_order_relaxed));
    frames = uint32_t(v.size());
    if (v.size() < 100) return 0;
    size_t worst = v.size() / 100;
    std::partial_sort(v.begin(), v.begin() + worst, v.end(), std::greater<uint32_t>());
    double sum = 0;
    for (size_t i = 0; i < worst; i++) sum += v[i];
    return sum > 0 ? 1e6 * double(worst) / sum : 0;
}

// LOCAL (ETM): XBE_PERF=1, once a second: where the worst frame of the second went (app\pace_stats.h)
void LogPace() {
    namespace p = pace;
    auto ms = [](std::atomic<uint64_t>& a) { return a.exchange(0, std::memory_order_relaxed) / 1000.0; };
    double busy = ms(p::title_busy_max), game = ms(p::title_game_max), rec = ms(p::title_record_max),
           wait = ms(p::title_wait_max), gpu = ms(p::gpu_wait_max), gpu_sum = ms(p::gpu_wait_sum);
    double render = ms(p::render_max), present = ms(p::present_max), swap = ms(p::swap_max);
    double pso_sum = ms(p::pso_us), pso_max = ms(p::pso_max);
    double vb_late = ms(p::vblank_late_max), vb_cb = ms(p::vblank_cb_max);
    unsigned long long late = p::late_frames.exchange(0), psos = p::pso_creates.exchange(0),
                       hits = p::pso_prewarm_hits.exchange(0), vb_late1 = p::vblank_late_1ms.exchange(0),
                       warmed = p::pso_prewarmed.load();
    LOGI("pace: max ms title %.2f (game %.2f record %.2f wait %.2f gpu %.2f) render %.2f present %.2f swap %.2f | "
         "%llu frames >= 16 ms | gpu wait %.2f ms/s | pso %llu made %.2f ms (max %.2f), %llu pre-warmed hits, %llu "
         "pre-warmed total | vblank late max %.2f ms (%llu >= 1 ms) callback max %.2f",
         busy, game, rec, wait, gpu, render, present, swap, late, gpu_sum, psos, pso_sum, pso_max, hits, warmed, vb_late,
         vb_late1, vb_cb);
}

using Microsoft::WRL::ComPtr;

// the adapter the Direct3D renderers ask for first; null when there is none
ComPtr<IDXGIAdapter3> Adapter(std::wstring& name) {
    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIAdapter3> result;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapterByGpuPreference(0, std::getenv("PON_ADAPTER_MIN_POWER") ? DXGI_GPU_PREFERENCE_MINIMUM_POWER  // LOCAL (PON) agent/perflow
                                                                                            : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                   IID_PPV_ARGS(&adapter))))
        return result;
    DXGI_ADAPTER_DESC1 desc{};
    if (SUCCEEDED(adapter->GetDesc1(&desc))) name = desc.Description;
    adapter.As(&result);
    return result;
}

// this process's share of the GPU's 3D engines, as Task Manager counts it; -1 when unavailable
class GpuUsage {
public:
    GpuUsage() {
        if (PdhOpenQueryW(nullptr, 0, &query_) != ERROR_SUCCESS) return;
        wchar_t path[96];
        swprintf(path, 96, L"\\GPU Engine(pid_%lu_*engtype_3D)\\Utilization Percentage", GetCurrentProcessId());
        ok_ = PdhAddEnglishCounterW(query_, path, 0, &counter_) == ERROR_SUCCESS;
    }
    double Read() {
        // a rate needs two samples: the first call has none
        if (!ok_ || PdhCollectQueryData(query_) != ERROR_SUCCESS) return -1.0;
        DWORD bytes = 0, count = 0;
        if (PdhGetFormattedCounterArrayW(counter_, PDH_FMT_DOUBLE, &bytes, &count, nullptr) != PDH_STATUS(PDH_MORE_DATA))
            return -1.0;
        buffer_.resize(bytes);
        auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer_.data());
        if (PdhGetFormattedCounterArrayW(counter_, PDH_FMT_DOUBLE, &bytes, &count, items) != ERROR_SUCCESS) return -1.0;
        double total = 0.0;
        for (DWORD i = 0; i < count; i++)
            if (items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA || items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA)
                total += items[i].FmtValue.doubleValue;
        return std::min(total, 100.0);
    }

private:
    PDH_HQUERY query_ = nullptr;
    PDH_HCOUNTER counter_ = nullptr;
    bool ok_ = false;
    std::vector<uint8_t> buffer_;
};

uint64_t ProcessTime100ns() {
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user)) return 0;
    auto value = [](FILETIME t) { return uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime; };
    return value(kernel) + value(user);
}

void Run(HWND hwnd) {
    std::wstring gpu_name;
    ComPtr<IDXGIAdapter3> adapter = Adapter(gpu_name);
    GpuUsage usage;
    DWORD cpus = std::max<DWORD>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS), 1);

    std::wstring base;
    if (const char* lab = std::getenv("PON_TEST_LABEL"); lab && *lab) {  // LOCAL (PON): test windows say what they test, at the left of the title bar
        base = L"[TEST: ";
        for (const char* q = lab; *q; q++) base += wchar_t((unsigned char)*q);
        base += L"]  ";
    }
    base += kGame.title;
    base += L" ";
    for (const char* p = kVersion; *p; p++) base += wchar_t(*p);
    if (Instance()) base += L" (instance " + std::to_wstring(Instance()) + L")";

    auto last = std::chrono::steady_clock::now();
    uint64_t last_frames = g_frames_presented.load(std::memory_order_relaxed);
    uint64_t last_cpu = ProcessTime100ns();
    uint64_t last_ring = g_ring_count.load(std::memory_order_relaxed);
    uint64_t last_shown = g_frames_shown.load(std::memory_order_relaxed);
    uint64_t last_ticks = 0;  // LOCAL (PON)
    bool stats_shown = false;
    for (;;) {
        Sleep(1000);
        // LOCAL (ETM): shortcut F4 turns the statistics off and on live: off shows the plain title, no counters read
        const bool in_title = Get().title_stats;
        if (!in_title) {
            if (stats_shown) {
                std::wstring plain = base;
                while (!plain.empty() && plain.back() == L' ') plain.pop_back();
                SendMessageTimeoutW(hwnd, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(plain.c_str()), SMTO_ABORTIFHUNG, 500, nullptr);
                stats_shown = false;
            }
        }
        if (!in_title && !Get().stats_overlay) {
            last_shown = g_frames_shown.load(std::memory_order_relaxed);
            last = std::chrono::steady_clock::now();
            last_frames = g_frames_presented.load(std::memory_order_relaxed);
            last_cpu = ProcessTime100ns();
            last_ring = g_ring_count.load(std::memory_order_relaxed);
            continue;
        }
        stats_shown = in_title;
        LiveStats live;
        auto now = std::chrono::steady_clock::now();
        double seconds = std::chrono::duration<double>(now - last).count();
        uint64_t frames = g_frames_presented.load(std::memory_order_relaxed);
        uint64_t cpu = ProcessTime100ns();
        double fps = double(frames - last_frames) / seconds;
        double cpu_percent = double(cpu - last_cpu) / (seconds * 1e7 * cpus) * 100.0;
        uint64_t shown = g_frames_shown.load(std::memory_order_relaxed);
        live.fps = fps;
        live.shown = double(shown - last_shown) / seconds;
        live.cpu = cpu_percent;
        last_shown = shown;
        last = now;
        last_frames = frames;
        last_cpu = cpu;

        constexpr double kGb = 1024.0 * 1024.0 * 1024.0;
        PROCESS_MEMORY_COUNTERS_EX mem{};
        mem.cb = sizeof(mem);
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem), sizeof(mem));

        wchar_t text[96];
        std::wstring title = base + L" [";
        for (const char* p = RendererName(gpu::Renderer(Get().renderer)); *p; p++) title += wchar_t(*p);
        // LOCAL (PON): one decimal, and the game's logic ticks a second beside it (the frame rate can be above them)
        const uint64_t ticks = g_game_ticks.load(std::memory_order_relaxed);
        const double tick_rate = double(ticks - last_ticks) / seconds;
        last_ticks = ticks;
        if (ticks) live.tick = tick_rate;  // LOCAL (PON)
        // LOCAL (PON): with frame generation the FPS is the rate you see; the game's own frames follow in brackets
        const bool fgShown = live.shown > fps * 1.2;
        const double headFps = fgShown ? live.shown : fps;
        if (ticks) swprintf(text, 64, L"] | FPS %.1f (tick %.0f)", headFps, tick_rate);
        else swprintf(text, 64, L"] | FPS %.1f", headFps);
        if (fgShown) swprintf(text + wcslen(text), 40, L" (game %.0f)", fps);
        swprintf(text + wcslen(text), 24, L" | CPU %.0f%%", cpu_percent);
        title += text;
        // LOCAL (ETM): frame time, the 1% low (the slowest 1% of the last second's frames) and the worst frame
        FrameStats fs = ReadFrames(last_ring);
        last_ring = g_ring_count.load(std::memory_order_relaxed);
        if (fs.n) {
            // LOCAL (ETM): the title bar's 1% low is now over the last 1024 frames (it was the second's worst frame)
            uint32_t ring_n = 0;
            double ring_low = RollingOnePercentLow(ring_n);
            swprintf(text, 64, L" | %.1f ms (1%% low %.0f, max %.0f ms)", fs.avg_ms,
                     ring_low > 0 ? ring_low : (fs.p99_ms > 0 ? 1000.0 / fs.p99_ms : 0.0), fs.max_ms);
            title += text;
            live.ms = fs.avg_ms;
            live.low = ring_low;
            live.worst_ms = fs.max_ms;
            if (diag::Perf()) {
                LOGI("ftime: %u frames avg %.2f ms p99 %.2f ms (1%% low %.1f fps) max %.2f ms, %u frames over 50 ms, "
                     "ring 1%% low %.1f fps over %u frames",
                     fs.n, fs.avg_ms, fs.p99_ms, fs.p99_ms > 0 ? 1000.0 / fs.p99_ms : 0.0, fs.max_ms, fs.stalls,
                     ring_low, ring_n);
                LogPace();
            }
        }
        double gpu_percent = usage.Read();
        live.gpu = gpu_percent;
        live.ram_gb = double(mem.PrivateUsage) / kGb;
        for (wchar_t ch : gpu_name) live.gpu_name += char(ch < 128 ? ch : '?');
        if (gpu_percent >= 0.0) swprintf(text, 64, L" | GPU %.0f%%", gpu_percent);
        else swprintf(text, 64, L" | GPU --");
        title += text;
        if (!gpu_name.empty()) title += L" (" + gpu_name + L")";
        swprintf(text, 64, L" | RAM %.2f GB", double(mem.PrivateUsage) / kGb);
        title += text;
        DXGI_QUERY_VIDEO_MEMORY_INFO video{};
        if (adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &video))) {
            live.vram_gb = double(video.CurrentUsage) / kGb;
            swprintf(text, 64, L" | VRAM %.2f GB", live.vram_gb);
            title += text;
        }
        // LOCAL (PON) agent/perflow: memory per second in the log for low-end measurements (XBE_PERF tests only)
        if (diag::Perf())
            LOGI("mem: RAM %.3f GB (working set %.3f GB), VRAM %.3f GB of budget %.3f GB", double(mem.PrivateUsage) / kGb,
                 double(mem.WorkingSetSize) / kGb, double(video.CurrentUsage) / kGb, double(video.Budget) / kGb);
        // the window's picture size; a minimized window has none, so the last one stays
        static RECT size{};
        if (RECT r{}; !IsIconic(hwnd) && GetClientRect(hwnd, &r) && r.right && r.bottom) size = r;
        if (size.right) {
            swprintf(text, 64, L" | %ldx%ld", size.right, size.bottom);
            title += text;
            if (uint32_t percent = Get().render_percent; percent != 100) {
                swprintf(text, 64, L" (render %u%%)", percent);
                title += text;
            }
        }
        live.width = uint32_t(size.right);
        live.height = uint32_t(size.bottom);
        {
            std::lock_guard l(g_live_mu);
            g_live = live;
        }
        if (!in_title) continue;
        // with a timeout: a busy window thread skips a second rather than holding this one
        SendMessageTimeoutW(hwnd, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(title.c_str()), SMTO_ABORTIFHUNG, 500, nullptr);
    }
}

}  // namespace

// LOCAL (PON) agent/perflow: the render thread's handle for PON_SAMPLE (set by gpu/render_thread.cpp)
static std::atomic<HANDLE> g_sample_render_thread{nullptr};
void SampleRegisterRenderThread() {
    if (!std::getenv("PON_SAMPLE") && !std::getenv("PON_FTIME_CSV")) return;  // LOCAL (PON) agent/opt: also for the CSV's cycle column
    HANDLE th = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &th, THREAD_ALL_ACCESS, FALSE, 0);
    g_sample_render_thread = th;
}
// LOCAL (PON) agent/perflow: up to 6 return addresses of a suspended thread, by the function tables (PON_SAMPLE)
static void UnwindSample(CONTEXT c, uint64_t* pc) {
    __try {
        for (int k = 0; k < 6 && c.Rip; k++) {
            pc[k] = c.Rip;
            DWORD64 base = 0;
            PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(c.Rip, &base, nullptr);
            if (!fn) break;
            void* handler = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, fn, &c, &handler, &frame, nullptr);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// LOCAL (ETM): called by the title's thread after each present
void RecordFrame() {
    using clock = std::chrono::steady_clock;
    static clock::time_point last = clock::now();
    auto now = clock::now();
    uint64_t us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(now - last).count());
    last = now;
    // LOCAL (PON) agent/perflow: PON_FTIME_CSV=path writes every frame (seconds since process start, frame us) for hitch analysis
    {
        static FILE* csv = [] { const char* p = std::getenv("PON_FTIME_CSV"); return p ? std::fopen(p, "w") : nullptr; }();
        static const clock::time_point t0 = clock::now();
        // LOCAL (PON) agent/opt: + CPU cycles the title thread and the render thread used this frame (waits and time
        // taken by other processes excluded, so it compares builds on a loaded PC)
        if (csv) {
            static uint64_t last_title = 0, last_render = 0;
            ULONG64 ct = 0, cr = 0;
            QueryThreadCycleTime(GetCurrentThread(), &ct);
            if (HANDLE rt = g_sample_render_thread.load()) QueryThreadCycleTime(rt, &cr);
            std::fprintf(csv, "%.4f,%llu,%llu,%llu\n", std::chrono::duration<double>(now - t0).count(), (unsigned long long)us,
                         (unsigned long long)(last_title ? ct - last_title : 0), (unsigned long long)(last_render ? cr - last_render : 0));
            last_title = ct;
            last_render = cr;
        }
    }
    // LOCAL (PON) agent/perflow: PON_TEST_FLIP="seconds:key=value,key=value;seconds:..." changes settings live at a time (keys
    // upscaler, render_percent, frame_generation, fg_kind) like the H menu does, and logs "flip:" with the frame number
    {
        struct Flip { double at; std::string spec; bool done = false; };
        static std::vector<Flip> flips = [] {
            std::vector<Flip> v;
            if (const char* e = std::getenv("PON_TEST_FLIP")) {
                std::string s = e;
                size_t p = 0;
                while (p < s.size()) {
                    size_t q = s.find(';', p);
                    if (q == std::string::npos) q = s.size();
                    std::string item = s.substr(p, q - p);
                    size_t c = item.find(':');
                    if (c != std::string::npos) v.push_back({std::atof(item.substr(0, c).c_str()), item.substr(c + 1)});
                    p = q + 1;
                }
            }
            return v;
        }();
        static const clock::time_point f0 = clock::now();
        if (!flips.empty()) {
            const double t = std::chrono::duration<double>(now - f0).count();
            for (auto& f : flips) {
                if (f.done || t < f.at) continue;
                f.done = true;
                size_t p = 0;
                while (p < f.spec.size()) {
                    size_t q = f.spec.find(',', p);
                    if (q == std::string::npos) q = f.spec.size();
                    std::string kv = f.spec.substr(p, q - p);
                    size_t eq = kv.find('=');
                    if (eq != std::string::npos) {
                        std::string k = kv.substr(0, eq);
                        uint32_t val = uint32_t(std::atoi(kv.c_str() + eq + 1));
                        if (k == "upscaler") Get().upscaler = val;
                        else if (k == "render_percent") Get().render_percent = val;
                        else if (k == "frame_generation") Get().frame_generation = val != 0;
                        else if (k == "fg_kind") Get().fg_kind = val;
                    }
                    p = q + 1;
                }
                LOGI("flip: %s at %.3f s (frame %llu)", f.spec.c_str(), t, (unsigned long long)g_ring_count.load());
            }
        }
    }
    // LOCAL (PON) agent/perflow: PON_SAMPLE=1 samples this thread's instruction pointer every ~0.3 ms and names the top
    // functions of every frame over 24 ms in the log ("hitch:" lines): where the title thread spent the long frame
    {
        struct Sample { double t; uint64_t pc[6]; };
        static const bool on = std::getenv("PON_SAMPLE") != nullptr;
        static std::vector<Sample> rings[2] = {std::vector<Sample>(1 << 17), std::vector<Sample>(1 << 17)};
        static std::atomic<uint64_t> heads[2];
        static std::atomic<bool> started{false};
        static const clock::time_point s0 = clock::now();
        if (on) {
            if (!started.exchange(true)) {
                HANDLE th = nullptr;
                DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &th, THREAD_ALL_ACCESS, FALSE, 0);
                std::thread([th] {
                    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
                    for (;;) {
                        Sleep(0);
                        LARGE_INTEGER a, b, f;
                        QueryPerformanceFrequency(&f);
                        QueryPerformanceCounter(&a);
                        do QueryPerformanceCounter(&b); while ((b.QuadPart - a.QuadPart) * 1000000 / f.QuadPart < 300);
                        for (int w = 0; w < 2; w++) {  // 0 the title thread, 1 the render thread (registered by render_thread.cpp)
                            HANDLE target = w ? g_sample_render_thread.load() : th;
                            if (!target || SuspendThread(target) == DWORD(-1)) continue;
                            CONTEXT c{};
                            c.ContextFlags = CONTEXT_CONTROL;
                            bool ok = GetThreadContext(target, &c);
                            ResumeThread(target);
                            if (!ok) continue;
                            uint64_t h = heads[w].load(std::memory_order_relaxed);
                            Sample& smp = rings[w][h % rings[w].size()];
                            smp.t = std::chrono::duration<double>(clock::now() - s0).count();
                            for (int k = 0; k < 6; k++) smp.pc[k] = 0;
                            UnwindSample(c, smp.pc);
                            heads[w].store(h + 1, std::memory_order_release);
                        }
                    }
                }).detach();
            }
            static const uint64_t thresh_us = std::getenv("PON_SAMPLE_MS") ? uint64_t(std::atof(std::getenv("PON_SAMPLE_MS")) * 1000) : 24000;
            if (us > thresh_us) {
                static bool symInit = [] { SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS); return SymInitialize(GetCurrentProcess(), nullptr, TRUE) != 0; }();
                (void)symInit;
                double tn = std::chrono::duration<double>(now - s0).count(), tb = tn - double(us) / 1e6;
                for (int w = 0; w < 2; w++) {
                auto& ring = rings[w];
                std::map<std::string, int> hist;
                uint64_t h = heads[w].load(std::memory_order_acquire);
                int total = 0;
                for (uint64_t k = h > ring.size() ? h - ring.size() : 0; k < h; k++) {
                    const Sample& s = ring[k % ring.size()];
                    if (s.t < tb || s.t > tn || !s.pc[0]) continue;
                    std::string name;
                    for (int d = 0; d < 6 && s.pc[d]; d++) {
                        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
                        auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
                        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
                        sym->MaxNameLen = 255;
                        DWORD64 disp = 0;
                        char one[120];
                        if (SymFromAddr(GetCurrentProcess(), s.pc[d], &disp, sym)) std::snprintf(one, sizeof one, "%.60s", sym->Name);
                        else std::snprintf(one, sizeof one, "%llX", (unsigned long long)s.pc[d]);
                        name += (d ? " < " : "") + std::string(one);
                    }
                    hist[name]++;
                    total++;
                }
                std::vector<std::pair<int, std::string>> top;
                for (auto& [n, c] : hist) top.push_back({c, n});
                std::sort(top.rbegin(), top.rend());
                std::string line;
                for (size_t k = 0; k < top.size() && k < 6; k++) line += " " + std::to_string(top[k].first) + "x " + top[k].second + ";";
                if (total) LOGI("hitch: %s frame %.1f ms at %.2f s, %d samples:%s", w ? "RENDER" : "title", us / 1000.0, tn, total, line.c_str());
                }
            }
            // LOCAL (PON) agent/opt: PON_PROFILE=<sec> also prints a whole-run profile every <sec> seconds ("prof:" lines):
            // samples by module, top leaf functions (self time), and for leaves outside the game code DLL the guest function
            // that called into the runtime ("via"), cumulative since PON_PROFILE_FROM seconds
            static const double prof_every = std::getenv("PON_PROFILE") ? std::atof(std::getenv("PON_PROFILE")) : 0.0;
            static const double prof_from = std::getenv("PON_PROFILE_FROM") ? std::atof(std::getenv("PON_PROFILE_FROM")) : 0.0;
            if (prof_every > 0) {
                static double prof_last = prof_from;
                static uint64_t prof_tail[2] = {0, 0};
                static std::map<std::string, int> leaf[2], via[2], mods[2], chain[2];
                static int ptotal[2] = {0, 0};
                static std::map<uint64_t, std::string> names;
                static std::map<uint64_t, std::string> modnames;
                const double tn = std::chrono::duration<double>(now - s0).count();
                if (tn >= prof_last + prof_every) {
                    static bool symInit2 = [] { SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS); return SymInitialize(GetCurrentProcess(), nullptr, TRUE) != 0; }();
                    (void)symInit2;
                    static bool refreshed = SymRefreshModuleList(GetCurrentProcess()) != 0;  // the code DLL is delay loaded after SymInitialize
                    (void)refreshed;
                    static const HMODULE code = GetModuleHandleW(L"PathOfNeoRemastered.dll");
                    static const HMODULE exe = GetModuleHandleW(nullptr);
                    auto modOf = [&](uint64_t pc) -> std::string {
                        HMODULE m = nullptr;
                        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(pc), &m)) return "?";
                        auto it = modnames.find(uint64_t(m));
                        if (it != modnames.end()) return it->second;
                        wchar_t wn[MAX_PATH]; GetModuleFileNameW(m, wn, MAX_PATH);
                        std::wstring ws = wn; ws = ws.substr(ws.find_last_of(L"\\/") + 1);
                        std::string s(ws.begin(), ws.end());
                        return modnames[uint64_t(m)] = s;
                    };
                    auto inCode = [&](uint64_t pc) {
                        HMODULE m = nullptr;
                        return code && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(pc), &m) && m == code;
                    };
                    // code DLL addresses by the recompiler's own table (dbghelp mixes up PathOfNeoRemastered.dll/.exe)
                    static const std::vector<std::pair<uint64_t, uint32_t>> guestFns = [] {
                        std::vector<std::pair<uint64_t, uint32_t>> v;
                        HMODULE c = GetModuleHandleW(L"PathOfNeoRemastered.dll");
                        MODULEINFO mi{};
                        if (!c || !GetModuleInformation(GetCurrentProcess(), c, &mi, sizeof mi)) return v;
                        auto* m = reinterpret_cast<const X86FuncMapping*>(GetProcAddress(c, "X86FuncMappings"));
                        for (; m && m->host; m++) {
                            uint64_t h = uint64_t(m->host);
                            if (h >= uint64_t(mi.lpBaseOfDll) && h < uint64_t(mi.lpBaseOfDll) + mi.SizeOfImage) v.push_back({h, m->guest});
                        }
                        std::sort(v.begin(), v.end());
                        return v;
                    }();
                    auto nameOf = [&](uint64_t pc) -> std::string {
                        auto it = names.find(pc);
                        if (it != names.end()) return it->second;
                        if (inCode(pc) && !guestFns.empty()) {
                            // the host function that holds pc, by its unwind table entry; exact entry = that guest function
                            DWORD64 ib = 0;
                            uint64_t start = pc;
                            if (PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(pc, &ib, nullptr)) start = ib + rf->BeginAddress;
                            auto g = std::lower_bound(guestFns.begin(), guestFns.end(), std::make_pair(start, 0u));
                            char one[48];
                            if (g != guestFns.end() && g->first == start) std::snprintf(one, sizeof one, "g_%08X", g->second);
                            else {
                                g = std::upper_bound(guestFns.begin(), guestFns.end(), std::make_pair(pc, ~0u));
                                if (g == guestFns.begin()) std::snprintf(one, sizeof one, "dll+%llX", (unsigned long long)pc);
                                else std::snprintf(one, sizeof one, "~g_%08X+%llX", std::prev(g)->second, (unsigned long long)(pc - std::prev(g)->first));
                            }
                            return names[pc] = one;
                        }
                        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
                        auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
                        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
                        sym->MaxNameLen = 255;
                        DWORD64 disp = 0;
                        char one[160];
                        if (SymFromAddr(GetCurrentProcess(), pc, &disp, sym)) std::snprintf(one, sizeof one, "%.80s", sym->Name);
                        else std::snprintf(one, sizeof one, "%s+%llX", modOf(pc).c_str(), (unsigned long long)pc);
                        return names[pc] = one;
                    };
                    for (int w = 0; w < 2; w++) {
                        auto& ring = rings[w];
                        uint64_t h = heads[w].load(std::memory_order_acquire);
                        uint64_t k0 = std::max(prof_tail[w], h > ring.size() ? h - ring.size() : 0);
                        for (uint64_t k = k0; k < h; k++) {
                            const Sample& s = ring[k % ring.size()];
                            if (s.t < prof_from || !s.pc[0]) continue;
                            ptotal[w]++;
                            mods[w][modOf(s.pc[0])]++;
                            leaf[w][nameOf(s.pc[0])]++;
                            if (!inCode(s.pc[0])) {
                                for (int d = 1; d < 6 && s.pc[d]; d++)
                                    if (inCode(s.pc[d])) { via[w][nameOf(s.pc[0]) + " via " + nameOf(s.pc[d])]++; break; }
                                // system DLL leaves: the first frame in our own code (exe or code DLL) that called them
                                HMODULE lm = nullptr;
                                GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(s.pc[0]), &lm);
                                if (lm != exe)
                                    for (int d = 1; d < 6 && s.pc[d]; d++) {
                                        HMODULE fm = nullptr;
                                        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(s.pc[d]), &fm);
                                        if (fm == exe || fm == code) { chain[w][nameOf(s.pc[0]) + " < " + nameOf(s.pc[d])]++; break; }
                                    }
                            }
                        }
                        prof_tail[w] = h;
                        auto dump = [&](const char* what, std::map<std::string, int>& m, size_t n) {
                            std::vector<std::pair<int, std::string>> top;
                            for (auto& [nm, c] : m) top.push_back({c, nm});
                            std::sort(top.rbegin(), top.rend());
                            for (size_t i = 0; i < top.size() && i < n; i++)
                                LOGI("prof: %s %s %5.1f%% %6d %s", w ? "RENDER" : "title", what, 100.0 * top[i].first / std::max(1, ptotal[w]), top[i].first, top[i].second.c_str());
                        };
                        LOGI("prof: %s at %.1f s, %d samples since %.1f s", w ? "RENDER" : "title", tn, ptotal[w], prof_from);
                        dump("mod", mods[w], 8);
                        dump("leaf", leaf[w], w ? 15 : 40);
                        dump("via", via[w], w ? 0 : 25);
                        dump("sys", chain[w], w ? 10 : 20);
                    }
                    prof_last = tn;
                }
            }
        }
    }
    uint64_t i = g_ring_count.load(std::memory_order_relaxed);
    g_ring[i % kRing].store(uint32_t(std::min<uint64_t>(us, 0xFFFFFFFFu)), std::memory_order_relaxed);
    g_ring_count.store(i + 1, std::memory_order_release);
}

LiveStats ReadLiveStats() {
    std::lock_guard l(g_live_mu);
    return g_live;
}

// LOCAL (PON): the overlay's frame time graph (render thread, each frame)
uint32_t ReadFrameTimes(float* ms, uint32_t n) {
    const uint64_t end = g_ring_count.load(std::memory_order_acquire);
    n = uint32_t(std::min<uint64_t>({n, end, kRing}));
    for (uint32_t i = 0; i < n; i++) ms[i] = g_ring[(end - n + i) % kRing].load(std::memory_order_relaxed) / 1000.0f;
    return n;
}

void StartTitleStats() {
    // LOCAL (ETM): the thread always runs (unless ETM_TITLE_STATS=0) so F4 can turn the statistics on later
    if (const char* v = std::getenv("ETM_TITLE_STATS"); v && !std::strcmp(v, "0")) return;
    std::thread(Run, static_cast<HWND>(Window())).detach();
}

}  // namespace app

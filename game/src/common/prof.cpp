// PON_PROF=1: where slow frames go. The title's frame end (hooks.cpp, 0x161208) reports each frame; once a second a line
// gives the frame count by vertical blanks taken, the time outside and inside the frame end, and the game thread's CPU
// time. The game thread is sampled every 2 ms and the samples of frames longer than PON_PROF_SLOW ms (36) are kept; every
// 10 s the most frequent places (innermost, and the recompiled functions on the stack) are logged.
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/app.h"
#include "core/log.h"

#pragma comment(lib, "dbghelp.lib")

namespace app {
namespace {

using clk = std::chrono::steady_clock;
double Ms(clk::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

struct Sample { DWORD64 pc[24]; int n; };
std::mutex g_mu;
std::vector<Sample> g_frame;            // samples of the running frame
std::vector<Sample> g_slow;             // samples of slow frames
HANDLE g_thread = nullptr;

void Sampler() {
    for (;;) {
        Sleep(2);
        Sample s{};
        std::lock_guard<std::mutex> lock(g_mu);
        if (g_frame.size() > 2000) continue;
        g_frame.reserve(2001);  // no allocation while the thread is stopped
        if (SuspendThread(g_thread) == DWORD(-1)) continue;
        CONTEXT c{};
        c.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(g_thread, &c)) {
            while (s.n < 24 && c.Rip) {
                s.pc[s.n++] = c.Rip;
                DWORD64 base = 0;
                PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &base, nullptr);
                if (!f) {
                    c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);
                    c.Rsp += 8;
                } else {
                    void* data = nullptr;
                    DWORD64 frame = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &data, &frame, nullptr);
                }
            }
        }
        ResumeThread(g_thread);
        if (s.n) g_frame.push_back(s);
    }
}

std::string Name(DWORD64 pc) {
    char buf[sizeof(SYMBOL_INFO) + 256]{};
    auto* s = reinterpret_cast<SYMBOL_INFO*>(buf);
    s->SizeOfStruct = sizeof(SYMBOL_INFO);
    s->MaxNameLen = 255;
    IMAGEHLP_MODULE64 m{};
    m.SizeOfStruct = sizeof(m);
    const bool mod = SymGetModuleInfo64(GetCurrentProcess(), pc, &m);
    std::string where = mod ? m.ModuleName : "?";
    DWORD64 off = 0;
    if (SymFromAddr(GetCurrentProcess(), pc, &off, s)) return where + "!" + s->Name;
    return where;
}

void Report() {
    std::vector<Sample> v;
    v.swap(g_slow);
    if (v.empty()) return;
    static bool init = false;
    if (!init) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        SymInitialize(GetCurrentProcess(), nullptr, TRUE);
        init = true;
    }
    std::map<std::string, int> self, incl;
    for (const Sample& s : v) {
        self[Name(s.pc[0])]++;
        std::vector<std::string> seen;
        for (int i = 0; i < s.n; i++) {
            std::string n = Name(i ? s.pc[i] - 1 : s.pc[i]);
            if (std::find(seen.begin(), seen.end(), n) == seen.end()) seen.push_back(n), incl[n]++;
        }
    }
    auto top = [&](std::map<std::string, int>& m, const char* what, size_t count) {
        std::vector<std::pair<int, std::string>> t;
        for (auto& [k, n] : m) t.push_back({n, k});
        std::sort(t.rbegin(), t.rend());
        for (size_t i = 0; i < t.size() && i < count; i++)
            LOGI("prof: %s %5.1f%% %s", what, 100.0 * t[i].first / double(v.size()), t[i].second.c_str());
    };
    LOGI("prof: %zu samples in slow frames", v.size());
    top(self, "self", 15);
    top(incl, "incl", 30);
}

}  // namespace

void ProfFrame(bool enter, uint32_t blanks) {
    static const bool on = std::getenv("PON_PROF") != nullptr;
    if (!on) return;
    static const double slow_ms = std::getenv("PON_PROF_SLOW") ? std::atof(std::getenv("PON_PROF_SLOW")) : 36.0;
    static clk::time_point left = clk::now(), entered = clk::now(), second = clk::now(), report = clk::now();
    static double outside = 0, inside = 0, outside_max = 0, cpu_last = 0;
    static uint32_t n = 0, by[6] = {};
    static uint64_t ticks_last = 0;
    if (!g_thread) {
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_thread, 0, FALSE,
                        DUPLICATE_SAME_ACCESS);
        std::thread(Sampler).detach();
    }
    const auto now = clk::now();
    if (enter) {
        entered = now;
        const double work = Ms(now - left);
        outside += work;
        outside_max = std::max(outside_max, work);
        return;
    }
    const double wait = Ms(now - entered), whole = Ms(now - left);
    inside += wait;
    left = now;
    n++;
    by[std::min<uint32_t>(blanks, 5)]++;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (whole > slow_ms) g_slow.insert(g_slow.end(), g_frame.begin(), g_frame.end());
        g_frame.clear();
    }
    if (Ms(now - second) >= 1000.0) {
        FILETIME a, b, k, u;
        GetThreadTimes(GetCurrentThread(), &a, &b, &k, &u);
        const double cpu = (double((uint64_t(k.dwHighDateTime) << 32) + k.dwLowDateTime) +
                            double((uint64_t(u.dwHighDateTime) << 32) + u.dwLowDateTime)) / 1e4;
        LOGI("prof: %u frames, blanks 1:%u 2:%u 3:%u 4:%u 5+:%u | outside frame end %.1f ms (max %.1f), inside %.1f ms, "
             "game thread cpu %.1f ms per frame | ticks %llu", n, by[1], by[2], by[3], by[4], by[5], outside / n, outside_max,
             inside / n, (cpu - cpu_last) / n, (unsigned long long)(g_game_ticks.load() - ticks_last));
        ticks_last = g_game_ticks.load();
        cpu_last = cpu;
        second = now;
        outside = inside = outside_max = 0;
        n = 0;
        for (uint32_t& x : by) x = 0;
        if (Ms(now - report) >= 10000.0) {
            report = now;
            Report();
        }
    }
}

}  // namespace app

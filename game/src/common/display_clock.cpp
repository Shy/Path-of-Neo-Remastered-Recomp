// LOCAL (PON) agent/pace60: the game's vertical blank clock (xdk/d3d8.cpp VerticalBlank) locked to the screen.
//
// The title ends a frame after two of its vertical blanks, and the host makes those blanks at twice the game's frame
// rate. They used to come from a free CPU timer, while a vsync'd present waits for the SCREEN's blank: two clocks that
// drift apart (a 60.000 timer on a 59.94 Hz screen gains a frame every ~17 s: the swap chain's queue fills, a present
// blocks, the next game frame sees 3 blanks and the title waits for a 4th: a 33 ms hitch and a repeated picture).
// With vsync on and the blank rate a whole multiple (or whole fraction) of the screen's refresh, the blanks now follow
// the screen: IDXGIOutput::WaitForVBlank for the first blank of each refresh, the others evenly inside it. The refresh
// period is measured from the screen's own blanks (59.94 is not 60). Anything else (vsync off, 60 fps on 144 Hz, no
// output) keeps the timer, now a high-resolution waitable timer plus a short spin instead of a 1.5 ms yield spin.
// PON_VBLANK_LOCK=1 turns the lock on (agent/smooth: off by default).
#define NOMINMAX
#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <thread>

#include "app/app.h"
#include "core/log.h"

#pragma comment(lib, "dxgi.lib")

namespace app {
namespace {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

struct DisplayClock {
    ComPtr<IDXGIFactory1> factory;
    ComPtr<IDXGIOutput> output;
    HMONITOR monitor = nullptr;
    Clock::time_point next_check{}, last_vblank{};
    double period_us = 0;       // measured refresh period
    int samples = 0;            // intervals measured since the output was found
    int bad = 0;                // waits that came back at once (no real blank): the lock gives up
    bool dead = false;
    int phase = 0;              // blank index inside the refresh (n per refresh) or refreshes to skip
    HANDLE timer = nullptr;
};
DisplayClock g_dc;

bool LockWanted() {
    static const bool on = [] {
        // LOCAL (PON) agent/smooth: opt-in (PON_VBLANK_LOCK=1): untested, and agent/opt's waitable-timer blank has measured
        // results; on a VRR screen the display follows the presents anyway
        const char* v = std::getenv("PON_VBLANK_LOCK");
        return v && *v == '1';
    }();
    return on;
}

// the output the game window is on (checked every 2 s: a move to another screen)
bool FindOutput(DisplayClock& d) {
    const auto now = Clock::now();
    if (d.output && now < d.next_check) return true;
    d.next_check = now + std::chrono::seconds(2);
    HWND hwnd = static_cast<HWND>(Window());
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    if (d.output && mon == d.monitor) return true;
    if (!d.factory && FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&d.factory)))) return false;
    if (!d.factory->IsCurrent()) {
        d.factory.Reset();
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&d.factory)))) return false;
    }
    ComPtr<IDXGIAdapter1> ad;
    for (UINT a = 0; d.factory->EnumAdapters1(a, &ad) != DXGI_ERROR_NOT_FOUND; a++) {
        ComPtr<IDXGIOutput> out;
        for (UINT o = 0; ad->EnumOutputs(o, &out) != DXGI_ERROR_NOT_FOUND; o++) {
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(out->GetDesc(&desc)) && desc.Monitor == mon) {
                d.output = out;
                d.monitor = mon;
                d.samples = 0;
                d.period_us = 0;
                d.phase = 0;
                LOGI("vblank lock: screen %ls found, measuring its refresh", desc.DeviceName);
                return true;
            }
            out.Reset();
        }
        ad.Reset();
    }
    d.output.Reset();
    return false;
}

}  // namespace

// a precise wait until t: a high-resolution waitable timer to about 0.6 ms before, then yield until t
void PreciseWaitUntil(Clock::time_point t) {
    DisplayClock& d = g_dc;
    if (!d.timer) d.timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const auto now = Clock::now();
    const auto margin = std::chrono::microseconds(600);
    if (t - now > margin) {
        if (d.timer) {
            LARGE_INTEGER due;
            due.QuadPart = -int64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t - now - margin).count() / 100);
            if (SetWaitableTimerEx(d.timer, &due, 0, nullptr, nullptr, nullptr, 0)) WaitForSingleObject(d.timer, 1000);
        } else {
            std::this_thread::sleep_until(t - std::chrono::microseconds(1500));
        }
    }
    while (Clock::now() < t) std::this_thread::yield();
}

// blank_rate: the title's blanks a second (2 x GameFps). True: waited for the next blank on the screen's clock; false:
// the caller keeps its own schedule (next) and waits with PreciseWaitUntil.
bool DisplayClockWait(double blank_rate) {
    DisplayClock& d = g_dc;
    if (d.dead || !LockWanted() || !Get().vsync || !FindOutput(d)) return false;
    // learning the refresh: one blank per screen refresh until 20 intervals are measured
    auto wait_vblank = [&]() -> bool {
        const auto t0 = Clock::now();
        if (FAILED(d.output->WaitForVBlank())) {
            d.output.Reset();
            return false;
        }
        const auto t = Clock::now();
        if (t - t0 < std::chrono::microseconds(300) && d.samples > 0) {
            // came back at once: the screen is off, or this is a remote session; after many in a row, no lock
            if (++d.bad > 120) {
                d.dead = true;
                LOGI("vblank lock: the screen's blanks are not real (waits return at once): the timer paces instead");
            }
        } else {
            d.bad = 0;
        }
        if (d.last_vblank != Clock::time_point{}) {
            const double us = std::chrono::duration<double, std::micro>(t - d.last_vblank).count();
            // one refresh (a missed blank shows as two or more: not a sample)
            if (us > 2000 && us < 60000 && (d.period_us == 0 || std::fabs(us - d.period_us) < d.period_us * 0.25)) {
                d.period_us = d.period_us == 0 ? us : d.period_us * 0.95 + us * 0.05;
                d.samples++;
                if (d.samples == 20) LOGI("vblank lock: refresh %.3f Hz measured", 1e6 / d.period_us);
            }
        }
        d.last_vblank = t;
        return true;
    };
    if (d.samples < 20) return wait_vblank();
    const double hz = 1e6 / d.period_us;
    const double ratio = blank_rate / hz;
    int n = int(std::lround(ratio)), m = 0;
    if (n < 1 || std::fabs(ratio - n) > 0.02 * n) {
        n = 0;
        m = int(std::lround(1.0 / ratio));
        if (m < 2 || std::fabs(1.0 / ratio - m) > 0.02 * m) return false;  // no whole relation (60 fps on 144 Hz)
    }
    static int logged_n = -1, logged_m = -1;
    if (n != logged_n || m != logged_m) {
        logged_n = n, logged_m = m;
        LOGI("vblank lock: %.1f blanks/s on a %.3f Hz screen: %s", blank_rate, hz,
             n ? (std::to_string(n) + " per refresh").c_str() : ("one every " + std::to_string(m) + " refreshes").c_str());
    }
    if (m) {  // one blank every m refreshes
        for (int i = 0; i < m; i++)
            if (!wait_vblank()) return false;
        return true;
    }
    if (d.phase == 0 || n == 1) {
        if (!wait_vblank()) return false;
        d.phase = n > 1 ? 1 : 0;
        return true;
    }
    // the other blanks of this refresh, evenly inside it
    PreciseWaitUntil(d.last_vblank + std::chrono::microseconds(int64_t(d.period_us * d.phase / n)));
    d.phase = (d.phase + 1) % n;
    return true;
}

}  // namespace app

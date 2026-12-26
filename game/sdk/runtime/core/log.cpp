#include "core/log.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace logx {

static std::mutex g_mutex;
static FILE* g_file = nullptr;
static std::string g_path;
static auto g_start = std::chrono::steady_clock::now();

constexpr int kKeep = 30;

// LOCAL (PON) agent/cutcomposite: the lines are written by a thread of their own. fwrite / fflush ran in the caller under the log's lock:
// when the disk held a write up, every thread that logged stood still (film test f2: the renderer for 1.16 s inside one draw).
// g_mutex guards the lines that wait, g_io the files; Flush writes what waits before it returns, errors do so at once.
static std::mutex g_io;
static std::condition_variable g_cv;
static std::string g_wait;

static void Drain() {
    std::lock_guard<std::mutex> io(g_io);
    std::string out;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        out.swap(g_wait);
    }
    if (out.empty()) return;
    if (g_file) std::fwrite(out.data(), 1, out.size(), g_file), std::fflush(g_file);
    std::fwrite(out.data(), 1, out.size(), stderr);
}

static void StartWriter() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread([] {
            for (;;) {
                {
                    std::unique_lock<std::mutex> lock(g_mutex);
                    g_cv.wait(lock, [] { return !g_wait.empty(); });
                }
                Drain();
                std::this_thread::sleep_for(std::chrono::milliseconds(20));  // lines go out in blocks
            }
        }).detach();
    });
}

// the run number of prefix_NNN.log, 0 for another name
static int RunNumber(const fs::path& file, const std::string& prefix) {
    std::string name = file.filename().string();
    if (file.extension() != ".log" || name.size() <= prefix.size() + 1 || name.compare(0, prefix.size() + 1, prefix + "_"))
        return 0;
    return std::atoi(name.c_str() + prefix.size() + 1);
}

void Init(const std::string& dir, const std::string& prefix, bool append) {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (!kVerbose) {
        g_path = (fs::path(dir) / (prefix + ".log")).string();
        g_file = std::fopen(g_path.c_str(), append ? "a" : "w");
        return;
    }
    std::vector<std::pair<int, fs::path>> runs;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (int n = RunNumber(e.path(), prefix)) runs.emplace_back(n, e.path());
    std::sort(runs.begin(), runs.end());
    for (size_t i = 0; i + kKeep <= runs.size(); i++) fs::remove(runs[i].second, ec);
    char name[256];
    std::snprintf(name, sizeof(name), "%s_%03d.log", prefix.c_str(), runs.empty() ? 1 : runs.back().first + 1);
    g_path = (fs::path(dir) / name).string();
    g_file = std::fopen(g_path.c_str(), "w");
}

const std::string& Path() { return g_path; }
double Seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count(); }  // LOCAL (PON) agent/flicker: the log's clock (rimplay.cpp)

void Write(Level lv, const char* fmt, ...) {
    static const bool env_verbose = std::getenv("XBE_VERBOSE") != nullptr;  // LOCAL (ETM): info lines in release tests
    if (!kVerbose && lv < Level::Error && !(env_verbose && lv >= Level::Info)) return;
    char msg[4096];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
    static const char* names[] = {"debug", "info", "warn", "error", "info"};
    auto tid = std::hash<std::thread::id>()(std::this_thread::get_id()) & 0xFFFF;
    char line[4300];
    int n = kVerbose ? std::snprintf(line, sizeof(line), "[%9.3f] [%s] [t%04zx] %s\n", t, names[int(lv)], size_t(tid), msg)
                     : std::snprintf(line, sizeof(line), "[%9.3f] %s%s\n", t, lv == Level::Error ? "error: " : "", msg);
    n = std::min(n, int(sizeof(line)) - 1);
    StartWriter();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_wait.size() < (64u << 20)) g_wait.append(line, size_t(n));
    }
    if (lv == Level::Error) Drain();
    else g_cv.notify_one();
}

void Flush() { Drain(); }

}  // namespace logx

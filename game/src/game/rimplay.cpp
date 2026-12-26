// LOCAL (PON) agent/flicker, 2026-12-24: TEST ONLY, nothing happens unless one of these is set. Starts a level's own scripted
// sequence ("rim", names NIM_*) directly, so that cutscenes in the middle and at the end of a level can be checked.
//   PON_RIM_LIST=1            every sequence of the level in the log, once per level: section, index, length in ticks, name
//   PON_RIM_TOUR=1            with PON_RIM_LIST: goes on to the next level of the game as soon as one is listed, to the last one
//   PON_RIM_LOG=1 | all       sequence starts / stops and the cutscene mode going on / off, by game tick (1: NIM_* only)
//   PON_RIM_PLAY="a;b"        start these one after another (the name without the level's, or a part of it that fits one sequence only)
//   PON_RIM_JOBS=<file>       lines "level:section|name": the same through several levels, warping as needed; PON_RIM_FROM=<n> starts at line n
//                             (0 = first). With PON_WARP_FF > 1 the scenes run that much faster (no timing or picture verdicts then)
//   PON_RIM_AFTER=<s>         quiet time (no bars, no film, no cutscene mode) before each start, default 3
//   PON_RIM_BURST=1           pictures (PON_BURST=<most>, PON_BURST_SHOWN=2) from the start of each played scene to its end
//   PON_RIM_CSV=<file>        one row per game frame: log clock, tick, scene, its frame, cutscene mode, smoothing, time scale, camera
//   PON_RIM_MAX=<s>           give up waiting for the end of one after this long, default 180
// Engine: level = [[0x2EEC54]+0x13C]; global sequences count +0x54, array +0xB4; sections count +0x4C, array +0x9C, 0xF0 each, with
// their sequences: count +0x5C, array +0x98. A sequence is 0x7C bytes: name +0, script +0x44 (0 = not loaded), handle +0x68. A script:
// flags word +4, last frame word +6, current frame word +0xC. The script command RIMSTART (0x128735) clears the flags 0x10 (stop
// asked) and 0x04 (disabled) and calls 0x12BF73 (thiscall, manager [[0x2EEC54]+0x410], script), which puts it on the active list
// (manager +4: nodes {next, prev, script}). PON_RIM_PLAY does exactly that. 0x12BFAC (same arguments) takes one off the list.
// Holding: a WAIT command sets flag 0x02 (0x12BBA4: the key is run again every frame, the frame number stands), a command that sets 0x08
// lets it pass. Many end scenes hold on their first frames until the player has done something (the boss is beaten): a played scene that
// stands on a WAIT for 2.5 s gets the 0x08 from here ("rimplay: hold"), so nothing of the scene itself is left out.
#include "xdk/hle.h"
#include "kernel/memory.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "game/levelselect.h"
#include "gpu/backend.h"

namespace logx { double Seconds(); }  // log.cpp
namespace gpu { std::atomic<uint32_t> g_scene_faults[5]{}; }  // presents, not upscaled, composite dropped, motion scene changed, scene end changed

namespace {
constexpr uint32_t kGame = 0x2EEC54, kStart = 0x12BF73;
struct Rim { int section; uint32_t rec, script; std::string name; };
std::vector<Rim> g_rims;
std::unordered_map<uint32_t, std::string> g_by_script;

const char* Env(const char* n) { const char* v = std::getenv(n); return v && *v ? v : nullptr; }
bool Ptr(uint32_t p) { return (p >= 0x10000 && p < 0x08000000) || (p >= 0x80000000u && p < mem::PhysicalEnd()); }
double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
unsigned long long Tick() { return (unsigned long long)app::g_game_ticks.load(); }
const char* LogMode() { static const char* v = Env("PON_RIM_LOG"); return v; }
bool IsNim(const std::string& n) { return n.find("NIM_") != std::string::npos; }

std::string Name(uint32_t rec) {
    char b[0x41] = {};  // "level_name\\NIM_..." up to 0x3F characters, then the flags at +0x40
    std::memcpy(b, kernel::HostPtr(rec), 0x40);
    std::string s(b);
    for (char& c : s) if (c < 32 || c > 126) c = '?';
    return s;
}
int Length(uint32_t script) { return Ptr(script) ? int(int16_t(kernel::R16(script + 6))) : -1; }

void Add(int section, uint32_t count, uint32_t arr) {
    if (!Ptr(arr) || count > 4096) return;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t rec = arr + i * 0x7C, script = kernel::R32(rec + 0x44);
        g_rims.push_back({section, rec, script, Name(rec)});
        if (Ptr(script)) g_by_script[script] = g_rims.back().name;
    }
}
void Scan(uint32_t level) {
    g_rims.clear();
    g_by_script.clear();
    Add(-1, kernel::R32(level + 0x54), kernel::R32(level + 0xB4));
    const uint32_t n = kernel::R32(level + 0x4C), secs = kernel::R32(level + 0x9C);
    if (!Ptr(secs) || n > 256) return;
    for (uint32_t s = 0; s < n; s++) Add(int(s), kernel::R32(secs + s * 0xF0 + 0x5C), kernel::R32(secs + s * 0xF0 + 0x98));
}
std::string ScriptName(uint32_t script) {
    if (auto it = g_by_script.find(script); it != g_by_script.end()) return it->second;
    for (auto& r : g_rims)  // loaded or copied after the scan
        if (kernel::R32(r.rec + 0x44) == script) return g_by_script[script] = r.name;
    return {};
}
bool Active(uint32_t script) {
    const uint32_t mgr = kernel::R32(kernel::R32(kGame) + 0x410);
    if (!Ptr(mgr) || !Ptr(script)) return false;
    uint32_t node = kernel::R32(mgr + 4);
    for (int i = 0; i < 4096 && Ptr(node); i++, node = kernel::R32(node))
        if (kernel::R32(node + 8) == script) return true;
    return false;
}
bool g_ours = false;
uint32_t g_pass = 0;                // the played scene, while it stands: its WAITs and jumps back let it go on
std::atomic<bool> g_press{false};   // it stands: press A (a message box, a choice)

// The frames at which a script turns cutscene mode on / off (the command with the handler 0x126D0D, its argument 1 / 0): this, not
// the name, makes a sequence a cutscene. Script: key count word +0x16, keys +0x1C: {frame word, commands word, commands}; a command is
// 16 bytes: class word, number word, flags, arguments (+8, the value at +4). Handler: [[manager + 0x28 + class * 4] + 8][number].
std::string ModeFrames(uint32_t script, uint32_t mgr, int& on) {
    std::string o;
    on = 0;
    const uint32_t n = kernel::R16(script + 0x16), keys = kernel::R32(script + 0x1C);
    if (!Ptr(keys) || !Ptr(mgr)) return o;
    for (uint32_t k = 0; k < n; k++) {
        const uint32_t key = keys + k * 8, cmds = kernel::R32(key + 4), m = kernel::R16(key + 2);
        if (!Ptr(cmds) || m > 4096) continue;
        for (uint32_t c = 0; c < m; c++) {
            const uint32_t cmd = cmds + c * 16, cls = kernel::R16(cmd), num = kernel::R16(cmd + 2);
            if (cls >= 33) continue;
            const uint32_t tab = kernel::R32(mgr + 0x28 + cls * 4);
            if (!Ptr(tab) || num >= kernel::R32(tab + 4) || !Ptr(kernel::R32(tab + 8))) continue;
            if (kernel::R32(kernel::R32(tab + 8) + num * 4) != 0x126D0D) continue;
            const uint32_t args = kernel::R32(cmd + 8);
            const bool v = Ptr(args) && kernel::R32(args + 4) != 0;
            on += v;
            o += (v ? "+" : "-") + std::to_string(kernel::R16(key)) + " ";
        }
    }
    return o;
}

// How often each sequence's handle (+0x68; the script command RIMSTART names its target by it) stands in guest memory outside the
// sequence's own record. 0 = no script command or trigger names it: the game may never start it (code can still do so by name).
std::unordered_map<uint32_t, int> HandleUses() {
    std::unordered_map<uint32_t, int> n;
    for (auto& r : g_rims) if (const uint32_t h = kernel::R32(r.rec + 0x68); h > 0xFFFF) n[h] = 0;
    const uint8_t* const from = static_cast<const uint8_t*>(static_cast<const void*>(kernel::HostPtr(0x80010000u)));
    const uint8_t* const to = from + 0x07FF0000;
    MEMORY_BASIC_INFORMATION mi;
    for (const uint8_t* p = from; p < to && VirtualQuery(p, &mi, sizeof mi);) {
        const uint8_t* end = static_cast<const uint8_t*>(mi.BaseAddress) + mi.RegionSize;
        if (end > to) end = to;
        if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            for (; p + 4 <= end; p += 4) {
                uint32_t v;
                std::memcpy(&v, p, 4);
                if (v > 0xFFFF) if (auto it = n.find(v); it != n.end()) it->second++;
            }
        p = end;
    }
    for (auto& r : g_rims) if (auto it = n.find(kernel::R32(r.rec + 0x68)); it != n.end()) it->second--;  // the record itself
    return n;
}

float RF(uint32_t a) { float f; const uint32_t v = kernel::R32(a); std::memcpy(&f, &v, 4); return f; }
// the camera as objsmooth.cpp reads it: view [0x2EEC5C]: matrix +0x238, eye +0x27C, fov +0x298
void Row(FILE* f, uint32_t cur, const std::string& name, bool mode) {
    const uint32_t v = kernel::R32(0x2EEC5C);
    if (!Ptr(v)) return;
    float m[11], e[3];
    for (int i = 0; i < 11; i++) m[i] = RF(v + 0x238 + i * 4);
    for (int i = 0; i < 3; i++) e[i] = RF(v + 0x27C + i * 4);
    float q[4];
    const float t = m[0] + m[5] + m[10];
    if (t > 0) { const float s = std::sqrt(t + 1) * 2; q[0] = (m[6] - m[9]) / s, q[1] = (m[8] - m[2]) / s, q[2] = (m[1] - m[4]) / s, q[3] = s / 4; }
    else if (m[0] > m[5] && m[0] > m[10]) { const float s = std::sqrt(std::fmax(1e-9f, 1 + m[0] - m[5] - m[10])) * 2; q[0] = s / 4, q[1] = (m[1] + m[4]) / s, q[2] = (m[8] + m[2]) / s, q[3] = (m[6] - m[9]) / s; }
    else if (m[5] > m[10]) { const float s = std::sqrt(std::fmax(1e-9f, 1 + m[5] - m[0] - m[10])) * 2; q[0] = (m[1] + m[4]) / s, q[1] = s / 4, q[2] = (m[6] + m[9]) / s, q[3] = (m[8] - m[2]) / s; }
    else { const float s = std::sqrt(std::fmax(1e-9f, 1 + m[10] - m[0] - m[5])) * 2; q[0] = (m[8] + m[2]) / s, q[1] = (m[6] + m[9]) / s, q[2] = s / 4, q[3] = (m[1] - m[4]) / s; }
    std::fprintf(f, "%.4f,%llu,%s,%d,%d,%d,%d,%.3f,%.2f,%.2f,%.2f,%.5f,%.5f,%.5f,%.5f,%.3f\n", logx::Seconds(), Tick(), name.c_str(),
                 cur ? int(int16_t(kernel::R16(cur + 0xC))) : -1, cur ? Length(cur) : -1, int(mode), int(app::SmoothSetting() || app::EngineSmoothMode() > 0),
                 RF(0x2EECC4), e[0], e[1], e[2], q[0], q[1], q[2], q[3], RF(v + 0x298));
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_0012BF73);
void PonMusicScript(uint32_t script);  // LOCAL (PON) agent/music: music.cpp
X86_FUNC(sub_0012BF73) {
    const uint32_t started = kernel::R32(ctx.esp + 4);  // LOCAL (PON) agent/music
    const uint32_t script = LogMode() ? kernel::R32(ctx.esp + 4) : 0;
    const bool was = script && Active(script);
    __imp__sub_0012BF73(ctx, base);
    if (Active(started)) PonMusicScript(started);  // LOCAL (PON) agent/music
    if (!script || was || !Active(script)) return;
    const std::string n = ScriptName(script);
    if (IsNim(n) || (LogMode() && !std::strcmp(LogMode(), "all")))
        LOGR("rim: start %s tick %llu length %d by %s", n.empty() ? "?" : n.c_str(), Tick(), Length(script), g_ours ? "test" : "game");
}

X86_EXTERN_FUNC(__imp__sub_0012BFAC);
X86_FUNC(sub_0012BFAC) {
    const uint32_t script = LogMode() ? kernel::R32(ctx.esp + 4) : 0;
    const bool was = script && Active(script);
    const int frame = was ? int(int16_t(kernel::R16(script + 0xC))) : 0;
    __imp__sub_0012BFAC(ctx, base);
    if (!was) return;
    const std::string n = ScriptName(script);
    if (IsNim(n) || !std::strcmp(LogMode(), "all")) LOGR("rim: stop %s tick %llu frame %d", n.empty() ? "?" : n.c_str(), Tick(), frame);
}

// List remove (thiscall list, node; ret 4). A scene started out of its turn can move Neo so that the level unloads a part that was never
// loaded (0x14D201 passes the null of a failed search): the game would read address 4. Test runs only: said and skipped.
X86_EXTERN_FUNC(__imp__sub_0012BEE9);
X86_FUNC(sub_0012BEE9) {
    if (LogMode() && kernel::R32(ctx.esp + 4) == 0) {
        LOG_FIRST(20, "rim: list %08X: removes a part that is not in it (a scene out of its turn)", ctx.ecx);
        ctx.esp += 8;
        return;
    }
    __imp__sub_0012BEE9(ctx, base);
}

// Script command: jump to another frame (cdecl; 0x30F77C = the script that runs, the target word at arguments +4). A scene that waits by
// jumping back to its first frames until the player has done something goes on instead, when it is played by the test.
X86_EXTERN_FUNC(__imp__sub_001247CE);
X86_FUNC(sub_001247CE) {
    if (g_pass && kernel::R32(0x30F77C) == g_pass) {
        const uint32_t args = kernel::R32(kernel::R32(ctx.esp + 12) + 8);
        const int to = Ptr(args) ? int(int16_t(kernel::R16(args + 4))) : 0, at = int(int16_t(kernel::R16(g_pass + 0xC)));
        if (to <= at) {
            LOG_FIRST(200, "rimplay: jump back from frame %d to %d left out", at, to);
            ctx.eax = 1;
            ctx.esp += 4;
            return;
        }
    }
    __imp__sub_001247CE(ctx, base);
}
bool PonRimPressA() { return g_press.load() && uint64_t(Now() * 1000) % 700 < 120; }  // levelselect_ui.cpp, the fake pad

// the running scripts that turn cutscene mode on; stop = ask them to stop, as the script command RIMSTOP does (flag 0x10)
int ModeScripts(uint32_t mgr, bool stop) {
    int n = 0;
    uint32_t node = Ptr(mgr) ? kernel::R32(mgr + 4) : 0;
    for (int i = 0; i < 4096 && Ptr(node); i++, node = kernel::R32(node)) {
        const uint32_t script = kernel::R32(node + 8);
        int on = 0;
        if (!Ptr(script)) continue;
        ModeFrames(script, mgr, on);
        if (!on) continue;
        // many stand on their first frames for the whole level until their moment comes: only one whose frame moved lately is running
        static std::unordered_map<uint32_t, std::pair<int, double>> seen;
        const int fr = int(int16_t(kernel::R16(script + 0xC)));
        auto& [was, at] = seen.try_emplace(script, fr, 0.0).first->second;
        if (was != fr) was = fr, at = Now();
        if (Now() - at > 3) continue;
        n++;
        if (stop) {
            LOGR("rimjobs: stops %s at frame %d", ScriptName(script).c_str(), int(int16_t(kernel::R16(script + 0xC))));
            kernel::W32(script + 4, kernel::R32(script + 4) | 0x10u);
        }
    }
    return n;
}
struct Job { int l, s; std::string name; };
std::vector<Job> LoadJobs(const char* file) {
    std::vector<Job> v;
    FILE* f = file ? std::fopen(file, "r") : nullptr;
    if (!f) return v;
    char b[256];
    while (std::fgets(b, sizeof b, f)) {
        Job j{};
        int at = 0;
        if (b[0] == '#' || std::sscanf(b, "%d:%d|%n", &j.l, &j.s, &at) != 2 || !at) continue;
        j.name = b + at;
        while (!j.name.empty() && (j.name.back() == '\n' || j.name.back() == '\r')) j.name.pop_back();
        v.push_back(j);
    }
    std::fclose(f);
    return v;
}
uint32_t g_f0[5];
bool g_mode_seen = false;
std::string Faults() {
    char b[160];
    uint32_t d[5];
    for (int i = 0; i < 5; i++) d[i] = gpu::g_scene_faults[i].load() - g_f0[i];
    std::snprintf(b, sizeof b, " | mode %d presents %u notupscaled %u dropped %u mvpick %u sceneend %u", int(g_mode_seen), d[0], d[1], d[2], d[3], d[4]);
    return b;
}
// every frame end on the game thread (hooks.cpp, after PonLevelSelectTick)
void PonRimPlayTick(X86Context& ctx) {
    static const char* list = Env("PON_RIM_LIST");
    static const char* play = Env("PON_RIM_PLAY");
    static FILE* csv = [] { const char* p = Env("PON_RIM_CSV"); FILE* f = p ? std::fopen(p, "w") : nullptr; if (f) std::fputs("s,tick,rim,frame,len,mode,smooth,scale,ex,ey,ez,qx,qy,qz,qw,fov\n", f); return f; }();
    static const bool burst = Env("PON_RIM_BURST") != nullptr;
    static const std::vector<Job> jobs = LoadJobs(Env("PON_RIM_JOBS"));
    static size_t job = Env("PON_RIM_FROM") ? size_t(std::atoi(Env("PON_RIM_FROM"))) : 0;
    static double warped = -1;  // when a warp was asked for; < 0 none under way
    static int reloads = 0, tries = 0;  // loads of the job's level: it never got quiet / it never came up
    static const bool fast = Env("PON_WARP_FF") && std::atof(Env("PON_WARP_FF")) > 1;
    static const bool any = list || play || LogMode() || csv || !jobs.empty();
    if (!any) return;
    static const double after = Env("PON_RIM_AFTER") ? std::atof(Env("PON_RIM_AFTER")) : 3.0;
    static const double longest = Env("PON_RIM_MAX") ? std::atof(Env("PON_RIM_MAX")) : 180.0;
    static uint32_t last_level = 0;
    static int last_l = -2, last_s = -2;
    static double since = 0, quiet = 0, started = 0, quiet_from = 0;
    static bool nim = false;
    static std::vector<std::string> todo;
    static size_t next = 0;
    static uint32_t cur = 0;
    static int top = 0, last_frame = 0;       // of the played scene: the furthest frame, the last one seen
    static double released = 0;               // a hold passed
    static int holds = 0;
    static double moved = 0;                  // when it last went on
    static bool first = true, solo = false;   // no scene played yet since the level came up; that was so when the current one started
    static bool closing = false;
    const auto restart = [&](size_t at) {  // the level is stuck (mission failed, a choice): the runner goes on in a new process
        LOGR("rimjobs: restart at %zu", at);
        closing = true;
        PostMessageW(static_cast<HWND>(app::Window()), WM_CLOSE, 0, 0);
    };
    if (closing) return;
    static bool been = false;  // a level has run
    static std::string cur_name;
    static bool init = false;
    const double now = Now();
    if (!init) {
        init = true;
        for (const char* p = play; p && *p;) {
            const char* e = std::strchr(p, ';');
            std::string s = e ? std::string(p, e) : std::string(p);
            if (!s.empty()) todo.push_back(s);
            p = e ? e + 1 : nullptr;
        }
    }
    const uint32_t gs = kernel::R32(kGame);
    if (!Ptr(gs)) return;
    const uint32_t level = kernel::R32(gs + 0x13C), pl = kernel::R32(gs + 0x144);
    const int l = int(kernel::R32(gs + 0x120)), s = int(kernel::R32(gs + 0x124));
    if (fast && !jobs.empty() && l > 0 && l != 19) pon_ls::SkipCutscene();  // keeps the fast forward past its 2 minutes
    if (level != last_level || l != last_l || s != last_s) {
        if (cur) LOGR("rimplay: END %s tick %llu: the level changed after %.2f s%s", cur_name.c_str(), Tick(), now - started, Faults().c_str());
        if (Ptr(level)) warped = -1;
        g_pass = 0, g_press = false;
        cur = 0;
        first = true;
        last_level = level; last_l = l; last_s = s;
        since = quiet = now;
        g_rims.clear();
        g_by_script.clear();
        return;
    }
    if (!Ptr(level) || !Ptr(pl) || l <= 0 || l == 19) {  // no level, or the menus
        if (been && job < jobs.size() && now - since > 25) {  // a scene led out of the game, or the load hangs
            LOGR("rimjobs: no level for 25 s (%d:%d): job %zu loads %d:%d", l, s, job, jobs[job].l, jobs[job].s);
            pon_ls::Request(jobs[job].l, jobs[job].s);
            warped = since = now;
        }
        return;
    }
    been = true;
    if (g_rims.empty()) {
        if (now - since < 0.5) return;  // the loader fills the tables first
        Scan(level);
        since = quiet = quiet_from = now;  // the level's own opening starts about now: not before it
        if (g_rims.empty()) return;
        int loaded = 0, nims = 0;
        for (auto& r : g_rims) { loaded += Ptr(r.script); nims += IsNim(r.name); }
        LOGR("rimlist: level %d:%d has %zu sequences, %d with a script, %d NIM", l, s, g_rims.size(), loaded, nims);
        if (list) {
            const auto uses = HandleUses();
            for (auto& r : g_rims) {
                int on = 0;
                const std::string f = Ptr(r.script) ? ModeFrames(r.script, kernel::R32(gs + 0x410), on) : "";
                if (IsNim(r.name) || !f.empty() || !std::strcmp(list, "all"))
                    LOGR("rimlist: %d:%d|%d|%d|%04X|%s|%d|%s", l, s, r.section, Length(r.script), Ptr(r.script) ? kernel::R16(r.script + 4) : 0, r.name.c_str(), on, f.c_str());
                if (on) {
                    const uint32_t h = kernel::R32(r.rec + 0x68);
                    const auto it = uses.find(h);
                    LOGR("rimuse: %d:%d|%s|%08X|%d", l, s, r.name.c_str(), h, it == uses.end() ? -1 : it->second);
                }
            }
        }
        static const bool tour = Env("PON_RIM_TOUR") != nullptr;
        if (list && tour) {
            bool found = false;
            for (const auto& e : pon_ls::Levels()) {
                if (!e.present || e.level <= 0 || e.level == 19 || e.level < l || (e.level == l && e.section <= s)) continue;
                LOGR("rimtour: next %d:%d %s", e.level, e.section, e.id.c_str());
                pon_ls::Request(e.level, e.section);
                found = true;
                break;
            }
            if (!found) LOGR("rimtour: done");
            return;
        }
    }
    const bool mode = (kernel::R32(gs) & 0x10) != 0;  // the script command that hands the picture to a cutscene sets this
    if (mode != nim) {
        nim = mode;
        if (LogMode()) LOGR("rim: cutscene mode %s tick %llu", nim ? "on" : "off", Tick());
    }
    if (csv && (mode || cur)) Row(csv, cur, cur_name, mode);
    if (mode || app::CutsceneFreshMs() < 250) quiet = now;
    if (cur) {
        g_mode_seen |= mode;
        const bool on = Active(cur);
        const int fr = int(int16_t(kernel::R16(cur + 0xC)));
        if (on && fr != last_frame && fr > top) {  // the number of its last run stands there until it moves
            last_frame = top = fr, moved = now;
        }
        static uint32_t pictured = 0;
        if (on && !jobs.empty() && now - moved > 6 && pictured != uint32_t(job)) pictured = uint32_t(job), gpu::g_capture = true;  // what stands there
        g_pass = on && now - moved > 2.5 ? cur : 0;
        g_press = on && now - moved > 4;
        if (g_pass && now - released > 1) {  // (flag 0x02 is gone again by the frame's end: 0x12B950)
            kernel::W32(cur + 4, kernel::R32(cur + 4) | 8u);
            released = now;
            if (holds++ < 6) LOGR("rimplay: hold %s passed at frame %d", cur_name.c_str(), fr);
        }
        const bool stuck = on && !jobs.empty() && now - moved > 15;
        if (on && now - started < longest && !stuck) return;
        static uint32_t ended = 0;
        static double ended_at = 0;
        if (!on && ended != cur) ended = cur, ended_at = now;
        // it handed over to another sequence: the scene still runs; but many leave cutscene mode on with nothing running any more
        const bool left = !on && now - quiet < 0.5;
        if (left && now - started < longest && (now - ended_at < 4 || ModeScripts(kernel::R32(gs + 0x410), false) > 0)) return;
        ended = 0;
        LOGR("rimplay: END %s tick %llu after %.2f s reached %d of %d holds %d%s%s", cur_name.c_str(), Tick(), now - started, top, Length(cur), holds, stuck ? " (stands still)" : on ? " (still active: gave up)" : left ? " (left cutscene mode on)" : "", Faults().c_str());
        if (on && !jobs.empty()) kernel::W32(cur + 4, kernel::R32(cur + 4) | 0x10u);  // the next scene must not wait for it
        g_pass = 0, g_press = false;
        cur = 0;
        since = now;
        cur_name.clear();
        if (burst) gpu::g_burst = 0;
        if (csv) std::fflush(csv);
        quiet = now;
        if (stuck) restart(solo ? job : job - 1);  // once more on a fresh level, unless this was one
        return;
    }
    std::string want;
    if (!jobs.empty()) {
        static bool said = false;
        if (job >= jobs.size()) { if (!said) said = true, LOGR("rimjobs: done"); return; }
        const Job& j = jobs[job];
        if (warped >= 0 && now - warped < 20) return;
        const bool here = j.l == l && j.s == s;
        if (here) {  // the game runs this very scene now (a level's own opening): that is the start, watched from here
            const Rim* own = nullptr;
            for (auto& r : g_rims) if (r.name == j.name || r.name.substr(r.name.rfind('\\') + 1) == j.name) own = &r;
            if (const uint32_t script = own ? kernel::R32(own->rec + 0x44) : 0; Ptr(script) && mode && Active(script) && !(kernel::R32(script + 4) & 0x12)) {
                LOGR("rimjobs: job %zu of %zu (started by the game)", job, jobs.size());
                job++, reloads = tries = 0;
                for (int i = 0; i < 5; i++) g_f0[i] = gpu::g_scene_faults[i].load();
                g_mode_seen = mode;
                holds = 0, cur = script, cur_name = own->name, started = moved = now, top = 0, last_frame = int(int16_t(kernel::R16(script + 0xC))), solo = first, first = false;
                if (burst) gpu::g_capture = true;
                LOGR("rimplay: START %s tick %llu length %d section %d", cur_name.c_str(), Tick(), Length(script), own->section);
                return;
            }
        }
        bool calm = now - quiet >= after;
        // the level's own scenes can wait for the player for ever (3:0's choice), and many scripts leave cutscene mode on
        static double free_since = 0, forced = 0;
        const bool busy = here && !calm && ModeScripts(kernel::R32(gs + 0x410), false) > 0;
        if (busy || !here || free_since < quiet_from) free_since = now;
        if (here && !calm && now - free_since > after) calm = true;
        if (busy && now - since > 25 && now - forced > 10) forced = now, ModeScripts(kernel::R32(gs + 0x410), true);
        // another level, or this one never gets quiet (a scene that leaves cutscene mode on): load the job's level (again)
        if (!here || (!calm && now - since > (reloads ? 60 : 40))) {
            if (here && reloads++ >= 1) { LOGR("rimplay: FAIL %s: level %d:%d never quiet", j.name.c_str(), l, s); job++, reloads = 0; }
            if (!here && tries++ >= 1) {
                static const size_t from = Env("PON_RIM_FROM") ? size_t(std::atoi(Env("PON_RIM_FROM"))) : 0;
                if (job == from) LOGR("rimplay: FAIL %s: level %d:%d does not load", j.name.c_str(), j.l, j.s);
                restart(job == from ? job + 1 : job);
                return;
            }
            if (job >= jobs.size()) return;
            LOGR("rimjobs: job %zu loads %d:%d", job, jobs[job].l, jobs[job].s);
            pon_ls::Request(jobs[job].l, jobs[job].s);
            warped = since = now;
            return;
        }
        if (!calm) return;
        want = j.name;
        LOGR("rimjobs: job %zu of %zu%s", job, jobs.size(), forced > since ? " (forced: the scene before was stopped)" : mode ? " (cutscene mode was left on)" : "");
        job++, reloads = tries = 0;
        since = now;
    } else {
        static const uint32_t at_frame = Env("PON_RIM_AT") ? uint32_t(std::atoi(Env("PON_RIM_AT"))) : 0;  // LOCAL (PON) agent/skip: deterministic runs: start at this game frame
        if (next >= todo.size() || (at_frame ? uint32_t(app::g_net_frame.load()) < at_frame : now - quiet < after)) return;
        want = todo[next++];
    }
    const Rim* hit = nullptr;
    int fits = 0;
    for (auto& r : g_rims)  // the whole name, with or without the level's in front (many names are part of another one)
        if (r.name == want || r.name.substr(r.name.rfind('\\') + 1) == want) { hit = &r; fits++; }
    if (!hit) for (auto& r : g_rims) if (r.name.find(want) != std::string::npos) { hit = &r; fits++; }
    if (fits != 1) { LOGR("rimplay: FAIL %s: %d sequences fit in level %d:%d", want.c_str(), fits, l, s); return; }
    const uint32_t script = kernel::R32(hit->rec + 0x44), mgr = kernel::R32(gs + 0x410);
    if (!Ptr(script) || !Ptr(mgr)) { LOGR("rimplay: FAIL %s: no script loaded", hit->name.c_str()); return; }
    const bool waiting = Active(script);  // the level started it and it holds until its moment comes: let it pass
    kernel::W32(script + 4, kernel::R32(script + 4) & ~0x14u);
    if (!waiting) {  // from the start, as the script's own loop does (0x12C039): a script played before keeps its last frame
        kernel::W32(script + 8, 0);
        kernel::W32(script + 0xC, 0xFFFF0000u);
        kernel::W16(script + 0x10, 0);
        kernel::W32(script + 0x20, 0);
    }
    const uint32_t eax = ctx.eax, ecx = ctx.ecx, edx = ctx.edx, esp = ctx.esp;
    ctx.ecx = mgr;
    g_ours = true;
    if (!waiting) kernel::CallGuest(ctx, kStart, {script});
    g_ours = false;
    ctx.eax = eax; ctx.ecx = ecx; ctx.edx = edx; ctx.esp = esp;
    if (!Active(script)) { LOGR("rimplay: FAIL %s: the engine did not take it", hit->name.c_str()); return; }
    for (int i = 0; i < 5; i++) g_f0[i] = gpu::g_scene_faults[i].load();
    g_mode_seen = false;
    cur = script;
    cur_name = hit->name;
    started = moved = now, holds = 0;
    top = 0, last_frame = int(int16_t(kernel::R16(script + 0xC)));
    solo = first, first = false;
    if (burst) gpu::g_capture = true;
    LOGR("rimplay: START %s tick %llu length %d section %d", cur_name.c_str(), Tick(), Length(script), hit->section);
}

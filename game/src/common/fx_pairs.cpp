// LOCAL (PON): PON_FX_PAIRS, the before/after capture script for the remaster effects (developer tests only; nothing runs
// unless the variable is set). research\fx_change_plan.md section B, driver scripts\fx_pairs.ps1.
//
//   PON_FX_PAIRS="level=8:0;after=15;start=40;settle=900;shots=off,on,none,only_bloom,no_bloom,off.2;quit=1"
//
// It waits until `start` seconds after launch and the game is in level L:S (the --warp target; skipped when level is not
// given) for `after` seconds, then for any cutscene to end (app::CutsceneActive quiet for 3 s, at most 90 s more), then holds
// the game's logic (the same hold the settings overlay uses, src/game/hooks.cpp: the picture is still drawn every present,
// the camera and the animation stop). For each shot it sets the remaster switch and the effect mask (the same atomics as F6
// and the H menu: gpu::g_remaster, gpu::g_fx_allow), waits `settle` ms, asks the renderer for a capture (PON_BURST=1: the
// presented guest frame, HUD included, no overlays) and moves it to <XBE_CAPTURE_DIR>\fxpairs\<shot>.bmp. Then it puts the
// switch back, lets the game go and, with quit=1, closes the window (a normal close, the log is written).
//
// incut=1: the shots are taken inside an in-engine cutscene (the first one after `after`) instead of after it.
// Shot names: off (switch off = the original look), on (switch on, every effect as the settings have it), none (switch on,
// mask 0), only_<fx> (just that effect), no_<fx> (all but that effect); <fx>: aa grade sharpen bloom ao shafts beams haze
// blur dof. Anything after a '.' is a label only (off.2 = a second "off" for the frame-to-frame stability check).
// <key>@<value> sets one setting for the launcher's preview rows (put back at the end), with only its own effect running:
// dof@N (gpu::g_dof, only the depth of field), imax@0/1 (gpu::g_imax), shstr@N (light shafts and beams strength, only
// those two), aniso@N (texture filtering, no effects).
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "app/app.h"
#include "core/diag.h"
#include "core/log.h"
#include "game/levelselect.h"
#include "gpu/backend.h"

void PonShortcutsSet(bool open);  // shortcuts.cpp

namespace {

std::atomic<bool> g_freeze{false};

using Clock = std::chrono::steady_clock;

struct Fx {
    const char* name;
    uint32_t bit;
};
constexpr Fx kFx[] = {{"aa", gpu::kFxAa},         {"grade", gpu::kFxGrade},   {"sharpen", gpu::kFxSharpen},
                      {"bloom", gpu::kFxBloom},   {"ao", gpu::kFxAo},         {"shafts", gpu::kFxShafts},
                      {"beams", gpu::kFxBeams},   {"haze", gpu::kFxHaze},     {"blur", gpu::kFxBlur},
                      {"dof", gpu::kFxDof},       {"soft", gpu::kFxSoft}, {"weather", gpu::kFxWeather}};

// key@value shots: the settings they change, as they were before the first such shot
struct Saved {
    bool have = false;
    uint32_t dof = 0, shstr = 0, aniso = 0;
    bool imax = false;
    bool tex = true;
} g_saved;
int g_extra_ms = 0;  // LOCAL (PON): tex@ shots wait for the pack to be let go or loaded again

bool SetShot(const std::string& n, uint32_t& allow) {
    const size_t at = n.find('@');
    if (at == std::string::npos) return false;
    const std::string key = n.substr(0, at);
    const uint32_t v = uint32_t(std::strtoul(n.c_str() + at + 1, nullptr, 10));
    app::Settings& s = app::Get();
    if (!g_saved.have) g_saved = {true, gpu::g_dof, s.light_shafts_strength, s.aniso, gpu::g_imax, s.custom_textures};
    if (key == "dof") return gpu::g_dof = std::min(v, 3u), allow = gpu::kFxDof, true;
    if (key == "imax") return gpu::g_imax = v != 0, allow = 0, true;
    if (key == "shstr") return s.light_shafts_strength = std::min(v, 100u), allow = gpu::kFxShafts | gpu::kFxBeams, true;
    if (key == "aniso") return s.aniso = std::min(v, 16u), allow = 0, true;
    if (key == "tex") return s.custom_textures = v != 0, allow = gpu::kFxAll, g_extra_ms = 5000, true;  // LOCAL (PON): HD textures off/on, same frame
    // LOCAL (PON): launcher Game page pictures: stats@0/1/2 = the game's own statistics overlay, hud@0/1 = HUD hidden/shown
    if (key == "stats") return s.stats_overlay = std::min(v, 2u), true;
    if (key == "hmenu") return PonShortcutsSet(v != 0), true;
    if (key == "hud") return app::PvSetHide(v == 0), true;
    return false;
}

// the switch and mask a shot name asks for; false: unknown name
bool Config(const std::string& shot, bool& master, uint32_t& allow) {
    const std::string n = shot.substr(0, shot.find('.'));
    master = true;
    allow = gpu::kFxAll;
    if (n.find('@') != std::string::npos) return SetShot(n, allow);
    if (n == "off") return master = false, true;
    if (n == "on") return true;
    if (n == "none") return allow = 0, true;
    for (const Fx& f : kFx) {
        if (n == std::string("only_") + f.name) return allow = f.bit, true;
        if (n == std::string("no_") + f.name) return allow = gpu::kFxAll & ~f.bit, true;
    }
    return false;
}

std::string Field(const std::string& spec, const char* key) {
    const std::string k = std::string(key) + "=";
    size_t at = 0;
    while (at < spec.size()) {
        size_t end = spec.find(';', at);
        if (end == std::string::npos) end = spec.size();
        if (spec.compare(at, k.size(), k) == 0) return spec.substr(at + k.size(), end - at - k.size());
        at = end + 1;
    }
    return {};
}

std::set<std::filesystem::path> CaptureDirs(const std::filesystem::path& root) {
    std::set<std::filesystem::path> v;
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(root, ec); !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
        if (it->is_directory(ec)) v.insert(it->path());
    return v;
}

void Run(std::string spec) {
    const auto t0 = Clock::now();
    auto secs = [&] { return std::chrono::duration<double>(Clock::now() - t0).count(); };
    const double start = std::atof(Field(spec, "start").c_str());
    const std::string settle_s = Field(spec, "settle");
    const int settle = settle_s.empty() ? 900 : std::atoi(settle_s.c_str());
    const bool quit = Field(spec, "quit") == "1";
    std::vector<std::string> shots;
    {
        const std::string s = Field(spec, "shots");
        size_t at = 0;
        while (at < s.size()) {
            size_t end = s.find(',', at);
            if (end == std::string::npos) end = s.size();
            if (end > at) shots.push_back(s.substr(at, end - at));
            at = end + 1;
        }
    }
    const std::filesystem::path root = app::ExeDir() / diag::CaptureDir();
    const std::filesystem::path out = root / "fxpairs";
    std::error_code ec;
    std::filesystem::create_directories(out, ec);
    const bool shown = Field(spec, "shown") == "1";  // LOCAL (PON): save the back buffer as shown (shown.bmp: the overlays on it); PON_BB_SIZE gives a minimised window one
    if (diag::CaptureDir().empty() || (!shown && !std::getenv("PON_BURST"))) {
        LOGE("fxpairs: needs XBE_CAPTURE_DIR and PON_BURST=1; not running");
        return;
    }
    LOGR("fxpairs: %zu shots, start %.0f s, settle %d ms", shots.size(), start, settle);
    while (secs() < start) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    int want_l = -1, want_s = 0;
    if (const std::string lv = Field(spec, "level"); !lv.empty()) std::sscanf(lv.c_str(), "%d:%d", &want_l, &want_s);
    if (want_l >= 0) {
        const double after = Field(spec, "after").empty() ? 15.0 : std::atof(Field(spec, "after").c_str());
        double in_since = -1;
        for (;;) {
            int l, s;
            pon_ls::CurrentLevel(&l, &s);
            if (l == want_l && s == want_s) {
                if (in_since < 0) in_since = secs(), LOGR("fxpairs: in level %d:%d at %.1f s", l, s, in_since);
                if (secs() - in_since >= after) break;
            } else {
                in_since = -1;
            }
            if (secs() > start + 300) {
                LOGE("fxpairs: never reached level %d:%d; not capturing", want_l, want_s);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    const double limit = secs() + 90.0;
    if (Field(spec, "incut") == "1") {
        // incut=1: inside an in-engine cutscene instead (the game's own depth of field, the letterbox bars)
        while (secs() < limit && !app::CutsceneActive()) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        // LOCAL (PON): cutdelay=N seconds after the cutscene starts (default 1): the opening frames of a cut can be black
        const std::string cd = Field(spec, "cutdelay");
        std::this_thread::sleep_for(std::chrono::milliseconds(cd.empty() ? 1000 : int(std::atof(cd.c_str()) * 1000)));
    } else {
        // the scene, not a cutscene: quiet for 3 s (at most 90 s more)
        double quiet_since = secs();
        while (secs() < limit) {
            if (app::CutsceneActive()) quiet_since = secs();
            if (secs() - quiet_since >= 3.0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    const bool master_was = gpu::g_remaster.load();
    g_freeze = true;
    LOGR("fxpairs: logic held at %.1f s (cutscene %s)", secs(), app::CutsceneActive() ? "still on" : "off");
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    for (const std::string& shot : shots) {
        bool master;
        uint32_t allow;
        if (!Config(shot, master, allow)) {
            LOGW("fxpairs: unknown shot '%s'", shot.c_str());
            continue;
        }
        gpu::g_remaster = master;
        gpu::g_fx_allow = allow;
        std::this_thread::sleep_for(std::chrono::milliseconds(settle + g_extra_ms));
        g_extra_ms = 0;
        // capture folders are named by the second: start each in a second of its own
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count() % 1000;
        std::this_thread::sleep_for(std::chrono::milliseconds(1050 - ms));
        const auto before = CaptureDirs(root);
        gpu::g_capture = true;
        std::filesystem::path got;
        for (int i = 0; i < 100 && got.empty(); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            for (const auto& d : CaptureDirs(root)) {
                if (before.count(d) || d.filename() == "fxpairs") continue;
                const auto f = d / (shown ? "shown.bmp" : "000.bmp");
                if (std::filesystem::exists(f, ec) && std::filesystem::file_size(f, ec) > 54) got = f;
            }
        }
        if (got.empty()) {
            LOGW("fxpairs: shot %s: no capture came", shot.c_str());
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));  // written by the render thread: let it finish
        // LOCAL (PON) agent/flicker: PON_BURST=N > 1 keeps the N presents in a row as <shot>_NNN.bmp (the held scene's
        // consecutive pictures: any difference between them is flicker)
        if (const char* bv = std::getenv("PON_BURST"); bv && std::atoi(bv) > 1 && !shown) {
            const int n = std::atoi(bv);
            std::this_thread::sleep_for(std::chrono::milliseconds(60 * n));
            for (int i = 1; i < n; i++) {
                char nm[16];
                snprintf(nm, sizeof(nm), "%03d.bmp", i);
                char dn[16];
                snprintf(dn, sizeof(dn), "_%03d.bmp", i);
                std::filesystem::rename(got.parent_path() / nm, out / (shot + dn), ec);
            }
        }
        const auto dst = out / (shot + ".bmp");
        std::filesystem::remove(dst, ec);
        std::filesystem::rename(got, dst, ec);
        if (!ec) std::filesystem::remove_all(got.parent_path(), ec);
        LOGR("fxpairs: shot %s (remaster %s, mask %X) -> %s%s", shot.c_str(), master ? "on" : "off", allow,
             dst.filename().string().c_str(), ec ? " (move failed)" : "");
    }
    app::PvSetHide(false);
    gpu::g_fx_allow = gpu::kFxAll;
    gpu::g_remaster = master_was;
    if (g_saved.have) {  // the settings the key@value shots changed, as they were
        gpu::g_dof = g_saved.dof;
        gpu::g_imax = g_saved.imax;
        app::Get().light_shafts_strength = g_saved.shstr;
        app::Get().aniso = g_saved.aniso;
        app::Get().custom_textures = g_saved.tex;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    g_freeze = false;
    LOGR("fxpairs: done at %.1f s", secs());
    if (quit) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (HWND w = static_cast<HWND>(app::Window())) PostMessageW(w, WM_CLOSE, 0, 0);
    }
}

}  // namespace

// src/game/hooks.cpp: the game's logic is held while the shots are taken
bool PonFxPairsFreeze() { return g_freeze.load(std::memory_order_relaxed); }

void PonFxPairsInit() {
    const char* v = std::getenv("PON_FX_PAIRS");
    if (!v || !*v) return;
    std::thread(Run, std::string(v)).detach();
}

// Path of Neo Remastered: the shortcut menu (H), ported from Enter the Matrix Remastered's shortcuts.cpp.
//
// H opens a small panel in the screen's top right corner. The game keeps running (no pause, unlike the F10 settings
// overlay) and the pad still plays it; only the keyboard belongs to the menu while it is open (keyboard.cpp asks
// ShortcutsOpen and gives the game no keys): Up/Down pick a row, Left/Right or Enter/Space change it, the digit keys 1-9
// change that row at once, H or Esc closes. Every change is saved at once (app::Save) and shows a toast.
//
// Only settings that the renderer and the game read each frame are here, so nothing is rebuilt: no render target is
// made again, nothing is resized, no texture is loaded again. Display mode, resolution, render scale and HD textures are
// left to the launcher (F1) on purpose. LOCAL (PON) agent/int: frame generation (DLSS-G / FSR), the upscaler (DLSS / DLAA /
// FSR) and Reflex are here too and switch live: the renderer remakes the swap chain or rescales its targets itself at the
// next frame boundary (d3d12.cpp DlssSwapCheck / ApplySettings), one short hitch.
//
// Lives in src/common (the host executable, beside features.cpp), not src/game, which is built into the game's image.
// Self-test: PON_HMENU_SCRIPT="70:h,72:down:3,74:right" posts those keys to the window at those seconds after start
// (name[:count]: h esc up down left right enter space 1..9 f4 f6).
//
// LOCAL (PON): F6 = the remaster master switch (gpu::g_remaster): every remaster effect off at once (the original Xbox look)
// or back as set. Session only: the launcher's "Remaster effects" row (remaster_effects in settings.toml) is the start state.
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <imgui.h>

#include "app/app.h"
#include "app/coop_settings.h"  // LOCAL (PON) agent/netroom: the online session row, locked gameplay rows (as the launcher)
#include "app/launcher_api.h"
#include "common/features.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "app/gpu_caps.h"     // LOCAL (PON) agent/int
#include "gpu/streamline.h"  // LOCAL (PON) agent/int: what DLSS can do on this card, live

extern uint32_t etm_pad_paddles;  // sdk/runtime/core/input.cpp: 0 off, 1 face buttons on the Edge back buttons
extern bool pon_responsive_movement;  // src/game/movement.cpp
extern uint32_t pon_pad_layout;        // src/game/movement.cpp: 0 Original, 1 Modern
extern uint32_t pon_button_prompts;    // LOCAL (PON): sdk/runtime/gpu/pad_glyphs.cpp: 0 Auto, 1 Xbox, 2 PlayStation, 3 Nintendo
extern uint32_t pon_turn_speed;        // LOCAL (PON): src/game/movement.cpp: 0 Normal, 1 Fast, 2 Very fast

bool pon_shortcut_menu = true;  // settings key shortcut_menu: H opens the menu
bool pon_remaster_effects = true;  // LOCAL (PON): settings key remaster_effects: the remaster switch's state at start (F6)

namespace {

using Clock = std::chrono::steady_clock;
std::atomic<bool> g_open{false};
std::mutex g_mu;  // the rows, the selection and the toast (window thread writes, render thread draws)
std::string g_toast;
Clock::time_point g_toast_at;
int g_row = 0;

void Toast(const std::string& s) {
    g_toast = s;
    g_toast_at = Clock::now();
}
// LOCAL (PON) agent/int: the host's notes (F3 frame generation) through the same toast
struct ToastHook {
    ToastHook() {
        app::g_toast = [](const char* t) {
            std::lock_guard l(g_mu);
            Toast(t);
        };
    }
} g_toast_hook;

struct Row {
    const char* label;
    std::function<std::string()> show;
    std::function<void(int)> step;  // -1 or +1
    bool d3d12 = false;             // a post effect: Direct3D 12 only
    bool gameplay = false;          // LOCAL (PON) agent/netroom: changes what the game does: locked in an online session
    bool info = false;              // LOCAL (PON) agent/netroom: read only (the online session row)
};

// LOCAL (PON) agent/netroom: an online co-op session runs (the launcher's Host / Join started this game): both games must
// keep the same gameplay settings, as the launcher's room checked them (coop::GameplayValues)
bool OnlineLocked() { return app::coop::Armed(); }
std::string OnlineLine() {
    const std::string& code = app::coop::ArmedRoomCode();
    return (code.empty() ? std::string("Player 2") : "Host, room " + code) + " \xC2\xB7 " + app::coop::Status();
}

// v cycles through the list (an unknown value starts at the first)
void Cycle(uint32_t& v, std::initializer_list<uint32_t> list, int dir) {
    std::vector<uint32_t> l(list);
    const int n = int(l.size());
    int at = -1;
    for (int i = 0; i < n; i++)
        if (l[i] == v) at = i;
    v = l[at < 0 ? 0 : (at + n + dir) % n];
}
std::string OnOff(bool v) { return v ? "ON" : "OFF"; }

// LOCAL (PON) agent/int: frame generation / upscaler choices this card has (Streamline's answer once the renderer started,
// else the launcher's gpu_caps.txt / name guess)
bool HaveDlss() { return gpu::nvsl::Active() ? gpu::nvsl::Supported().dlss : app::Caps().dlss; }
bool HaveDlssG() { return gpu::nvsl::Active() ? gpu::nvsl::Supported().dlssg : app::Caps().dlssg; }
std::vector<uint32_t> FgChoices() {  // 0 off, 2..6 DLSS 2x..6x, 7 DLSS dynamic, 8 FSR
    std::vector<uint32_t> v{0};
    if (HaveDlssG()) {
        uint32_t mx = gpu::nvsl::Supported().fg_max ? gpu::nvsl::Supported().fg_max : app::Caps().fg_max;
        const uint32_t top = std::min(std::max(mx, 1u) + 1, 6u);
        for (uint32_t m = 2; m <= top; m++) v.push_back(m);
        if (gpu::nvsl::Supported().fg_dynamic || app::Caps().fg_dynamic) v.push_back(7);
    }
    v.push_back(8);
    return v;
}
std::string FgName(uint32_t k) {
    if (k == 0) return "OFF";
    if (k == 7) return "DLSS Dynamic";
    if (k == 8) return "AMD FSR";
    return "DLSS " + std::to_string(k) + "x";
}
uint32_t FgNow() { return app::Get().frame_generation ? app::Get().fg_kind : 0u; }
std::vector<uint32_t> UpChoices() {  // app.h Settings::upscaler
    std::vector<uint32_t> v{0};
    if (HaveDlss()) for (uint32_t i = 1; i <= 5; i++) v.push_back(i);
    for (uint32_t i = 6; i <= 9; i++) v.push_back(i);
    return v;
}
std::string UpName(uint32_t u) {
    static const char* const n[] = {"OFF", "DLAA", "DLSS Quality", "DLSS Balanced", "DLSS Performance", "DLSS Ultra Perf.",
                                    "FSR Native AA", "FSR Quality", "FSR Balanced", "FSR Performance"};
    return n[std::min(u, 9u)];
}
uint32_t Next(const std::vector<uint32_t>& l, uint32_t v, int dir) {
    const int n = int(l.size());
    int at = -1;
    for (int i = 0; i < n; i++)
        if (l[i] == v) at = i;
    return l[at < 0 ? 0 : (at + n + dir) % n];
}
std::string Pct(uint32_t v) { return v ? std::to_string(v) + "%" : std::string("OFF"); }

std::vector<Row>& Rows() {
    static std::vector<Row> r = [] {
        auto& s = app::Get();
        std::vector<Row> v;
        // LOCAL (PON) agent/netroom: first, while an online session runs: who you are and the connection (the launcher's Connection row)
        if (OnlineLocked()) v.push_back({"Online co-op", [] { return OnlineLine(); }, [](int) {}, false, false, true});
        if (OnlineLocked()) v.push_back({"Connection statistics", [] { return OnOff(app::coop::Get().stats); },  // LOCAL (PON) overlay
                                         [](int) { app::coop::Get().stats = !app::coop::Get().stats; }});
        // LOCAL (PON): the remaster master switch, the same as F6 (this session; the launcher row sets the start state)
        v.push_back({"Remaster effects", [] { return std::string(gpu::g_remaster ? "ON" : "OFF (original)"); },
                     [](int) { gpu::g_remaster = !gpu::g_remaster; }, true});
        v.push_back({"IMAX mode", [] { return OnOff(gpu::g_imax); }, [](int) { gpu::g_imax = !gpu::g_imax; }});
        // GameFps (app/main.cpp) holds 30 for fps_cap 30, else 60; the same switch the cutscene hold makes each time
        // LOCAL (PON) agent/int: the frame rate cap, as in the launcher: 30 or 60 (the user's call: a cap above 60 only slowed
        // the game). The game's logic runs 30 ticks a second either way. With frame generation on the game makes 30 frames of
        // its own and generation multiplies what is shown.
        v.push_back({"Frame rate cap", [&s] { return std::to_string(s.fps_cap); },
                     [&s](int d) {
                         const std::initializer_list<uint32_t> caps = {30, 60};
                         if (std::find(caps.begin(), caps.end(), s.fps_cap) == caps.end()) s.fps_cap = 60;
                         else Cycle(s.fps_cap, caps, d);
                     }});
        // LOCAL (PON) agent/int: V-sync, live (the renderer reads it every present). Frame generation needs it OFF: while DLSS-G
        // is on and the driver cannot hold V-sync under it (d3d12.cpp Present), the picture runs without it whatever this says
        v.push_back({"V-sync", [&s] {
                         const bool fgOverride = gpu::nvsl::FgMultiplier() && !gpu::nvsl::FgVsyncOk();
                         return std::string(s.vsync ? "ON" : "OFF") + (s.vsync && fgOverride ? " (off while DLSS frame gen runs)" : "");
                     },
                     [&s](int) { s.vsync = !s.vsync; }});
        // LOCAL (PON) agent/int: frame generation, upscaler, Reflex (live; saved like the other rows)
        v.push_back({"Frame generation", [] { return FgName(FgNow()); }, [&s](int d) {
                         const uint32_t k = Next(FgChoices(), FgNow(), d);
                         s.frame_generation = k != 0;
                         if (k) s.fg_kind = k;
                     }});
        v.push_back({"Upscaler", [&s] { return UpName(s.upscaler); }, [&s](int d) { s.upscaler = Next(UpChoices(), s.upscaler, d); }});
        v.push_back({"Reflex", [&s] {
                         static const char* n[] = {"OFF", "ON", "ON + Boost"};
                         return std::string(n[std::min(s.reflex, 2u)]) + ((gpu::nvsl::Active() && gpu::nvsl::Supported().reflex) ? "" : " (NVIDIA only)");
                     },
                     [&s](int d) { s.reflex = (std::min(s.reflex, 2u) + 3 + d) % 3; }});
        v.push_back({"Motion blur", [&s] { return OnOff(s.motion_blur); }, [&s](int) { s.motion_blur = !s.motion_blur; }, true});
        v.push_back({"Depth of field", [] {
                         static const char* n[] = {"OFF", "Light", "Original", "Strong"};
                         return std::string(n[std::min(gpu::g_dof, 3u)]);
                     },
                     [](int d) { gpu::g_dof = (std::min(gpu::g_dof, 3u) + 4 + d) % 4; }});
        v.push_back({"Bloom", [&s] { return Pct(s.fx_bloom); }, [&s](int d) { Cycle(s.fx_bloom, {0, 25, 50, 75, 100}, d); }, true});
        v.push_back({"Antialiasing (FXAA)", [&s] { return OnOff(s.fx_antialiasing); },
                     [&s](int) { s.fx_antialiasing = !s.fx_antialiasing; }, true});
        v.push_back({"Sharpen", [&s] { return Pct(s.fx_sharpen); }, [&s](int d) { Cycle(s.fx_sharpen, {0, 30, 50, 75, 100}, d); }, true});
        v.push_back({"Colour grade", [&s] {
                         static const char* n[] = {"Original", "Matrix", "Contrast"};
                         return std::string(n[std::min(uint32_t(s.fx_colour_grade), 2u)]);
                     },
                     [&s](int d) { s.fx_colour_grade = app::ColourGrade((std::min(uint32_t(s.fx_colour_grade), 2u) + 3 + d) % 3); }, true});
        v.push_back({"Ambient occlusion", [&s] { return Pct(s.fx_ssao); }, [&s](int d) { Cycle(s.fx_ssao, {0, 25, 50, 75, 100}, d); }, true});
        v.push_back({"Light shafts", [&s] { return OnOff(s.light_shafts); }, [&s](int) { s.light_shafts = !s.light_shafts; }, true});
        v.push_back({"Light beams", [&s] { return OnOff(s.light_beams); }, [&s](int) { s.light_beams = !s.light_beams; }, true});
        v.push_back({"Depth haze", [&s] { return OnOff(s.depth_haze); }, [&s](int) { s.depth_haze = !s.depth_haze; }, true});  // LOCAL (PON)
        v.push_back({"Soft particles", [] { return OnOff(gpu::g_soft_particles); },
                     [](int) { gpu::g_soft_particles = !gpu::g_soft_particles; }, true});  // LOCAL (PON)
        v.push_back({"Depth haze strength", [&s] { return Pct(s.depth_haze_strength); },
                     [&s](int d) { Cycle(s.depth_haze_strength, {25, 50, 75, 100}, d); }, true});  // LOCAL (PON)
        v.push_back({"Weather", [] { return std::string(gpu::g_weather ? "Remastered" : "Original"); },
                     [](int) { gpu::g_weather = gpu::g_weather ? 0 : 1; }, true});  // LOCAL (PON)
        v.push_back({"Light strength", [&s] { return Pct(s.light_shafts_strength); },
                     [&s](int d) { Cycle(s.light_shafts_strength, {25, 50, 60, 75, 100}, d); }, true});
        v.push_back({"HUD", [] { return features::Cfg().hud_opacity ? std::to_string(features::Cfg().hud_opacity) + "%" : std::string("Hidden"); },
                     [](int d) { Cycle(features::Cfg().hud_opacity, {100, 75, 50, 25, 0}, d); }});
        v.push_back({"On-screen stats", [&s] {
                         static const char* n[] = {"OFF", "Frame rate", "Everything"};
                         return std::string(n[std::min(s.stats_overlay, 2u)]);
                     },
                     [&s](int d) { s.stats_overlay = (std::min(s.stats_overlay, 2u) + 3 + d) % 3; }});
        v.push_back({"Title bar stats", [&s] { return OnOff(s.title_stats); }, [&s](int) { s.title_stats = !s.title_stats; }});
        v.push_back({"Edge back buttons", [] { return std::string(etm_pad_paddles ? "A X Y B" : "OFF"); },
                     [](int) { etm_pad_paddles = etm_pad_paddles ? 0 : 1; }});
        v.push_back({"Responsive movement", [] { return OnOff(pon_responsive_movement); },
                     [](int) { pon_responsive_movement = !pon_responsive_movement; }, false, true});
        v.push_back({"Button layout", [] { return std::string(pon_pad_layout ? "Modern (Focus L1, Cover L2)" : "Original"); },
                     [](int) { pon_pad_layout = pon_pad_layout ? 0 : 1; }, false, true});
        v.push_back({"Button prompts", [] {  // LOCAL (PON): gpu/pad_glyphs.cpp
                         static const char* n[] = {"Auto", "Xbox", "PlayStation", "Nintendo"};
                         return std::string(n[std::min(pon_button_prompts, 3u)]);
                     },
                     [](int d) { pon_button_prompts = (std::min(pon_button_prompts, 3u) + 4 + d) % 4; }});
        v.push_back({"Turn speed", [] {  // LOCAL (PON)
                         static const char* n[] = {"Normal", "Fast", "Very fast"};
                         return std::string(n[std::min(pon_turn_speed, 2u)]);
                     },
                     [](int d) { pon_turn_speed = (std::min(pon_turn_speed, 2u) + 3 + d) % 3; }, false, true});
        return v;
    }();
    return r;
}

void Change(int row, int dir) {
    auto& r = Rows();
    if (row < 0 || row >= int(r.size())) return;
    if (r[row].info) return;  // LOCAL (PON) agent/netroom
    if (r[row].gameplay && OnlineLocked()) {  // LOCAL (PON) agent/netroom: as the launcher over the game: both games must match
        Toast(std::string(r[row].label) + ": locked during online co-op (both games must match)");
        LOGR("Shortcut: %s locked (online session)", r[row].label);
        return;
    }
    r[row].step(dir);
    std::string t = std::string(r[row].label) + ": " + r[row].show();
    if (r[row].d3d12 && app::Get().renderer != app::Renderer::D3D12) t += " (needs Direct3D 12)";
    Toast(t);
    LOGR("Shortcut: %s", t.c_str());
}

bool Blocked() { return !pon_shortcut_menu || features::MenuOpen() || app::LauncherOverGame(); }

// LOCAL (PON): F6, the remaster master switch; also the H menu row. Not saved (the launcher row is the saved start state).
void FlipRemaster() {
    gpu::g_remaster = !gpu::g_remaster;
    std::string t = gpu::g_remaster ? "Remaster ON" : "Remaster OFF - original Xbox look";
    if (app::Get().renderer != app::Renderer::D3D12) t += " (effects need Direct3D 12)";
    Toast(t);
    LOGR("Remaster effects %s (F6)", gpu::g_remaster ? "ON" : "OFF");
}
// rows whose value the master switch is masking while it is off
bool MaskedRow(const Row& r) {
    if (gpu::g_remaster || !std::strcmp(r.label, "Remaster effects")) return false;
    return r.d3d12 || !std::strcmp(r.label, "Depth of field");  // depth of field: the game's own while off
}

// window thread, each message after ImGui's
bool OnMessage(uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
    if (!pon_shortcut_menu) return false;
    // H never reaches anything else as a typed letter
    if ((msg == WM_CHAR && (wp == 'h' || wp == 'H')) || (msg == WM_KEYUP && wp == 'H')) {
        *result = 0;
        return true;
    }
    if (msg != WM_KEYDOWN) return false;
    const bool repeat = (lp & (1 << 30)) != 0;
    // LOCAL (PON) overlay: Shift+F4 in an online session, the connection panel: full / only when something is wrong
    if (wp == VK_F4 && !repeat && OnlineLocked() && (GetKeyState(VK_SHIFT) & 0x8000) && !features::MenuOpen() && !app::LauncherOverGame()) {
        {
            std::lock_guard l(g_mu);
            auto& c = app::coop::Get();
            c.stats = !c.stats;
            Toast(std::string("Connection statistics: ") + (c.stats ? "ON" : "OFF (only problems)"));
            LOGR("Connection statistics %s (Shift+F4)", c.stats ? "ON" : "OFF");
        }
        app::Save();
        *result = 0;
        return true;
    }
    // LOCAL (PON): F4, the performance overlay: off, frame rate, everything (the launcher has promised this key)
    if (wp == VK_F4 && !repeat && !features::MenuOpen() && !app::LauncherOverGame()) {
        static const char* kNames[] = {"OFF", "Frame rate", "Everything"};
        {
            std::lock_guard l(g_mu);
            auto& s = app::Get();
            s.stats_overlay = (std::min(s.stats_overlay, 2u) + 1) % 3;
            Toast(std::string("Performance overlay: ") + kNames[s.stats_overlay]);
            LOGR("Performance overlay %s (F4)", kNames[s.stats_overlay]);
        }
        app::Save();
        *result = 0;
        return true;
    }
    if (wp == VK_F6 && !repeat && !features::MenuOpen() && !app::LauncherOverGame()) {  // LOCAL (PON)
        {
            std::lock_guard l(g_mu);
            FlipRemaster();
        }
        *result = 0;
        return true;
    }
    if (wp == 'H') {
        if (!repeat && (g_open || !Blocked())) {
            g_open = !g_open;
            LOGR("Shortcut menu %s", g_open ? "open" : "closed");
            if (g_open && std::getenv("PON_MENU_LOG")) {  // LOCAL (PON) agent/netroom: tests: the rows as shown (hidden windows have no picture)
                std::lock_guard l(g_mu);
                for (const Row& r : Rows())
                    LOGR("Shortcut row: %s = %s%s", r.label, r.show().c_str(), r.gameplay && OnlineLocked() ? " (locked online)" : "");
            }
        }
        *result = 0;
        return true;
    }
    if (!g_open) return false;
    if (Blocked()) {  // the launcher or the settings overlay came up over it
        g_open = false;
        return false;
    }
    std::unique_lock l(g_mu);
    const int n = int(Rows().size());
    const std::string before = g_toast + std::to_string(g_toast_at.time_since_epoch().count());
    switch (wp) {
        case VK_ESCAPE:
            if (!repeat) g_open = false;
            break;
        case VK_UP: g_row = (g_row + n - 1) % n; break;
        case VK_DOWN: g_row = (g_row + 1) % n; break;
        case VK_LEFT: Change(g_row, -1); break;
        case VK_RIGHT: Change(g_row, +1); break;
        case VK_RETURN:
        case VK_SPACE:
            if (!repeat) Change(g_row, +1);
            break;
        default:
            if (wp >= '1' && wp <= '9') {
                if (!repeat && int(wp - '1') < n) {
                    g_row = int(wp - '1');
                    Change(g_row, +1);
                }
                break;
            }
            return false;  // F-keys and the rest stay with the host
    }
    const bool changed = before != g_toast + std::to_string(g_toast_at.time_since_epoch().count());
    l.unlock();
    if (changed) app::Save();  // outside the lock: the render thread draws the menu meanwhile
    *result = 0;
    return true;
}

// self-test: posts keys like a person pressing them (the window is never activated in tests)
void Script() {
    const char* v = std::getenv("PON_HMENU_SCRIPT");
    if (!v || !*v) return;
    std::thread([s = std::string(v)] {
        const auto start = Clock::now();
        size_t pos = 0;
        while (pos < s.size()) {
            size_t end = s.find(',', pos);
            if (end == std::string::npos) end = s.size();
            const std::string tok = s.substr(pos, end - pos);
            pos = end + 1;
            char name[16] = {};
            double at = 0;
            int count = 1;
            if (std::sscanf(tok.c_str(), "%lf:%15[^:]:%d", &at, name, &count) < 2) continue;
            static const struct { const char* n; int vk; } kKeys[] = {
                {"h", 'H'}, {"esc", VK_ESCAPE}, {"up", VK_UP}, {"down", VK_DOWN}, {"left", VK_LEFT},
                {"right", VK_RIGHT}, {"enter", VK_RETURN}, {"space", VK_SPACE}, {"f4", VK_F4}, {"f6", VK_F6}, {"f3", VK_F3}, {"f1", VK_F1}, {"f10", VK_F10}};  // LOCAL (PON) agent/int: f3; agent/netroom: f1 f10
            int vk = 0;
            for (const auto& k : kKeys)
                if (!std::strcmp(k.n, name)) vk = k.vk;
            if (!vk && name[0] >= '1' && name[0] <= '9' && !name[1]) vk = name[0];
            if (!vk) continue;
            std::this_thread::sleep_until(start + std::chrono::milliseconds(int64_t(at * 1000)));
            for (int i = 0; i < std::max(1, count); i++) {
                if (HWND w = static_cast<HWND>(app::Window())) {
                    PostMessageW(w, WM_KEYDOWN, WPARAM(vk), 1);
                    PostMessageW(w, WM_KEYUP, WPARAM(vk), LPARAM(0xC0000001));
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(120));
            }
        }
    }).detach();
}

const ImVec4 kGreen(0.3f, 1.0f, 0.4f, 1), kRed(1.0f, 0.45f, 0.35f, 1), kGrey(0.65f, 0.65f, 0.65f, 1), kKey(1, 0.9f, 0.4f, 1);

app::launcher::RegisterRow r_shortcuts("Game", app::launcher::Toggle("Shortcut menu (H)", &pon_shortcut_menu,
    "H opens a small menu over the running game: IMAX mode, frame rate, motion blur, depth of field, effects, HUD and "
    "statistics switch on and off at once. The game keeps running."));

// LOCAL (PON): the remaster master switch's start state (F6 flips it while you play, for that session only)
app::launcher::Row RemasterRow() {
    app::launcher::Row r = app::launcher::Toggle("Remaster effects", &pon_remaster_effects,
        "Every remaster effect at once (bloom, light shafts, haze, sharpening, antialiasing, colour grade, motion blur, depth of "
        "field). Off shows the original Xbox look. F6 switches it while you play. Resolution, HD textures and IMAX keep their setting.");
    r.gloss = "off: the original Xbox look";
    auto step = r.step;
    r.step = [step](int d) {
        step(d);
        gpu::g_remaster = pon_remaster_effects;  // the launcher over the game applies it at once too
    };
    return r;
}
app::launcher::RegisterRow r_remaster("Graphics", RemasterRow());
// LOCAL (PON): soft particles (settings key soft_particles)
app::launcher::RegisterRow r_soft("Graphics", app::launcher::Toggle("Soft particles", &gpu::g_soft_particles,
    "Smoke, steam, fog, rain splashes and glows fade out softly where they touch walls, floors and people, instead of cutting "
    "a hard line. Part of the remaster effects: off shows the original look."));

// LOCAL (PON): the Weather setting (gpu::g_weather), masked by the remaster switch like the other effects
app::launcher::Row WeatherRow() {
    app::launcher::Row r = app::launcher::Choice("Weather", &gpu::g_weather, {"Original", "Remastered"},
        "Remastered: a night storm in the rain levels, with deep layers of rain, splashes, wet streets that reflect, "
        "drifting mist and lightning; denser snow where it snows. On by default; other levels are left alone. Original: as on the Xbox.");
    r.gloss = "rain, snow, lightning";
    return r;
}
app::launcher::RegisterRow r_weather("Graphics", WeatherRow());

}  // namespace

bool PonShortcutsOpen() { return g_open; }
void PonShortcutsSet(bool open) { g_open = open; }  // LOCAL (PON): fx_pairs hmenu@1 shot (launcher picture of the H menu)
void PonShortcutsInit() { Script(); }
bool PonShortcutsMessage(void*, uint32_t m, uintptr_t w, intptr_t l, intptr_t* r) { return OnMessage(m, w, l, r); }

// kGame.ui, after the settings overlay (render thread, inside the host's ImGui frame)
void PonShortcutsUi() {
    ImGuiIO& io = ImGui::GetIO();
    const float h = io.DisplaySize.y;
    const float scale = std::max(0.6f, h / 1080.0f * 1.15f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_AlwaysAutoResize;
    std::lock_guard l(g_mu);
    // toast, bottom centre
    if (!g_toast.empty()) {
        const float age = std::chrono::duration<float>(Clock::now() - g_toast_at).count();
        if (age > 2.5f) {
            g_toast.clear();
        } else {
            const float a = age > 2.0f ? (2.5f - age) / 0.5f : 1.0f;
            ImGui::SetNextWindowBgAlpha(0.8f * a);
            ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, h * 0.9f), ImGuiCond_Always, ImVec2(0.5f, 1));
            ImGui::Begin("##pon_toast", nullptr, flags);
            ImGui::SetWindowFontScale(scale);
            ImGui::TextColored(ImVec4(0.3f, 1.0f, 0.4f, a), "%s", g_toast.c_str());
            ImGui::End();
        }
    }
    // statistics, top left (the setting stats_overlay; nothing else in this port draws it)
    if (const uint32_t mode = app::Get().stats_overlay) {
        const app::LiveStats v = app::ReadLiveStats();
        ImGui::SetNextWindowBgAlpha(0.55f);
        ImGui::SetNextWindowPos(ImVec2(h * 0.012f, h * 0.012f), ImGuiCond_Always);
        ImGui::Begin("##pon_stats", nullptr, flags);
        ImGui::SetWindowFontScale(scale);
        const bool fgShown = v.shown > v.fps * 1.2;  // LOCAL (PON): frame generation on: the big number is what you SEE
        ImGui::TextColored(kGreen, "%.0f FPS", fgShown ? v.shown : v.fps);
        if (!gpu::g_remaster) {  // LOCAL (PON): the remaster switch is off (F6)
            ImGui::SameLine();
            ImGui::TextColored(kGrey, "  ORIGINAL (F6)");
        }
        // LOCAL (PON): frames the game made vs frames shown (frame generation), and its logic rate
        if (fgShown) {
            ImGui::SameLine();
            ImGui::TextColored(kGrey, "  frame gen, game makes %.0f", v.fps);
        }
        if (mode == 2) {
            if (v.tick > 0) ImGui::Text("Game logic  %.0f ticks/s", v.tick);
            ImGui::Text("Frame time  %.1f ms  (worst %.0f)", v.ms, v.worst_ms);
            // the last 240 frames' times, 0 to 33 ms, with 60 fps marked
            static float t[240];
            const uint32_t n = app::ReadFrameTimes(t, 240);
            if (n > 1) {
                const float gw = ImGui::GetFontSize() * 14.0f, gh = ImGui::GetFontSize() * 2.6f;
                const ImVec2 p = ImGui::GetCursorScreenPos();
                ImDrawList* dl = ImGui::GetWindowDrawList();
                dl->AddRectFilled(p, ImVec2(p.x + gw, p.y + gh), IM_COL32(0, 0, 0, 120), 2.0f);
                const float top = 33.4f;
                const float y60 = p.y + gh - gh * (16.7f / top);
                dl->AddLine(ImVec2(p.x, y60), ImVec2(p.x + gw, y60), IM_COL32(255, 230, 100, 90));
                for (uint32_t i = 1; i < n; i++) {
                    auto pt = [&](uint32_t k) {
                        return ImVec2(p.x + gw * float(k) / float(n - 1), p.y + gh - gh * std::min(t[k], top) / top);
                    };
                    const bool spike = t[i] > 25.0f;
                    dl->AddLine(pt(i - 1), pt(i), spike ? IM_COL32(255, 110, 90, 255) : IM_COL32(80, 255, 110, 230), 1.5f);
                }
                ImGui::Dummy(ImVec2(gw, gh));
            }
            if (v.low > 0) ImGui::Text("1%% low  %.0f FPS", v.low);
            ImGui::Text("CPU  %.0f%%", v.cpu);
            if (v.gpu >= 0) ImGui::Text("GPU  %.0f%%  %s", v.gpu, v.gpu_name.c_str());
            else ImGui::Text("GPU  %s", v.gpu_name.c_str());
            ImGui::Text("RAM  %.1f GB   VRAM  %.1f GB", v.ram_gb, v.vram_gb);
            ImGui::Text("%ux%u  %s", v.width, v.height, app::RendererName(app::Get().renderer));
        }
        ImGui::End();
    }
    if (!g_open) return;
    auto& rows = Rows();
    const bool d3d12 = app::Get().renderer == app::Renderer::D3D12;
    ImGui::SetNextWindowBgAlpha(0.88f);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - h * 0.012f, h * 0.012f), ImGuiCond_Always, ImVec2(1, 0));
    ImGui::Begin("##pon_shortcuts", nullptr, flags);
    ImGui::SetWindowFontScale(scale);
    ImGui::TextColored(kGreen, "Shortcuts");
    ImGui::SameLine();
    ImGui::TextColored(kGrey, "   H or Esc closes");
    ImGui::Separator();
    float label_w = 0, value_w = 0;
    for (const Row& r : rows) {
        label_w = std::max(label_w, ImGui::CalcTextSize(r.label).x);
        value_w = std::max(value_w, ImGui::CalcTextSize((r.show() + (MaskedRow(r) ? " (master off)" : "")).c_str()).x);
    }
    const float key_w = ImGui::CalcTextSize("9 ").x + ImGui::GetFontSize() * 0.6f;
    const float value_x = key_w + label_w + ImGui::GetFontSize() * 1.5f;
    for (int i = 0; i < int(rows.size()); i++) {
        const Row& r = rows[i];
        const bool sel = i == g_row;
        const std::string v = r.show();
        const bool off = v == "OFF" || v == "Hidden" || v == "OFF (original)";
        const bool masked = MaskedRow(r);  // LOCAL (PON): kept as set, but off by the remaster switch now
        const ImVec2 p = ImGui::GetCursorScreenPos();
        if (sel)
            ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(p.x - 4, p.y), ImVec2(p.x + value_x + value_w + ImGui::GetFontSize() * 2.2f,
                                                      p.y + ImGui::GetTextLineHeight()), IM_COL32(30, 110, 55, 200), 3.0f);
        if (i < 9) ImGui::TextColored(kKey, "%d", i + 1);
        else ImGui::TextColored(kKey, " ");
        ImGui::SameLine(key_w);
        ImGui::Text("%s", r.label);
        ImGui::SameLine(value_x);
        if (r.info) ImGui::TextColored(kGreen, "%s", v.c_str());  // LOCAL (PON) agent/netroom
        else if (r.gameplay && OnlineLocked()) ImGui::TextColored(kGrey, "%s (locked online)", v.c_str());  // LOCAL (PON) agent/netroom
        else if (r.d3d12 && !d3d12) ImGui::TextColored(kGrey, "%s (D3D12)", v.c_str());
        else if (masked) ImGui::TextColored(kGrey, sel ? "< %s > (master off)" : "%s (master off)", v.c_str());
        else ImGui::TextColored(off ? kRed : kGreen, sel ? "< %s >" : "%s", v.c_str());
    }
    ImGui::Separator();
    ImGui::TextColored(kGrey, "Up/Down pick, Left/Right or Enter change, 1-9 at once");
    ImGui::TextColored(kGrey, "F1 launcher   F2 motion blur   F4 performance   F6 remaster   F10 settings");
    if (!gpu::g_remaster) ImGui::TextColored(kGrey, "Remaster OFF: effects only; resolution, HD textures and IMAX keep their setting");
    ImGui::End();
}

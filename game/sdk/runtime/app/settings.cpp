// the settings file beside the exe
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <cstring>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <windows.h>

#include <algorithm>
#include <ctime>  // LOCAL (PON): saved setups' date
#include <fstream>
#include <mutex>
#include <sstream>

#include <toml++/toml.hpp>

#include "app/app.h"
#include "audio/audio.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "app/gpu_caps.h"  // LOCAL (PON)
#include "app/coop_settings.h"  // LOCAL (PON): the Multiplayer page's coop_* keys
#include "app/perf_presets.h"  // LOCAL (PON) agent/perflow

namespace app {

namespace {

const char* kModes[] = {"fullscreen", "borderless", "windowed"};
// by Renderer
const char* kRenderers[] = {"d3d11", "d3d12", "vulkan"};

// settings files before the renderer key had direct3d = 11 or 12
Renderer ParseRenderer(const toml::table& t, Renderer fallback) {
    std::string name = t["renderer"].value_or(std::string());
    for (uint32_t i = 0; i < std::size(kRenderers); i++) {
        if (name == kRenderers[i]) return Renderer(i);
    }
    if (auto old = t["direct3d"].value<int64_t>()) return *old == 11 ? Renderer::D3D11 : Renderer::D3D12;
    return fallback;
}

std::filesystem::path File() {
    // LOCAL (PON) agent/netroom: PON_SETTINGS_FILE=<path>: tests (two instances on one PC) each read and write their own copy
    if (const char* e = std::getenv("PON_SETTINGS_FILE"); e && *e) return std::filesystem::u8path(e);
    return ExeDir() / kGame.settings;
}

// LOCAL (PON): frame_generation_mode names and the Settings::fg_kind each stands for; upscaler and reflex names by value.
// ONE scheme for both vendors (agent/int). "ours" (our old optical-flow frame generation, no longer offered) is still read
// from old settings files and becomes the best this card has: DLSS 2x on an RTX 40/50, else FSR.
const char* kFgModes[] = {"off", "ours", "dlss2x", "dlss3x", "dlss4x", "dlss5x", "dlss6x", "dlss_dynamic", "fsr"};
const uint32_t kFgKinds[] = {0, 0, 2, 3, 4, 5, 6, 7, 8};
uint32_t FgModeIndex(uint32_t kind) { return kind >= 2 && kind <= 8 ? kind : 8; }
uint32_t BestFgKind() { return Caps().dlssg ? 2 : 8; }
const char* kUpscalers[] = {"off", "dlaa", "dlss_quality", "dlss_balanced", "dlss_performance", "dlss_ultra_performance",
                            "fsr_native", "fsr_quality", "fsr_balanced", "fsr_performance"};
constexpr uint32_t kUpscalerMax = 9;
const char* kReflex[] = {"off", "on", "boost"};

}  // namespace

// Wine and Proton run Vulkan natively and Direct3D through a translation layer
Renderer DefaultRenderer() {
    if (GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version")) return Renderer::Vulkan;
    return gpu::D3D12Supported() ? Renderer::D3D12 : Renderer::D3D11;
}

Settings& Get() {
    static Settings s;
    return s;
}

// LOCAL (PON): a launcher previews run (main.cpp) plays in its own 1920x1080 window with Direct3D 12 (the pictures come from
// its present), from the start of a new game, and never writes the player's settings file
void PreviewSettings() {
    Settings& s = Get();
    s.display_mode = DisplayMode::Windowed;
    if (const char* only = std::getenv("PON_PV_ONLY"); !(only && *only)) {  // LOCAL (PON): a single-shot run keeps the window size from the settings file
        s.width = 1920;
        s.height = 1080;
    }
    s.renderer = Renderer::D3D12;
    s.frame_generation = false;
    for (const Option& o : kGame.options)
        if (o.flag && (!std::strcmp(o.key, "skip_intro") || !std::strcmp(o.key, "keep_checkpoint"))) *o.flag = false;
}

// LOCAL (PON): the user's call (2026-12-24), for a card that can: DLAA, Reflex on + Boost, frame generation off, new smooth motion on, cap 60. A card without
// DLSS gets FSR Quality, Reflex on and no frame generation (FSR frame generation from 30 real frames is the player's choice).
// Used before the file is read (a key in settings.toml wins) and by the launcher's Reset to defaults.
void LoadTable(toml::table& t);  // LOCAL (PON): below Load

void ApplyAutoDefaults() {
    Settings& s = Get();
    const bool dlss = Caps().dlss, dlssg = Caps().dlssg;
    s.upscaler = dlss ? 1 : 7;  // dlaa, else fsr_quality
    s.reflex = dlss ? 2 : 1;    // boost, else on (only NVIDIA acts on it)
    // LOCAL (PON): the user's default: DLSS frame generation 2x where the card has it (the game then runs 30 and shows 60)
    s.frame_generation = dlssg;
    s.fg_kind = dlssg ? 2 : 8;
}

void BetaCoopLoad(const void* table);  // LOCAL (PON) agent/launcher3: launcher_beta.cpp (no-op once coop_settings.h is in)
void BetaCoopSave(void* table);
void NoteSettingDefaults();  // LOCAL (PON) agent/launcher3: launcher.cpp, what Reset to defaults goes back to

void Load() {
    struct After {
        ~After() {
            if (MakingPreviews()) PreviewSettings();
        }
    } after;
    ApplyAutoDefaults();
    NoteSettingDefaults();  // LOCAL (PON) agent/launcher3: before the file is read
    toml::table t;
    try {
        t = toml::parse_file(File().string());
    } catch (...) {
        perf::OnLoad(nullptr);  // LOCAL (PON) agent/perflow: no settings file: the first run, Auto preset
        return;
    }
    LoadTable(t);
    BetaCoopLoad(&t);  // LOCAL (PON) agent/launcher3
}

// LOCAL (PON): what Load does with a parsed table (split out so a saved graphics setup applies through the same code; keys the
// table lacks keep their current values)
void LoadTable(toml::table& t) {
    Settings& s = Get();
    std::string mode = t["display_mode"].value_or(std::string(kModes[uint32_t(s.display_mode)]));
    for (uint32_t i = 0; i < 3; i++)
        if (mode == kModes[i]) s.display_mode = DisplayMode(i);
    s.width = t["width"].value_or(s.width);
    s.height = t["height"].value_or(s.height);
    s.render_percent = t["render_percent"].value_or(s.render_percent);
    s.aspect_mode = std::min(t["aspect_mode"].value_or(s.aspect_mode), 5u);  // LOCAL (PON)
    s.fps_cap = t["fps_cap"].value_or(s.fps_cap);
    // LOCAL (PON): 60 is the most (the user's call, 2026-12-26): a saved higher, unlimited (0) or screen-rate (1) cap becomes
    // 60. The test switch PON_FPS leaves it alone.
    if ((s.fps_cap < 20 || s.fps_cap > 60) && !std::getenv("PON_FPS")) s.fps_cap = 60;
    s.vsync = t["vsync"].value_or(s.vsync);
    s.smooth_60 = t["smooth_60"].value_or(s.smooth_60);  // LOCAL (PON) agent/pace60
    s.engine_smooth = t["engine_smooth"].value_or(s.engine_smooth);  // LOCAL (PON) agent/objsmooth
    s.late_frame_start = t["late_frame_start"].value_or(s.late_frame_start);  // LOCAL (PON) agent/smooth
    s.aniso = t["anisotropic_filtering"].value_or(s.aniso);
    s.renderer = ParseRenderer(t, s.renderer);
    // LOCAL (PON): Direct3D 12 only (DLSS, FSR, every effect); the launcher no longer offers Direct3D 11. Vulkan (Wine /
    // Proton, never offered either) is kept where DefaultRenderer chose it.
    if (s.renderer == Renderer::D3D11) s.renderer = Renderer::D3D12;
    s.custom_textures = t["custom_textures"].value_or(s.custom_textures);
    s.dump_textures = t["dump_textures"].value_or(s.dump_textures);
    s.texture_dump_format = std::min(t["texture_dump_format"].value_or(s.texture_dump_format), 1u);
    s.join_ip = t["join_ip"].value_or(s.join_ip);
    s.title_stats = t["title_stats"].value_or(s.title_stats);  // LOCAL (ETM)
    s.launcher_music = t["launcher_music"].value_or(s.launcher_music);  // LOCAL (ETM)
    s.launcher_intro = t["launcher_intro"].value_or(s.launcher_intro);  // LOCAL (PON)
    s.launcher_music_file = t["launcher_music_file"].value_or(s.launcher_music_file);  // LOCAL (PON)
    s.stats_overlay = std::min(t["stats_overlay"].value_or(s.stats_overlay), 2u);  // LOCAL (ETM)
    s.frame_generation = t["frame_generation"].value_or(s.frame_generation);  // LOCAL (ETM)
    if (const char* fg = std::getenv("PON_FRAMEGEN")) s.frame_generation = std::atoi(fg) != 0;  // LOCAL (PON): test override
    {   // LOCAL (PON): frame_generation_mode (off / ours / dlss2x..dlss6x / dlss_dynamic), upscaler, reflex. PON_FG_MODE,
        // PON_UPSCALER and PON_REFLEX override them for tests (same names; PON_REFLEX 0/1/2)
        std::string fgm = t["frame_generation_mode"].value_or(std::string());
        if (const char* e = std::getenv("PON_FG_MODE")) fgm = e;
        if (const char* e = std::getenv("PON_FSR_FG")) fgm = *e == '1' ? "fsr" : "off";  // LOCAL (PON): agent/fsr's test switch
        // LOCAL (PON): fg_kind and frame_generation keep ApplyAutoDefaults' values unless the file or an env var says otherwise
        for (uint32_t i = 0; i < std::size(kFgModes); i++)
            if (fgm == kFgModes[i]) {
                if (i == 0) s.frame_generation = false;
                else {
                    s.fg_kind = i == 1 ? BestFgKind() : kFgKinds[i];
                    if (i == 1) LOGR("settings: frame_generation_mode \"ours\" is no longer offered: %s instead", kFgModes[s.fg_kind]);
                    if (std::getenv("PON_FG_MODE") || std::getenv("PON_FSR_FG")) s.frame_generation = true;
                }
            }
        std::string up = t["upscaler"].value_or(std::string(kUpscalers[std::min(s.upscaler, kUpscalerMax)]));
        if (const char* e = std::getenv("PON_FSR_UPSCALER")) up = std::string("fsr_") + e;  // LOCAL (PON): agent/fsr's test switch
        if (const char* e = std::getenv("PON_UPSCALER")) up = e;
        for (uint32_t i = 0; i < std::size(kUpscalers); i++)
            if (up == kUpscalers[i]) s.upscaler = i;
        std::string rf = t["reflex"].value_or(std::string(kReflex[std::min(s.reflex, 2u)]));
        for (uint32_t i = 0; i < std::size(kReflex); i++)
            if (rf == kReflex[i]) s.reflex = i;
        s.fsr_sharpness = uint32_t(std::clamp<int64_t>(t["fsr_sharpness"].value_or(int64_t(s.fsr_sharpness)), 0, 100));
        if (const char* e = std::getenv("PON_FSR_SHARPNESS")) s.fsr_sharpness = uint32_t(std::clamp(std::atoi(e), 0, 100));
    }
    s.motion_blur = t["motion_blur"].value_or(s.motion_blur);  // LOCAL (ETM)
    s.fx_antialiasing = t["fx_antialiasing"].value_or(s.fx_antialiasing);  // LOCAL (ETM): post effects
    s.fx_colour_grade = ColourGrade(std::min(t["fx_colour_grade"].value_or(uint32_t(s.fx_colour_grade)), 2u));
    s.fx_sharpen = std::min(t["fx_sharpen"].value_or(s.fx_sharpen), 100u);
    s.fx_bloom = std::min(t["fx_bloom"].value_or(s.fx_bloom), 100u);
    s.fx_ssao = std::min(t["fx_ssao"].value_or(s.fx_ssao), 100u);  // LOCAL (ETM)
    s.light_shafts = t["light_shafts"].value_or(s.light_shafts);  // LOCAL (PON)
    s.light_shafts_strength = std::min(t["light_shafts_strength"].value_or(s.light_shafts_strength), 100u);
    s.light_beams = t["light_beams"].value_or(s.light_beams);
    s.depth_haze = t["depth_haze"].value_or(s.depth_haze);  // LOCAL (PON)
    s.depth_haze_strength = std::min(t["depth_haze_strength"].value_or(s.depth_haze_strength), 100u);
    s.audio_output = std::min(t["audio_output"].value_or(s.audio_output), audio::kOutputMono);
    for (const Option& o : kGame.options) {
        if (o.flag) *o.flag = t[o.key].value_or(*o.flag);
        else *o.value = t[o.key].value_or(*o.value);
    }
    if (kGame.load) kGame.load(&t);
    coop::Load(&t);  // LOCAL (PON)
    perf::OnLoad(&t);  // LOCAL (PON) agent/perflow: graphics_preset, hd_texture_max (after every row it may set)
    s.vol_master = std::min(t["volume_master"].value_or(s.vol_master), 100u);  // LOCAL (ETM)
    s.vol_effects = std::min(t["volume_effects"].value_or(s.vol_effects), 100u);
    s.vol_streams = std::min(t["volume_music_speech"].value_or(s.vol_streams), 100u);
    audio::SetVolumes(s.vol_master, s.vol_effects, s.vol_streams);
    audio::SetOutputMode(s.audio_output);
}

namespace {

toml::table Table() {
    const Settings& s = Get();
    toml::table t{{"display_mode", kModes[uint32_t(s.display_mode)]},
                  {"width", int64_t(s.width)},
                  {"height", int64_t(s.height)},
                  {"render_percent", int64_t(s.render_percent)},
                  {"aspect_mode", int64_t(s.aspect_mode)},  // LOCAL (PON)
                  {"fps_cap", int64_t(s.fps_cap)},
                  {"vsync", s.vsync},
                  {"smooth_60", s.smooth_60},  // LOCAL (PON) agent/pace60
                  {"engine_smooth", s.engine_smooth},  // LOCAL (PON) agent/objsmooth
                  {"late_frame_start", s.late_frame_start},  // LOCAL (PON) agent/smooth
                  {"anisotropic_filtering", int64_t(s.aniso)},
                  {"renderer", kRenderers[uint32_t(s.renderer)]},
                  {"custom_textures", s.custom_textures},
                  {"dump_textures", s.dump_textures},
                  {"texture_dump_format", int64_t(s.texture_dump_format)},
                  {"join_ip", s.join_ip},
                  {"title_stats", s.title_stats},  // LOCAL (ETM)
                  {"launcher_music", s.launcher_music},  // LOCAL (ETM)
                  {"launcher_intro", s.launcher_intro},  // LOCAL (PON)
                  {"launcher_music_file", s.launcher_music_file},  // LOCAL (PON)
                  {"stats_overlay", int64_t(s.stats_overlay)},  // LOCAL (ETM)
                  {"frame_generation", s.frame_generation},  // LOCAL (ETM)
                  {"frame_generation_mode", kFgModes[FgModeIndex(s.fg_kind)]},  // LOCAL (PON): the kind F3 turns on
                  {"upscaler", kUpscalers[std::min(s.upscaler, kUpscalerMax)]},  // LOCAL (PON)
                  {"reflex", kReflex[std::min(s.reflex, 2u)]},  // LOCAL (PON)
                  {"fsr_sharpness", int64_t(s.fsr_sharpness)},  // LOCAL (PON)
                  {"motion_blur", s.motion_blur},  // LOCAL (ETM)
                  {"fx_antialiasing", s.fx_antialiasing},  // LOCAL (ETM)
                  {"fx_colour_grade", int64_t(s.fx_colour_grade)},
                  {"fx_sharpen", int64_t(s.fx_sharpen)},
                  {"fx_bloom", int64_t(s.fx_bloom)},
                  {"fx_ssao", int64_t(s.fx_ssao)},  // LOCAL (ETM)
                  {"light_shafts", s.light_shafts},  // LOCAL (PON)
                  {"light_shafts_strength", int64_t(s.light_shafts_strength)},
                  {"light_beams", s.light_beams},
                  {"depth_haze", s.depth_haze},  // LOCAL (PON)
                  {"depth_haze_strength", int64_t(s.depth_haze_strength)},
                  {"audio_output", int64_t(s.audio_output)},
                  {"volume_master", int64_t(s.vol_master)},  // LOCAL (ETM)
                  {"volume_effects", int64_t(s.vol_effects)},
                  {"volume_music_speech", int64_t(s.vol_streams)}};
    for (const Option& o : kGame.options) {
        if (o.flag) t.insert(o.key, *o.flag);
        else t.insert(o.key, int64_t(*o.value));
    }
    if (kGame.save) kGame.save(&t);
    coop::Save(&t);  // LOCAL (PON)
    perf::OnSave(&t);  // LOCAL (PON) agent/perflow
    return t;
}

}  // namespace

// written beside the real file and renamed over it, so a crash mid save keeps the old settings
static void Write(const toml::table& t) {
    std::filesystem::path tmp = File();
    tmp += ".tmp";
    std::ofstream f(tmp);
    f << t << "\n";
    f.close();
    if (f) MoveFileExW(tmp.c_str(), File().c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

void Save() {
    if (MakingPreviews()) return;  // LOCAL (PON): its settings are its own
    toml::table t = Table();
    BetaCoopSave(&t);  // LOCAL (PON) agent/launcher3: the coop_* keys of the Co-op & Online page
    Write(t);
}

void SaveFlag(const char* key, bool value) {
    if (MakingPreviews()) return;  // LOCAL (PON)
    toml::table t;
    try {
        t = toml::parse_file(File().string());
    } catch (...) {  // none yet: everything as it is now
        t = Table();
    }
    t.insert_or_assign(key, value);
    Write(t);
}

// LOCAL (PON): saved graphics setups, three slots in profiles.toml beside the settings. A setup holds the look of the game (render
// scale, filtering, textures, effects, upscaler, Reflex, frame generation, IMAX), not the display, controls, audio or the frame cap.
namespace {

std::filesystem::path ProfilesFile() { return ExeDir() / "profiles.toml"; }
std::string SlotKey(uint32_t slot) { return "setup" + std::to_string(slot); }
toml::table ReadProfiles() {
    try {
        return toml::parse_file(ProfilesFile().string());
    } catch (...) {
        return toml::table{};
    }
}
const char* const kProfileKeys[] = {"render_percent", "anisotropic_filtering", "custom_textures", "frame_generation",
                                    "frame_generation_mode", "upscaler", "reflex", "fsr_sharpness", "motion_blur",
                                    "fx_antialiasing", "fx_colour_grade", "fx_sharpen", "fx_bloom", "fx_ssao", "light_shafts",
                                    "light_shafts_strength", "light_beams", "depth_haze", "depth_haze_strength", "depth_of_field",
                                    "imax_mode", "film_fill", "soft_particles", "weather", "remaster_effects"};

}  // namespace

bool ProfileExists(uint32_t slot) { return ReadProfiles()[SlotKey(slot)].is_table(); }

std::string ProfileSaved(uint32_t slot) {
    toml::table p = ReadProfiles();
    return p[SlotKey(slot)]["saved"].value_or(std::string());
}

bool SaveProfile(uint32_t slot) {
    const toml::table all = Table();
    toml::table prof;
    for (const char* key : kProfileKeys)
        if (const toml::node* n = all.get(key))
            n->visit([&](const auto& v) { prof.insert_or_assign(key, v); });
    std::time_t now = std::time(nullptr);
    char when[40] = {};
    std::tm tmv{};
    localtime_s(&tmv, &now);
    std::strftime(when, sizeof when, "%d %b %H:%M", &tmv);
    prof.insert_or_assign("saved", std::string(when));
    toml::table p = ReadProfiles();
    p.insert_or_assign(SlotKey(slot), prof);
    std::filesystem::path tmp = ProfilesFile();
    tmp += ".tmp";
    std::ofstream f(tmp);
    f << p << "\n";
    f.close();
    if (!f) return false;
    return MoveFileExW(tmp.c_str(), ProfilesFile().c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

bool LoadProfile(uint32_t slot) {
    toml::table p = ReadProfiles();
    toml::table* t = p[SlotKey(slot)].as_table();
    if (!t) return false;
    toml::table copy = *t;
    LoadTable(copy);
    return true;
}

void LogSettings() {
    std::ostringstream text;
    text << Table();
    std::istringstream lines(text.str());
    const Mode screen = Desktop(), out = Output();  // LOCAL (PON)
    LOGR("display: screen %ux%u, picture drawn for %ux%u (%s)", screen.width, screen.height, out.width, out.height,
         Get().width && Get().height ? "chosen" : "auto");
    LOGR("Settings:");
    for (std::string line; std::getline(lines, line);)
        if (!line.empty()) LOGR("  %s", line.c_str());
}

Mode Desktop() {
    // LOCAL (PON): tests: PON_TEST_SCREEN=WxH stands in for the screen's size (a 4K or 1080p screen on this PC)
    if (const char* e = std::getenv("PON_TEST_SCREEN")) {
        unsigned w = 0, h = 0;
        if (std::sscanf(e, "%ux%u", &w, &h) == 2 && w && h) return {w, h};
    }
    HMONITOR mon = MonitorFromWindow(static_cast<HWND>(Window()), MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    // LOCAL (ETM): the current mode, not the registry one: on the test PC the registry said 1024x768 while the desktop
    // ran 3440x1440 (launcher drew blank, borderless output 1024x768). A mode the game set itself only happens with an
    // explicit width/height, and then Output() does not ask for the desktop.
    if (GetMonitorInfoW(mon, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
        return {dm.dmPelsWidth, dm.dmPelsHeight};
    return {uint32_t(GetSystemMetrics(SM_CXSCREEN)), uint32_t(GetSystemMetrics(SM_CYSCREEN))};
}

Mode OutputFor(Mode screen, uint32_t width, uint32_t height, DisplayMode mode) {
    if (width && height && mode == DisplayMode::Windowed) return {width, height};  // the window's own size
    // LOCAL (PON): fullscreen never changes the display mode (a leftover 1280x720 once switched an ultrawide monitor to a
    // letterboxed 16:9), so a chosen size here sets the lines drawn and the screen's shape stays
    const uint32_t lines = std::min(width && height ? height : 1440u, screen.height);
    if (!screen.height || lines >= screen.height) return screen;
    uint32_t w = uint32_t((uint64_t(screen.width) * lines + screen.height / 2) / screen.height) & ~1u;
    if (lines == 1440)  // 5120x2160 and the like: the usual ultrawide width, not 3413
        for (uint32_t usual : {2560u, 3440u, 5120u})
            if (w + usual / 100 >= usual && w <= usual + usual / 100) w = usual;
    return {w, lines};
}

Mode Output() {
    const Settings& s = Get();
    return OutputFor(Desktop(), s.width, s.height, s.display_mode);
}

// Output for every frame: the desktop mode lookup reads the registry, so it runs again only when the resolution
// setting or the window's monitor changes
Mode CachedOutput() {
    struct Key {
        uint32_t width;
        uint32_t height;
        HMONITOR monitor;
        DisplayMode mode;  // LOCAL (PON): Output() depends on it; without it Alt+Enter to fullscreen kept the window's size
        bool operator==(const Key&) const = default;
    };
    static std::mutex lock;
    static Key key{};
    static Mode mode{};
    const Settings& s = Get();
    Key now{s.width, s.height, MonitorFromWindow(static_cast<HWND>(Window()), MONITOR_DEFAULTTOPRIMARY), s.display_mode};
    std::lock_guard<std::mutex> guard(lock);
    if (!(now == key) || !mode.height) {
        key = now;
        mode = Output();
    }
    return mode;
}

// asked per frame and per HUD quad: CachedOutput costs a monitor lookup, the registry only on a change
bool Widescreen() {
    Mode m = CachedOutput();
    return m.width * 2 >= m.height * 3;  // 3:2 or wider
}

// LOCAL (PON): a window's internal resolution follows its client height (it was the settings' 1280x720 whatever the size, so a
// maximised window drew 720p stretched). A size still being dragged is not followed until it has stood still for 250 ms: every
// change remakes all render targets.
static uint32_t WindowHeightSettled() {
    static std::atomic<uint32_t> settled{0}, last{0};
    static std::atomic<ULONGLONG> since{0};
    RECT r{};
    HWND w = static_cast<HWND>(Window());
    if (!w || !GetClientRect(w, &r) || r.bottom <= 0 || IsIconic(w)) return settled.load();
    uint32_t h = uint32_t(r.bottom);
    ULONGLONG now = GetTickCount64();
    if (h != last.load()) { last = h; since = now; }
    if (!settled.load() || now - since.load() >= 250) settled = h;
    return settled.load();
}

float RenderScale(uint32_t guest_height) {
    uint32_t oh = CachedOutput().height;
    if (Get().display_mode == DisplayMode::Windowed)
        if (uint32_t wh = WindowHeightSettled()) oh = wh;
    float h = oh * (Get().render_percent / 100.0f);
    return guest_height ? std::max(h / guest_height, 0.1f) : 1.0f;
}

}  // namespace app

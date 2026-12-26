// LOCAL (ETM): the built-in launcher, shown before the game starts: Play, the looks and the settings in settings.toml.
// LOCAL (PON): rebuilt to the Path of Neo Remastered launcher design (left column with the name, Look, Play; tabs; rows;
// a preview; the prompts bar; the first-start disc screens; the in-game version over the running game). Controller
// first, keyboard and mouse too. All drawing is its own (Dear ImGui draw lists); the pictures are original drawings and
// the fonts are free ones, built in (src/launcher/art.cpp). Rows come from tables: launcher_api.h.
// Switches: ETM_NO_LAUNCHER=1 (skip), ETM_LAUNCHER_FOCUS=0 (do not push the game window to the front after Play).
// Tests (never save, never start the game): ETM_LAUNCHER_SIZE=WxH (client size, not maximised, not activated),
// ETM_LAUNCHER_SCRIPT="t:cmd,..." (seconds:command, see the script reader), ETM_LAUNCHER_SHOT=<dir> (shot=<name> writes
// <dir>\<name>.png), ETM_LAUNCHER_FIRST=1 (as if no game was found), ETM_LAUNCHER_DROP=<file> (as if dropped).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <shellapi.h>
#include <commdlg.h>
#include <oleidl.h>
#include <ole2.h>
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#include <wrl/client.h>
#include <wincodec.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <imgui.h>
#include <backends/imgui_impl_dx11.h>
#include <backends/imgui_impl_win32.h>

#include "app/app.h"
#include "app/game_setup.h"
#include "app/gpu_caps.h"  // LOCAL (PON): DLSS / FSR support without starting the game
#include "app/launcher_music.h"
#include "app/launcher_api.h"
#include "app/launcher_pad.h"  // LOCAL (PON): the controller drawing
#include "app/launcher_mp.h"  // LOCAL (PON): the Multiplayer page
#include "app/launcher_lobby.h"   // LOCAL (PON) agent/launcher2
#include "app/launcher_online.h"  // LOCAL (PON) agent/launcher2: the Online and Local co-op screens
#include "app/coop_settings.h"  // LOCAL (PON) agent/netroom: the online session's locked gameplay settings (F1)
#include "audio/audio.h"
#include "core/input.h"
#include "core/log.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

using Microsoft::WRL::ComPtr;

namespace app {

bool g_quit_game = false;  // LOCAL (PON)

// LOCAL (PON): pictures from the player's own game (launcher_gameart.cpp)
struct GameImage {
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;
};
std::map<std::string, GameImage> LoadGameArt(const std::filesystem::path& game, const std::vector<std::pair<std::string, std::string>>& wanted);

// ---------------------------------------------------------------- the row tables (launcher_api.h)

namespace launcher {

struct Blob {  // src/launcher/art.cpp
    const char* name;
    const unsigned char* data;
    size_t size;
};
extern const Blob kArt[];
extern const size_t kArtCount;

namespace {
struct Registry {
    std::vector<std::pair<std::string, Row>> rows;
    std::vector<std::function<void(bool, std::vector<std::string>&)>> validators;
    std::vector<std::function<void()>> resetters;
};
// One registry per process: the game code can be a separate module with its own copy of this file, so the first copy
// to be asked publishes its address in the environment and the others use it (same source, same layout).
Registry& Reg() {
    static Registry* r = [] {
        char text[40];
        if (GetEnvironmentVariableA("ETM_LAUNCHER_REG", text, sizeof(text)) && text[0])
            return reinterpret_cast<Registry*>(std::strtoull(text, nullptr, 16));
        Registry* fresh = new Registry;
        std::snprintf(text, sizeof(text), "%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(fresh)));
        SetEnvironmentVariableA("ETM_LAUNCHER_REG", text);
        return fresh;
    }();
    return *r;
}
bool* FlagKey(const char* key) {
    for (const Option& o : kGame.options)
        if (o.flag && !std::strcmp(o.key, key)) return o.flag;
    return nullptr;
}
Row MakeRow(const char* label, const char* help, std::function<std::string()> show, std::function<void(int)> step) {
    Row r;
    r.label = label;
    r.help = help;
    r.show = std::move(show);
    r.step = std::move(step);
    return r;
}
}  // namespace

uint32_t* ValueKey(const char* key) {
    for (const Option& o : kGame.options)
        if (o.value && !std::strcmp(o.key, key)) return o.value;
    return nullptr;
}

Row Toggle(const char* label, bool* v, const char* help) {
    if (!v) return Info(label, [] { return std::string("n/a"); }, help);
    Row r = MakeRow(label, help, [v] { return std::string(*v ? "On" : "Off"); }, [v](int) { *v = !*v; });
    r.toggle = true;
    return r;
}
Row ToggleKey(const char* label, const char* key, const char* help) { return Toggle(label, FlagKey(key), help); }

Row Steps(const char* label, uint32_t* v, std::vector<uint32_t> steps, std::function<std::string(uint32_t)> show,
          const char* help) {
    if (!v || steps.empty()) return Info(label, [] { return std::string("n/a"); }, help);
    std::sort(steps.begin(), steps.end());
    Row r = MakeRow(label, help, [v, show] { return show(*v); }, [v, steps](int dir) {
        if (dir > 0) {
            auto it = std::upper_bound(steps.begin(), steps.end(), *v);
            *v = it == steps.end() ? steps.back() : *it;
        } else {
            auto it = std::lower_bound(steps.begin(), steps.end(), *v);
            *v = it == steps.begin() ? steps.front() : *(it - 1);
        }
    });
    // LOCAL (PON): the dropdown
    r.list = [steps, show] {
        std::vector<std::string> out;
        for (uint32_t x : steps) out.push_back(show(x));
        return out;
    };
    r.list_cur = [v, steps] {
        auto it = std::lower_bound(steps.begin(), steps.end(), *v);
        if (it == steps.end()) return int(steps.size()) - 1;
        if (*it != *v && it != steps.begin()) --it;
        return int(it - steps.begin());
    };
    r.list_set = [v, steps](int i) { *v = steps[std::clamp(i, 0, int(steps.size()) - 1)]; };
    return r;
}
Row StepsKey(const char* label, const char* key, std::vector<uint32_t> steps, std::function<std::string(uint32_t)> show,
             const char* help) {
    return Steps(label, ValueKey(key), std::move(steps), std::move(show), help);
}
Row Choice(const char* label, uint32_t* v, std::vector<const char*> names, const char* help) {
    if (!v || names.empty()) return Info(label, [] { return std::string("n/a"); }, help);
    uint32_t n = uint32_t(names.size());
    Row r = MakeRow(label, help, [v, names, n] { return std::string(names[*v % n]); }, [v, n](int dir) {
        const uint32_t i = *v % n;
        *v = n == 2 ? 1 - i : dir > 0 ? std::min(i + 1, n - 1) : (i ? i - 1 : 0);
    });
    // LOCAL (PON): the dropdown
    r.list = [names] { return std::vector<std::string>(names.begin(), names.end()); };
    r.list_cur = [v, n] { return int(*v % n); };
    r.list_set = [v, n](int i) { *v = uint32_t(std::clamp(i, 0, int(n) - 1)); };
    return r;
}
Row Slider(const char* label, uint32_t* v, uint32_t from, uint32_t to, uint32_t by, const char* unit, const char* help) {
    Row r = Steps(label, v, Range(from, to, by), [unit](uint32_t x) { return std::to_string(x) + unit; }, help);
    if (v) r.fill = [v, from, to] { return to > from ? std::clamp(float(int(*v) - int(from)) / float(to - from), 0.0f, 1.0f) : 0.0f; };
    return r;
}
Row Info(const char* label, std::function<std::string()> show, const char* help) {
    Row r = MakeRow(label, help, std::move(show), [](int) {});
    r.info = true;
    return r;
}
Row Action(const char* label, const char* caption, std::function<void()> run, const char* help) {
    Row r = MakeRow(label, help, [caption] { return std::string(caption); }, [run](int) { run(); });
    r.action = true;
    return r;
}
Row Bind(const char* label, std::function<std::string()> show, std::function<void(int)> set, const char* help) {
    Row r = MakeRow(label, help, std::move(show), [](int) {});
    r.bind = std::move(set);
    return r;
}
Row Soon(const char* label, const char* gloss, const char* help) {
    Row r = Info(label, [] { return std::string("Coming soon"); }, help);
    r.gloss = gloss;
    r.soon = true;
    return r;
}
std::vector<uint32_t> Range(uint32_t from, uint32_t to, uint32_t by) {
    std::vector<uint32_t> r;
    for (uint32_t v = from; v <= to && by; v += by) r.push_back(v);
    return r;
}
std::string Percent(uint32_t v) { return std::to_string(v) + "%"; }

void AddRow(const char* page, Row row) { Reg().rows.emplace_back(page, std::move(row)); }
void AddValidator(std::function<void(bool, std::vector<std::string>&)> check) { Reg().validators.push_back(std::move(check)); }
void AddResetter(std::function<void()> reset) { Reg().resetters.push_back(std::move(reset)); }

}  // namespace launcher

namespace {

using launcher::Row;
namespace fs = std::filesystem;

bool g_dummy_flag = false;
uint32_t g_dummy_value = 0;
bool& F(const char* key) {
    for (const Option& o : kGame.options)
        if (o.flag && !std::strcmp(o.key, key)) return *o.flag;
    return g_dummy_flag;
}
uint32_t& V(const char* key) {
    for (const Option& o : kGame.options)
        if (o.value && !std::strcmp(o.key, key)) return *o.value;
    return g_dummy_value;
}
Row With(Row r, const char* gloss) {
    r.gloss = gloss;
    return r;
}
// LOCAL (PON): a dropdown over chosen values only (the ones this card supports): get / set the value, names in order
Row Pick(const char* label, std::vector<std::pair<uint32_t, std::string>> opts, std::function<uint32_t()> get,
         std::function<void(uint32_t)> set, const char* help) {
    auto cur = [opts, get] {
        const uint32_t v = get();
        for (size_t i = 0; i < opts.size(); i++)
            if (opts[i].first == v) return int(i);
        return 0;
    };
    Row r = launcher::Info(label, [] { return std::string(); }, help);
    r.info = false;
    r.show = [opts, cur] { return opts.empty() ? std::string("n/a") : opts[size_t(cur())].second; };
    r.step = [opts, cur, set](int dir) {
        if (opts.empty()) return;
        const int i = std::clamp(cur() + (dir > 0 ? 1 : -1), 0, int(opts.size()) - 1);
        set(opts[size_t(i)].first);
    };
    r.list = [opts] {
        std::vector<std::string> out;
        for (auto& o : opts) out.push_back(o.second);
        return out;
    };
    r.list_cur = cur;
    r.list_set = [opts, set](int i) {
        if (!opts.empty()) set(opts[size_t(std::clamp(i, 0, int(opts.size()) - 1))].first);
    };
    return r;
}
// LOCAL (PON): the upscaler's render scale (DLSS: the SDK's optimal size per mode; FSR 3.1's ratios)
float UpscaleScale(uint32_t u) {
    static const float k[] = {1.0f, 1.0f, 0.667f, 0.58f, 0.5f, 0.333f, 1.0f, 1.0f / 1.5f, 1.0f / 1.7f, 0.5f};
    return u < std::size(k) ? k[u] : 1.0f;
}
const char* const kUpscalerNames[] = {"Off (native)", "NVIDIA DLAA", "DLSS Quality", "DLSS Balanced", "DLSS Performance",
                                      "DLSS Ultra Performance", "AMD FSR Native AA", "FSR Quality", "FSR Balanced", "FSR Performance"};

// ---------------------------------------------------------------- the machine

struct Monitor {
    uint32_t width = 1920, height = 1080, hz = 0;
    std::string shape = "16:9";
};
Monitor g_monitor;
std::string g_gpu = "Graphics card";

Monitor ReadMonitor(HWND hwnd) {
    Monitor m;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!std::getenv("PON_TEST_SCREEN") && GetMonitorInfoW(mon, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) {  // LOCAL (PON)
        m.width = std::max<uint32_t>(dm.dmPelsWidth, 1);
        m.height = std::max<uint32_t>(dm.dmPelsHeight, 1);
        m.hz = dm.dmDisplayFrequency;
    } else {
        Mode d = Desktop();
        m.width = std::max(d.width, 1u);
        m.height = std::max(d.height, 1u);
    }
    const double r = double(m.width) / m.height;
    m.shape = r >= 3.2 ? "32:9" : r >= 2.2 ? "21:9" : r >= 1.7 ? "16:9" : r >= 1.55 ? "16:10" : r >= 1.45 ? "3:2" : "4:3";
    return m;
}

std::string ReadGpu(ID3D11Device* device) {
    ComPtr<IDXGIDevice> dx;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC d{};
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dx))) || FAILED(dx->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&d))) return "Graphics card";
    char u[256] = {};
    WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, u, sizeof(u), nullptr, nullptr);
    std::string s = u;
    for (const char* cut : {"NVIDIA ", "AMD ", "Intel(R) ", "(TM)"})
        if (size_t at = s.find(cut); at != std::string::npos) s.erase(at, std::strlen(cut));
    return s.empty() ? "Graphics card" : s;
}

// ---------------------------------------------------------------- looks (the design's Original, Remastered, Ultra)

enum Look { kOriginal, kRemastered, kUltra, kLooks };
const char* kLookName[] = {"Original", "Remastered", "Ultra", "Custom"};

struct LookValues {
    uint32_t render, aniso, dof, bloom, ssao, sharpen;
    bool aa, textures;
};
LookValues Of(Look l) {
    const uint32_t height = std::max(Desktop().height, 480u);
    switch (l) {
        case kOriginal: return {(480 * 100 + height / 2) / height, 0, 2, 0, 0, 0, false, false};
        case kUltra: return {150, 16, 0, 100, 50, 50, true, true};  // LOCAL (PON): depth of field off (the user)
        default: return {100, 16, 0, 30, 50, 30, true, true};
    }
}
uint32_t* Dof() { return launcher::ValueKey("depth_of_field"); }
void Apply(Look l) {
    const LookValues v = Of(l);
    Settings& s = Get();
    s.render_percent = v.render;
    s.aniso = v.aniso;
    if (uint32_t* d = Dof()) *d = v.dof;
    s.fx_bloom = v.bloom;
    s.fx_ssao = v.ssao;
    s.fx_sharpen = v.sharpen;
    s.fx_antialiasing = v.aa;
    s.custom_textures = v.textures;
}
// the rows a look sets that now differ from it (labels as on the Graphics page)
std::vector<std::string> Differences(Look l) {
    const LookValues v = Of(l);
    const Settings& s = Get();
    std::vector<std::string> d;
    if (s.render_percent != v.render) d.push_back("Render resolution");
    if (s.aniso != v.aniso) d.push_back("Texture filtering");
    if (s.custom_textures != v.textures) d.push_back("HD textures");
    if (Dof() && *Dof() != v.dof) d.push_back("Depth of field");
    if (s.fx_bloom != v.bloom) d.push_back("Bloom");
    if (s.fx_ssao != v.ssao) d.push_back("Ambient occlusion");
    if (s.fx_antialiasing != v.aa) d.push_back("Anti-aliasing");
    if (s.fx_sharpen != v.sharpen) d.push_back("Sharpening");
    return d;
}

// ---------------------------------------------------------------- validation

// notes with no row of their own; with fix, also corrects what the game cannot use
void Validate(bool fix, std::vector<std::string>& notes) {
    Settings& s = Get();
    auto note = [&](const char* t) { notes.push_back(t); };
    if (s.render_percent < 25 || s.render_percent > 200) {
        note("Render resolution is outside 25% to 200%: it will be limited.");
        if (fix) s.render_percent = std::clamp(s.render_percent, 25u, 200u);
    }
    if (s.fps_cap < 20 || s.fps_cap > 60) {  // LOCAL (PON): 60 is the most (settings.cpp does the same on load)
        note("Frame rate cap is not usable: it will be set to 60.");
        if (fix) s.fps_cap = 60;
    }
    if ((s.width == 0) != (s.height == 0)) {
        note("Resolution has only one side set: the desktop size will be used.");
        if (fix) s.width = s.height = 0;
    }
    if (s.aniso != 0 && s.aniso != 2 && s.aniso != 4 && s.aniso != 8 && s.aniso != 16) {
        note("Texture filtering must be Original, 2x, 4x, 8x or 16x: it will be set to 16x.");
        if (fix) s.aniso = 16;
    }
    if (s.audio_output > audio::kOutputMono) {
        note("Speakers setting is unknown: Auto will be used.");
        if (fix) s.audio_output = audio::kOutputAuto;
    }
    for (auto& v : launcher::Reg().validators) v(fix, notes);
}

std::string EffectWarn(bool on) {
    return on && Get().renderer != Renderer::D3D12 ? "Needs Direct3D 12 (Renderer, below); ignored with this renderer" : "";
}

bool HaveTexturePack() {
    std::error_code ec;
    const fs::path dir = ExeDir() / L"textures" / L"replacement";
    if (!fs::is_directory(dir, ec)) return false;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        if (it->is_regular_file(ec)) return true;
    return false;
}
bool g_have_pack = false;

// ---------------------------------------------------------------- saves and notes

std::string g_note;  // the line under the buttons
double g_note_at = -100;
bool g_dirty = false;  // LOCAL (PON) agent/launcher3: a change not saved yet (every such change says "Not saved yet")
void Note(const std::string& t) {
    if (t.find("Not saved yet") != std::string::npos) g_dirty = true;
    g_note = t;
    g_note_at = ImGui::GetTime();
}

fs::path SavesDir() { return ExeDir() / L"hdd" / L"E" / L"UDATA"; }
struct SaveInfo {
    std::string name, when;
};
std::vector<SaveInfo> g_saves;
std::vector<SaveInfo> ReadSaves() {
    std::vector<SaveInfo> out;
    std::error_code ec;
    for (auto& title : fs::directory_iterator(SavesDir(), ec)) {
        if (!title.is_directory(ec)) continue;
        for (auto& save : fs::directory_iterator(title.path(), ec)) {
            if (!save.is_directory(ec)) continue;
            SaveInfo s;
            fs::file_time_type newest{};
            for (auto& f : fs::directory_iterator(save.path(), ec)) {
                if (f.path().filename() == L"SaveMeta.xbx" || f.path().filename() == L"SaveImage.xbx") continue;
                if (s.name.empty()) s.name = PathText(f.path().filename());
                newest = std::max(newest, f.last_write_time(ec));
            }
            if (s.name.empty()) continue;
            const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(newest);
            const std::time_t t = std::chrono::system_clock::to_time_t(sys);
            std::tm tm{};
            localtime_s(&tm, &t);
            char when[64];
            std::strftime(when, sizeof when, "%d %b %Y, %H:%M", &tm);
            s.when = when;
            out.push_back(s);
        }
    }
    std::sort(out.begin(), out.end(), [](const SaveInfo& a, const SaveInfo& b) { return a.name < b.name; });
    return out;
}

// LOCAL (PON): previews for the Graphics page from the player's own game (app/main.cpp, --make-previews): the game is started
// in a window of its own, plays the start of a new game by itself on its own save drive (hdd19, made new each time; the
// player's saves are never touched), with no controller of the player's opened, and writes launcher_art\pv_*.jpg
std::atomic<bool> g_pv_busy{false}, g_pv_finished{false};
std::atomic<int> g_pv_step{0};
std::thread g_pv_thread;
void ForgetPreviews();  // below: the pictures already read are read again
constexpr int kPreviewInstance = 19;
constexpr int kPreviewScenes = 5;
// one scene's run: the game in a window of its own, in a level the warp picks (PON_WARP); waits for it, 4 minutes at most
void RunPreviewScene(int idx, const char* scene, const char* warp, bool extras) {
    std::error_code ec;
    fs::remove_all(ExeDir() / (L"hdd" + std::to_wstring(kPreviewInstance)), ec);
    std::vector<std::wstring> env;
    for (wchar_t* e = GetEnvironmentStringsW(); e && *e; e += wcslen(e) + 1) {
        const std::wstring v = e;
        bool drop = false;
        for (const wchar_t* k : {L"XBE_PAD_SCRIPT=", L"ETM_TEXTURE_REPLACE=", L"PON_WARP=", L"PON_PV_", L"PON_GOD=", L"ETM_PAD_FAKE=", L"XBE_MUTE=", L"XBE_BACKGROUND=", L"ETM_NO_LAUNCHER="})
            if (_wcsnicmp(v.c_str(), k, wcslen(k)) == 0) drop = true;
        if (!drop) env.push_back(v);
    }
    auto W = [](const char* a) { return std::wstring(a, a + std::strlen(a)); };
    env.push_back(L"ETM_PAD_FAKE=xbox");
    env.push_back(L"XBE_MUTE=1");
    env.push_back(L"XBE_BACKGROUND=1");
    env.push_back(L"ETM_NO_LAUNCHER=1");
    env.push_back(L"PON_GOD=1");
    {  // the pill choice of the first level (left picks one, A takes it), then A now and then for the prompts; repeated, as the cutscenes before it are not the same length each time
        std::wstring pad;
        for (int tt = 30; tt < 60; tt += 5) pad += (pad.empty() ? L"" : L",") + std::to_wstring(tt) + L":left:0.4," + std::to_wstring(tt + 2) + L":a:0.4";
        // the tutorial fight (x, y, left, a) until the office, where the ceiling lights are, comes after it
        for (int tt = 62; tt <= 500; tt += 4)
            pad += L"," + std::to_wstring(tt) + L":x:0.2," + std::to_wstring(tt + 1) + L":y:0.2," + std::to_wstring(tt + 2) + L":left:0.3," + std::to_wstring(tt + 3) + L":a:0.2";
        env.push_back(L"XBE_PAD_SCRIPT=" + pad);
    }
    env.push_back(L"PON_WARP=" + W(warp));
    env.push_back(L"PON_PV_SCENE=" + W(scene));
    env.push_back(L"PON_PV_IDX=" + std::to_wstring(idx));
    env.push_back(std::wstring(L"PON_PV_EXTRAS=") + (extras ? L"1" : L"0"));
    std::wstring block;
    for (const std::wstring& v : env) block += v + L'\0';
    block += L'\0';
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --make-previews --instance " + std::to_wstring(kPreviewInstance);
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT, block.data(), ExeDir().c_str(), &si, &pi)) {
        LOGR("launcher: preview scene %s could not start", scene);
        return;
    }
    LOGR("launcher: preview scene %s (warp %s), pid %lu", scene, warp, pi.dwProcessId);
    if (WaitForSingleObject(pi.hProcess, extras ? 540000 : 240000) != WAIT_OBJECT_0) {
        LOGR("launcher: preview scene %s took too long, closed", scene);
        TerminateProcess(pi.hProcess, 1);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}
// LOCAL (PON): previews for the Graphics and Display pages from the player's own game (app/main.cpp, --make-previews): the
// game is started once per scene in a window of its own, warped to a level that shows the effects, muted, with a simulated
// pad (the player's own is never opened) on its own save drive, and writes launcher_art\pv_*.jpg
void MakePreviews() {
    if (g_pv_busy) {
        Note("Previews are being made: the game window closes when they are done");
        return;
    }
    if (g_pv_thread.joinable()) g_pv_thread.join();
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(ExeDir() / L"launcher_art", ec)) {  // the old ones go: a failed run must not leave stale ones looking fresh
        const std::string n = e.path().filename().string();
        if (n.rfind("pv_", 0) == 0) fs::remove(e.path(), ec);
    }
    g_pv_busy = true;
    g_pv_finished = false;
    g_pv_step = 0;
    g_pv_thread = std::thread([] {
        static const struct {
            const char *scene, *warp;
        } scenes[kPreviewScenes] = {{"office", "3:0"}, {"chinatown", "10:2"}, {"station", "8:1"}, {"scaffold", "4:1"}, {"hotel", "6:0"}};
        for (int i = 0; i < kPreviewScenes; i++) {
            g_pv_step = i + 1;
            RunPreviewScene(i, scenes[i].scene, scenes[i].warp, i == 0);
        }
        PreviewsFinish();
        g_pv_busy = false;
        g_pv_finished = true;
    });
    LOGR("launcher: making previews, %d scenes", kPreviewScenes);
    Note("Making previews: the game opens in a window five times, about a minute each");
}
// true while the previews are being made; notices the end
bool MakingPreviewsNow() {
    if (g_pv_busy) return true;
    if (g_pv_finished.exchange(false)) {
        if (g_pv_thread.joinable()) g_pv_thread.join();
        ForgetPreviews();
        LOGR("launcher: previews run ended");
        Note("Previews made from your game");
    }
    return false;
}

void BackUpSaves() {
    std::error_code ec;
    if (!fs::exists(SavesDir(), ec)) {
        Note("There are no saves to back up yet");
        return;
    }
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char name[64];
    std::strftime(name, sizeof name, "saves %Y-%m-%d %H%M%S", &tm);
    const fs::path to = ExeDir() / L"backups" / name;
    fs::create_directories(to, ec);
    fs::copy(SavesDir(), to, fs::copy_options::recursive, ec);
    Note(ec ? "The backup failed: " + ec.message() : "Saves backed up to backups\\" + std::string(name));
    LOGR("launcher: saves backup to %s: %s", PathText(to).c_str(), ec ? ec.message().c_str() : "ok");
}

void OpenFolder(const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// ---------------------------------------------------------------- pages

struct Page {
    std::string name;
    std::vector<Row> rows;
};

std::string Sized(uint32_t w, uint32_t h) { return std::to_string(w) + "x" + std::to_string(h); }

std::vector<std::pair<uint32_t, uint32_t>> Modes() {
    std::vector<std::pair<uint32_t, uint32_t>> m;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsW(nullptr, i, &dm); i++)
        if (dm.dmPelsWidth >= 800 && dm.dmPelsHeight >= 600) m.emplace_back(dm.dmPelsWidth, dm.dmPelsHeight);
    std::sort(m.begin(), m.end(), [](auto& a, auto& b) { return a.first * a.second < b.first * b.second; });
    // LOCAL (PON): the common sizes too, every one this screen can show (its largest mode), named in ResName()
    uint32_t mw = 0, mh = 0;
    for (auto& [w, h] : m) mw = std::max(mw, w), mh = std::max(mh, h);
    static const std::pair<uint32_t, uint32_t> common[] = {{1280, 720}, {1366, 768}, {1600, 900}, {1920, 1080}, {2560, 1080}, {2560, 1440},
                                                            {3440, 1440}, {3840, 1600}, {3840, 2160}, {5120, 1440}, {5120, 2160}, {7680, 4320}};
    for (auto& c : common)
        if (c.first <= mw && c.second <= mh) m.push_back(c);
    std::sort(m.begin(), m.end(), [](auto& a, auto& b) { return a.first * a.second < b.first * b.second; });
    m.erase(std::unique(m.begin(), m.end()), m.end());
    return m;
}
// LOCAL (PON): what a size is called, short, for the Resolution row ("1920x1080 \xC2\xB7 1080p")
std::string ResName(uint32_t w, uint32_t h) {
    struct N { uint32_t w, h; const char* n; };
    static const N names[] = {{1280, 720, "720p"}, {1366, 768, "768p"}, {1600, 900, "900p"}, {1920, 1080, "1080p"}, {2560, 1080, "UW 1080p"},
                              {2560, 1440, "1440p"}, {3440, 1440, "UW 1440p"}, {3840, 1600, "UW 1600p"}, {3840, 2160, "4K"},
                              {5120, 1440, "SUW 1440p"}, {5120, 2160, "5K2K"}, {7680, 4320, "8K"}, {1920, 1200, "1200p"}, {2560, 1600, "1600p"}};
    for (const N& n : names)
        if (n.w == w && n.h == h) return Sized(w, h) + " \xC2\xB7 " + n.n;
    return Sized(w, h);
}

// LOCAL (PON): what Auto resolution comes to on this screen
std::string AutoRes() {
    const Mode o = OutputFor({g_monitor.width, g_monitor.height}, 0, 0, Get().display_mode);
    return ResName(o.width, o.height);
}

// LOCAL (PON) agent/launcher3: the co-op page is in BETA. Its name in the code is "Multiplayer" (launcher_mp.cpp, the co-op
// branches) or "Co-op & Online" (launcher_beta.cpp); the player always sees "Co-op & Online" with a BETA tag.
bool BetaPage(const std::string& name) { return name == "Multiplayer" || name == "Co-op & Online"; }
std::string ShownPage(const std::string& name) { return BetaPage(name) ? std::string("Co-op & Online") : name; }

bool g_credits = false;
int g_open_disc = 0;  // 1: the disc screen asked for (Help page), 2: a check of the game in use

std::vector<Page> Pages(bool in_game) {
    Settings& s = Get();
    using namespace launcher;
    if (s.renderer == Renderer::D3D11) s.renderer = Renderer::D3D12;  // LOCAL (PON): Direct3D 12 only (no renderer row)
    std::vector<Page> pages{{"Feature set", {}}, {"Display", {}}, {"Graphics", {}}, {"Upscaling", {}}, {"Controls", {}}, {"Audio", {}},
                            {"Game", {}},        {"Multiplayer", {}} /* LOCAL (PON): launcher_mp.cpp */, {"Saves", {}},   {"Packs", {}},    {"Help", {}}};
    auto at = [&](const char* name) -> std::vector<Row>& {
        for (Page& p : pages)
            if (p.name == name) return p.rows;
        pages.insert(pages.end() - 1, Page{name, {}});
        return (pages.end() - 2)->rows;
    };
    {  // LOCAL (PON) agent/launcher3: Feature set, what this version adds (read only); the value is a key chip, NEW or BETA.
       // Every line is something the build really does (quick save / load is not built, so it is not listed).
        auto& f = at("Feature set");
        auto feat = [&](const char* label, const char* chip, const char* help, const char* head = "") {
            Row r = Info(label, [chip] { return std::string(chip); }, help);
            r.head = head;
            f.push_back(r);
        };
        feat("Smooth 60 fps motion, low input lag", "NEW", "The game thinks 30 times a second; Smooth motion draws every frame in between with the scene moved on, so 60 fps looks like 60. Each frame starts as late as it can and reads your controller then, and NVIDIA Reflex keeps the delay low.", "Smooth and responsive");
        feat("Shaders pre-built, no stutter", "NEW", "Every shader the game uses is compiled ahead and kept in shadercache beside the game, so new rooms and effects never stall the picture the first time you see them.");
        feat("FMV films paced at their own rate", "NEW", "The pre-rendered films are shown on an even schedule at the speed they were made for, with no judder, whatever your frame rate or screen refresh.");
        feat("Cutscenes held at their own 30 fps", "", "The in-engine cutscenes play at the speed they were made for, with or without frame generation.");
        feat("Storm weather on the final levels", "NEW", "Deep layers of rain, splashes, wet streets that reflect, drifting mist and lightning on the last levels and wherever the game rains. On by default; Weather on the Graphics page.", "Picture");
        feat("DLSS 4, DLAA and AMD FSR 3.1 upscaling", "NEW", "NVIDIA DLSS Super Resolution and DLAA on RTX cards, or AMD FSR 3.1 on any card, with the HUD and text kept sharp. Upscaling page.");
        feat("DLSS and FSR frame generation", "F3", "NVIDIA DLSS Frame Generation (2x to 6x on RTX 40 / 50) or AMD FSR frame generation on any card. Upscaling page, F3 while you play.");
        feat("Resolution set for your screen", "NEW", "Auto reads your monitor and draws at its own size and shape, up to 1440 lines: 1080p stays 1080p, a 4K screen gets 1440p, ultrawide stays ultrawide. Display page.");
        feat("Widescreen and ultrawide: 16:9, 21:9, 32:9", "", "The picture follows your screen's shape and shows more of the room at the sides; the health and focus bars stay near the middle. 4:3 like the Xbox if you want it.");
        feat("IMAX fix: cutscenes fill the screen", "H then 1", "Removes the black bars from the in-game cutscenes so they fill a widescreen or ultrawide display. Graphics page, or H then 1 while you play.");
        feat("Original look or remaster in one press", "F6", "F6 while you play switches every remaster effect off (the Xbox look) and back on.");
        feat("Lamp beams, ambient occlusion, bloom and more", "", "Light shafts and light pools (both off by default), ambient occlusion, bloom, depth haze, soft particles, FXAA, sharpening and depth of field, each on its own row of the Graphics page.");
        feat("HD texture pack", "", "Sharper walls, floors and clothes: put the pack in textures\\replacement and HD textures on the Graphics page uses it.");
        feat("HD movie support", "NEW", "Plays the cleaned-up live-action movies when their files are in the hd_movies folder. Without them the disc's movies play.");
        feat("Render resolution 25% to 200%", "", "Above 100% is supersampling: smoother edges. Graphics page.");
        feat("Colour grade and motion blur", "F2", "The films' green Matrix tint or deeper shadows; motion blur when the camera turns quickly (F2 while you play).");
        feat("Skip any cutscene or film", "NEW", "Press Start (Options) to skip a film or an in-engine cutscene and carry on playing.", "Play");
        feat("Unlock everything", "NEW", "Every level, movie, making-of, cheat and extra in the game's own menus, on a copy of your save folder so your real saves stay as they were. Game page.");
        feat("Carry on from your last checkpoint", "NEW", "Continue a saved game from the last checkpoint you reached, not the start of the level. Game page.");
        feat("Controllers with their own button prompts", "", "Xbox, PlayStation and Switch controllers, each shown with its own buttons; a Modern layout (Focus on LB / L1, cover on LT / L2, fire on RT / R2) and keyboard and mouse. Controls page.");
        feat("DualSense haptics and adaptive triggers", "NEW", "Each gun has its own trigger resistance and kick, and punches and hits land in the grips. Other controllers rumble. Controls page.");
        feat("Your own fight music", "", "Put your own tracks in a custom_music folder beside the game, named for the fight they play in (see README).");
        feat("Local co-op: split screen", "BETA", "Two players on one PC, each with their own half of the screen, on two controllers or one controller and the keyboard. LOCAL CO-OP on the main screen.", "Co-op & Online");
        feat("Online co-op with a lobby browser", "PRE-ALPHA", "Pick an open room, host your own, use a friend's code or let Quick match find someone. Each player runs their own copy of the game. Pre-alpha: expect problems while we polish it. ONLINE CO-OP on the main screen.");
        feat("Shortcut menu over the running game", "H", "H opens a small menu in the corner while you play: IMAX, frame rate, motion blur, depth of field, effects. The game keeps running.", "While you play");
        feat("Performance overlay", "F4", "F4 while you play: off, the frame rate, or everything (logic ticks and a frame-time graph).");
        feat("Settings over the game and full screen", "F10 / F11", "F10 opens the settings over the running game; F11 switches full screen. F1 opens this launcher over the game.");
        feat("Your own graphics setups", "", "Keep up to three graphics setups and switch between them. Graphics page, My setups.");
    }
    {  // Display
        auto& d = at("Display");
        d.push_back(Choice("Display mode", reinterpret_cast<uint32_t*>(&s.display_mode), {"Fullscreen", "Borderless", "Windowed"},
                           "Fullscreen (the normal setting) fills your screen at its own video mode, so Alt+Tab stays quick. Borderless looks the same; Windowed is a window you can move and size. F11 switches while you play."));
        static auto modes = Modes();
        Row res;
        res.label = "Resolution";
        res.help = "The picture size in pixels, width x height. 720p = 1280x720 (0.9 million pixels), 1080p Full HD = 1920x1080 (2.1 MP), "
                   "1440p QHD = 2560x1440 (3.7 MP), UW = ultrawide 21:9 (3440x1440 = 5.0 MP), SUW = super ultrawide 32:9, 4K UHD = 3840x2160 (8.3 MP). "
                   "Auto reads your screen and draws at its own size and shape, up to 1440 lines (a 4K screen gets 2560x1440). More pixels look sharper but cost more GPU; only sizes your screen can show are listed.";
        res.show = [] {  // LOCAL (PON): a chosen size in fullscreen / borderless keeps the screen's shape (settings.cpp OutputFor)
            const Settings& s = Get();
            if (!s.width || !s.height) return "Auto \xC2\xB7 " + AutoRes();
            const Mode o = OutputFor({g_monitor.width, g_monitor.height}, s.width, s.height, s.display_mode);
            return ResName(o.width, o.height);
        };
        res.step = [](int dir) {
            Settings& s = Get();
            int n = int(modes.size()) + 1, cur = 0;  // 0 is the desktop
            for (int i = 0; i < int(modes.size()); i++)
                if (modes[i].first == s.width && modes[i].second == s.height) cur = i + 1;
            cur = std::clamp(cur + dir, 0, n - 1);
            s.width = cur ? modes[cur - 1].first : 0;
            s.height = cur ? modes[cur - 1].second : 0;
        };
        res.list = [] {  // LOCAL (PON): the dropdown: the desktop, then every size
            std::vector<std::string> out{"Auto \xC2\xB7 " + AutoRes()};
            for (auto& m : modes) out.push_back(ResName(m.first, m.second));
            return out;
        };
        res.list_cur = [] {
            const Settings& s = Get();
            for (int i = 0; i < int(modes.size()); i++)
                if (modes[i].first == s.width && modes[i].second == s.height) return i + 1;
            return 0;
        };
        res.list_set = [](int i) {
            Settings& s = Get();
            i = std::clamp(i, 0, int(modes.size()));
            s.width = i ? modes[i - 1].first : 0;
            s.height = i ? modes[i - 1].second : 0;
        };
        static std::string screen;  // gloss is a plain pointer
        screen = "your screen: " + Sized(g_monitor.width, g_monitor.height) + " \xC2\xB7 " + g_monitor.shape +
                    (g_monitor.hz ? " \xC2\xB7 " + std::to_string(g_monitor.hz) + " Hz" : std::string());
        res.gloss = screen.c_str();
        res.warn = [] {
            const Settings& s = Get();
            return s.display_mode != DisplayMode::Windowed && s.width && s.height && s.height < g_monitor.height
                       ? std::string("Fullscreen keeps your screen's shape: the picture is drawn with this many lines and stretched to fit")
                       : std::string();
        };
        d.push_back(res);
        d.push_back(With(Choice("Aspect", &s.aspect_mode, {"Auto", "4:3", "16:9", "16:10", "21:9", "32:9"},
                                "Auto follows your screen. Pick a shape to play 4:3 like the original Xbox, or another shape with black bars."),
                         "the shape of the picture"));
        // LOCAL (PON): the user's call, 2026-12-26: 30 or 60 only. 60 is the game's full pace; anything higher only slowed it.
        Row cap = Steps("Frame rate cap", &s.fps_cap, {30, 60}, [](uint32_t v) { return std::to_string(v); },
                        "60 is the game's full pace and the normal setting. 30 keeps the computer cooler and quieter.");
        cap.gloss = "the game's own frames per second";
        cap.warn = [] {
            const Settings& s = Get();
            if (s.vsync && g_monitor.hz && s.fps_cap > g_monitor.hz)
                return "V-sync holds it to your screen's " + std::to_string(g_monitor.hz) + " Hz";
            return std::string();
        };
        d.push_back(cap);
        d.push_back(With(Toggle("V-sync", &s.vsync, "Turn off for a slightly faster response, with some tearing."), "stops the picture tearing"));
        // LOCAL (PON) agent/pace60: src/common/smooth60.cpp
        d.push_back(With(Toggle("Smooth motion", &s.smooth_60,
                                "The game thinks 30 times a second. On, every frame in between shows the scene moved on (no repeated frames), so 60 looks like 60. Off shows each moment twice, as before."),
                         "a new picture every frame"));
        // LOCAL (PON) agent/int: src/game/objsmooth.cpp; takes over from Smooth motion while on (held off in split screen and online)
        d.push_back(With(Toggle("New smooth motion (beta)", &s.engine_smooth,
                                "Moves each character and object as a whole between game steps, so faces and coats stay in one piece. While on it replaces Smooth motion. Needs a frame rate cap above 30."),
                         "keeps faces together"));
    }
    std::optional<Row> fgRow;  // LOCAL (PON): the Frame generation row, built in the Graphics block, shown on the Upscaling page
    {  // Graphics
        auto& g = at("Graphics");
        Row rr = Steps("Render resolution", &s.render_percent, {25, 33, 44, 50, 67, 75, 100, 125, 150, 175, 200}, Percent,
                       "Percent of your screen's height. Above 100% is supersampling: smoother edges, more work for the graphics card.");
        rr.gloss = "picture sharpness";
        rr.warn = [] {
            const double k = Get().render_percent / 100.0;
            return double(g_monitor.width) * g_monitor.height * k * k > 30e6 ? std::string("Very heavy at this screen size; expect a slow frame rate")
                                                                              : std::string();
        };
        g.push_back(rr);
        g.push_back(With(Steps("Texture filtering", &s.aniso, {0, 2, 4, 8, 16},
                               [](uint32_t v) { return v ? std::to_string(v) + "x" : std::string("Original"); },
                               "Floors and walls stay clear into the distance. Costs very little speed."),
                         "keeps slanted floors sharp"));
        Row tex = With(Toggle("HD textures", &s.custom_textures,
                              "Uses the pictures in textures\\replacement beside the game in place of the game's own (Packs page)."),
                       "sharper walls, floors and clothes");
        tex.warn = [] {
            return Get().custom_textures && !g_have_pack ? std::string("No texture pack in textures\\replacement yet; the game's own textures are used")
                                                         : std::string();
        };
        g.push_back(tex);
        if (uint32_t* dof = Dof()) {
            Row r = With(Choice("Depth of field", dof, {"Off", "Light", "Original", "Strong"},
                                "Blurs things far from the camera, like a film lens. Off keeps the whole picture sharp."),
                         "background blur");
            r.warn = [dof] { return EffectWarn(*dof != 2); };
            g.push_back(r);
        }
        g.push_back(With(ToggleKey("IMAX mode", "imax_mode",  // LOCAL (PON)
                                   "Removes the black bars from the in-game cutscenes so they fill the screen. Films keep their shape."),
                         "full-screen cutscenes"));
        g.push_back(With(ToggleKey("Movies fill the screen", "film_fill",  // LOCAL (PON)
                                   "On an ultrawide screen the live-action movies are zoomed to fill it, without stretching."),
                         "ultrawide movies"));
        g.push_back(With(ToggleKey("HD movies", "hd_movies",  // LOCAL (PON)
                                   "Shows the cleaned-up live-action movies when their files are in the hd_movies folder. Without them the disc's movies play."),
                         "remastered films"));
        Row bloom = With(Steps("Bloom", &s.fx_bloom, {0, 30, 60, 100},
                               [](uint32_t v) {
                                   return v == 0 ? std::string("Off") : v <= 30 ? std::string("Soft") : v <= 60 ? std::string("Medium") : std::string("Strong");
                               },
                               "How far bright lights spill into the dark around them."),
                         "glow around lights");
        bloom.warn = [] { return EffectWarn(Get().fx_bloom != 0); };
        g.push_back(bloom);
        Row ao = With(Slider("Ambient occlusion", &s.fx_ssao, 0, 100, 10, "%", "Adds gentle shade where walls, floors and objects meet. 0% is off."),
                      "soft shadows in corners");
        ao.warn = [] { return EffectWarn(Get().fx_ssao != 0); };
        g.push_back(ao);
        // LOCAL (PON): volumetric light from the light sources: the haze in the air (shafts) and where it lands (beams)
        g.push_back(With(Toggle("Light shafts", &s.light_shafts, "Visible beams of dusty light in the air under the ceiling lamps, hidden by anything in front. Off by default."), "beams of light under the lamps"));
        g.push_back(With(Toggle("Light beams", &s.light_beams, "Soft pools of light where the ceiling lamps land on floors and desks. Off by default."), "pools of light on the floor"));
        g.push_back(With(Slider("Light shafts strength", &s.light_shafts_strength, 0, 100, 10, "%", "How bright the haze and pools are."), "light brightness"));
        // LOCAL (PON): distance haze from the scene depth (research\fx_audit.md)
        g.push_back(With(Toggle("Depth haze", &s.depth_haze, "Far buildings and hills fade a little toward the scene's own sky colour; anything near, small rooms, the sky and the HUD stay as they were."), "atmosphere"));
        g.push_back(With(Slider("Depth haze strength", &s.depth_haze_strength, 0, 100, 10, "%", "How strongly distance fades into the haze."), "haze amount"));
        Row aa = With(Toggle("Anti-aliasing", &s.fx_antialiasing, "Cleans up stair-stepped lines on railings and rooftops (FXAA)."),
                      "smooths jagged edges");
        aa.warn = [] { return EffectWarn(Get().fx_antialiasing); };
        g.push_back(aa);
        Row sharp = With(Slider("Sharpening", &s.fx_sharpen, 0, 100, 10, "%", "Brings out texture detail. 0% is off."), "crisper detail");
        sharp.warn = [] { return EffectWarn(Get().fx_sharpen != 0); };
        g.push_back(sharp);
        Row grade = With(Choice("Colour grade", reinterpret_cast<uint32_t*>(&s.fx_colour_grade), {"Original", "Matrix", "Contrast"},
                                "Original keeps the game's colours. Matrix deepens the green where the scene is already green (black and white scenes stay so); Contrast deepens the shadows."),
                         "film-like colour");
        grade.warn = [] { return EffectWarn(Get().fx_colour_grade != ColourGrade::Original); };
        g.push_back(grade);
        Row mb = With(Toggle("Motion blur", &s.motion_blur, "Blur when the camera turns quickly. F2 switches it while you play."),
                      "blur when the camera turns");
        mb.warn = [] { return EffectWarn(Get().motion_blur); };
        g.push_back(mb);
        // LOCAL (PON) agent/int: Direct3D 12 only, no Renderer row (Direct3D 11 is no longer offered; Vulkan stays hidden)
        if (s.renderer != Renderer::D3D12) s.renderer = Renderer::D3D12;
        {  // LOCAL (PON) agent/int: frame generation is NVIDIA DLSS-G or AMD FSR (our old optical-flow one is no longer offered)
            const GpuCaps& caps = Caps();
            std::vector<std::pair<uint32_t, std::string>> o{{0, "Off"}};
            if (caps.dlssg) {
                const uint32_t top = caps.fg_max ? std::min(caps.fg_max + 1, 6u) : 2u;
                for (uint32_t m = 2; m <= top; m++) o.push_back({m, "DLSS " + std::to_string(m) + "x"});
                if (caps.fg_dynamic) o.push_back({7, "DLSS Dynamic"});
            }
            o.push_back({8, "AMD FSR"});
            static char help[900];
            std::snprintf(help, sizeof help,
                          "Draws extra pictures between the game's own: 2x shows one generated frame per real one, 4x three. "
                          "The game still thinks at 30 a second, so it looks smoother but does not react faster. With it on the game makes "
                          "30 frames of its own each second: 2x shows 60. "
                          "Cutscenes and films always run without it, at 60 fps. F3 switches it while you play. "
                          "DLSS needs a GeForce RTX 40 or 50 and only adds frames while the game window is focused; Reflex "
                          "(Upscaling page) keeps the delay low. AMD FSR works on any graphics card.%s",
                          caps.dlssg ? (caps.from_game ? "" : " (DLSS support guessed from the card's name until the game has run once.)")
                                     : " DLSS frame generation is not offered: this card has no DLSS-G.");
            Row fg = Pick("Frame generation", o, [] { return Get().frame_generation ? (Get().fg_kind >= 2 && Get().fg_kind <= 8 ? Get().fg_kind : 8u) : 0u; },
                          [](uint32_t v) {
                              Get().frame_generation = v != 0;
                              if (v) Get().fg_kind = v;
                          },
                          help);
            fg.gloss = "extra frames between the game's own";
            fg.warn = [] {
                return Get().frame_generation && Get().fg_kind >= 2 && Get().fg_kind <= 7 && !Caps().dlssg
                           ? std::string("This card has no DLSS frame generation: AMD FSR is used instead") : std::string();
            };
            fgRow = fg;
        }
        {  // LOCAL (PON): saved graphics setups: three slots keep the look of the game (effects, textures, upscaler, frame generation)
            static uint32_t slot = 1;
            g.push_back(With(Steps("My setups", &slot, {1, 2, 3},
                                   [](uint32_t n) {
                                       const std::string when = ProfileSaved(n);
                                       return "Setup " + std::to_string(n) + (ProfileExists(n) ? "  saved " + when : std::string("  empty"));
                                   },
                                   "Three places to keep your own graphics setup: effects, textures, upscaler, frame generation. "
                                   "Pick one, then Save to keep what is set now, or Load to bring it back. Display, controls and sound are not part of it."),
                             "keep your own settings"));
            g.push_back(Action("Save to this setup", "Save", [] {
                Note(SaveProfile(slot) ? "Saved to setup " + std::to_string(slot) : "Could not save the setup");
            }, "Keeps the graphics settings as they are now in the setup above. Replaces what was there."));
            g.push_back(Action("Load this setup", "Load", [] {
                if (!ProfileExists(slot)) Note("Setup " + std::to_string(slot) + " is empty");
                else if (LoadProfile(slot)) Note("Loaded setup " + std::to_string(slot) + ". Press Save settings to keep it");
                else Note("Could not load the setup");
            }, "Brings the graphics settings back from the setup above. Press Save settings afterwards to keep them."));
        }
        Row pv = MakeRow("Make previews", "Optional: replaces the pictures that came with the port with ones from your own game and screen. The game plays "
                         "by itself in a small window (about seven minutes, sound off, your saves and controller untouched).",
                         [] { return MakingPreviewsNow() ? "Making " + std::to_string(g_pv_step.load()) + " of " + std::to_string(kPreviewScenes) + "..." : std::string("Make"); }, [](int) { MakePreviews(); });
        pv.action = true;
        pv.gloss = "before and after pictures from your game";
        g.push_back(pv);
    }
    {  // LOCAL (PON) agent/int: Upscaling: NVIDIA DLSS / DLAA, AMD FSR 3.1, Reflex
        auto& u = at("Upscaling");
        const GpuCaps& caps = Caps();
        std::vector<std::pair<uint32_t, std::string>> o{{0, kUpscalerNames[0]}};
        if (caps.dlss)
            for (uint32_t i = 1; i <= 5; i++) o.push_back({i, kUpscalerNames[i]});
        for (uint32_t i = 6; i <= 9; i++) o.push_back({i, kUpscalerNames[i]});
        static char help[1200];
        auto make_help = [] {
            const Settings& st = Get();
            const GpuCaps& c = Caps();
            const Mode om = OutputFor({g_monitor.width, g_monitor.height}, st.width, st.height, st.display_mode);
            const uint32_t ow = om.width, oh = om.height;
            const uint32_t u = std::min(st.upscaler, 9u);
            const double k = UpscaleScale(u) * st.render_percent / 100.0;
            char ver[200];
            if (u >= 1 && u <= 5)
                std::snprintf(ver, sizeof ver, "NVIDIA DLSS 4%s%s%s, transformer model (preset %c). ", c.ngx.empty() ? "" : " (", c.ngx.c_str(),
                              c.ngx.empty() ? "" : ")", u == 4 ? 'M' : u == 5 ? 'L' : 'K');
            else if (u >= 6)
                std::snprintf(ver, sizeof ver, "AMD FidelityFX Super Resolution 3.1 (FSR 3.1.6), temporal. ");
            else
                std::snprintf(ver, sizeof ver, "No upscaler: the 3D scene is drawn at the Render resolution (Graphics page). ");
            const char* what = u == 1 ? "DLAA keeps the full size and only cleans the edges (the best picture). "
                             : u == 6 ? "Native AA keeps the full size and only cleans the edges. "
                             : u ? "Draws the 3D scene smaller and rebuilds it to your screen's size; the HUD and text stay sharp. " : "";
            std::snprintf(help, sizeof help,
                          "%s%sWith %s the 3D scene is drawn at %ux%u and shown at %ux%u. This game is light on modern graphics cards, "
                          "so upscaling here is mostly about picture quality; frame generation is the smoothness option.%s",
                          ver, what, kUpscalerNames[u], uint32_t(std::lround(ow * k)), uint32_t(std::lround(oh * k)), ow, oh,
                          c.dlss ? "" : " DLSS and DLAA need an NVIDIA GeForce RTX card.");
        };
        make_help();
        Row up = Pick("Upscaler", o, [] { return std::min(Get().upscaler, 9u); }, [make_help](uint32_t v) {
            Get().upscaler = v;
            make_help();
        }, help);
        up.head = "Upscaling";
        up.gloss = "sharper edges, HUD stays crisp";
        up.show = [o, make_help] {  // the help text follows the screen size and the Render resolution too
            make_help();
            for (auto& p : o)
                if (p.first == std::min(Get().upscaler, 9u)) return p.second;
            return o.front().second;
        };
        up.warn = [] {
            const uint32_t v = Get().upscaler;
            if (v >= 1 && v <= 5 && !Caps().dlss) return std::string("This card has no DLSS: the picture is drawn without an upscaler");
            if (v && Get().render_percent != 100) return std::string("Render resolution (Graphics) is not 100%: the upscaler's size is multiplied by it");
            return std::string();
        };
        u.push_back(up);
        Row sharp = With(Slider("FSR sharpness", &s.fsr_sharpness, 0, 100, 10, "%", "AMD's RCAS sharpening after FSR upscaling. 0% is off; 20% is the default."),
                         "crisper FSR picture");
        sharp.visible = [] { return Get().upscaler >= 6 && Get().upscaler <= 9; };
        u.push_back(sharp);
        if (fgRow) u.push_back(*fgRow);  // frame generation belongs with the upscaler and Reflex
        if (caps.Nvidia()) {
            Row rf = With(Choice("Reflex", &s.reflex, {"Off", "On", "On + Boost"},
                                 "NVIDIA Reflex lowers the delay between your controller and the picture, most of all with DLSS frame "
                                 "generation. On + Boost also keeps the graphics card's clocks up. GeForce cards only."),
                          "lower input delay");
            u.push_back(rf);
        }
    }
    {  // Controls (the key rows come from src/common/keyboard.cpp)
        auto& c = at("Controls");
        // LOCAL (PON): src/game/movement.cpp
        if (launcher::ValueKey("pad_layout"))
            c.push_back(StepsKey("Button layout", "pad_layout", {1, 0},
                                 [](uint32_t v) { return std::string(v ? "Modern" : "Original"); },
                                 "Modern: L1 / LB Focus, L2 / LT take cover and action (R1 / RB does it too), R2 / RT fire. "
                                 "Original: the Xbox layout. The game's button prompts follow it."));
        if (launcher::ValueKey("button_prompts"))  // LOCAL (PON): gpu/pad_glyphs.cpp
            c.push_back(StepsKey("Button prompts", "button_prompts", {0, 1, 2, 3},
                                 [](uint32_t v) { return std::string(v == 1 ? "Xbox" : v == 2 ? "PlayStation" : v == 3 ? "Nintendo" : "Auto"); },
                                 "The buttons shown in tips, tutorials and menus. Auto shows the controller you are playing with: "
                                 "cross, circle, square and triangle on a DualSense or DualShock, B A Y X on a Switch Pro pad."));
        if (FlagKey("pad_generic"))  // LOCAL (PON) agent/prompts: core/input.cpp etm_pad_generic
            c.push_back(With(ToggleKey("Other controllers", "pad_generic",
                                       "Also use generic USB and DirectInput pads (arcade sticks, older PC pads). Xbox pads then go through "
                                       "XInput. PlayStation and Switch pads work either way. Takes effect the next time the game starts."),
                             "generic USB pads"));
        if (launcher::ValueKey("turn_speed"))  // LOCAL (PON)
            c.push_back(StepsKey("Turn speed", "turn_speed", {0, 1, 2},
                                 [](uint32_t v) { return std::string(v == 0 ? "Normal" : v == 1 ? "Fast" : "Very fast"); },
                                 "How fast Neo turns to face where you push the stick while walking or running. Normal is the original."));
        if (uint32_t* hs = launcher::ValueKey("haptic_strength"))  // LOCAL (PON) agent/haptics: src/common/haptics_engine.cpp
            c.push_back(With(Slider("Haptic feedback", hs, 0, 150, 10, "%",
                                    "How hard guns, punches and hits land in your hands. On a DualSense (USB or Bluetooth) every "
                                    "gun has its own trigger resistance and kick on R2, and the grips play HD haptics; other "
                                    "controllers rumble. 0% turns it all off."),
                             "every shot and punch in your hands"));
        if (FlagKey("responsive_movement"))
            c.push_back(ToggleKey("Responsive movement", "responsive_movement",
                                  "Neo follows the stick's direction and how far you push it. Off: the original 8-way feel."));
        if (launcher::ValueKey("pad_rumble"))  // LOCAL (PON) agent/launcher3: the game's vibration, any controller
            c.push_back(With(StepsKey("Vibration", "pad_rumble", {0, 25, 50, 75, 100, 150, 200},
                                      [](uint32_t v) { return v ? std::to_string(v) + "%" : std::string("Off"); },
                                      "How strongly the controller vibrates when the game asks it to: hits, explosions, landings. 100% is "
                                      "the original; Off turns it off, the launcher's small tick as you move included."),
                             "how strong the controller shakes"));
        c.push_back(With(ToggleKey("Keyboard and mouse", "keyboard_mouse", "Play with the keyboard and mouse. A controller always works too."),
                         "play without a controller"));
        auto kbm_off = [] { return !F("keyboard_mouse") ? std::string("Keyboard and mouse is off, so this does nothing") : std::string(); };
        Row look = With(ToggleKey("Mouse look", "mouse_look", "The mouse turns the camera. F9 switches it while you play."), "the mouse turns the camera");
        look.warn = kbm_off;
        c.push_back(look);
        if (uint32_t* sens = launcher::ValueKey("mouse_sensitivity")) {
            Row r = Slider("Mouse sensitivity", sens, 10, 400, 10, "%", "How far the camera turns when you move the mouse.");
            r.warn = kbm_off;
            c.push_back(r);
        }
        Row inv = With(ToggleKey("Invert mouse Y", "mouse_invert_y", "Swaps up and down when you look around with the mouse."), "push up to look down");
        inv.warn = kbm_off;
        c.push_back(inv);
    }
    {  // Audio
        auto& a = at("Audio");
        a.push_back(Slider("Master volume", &s.vol_master, 0, 100, 10, "%", "Turns everything up or down together."));
        a.push_back(Slider("Effects", &s.vol_effects, 0, 100, 10, "%", "Volume of hits, footsteps and explosions."));
        a.push_back(Slider("Music and voices", &s.vol_streams, 0, 100, 10, "%", "Volume of the soundtrack, spoken lines and films."));
        a.push_back(Choice("Speakers", &s.audio_output, {"Auto", "Stereo", "Surround", "Mono"},
                           "Auto follows your Windows speaker setup. Surround needs a 5.1 or 7.1 output."));
        Row music = Toggle("Launcher music", &s.launcher_music, "The music on this screen. M or X on the controller mutes it too.");
        music.visible = [] { return launcher::HaveMusic(); };
        a.push_back(music);
    }
    {  // Game
        auto& g = at("Game");
        g.push_back(ToggleKey("Skip intro logos", "skip_intro", "Goes straight to the main menu when the game starts."));
        g.push_back(Toggle("Launcher animation", &s.launcher_intro, "The launcher's panels slide in when it opens. Any key or click skips it."));  // LOCAL (PON)
        g.push_back(ToggleKey("Keep last checkpoint", "keep_checkpoint",
                              "Carry on from your last checkpoint when you continue a saved game, not the start of the level."));
        if (launcher::ValueKey("language"))
            g.push_back(StepsKey("Language", "language", {0, 1, 4, 5},
                                 [](uint32_t v) { return std::string(v == 1 ? "English" : v == 4 ? "French" : v == 5 ? "Spanish" : "Automatic"); },
                                 "Changes subtitles and menus. Voices are English. Automatic follows Windows. Used at the next start."));
        g.push_back(With(Choice("On-screen stats", &s.stats_overlay, {"Off", "Frame rate", "Everything"},
                                "A frame rate counter, or the full statistics, in the corner of the picture. F4 switches it while you play."),
                         "frame rate in the corner"));
        g.push_back(With(Toggle("Title bar statistics", &s.title_stats, "Frames per second and frame times in the window's title."),
                         "frame rate in the window title"));
    }
    {  // Saves
        auto& e = at("Saves");
        e.push_back(Action("Back up all saves", "Back up", [] { BackUpSaves(); }, "Copies every save to a dated folder in backups beside the game."));
        e.push_back(Action("Saves folder", "Open folder", [] { OpenFolder(SavesDir()); }, "Opens the folder that holds your saves."));
        for (size_t i = 0; i < g_saves.size(); i++) {
            Row r = Info(g_saves[i].name.c_str(), [i] { return i < g_saves.size() ? g_saves[i].when : std::string(); },
                         "Load this save from the game's own menu.");
            if (i == 0) r.head = "Your saves";
            e.push_back(r);
        }
    }
    {  // Packs
        auto& p = at("Packs");
        p.push_back(With(Action("Texture packs folder", "Open folder", [] { OpenFolder(ExeDir() / L"textures" / L"replacement"); },
                                "Put texture packs in this folder: pictures named like the ones in textures\\dumps. HD textures (Graphics) uses them."),
                         "textures\\replacement"));
        p.push_back(With(Toggle("Dump textures", &s.dump_textures, "Saves each texture once to textures\\dumps while you play, for making packs."),
                         "for making packs"));
        p.push_back(Choice("Dump format", &s.texture_dump_format, {"PNG", "DDS"}, "File type for dumped textures."));
    }
    {  // Help
        auto& h = at("Help");
        if (!in_game) {
            h.push_back(Action("Check game files", "Check", [] { g_open_disc = 2; },
                               "Compares every file of your game with the original disc, then gets the game ready. Saves are kept."));
            h.push_back(Action("Change game disc", "Choose", [] { g_open_disc = 1; }, "Choose another disc file for the game."));
        }
        h.push_back(Action("Logs", "Open logs", [] { OpenFolder(ExeDir() / L"logs"); }, "Opens the folder with technical notes about recent sessions. Attach the newest log when you report a problem."));
        h.push_back(Action("Saves folder", "Open folder", [] { OpenFolder(SavesDir()); }, "Opens the folder that holds your saves. Back them up from the Saves page."));  // LOCAL (PON) agent/launcher3
        h.push_back(Action("Game folder", "Open folder", [] { OpenFolder(ExeDir()); }, "Opens the folder with the game and settings.toml."));
        h.push_back(Action("Credits and licences", "View", [] { g_credits = true; }, "The people and open-source tools behind this port."));
        {  // LOCAL (PON) agent/launcher3: the version, said where people look for it when they report a problem
            Row v = Info("Version", [] { return std::string("v") + kVersion; },
                         "Path of Neo Remastered, the version of this port. Both players need the same version for online co-op. Put it in "
                         "any problem report, with the newest log.");
            v.head = "About";
            v.gloss = "built " __DATE__;
            h.push_back(v);
        }
    }
    for (auto& [page, row] : launcher::Reg().rows) at(page.c_str()).push_back(row);
    pages.erase(std::remove_if(pages.begin(), pages.end(), [](const Page& p) { return p.rows.empty(); }), pages.end());
    {  // LOCAL (PON) agent/launcher3: the co-op page (launcher_mp.cpp's "Multiplayer", or launcher_beta.cpp) comes right after Game
        auto co = std::find_if(pages.begin(), pages.end(), [](const Page& p) { return BetaPage(p.name); });
        auto game = std::find_if(pages.begin(), pages.end(), [](const Page& p) { return p.name == "Game"; });
        if (co != pages.end() && game != pages.end() && co != game + 1) {
            Page moved = std::move(*co);
            pages.erase(co);
            game = std::find_if(pages.begin(), pages.end(), [](const Page& p) { return p.name == "Game"; });
            pages.insert(game + 1, std::move(moved));
        }
    }
    return pages;
}

// LOCAL (PON) agent/launcher3: what Reset to defaults goes back to: the settings and every game option (button layout, turn
// speed, unlock everything, the H menu ...) as they were before settings.toml was read (settings.cpp Load calls this once).
// The old Reset only knew a list of rows, so light shafts, beams, depth haze, smooth motion and the game's own rows stayed
// as the player had them.
}  // namespace
namespace defaults3 {
Settings g_default_settings;
std::vector<std::pair<const Option*, uint32_t>> g_default_options;
bool g_defaults_noted = false;
}  // namespace defaults3
void NoteSettingDefaults() {
    using namespace defaults3;
    if (g_defaults_noted) return;
    g_defaults_noted = true;
    g_default_settings = Get();
    for (const Option& o : kGame.options) g_default_options.push_back({&o, o.flag ? uint32_t(*o.flag) : *o.value});
}
namespace {
using namespace defaults3;

void ResetAll() {
    Settings& s = Get();
    if (g_defaults_noted) {
        const std::string music_file = s.launcher_music_file, join_ip = s.join_ip;  // the player's own track and address stay
        s = g_default_settings;
        s.launcher_music_file = music_file, s.join_ip = join_ip;
        for (auto& [o, v] : g_default_options) {
            if (o->flag) *o->flag = v != 0;
            else if (o->value) *o->value = v;
        }
    }
    Apply(kRemastered);
    s.display_mode = DisplayMode::Fullscreen;  // LOCAL (PON)
    s.width = s.height = 0;
    s.aspect_mode = 0;  // LOCAL (PON)
    s.vsync = s.title_stats = true;
    s.frame_generation = s.motion_blur = false;
    s.fx_colour_grade = ColourGrade::Original;
    s.stats_overlay = 0;
    s.launcher_music = true;
    s.launcher_intro = true;  // LOCAL (PON)
    s.fps_cap = 60;
    s.renderer = Renderer::D3D12;  // LOCAL (PON): Direct3D 12 only
    ApplyAutoDefaults();  // LOCAL (PON): DLAA, Reflex + Boost, frame generation off (else FSR Quality)
    s.fsr_sharpness = 20;
    s.dump_textures = false;
    s.texture_dump_format = 0;
    s.audio_output = audio::kOutputAuto;
    s.vol_master = s.vol_effects = s.vol_streams = 100;
    F("keyboard_mouse") = F("mouse_look") = true;
    F("mouse_invert_y") = false;
    V("mouse_sensitivity") = 100;
    if (launcher::ValueKey("pad_rumble")) V("pad_rumble") = 100;  // LOCAL (PON) agent/launcher3
    F("skip_intro") = F("keep_checkpoint") = true;
    V("language") = 0;
    F("imax_mode") = true;  // LOCAL (PON): the default
    F("film_fill") = true;  // LOCAL (PON): the default
    F("hd_movies") = true;  // LOCAL (PON): the default
    for (auto& r : launcher::Reg().resetters) r();
}

// ---------------------------------------------------------------- window, pictures, fonts

struct Gfx {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain> chain;
    ComPtr<ID3D11RenderTargetView> target;

    void MakeTarget() {
        ComPtr<ID3D11Texture2D> back;
        if (SUCCEEDED(chain->GetBuffer(0, IID_PPV_ARGS(&back)))) device->CreateRenderTargetView(back.Get(), nullptr, &target);
    }
    bool Create(HWND hwnd) {
        DXGI_SWAP_CHAIN_DESC d{};
        d.BufferCount = 2;
        d.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.OutputWindow = hwnd;
        d.SampleDesc.Count = 1;
        d.Windowed = TRUE;
        for (D3D_DRIVER_TYPE type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP})
            if (SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d,
                                                        &chain, &device, nullptr, &context))) {
                MakeTarget();
                return true;
            }
        return false;
    }
};

// the back buffer as a PNG (PrintWindow gives white on a D3D11 window): after drawing, before Present
bool SaveBackBuffer(Gfx& gfx, const fs::path& file) {
    ComPtr<ID3D11Texture2D> back, staging;
    if (FAILED(gfx.chain->GetBuffer(0, IID_PPV_ARGS(&back)))) return false;
    D3D11_TEXTURE2D_DESC d{};
    back->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    if (FAILED(gfx.device->CreateTexture2D(&d, nullptr, &staging))) return false;
    gfx.context->CopyResource(staging.Get(), back.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(gfx.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    std::vector<uint8_t> bgra(size_t(d.Width) * d.Height * 4);
    for (UINT y = 0; y < d.Height; y++) {
        const uint8_t* src = static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
        uint8_t* dst = bgra.data() + size_t(y) * d.Width * 4;
        for (UINT x = 0; x < d.Width; x++) {
            dst[x * 4 + 0] = src[x * 4 + 2];
            dst[x * 4 + 1] = src[x * 4 + 1];
            dst[x * 4 + 2] = src[x * 4 + 0];
            dst[x * 4 + 3] = 255;
        }
    }
    gfx.context->Unmap(staging.Get(), 0);
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
           SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(file.c_str(), GENERIC_WRITE)) &&
           SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
           SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) &&
           SUCCEEDED(frame->Initialize(nullptr)) && SUCCEEDED(frame->SetSize(d.Width, d.Height)) &&
           SUCCEEDED(frame->SetPixelFormat(&fmt)) && fmt == GUID_WICPixelFormat32bppBGRA &&
           SUCCEEDED(frame->WritePixels(d.Height, d.Width * 4, UINT(bgra.size()), bgra.data())) && SUCCEEDED(frame->Commit()) &&
           SUCCEEDED(enc->Commit());
}

const launcher::Blob* FindArt(const char* name) {
    for (size_t i = 0; i < launcher::kArtCount; i++)
        if (!std::strcmp(launcher::kArt[i].name, name)) return &launcher::kArt[i];
    return nullptr;
}

struct Picture {
    ComPtr<ID3D11ShaderResourceView> view;
    float w = 0, h = 0;
    mutable uint64_t used = 0;  // LOCAL (PON): the frame it was last asked for
};
std::map<std::string, Picture> g_pictures;
// LOCAL (PON): the textures are held up to this much; past it the least recently shown go (launcher_pics decodes to
// about 550 MB in all). Trimmed only at the start of a frame, never what the last frame asked for.
constexpr size_t kPictureBudget = size_t(128) << 20;
uint64_t g_frame = 1;
size_t g_picture_bytes = 0, g_picture_peak = 0;
unsigned g_picture_loads = 0, g_picture_drops = 0;
double g_frame_load_ms = 0, g_worst_load_ms = 0;  // time spent reading pictures, in one frame
std::map<std::string, bool> g_have_picture;       // HavePic's answers
size_t PictureBytes(const Picture& p) { return p.view ? size_t(p.w) * size_t(p.h) * 4 : 0; }
void DropPreviewPictures() {
    for (auto it = g_pictures.begin(); it != g_pictures.end();) {
        if (it->first.rfind("pv_", 0) != 0) {
            ++it;
            continue;
        }
        g_picture_bytes -= PictureBytes(it->second);
        it = g_pictures.erase(it);
    }
    g_have_picture.clear();
}
bool g_forget_previews = false;
// LOCAL (PON): between frames, when no draw list refers to a texture
void TrimPictures() {
    g_worst_load_ms = std::max(g_worst_load_ms, g_frame_load_ms);
    g_frame_load_ms = 0;
    if (g_forget_previews) g_forget_previews = false, DropPreviewPictures();
    const uint64_t last = g_frame++;
    while (g_picture_bytes > kPictureBudget) {
        auto oldest = g_pictures.end();
        for (auto it = g_pictures.begin(); it != g_pictures.end(); ++it)
            if (it->second.view && it->second.used < last && (oldest == g_pictures.end() || it->second.used < oldest->second.used)) oldest = it;
        if (oldest == g_pictures.end()) break;  // one frame needs more than the budget
        g_picture_bytes -= PictureBytes(oldest->second);
        g_pictures.erase(oldest);
        g_picture_drops++;
    }
}
// LOCAL (PON): a preview file: the player's own (launcher_art, Make previews), else the one that comes with the port
// (launcher_pics, release/launcher_pics in the repository)
fs::path ArtFile(const std::string& file) {
    std::error_code ec;
    const fs::path own = ExeDir() / L"launcher_art" / fs::u8path(file);
    return fs::is_regular_file(own, ec) ? own : ExeDir() / L"launcher_pics" / fs::u8path(file);
}
bool g_pv_status_read = false, g_pace_read = false;  // LOCAL (PON): pv_status.txt and pv_pace.txt, read again after Make previews
void ForgetPreviews() {  // LOCAL (PON)
    g_pv_status_read = g_pace_read = false;
    g_forget_previews = true;  // LOCAL (PON): may be called mid-frame: the textures go at the start of the next one
}
ID3D11Device* g_device = nullptr;

// a picture as a texture, once. LOCAL (PON): launcher_art\<name>.jpg beside the exe first (frames the player's own game
// saved, src/game/launcher_art.cpp; never shipped), else the built-in drawing
std::map<std::string, GameImage> g_game_art;  // LOCAL (PON): "logo", "rpgA" ... from the player's game, see LoadArtFromGame

bool MakePicture(Picture& p, const uint8_t* px, UINT w, UINT h) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{px, w * 4, 0};
    ComPtr<ID3D11Texture2D> tex;
    if (!g_device || FAILED(g_device->CreateTexture2D(&d, &init, &tex)) || FAILED(g_device->CreateShaderResourceView(tex.Get(), nullptr, &p.view)))
        return false;
    p.w = float(w);
    p.h = float(h);
    g_picture_bytes += PictureBytes(p);  // LOCAL (PON)
    g_picture_peak = std::max(g_picture_peak, g_picture_bytes);
    g_picture_loads++;
    return true;
}

std::string* g_pic_sig = nullptr;  // LOCAL (PON): records the pictures the middle panel asks for (fade only when they change)
const Picture* Pic(const std::string& name) {
    if (g_pic_sig) *g_pic_sig += name + "|";
    auto it = g_pictures.find(name);
    if (it != g_pictures.end()) {
        it->second.used = g_frame;  // LOCAL (PON)
        return it->second.view ? &it->second : nullptr;
    }
    Picture& p = g_pictures[name];
    p.used = g_frame;
    struct LoadTime {  // LOCAL (PON)
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        ~LoadTime() { g_frame_load_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); }
    } load_time;
    if (name.rfind("game:", 0) == 0) {  // LOCAL (PON): the player's own game
        auto g = g_game_art.find(name.substr(5));
        if (g == g_game_art.end() || g->second.rgba.empty()) return nullptr;
        return MakePicture(p, g->second.rgba.data(), UINT(g->second.w), UINT(g->second.h)) ? &p : nullptr;
    }
    std::vector<unsigned char> data;  // LOCAL (PON): the file's bytes only while it is decoded (they were all kept)
    launcher::Blob own{};
    const launcher::Blob* b = nullptr;
    {
        std::error_code ec;
        const fs::path f = ArtFile(name + ".jpg");
        if (fs::is_regular_file(f, ec)) {
            if (FILE* fp = _wfopen(f.c_str(), L"rb")) {
                std::fseek(fp, 0, SEEK_END);
                data.resize(size_t(std::max(0L, std::ftell(fp))));
                std::fseek(fp, 0, SEEK_SET);
                data.resize(std::fread(data.data(), 1, data.size(), fp));
                std::fclose(fp);
            }
            if (!data.empty()) own = {name.c_str(), data.data(), data.size()}, b = &own;
        }
    }
    if (!b) b = FindArt((name + ".jpg").c_str());
    if (!b || !g_device) return nullptr;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> conv;
    UINT w = 0, h = 0;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
        FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(b->data), DWORD(b->size))) ||
        FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) ||
        FAILED(dec->GetFrame(0, &frame)) || FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
        FAILED(conv->GetSize(&w, &h)))
        return nullptr;
    std::vector<uint8_t> px(size_t(w) * h * 4);
    if (FAILED(conv->CopyPixels(nullptr, w * 4, UINT(px.size()), px.data()))) return nullptr;
    return MakePicture(p, px.data(), w, h) ? &p : nullptr;
}

// LOCAL (PON): whether there is such a picture, without reading it (searching a setting's steps loaded every one)
bool HavePic(const std::string& name) {
    auto it = g_have_picture.find(name);
    if (it != g_have_picture.end()) return it->second;
    std::error_code ec;
    return g_have_picture[name] = fs::is_regular_file(ArtFile(name + ".jpg"), ec) || FindArt((name + ".jpg").c_str()) != nullptr;
}

// LOCAL (PON): the start screen's art from the player's game: the logo, the menu's code fractals, the light rays, the
// HUD highlight and an extras gallery picture (with a soft copy, a sixth the size, for the before/after previews)
void LoadArtFromGame(const fs::path& game) {
    g_game_art = LoadGameArt(game, {{"logo", "Pon_logo_English"}, {"rpgA", "RPG_BackgroundA"}, {"rpgB", "RPG_BackgroundB"},
                                    {"rpgC", "RPG_BackgroundC"}, {"rpgD", "RPG_BackgroundD"}, {"rays", "DRM_lightrays"},
                                    {"hl", "HUD_highlight"}});
}

// LOCAL (PON): a Graphics row's before and after pictures from launcher_art\pv_<key>_<value>.jpg (made by Make previews,
// from the player's own game, one frame each, see app/main.cpp): before is the setting off or as on the Xbox; after is the
// value the player has, or, when that is the same as before, the usual value, and on says which. False when there are none.
struct RealPv {
    std::string before, after, before_label, after_label;
    bool shown_value = true;  // after is the player's own value
    float zoom = 1, fx = 0.5f, fy = 0.5f;  // subtle effects are shown enlarged
    std::string key, note;  // note: what pv_status.txt says when the effect barely shows
};
struct PvSt {
    std::string state;  // "ok", "none" (the effect barely shows in any scene tried)
    float fx = 0.5f, fy = 0.5f;  // where it changed most
};
std::map<std::string, PvSt> g_pv_status;  // row key -> its state (pv_status.txt, written by Make previews)
PvSt PvStatus(const std::string& key) {
    if (!g_pv_status_read) {
        g_pv_status_read = true;
        g_pv_status.clear();
        if (FILE* f = _wfopen(ArtFile("pv_status.txt").c_str(), L"r")) {
            char k[64], st[16], sc[64];
            double a, b, fx, fy;
            while (std::fscanf(f, "%63s %15s %lf %lf %63s %lf %lf", k, st, &a, &b, sc, &fx, &fy) == 7) g_pv_status[k] = {st, float(fx), float(fy)};
            std::fclose(f);
        }
    }
    auto it = g_pv_status.find(key);
    return it == g_pv_status.end() ? PvSt{} : it->second;
}
// the frame rate measured by Make previews (pv_pace.txt): per condition the game's and shown frame rate and the last frame times
struct PvPace {
    double fps = 0, shown = 0, ms = 0;
    std::vector<float> t;
};
std::map<std::string, PvPace> g_pace;
const PvPace* PaceOf(const std::string& name) {
    if (!g_pace_read) {
        g_pace_read = true;
        g_pace.clear();
        if (FILE* f = _wfopen((ExeDir() / L"launcher_art" / L"pv_pace.txt").c_str(), L"r")) {
            char name2[64];
            double fps, shown, ms, low;
            unsigned n;
            while (std::fscanf(f, "%63s %lf %lf %lf %lf %u", name2, &fps, &shown, &ms, &low, &n) == 6) {
                PvPace p{fps, shown, ms, {}};
                for (unsigned i = 0; i < n; i++) {
                    float v = 0;
                    if (std::fscanf(f, "%f", &v) != 1) break;
                    p.t.push_back(v);
                }
                g_pace[name2] = std::move(p);
            }
            std::fclose(f);
        }
    }
    auto it = g_pace.find(name);
    return it == g_pace.end() ? nullptr : &it->second;
}
// the preview slot of every row that has one: launcher_art\pv_<row>_before.jpg and pv_<row>_after.jpg (a capture harness, or Make previews,
// fills them); empty for a row with no picture to take
std::string RowKey(const std::string& l) {
    static const std::pair<const char*, const char*> k[] = {
        {"Display mode", "displaymode"}, {"Resolution", "resolution"}, {"Aspect", "aspect"}, {"Frame rate cap", "fpscap"}, {"V-sync", "vsync"},
{"Render resolution", "render"}, {"Texture filtering", "aniso"}, {"HD textures", "tex"},
        {"Depth of field", "dof"}, {"IMAX mode", "imax"}, {"Bloom", "bloom"}, {"Ambient occlusion", "ao"}, {"Light shafts", "shafts"},
        {"Light beams", "beams"}, {"Depth haze", "haze"}, {"Depth haze strength", "haze"}, {"Soft particles", "soft"}, {"Remaster effects", "remaster"}, {"Weather", "weather"}, {"Light shafts strength", "shstr"}, {"Anti-aliasing", "aa"}, {"Sharpening", "sharpen"}, {"Colour grade", "grade"},
        {"Motion blur", "blur"}};
    for (auto& [a, b] : k)
        if (l == a) return b;
    return {};
}
bool RealPreview(const std::string& label, RealPv& pv) {
    const Settings& s = Get();
    auto nearest = [](uint32_t v, std::initializer_list<uint32_t> list) {
        uint32_t best = *list.begin();
        for (uint32_t x : list)
            if ((x > v ? x - v : v - x) < (best > v ? best - v : v - best)) best = x;
        return best;
    };
    std::string key;
    uint32_t off = 0, cur = 0, usual = 1;
    std::function<std::string(uint32_t)> name = [](uint32_t v) { return std::string(v ? "On" : "Off"); };
    auto pct = [](uint32_t v) { return v ? std::to_string(v) + "%" : std::string("Off"); };
    if (label == "Render resolution") {
        key = "render";
        const bool xbox = s.render_percent == Of(kOriginal).render;
        cur = xbox ? 0 : nearest(s.render_percent, {25, 33, 44, 50, 67, 75, 100, 150, 200})  /* LOCAL (PON): every low step has a picture */, off = 0, usual = 100;
        name = [](uint32_t v) { return v ? std::to_string(v) + "%" : std::string("Xbox"); };
    } else if (label == "Texture filtering") {
        key = "aniso", cur = nearest(s.aniso, {0, 2, 4, 8, 16}), usual = 16;
        name = [](uint32_t v) { return v ? std::to_string(v) + "x" : std::string("Original"); };
    } else if (label == "HD textures") {
        key = "tex", cur = s.custom_textures;
    } else if (label == "Depth of field") {
        key = "dof", cur = Dof() ? *Dof() : 2, usual = 2;
        name = [](uint32_t v) { const char* n[] = {"Off", "Light", "Original", "Strong"}; return std::string(n[std::min(v, 3u)]); };
    } else if (label == "IMAX mode") {
        key = "imax", cur = launcher::FlagKey("imax_mode") && *launcher::FlagKey("imax_mode");
        name = [](uint32_t v) { return std::string(v ? "Filled" : "Bars"); };  // LOCAL (PON)
    } else if (label == "Bloom") {
        key = "bloom", cur = nearest(s.fx_bloom, {0, 30, 60, 100}), usual = 100;
        name = [](uint32_t v) { return std::string(v == 0 ? "Off" : v <= 30 ? "Soft" : v <= 60 ? "Medium" : "Strong"); };
    } else if (label == "Ambient occlusion") {
        key = "ao", cur = nearest(s.fx_ssao, {0, 50, 100}), usual = 100, name = pct;
    } else if (label == "Light shafts strength") {
        key = "shstr", cur = nearest(s.light_shafts_strength, {0, 60, 100}), usual = 60, name = pct;
    } else if (label == "Light shafts") {
        key = "shafts", cur = s.light_shafts;
    } else if (label == "Light beams") {
        key = "beams", cur = s.light_beams;
    } else if (label == "Anti-aliasing") {
        key = "aa", cur = s.fx_antialiasing;
    } else if (label == "Sharpening") {
        key = "sharpen", cur = nearest(s.fx_sharpen, {0, 50, 100}), usual = 100, name = pct;
    } else if (label == "Colour grade") {
        key = "grade", cur = std::min(uint32_t(s.fx_colour_grade), 2u);
        name = [](uint32_t v) { const char* n[] = {"Original", "Matrix", "Contrast"}; return std::string(n[std::min(v, 2u)]); };
    } else if (label == "Motion blur") {
        key = "blur", cur = s.motion_blur;
    } else if (label == "Upscaler") {  // LOCAL (PON) agent/launcher3: the upscalers' pictures (pv_up_<n>), the nearest one taken
        key = "up", cur = nearest(std::min(s.upscaler, 9u), {0, 1, 2, 4, 6, 7, 9}), usual = 2;
        if (s.upscaler == 3) cur = 2;          // DLSS Balanced: shown as Quality (named so on the picture)
        if (s.upscaler == 5) cur = 4;          // Ultra Performance: shown as Performance
        if (s.upscaler == 8) cur = 7;          // FSR Balanced: shown as FSR Quality
        name = [](uint32_t v) { return std::string(kUpscalerNames[std::min(v, 9u)]); };
    } else {
        return false;
    }
    auto stem = [&](uint32_t v) { return "pv_" + key + "_" + (key == "render" && v == 0 ? std::string("xbox") : std::to_string(v)); };
    // LOCAL (PON): the label always shows the player's real value; sliders use the nearest picture that exists on disk
    uint32_t raw = cur;
    if (key == "render") raw = cur == 0 ? 0 : s.render_percent;
    else if (key == "aniso") raw = s.aniso;
    else if (key == "bloom") raw = s.fx_bloom;
    else if (key == "ao") raw = s.fx_ssao;
    else if (key == "shstr") raw = s.light_shafts_strength;
    else if (key == "sharpen") raw = s.fx_sharpen;
    pv.shown_value = raw != off;
    uint32_t after = pv.shown_value ? cur : usual;
    if (raw != cur || !HavePic(stem(after))) {  // a slider value between the captured steps
        const uint32_t want = pv.shown_value ? raw : usual;
        int best = -1;
        for (uint32_t v = 0; v <= 200; v++)
            if (v != off && HavePic(stem(v)) && (best < 0 || (v > want ? v - want : want - v) < (uint32_t(best) > want ? best - want : want - best))) best = int(v);
        const bool numeric = key == "render" || key == "aniso" || key == "bloom" || key == "ao" || key == "shstr" || key == "sharpen";
        if (best >= 0 && numeric) after = uint32_t(best);  // numeric sliders only: choices never borrow another value's picture
    }
    pv.key = key;
    pv.before = stem(off), pv.after = stem(after);
    // the subtle ones are enlarged, a part of the picture where they show (see the report: Neo's coat, the floor, an edge)
    const PvSt st = PvStatus(key);
    pv.fx = st.fx, pv.fy = st.fy, pv.note = st.state;
    if (key == "aa") pv.zoom = 3.5f;
    else if (key == "sharpen" || key == "tex" || key == "render") pv.zoom = 3.0f;
    else if (key == "aniso") pv.zoom = 2.0f;
    else if (key == "bloom") pv.zoom = 2.0f;  // LOCAL (PON): the glow round the fire
    else if (key == "up") pv.zoom = 3.0f;  // LOCAL (PON) agent/launcher3: edges and fine detail
    pv.before_label = name(off), pv.after_label = name(pv.shown_value ? raw : after);  // LOCAL (PON)
    return Pic(pv.before) && Pic(pv.after);
}

// fonts (LOCAL (PON), the launcher design's option A): Barlow (regular, semibold, bold), Barlow Condensed ExtraBold
// and Bold (titles, buttons), IBM Plex Mono Medium (values), Playfair Display (the Twilight Orchard wordmark only).
// Each is baked at the sizes the layout asks for times the window's scale (ImGui 1.91 has no scalable text): a size
// asked for the first time is noted and the atlas is built again before the next frame.
enum Family { kRegular, kSemi, kBold, kCond, kMono, kCondB, kSerif, kFamilies };
const char* kFontFile[kFamilies] = {"Barlow-Regular.ttf", "Barlow-SemiBold.ttf",     "Barlow-Bold.ttf",    "BarlowCondensed-ExtraBold.ttf",
                                    "IBMPlexMono-Medium.ttf", "BarlowCondensed-Bold.ttf", "PlayfairDisplay.ttf"};
float g_cond_scale = 1;  // LOCAL (PON) design test: the title family's size factor (ETM_LAUNCHER_FONTS\cond_scale.txt)
struct FontBank {
    float scale = 0;
    bool dirty = false;
    std::set<int> want[kFamilies] = {{17, 18, 19, 20, 21, 22, 24, 25, 28}, {16, 17, 18, 19, 20, 21, 22, 23}, {18, 20, 22, 23, 26, 28, 32, 34, 60},
                                     {58, 132, 160}, {16, 17, 18, 19, 20}, {20, 22, 28}, {22}};
    std::map<int, ImFont*> fonts[kFamilies];
    void Build(float s) {
        scale = s;
        dirty = false;
        ImFontAtlas* atlas = ImGui::GetIO().Fonts;
        atlas->Clear();
        static const ImWchar latin[] = {0x0020, 0x017F, 0x2013, 0x2026, 0x2190, 0x2193, 0x2212, 0x2212, 0x25C6, 0x25C6, 0};
        static const ImWchar big[] = {0x0020, 0x007E, 0x00B7, 0x00B7, 0x2013, 0x2014, 0};
        // LOCAL (PON) design test: ETM_LAUNCHER_FONTS=<dir> loads regular/semi/bold/cond/mono/condb/serif.ttf from that folder
        static std::vector<unsigned char> over_data[kFamilies];
        static launcher::Blob over[kFamilies];
        static const bool over_on = [] {
            const char* d = std::getenv("ETM_LAUNCHER_FONTS");
            if (!d || !*d) return false;
            const char* names[kFamilies] = {"regular.ttf", "semi.ttf", "bold.ttf", "cond.ttf", "mono.ttf", "condb.ttf", "serif.ttf"};
            for (int f = 0; f < kFamilies; f++) {
                if (FILE* fp = std::fopen((std::string(d) + "\\" + names[f]).c_str(), "rb")) {
                    std::fseek(fp, 0, SEEK_END);
                    over_data[f].resize(size_t(std::ftell(fp)));
                    std::fseek(fp, 0, SEEK_SET);
                    over_data[f].resize(std::fread(over_data[f].data(), 1, over_data[f].size(), fp));
                    std::fclose(fp);
                    over[f] = {names[f], over_data[f].data(), over_data[f].size()};
                }
            }
            if (FILE* fp = std::fopen((std::string(d) + "\\cond_scale.txt").c_str(), "rb")) {
                if (std::fscanf(fp, "%f", &g_cond_scale) != 1) g_cond_scale = 1;
                std::fclose(fp);
            }
            return true;
        }();
        for (int f = 0; f < kFamilies; f++) {
            fonts[f].clear();
            const launcher::Blob* b = over_on && over[f].size ? &over[f] : FindArt(kFontFile[f]);
            for (int size : want[f]) {
                const float px = std::max(6.0f, std::round(size * s * (f == kCond ? g_cond_scale : 1.0f)));
                if (!b) {
                    fonts[f][size] = atlas->AddFontDefault();
                    continue;
                }
                ImFontConfig c;
                c.FontDataOwnedByAtlas = false;
                c.OversampleH = px > 40 ? 1 : 2;
                c.OversampleV = 1;
                c.PixelSnapH = true;
                fonts[f][size] = atlas->AddFontFromMemoryTTF(const_cast<unsigned char*>(b->data), int(b->size), px, &c,
                                                             (f == kCond || f == kCondB) ? big : latin);
            }
        }
        atlas->Build();
    }
    ImFont* Get(Family f, int size) {
        auto it = fonts[f].find(size);
        if (it != fonts[f].end()) return it->second;
        if (want[f].insert(size).second) dirty = true;  // baked before the next frame
        it = fonts[f].lower_bound(size);
        if (it == fonts[f].end()) --it;
        return it->second;
    }
} g_fonts;

Gfx* g_gfx = nullptr;
bool g_close = false;
std::wstring g_dropped;    // a file dropped on the launcher (or picked), taken by the disc screen
bool g_drag_over = false;  // a file is being dragged over the window
GameProbe g_game;          // what the game search finds now

// drag over the window (for "Let go to check this disc") and the drop itself
class DropTarget : public IDropTarget {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (id == IID_IUnknown || id == IID_IDropTarget) {
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* d, DWORD, POINTL, DWORD* effect) override {
        FORMATETC f{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        ok_ = SUCCEEDED(d->QueryGetData(&f));
        g_drag_over = ok_;
        *effect = ok_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD* effect) override {
        *effect = ok_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override {
        g_drag_over = false;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* d, DWORD, POINTL, DWORD* effect) override {
        g_drag_over = false;
        FORMATETC f{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM m{};
        if (SUCCEEDED(d->GetData(&f, &m))) {
            wchar_t path[MAX_PATH * 2] = {};
            if (DragQueryFileW(static_cast<HDROP>(m.hGlobal), 0, path, MAX_PATH * 2)) g_dropped = path;
            ReleaseStgMedium(&m);
        }
        *effect = DROPEFFECT_COPY;
        return S_OK;
    }

private:
    bool ok_ = false;
} g_drop_target;

void PickGameFile(HWND owner) {
    wchar_t file[MAX_PATH * 2] = {};
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"Xbox disc file (*.iso)\0*.iso;*.xiso\0Extracted game (default.xbe)\0default.xbe\0All files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH * 2;
    ofn.lpstrTitle = L"Choose The Matrix: Path of Neo (original Xbox, North America)";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
    if (GetOpenFileNameW(&ofn)) g_dropped = file;
}

SIZE g_test_window{};  // LOCAL (PON) tests: ETM_LAUNCHER_SIZE may be wider than this screen (32:9 shots on a 21:9 screen)
LRESULT CALLBACK LauncherProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_GETMINMAXINFO && g_test_window.cx > 0) {
        auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
        mm->ptMaxTrackSize.x = std::max<LONG>(mm->ptMaxTrackSize.x, g_test_window.cx);
        mm->ptMaxTrackSize.y = std::max<LONG>(mm->ptMaxTrackSize.y, g_test_window.cy);
        return 0;
    }
    if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return 1;
    if (msg == WM_CLOSE) {
        LOGR("launcher: the window was asked to close (WM_CLOSE: the X, Alt+F4 or another program)");  // LOCAL (PON): diagnosis
        g_close = true;
        return 0;
    }
    if (msg == WM_DROPFILES) {  // without OLE: the drop alone
        wchar_t path[MAX_PATH * 2] = {};
        if (DragQueryFileW(reinterpret_cast<HDROP>(wp), 0, path, MAX_PATH * 2)) g_dropped = path;
        DragFinish(reinterpret_cast<HDROP>(wp));
        return 0;
    }
    if (msg == WM_SYSKEYDOWN && wp == VK_RETURN) {  // Alt+Enter
        if (!(lp & (1 << 30))) ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_SHOWMAXIMIZED);
        return 0;
    }
    if (msg == WM_SYSCHAR && wp == VK_RETURN) return 0;
    if (msg == WM_SIZE && g_gfx && g_gfx->chain && wp != SIZE_MINIMIZED) {
        g_gfx->target.Reset();
        g_gfx->chain->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0);
        g_gfx->MakeTarget();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ShowWindow's first call is overridden by the process's start-up information: place it as maximised explicitly
void Maximise(HWND hwnd) {
    WINDOWPLACEMENT wp{sizeof(wp)};
    GetWindowPlacement(hwnd, &wp);
    wp.showCmd = SW_SHOWMAXIMIZED;
    SetWindowPlacement(hwnd, &wp);
    ShowWindow(hwnd, SW_SHOWMAXIMIZED);
    if (!IsZoomed(hwnd)) {
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi))
            SetWindowPos(hwnd, nullptr, mi.rcWork.left, mi.rcWork.top, mi.rcWork.right - mi.rcWork.left,
                         mi.rcWork.bottom - mi.rcWork.top, SWP_NOZORDER | SWP_SHOWWINDOW);
    }
}

// after Play: once the game's window is up, bring it to the front with the keyboard focus
void FocusGameLater() {
    const char* off = std::getenv("ETM_LAUNCHER_FOCUS");
    if (off && !std::strcmp(off, "0")) return;
    if (Background()) return;  // LOCAL (PON): a self test never fakes Alt or takes the foreground (it minimised the user's game)
    std::thread([] {
        for (int i = 0; i < 1200; i++) {
            Sleep(100);
            HWND w = static_cast<HWND>(Window());
            if (!w || !IsWindow(w) || !IsWindowVisible(w)) continue;
            Sleep(400);
            for (int tries = 0; tries < 2; tries++) {
                AllowSetForegroundWindow(GetCurrentProcessId());
                keybd_event(VK_MENU, 0, 0, 0);
                keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
                SetForegroundWindow(w);
                BringWindowToTop(w);
                Sleep(1200);
            }
            return;
        }
    }).detach();
}

// ---------------------------------------------------------------- input

enum : uint32_t {
    kUp = 1, kDown = 2, kLeft = 4, kRight = 8, kAccept = 16, kBack = 32, kPrev = 64, kNext = 128, kStart = 256, kMusic = 512,
    kResume = 1024  // Back + Start together, or F1: the in-game version closes
};

// held on any controller (the left stick counting as the d-pad)
uint32_t HeldPad(int& family) {
    uint32_t held = 0;
    for (int port = 0; port < 4; port++) {
        input::Pad p = input::Poll(port);
        if (!p.connected) continue;
        uint32_t h = 0;
        if ((p.buttons & 1) || p.ly > 18000) h |= kUp;
        if ((p.buttons & 2) || p.ly < -18000) h |= kDown;
        if ((p.buttons & 4) || p.lx < -18000) h |= kLeft;
        if ((p.buttons & 8) || p.lx > 18000) h |= kRight;
        if ((p.buttons & 16) && (p.buttons & 32)) h |= kResume;
        else if (p.buttons & 16) h |= kStart;
        if (p.analog[0] > 100) h |= kAccept;
        if (p.analog[1] > 100) h |= kBack;
        if (p.analog[2] > 100) h |= kMusic;
        if (p.analog[5] > 100 || p.analog[6] > 100) h |= kPrev;
        if (p.analog[4] > 100 || p.analog[7] > 100) h |= kNext;
        if (h || !family) family = input::Family(port);
        held |= h;
    }
    return held;
}
uint32_t HeldKeys() {
    uint32_t held = 0;
    auto key = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    if (key(VK_UP)) held |= kUp;
    if (key(VK_DOWN)) held |= kDown;
    if (key(VK_LEFT)) held |= kLeft;
    if (key(VK_RIGHT)) held |= kRight;
    if ((key(VK_RETURN) && !key(VK_MENU)) || key(VK_SPACE)) held |= kAccept;
    if (key(VK_ESCAPE) || key(VK_BACK)) held |= kBack;
    if (key(VK_PRIOR) || key('Q')) held |= kPrev;
    if (key(VK_NEXT) || key('E')) held |= kNext;
    if (key('M')) held |= kMusic;
    if (key('P') || key(VK_F5)) held |= kStart;
    if (key(VK_F1)) held |= kResume;
    return held;
}

uint32_t Pressed(uint32_t held, uint32_t& before, double now, double& repeat) {
    uint32_t pressed = held & ~before;
    uint32_t dirs = held & (kUp | kDown | kLeft | kRight);
    if (pressed & dirs) repeat = now + 0.35;
    else if (dirs && now >= repeat) {
        pressed |= dirs;
        repeat = now + 0.11;
    }
    before = held;
    return pressed;
}

// ---------------------------------------------------------------- drawing

// LOCAL (PON) agent/lobby: the user's Shinobi launcher look: neutral dark panels, white text and white-barred buttons. The
// launcher was drawn in greens; Hex() turns that family into greys. Art() keeps the colour (Path of Neo's own art).
constexpr ImU32 Art(uint32_t rgb, int a = 255) { return IM_COL32((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255, a); }
constexpr uint32_t Neutral(uint32_t rgb) {
    const uint32_t r = (rgb >> 16) & 255, g = (rgb >> 8) & 255, b = rgb & 255;
    if (g < r + 8 || g < b) return rgb;  // not one of the greens (amber, red, blue, white stay)
    const uint32_t lum = (54 * r + 183 * g + 19 * b) / 256;
    const uint32_t v = g < 90 ? g / 2 + 4 : lum > 150 ? (lum + 40 > 255 ? 255 : lum + 40) : lum * 3 / 4;
    return v * 0x010101u;
}
constexpr ImU32 Hex(uint32_t rgb, int a = 255) { return Art(Neutral(rgb), a); }
const ImU32 kText = Hex(0xE6F2E9), kGreen = Hex(0x00FF41), kDim = Hex(0xA6BBAD), kSoft = Hex(0xCFE0D4), kBody = Hex(0xBDD0C3),
            kInk = Hex(0x031007), kAmber = Hex(0xFFC24D), kAmberIcon = Hex(0xFFB627), kRed = Hex(0xD90F2A), kMint = Hex(0x7DFFA0),
            kPanelBg = Hex(0x040B07, 204);

// the layout is in design pixels (1080 tall) and scaled into the window
struct Canvas {
    ImDrawList* dl = nullptr;
    float s = 1;
    ImVec2 P(float x, float y) const { return {std::round(x * s), std::round(y * s)}; }
    ImFont* Fo(Family f, int size) const { return g_fonts.Get(f, size); }
    // LOCAL (PON): corners capped at 2 design px, square like the Xbox menus
    static float Corner(float r) { return std::min(r, 2.0f); }
    void Rect(float x, float y, float w, float h, ImU32 fill, float r = 0) const { dl->AddRectFilled(P(x, y), P(x + w, y + h), fill, Corner(r) * s); }
    void Line(float x, float y, float w, float h, ImU32 col, float r = 0, float t = 1) const {
        dl->AddRect(P(x, y), P(x + w, y + h), col, Corner(r) * s, 0, std::max(1.0f, t * s));
    }
    void Box(float x, float y, float w, float h, ImU32 fill, ImU32 edge, float r = 6, float t = 1) const {
        if (fill) Rect(x, y, w, h, fill, r);
        if (edge) Line(x, y, w, h, edge, r, t);
    }
    static float K(Family f) { return f == kCond ? g_cond_scale : 1.0f; }
    float W(Family f, int size, const char* t) const { return Fo(f, size)->CalcTextSizeA(std::round(size * s * K(f)), FLT_MAX, 0, t).x / s; }
    float H(Family f, int size, const char* t, float wrap) const {
        return Fo(f, size)->CalcTextSizeA(std::round(size * s), FLT_MAX, wrap * s, t).y / s;
    }
    void T(Family f, int size, float x, float y, ImU32 c, const char* t, float wrap = 0) const {
        dl->AddText(Fo(f, size), std::round(size * s * K(f)), P(x, y), c, t, nullptr, wrap * s);
    }
    void Tc(Family f, int size, float cx, float y, ImU32 c, const char* t) const { T(f, size, cx - W(f, size, t) / 2, y, c, t); }
    void Tr(Family f, int size, float rx, float y, ImU32 c, const char* t) const { T(f, size, rx - W(f, size, t), y, c, t); }
    static int Utf8Len(const char* p) {
        const unsigned char b = static_cast<unsigned char>(*p);
        const int n = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : (b >> 3) == 30 ? 4 : 1;
        for (int i = 1; i < n; i++)
            if (!p[i]) return i;
        return n;
    }
    float SpacedW(Family f, int size, const char* t, float spacing) const {
        char one[5] = {};
        float w = 0;
        for (const char* p = t; *p;) {  // whole UTF-8 characters
            const int n = Utf8Len(p);
            std::memcpy(one, p, n), one[n] = 0, p += n;
            w += W(f, size, one) + (*p ? spacing : 0);
        }
        return w;
    }
    void Spaced(Family f, int size, float x, float y, ImU32 c, const char* t, float spacing) const {
        char one[5] = {};
        for (const char* p = t; *p;) {
            const int n = Utf8Len(p);
            std::memcpy(one, p, n), one[n] = 0, p += n;
            T(f, size, x, y, c, one);
            x += W(f, size, one) + spacing;
        }
    }
    bool Over(float x, float y, float w, float h) const { return ImGui::IsMouseHoveringRect(P(x, y), P(x + w, y + h), false); }
    void Ring(float x, float y, float w, float h, float r, float t = 2, ImU32 c = 0) const {
        dl->AddRect(P(x, y), P(x + w, y + h), c ? c : kGreen, Corner(r) * s, 0, t * s);
    }
    // a picture filling the box (cropped to its shape); u0..u1 the part of the box's width drawn
    // LOCAL (PON): zoom > 1 shows that part of the picture, centred on (zfx, zfy) (the preview's own pixels, enlarged)
    mutable float zoom = 1, zfx = 0.5f, zfy = 0.5f;
    void Picture(const app::Picture* p, float x, float y, float w, float h, float from = 0, float to = 1) const {
        if (!p) {
            Rect(x + w * from, y, w * (to - from), h, Hex(0x020403));
            return;
        }
        const float box = w / h, pic = p->w / p->h;
        float u0 = 0, u1 = 1, v0 = 0, v1 = 1;
        if (pic > box) {
            const float k = box / pic;
            u0 = (1 - k) * 0.5f, u1 = 1 - u0;
        } else {
            const float k = pic / box;
            v0 = (1 - k) * 0.5f, v1 = 1 - v0;
        }
        if (zoom > 1.01f) {
            const float ru = (u1 - u0) / zoom, rv = (v1 - v0) / zoom;
            const float cu = std::clamp(u0 + (u1 - u0) * zfx, u0 + ru / 2, u1 - ru / 2), cv = std::clamp(v0 + (v1 - v0) * zfy, v0 + rv / 2, v1 - rv / 2);
            u0 = cu - ru / 2, u1 = cu + ru / 2, v0 = cv - rv / 2, v1 = cv + rv / 2;
        }
        dl->AddImage(reinterpret_cast<ImTextureID>(p->view.Get()), P(x + w * from, y), P(x + w * to, y + h),
                     ImVec2(u0 + (u1 - u0) * from, v0), ImVec2(u0 + (u1 - u0) * to, v1));
    }
    void Warn(float x, float y, float size) const {  // the amber triangle
        const float t = std::max(1.0f, 1.6f * s);
        dl->AddTriangle(P(x + size / 2, y + size * 0.1f), P(x + size * 0.95f, y + size * 0.9f), P(x + size * 0.05f, y + size * 0.9f), kAmberIcon, t);
        dl->AddLine(P(x + size / 2, y + size * 0.38f), P(x + size / 2, y + size * 0.62f), kAmberIcon, t);
        dl->AddLine(P(x + size / 2, y + size * 0.7f), P(x + size / 2, y + size * 0.77f), kAmberIcon, t);
    }
    void Chevron(float cx, float cy, bool right, ImU32 c) const {
        const float d = right ? 1.0f : -1.0f;
        const ImVec2 pts[3] = {P(cx - 3.5f * d, cy - 7), P(cx + 3.5f * d, cy), P(cx - 3.5f * d, cy + 7)};
        dl->AddPolyline(pts, 3, c, 0, std::max(1.5f, 2.4f * s));
    }
    void Arrow(float cx, float cy, int dir, ImU32 c) const {  // 0 up 1 down 2 left 3 right
        const float t = std::max(1.5f, 2.0f * s);
        const float d = (dir == 1 || dir == 3) ? 1.0f : -1.0f;
        ImVec2 a, b, h1, h2;
        if (dir < 2) a = P(cx, cy - 5 * d), b = P(cx, cy + 5 * d), h1 = P(cx - 4, cy + 1 * d), h2 = P(cx + 4, cy + 1 * d);
        else a = P(cx - 5 * d, cy), b = P(cx + 5 * d, cy), h1 = P(cx + 1 * d, cy - 4), h2 = P(cx + 1 * d, cy + 4);
        dl->AddLine(a, b, c, t);
        dl->AddLine(h1, b, c, t);
        dl->AddLine(h2, b, c, t);
    }
};

// LOCAL (PON): Path of Neo's own UI shapes, from its HUD and menu art: panels and buttons with the top-left and the
// bottom-right corner cut, dark teal-green glass inside a thin bright edge, a soft glow round what has the focus
const ImU32 kEdge = Hex(0x5CF0AA, 191), kEdgeDim = Hex(0x5CF0AA, 82), kEdgeHot = Hex(0x7DFFC0), kGlassTop = Hex(0x0A3426, 150),
            kGlassBot = Hex(0x041811, 214), kMintText = Hex(0xBFFFD6), kG3 = Hex(0x3CF08C), kPlum = Hex(0xC9BFE8), kViolet = Hex(0x9C7BE0),
            kCream = Hex(0xF1ECE2);
// the vertices from v0 on, coloured from c0 at p0 to c1 at p1 (all four channels)
void Shade(ImDrawList* dl, int v0, ImVec2 p0, ImVec2 p1, ImU32 c0, ImU32 c1) {
    const ImVec2 d(p1.x - p0.x, p1.y - p0.y);
    const float len2 = std::max(1e-3f, d.x * d.x + d.y * d.y);
    for (int i = v0; i < dl->VtxBuffer.Size; i++) {
        ImDrawVert& v = dl->VtxBuffer[i];
        const float t = std::clamp(((v.pos.x - p0.x) * d.x + (v.pos.y - p0.y) * d.y) / len2, 0.0f, 1.0f);
        // the anti-aliased fringe was drawn clear: keep it clear
        const float a0 = float((c0 >> IM_COL32_A_SHIFT) & 255), keep = a0 > 0 ? float((v.col >> IM_COL32_A_SHIFT) & 255) / a0 : 1.0f;
        ImU32 out = 0;
        for (int sh = 0; sh < 32; sh += 8) {
            const float a = float((c0 >> sh) & 255), b = float((c1 >> sh) & 255);
            float x = a + (b - a) * t;
            if (sh == IM_COL32_A_SHIFT) x *= keep;
            out |= ImU32(std::clamp(x + 0.5f, 0.0f, 255.0f)) << sh;
        }
        v.col = out;
    }
}
void CutPath(const Canvas& c, float x, float y, float w, float h, float k) {
    // LOCAL (PON) agent/lobby: Shinobi's rounded panels in place of the cut corners
    c.dl->PathRect(c.P(x, y), c.P(x + w, y + h), std::min(k * 0.35f, 6.0f) * c.s);
}
// filled, top colour to bottom colour
void CutFill(const Canvas& c, float x, float y, float w, float h, float k, ImU32 top, ImU32 bottom = 0) {
    const int v0 = c.dl->VtxBuffer.Size;
    CutPath(c, x, y, w, h, k);
    c.dl->PathFillConvex(top);
    if (bottom && bottom != top) Shade(c.dl, v0, c.P(x, y), c.P(x, y + h), top, bottom);
}
void CutLine(const Canvas& c, float x, float y, float w, float h, float k, ImU32 col, float t = 1.5f) {
    CutPath(c, x, y, w, h, k);
    c.dl->PathStroke(col, ImDrawFlags_Closed, std::max(1.0f, t * c.s));
}
// a soft glow: wider cut shapes, fading out
void CutGlow(const Canvas& c, float x, float y, float w, float h, float k, ImU32 col, float spread = 14, int alpha = 70) {
    for (int i = 6; i >= 1; i--) {
        const float d = spread * i / 6;
        const int a = alpha * (7 - i) / 6 / 3;
        CutFill(c, x - d, y - d, w + 2 * d, h + 2 * d, k + d * 0.6f, (col & ~IM_COL32_A_MASK) | (ImU32(a) << IM_COL32_A_SHIFT));
    }
}
// the glass panel
void Glass(const Canvas& c, float x, float y, float w, float h, float k = 20, ImU32 edge = 0, ImU32 top = 0, ImU32 bottom = 0) {
    CutFill(c, x, y, w, h, k, top ? top : kGlassTop, bottom ? bottom : kGlassBot);
    CutLine(c, x, y, w, h, k, edge ? edge : kEdge);
}
// the HUD's corner bracket, a short bright L along the cut corner, top left and bottom right
// LOCAL (PON): the entrance animation. Each part of the screen is drawn as usual; afterwards the vertices it added to the draw
// list are faded and shifted (IntroEnd). ETM_LAUNCHER_SIZE/SCRIPT tests leave it off unless ETM_LAUNCHER_INTRO=1.
struct IntroState {
    bool on = false;
    double t = 0;  // seconds since the first frame
} g_intro;
constexpr double kIntroLength = 1.4;
float IntroP(double delay, double dur) {  // 0..1, ease-out cubic
    if (!g_intro.on) return 1.0f;
    const double x = std::clamp((g_intro.t - delay) / dur, 0.0, 1.0);
    return float(1.0 - std::pow(1.0 - x, 3.0));
}
int IntroBegin(const ImDrawList* dl) { return g_intro.on ? dl->VtxBuffer.Size : -1; }
void IntroEnd(ImDrawList* dl, int v0, float p, float dx = 0, float dy = 0, float s = 1) {
    if (v0 < 0 || p >= 1.0f) return;
    const float ox = dx * (1 - p) * s, oy = dy * (1 - p) * s;
    for (int i = v0; i < dl->VtxBuffer.Size; i++) {
        ImDrawVert& v = dl->VtxBuffer[i];
        v.pos.x += ox;
        v.pos.y += oy;
        const ImU32 a = (v.col >> 24) & 0xFF;
        v.col = (v.col & 0x00FFFFFFu) | (ImU32(float(a) * p) << 24);
    }
}
// LOCAL (PON): hover, selection and page transitions: a state eased toward its target (Hl), and fades of what was just drawn
struct AnimState {
    bool on = false;
    double dt = 0, now = 0;
    float slow = 1;  // ETM_LAUNCHER_ANIM_SLOW: tests stretch the times to catch a frame in the middle
} g_anim;
std::map<uint64_t, float> g_hl;
std::map<uint64_t, std::pair<std::string, double>> g_vals;
uint64_t g_flash_id = 0;
double g_flash_at = -10;
uint64_t AnimId(const std::string& s) { return std::hash<std::string>{}(s); }
float Hl(uint64_t id, bool target) {
    float& v = g_hl[id];
    const float t = target ? 1.0f : 0.0f;
    if (!g_anim.on) return v = t;
    v += (t - v) * float(1.0 - std::exp(-g_anim.dt / (0.05 * g_anim.slow)));
    if (std::fabs(t - v) < 0.01f) v = t;
    return v;
}
float EaseSince(double at, double dur) {
    if (!g_anim.on) return 1.0f;
    const double x = std::clamp((g_anim.now - at) / (dur * g_anim.slow), 0.0, 1.0);
    return float(1.0 - std::pow(1.0 - x, 3.0));
}
int VtxMark(const ImDrawList* dl) { return dl->VtxBuffer.Size; }
void VtxFade(ImDrawList* dl, int v0, float a, float dx = 0, float dy = 0) {
    if (a >= 1.0f && dx == 0 && dy == 0) return;
    for (int i = v0; i < dl->VtxBuffer.Size; i++) {
        ImDrawVert& v = dl->VtxBuffer[i];
        v.pos.x += dx;
        v.pos.y += dy;
        v.col = (v.col & 0x00FFFFFFu) | (ImU32(float((v.col >> 24) & 0xFF) * a) << 24);
    }
}
void Brackets(const Canvas&, float, float, float, float, float) {}  // LOCAL (PON) agent/lobby: not part of the Shinobi look
// a picture stretched over a box, tinted
void Img(const Canvas& c, const Picture* p, float x, float y, float w, float h, ImU32 tint = IM_COL32_WHITE) {
    if (p) c.dl->AddImage(reinterpret_cast<ImTextureID>(p->view.Get()), c.P(x, y), c.P(x + w, y + h), ImVec2(0, 0), ImVec2(1, 1), tint);
}
// a picture over a box at its own shape, turned by an angle (radians) round its middle
void ImgTurned(const Canvas& c, const Picture* p, float cx, float cy, float w, float angle, ImU32 tint) {
    if (!p) return;
    const float h = w * p->h / p->w, co = std::cos(angle), si = std::sin(angle);
    auto at = [&](float dx, float dy) { return c.P(cx + dx * co - dy * si, cy + dx * si + dy * co); };
    c.dl->AddImageQuad(reinterpret_cast<ImTextureID>(p->view.Get()), at(-w / 2, -h / 2), at(w / 2, -h / 2), at(w / 2, h / 2), at(-w / 2, h / 2),
                       ImVec2(0, 0), ImVec2(1, 0), ImVec2(1, 1), ImVec2(0, 1), tint);
}
// a round glow: the colour in the middle, clear at the rim (rx, ry its radii)
void Radial(const Canvas& c, float cx, float cy, float rx, float ry, ImU32 col, int seg = 48) {
    ImDrawList* dl = c.dl;
    const ImVec2 uv = ImGui::GetFontTexUvWhitePixel(), m = c.P(cx, cy);
    const ImU32 clear = col & ~IM_COL32_A_MASK;
    dl->PrimReserve(seg * 3, seg + 1);
    const ImDrawIdx base = ImDrawIdx(dl->_VtxCurrentIdx);
    dl->PrimWriteVtx(m, uv, col);
    for (int i = 0; i < seg; i++) {
        const float a = 6.2832f * i / seg;
        dl->PrimWriteVtx(ImVec2(m.x + std::cos(a) * rx * c.s, m.y + std::sin(a) * ry * c.s), uv, clear);
    }
    for (int i = 0; i < seg; i++) {
        dl->PrimWriteIdx(base);
        dl->PrimWriteIdx(ImDrawIdx(base + 1 + i));
        dl->PrimWriteIdx(ImDrawIdx(base + 1 + (i + 1) % seg));
    }
}
// letter-spaced text, centred
void SpacedC(const Canvas& c, Family f, int size, float cx, float y, ImU32 col, const char* t, float spacing) {
    c.Spaced(f, size, cx - c.SpacedW(f, size, t, spacing) / 2, y, col, t, spacing);
}
// text with a soft glow behind it
void GlowText(const Canvas& c, Family f, int size, float x, float y, ImU32 col, ImU32 glow, const char* t, float spacing = 0) {
    for (int i = 0; i < 8; i++) {
        const float a = float(i) * 0.785f, d = 2.2f;
        if (spacing) c.Spaced(f, size, x + std::cos(a) * d, y + std::sin(a) * d, glow, t, spacing);
        else c.T(f, size, x + std::cos(a) * d, y + std::sin(a) * d, glow, t);
    }
    if (spacing) c.Spaced(f, size, x, y, col, t, spacing);
    else c.T(f, size, x, y, col, t);
}

// the falling code over the background: thin green dashes, as the design's
void Rain(const Canvas& c, float iw, float ih, double t, float alpha) {
    const double tt = t * 15 * 0.8;  // the design ticks 15 times a second
    for (int i = 0; i * 28 < iw; i++) {
        const double r = std::fmod(std::fabs(std::sin(i * 127.1) * 43758.5), 1.0), r2 = std::fmod(std::fabs(std::sin(i * 311.7) * 1543.5), 1.0);
        const double len = 12 + r * 22, head = std::fmod(r2 * 2600 + tt * (0.6 + r), ih + len * 20);
        for (int j = 0; j < int(len); j++) {
            const double y = head - j * 18;
            if (y < -20 || y > ih) continue;
            const float a = float((1 - j / len) * (j ? 0.55 : 1)) * alpha;
            c.Rect(i * 28.0f + 8, float(y), 2, 4.0f + float((i * 7 + j * 5) % 4) * 3, Art(0x00FF41, int(255 * a)));
        }
    }
}

// a key cap or pad button in the prompts bar
struct Cap {
    std::string t;
    ImU32 c = 0;
    bool round = false;
    int arrow = -1;  // 0..3 an arrow instead of text
    int shape = 0;   // 1 cross, 2 circle (PlayStation)
};
float CapW(const Canvas& c, const Cap& k) {
    if (k.arrow >= 0 || k.shape || (k.round && k.t.size() <= 1)) return 32;
    return std::max(32.0f, c.W(kMono, 16, k.t.c_str()) + 18);
}
float DrawCap(const Canvas& c, float x, float cy, const Cap& k) {
    const float w = CapW(c, k), r = k.round ? 16 : 7;
    const ImU32 col = k.c ? k.c : kSoft;
    c.dl->AddRect(c.P(x, cy - 16), c.P(x + w, cy + 16), col, r * c.s, 0, 2 * c.s);
    if (k.arrow >= 0) c.Arrow(x + w / 2, cy, k.arrow, col);
    else if (k.shape == 1) {
        c.dl->AddLine(c.P(x + 11, cy - 5), c.P(x + 21, cy + 5), col, 2 * c.s);
        c.dl->AddLine(c.P(x + 21, cy - 5), c.P(x + 11, cy + 5), col, 2 * c.s);
    } else if (k.shape == 2) {
        c.dl->AddCircle(c.P(x + 16, cy), 6 * c.s, col, 20, 2 * c.s);
    } else {
        c.Tc(kMono, 16, x + w / 2, cy - 10, col, k.t.c_str());
    }
    return w;
}

}  // namespace

// ---------------------------------------------------------------- the launcher over the game (F1)

namespace {
HANDLE g_over_game = nullptr;
}

bool LauncherOverGame() { return g_over_game && WaitForSingleObject(g_over_game, 0) == WAIT_TIMEOUT; }

bool OpenLauncherOverGame() {
    if (LauncherOverGame()) return true;
    if (g_over_game) {
        CloseHandle(g_over_game);
        g_over_game = nullptr;
    }
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring line = L"\"" + std::wstring(exe) + L"\" --in-game-launcher";
    // LOCAL (PON) agent/netroom: in an online session the launcher over the game says so (Multiplayer page) and the
    // gameplay settings stay as both games started with them (restored after it closes): a change would split the games
    const bool online = coop::Armed();
    SetEnvironmentVariableW(L"PON_ONLINE_SESSION", online ? L"1" : nullptr);
    const std::vector<coop::GameplayValue> locked = online ? coop::GameplayValues() : std::vector<coop::GameplayValue>{};
    // tests: PON_F1_SCRIPT / PON_F1_PAGE become the launcher over the game's ETM_LAUNCHER_SCRIPT / ETM_LAUNCHER_PAGE
    if (const char* e = std::getenv("PON_F1_SCRIPT")) SetEnvironmentVariableA("ETM_LAUNCHER_SCRIPT", e);
    if (const char* e = std::getenv("PON_F1_PAGE")) SetEnvironmentVariableA("ETM_LAUNCHER_PAGE", e);
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    const std::wstring dir = ExeDir().wstring();
    // LOCAL (PON) agent/netroom: ETM_LAUNCHER_REG holds THIS process's row registry address (Reg()); a child that inherits it
    // reads a foreign pointer at start and dies (access violation before its log opened: run room_20261223_191332_f1a,
    // exit 0xC0000005). Hidden from the child only, put back at once (the game module's own copy may still look it up).
    char reg[40] = {};
    const bool had_reg = GetEnvironmentVariableA("ETM_LAUNCHER_REG", reg, sizeof(reg)) > 0;
    SetEnvironmentVariableA("ETM_LAUNCHER_REG", nullptr);
    const BOOL started = CreateProcessW(exe, line.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi);
    if (had_reg) SetEnvironmentVariableA("ETM_LAUNCHER_REG", reg);
    if (!started) return false;
    CloseHandle(pi.hThread);
    g_over_game = pi.hProcess;
    LOGR("launcher over the game: opened (game paused, frame generation off)");
    // LOCAL (PON) agent/int: a full-screen game window covers the launcher's own window (playtest: F1 showed nothing): the
    // game window is minimised while the launcher is up and comes back when it closes
    HWND gw = static_cast<HWND>(Window());
    const bool hide = gw && Get().display_mode != DisplayMode::Windowed && !Background();  // LOCAL (PON)
    if (hide) {
        AllowSetForegroundWindow(pi.dwProcessId);
        ShowWindow(gw, SW_MINIMIZE);
    }
    HANDLE h = pi.hProcess;
    std::thread([h, hide, locked] {
        WaitForSingleObject(h, INFINITE);
        if (HWND w0 = static_cast<HWND>(Window()); hide && w0) ShowWindow(w0, SW_RESTORE);
        DWORD code = 0;
        GetExitCodeProcess(h, &code);
        Load();
        if (!locked.empty() && coop::RestoreGameplay(locked))  // LOCAL (PON) agent/netroom
            LOGR("launcher over the game: online session: a gameplay setting was changed: kept as both games started (both must match)");
        ApplyDisplay();
        HWND w = static_cast<HWND>(Window());
        if (code == 3) {  // LOCAL (PON): Quit game
            LOGR("launcher over the game: Quit game");
            if (w) PostMessageW(w, WM_CLOSE, 0, 0);
            return;
        }
        LOGR("launcher over the game: closed (exit code %lu), settings read again", static_cast<unsigned long>(code));  // LOCAL (PON) agent/netroom: the code
        if (w && !Background()) {  // LOCAL (PON): never in a self test
            AllowSetForegroundWindow(GetCurrentProcessId());
            keybd_event(VK_MENU, 0, 0, 0);
            keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
            SetForegroundWindow(w);
        }
    }).detach();
    return true;
}

// ---------------------------------------------------------------- the launcher

namespace {

enum class Screen { Main, Disc, Starting };
enum class Zone { List, Side };
// LOCAL (PON): the left column, top down (the looks, Save and Reset live in the settings panel now)
enum Side { kSideFix, kSidePlay, kSideControls, kSidePacks, kSideCheck, kSideLocal, kSideOnline, kSidePair, kSideQuit };

// a scripted test: "t:cmd" pairs, t in seconds from the start; cmd = up down left right a b lb rb start x f1 (presses, as
// from a controller), kb / xbox / ps (prompt style), shot=<name>, drop=<file> (as if dropped), key=<letter> (for a key row
// that waits), quit
struct Step {
    double at;
    std::string cmd;
};
std::vector<Step> ReadScript() {
    std::vector<Step> out;
    const char* s = std::getenv("ETM_LAUNCHER_SCRIPT");
    if (!s) return out;
    std::string all = s;
    size_t pos = 0;
    while (pos < all.size()) {
        size_t end = all.find(',', pos);
        if (end == std::string::npos) end = all.size();
        std::string item = all.substr(pos, end - pos);
        const size_t colon = item.find(':');
        if (colon != std::string::npos) out.push_back({std::atof(item.c_str()), item.substr(colon + 1)});
        pos = end + 1;
    }
    return out;
}

struct Warning {
    int page;
    Row* row;
    std::string text;
};

struct Ui {
    bool in_game = false, test = false;
    std::vector<Page> pages;
    int page = 1, focus = 0;
    Zone zone = Zone::List;
    int side = kSidePlay, bottom = 0;  // bottom: Game folder 0 or Credits 1 on the pair row
    int act = 0;                       // LOCAL (PON): the settings panel's Save 0 or Reset 1, when focus is past the last row
    Look look = kRemastered;
    Screen screen = Screen::Main;
    bool fix_open = false;
    int fix_focus = -1;  // -1 the OK button, else a row's Go to setting
    float scroll = 0, scroll_target = 0;
    int listen = -1;  // a key row waiting for its key
    bool listen_armed = false;
    double listen_since = 0;
    int device = 1;  // 0 keyboard, 1 Xbox, 2 PlayStation, 3 Nintendo (LOCAL (PON) agent/prompts)
    double start_at = 0;
    bool play = false, done = false;
    // the disc screens
    bool cancelled = false, disc_busy = false, play_after = false;
    int disc_focus = 0;
    std::string disc_file;          // its name, shown
    std::wstring disc_path;         // the file being checked
    std::string wrong_title, wrong_body, wrong_found;
    int page_dir = 1;  // LOCAL (PON): which way the page list slides
    double page_at = -10;  // the green sweep when the page changes
    // LOCAL (PON): the dropdown list of a row (Accept on a Choice, Steps or Resolution row)
    int dd = -1, dd_hi = 0;           // the row it belongs to (-1 closed), the highlighted entry
    double dd_at = 0;                 // when it opened (the ease in)
    float dd_scroll = 0;              // entries scrolled off the top, in pixels
    float dd_x = 0, dd_w = 0, dd_mid = 0, dd_top = 0, dd_bot = 0;  // where the row is, set as the rows are drawn

    std::vector<Row*> Rows() {
        std::vector<Row*> v;
        for (Row& r : pages[page].rows)
            if (!r.visible || r.visible()) v.push_back(&r);
        return v;
    }
    std::vector<Warning> Warnings() {
        std::vector<Warning> w;
        for (int p = 0; p < int(pages.size()); p++)
            for (Row& r : pages[p].rows)
                if (r.warn && (!r.visible || r.visible()))
                    if (std::string t = r.warn(); !t.empty()) w.push_back({p, &r, t});
        return w;
    }
    void SetPage(int p) {
        page_dir = p >= page ? 1 : -1;
        dd = -1;
        page = (p + int(pages.size())) % int(pages.size());
        focus = 0;
        zone = Zone::List;
        scroll = scroll_target = 0;
        page_at = ImGui::GetTime();
    }
    void GoTo(const Warning& w) {
        page = w.page;
        auto rows = Rows();
        for (int i = 0; i < int(rows.size()); i++)
            if (rows[i] == w.row) focus = i;
        zone = Zone::List;
        page_at = ImGui::GetTime();
    }
    static bool IsToggle(Row& r) {
        return r.toggle && !r.info;
    }
    static bool Changes(Row& r) { return !r.info && !r.action && !r.bind && !r.soon; }
    void PickLook(int l) {
        look = Look(std::clamp(l, 0, int(kLooks) - 1));
        Apply(look);
        Note("Look: " + std::string(kLookName[look]) + ". Not saved yet");
    }
    void Change(Row& r, int dir) {
        if (!Changes(r)) return;
        r.step(dir);
        Note("Not saved yet");
    }
    void Activate(Row& r) {
        if (r.soon || r.info) return;
        if (r.bind) {
            listen = focus;
            listen_armed = false;
            listen_since = ImGui::GetTime();
            return;
        }
        if (r.action) {
            r.step(1);
            return;
        }
        if (IsToggle(r)) Change(r, 1);
        else if (r.list && Changes(r)) {  // LOCAL (PON): open the dropdown
            dd = focus;
            dd_hi = std::clamp(r.list_cur ? r.list_cur() : 0, 0, std::max(0, int(r.list().size()) - 1));
            dd_at = ImGui::GetTime();
            dd_scroll = 1e9f;  // snaps to the highlighted entry
        }
    }
    void DoSave() {
        if (test && !std::getenv("PON_LAUNCHER_SAVE_TEST")) {  // LOCAL (PON): PON_LAUNCHER_SAVE_TEST=1 writes (tests of saving)
            Note("Settings saved (test run: not written)");
            return;
        }
        std::vector<std::string> ignore;
        Validate(true, ignore);
        Save();
        Note("Settings saved");
        g_dirty = false;  // LOCAL (PON) agent/launcher3
    }
    double reset_armed = -100;  // LOCAL (PON) agent/launcher3: Reset asks for a second press (Play saves, so one stray press lost everything)
    void Defaults() {
        const double t = ImGui::GetTime();
        if (t - reset_armed > 4) {
            reset_armed = t;
            Note("Press Reset again to confirm");
            return;
        }
        reset_armed = -100;
        ResetAll();
        look = kRemastered;
        LogSettings();  // LOCAL (PON)
        Note("Back to defaults. Not saved yet");
    }
    void Quit() {
        if (in_game) g_quit_game = true;
        done = true;
    }
    void Check(const std::wstring& path) {  // the disc screen's three steps for this file
        disc_path = path;
        disc_file = PathText(fs::path(path).filename());
        cancelled = false;
        wrong_title.clear();
        disc_focus = 0;
        setup::Choose(path);
        disc_busy = true;
    }
};

}  // namespace

bool RunLauncher() {
    const wchar_t* line = GetCommandLineW();
    const char* skip = std::getenv("ETM_NO_LAUNCHER");
    const bool in_game = std::wcsstr(line, L"--in-game-launcher") != nullptr;
    if (!in_game && ((skip && !std::strcmp(skip, "1")) || std::wcsstr(line, L"--no-launcher") || std::wcsstr(line, L"--relaunched")))
        return true;

    std::vector<Step> script = ReadScript();
    const char* shot_dir = std::getenv("ETM_LAUNCHER_SHOT");
    const char* size_env = std::getenv("ETM_LAUNCHER_SIZE");
    int want_w = 0, want_h = 0;
    if (size_env) std::sscanf(size_env, "%dx%d", &want_w, &want_h);
    const bool test = !script.empty() || want_w > 0;

    std::error_code ec;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    std::wstring cls = std::wstring(kGame.name) + L"Launcher";
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = LauncherProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.hbrBackground = CreateSolidBrush(RGB(3, 6, 4));
    wc.lpszClassName = cls.c_str();
    RegisterClassExW(&wc);
    RECT rc{0, 0, want_w > 0 ? want_w : 1280, want_h > 0 ? want_h : 760};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    if (want_w > 0) g_test_window = {rc.right - rc.left, rc.bottom - rc.top};
    // LOCAL (PON): a test window is never seen: off every screen, no taskbar button, never active
    HWND hwnd = CreateWindowExW(test ? WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW : 0, cls.c_str(), L"Path of Neo Remastered (Xbox Recomp) Launcher \u2013 by TheRealAfsan" /* LOCAL (PON) */, WS_OVERLAPPEDWINDOW, test ? -32000 : CW_USEDEFAULT,
                                test ? -32000 : CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, inst, nullptr);
    Gfx gfx;
    if (!hwnd || !gfx.Create(hwnd)) {
        LOGW("launcher: no window or no Direct3D 11, starting the game");
        if (hwnd) DestroyWindow(hwnd);
        return true;
    }
    g_gfx = &gfx;
    g_device = gfx.device.Get();
    g_close = false;
    const bool ole = SUCCEEDED(OleInitialize(nullptr));
    if (!ole || FAILED(RegisterDragDrop(hwnd, &g_drop_target))) DragAcceptFiles(hwnd, TRUE);
    g_game = in_game ? GameProbe{} : ProbeGame();
    if (const char* f = std::getenv("ETM_LAUNCHER_FIRST"); f && !std::strcmp(f, "1")) g_game = GameProbe{};
    if (const char* d = std::getenv("ETM_LAUNCHER_DROP")) g_dropped = fs::u8path(d).wstring();
    if (test) {
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        SetWindowPos(hwnd, HWND_BOTTOM, -32000, -32000, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);  // LOCAL (PON): offscreen
        { RECT wr{}; GetWindowRect(hwnd, &wr); LOGR("launcher: test window at %ld,%ld (offscreen)", wr.left, wr.top); }
    } else if (Background()) {
        Mode full = Desktop();
        SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, int(full.width), int(full.height), SWP_NOACTIVATE | SWP_SHOWWINDOW);
    } else {
        Maximise(hwnd);
        SetForegroundWindow(hwnd);
    }

    g_monitor = ReadMonitor(hwnd);
    g_gpu = ReadGpu(gfx.device.Get());
    g_have_pack = HaveTexturePack();
    g_saves = ReadSaves();
    g_note.clear();
    g_credits = false;
    g_open_disc = 0;
    g_quit_game = false;
    LOGR("launcher: monitor %ux%u %u Hz %s, %s%s", g_monitor.width, g_monitor.height, g_monitor.hz, g_monitor.shape.c_str(), g_gpu.c_str(),
         in_game ? ", over the game" : "");

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(gfx.device.Get(), gfx.context.Get());
    input::Init();
    input::SetRaw(true);

    // LOCAL (PON): a first start (no settings file yet) begins on the Remastered look, not on the raw defaults (which left bloom,
    // ambient occlusion and the rest off); the card's upscaler / Reflex / frame generation defaults came from Load already
    if (!in_game && !fs::exists(ExeDir() / kGame.settings, ec)) {
        Apply(kRemastered);
        LOGR("launcher: first start, no %s yet: the Remastered look", kGame.settings);
        LogSettings();  // LOCAL (PON): what a first run really starts with
    }

    Ui ui;
    ui.in_game = in_game;
    ui.test = test;
    ui.pages = Pages(in_game);
    ui.page = 0;  // LOCAL (PON): opens on the Feature set with PLAY focused
    ui.zone = Zone::Side;
    ui.side = kSidePlay;
    for (int i = 0; i < kLooks; i++)
        if (Differences(Look(i)).empty()) ui.look = Look(i);
    if (const char* p = std::getenv("ETM_LAUNCHER_PAGE")) {  // tests: open on a page, its row named after a colon
        const std::string want = p, name = want.substr(0, want.find(':')), row = want.find(':') == std::string::npos ? "" : want.substr(want.find(':') + 1);
        for (int i = 0; i < int(ui.pages.size()); i++)
            if (ui.pages[i].name == name || (BetaPage(name) && BetaPage(ui.pages[i].name))) ui.page = i, ui.zone = Zone::List;  // LOCAL (PON) agent/launcher3
        auto rows = ui.Rows();
        for (int i = 0; i < int(rows.size()); i++)
            if (rows[i]->label == row) ui.focus = i;
    }
    {  // LOCAL (PON): the start screen's art from the player's own game
        const GameProbe art = in_game ? ProbeGame() : g_game;
        if (art.state == 1) LoadArtFromGame(art.path);
    }
    if (!in_game && g_game.state != 1) ui.screen = Screen::Disc;
    // LOCAL (PON): music: never in a test, except PON_LAUNCHER_MUSIC=analyse (decodes and logs, opens no sound device)
    const char* music_env = std::getenv("PON_LAUNCHER_MUSIC");
    const bool music_ok = !in_game && (!test || (music_env && !std::strcmp(music_env, "analyse")));
    launcher::SetMusicFile(Get().launcher_music_file);
    launcher::SetMusicVolume(float(Get().vol_master) / 100.0f);
    if (music_ok) launcher::StartMusic(Get().launcher_music);
    // LOCAL (PON): the entrance animation
    const char* intro_env = std::getenv("ETM_LAUNCHER_INTRO");
    const bool intro_on = !in_game && ui.screen == Screen::Main && Get().launcher_intro && (!test || (intro_env && *intro_env == '1'));
    double intro_prev = -1, intro_fixed = -1, pv_at = -10;
    std::string pv_sig, pv_sig_now;  // LOCAL (PON)
    int pv_page = -1, pv_focus = -2;
    int intro_frames = 0;

    uint32_t before = ~0u;
    double repeat = 0, tick_off = 0, tick_on = 0, last_press = -10, last_tick = -10;
    int family = 0;
    ImVec2 mouse_before{};
    size_t script_at = 0;
    double script_t0 = -1;
    int forced_device = -1;
    std::string pending_shot;
    int shot_wait = 0;

    while (!ui.done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (g_close) break;
        launcher::mp::RoomPoll();  // LOCAL (PON) agent/netroom: the online room's packets, also while minimised
        launcher::online::Poll();  // LOCAL (PON) agent/launcher2: the lobby's answers, the room's heartbeat, quick match
        const bool focused = GetForegroundWindow() == hwnd;
        const uint32_t pad_held = HeldPad(family);
        const uint32_t key_held = focused ? HeldKeys() : 0;
        if (IsIconic(hwnd) || !gfx.target) {
            before = ~0u;
            Sleep(30);
            continue;
        }

        // the fonts follow the window's scale
        RECT cr{};
        GetClientRect(hwnd, &cr);
        const float W = float(std::max<LONG>(cr.right, 1)), H = float(std::max<LONG>(cr.bottom, 1));
        float s = H / 1080.0f;
        if (W / s < 1280) s = W / 1280.0f;
        if (std::fabs(s - g_fonts.scale) > 0.01f || g_fonts.dirty) {
            g_fonts.Build(s);
            ImGui_ImplDX11_InvalidateDeviceObjects();
            ImGui_ImplDX11_CreateDeviceObjects();
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        TrimPictures();  // LOCAL (PON): before anything of this frame is drawn
        ImGui::NewFrame();
        const double now = ImGui::GetTime();
        if (script_t0 < 0) script_t0 = now;

        // the script
        uint32_t scripted = 0;
        while (script_at < script.size() && now - script_t0 >= script[script_at].at && pending_shot.empty()) {
            const std::string c = script[script_at++].cmd;
            static const std::pair<const char*, uint32_t> kNames[] = {{"up", kUp}, {"down", kDown}, {"left", kLeft}, {"right", kRight},
                                                                      {"a", kAccept}, {"b", kBack}, {"lb", kPrev}, {"rb", kNext},
                                                                      {"start", kStart}, {"x", kMusic}, {"f1", kResume}};
            for (auto& [n, bit] : kNames)
                if (c == n) scripted |= bit;
            if (c == "kb") forced_device = 0;
            else if (c == "xbox") forced_device = 1;
            else if (c == "ps") forced_device = 2;
        else if (c == "switch") forced_device = 3;  // LOCAL (PON) agent/prompts
            else if (c.rfind("shot=", 0) == 0) pending_shot = c.substr(5), shot_wait = 0;
            else if (c.rfind("drop=", 0) == 0) g_dropped = fs::u8path(c.substr(5)).wstring();
            // LOCAL (PON) agent/netroom: type=<text> types it as the keyboard does (the window's characters); enter / esc: those keys
            else if (c.rfind("type=", 0) == 0) { for (char ch : c.substr(5)) ImGui::GetIO().AddInputCharacter(static_cast<unsigned char>(ch)); }
            else if (c == "enter") ImGui::GetIO().AddInputCharacter(13);
            else if (c == "esc") ImGui::GetIO().AddInputCharacter(27);
            else if (c.rfind("key=", 0) == 0 && ui.listen >= 0) {
                auto rows = ui.Rows();
                if (ui.listen < int(rows.size()) && rows[ui.listen]->bind) rows[ui.listen]->bind(std::toupper(static_cast<unsigned char>(c[4])));
                ui.listen = -1;
                Note("Not saved yet");
            } else if (c.rfind("intro=", 0) == 0) intro_fixed = std::atof(c.c_str() + 6) / 1000.0;  // LOCAL (PON): hold the entrance at this many ms
            else if (c == "quit") ui.done = true;
            // LOCAL (PON) agent/launcher2: open=online / open=local, ui=<widget of that screen>, roomcode=<code box>, name=<name>
            else if (c == "open=online") launcher::online_ui::OpenOnline();
            else if (c == "open=local") launcher::online_ui::OpenLocal();
            else if (c.rfind("ui=", 0) == 0) launcher::online_ui::Test(c.substr(3));
            else if (c.rfind("joinroom=", 0) == 0) launcher::online::Join(c.substr(9));
            else if (c.rfind("name=", 0) == 0) app::coop::Get().name = app::coop::CleanName(c.substr(5));
            if (scripted) break;  // one press a frame
        }

        uint32_t press = Pressed(pad_held | key_held, before, now, repeat);
        // a controller counts only while the launcher has the focus. LOCAL (PON) agent/controls2: a self test (never focused)
        // with PON_LAUNCHER_PAD_UNFOCUSED=1 reads its simulated pad anyway, to prove the pad path
        static const bool pad_unfocused = Background() && std::getenv("PON_LAUNCHER_PAD_UNFOCUSED") != nullptr;
        if (!focused && !(pad_unfocused && (press & pad_held))) press = 0;
        if (press & key_held) ui.device = 0;
        else if (press & pad_held) ui.device = (family == 2 || family == 3) ? 2 : family == 4 ? 3 : 1;  // LOCAL (PON) agent/prompts: Switch labels
        press |= scripted;
        {  // LOCAL (PON): the entrance clock; the first frame (fonts, pictures) does not count; any input finishes it
            const double dt = intro_prev < 0 ? 0 : now - intro_prev;
            intro_prev = now;
            if (intro_fixed >= 0) g_intro.t = intro_fixed;
            else if (intro_on && g_intro.t < kIntroLength) {
                if (intro_frames++ >= 1) g_intro.t += std::min(dt, 0.033);
                if (press || ImGui::IsMouseClicked(0) || ImGui::IsMouseClicked(1) || ImGui::GetIO().MouseWheel != 0) g_intro.t = kIntroLength;
            }
            g_intro.on = intro_on && g_intro.t < kIntroLength;
            g_anim.on = Get().launcher_intro && (!test || (intro_env && *intro_env == '1'));
            g_anim.dt = std::min(dt, 0.05);
            g_anim.now = now;
            if (const char* sl = std::getenv("ETM_LAUNCHER_ANIM_SLOW")) g_anim.slow = std::max(1.0f, float(std::atof(sl)));
        }
        if (forced_device >= 0) ui.device = forced_device;
        if (ui.play) press = 0;  // after Play nothing is read
        if (press) last_press = now;
        {  // LOCAL (PON): diagnosis: every press (bit 1 up 2 down 4 left 8 right 16 A 32 B 64 LB 128 RB 256 Start 1024 Resume) with what is held
            static double last_frame = 0;
            if (last_frame > 0 && now - last_frame > 0.3) LOGR("launcher: slow frame, %.0f ms (t=%.2f)", (now - last_frame) * 1000.0, now);
            last_frame = now;
            if (press) LOGR("launcher: press 0x%x (pad held 0x%x, keys 0x%x) page %d focus %d zone %d", press, pad_held, key_held, int(ui.page), ui.focus, int(ui.zone));
        }

        // a short tick in the pad for every move or page change
        // LOCAL (PON): one tick at a time and at most one every 0.25 s. Fast back-and-forth presses used to send an off and an on
        // to the pad every 25 ms (a DualSense over Bluetooth then jammed: it buzzed and the launcher stopped answering)
        if (focused && !ui.play && (press & pad_held & (kUp | kDown | kLeft | kRight | kPrev | kNext)) &&
            tick_off <= 0 && tick_on <= 0 && now - last_tick > 0.25) {
            tick_on = now;
            last_tick = now;
        }
        if (tick_on > 0 && now >= tick_on) {
            input::Rumble(0, 0x5000, 0xB000);
            tick_off = now + 0.075;
            tick_on = 0;
        }
        if (tick_off > 0 && now >= tick_off) {
            input::Rumble(0, 0, 0);
            tick_off = 0;
        }

        // a key row waiting for its key: nothing else reacts
        if (ui.listen >= 0) {
            press = 0;
            int found = -1;
            for (int vk = 1; vk < 255 && found < 0 && focused; vk++) {
                if (vk == VK_ESCAPE || vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN) continue;
                if (GetAsyncKeyState(vk) & 0x8000) found = vk;
            }
            if (found < 0) ui.listen_armed = true;
            else if (ui.listen_armed) {
                auto rows = ui.Rows();
                if (ui.listen < int(rows.size()) && rows[ui.listen]->bind) rows[ui.listen]->bind(found);
                ui.listen = -1;
                before = ~0u;
                Note("Not saved yet");
            }
            if (ui.listen >= 0 && ((focused && (GetAsyncKeyState(VK_ESCAPE) & 0x8000)) || now - ui.listen_since > 10)) {
                ui.listen = -1;
                before = ~0u;
            }
        }

        ImGuiIO& io = ImGui::GetIO();
        const float jump = std::fabs(io.MousePos.x - mouse_before.x) + std::fabs(io.MousePos.y - mouse_before.y);
        const bool moved = jump > 6 && now - last_press > 0.6 && !test;
        mouse_before = io.MousePos;
        bool click = ImGui::IsMouseClicked(0) && !ui.play && !test && ui.listen < 0;
        const float wheel = test ? 0 : io.MouseWheel;
        // LOCAL (PON): the Multiplayer page (launcher_mp.cpp): its text entry takes every key while open (typed letters
        // come as characters, so keyboard Accept / Back / page keys are left out); Host / Join / Quick Match start the game
        static_assert(kUp == launcher::mp::kUp && kAccept == launcher::mp::kAccept && kStart == launcher::mp::kStart, "launcher_mp.h");
        auto font_of = [](int f, int z) { return g_fonts.Get(Family(f), z); };
        launcher::mp::SetDevice(ui.device);  // LOCAL (PON): the key names in the text entry and the room
        const bool was_typing = launcher::mp::EditOpen();
        const bool online_up = launcher::online_ui::IsOpen(), room_up = launcher::mp::RoomOpen();
        // LOCAL (PON) agent/launcher2: the Online / Local co-op screen, under the text entry and the direct-code room
        if (online_up)
            launcher::online_ui::Frame(was_typing || room_up ? 0 : press, !was_typing && !room_up && click, !was_typing && !room_up && moved,
                                       ImGui::GetForegroundDrawList(), s, W / s, H / s, font_of);
        if (launcher::mp::EditOpen()) {
            if (launcher::mp::EditFrame(!was_typing ? 0u : press & ~(key_held & ~uint32_t(kUp | kDown | kLeft | kRight)), ImGui::GetForegroundDrawList(), s,
                                        W / s, H / s, font_of))
                Note("Not saved yet");
            press = 0, click = false;
        } else if (launcher::mp::RoomOpen()) {  // LOCAL (PON) agent/netroom: the online room (code, waiting, connected, errors)
            if (launcher::mp::RoomFrame(press, ImGui::GetForegroundDrawList(), s, W / s, H / s, font_of)) {
                launcher::mp::RoomCancel();
                launcher::mp::OpenJoinEntry();
            }
            press = 0, click = false;
        }
        if (online_up || launcher::online_ui::IsOpen()) press = 0, click = false;
        if (launcher::online_ui::TakePlayLocal() && !in_game) ui.play = true;
        if (pending_shot.empty())
            if (std::string os = launcher::online_ui::TakeShot(); !os.empty()) pending_shot = os, shot_wait = 0;
        if (pending_shot.empty())  // LOCAL (PON) agent/netroom: tests: each new room screen once (PON_ROOM_AUTOSHOT=1)
            if (std::string rs = launcher::mp::RoomTakeShot(); !rs.empty()) pending_shot = rs, shot_wait = 0;
        if (launcher::mp::TakePlay() && !in_game) ui.play = true;

        launcher::SetMusicVolume(float(Get().vol_master) / 100.0f);  // LOCAL (PON)
        launcher::MusicOn(Get().launcher_music && music_ok && !ui.play);  // LOCAL (PON): fades out as soon as Play is pressed
        if ((press & kMusic) && launcher::HaveMusic()) {
            Get().launcher_music = !Get().launcher_music;
            if (!test) SaveFlag("launcher_music", Get().launcher_music);
        }

        Canvas c;
        c.dl = ImGui::GetBackgroundDrawList();
        c.s = s;
        const float iw = W / s, ih = H / s;

        // ---- the background. LOCAL (PON): the main menu's code fractals, from the player's own game,
        // faint behind the panels; the disc screens (no game yet) keep the built-in drawing and the falling code
        const double t_anim = test ? 40.0 : now;
        const bool game_art = g_game_art.count("rpgA") != 0;
        // the menu's backdrop in a box: fractals tinted green as the game does
        auto backdrop = [&](float x, float y, float w, float h, float bright) {
            c.dl->PushClipRect(c.P(x, y), c.P(x + w, y + h), true);
            // LOCAL (PON): upright (turned, the pictures' own grid lines crossed the screen like a stock-picture watermark)
            const ImU32 g1 = Hex(0x4DFF9E, int(255 * bright)), g2 = Hex(0x2FE07A, int(200 * bright));
            const float u = std::max(w, h * 1.3f);
            ImgTurned(c, Pic("game:rpgA"), x + w * 0.22f, y + h * 0.18f, u * 0.75f, 0.0f, g1);
            ImgTurned(c, Pic("game:rpgC"), x + w * 0.80f, y + h * 0.26f, u * 0.62f, 0.0f, g2);
            ImgTurned(c, Pic(g_game_art.count("rpgB") ? "game:rpgB" : "game:rpgC"), x + w * 0.38f, y + h * 0.95f, u * 0.66f, 0.0f, g2);
            ImgTurned(c, Pic(g_game_art.count("rpgD") ? "game:rpgD" : "game:rpgA"), x + w * 0.88f, y + h * 0.88f, u * 0.55f, 0.0f, g2);
            ImgTurned(c, Pic("game:rays"), x + w * 0.5f, y + h * 0.3f, u * 0.45f, 0.0f, Hex(0x7DFFB0, int(90 * bright)));
            c.dl->PopClipRect();
        };
        const int bg_v = IntroBegin(c.dl);  // LOCAL (PON): the entrance
        if (!game_art) {
            const float shape = W / H;
            const char* bg = in_game ? "bg_paused" : shape > 3.0f ? "bg_32x9" : shape > 2.0f ? "bg_21x9" : "bg_16x9";
            c.Picture(Pic(bg), 0, 0, iw, ih);
            const bool disc = ui.screen == Screen::Disc;
            const ImU32 a = Hex(0x020604, disc ? 184 : in_game ? 158 : 194);
            const ImU32 b = Hex(0x020604, disc ? 214 : in_game ? 158 : 143);
            if (disc) {
                c.dl->AddRectFilledMultiColor(c.P(0, 0), c.P(iw * 0.34f, ih), a, b, b, a);
                c.Rect(iw * 0.34f, 0, iw * 0.66f + 1, ih, b);
            } else {
                c.dl->AddRectFilledMultiColor(c.P(0, 0), c.P(iw * 0.6f, ih), a, b, b, a);
                c.dl->AddRectFilledMultiColor(c.P(iw * 0.6f, 0), c.P(iw, ih), b, a, a, b);
            }
            if (!in_game) Rain(c, iw, ih, t_anim, 0.2f);
        } else {
            c.Rect(0, 0, iw, ih, Hex(0x010805));
            backdrop(0, 0, iw, ih, 0.42f);
            c.dl->AddRectFilledMultiColor(c.P(0, 0), c.P(iw, ih * 0.5f), Hex(0x000603, 120), Hex(0x000603, 120), Hex(0x000603, 0), Hex(0x000603, 0));
            c.dl->AddRectFilledMultiColor(c.P(0, ih * 0.5f), c.P(iw, ih), Hex(0x000603, 0), Hex(0x000603, 0), Hex(0x000603, 150), Hex(0x000603, 150));
        }
        IntroEnd(c.dl, bg_v, IntroP(0, 0.55));

        // ---- shared layout (LOCAL (PON)): three columns, the left one with the buttons, the middle one a picture, the
        // right one the settings; below 1750 design pixels across the middle one goes
        const bool narrow = iw < 1750;
        const float cont_w = std::min(iw, 3700.0f);
        const float pad_x = 56, gap = 30, side_w = narrow ? 420 : iw < 2100 ? 440 : 470, set_w = narrow ? std::min(760.0f, cont_w - 2 * pad_x - side_w - gap) : iw < 2100 ? 610 : 640;
        const float x0 = (iw - cont_w) / 2 + pad_x, cw = cont_w - 2 * pad_x;
        const float top_y = 30, bot_y = ih - 28;
        const float sx = x0 + cw - set_w;                   // the settings panel
        const float mx = x0 + side_w + gap, mw = narrow ? 0 : sx - gap - mx;  // the middle picture
        auto rows = ui.Rows();
        int n = int(rows.size());
        ui.focus = std::clamp(ui.focus, -1, n);
        const auto warnings = ui.Warnings();
        std::vector<std::string> generic;
        Validate(false, generic);
        const int fixes = int(warnings.size() + generic.size());
        const auto diff = Differences(ui.look);
        const bool custom = !diff.empty();
        std::vector<int> side_items;
        if (fixes) side_items.push_back(kSideFix);
        side_items.push_back(kSidePlay);
        side_items.push_back(kSideControls);
        side_items.push_back(kSidePacks);
        if (!in_game) side_items.push_back(kSideCheck);
        if (!in_game) side_items.push_back(kSideLocal), side_items.push_back(kSideOnline);  // LOCAL (PON) agent/launcher2
        side_items.push_back(kSidePair);
        side_items.push_back(kSideQuit);
        if (std::find(side_items.begin(), side_items.end(), ui.side) == side_items.end()) ui.side = kSidePlay;
        const char* play_label = in_game ? "RESUME" : "PLAY GAME";
        const char* quit_label = in_game ? "QUIT GAME" : "QUIT";
        auto page_named = [&](const char* name) {
            for (int i = 0; i < int(ui.pages.size()); i++)
                if (ui.pages[i].name == name) return i;
            return -1;
        };
        auto side_do = [&](int item) {
            if (item == kSidePlay) ui.play = true;
            else if (item == kSideFix) ui.fix_open = true, ui.fix_focus = -1;
            else if (item == kSideControls && page_named("Controls") >= 0) ui.SetPage(page_named("Controls"));
            else if (item == kSidePacks && page_named("Packs") >= 0) ui.SetPage(page_named("Packs"));
            else if (item == kSideCheck) g_open_disc = 2;
            else if (item == kSideLocal) launcher::online_ui::OpenLocal();  // LOCAL (PON) agent/launcher2
            else if (item == kSideOnline) launcher::online_ui::OpenOnline();
            else if (item == kSidePair) {
                if (ui.bottom == 0) OpenFolder(ExeDir());
                else g_credits = true;
            } else if (item == kSideQuit) ui.Quit();
        };

        // ================================================================ input for the main screen
        if (ui.screen == Screen::Main && !ui.play) {
            if (g_credits) {
                if ((press & (kAccept | kBack | kStart)) || click) g_credits = false, click = false;
                press = 0;
            } else if (ui.fix_open) {
                const int m = int(warnings.size());
                if (press & kUp) ui.fix_focus = ui.fix_focus < 0 ? m - 1 : ui.fix_focus - 1;
                if (press & kDown) ui.fix_focus = ui.fix_focus >= m - 1 ? -1 : ui.fix_focus + 1;
                ui.fix_focus = std::max(ui.fix_focus, -1);
                if (press & kBack) ui.fix_open = false;
                else if (press & kAccept) {
                    if (ui.fix_focus >= 0 && ui.fix_focus < m) ui.GoTo(warnings[ui.fix_focus]);
                    ui.fix_open = false;
                }
                press = 0;
            }
            if (ui.dd >= 0) {  // LOCAL (PON): the dropdown has the keys: up and down move, Accept picks, Back closes
                rows = ui.Rows();
                n = int(rows.size());
                if (ui.dd >= n || ui.zone != Zone::List || !rows[ui.dd]->list) ui.dd = -1;
                else {
                    Row& r = *rows[ui.dd];
                    const int m = int(r.list().size());
                    if (press & kUp) ui.dd_hi = std::max(0, ui.dd_hi - 1);
                    if (press & kDown) ui.dd_hi = std::min(m - 1, ui.dd_hi + 1);
                    if (press & kBack) ui.dd = -1;
                    else if (press & kAccept) {
                        r.list_set(ui.dd_hi);
                        Note("Not saved yet");
                        ui.dd = -1;
                    }
                }
                press = 0;
            }
            if (press & (kPrev | kNext)) ui.SetPage(ui.page + ((press & kNext) ? 1 : -1));
            if ((press & kStart) || (in_game && (press & kResume))) ui.play = true;
            rows = ui.Rows();
            n = int(rows.size());
            ui.focus = std::clamp(ui.focus, -1, n);
            if (press & kBack) {
                if (ui.zone == Zone::List) ui.zone = Zone::Side, ui.side = kSidePlay;
                else ui.zone = Zone::List;
            } else if (ui.zone == Zone::List) {
                // -1 the looks, 0..n-1 the rows, n Save and Reset
                if (press & kUp) ui.focus = std::max(-1, ui.focus - 1);
                if (press & kDown) ui.focus = std::min(n, ui.focus + 1);
                if (ui.focus == -1) {
                    if (press & (kLeft | kRight)) ui.PickLook((custom ? int(kRemastered) : int(ui.look)) + ((press & kRight) ? 1 : -1));
                } else if (ui.focus == n) {
                    if (press & kLeft) ui.act = 0;
                    if (press & kRight) ui.act = 1;
                    if (press & kAccept) {
                        if (ui.act == 0) ui.DoSave();
                        else ui.Defaults();
                    }
                } else {
                    if (press & kLeft) ui.Change(*rows[ui.focus], -1);
                    if (press & kRight) ui.Change(*rows[ui.focus], 1);
                    if (press & kAccept) ui.Activate(*rows[ui.focus]);
                }
            } else if (ui.zone == Zone::Side) {
                int at = int(std::find(side_items.begin(), side_items.end(), ui.side) - side_items.begin());
                if (press & kUp) at = std::max(0, at - 1);
                if (press & kDown) at = std::min(int(side_items.size()) - 1, at + 1);
                ui.side = side_items[at];
                if (ui.side == kSidePair) {
                    if (press & kLeft) ui.bottom = 0;
                    if ((press & kRight) && ui.bottom == 0) ui.bottom = 1, press &= ~kRight;
                }
                if (press & kRight) ui.zone = Zone::List;  // over to the settings
                else if (press & kAccept) side_do(ui.side);
            }
            if (g_open_disc) {
                setup::Reset();
                if (g_open_disc == 2 && g_game.state == 1) {
                    ui.disc_path = g_game.path.wstring();
                    ui.disc_file = g_game.name;
                    setup::Check(g_game.path);
                    ui.disc_busy = true;
                }
                ui.cancelled = false;
                ui.screen = Screen::Disc;
                ui.disc_focus = 0;
                g_open_disc = 0;
                press = 0;
            }
        }
        const bool modal = ui.fix_open || ui.dd >= 0;  // LOCAL (PON): the dropdown too

        // ================================================================ the main screen
        auto chip = [&](float x, float cy, const char* t, int size = 14) {  // a key chip: a small cut box, mono text
            const float w = c.W(kMono, size, t) + 16, h = size + 10;
            CutFill(c, x, cy - h / 2, w, h, 5, Hex(0x0A3220, 220));
            CutLine(c, x, cy - h / 2, w, h, 5, Hex(0x78FFBE, 190), 1.3f);
            c.T(kMono, size, x + 8, cy - size * 0.66f, kMintText, t);
            return w;
        };
        // a button in the Selection_Bar shape; returns true when the mouse is over it
        auto button = [&](float x, float y, float w, float h, const char* label, bool focus, int size, int kind = 0, const char* key = nullptr) {
            const uint64_t bid = AnimId(std::string("b") + label);  // LOCAL (PON): press flash
            if ((focus && (press & kAccept)) || (click && !modal && c.Over(x, y, w, h))) g_flash_id = bid, g_flash_at = now;
            // LOCAL (PON) agent/lobby: Shinobi's button: a dark face with a white bar down each end; the chosen one of a
            // group is the white face; the focused one is lighter, with a white outline
            const float k = 10;
            const float hv = Hl(bid, focus);
            if (kind == 2) {
                CutFill(c, x, y, w, h, k, Art(focus ? 0xFFFFFF : 0xE4E4E4));
                if (focus) CutLine(c, x - 3, y - 3, w + 6, h + 6, k, IM_COL32_WHITE, 2.2f);
            } else {
                CutFill(c, x, y, w, h, k, Art(0x242424), Art(0x121212));
                if (hv > 0.01f) {
                    const int m0 = VtxMark(c.dl);
                    CutFill(c, x, y, w, h, k, Art(0x4A4A4A), Art(0x2A2A2A));
                    CutLine(c, x - 3, y - 3, w + 6, h + 6, k, IM_COL32_WHITE, 2.0f);
                    VtxFade(c.dl, m0, hv);
                }
                CutLine(c, x, y, w, h, k, Art(0x404040), 1.2f);
                c.Rect(x, y + 3, 4, h - 6, IM_COL32_WHITE, 2);
                c.Rect(x + w - 4, y + 3, 4, h - 6, IM_COL32_WHITE, 2);
            }
            if (g_anim.on && bid == g_flash_id && now - g_flash_at < 0.2 * g_anim.slow)  // press feedback
                CutFill(c, x, y, w, h, k, Hex(0xFFFFFF, int(110 * (1 - (now - g_flash_at) / (0.2 * g_anim.slow)))));
            const float sp = size * (kind == 1 ? 0.16f : 0.12f);
            const Family fam = kind == 1 ? kCond : kCondB;
            const float tw = c.SpacedW(fam, size, label, sp), ty = y + h / 2 - size * 0.62f;
            const ImU32 col = kind == 2 ? Art(0x0C0C0C) : IM_COL32_WHITE;
            c.Spaced(fam, size, x + w / 2 - tw / 2, ty, col, label, sp);
            if (key) c.Tr(kMono, 13, x + w - 20, y + h / 2 - 9, Hex(0xFFFFFF, 170), key);
            return !modal && !g_credits && c.Over(x, y, w, h);
        };
        // the hero: the start screen as the game shows it, its logo over the red pill and the code fractals
        auto hero = [&](float x, float y, float w, float h) {
            c.Rect(x, y, w, h, Art(0x021309));
            if (game_art) backdrop(x, y, w, h, 1.0f);
            else {
                c.Picture(Pic(W / H > 3.0f ? "bg_32x9" : W / H > 2.0f ? "bg_21x9" : "bg_16x9"), x, y, w, h);
                Rain(c, w, h, t_anim, 0.35f);
            }
            // a vignette
            const ImU32 d0 = Art(0x000804, 0), d1 = Art(0x000804, 200);
            c.dl->AddRectFilledMultiColor(c.P(x, y), c.P(x + w * 0.22f, y + h), d1, d0, d0, d1);
            c.dl->AddRectFilledMultiColor(c.P(x + w * 0.78f, y), c.P(x + w, y + h), d0, d1, d1, d0);
            c.dl->AddRectFilledMultiColor(c.P(x, y), c.P(x + w, y + h * 0.2f), d1, d1, d0, d0);
            c.dl->AddRectFilledMultiColor(c.P(x, y + h * 0.72f), c.P(x + w, y + h), d0, d0, d1, d1);
            const float cx = x + w / 2, cy = y + h * 0.43f, k = std::min(1.0f, h / 900);
            // the red pill and its glow
            Radial(c, cx, cy, 520 * k, 420 * k, Art(0xFF5A1E, 120));
            Radial(c, cx, cy, 260 * k, 230 * k, Art(0xFF8A3C, 90));
            {
                const float r = 66 * k, L = 84 * k, a = -0.5f, co = std::cos(a), si = std::sin(a);
                auto R = [&](float dx, float dy) { return ImVec2(cx + dx * co - dy * si, cy + dx * si + dy * co); };
                const ImVec2 t0 = R(0, -L), b0 = R(0, L);
                const int v0 = c.dl->VtxBuffer.Size;
                c.dl->PathArcTo(c.P(t0.x, t0.y), r * s, 3.1416f + a, 6.2832f + a, 24);
                c.dl->PathArcTo(c.P(b0.x, b0.y), r * s, 0.0f + a, 3.1416f + a, 24);
                c.dl->PathFillConvex(Art(0xB0121F));
                const ImVec2 l = R(-r, 0), rr = R(r, 0);
                Shade(c.dl, v0, c.P(l.x, l.y), c.P(rr.x, rr.y), Art(0x3A0006), Art(0xD41D2A));
                const ImVec2 h0 = R(-r * 0.45f, -L * 0.9f), h1 = R(-r * 0.45f, L * 0.4f);
                c.dl->AddLine(c.P(h0.x, h0.y), c.P(h1.x, h1.y), Art(0xFFD6D0, 70), 14 * k * s);
            }
            // the logo
            if (const Picture* logo = Pic("game:logo")) {
                const float lw = std::min(w * 0.8f, 1100.0f * k + 120), lh = lw * logo->h / logo->w;
                for (int i = 0; i < 8; i++) {
                    const float ang = i * 0.785f, d = 5 * k;
                    Img(c, logo, cx - lw / 2 + std::cos(ang) * d, cy - lh / 2 + std::sin(ang) * d, lw, lh, Art(0x5AFF8C, 34));
                }
                Img(c, logo, cx - lw / 2, cy - lh / 2, lw, lh);
            } else {
                SpacedC(c, kMono, 18, cx, cy - 150 * k, kG3, "THE MATRIX", 10);
                const float tw = c.SpacedW(kCond, 132, "PATH OF NEO", 4);
                GlowText(c, kCond, 132, cx - tw / 2, cy - 90 * k, Art(0xF2FFF5), Art(0x00FF41, 40), "PATH OF NEO", 4);
            }
            const float rw2 = c.SpacedW(kCondB, 40, "REMASTERED", 22);
            GlowText(c, kCondB, 40, cx - rw2 / 2 + 11, y + h * 0.645f, kMintText, Art(0x3CF08C, 60), "REMASTERED", 22);
            // while you play: the keys, on as many lines as they need
            {
                const std::pair<const char*, const char*> keys[] = {{"H", "shortcut menu"},  {"H then 1", "IMAX mode"},  {"F1", "this launcher"},
                                                                    {"F2", "motion blur"},   {"F4", "performance overlay"},
                                                                    {"F3", "frame generation"}, {"F11", "full screen"}};  // LOCAL (PON) agent/launcher3: F5 / F9 quick save was never built
                const float hx = x + 24, hw = w - 48;
                // the title beside the keys, or over them when that takes more than two lines
                auto fit = [&](float label_w) {
                    std::vector<std::vector<int>> lines(1);
                    float px = label_w;
                    for (int i = 0; i < int(std::size(keys)); i++) {
                        const float need = c.W(kMono, 14, keys[i].first) + 16 + 8 + c.W(kRegular, 17, keys[i].second) + 26;
                        if (px + need > hw - 30 && !lines.back().empty()) lines.emplace_back(), px = label_w;
                        lines.back().push_back(i), px += need;
                    }
                    return lines;
                };
                float label_w = c.SpacedW(kCondB, 19, "WHILE YOU PLAY", 4) + 26;
                auto lines = fit(label_w);
                const bool over = lines.size() > 2;
                if (over) label_w = 0, lines = fit(0);
                const float lh = 40, top = over ? 34.0f : 0.0f, hh = 18 + top + lh * lines.size(), hy = y + h - 24 - hh;
                Glass(c, hx, hy, hw, hh, 12, kEdge, Hex(0x0A3426, 190), Hex(0x041811, 230));
                c.Spaced(kCondB, 19, hx + 22, over ? hy + 14 : hy + 9 + lh / 2 - 12, kG3, "WHILE YOU PLAY", 4);
                for (size_t l = 0; l < lines.size(); l++) {
                    float kx = hx + 22 + label_w;
                    const float cy = hy + 9 + top + lh * l + lh / 2;
                    for (int i : lines[l]) {
                        kx += chip(kx, cy, keys[i].first) + 8;
                        c.T(kRegular, 17, kx, cy - 11, kBody, keys[i].second);
                        kx += c.W(kRegular, 17, keys[i].second) + 26;
                    }
                }
            }
        };
        // the caption over the bottom of a picture in the middle
        auto caption = [&](float x, float y, float w, float h, const char* kicker, const std::string& title, const std::string& body) {
            const float ch = 210;
            // LOCAL (PON): a dark scrim behind the caption, so it reads over a bright picture
            c.dl->AddRectFilledMultiColor(c.P(x, y + h - ch - 170), c.P(x + w, y + h - ch + 30), Hex(0x010A06, 0), Hex(0x010A06, 0), Hex(0x010A06, 225), Hex(0x010A06, 225));
            c.dl->AddRectFilled(c.P(x, y + h - ch + 30), c.P(x + w, y + h), Hex(0x010A06, 225));
            float yy = y + h - ch + 14;
            if (kicker && *kicker) c.Spaced(kMono, 14, x + 32, yy, kMintText, kicker, 4), yy += 26;
            std::string up = title;
            for (char& ch2 : up) ch2 = char(std::toupper(static_cast<unsigned char>(ch2)));
            c.Spaced(kCond, 42, x + 32, yy, kText, up.c_str(), 2);
            c.T(kRegular, 18, x + 32, yy + 54, kBody, body.c_str(), std::min(w - 64, 980.0f));
        };
        auto draw_main = [&] {
            rows = ui.Rows();
            n = int(rows.size());
            ui.focus = std::clamp(ui.focus, -1, n);
            const std::string pname = ui.pages[ui.page].name;
            Row* fr = ui.focus >= 0 && ui.focus < n ? rows[ui.focus] : nullptr;
            const bool sidef = ui.zone == Zone::Side;

            // ---------------------------------------------------------------- left column
            {
                const float lx = x0, lw = side_w;
                // the studio, bottom up
                const int studio_v = IntroBegin(c.dl);  // LOCAL (PON)
                const float studio_h = 122, sy = bot_y - studio_h;
                c.Rect(lx, sy, lw, 1, Hex(0x5CF0AA, 56));
                c.Spaced(kSerif, 22, lx, sy + 14, kCream, "TWILIGHT ORCHARD", 7);
                c.Spaced(kSerif, 13, lx + c.SpacedW(kSerif, 22, "TWILIGHT ORCHARD", 7) + 12, sy + 22, kPlum, "LTD", 4);
                c.T(kMono, 13, lx, sy + 50, kDim, "A Twilight Orchard recompilation \xC2\xB7 by");
                c.T(kMono, 13, lx + c.W(kMono, 13, "A Twilight Orchard recompilation \xC2\xB7 by "), sy + 50, kPlum, "TheRealAfsan");
                c.T(kRegular, 13, lx, sy + 76, Hex(0x6F9180),
                    "Requires your own original copy of The Matrix: Path of Neo (Xbox). Fan project, not affiliated with the game's owners.", lw);
                IntroEnd(c.dl, studio_v, IntroP(0.5, 0.4), 0, 18, s);
                const int screen_v = IntroBegin(c.dl);
                // your screen
                const float sh = 92, scy = sy - 16 - sh;
                Glass(c, lx, scy, lw, sh, 12);
                c.Spaced(kCondB, 17, lx + 22, scy + 12, kG3, "YOUR SCREEN", 3);
                const std::string res = std::to_string(g_monitor.width) + " x " + std::to_string(g_monitor.height) + "   " +
                                        (g_monitor.hz ? std::to_string(g_monitor.hz) + " Hz" : std::string());
                c.T(kMono, 22, lx + 22, scy + 34, kText, res.c_str());
                const std::string sub = g_monitor.shape == "16:9" ? "16:9: the standard view"
                                        : g_monitor.shape == "21:9" ? "21:9 ultrawide: the wide view is on"
                                        : g_monitor.shape == "32:9" ? "32:9 super ultrawide: the wide view is on"
                                                                     : g_monitor.shape + ": the picture follows your screen";
                c.T(kRegular, 15, lx + 22, scy + 64, kG3, sub.c_str());
                const std::string disc = in_game ? std::string("Game running") : g_game.state == 1 ? "Game disc ready" : g_game.state == 2 ? "Wrong disc version" : "Game disc missing";
                const float dw = c.W(kRegular, 15, disc.c_str());
                c.Rect(lx + lw - 22 - dw - 16, scy + 18, 8, 8, in_game || g_game.state == 1 ? Hex(0x00FF41) : kAmberIcon);
                c.Tr(kRegular, 15, lx + lw - 22, scy + 12, kDim, disc.c_str());
                c.Tr(kRegular, 15, lx + lw - 22, scy + 36, kDim, g_gpu.c_str());
                char ver[32];
                std::snprintf(ver, sizeof ver, "v%s", kVersion);
                c.Tr(kMono, 14, lx + lw - 22, scy + 64, kDim, ver);
                IntroEnd(c.dl, screen_v, IntroP(0.4, 0.45), -40, 0, s);
                // the card, top down
                const float card_y = top_y;
                const char* desc = in_game ? "The game is paused and ignores your controller until you resume. Changes here apply when you resume."
                                           : "The Xbox original, unplugged from the console and rebuilt for PC. Any resolution, 16:9 to 32:9, new light, sharper textures, and co-op as Neo and Trinity.";
                // the buttons, from the card down; the description gives way when the column is short
                const int nb = in_game ? 2 : 5;
                const float play_h = 88, bh = 54, sbh = 50, bgap = 8;  // LOCAL (PON) agent/launcher2: two more buttons
                const float stack_h = play_h + 16 + nb * (bh + bgap) + sbh + bgap + sbh;
                const float fix_h = fixes ? 46 + 12 : 0;
                const float avail = scy - 22 - card_y;
                float desc_h = c.H(kRegular, 17, desc, lw - 56);
                float card_h = 24 + 18 + 10 + 44 + 12 + desc_h + 24;
                if (card_h + 22 + fix_h + stack_h > avail) card_h = 24 + 18 + 10 + 44 + 20, desc_h = 0;
                const int card_v = IntroBegin(c.dl);  // LOCAL (PON)
                Glass(c, lx, card_y, lw, card_h);
                Brackets(c, lx, card_y, lw, card_h, 20);
                c.Spaced(kMono, 13, lx + 28, card_y + 24, kG3, in_game ? "PAUSED \xC2\xB7 THE MATRIX IS WAITING" : "XBOX RECOMPILATION \xC2\xB7 NATIVE PC", 3.5f);
                c.Spaced(kCond, 40, lx + 28, card_y + 50, kText, "PATH OF NEO", 2);
                c.Spaced(kCond, 40, lx + 28 + c.SpacedW(kCond, 40, "PATH OF NEO ", 2), card_y + 50, kG3, "REMASTERED", 2);
                if (desc_h > 0) c.T(kRegular, 17, lx + 28, card_y + 106, kBody, desc, lw - 56);
                IntroEnd(c.dl, card_v, IntroP(0.08, 0.5), -50, 0, s);
                float y = card_y + card_h + 22;
                const int fix_v = IntroBegin(c.dl);  // LOCAL (PON)
                if (fixes) {
                    const bool f = sidef && ui.side == kSideFix;
                    CutFill(c, lx, y, lw, 46, 11, Hex(0x2A1C04, 220), Hex(0x1A1203, 230));
                    CutLine(c, lx, y, lw, 46, 11, f ? Hex(0xFFE0A3) : Hex(0xFFB627, 150), f ? 2.2f : 1.4f);
                    c.Warn(lx + 16, y + 14, 18);
                    const std::string t = std::to_string(fixes) + (fixes == 1 ? " setting " : " settings ") + (generic.empty() ? "to check" : "will be corrected");
                    c.T(kSemi, 18, lx + 44, y + 12, Hex(0xFFCB63), t.c_str());
                    c.Tr(kSemi, 18, lx + lw - 16, y + 12, Hex(0xFFE0A3), "Review");
                    if (!modal && !g_credits && c.Over(lx, y, lw, 46)) {
                        if (moved) ui.zone = Zone::Side, ui.side = kSideFix;
                        if (click) side_do(kSideFix), click = false;
                    }
                    y += 46 + 12;
                }
                IntroEnd(c.dl, fix_v, IntroP(0.11, 0.5), -46, 0, s);
                const char* play_key = ui.device == 0 ? "P" : ui.device == 2 ? "OPTIONS" : ui.device == 3 ? "+" : "START";  // LOCAL (PON) agent/prompts
                struct B {
                    int item;
                    const char* label;
                };
                std::vector<B> items = {{kSidePlay, play_label}, {kSideControls, "CONFIGURE CONTROLS"}, {kSidePacks, "TEXTURE PACKS"}};
                if (!in_game) items.push_back({kSideCheck, "CHECK GAME FILES"});
                // LOCAL (PON) agent/launcher2: Shinobi's order
                if (!in_game) items.push_back({kSideLocal, "LOCAL CO-OP"}), items.push_back({kSideOnline, launcher::online::Get().in_room ? "ONLINE \xC2\xB7 IN A ROOM" : "ONLINE CO-OP \xC2\xB7 PRE-ALPHA"});
                int bi = 0;  // LOCAL (PON): the buttons come in one after another
                for (const B& b : items) {
                    const int bv = IntroBegin(c.dl);
                    const bool play = b.item == kSidePlay;
                    const float h = play ? play_h : bh;
                    const bool f = sidef && ui.side == b.item;
                    if (button(lx, y, lw, h, b.label, f, play ? 46 : 28, play ? 1 : 0, play ? play_key : nullptr)) {
                        if (moved) ui.zone = Zone::Side, ui.side = b.item;
                        if (click) side_do(b.item), click = false;
                    }
                    IntroEnd(c.dl, bv, IntroP(0.14 + 0.055 * bi, 0.5), -46, 0, s);
                    bi++;
                    y += h + (play ? 16 : bgap);
                }
                const float hw = (lw - 12) / 2;
                const int pv = IntroBegin(c.dl);
                for (int i = 0; i < 2; i++) {
                    const bool f = sidef && ui.side == kSidePair && ui.bottom == i;
                    if (button(lx + i * (hw + 12), y, hw, sbh, i ? "CREDITS" : "GAME FOLDER", f || (i == 1 && g_credits), 22)) {
                        if (moved) ui.zone = Zone::Side, ui.side = kSidePair, ui.bottom = i;
                        if (click) ui.bottom = i, side_do(kSidePair), click = false;
                    }
                }
                IntroEnd(c.dl, pv, IntroP(0.14 + 0.055 * bi, 0.5), -46, 0, s);
                bi++;
                y += sbh + bgap;
                const int qv = IntroBegin(c.dl);
                if (button(lx, y, lw, sbh, quit_label, sidef && ui.side == kSideQuit, 22)) {
                    if (moved) ui.zone = Zone::Side, ui.side = kSideQuit;
                    if (click) side_do(kSideQuit), click = false;
                }
                IntroEnd(c.dl, qv, IntroP(0.14 + 0.055 * bi, 0.5), -46, 0, s);
            }

            // ---------------------------------------------------------------- the settings panel
            const int sv = IntroBegin(c.dl);  // LOCAL (PON)
            const float py = top_y, ph = bot_y - top_y;
            Glass(c, sx, py, set_w, ph);
            Brackets(c, sx, py, set_w, ph, 20);
            const float ix = sx + 28, iw2 = set_w - 56;
            {
                const float tw = c.SpacedW(kCond, 46, "SETTINGS", 6);
                GlowText(c, kCond, 46, sx + set_w / 2 - tw / 2, py + 20, kText, Hex(0x3CF08C, 30), "SETTINGS", 6);
            }
            // the looks
            float y = py + 84;
            {
                const float bw = (iw2 - 20) / 3;
                for (int i = 0; i < 3; i++) {
                    std::string up = kLookName[i];
                    for (char& ch : up) ch = char(std::toupper(static_cast<unsigned char>(ch)));
                    const bool on = !custom && int(ui.look) == i, f = !sidef && ui.focus == -1 && (on || (custom && i == 1));
                    if (button(ix + i * (bw + 10), y, bw, 50, up.c_str(), f, 21, on ? 2 : 0)) {
                        if (moved && ui.listen < 0) ui.zone = Zone::List, ui.focus = -1;
                        if (click) ui.PickLook(i), click = false;
                    }
                }
                y += 50 + 8;
                std::string left = std::string("Look: ") + kLookName[custom ? 3 : ui.look];
                c.T(kRegular, 15, ix, y, kDim, left.c_str());
                if (custom) {
                    const std::string ch = std::to_string(diff.size()) + (diff.size() == 1 ? " change from " : " changes from ") + kLookName[ui.look];
                    c.T(kSemi, 15, ix + c.W(kRegular, 15, left.c_str()) + 10, y, kAmber, ch.c_str());
                }
                c.Tr(kRegular, 15, ix + iw2, y, kDim, "Press up from the first setting");
                y += 30;
            }
            // the page header
            {
                const float hh = 66;
                Glass(c, ix, y, iw2, hh, 12, kEdgeDim, Hex(0x0A3426, 120), Hex(0x041811, 200));
                const char* pl = ui.device == 0 ? "Q" : ui.device == 2 ? "L1" : ui.device == 3 ? "L" : "LB";
                const char* pr = ui.device == 0 ? "E" : ui.device == 2 ? "R1" : ui.device == 3 ? "R" : "RB";
                const int np = int(ui.pages.size());
                std::string prev = ShownPage(ui.pages[(ui.page + np - 1) % np].name), next = ShownPage(ui.pages[(ui.page + 1) % np].name), cur = ShownPage(pname);
                for (std::string* t : {&prev, &next, &cur})
                    for (char& ch : *t) ch = char(std::toupper(static_cast<unsigned char>(ch)));
                const float cy = y + 26;
                float px = ix + 14;
                px += chip(px, cy, pl, 13) + 8;
                c.Spaced(kCondB, 17, px, cy - 11, kDim, ("< " + prev).c_str(), 2);
                if (!modal && click && c.Over(ix, y, iw2 * 0.3f, hh)) ui.SetPage(ui.page - 1), click = false;
                const float rk = c.W(kMono, 13, pr) + 16;
                chip(ix + iw2 - 14 - rk, cy, pr, 13);
                const std::string nx = next + " >";
                c.Spaced(kCondB, 17, ix + iw2 - 14 - rk - 8 - c.SpacedW(kCondB, 17, nx.c_str(), 2), cy - 11, kDim, nx.c_str(), 2);
                if (!modal && click && c.Over(ix + iw2 * 0.7f, y, iw2 * 0.3f, hh)) ui.SetPage(ui.page + 1), click = false;
                const float tw = c.SpacedW(kCond, 32, cur.c_str(), 4);
                GlowText(c, kCond, 32, ix + iw2 / 2 - tw / 2, y + 8, kMintText, Hex(0x3CF08C, 45), cur.c_str(), 4);
                if (BetaPage(pname)) {  // LOCAL (PON) agent/launcher3: the BETA tag beside the page name, amber
                    const float bx = ix + iw2 / 2 + tw / 2 + 10, bw = c.SpacedW(kCondB, 14, "BETA", 2) + 14;
                    CutFill(c, bx, y + 14, bw, 22, 4, Hex(0x3A2A06, 230));
                    CutLine(c, bx, y + 14, bw, 22, 4, Hex(0xFFC24D, 220), 1.3f);
                    c.Spaced(kCondB, 14, bx + 7, y + 16, kAmber, "BETA", 2);
                }
                const float dx0 = ix + iw2 / 2 - (np - 1) * 8.0f;
                for (int i = 0; i < np; i++) {
                    const ImVec2 m = c.P(dx0 + i * 16, y + 52);
                    const float r = 4.5f * s;
                    const ImVec2 q[4] = {{m.x, m.y - r}, {m.x + r, m.y}, {m.x, m.y + r}, {m.x - r, m.y}};
                    c.dl->AddConvexPolyFilled(q, 4, i == ui.page ? kEdgeHot : Hex(0x5CF0AA, 64));
                    if (!modal && click && c.Over(dx0 + i * 16 - 8, y + 44, 16, 16)) ui.SetPage(i), click = false;
                }
                y += hh + 12;
            }
            rows = ui.Rows();
            n = int(rows.size());
            ui.focus = std::clamp(ui.focus, -1, n);
            fr = ui.focus >= 0 && ui.focus < n ? rows[ui.focus] : nullptr;
            // bottom up: the footer, the keys, Save and Reset, the help
            const float foot_y = py + ph - 30;
            {
                char ver[64];
                std::snprintf(ver, sizeof ver, "v%s \xC2\xB7 by TheRealAfsan \xC2\xB7 Twilight Orchard", kVersion);
                c.T(kMono, 12, ix, foot_y, Hex(0x5E8270), ver);
                const std::string note = now - g_note_at < 30 && !g_note.empty() ? g_note : in_game ? "Changes apply when you resume" : "All settings saved";
                c.Tr(kMono, 12, ix + iw2, foot_y, now - g_note_at < 30 && !g_note.empty() ? kAmber : Hex(0x5E8270), note.c_str());
            }
            const float keys_y = foot_y - 34;
            {
                struct Prompt {
                    std::vector<Cap> caps;
                    std::string text;
                };
                std::vector<Prompt> prompts;
                Cap a, b;
                std::string pl, pr, st;
                if (ui.device == 2) a = {"", Hex(0x8DB6FF), true, -1, 1}, b = {"", Hex(0xFF8C93), true, -1, 2}, pl = "L1", pr = "R1", st = "Options";
                else if (ui.device == 1) a = {"A", Hex(0x7BE07F), true}, b = {"B", Hex(0xFF8078), true}, pl = "LB", pr = "RB", st = "Start";
                else if (ui.device == 3) a = {"B", Hex(0xE6E6E6), true}, b = {"A", Hex(0xE6E6E6), true}, pl = "L", pr = "R", st = "+";  // LOCAL (PON) agent/prompts: Switch, by position
                else a = {"Enter"}, b = {"Esc"}, pl = "Q", pr = "E", st = "P";
                if (ui.dd >= 0) {
                    prompts.push_back({{Cap{"", kGreen, false, 0}, Cap{"", kGreen, false, 1}}, "Move"});
                    prompts.push_back({{a}, "Pick"});
                    prompts.push_back({{b}, "Close"});
                } else if (ui.listen >= 0) {
                    prompts.push_back({{Cap{"Any key", kGreen}}, "Set the new key"});
                    prompts.push_back({{Cap{"Esc"}}, "Cancel"});
                } else {
                    const bool can = !sidef && ((fr && Ui::Changes(*fr)) || ui.focus == -1);
                    if (can) prompts.push_back({{Cap{"", kGreen, false, 2}, Cap{"", kGreen, false, 3}}, "Change"});
                    const bool toggle = !sidef && fr && Ui::IsToggle(*fr);
                    prompts.push_back({{a}, toggle ? "Switch" : (!sidef && fr && fr->list && Ui::Changes(*fr)) ? "Open list" : "Select"});
                    prompts.push_back({{b}, sidef ? "Settings" : in_game ? "Resume" : "Play"});
                    prompts.push_back({{Cap{pl}, Cap{pr}}, "Page"});
                    if (sidef) prompts.push_back({{Cap{st}}, in_game ? "Resume" : "Play"});  // B says Play in the list
                }
                float total = 0;
                for (auto& p : prompts) {
                    for (auto& k : p.caps) total += CapW(c, k) + 6;
                    total += c.W(kRegular, 16, p.text.c_str()) + 18;
                }
                float x = ix + std::max(0.0f, (iw2 - total + 18) / 2);
                for (auto& p : prompts) {
                    if (x + 40 > ix + iw2) break;
                    for (auto& k : p.caps) x += DrawCap(c, x, keys_y, k) + 6;
                    c.T(kRegular, 16, x, keys_y - 10, kDim, p.text.c_str());
                    x += c.W(kRegular, 16, p.text.c_str()) + 18;
                }
            }
            const float act_h = 54, act_y = keys_y - 26 - act_h;
            {
                const float bw = (iw2 - 12) / 2;
                const char* names[2] = {"SAVE SETTINGS", "RESET TO DEFAULTS"};
                for (int i = 0; i < 2; i++) {
                    const bool f = !sidef && ui.focus == n && ui.act == i;
                    if (button(ix + i * (bw + 12), act_y, bw, act_h, names[i], f, 21)) {
                        if (moved && ui.listen < 0) ui.zone = Zone::List, ui.focus = n, ui.act = i;
                        if (click) {
                            click = false;
                            if (i == 0) ui.DoSave();
                            else ui.Defaults();
                        }
                    }
                }
            }
            // the help box
            std::string help_t = fr ? fr->label : ui.focus == -1 ? "Look" : ui.focus == n ? (ui.act ? "Reset to defaults" : "Save settings") : pname;
            std::string help_b = fr ? (ui.listen == ui.focus ? "Press a key or mouse button now. Esc keeps the old one." : fr->help)
                               : ui.focus == -1 ? "Original is the Matrix as the Xbox drew it. Remastered is the new look. Ultra turns every effect up. Left and right pick one."
                               : ui.focus == n ? (ui.act ? "Every setting back to the Remastered look. Not saved until you save." : "Writes your settings to settings.toml. Play saves them too.")
                                               : "";
            if (sidef) {
                static const char* kSideHelp[][2] = {{"Settings to check", "Some settings will be corrected, or clash. Review them before you play."},
                                                     {"Play", "Take the red pill. The game starts with these settings and saves them."},
                                                     {"Configure controls", "The Controls page: keyboard and mouse, mouse look and sensitivity."},
                                                     {"Texture packs", "The Packs page: where texture packs go, and dumping textures to make your own."},
                                                     {"Check game files", "Compares every file of your game with the original disc, then gets the game ready. Saves are kept."},
                                                     // LOCAL (PON): one entry per Side, in its order (Online used to show Quit's text)
                                                     {"Local co-op", "Neo and Trinity on one PC, in split screen. Pick what player 2 plays with, then jack in together."},
                                                     {"Online co-op", "The lobby browser: join an open room, host your own, use a friend's code or let Quick match find someone. Pre-alpha."},
                                                     {"", ""},
                                                     {"Quit", "Take the blue pill. The story ends and you believe whatever you want to believe."}};
                static_assert(std::size(kSideHelp) == kSideQuit + 1, "one help text per side button");
                if (ui.side == kSidePair) help_t = ui.bottom ? "Credits" : "Game folder", help_b = ui.bottom ? "Twilight Orchard, the author and the open-source tools behind this port." : "Opens the folder with the game and settings.toml.";
                else help_t = kSideHelp[ui.side][0], help_b = kSideHelp[ui.side][1];
                if (in_game && ui.side == kSidePlay) help_t = "Resume", help_b = "Back into the Matrix. Your changes apply now.";
                if (in_game && ui.side == kSideQuit) help_t = "Quit game", help_b = "Closes the game. Unsaved progress since the last checkpoint is lost.";
            }
            const float help_h = std::max(96.0f, 50 + c.H(kRegular, 16, help_b.c_str(), iw2 - 40));
            const float help_y = act_y - 14 - help_h;
            {
                Glass(c, ix, help_y, iw2, help_h, 12, kEdgeDim, Hex(0x0A3426, 120), Hex(0x041811, 200));
                std::string up = help_t;
                for (char& ch : up) ch = char(std::toupper(static_cast<unsigned char>(ch)));
                c.Spaced(kCondB, 20, ix + 20, help_y + 12, kG3, up.c_str(), 2.5f);
                c.T(kRegular, 16, ix + 20, help_y + 42, kBody, help_b.c_str(), iw2 - 40);
            }
            // the rows
            const float ltop = y, lbot = help_y - 12, lh = lbot - ltop;
            const bool features = pname == "Feature set";
            {
                const float value_w = 260;
                std::vector<float> ys(n + 1, 0);
                std::vector<std::string> warns(n);
                float yy = 0;
                for (int i = 0; i < n; i++) {
                    Row& r = *rows[i];
                    ys[i] = yy;
                    warns[i] = r.warn ? r.warn() : "";
                    float h = (*r.head ? 34.0f : 0.0f) + (features ? 42.0f : *r.gloss ? 58.0f : 52.0f);
                    if (!warns[i].empty()) h += c.H(kSemi, 16, warns[i].c_str(), iw2 - 60) + 8;
                    yy += h + (features ? 0 : 6);
                }
                ys[n] = yy;
                const float view = lh;
                if (ui.focus >= 0 && ui.focus < n) {
                    const float a = ys[ui.focus], b = ys[ui.focus + 1];
                    if (a < ui.scroll_target + 4) ui.scroll_target = a - 6;
                    if (b > ui.scroll_target + view - 4) ui.scroll_target = b - view + 6;
                } else if (ui.focus < 0) {
                    ui.scroll_target = 0;
                }
                if (wheel != 0 && !modal && c.Over(ix, ltop, iw2, lh)) ui.scroll_target -= wheel * 90;
                ui.scroll_target = std::clamp(ui.scroll_target, 0.0f, std::max(0.0f, ys[n] - view));
                ui.scroll += (ui.scroll_target - ui.scroll) * (test ? 1.0f : 0.35f);
                if (std::fabs(ui.scroll - ui.scroll_target) < 0.5f) ui.scroll = ui.scroll_target;
                c.dl->PushClipRect(c.P(ix - 16, ltop), c.P(ix + iw2 + 16, lbot), true);
                const int page_v = VtxMark(c.dl);  // LOCAL (PON)
                const float rx2 = ix, rw2 = iw2 - 12;
                for (int i = 0; i < n; i++) {
                    Row& r = *rows[i];
                    float ry = ltop + ys[i] - ui.scroll;
                    const float rh = ys[i + 1] - ys[i] - (features ? 0 : 6);
                    if (ry > lbot || ry + rh < ltop) continue;
                    const bool f = !sidef && i == ui.focus;
                    const bool waiting = ui.listen == i;
                    if (*r.head) {
                        std::string up = r.head;
                        for (char& ch : up) ch = char(std::toupper(static_cast<unsigned char>(ch)));
                        c.Spaced(kCondB, 17, rx2 + 4, ry + 10, kDim, up.c_str(), 4);
                        ry += 34;
                    }
                    const float body_h = features ? 42.0f : *r.gloss ? 58.0f : 52.0f;
                    const float mid = ry + body_h / 2;
                    if (i == ui.dd) ui.dd_x = rx2 + rw2, ui.dd_w = value_w, ui.dd_mid = mid, ui.dd_top = ltop, ui.dd_bot = lbot;  // LOCAL (PON)
                    const bool hover = !modal && !g_credits && c.Over(rx2, ry, rw2, body_h) && c.Over(ix, ltop, iw2, lh);
                    if (hover && moved && ui.listen < 0) ui.zone = Zone::List, ui.focus = i;
                    const std::string value = r.show ? r.show() : "";
                    if (features) {
                        c.Rect(rx2 + 4, ry + body_h - 1, rw2 - 8, 1, Hex(0x5CF0AA, 30));
                        if (const float hv = Hl(AnimId(pname + "|" + r.label), f); hv > 0.01f) {  // LOCAL (PON)
                            const int m0 = VtxMark(c.dl);
                            CutFill(c, rx2, ry + 2, rw2, body_h - 4, 8, Hex(0x0E4A2E, 220), Hex(0x06281A, 220));
                            CutLine(c, rx2, ry + 2, rw2, body_h - 4, 8, kEdgeHot, 1.6f);
                            VtxFade(c.dl, m0, hv);
                        }
                        const ImVec2 m = c.P(rx2 + 14, mid);
                        const float rr = 4 * s;
                        const ImVec2 q[4] = {{m.x, m.y - rr}, {m.x + rr, m.y}, {m.x, m.y + rr}, {m.x - rr, m.y}};
                        c.dl->AddConvexPolyFilled(q, 4, kG3);
                        c.T(kRegular, 18, rx2 + 30, mid - 12, f ? IM_COL32_WHITE : kText, r.label);
                        if (value == "NEW") {
                            const float bw = c.W(kMono, 12, "NEW") + 16;
                            c.Rect(rx2 + rw2 - 12 - bw, mid - 10, bw, 20, kEdgeHot);
                            c.T(kMono, 12, rx2 + rw2 - 12 - bw + 8, mid - 9, kInk, "NEW");
                        } else if (!value.empty()) {
                            const float cwid = c.W(kMono, 14, value.c_str()) + 16;
                            chip(rx2 + rw2 - 12 - cwid, mid, value.c_str());
                        }
                        if (hover && click) ui.zone = Zone::List, ui.focus = i, click = false;
                        continue;
                    }
                    // a setting row
                    const uint64_t rid = AnimId(pname + "|" + r.label);  // LOCAL (PON)
                    CutFill(c, rx2, ry, rw2, body_h, 10, Hex(0x04190F, 200), Hex(0x04190F, 215));
                    CutLine(c, rx2, ry, rw2, body_h, 10, Hex(0x5CF0AA, 36), 1.0f);
                    if (const float hv = waiting ? 1.0f : Hl(rid, f); hv > 0.01f) {  // the focused face fades in and out
                        const int m0 = VtxMark(c.dl);
                        CutGlow(c, rx2, ry, rw2, body_h, 10, kG3, 10, 80);
                        CutFill(c, rx2, ry, rw2, body_h, 10, Hex(0x0D3F27), Hex(0x062818));
                        if (const Picture* hl = Pic("game:hl")) Img(c, hl, rx2 + 6, ry + 1, rw2 - 12, body_h - 2, Hex(0xFFFFFF, 120));
                        CutLine(c, rx2, ry, rw2, body_h, 10, kEdgeHot, 2.0f);
                        VtxFade(c.dl, m0, hv);
                    }
                    const ImU32 label_col = r.soon ? Hex(0x7E9686) : f ? IM_COL32_WHITE : kText;
                    if (*r.gloss) {
                        c.T(kSemi, 20, rx2 + 18, mid - 23, label_col, r.label);
                        c.T(kRegular, 14, rx2 + 18, mid + 2, f ? Hex(0xCFEFDC) : kDim, r.gloss);
                    } else {
                        c.T(kSemi, 20, rx2 + 18, mid - 13, label_col, r.label);
                    }
                    const float vx = rx2 + rw2 - 10 - value_w;
                    if (pname == "Graphics" && std::find(diff.begin(), diff.end(), std::string(r.label)) != diff.end()) {
                        const ImVec2 m = c.P(vx - 10, mid);
                        const float rr = 4.5f * s;
                        const ImVec2 q[4] = {{m.x, m.y - rr}, {m.x + rr, m.y}, {m.x, m.y + rr}, {m.x - rr, m.y}};
                        c.dl->AddConvexPolyFilled(q, 4, kAmber);
                    }
                    if (r.soon) {
                        c.Tc(kMono, 14, vx + value_w / 2, mid - 9, Hex(0x7E9686), "Coming soon");
                    } else if (r.bind || r.action) {
                        const char* t = waiting ? "Press a key..." : value.c_str();
                        const float bw = std::max(140.0f, c.W(kSemi, 17, t) + 32);
                        const float bx = rx2 + rw2 - 14 - bw;
                        CutFill(c, bx, mid - 19, bw, 38, 8, waiting ? kGreen : Hex(0x0A3426, 220), waiting ? kGreen : Hex(0x041811, 230));
                        CutLine(c, bx, mid - 19, bw, 38, 8, waiting ? kGreen : kEdge, 1.4f);
                        c.Tc(kSemi, 17, bx + bw / 2, mid - 11, waiting ? kInk : kText, t);
                        if (hover && click) {
                            ui.focus = i, ui.zone = Zone::List;
                            if (c.Over(bx, mid - 19, bw, 38)) ui.Activate(r);
                            click = false;
                        }
                    } else if (r.info) {
                        c.Tr(kMono, 16, rx2 + rw2 - 20, mid - 11, Hex(0xB9CDBF), value.c_str());
                        if (hover && click) ui.focus = i, ui.zone = Zone::List, click = false;
                    } else {
                        const ImU32 arrow = f ? IM_COL32_WHITE : Hex(0x4F7A63), vf = f ? IM_COL32_WHITE : kSoft;
                        c.Chevron(vx + 18, mid, false, arrow);
                        c.Chevron(vx + value_w - 18, mid, true, arrow);
                        const int val0 = VtxMark(c.dl);  // LOCAL (PON)
                        const float cx = vx + value_w / 2;
                        if (Ui::IsToggle(r)) {
                            const bool on = value == "On";
                            const float tw = 44, total = tw + 10 + c.W(kMono, 17, value.c_str()), tx = cx - total / 2;
                            CutFill(c, tx, mid - 11, tw, 22, 6, on ? Hex(0x2BD77E, 90) : Hex(0x0C1A11), on ? Hex(0x2BD77E, 90) : Hex(0x0C1A11));
                            CutLine(c, tx, mid - 11, tw, 22, 6, on ? kEdgeHot : Hex(0x5F8A74), 1.4f);
                            c.Rect(tx + (on ? 24 : 4), mid - 7, 16, 14, on ? kMintText : Hex(0x6D8F7C));
                            c.T(kMono, 17, tx + tw + 10, mid - 12, vf, value.c_str());
                        } else if (r.fill) {
                            const float sw = 90, total = sw + 10 + c.W(kMono, 17, value.c_str()), sx2 = cx - total / 2, k = r.fill();
                            c.Rect(sx2, mid - 2, sw, 4, Hex(0x5CF0AA, 64));
                            c.Rect(sx2, mid - 2, sw * k, 4, kG3);
                            c.Rect(sx2 + sw * k - 3, mid - 8, 6, 16, kMintText);
                            c.T(kMono, 17, sx2 + sw + 10, mid - 12, vf, value.c_str());
                        } else {
                            c.Tc(kMono, 17, cx, mid - 12, vf, value.c_str());
                        }
                        {  // a changed value fades and slides in
                            auto& e = g_vals[rid];
                            if (e.first != value) {
                                if (!e.first.empty() && g_anim.on) e.second = now;
                                e.first = value;
                            }
                            const float ke = EaseSince(e.second, 0.18);
                            VtxFade(c.dl, val0, 0.2f + 0.8f * ke, 12 * (1 - ke) * s, 0);
                        }
                        if (hover && click) {
                            ui.zone = Zone::List, ui.focus = i;
                            if (c.Over(vx, mid - 22, 40, 44)) ui.Change(r, -1);
                            else if (c.Over(vx + value_w - 40, mid - 22, 40, 44)) ui.Change(r, 1);
                            else if (Ui::IsToggle(r)) ui.Change(r, 1);
                            else if (r.list && c.Over(vx + 40, mid - 22, value_w - 80, 44)) ui.Activate(r);  // LOCAL (PON): a click on the value opens the list
                            click = false;
                        }
                    }
                    if (!warns[i].empty()) {
                        const float wy = ry + body_h + 4;
                        c.Warn(rx2 + 16, wy + 1, 15);
                        c.T(kSemi, 16, rx2 + 38, wy, kAmber, warns[i].c_str(), iw2 - 60);
                    }
                }
                {  // the list slides in from the side the page came from
                    const float ke = EaseSince(ui.page_at, 0.22);
                    VtxFade(c.dl, page_v, ke, 34.0f * ui.page_dir * (1 - ke) * s, 0);
                }
                c.dl->PopClipRect();
                if (ys[n] > view) {  // the scroll bar
                    const float hh = view * view / ys[n], y0 = ltop + (view - hh) * ui.scroll / std::max(1.0f, ys[n] - view);
                    c.Rect(ix + iw2 - 3, ltop, 3, view, Hex(0x5CF0AA, 30));
                    c.Rect(ix + iw2 - 3, y0, 3, hh, kG3);
                }
                const double sweep = (now - ui.page_at) / 0.3;  // the green sweep when the page changes
                if (sweep >= 0 && sweep < 1 && !test) c.Rect(ix, ltop + float(sweep) * lh, iw2, 2, Hex(0x7DFFC0, int(160 * (1 - sweep))));
            }

            IntroEnd(c.dl, sv, IntroP(0.2, 0.55), 70, 0, s);
            // ---------------------------------------------------------------- the middle picture
            const int mv = IntroBegin(c.dl);  // LOCAL (PON)
            const int mv2 = VtxMark(c.dl);
            pv_sig_now.clear(), g_pic_sig = &pv_sig_now;  // LOCAL (PON): the panel eases in only when its picture changes, not on every row
            if (mw > 200) {
                const float cy0 = top_y, chh = bot_y - top_y;
                Glass(c, mx, cy0, mw, chh, 20, kEdge, Hex(0x021309), Hex(0x021309));
                c.dl->PushClipRect(c.P(mx + 1.5f, cy0 + 1.5f), c.P(mx + mw - 1.5f, cy0 + chh - 1.5f), true);
                const float x = mx + 1.5f, yb = cy0 + 1.5f, w = mw - 3, h = chh - 3;
                // a game picture for the before/after, or the built-in drawing
                std::string kick, title, body;
                bool done = false;
                RealPv rp;
                const bool real = (pname == "Graphics" || pname == "Upscaling") && fr && RealPreview(fr->label, rp) &&
                                  Pic(rp.before) && Pic(rp.after);  // LOCAL (PON) agent/launcher3: Upscaling too
                // LOCAL (PON) agent/launcher3: a clean frame of the game for a page with nothing to compare (pv_ph-<scene>.jpg, made by
                // Make previews or the agent harness): each page has its own scenes first, then any that exists
                auto ph = [&](const std::string& page) -> const Picture* {
                    static const std::pair<const char*, std::vector<const char*>> pref[] = {
                        {"Display", {"rooftop", "chinatown", "station"}}, {"Audio", {"club", "market", "hotel"}},
                        {"Controls", {"dojo", "scaffold", "office"}},     {"Game", {"market", "winter", "hotel"}},
                        {"Saves", {"teahouse", "station", "office"}},     {"Packs", {"hotel", "library", "office"}},
                        {"Help", {"hall", "chinatown", "station"}},       {"Upscaling", {"station", "chinatown"}},
                        {"Co-op & Online", {"brawl", "hall", "dojo"}},    {"Feature set", {"chinatown", "office"}}};
                    static const char* const all[] = {"office", "chinatown", "station", "scaffold", "hotel", "rooftop", "club", "market",
                                                      "dojo", "hall", "teahouse", "library", "brawl", "winter"};
                    const std::string shown = ShownPage(page);
                    for (auto& [pg, scenes] : pref)
                        if (shown == pg)
                            for (const char* sc : scenes)
                                if (const Picture* pic = Pic(std::string("pv_ph-") + sc)) return pic;
                    for (const char* sc : all)
                        if (const Picture* pic = Pic(std::string("pv_ph-") + sc)) return pic;
                    return nullptr;
                };
                // a before and after, split down the middle with a handle and a label each side
                auto compare = [&](const Picture* pa, const Picture* pb, const std::string& la, const std::string& prefix_b, const std::string& lb) {
                    c.Picture(pa, x, yb, w, h, 0.0f, 0.5f);
                    c.Picture(pb, x, yb, w, h, 0.5f, 1.0f);
                    const float split = x + w * 0.5f;
                    c.Rect(split - 1, yb, 2, h, Hex(0xE8FFF0));
                    CutFill(c, split - 23, yb + h * 0.4f - 23, 46, 46, 10, Hex(0xE8FFF0));
                    c.Chevron(split - 7, yb + h * 0.4f, false, kInk);
                    c.Chevron(split + 7, yb + h * 0.4f, true, kInk);
                    auto tag = [&](float tx, bool right, const std::string& a, const std::string& b2, ImU32 bc) {
                        const float tw = c.SpacedW(kCondB, 20, (a + b2).c_str(), 3) + 32;
                        const float px = right ? tx - tw : tx;
                        Glass(c, px, yb + 24, tw, 38, 10, kEdge, Hex(0x0A3426, 220), Hex(0x041811, 235));
                        c.Spaced(kCondB, 20, px + 16, yb + 31, kText, a.c_str(), 3);
                        c.Spaced(kCondB, 20, px + 16 + c.SpacedW(kCondB, 20, a.c_str(), 3) + 3, yb + 31, bc, b2.c_str(), 3);
                    };
                    std::string blu = la, alu = lb;
                    for (std::string* t2 : {&blu, &alu})
                        for (char& ch : *t2) ch = char(std::toupper(static_cast<unsigned char>(ch)));
                    tag(x + 26, false, "BEFORE \xC2\xB7 ", blu, IM_COL32_WHITE);
                    tag(x + w - 26, true, prefix_b.empty() ? "AFTER \xC2\xB7 " : prefix_b, alu, kMintText);
                };
                // no picture to show: a clean card, never stand-in art
                auto prompt = [&](const char* kicker, const std::string& heading, const std::string& text) {
                    c.Rect(x, yb, w, h, Hex(0x031209));
                    if (game_art) backdrop(x, yb, w, h, 0.18f);
                    const float cw = std::min(w - 80, 820.0f), bh = 70 + c.H(kRegular, 20, text.c_str(), cw - 64) + 50, cx0 = x + (w - cw) / 2, cy1 = yb + (h - bh) / 2;
                    Glass(c, cx0, cy1, cw, bh, 16, kEdge, Hex(0x0A3426, 200), Hex(0x041811, 235));
                    c.Spaced(kMono, 14, cx0 + 32, cy1 + 26, kMintText, kicker, 4);
                    std::string up = heading;
                    for (char& ch : up) ch = char(std::toupper(static_cast<unsigned char>(ch)));
                    c.Spaced(kCond, 40, cx0 + 32, cy1 + 52, kText, up.c_str(), 2);
                    c.T(kRegular, 20, cx0 + 32, cy1 + 108, kBody, text.c_str(), cw - 64);
                };
                // LOCAL (PON): what a still picture cannot show is drawn: an illustration over a frame of the game, or a real
                // frame or two chosen for the row (launcher_pics). True when the panel is done.
                auto drawn = [&](const std::string& label) -> bool {
                    const std::string text = fr ? fr->help : "";
                    auto back = [&](const char* pic, int dim) {
                        const Picture* bg = Pic(pic);
                        if (!bg) bg = ph(pname);
                        c.Rect(x, yb, w, h, Hex(0x031209));
                        if (bg) c.Picture(bg, x, yb, w, h), c.Rect(x, yb, w, h, Hex(0x010A06, dim));
                    };
                    auto cap = [&](const char* kick) { caption(x, yb, w, h, kick, label, text); };
                    auto card = [&](float cx, float cy, float cw, float ch, const char* title, ImU32 tc) {
                        Glass(c, cx, cy, cw, ch, 14, kEdge, Hex(0x0A3426, 215), Hex(0x041811, 240));
                        if (title) c.Spaced(kCondB, 22, cx + 22, cy + 14, tc, title, 3);
                    };
                    const float gx = x + 40, gw = w - 80, top = yb + 40, room = h - 290;  // the caption sits below
                    // a row of pictures in time: a dot crossing the box, "every" frames of the top row per new position
                    auto strip = [&](float sy, float sh, const char* title, int slots, int every, int real) {
                        card(gx, sy, gw, sh, title, kText);
                        const float bx = gx + 18, bw = (gw - 36) / float(slots), by = sy + 52, bh = std::max(30.0f, sh - 68);
                        for (int i = 0; i < slots; i++) {
                            const bool made = real > 1 && i % real != 0;  // a generated picture
                            c.Rect(bx + bw * i + 3, by, bw - 6, bh, made ? Hex(0x1C5A3E) : Hex(0x0B2A1D));
                            const float t = float(i / every * every) / float(slots - 1);
                            const float r = std::min(bw, bh) * 0.16f;
                            const float px = bx + bw * i + 3 + r + 2 + t * std::max(0.0f, bw - 10 - 2 * r);
                            c.dl->AddCircleFilled(c.P(px, by + bh * (0.75f - 0.5f * t)), r * c.s, made ? Hex(0x9DFFD0) : Hex(0xFFFFFF));
                        }
                    };
                    auto two = [&](const char* a, int ea, int ra, int na, const char* b, int eb, int rb, int nb) {
                        const float sh = std::min(190.0f, (room - 20) / 2), sy = top + std::max(0.0f, (room - 2 * sh - 20) / 2);
                        strip(sy, sh, a, na, ea, ra);
                        strip(sy + sh + 20, sh, b, nb, eb, rb);
                    };
                    auto levels = [&] {  // nine places from the game
                        static const char* const n[9] = {"pv_lvl_hall", "pv_lvl_brawl", "pv_lvl_dojo", "pv_lvl_chinatown", "pv_lvl_club",
                                                         "pv_lvl_scaffold", "pv_lvl_winter", "pv_lvl_senate", "pv_lvl_hotel"};
                        c.Rect(x, yb, w, h, Hex(0x031209));
                        const float tw = w / 3, th = h / 3;
                        for (int i = 0; i < 9; i++) c.Picture(Pic(n[i]), x + tw * (i % 3) + 1, yb + th * (i / 3) + 1, tw - 2, th - 2);
                    };
                    auto pair = [&](const char* a, const char* b, const char* la, const char* lb) {
                        if (!Pic(a) || !Pic(b)) return false;
                        compare(Pic(a), Pic(b), la, "", lb);
                        cap("PREVIEW \xC2\xB7 THE GAME, ONE FRAME");
                        return true;
                    };
                    auto one = [&](const char* pic, const char* kick) {
                        const Picture* p = Pic(pic);
                        if (!p) p = ph(pname);
                        if (!p) return false;
                        c.Picture(p, x, yb, w, h);
                        cap(kick);
                        return true;
                    };
                    auto checkpoint = [&](bool keep) {
                        back("pv_ph-office", 190);
                        const float cy = top + room * 0.5f;
                        card(gx, cy - 90, gw, 180, "ONE LEVEL, FROM START TO END", kText);
                        const float lx = gx + 40, lw = gw - 80, ly = cy + 10, cpx = lx + lw * 0.62f, at = keep ? cpx : lx;
                        c.Rect(lx, ly - 3, lw, 6, Hex(0x1C5A3E));
                        for (float px : {lx, cpx, lx + lw}) c.dl->AddCircleFilled(c.P(px, ly), 9 * c.s, Hex(0x5CF0AA));
                        c.Tc(kRegular, 17, lx + 30, ly + 22, kDim, "Level start");
                        c.Tc(kRegular, 17, cpx, ly + 22, kDim, "Your last checkpoint");
                        c.dl->AddCircleFilled(c.P(at, ly), 14 * c.s, Hex(0xFFFFFF));
                        c.Tc(kCondB, 20, std::clamp(at, lx + 90.0f, lx + lw - 90.0f), ly - 46, kText, "YOU CARRY ON HERE");
                        cap(keep ? "ILLUSTRATION \xC2\xB7 ON" : "ILLUSTRATION \xC2\xB7 OFF");
                    };
                    auto slots = [&] {
                        back("pv_ph-club", 185);
                        const float cw = (gw - 40) / 3, cy = top + room * 0.5f - 90;
                        static const char* const n[3] = {"SETUP 1", "SETUP 2", "SETUP 3"};
                        for (int i = 0; i < 3; i++) {
                            const bool has = ProfileExists(uint32_t(i + 1));
                            card(gx + (cw + 20) * i, cy, cw, 180, n[i], has ? kMintText : kText);
                            c.T(kRegular, 18, gx + (cw + 20) * i + 22, cy + 60, kBody,
                                has ? ("Saved " + ProfileSaved(uint32_t(i + 1))).c_str() : "Empty", cw - 40);
                            c.T(kRegular, 15, gx + (cw + 20) * i + 22, cy + 100, kDim, "Effects, textures, upscaler, frame generation", cw - 40);
                        }
                        cap("YOUR SETUPS");
                    };
                    // ---- Display and Upscaling
                    if (label == "V-sync") {
                        const Picture* bg = Pic("pv_ph-hall");
                        if (!bg) return false;
                        c.Rect(x, yb, w, h, Hex(0x031209));
                        const float ph2 = std::min((room - 30) / 2, gw * 9 / 16), pw = ph2 * 16 / 9, px = x + (w - pw) / 2;
                        for (int k = 0; k < 2; k++) {
                            const float py = top + k * (ph2 + 30);
                            c.Picture(bg, px, py, pw, ph2);
                            if (k == 0) {  // the lower part is the next frame, the camera having turned
                                c.dl->PushClipRect(c.P(px, py + ph2 * 0.52f), c.P(px + pw, py + ph2), true);
                                c.Picture(bg, px + pw * 0.045f, py, pw, ph2);
                                c.dl->PopClipRect();
                                c.Rect(px, py + ph2 * 0.52f - 1, pw, 2, Hex(0xFFC21A));
                            }
                            card(px + 12, py + 12, 230, 42, nullptr, kText);
                            c.Spaced(kCondB, 20, px + 26, py + 20, k ? kMintText : kText, k ? "V-SYNC ON: WHOLE" : "V-SYNC OFF: TORN", 2);
                        }
                        cap("ILLUSTRATION");
                        return true;
                    }
                    if (label == "Frame rate cap" && !PaceOf("cap60")) {
                        back("pv_ph-chinatown", 185);
                        two("60: THE GAME'S FULL PACE", 1, 1, 12, "30: HALF THE PICTURES, COOLER AND QUIETER", 1, 1, 6);
                        cap("ILLUSTRATION \xC2\xB7 A FIFTH OF A SECOND");
                        return true;
                    }
                    if (label == "Smooth motion" || label == "New smooth motion (beta)" || label == "Smooth 60 fps motion, low input lag") {
                        back("pv_ph-station", 185);
                        two("OFF: EACH MOMENT SHOWN TWICE", 2, 1, 12, "ON: A NEW PICTURE EVERY FRAME", 1, 1, 12);
                        cap("ILLUSTRATION");
                        return true;
                    }
                    if (label == "Frame generation" || label == "DLSS and FSR frame generation") {
                        back("pv_ph-hotel", 185);
                        const uint32_t k = Get().fg_kind >= 2 && Get().fg_kind <= 6 ? Get().fg_kind : 2;
                        const std::string on = "ON: " + std::to_string(k) + "x, THE LIGHT ONES ARE GENERATED";
                        two("OFF: THE GAME'S OWN PICTURES", int(k), 1, int(k) * 6, on.c_str(), 1, int(k), int(k) * 6);
                        cap("ILLUSTRATION");
                        return true;
                    }
                    if (label == "Reflex") {
                        back("pv_ph-dojo", 185);
                        const float sh = std::min(170.0f, (room - 20) / 2), sy = top + std::max(0.0f, (room - 2 * sh - 20) / 2);
                        for (int k = 0; k < 2; k++) {
                            const float cy = sy + k * (sh + 20), bx = gx + 22, bw = gw - 44;
                            card(gx, cy, gw, sh, k ? "REFLEX ON: PICTURES DO NOT QUEUE" : "REFLEX OFF: PICTURES WAIT IN A QUEUE", k ? kMintText : kText);
                            float at = bx;
                            auto part = [&](float share, ImU32 col, const char* t) {
                                c.Rect(at, cy + 62, bw * share - 3, 46, col);
                                c.T(kRegular, 15, at + 10, cy + 75, kText, t, bw * share - 14);
                                at += bw * share;
                            };
                            part(0.18f, Hex(0x1C5A3E), "Your press");
                            part(0.22f, Hex(0x14402D), "Game");
                            if (!k) part(0.28f, Hex(0x6A4A10), "Waiting");
                            part(0.22f, Hex(0x14402D), "Graphics card");
                            part(0.10f, Hex(0x1C5A3E), "Screen");
                        }
                        cap("ILLUSTRATION \xC2\xB7 NOT TO SCALE");
                        return true;
                    }
                    if (label == "FMV films paced at their own rate") {
                        back("pv_ph-library", 185);
                        two("JUDDER: SOME PICTURES HELD LONGER THAN OTHERS", 3, 1, 12, "EVEN: EVERY PICTURE HELD AS LONG", 2, 1, 12);
                        cap("ILLUSTRATION");
                        return true;
                    }
                    // ---- Graphics
                    if (label == "Anti-aliasing" || label == "Sharpening") {  // too fine to see in a still frame: drawn large
                        const bool aa = label == "Anti-aliasing";
                        back("pv_ph-dojo", 215);
                        const float pw = std::min((gw - 30) / 2, 420.0f), cell = pw / 12, ph2 = cell * 12, py = top + (room - ph2) / 2;
                        for (int k = 0; k < 2; k++) {
                            const float px = x + w / 2 - pw - 15 + k * (pw + 30);
                            for (int j = 0; j < 12; j++)
                                for (int i = 0; i < 12; i++) {
                                    float v;  // 0 dark, 1 light: a slanted edge
                                    const float edge = 3.0f + 0.5f * float(j);
                                    if (aa) v = k ? std::clamp(float(i + 1) - edge, 0.0f, 1.0f) : (float(i) + 0.5f > edge ? 1.0f : 0.0f);
                                    else v = k ? (float(i) + 0.5f > edge ? 1.0f : 0.0f) : std::clamp((float(i) + 0.5f - edge) / 5.0f + 0.5f, 0.0f, 1.0f);
                                    const auto mix = [v](int a0, int a1) { return uint32_t(a0 + (a1 - a0) * v); };
                                    c.Rect(px + cell * i, py + cell * j, cell, cell, Hex(mix(0x0C, 0x9D) << 16 | mix(0x22, 0xD8) << 8 | mix(0x18, 0xB4)));
                                }
                            c.Tc(kCondB, 22, px + pw / 2, py + ph2 + 14, k ? kMintText : kText, k ? "ON" : "OFF");
                        }
                        cap(aa ? "ILLUSTRATION \xC2\xB7 AN EDGE, MUCH ENLARGED: STEPS SOFTENED" : "ILLUSTRATION \xC2\xB7 AN EDGE, MUCH ENLARGED: MADE CRISPER");
                        return true;
                    }
                    if (label == "Depth haze" || label == "Depth haze strength") {
                        back("pv_ph-chinatown", 215);
                        const float ph2 = std::min((room - 30) / 2, 260.0f);
                        for (int k = 0; k < 2; k++) {
                            const float py = top + k * (ph2 + 30), base = py + ph2;
                            const uint32_t sky = 0x5F7F6E;
                            c.Rect(gx, py, gw, ph2, Hex(sky));
                            // three rows of buildings, the farthest first; with haze on they take the sky's colour with distance
                            static const uint32_t plain[3] = {0x1F3A2D, 0x15291F, 0x0A1610}, hazy[3] = {0x527161, 0x35513F, 0x0A1610};
                            for (int d = 0; d < 3; d++)
                                for (int i = 0; i < 9; i++) {
                                    const float bw = gw / 9, bh = ph2 * (0.30f + 0.11f * float((i * 5 + d * 3) % 4) - 0.07f * float(d));
                                    const float bx = gx + bw * i + float((d * 37) % 60) * 0.6f;
                                    c.Rect(bx, base - bh - float(2 - d) * ph2 * 0.14f, std::min(bw * 0.72f, gx + gw - bx), bh + float(2 - d) * ph2 * 0.14f,
                                           Hex(k ? hazy[d] : plain[d]));
                                }
                            card(gx + 12, py + 12, 130, 42, nullptr, kText);
                            c.Spaced(kCondB, 20, gx + 26, py + 20, k ? kMintText : kText, k ? "ON" : "OFF", 2);
                        }
                        cap("ILLUSTRATION \xC2\xB7 FAR THINGS FADE, NEAR THINGS STAY");
                        return true;
                    }
                    if (label == "Weather" || label == "Storm weather on the final levels") return pair("pv_weather_before", "pv_weather_after", "Original", "Storm");
                    if (label == "Movies fill the screen" || label == "HD movies" || label == "HD movie support") {
                        back("pv_ph-teahouse", 200);
                        const float sw = std::min((gw - 30) / 2, 460.0f), sh = sw * 9 / 21, cy = top + room * 0.5f - sh / 2;
                        const Picture* p = ph(pname);
                        if (!p) return false;
                        const bool fill = label == "Movies fill the screen";
                        for (int k = 0; k < 2; k++) {
                            const float sx = x + w / 2 - sw - 15 + k * (sw + 30);
                            c.Rect(sx - 4, cy - 4, sw + 8, sh + 8, Hex(0x2B4438));
                            c.Rect(sx, cy, sw, sh, IM_COL32_BLACK);
                            if (fill && k == 0) c.Picture(p, sx + (sw - sh * 16 / 9) / 2, cy, sh * 16 / 9, sh);
                            else if (fill) c.Picture(p, sx, cy, sw, sh);
                            else {
                                const float mh = k ? sh : sh * 0.5f, mw = mh * 16 / 9;
                                c.Rect(sx + (sw - mw) / 2, cy + (sh - mh) / 2, mw, mh, k ? Hex(0x1C5A3E) : Hex(0x14402D));
                                c.Tc(kCondB, k ? 30 : 20, sx + sw / 2, cy + sh / 2 - (k ? 17 : 12), kText, k ? "HD FILES" : "DISC FILES");
                            }
                            const char* t = fill ? (k ? "ON: FILLS AN ULTRAWIDE SCREEN" : "OFF: BARS AT THE SIDES")
                                                 : (k ? "ON, WITH THE FILES IN HD_MOVIES" : "OFF, OR NO FILES: THE DISC'S");
                            c.Tc(kCondB, 18, sx + sw / 2, cy + sh + 18, k ? kMintText : kText, t);
                        }
                        cap("ILLUSTRATION");
                        return true;
                    }
                    if (label == "My setups" || label == "Save to this setup" || label == "Load this setup" || label == "Your own graphics setups") return slots(), true;
                    if (label == "Make previews") {
                        levels();
                        cap("OPTIONAL \xC2\xB7 PICTURES FROM YOUR OWN GAME");
                        return true;
                    }
                    // ---- Game
                    if (label == "Unlock everything") {
                        levels();
                        cap("EVERY LEVEL OPEN");
                        return true;
                    }
                    if (label == "Keep last checkpoint") return checkpoint(V("keep_checkpoint") != 0), true;
                    if (label == "Carry on from your last checkpoint") return checkpoint(true), true;
                    if (label == "Shortcut menu (H)" || label == "Shortcut menu over the running game") return one("pv_game_hmenu", "WHILE YOU PLAY");
                    if (label == "Title bar statistics") {
                        back("pv_ph-market", 90);
                        const float cy = top + 20;
                        c.Rect(gx, cy, gw, 44, Hex(0xF2F2F2));
                        c.T(kRegular, 18, gx + 16, cy + 11, IM_COL32_BLACK,
                            Get().title_stats ? "Path of Neo Remastered  |  frame rate  |  frame time  |  CPU  |  GPU  |  memory" : "Path of Neo Remastered", gw - 130);
                        c.Tr(kRegular, 20, gx + gw - 18, cy + 9, IM_COL32_BLACK, "\xE2\x80\x93   \xE2\x96\xA1   \xC3\x97");
                        cap("THE TITLE BAR OF A WINDOW");
                        return true;
                    }
                    if (pname != "Feature set") return false;
                    // ---- the other Feature set rows: a real frame that shows it
                    if (label == "Shaders pre-built, no stutter") return one("pv_ph-chinatown", "THE GAME");
                    if (label == "Cutscenes held at their own 30 fps") return one("pv_imax_1", "AN IN-ENGINE CUTSCENE");
                    if (label == "DLSS 4, DLAA and AMD FSR 3.1 upscaling") return one("pv_up_1", "DRAWN WITH DLAA");
                    if (label == "Resolution set for your screen") return one("pv_ph-hall", ("YOUR SCREEN " + Sized(g_monitor.width, g_monitor.height) + " \xC2\xB7 AUTO " + AutoRes()).c_str());
                    if (label == "Widescreen and ultrawide: 16:9, 21:9, 32:9") return one("pv_asp_21x9", "THE GAME AT 21:9");
                    if (label == "IMAX fix: cutscenes fill the screen") return pair("pv_imax_0", "pv_imax_1", "Bars", "Filled");
                    if (label == "Original look or remaster in one press") return pair("pv_remaster_before", "pv_remaster_after", "Original", "Remaster");
                    if (label == "Lamp beams, ambient occlusion, bloom and more") return pair("pv_shafts_0", "pv_shafts_1", "Off", "Light shafts");
                    if (label == "HD texture pack") return pair("pv_tex_0", "pv_tex_1", "Disc", "HD pack");
                    if (label == "Render resolution 25% to 200%") return pair("pv_render_50", "pv_render_200", "50%", "200%");
                    if (label == "Colour grade and motion blur") return pair("pv_grade_0", "pv_grade_1", "Original", "Matrix");
                    if (label == "Skip any cutscene or film") return one("pv_dof_0", "PRESS START TO SKIP");
                    if (label == "Your own fight music") return one("pv_ph-brawl", "YOUR TRACKS, IN THE FIGHTS");
                    if (label == "Local co-op: split screen") return one("pv_coop_split", "TWO PLAYERS, ONE PC");
                    if (label == "Online co-op with a lobby browser") return one("pv_ph-hall", "ONLINE CO-OP \xC2\xB7 PRE-ALPHA");
                    if (label == "Performance overlay") return one("pv_game_stats_2", "F4 WHILE YOU PLAY");
                    if (label == "Settings over the game and full screen") return one("pv_ph-winter", "WHILE YOU PLAY");
                    return one(label == "Controllers with their own button prompts" ? "pv_ph-dojo" : "pv_ph-station", "THE GAME");
                };
                if (g_credits) {
                    c.Rect(x, yb, w, h, Hex(0x020B07));
                    if (game_art) backdrop(x, yb, w, h, 0.22f);
                    const float lx = x + w * 0.09f;
                    float yy = yb + h * 0.2f;
                    c.Spaced(kMono, 15, lx, yy, kPlum, "A TWILIGHT ORCHARD RECOMPILATION", 6);
                    yy += 34;
                    c.T(kSerif, 112, lx, yy, kCream, "Twilight");
                    c.T(kSerif, 112, lx, yy + 108, kViolet, "Orchard");
                    yy += 250;
                    {
                        const char* intro = "Path of Neo Remastered, a native PC recompilation of The Matrix: Path of Neo (Xbox). Created by TheRealAfsan.";
                        c.T(kMono, 18, lx, yy, Hex(0xD8D2C6), intro, w * 0.82f);
                        yy += c.H(kMono, 18, intro, w * 0.82f) + 40;
                    }
                    const char* grid[][2] = {
                        {"STUDIO", "Twilight Orchard Ltd \xC2\xB7 classic console games rebuilt for modern hardware"},
                        {"AUTHOR", "TheRealAfsan \xC2\xB7 design, recompilation, renderer, launcher"},
                        {"BUILT ON", "XboxXBE-Recomp by TGP482 (MIT) \xC2\xB7 SDL (zlib) \xC2\xB7 Dear ImGui (MIT) \xC2\xB7 toml++ (MIT) \xC2\xB7 Zydis (MIT) \xC2\xB7 DirectX Shader Compiler"},
                        {"FONTS", "Barlow, Barlow Condensed, IBM Plex Mono, Playfair Display (SIL Open Font License 1.1)"},
                        {"THE GAME", "The Matrix: Path of Neo and its names belong to their owners. You need your own copy of the game; nothing from it is included."}};
                    for (auto& g : grid) {
                        c.Spaced(kMono, 14, lx, yy + 3, kG3, g[0], 3);
                        const float vw = std::min(w * 0.82f - 170, 1000.0f);
                        c.T(kRegular, 18, lx + 170, yy, kBody, g[1], vw);
                        yy += c.H(kRegular, 18, g[1], vw) + 14;
                    }
                    const char* close = ui.device == 0 ? "Enter or Esc closes" : ui.device == 2 ? "Cross or circle closes" : "A or B closes";  // LOCAL (PON) agent/prompts
                    c.Tr(kMono, 14, x + w - 30, yb + h - 40, kDim, close);
                    done = true;
                } else if (fr && drawn(fr->label)) {
                    done = true;
                } else if (pname == "Graphics" && fr && fr->label == "Weather" &&
                           (!!Pic("pv_weather_rain") + !!Pic("pv_weather_wet") + !!Pic("pv_weather_snow") + !!Pic("pv_weather_lightning")) >= 2) {
                    // LOCAL (PON): the weather showcase: the frames that exist (2 side by side, 3-4 in a grid), Weather on
                    const char* all_n[4] = {"pv_weather_rain", "pv_weather_wet", "pv_weather_lightning", "pv_weather_snow"};
                    const char* all_t[4] = {"RAIN", "WET STREETS", "LIGHTNING", "SNOW"};
                    const char* wn[4]; const char* wt[4]; int cnt = 0;
                    for (int i = 0; i < 4; i++) if (Pic(all_n[i])) wn[cnt] = all_n[i], wt[cnt] = all_t[i], cnt++;
                    const int cols = 2, rows = cnt <= 2 ? 1 : 2;
                    for (int i = 0; i < cnt; i++) {
                        const float tw2 = (cnt == 3 && i == 2) ? w : w / cols;
                        const float qx = x + (i % cols) * w / cols, qy = yb + (i / cols) * h / rows;
                        c.Picture(Pic(wn[i]), qx, qy, tw2, h / rows);
                        const float tw = c.SpacedW(kCondB, 20, wt[i], 3) + 32;
                        Glass(c, qx + 16, qy + 16, tw, 38, 10, kEdge, Hex(0x0A3426, 220), Hex(0x041811, 235));
                        c.Spaced(kCondB, 20, qx + 32, qy + 23, kText, wt[i], 3);
                    }
                    c.Rect(x + w / 2 - 1, yb, 2, (cnt == 3) ? h / 2 : h, Hex(0xE8FFF0));
                    if (rows == 2) c.Rect(x, yb + h / 2 - 1, w, 2, Hex(0xE8FFF0));
                    caption(x, yb, w, h, "PREVIEW \xC2\xB7 THE GAME, WEATHER ON", fr->label, fr->help);
                    done = true;
                } else if ((pname == "Upscaling" && !real) || (fr && fr->label == std::string("Frame generation"))) {
                    // LOCAL (PON) agent/int: no pictures of DLSS / FSR yet: a text card with the row's help. LOCAL (PON) agent/launcher3:
                    // the Upscaler row has its pictures (pv_up_<n>, below); the other rows show a frame of the game behind the card
                    if (const Picture* bg = ph(pname)) {
                        c.Picture(bg, x, yb, w, h);
                        c.Rect(x, yb, w, h, Hex(0x010A06, 120));
                        caption(x, yb, w, h, pname == "Upscaling" ? "NVIDIA DLSS \xC2\xB7 AMD FSR" : "DLSS \xC2\xB7 FSR FRAME GENERATION", fr ? fr->label : pname,
                                fr ? fr->help : "");
                    } else
                    prompt(pname == "Upscaling" ? "NVIDIA DLSS \xC2\xB7 AMD FSR" : "DLSS \xC2\xB7 FSR FRAME GENERATION", fr ? fr->label : pname,
                           fr ? fr->help : "");
                    done = true;
                } else if (fr && !RowKey(fr->label).empty() && Pic("pv_" + RowKey(fr->label) + "_before") && Pic("pv_" + RowKey(fr->label) + "_after") &&
                           !real) {
                    // LOCAL (PON): a before and after filled in for this row (pv_<row>_before.jpg and _after.jpg, same frame, one setting changed)
                    const std::string rk = RowKey(fr->label);
                    compare(Pic("pv_" + rk + "_before"), Pic("pv_" + rk + "_after"), "Off", "", "On");
                    caption(x, yb, w, h, "PREVIEW \xC2\xB7 THE GAME, ONE FRAME", fr->label, fr->help);
                    done = true;
                } else if (real) {
                    // LOCAL (PON): the player's own game, the same frame with the setting off and on (enlarged where it is subtle)
                    c.zoom = rp.zoom, c.zfx = rp.fx, c.zfy = rp.fy;
                    compare(Pic(rp.before), Pic(rp.after), rp.before_label, rp.shown_value ? "YOURS \xC2\xB7 " : "AFTER \xC2\xB7 ", rp.after_label);
                    c.zoom = 1;
                    std::string body = fr->help;
                    if (!rp.shown_value) body += " You have it at " + rp.before_label + ": the right side shows " + rp.after_label + ".";
                    if (rp.zoom > 1) body += " Both sides are enlarged " + std::to_string(int(rp.zoom)) + "x where the change shows.";
                    if (rp.note == "none") body += " In the scenes tried this changes the picture very little.";
                    caption(x, yb, w, h, "PREVIEW \xC2\xB7 THE GAME, ONE FRAME", fr->label, body);
                    done = true;
                } else if (pname == "Graphics" && fr && !rp.key.empty() && ph(pname)) {
                    // LOCAL (PON) agent/launcher3: previews were made but this row changed too little to show in a still frame
                    c.Picture(ph(pname), x, yb, w, h);
                    caption(x, yb, w, h, "PREVIEW \xC2\xB7 THE GAME", fr->label,
                            std::string(fr->help) + " There is no before and after picture for this choice.");
                    done = true;
                } else if (pname == "Graphics" && fr && !rp.key.empty()) {
                    prompt("MAKE PREVIEWS TO SEE THIS", fr->label,
                           "No picture for this setting yet. Use the Make previews row at the bottom of the Graphics page: the game plays by itself in a window, in five places, and saves pictures from your own copy.");
                    done = true;
                } else if (fr && (fr->label == "Frame rate cap" || fr->label == "V-sync")) {
                    // LOCAL (PON): the frame times Make previews measured on this PC, the same still frame held at each setting
                    struct Cond {
                        const char* name;
                        const char* label;
                    };
                    std::vector<Cond> conds;
                    std::string what;
                    if (fr->label == "Frame rate cap") conds = {{"cap30", "CAP 30"}, {"cap60", "CAP 60"}}, what = "How many frames of its own the game makes each second. 60 is its full pace.";
                    else if (fr->label == "V-sync") conds = {{"unl_novsync", "V-SYNC OFF"}, {"unl_vsync", "V-SYNC ON"}}, what = "V-sync holds each picture until the screen is ready, so there is no tearing. The game paces itself at 60, so the frame times look alike here; tearing is what changes.";
                    else conds = {{"cap60", "OFF"}, {"fg_refresh", "ON"}}, what = "Extra pictures drawn between the game's own, up to your screen's refresh rate. The game's logic stays at 30 a second.";
                    bool have = PaceOf("cap60") != nullptr && Pic("pv_asp_16x9");
                    for (const Cond& k : conds) have = have && PaceOf(k.name);
                    if (!have && ph(pname)) {  // LOCAL (PON) agent/launcher3
                        c.Picture(ph(pname), x, yb, w, h);
                        caption(x, yb, w, h, "DISPLAY", fr->label, what + " Make previews (Graphics page) measures your own frame rate at each setting and shows it here.");
                    } else if (!have) {
                        prompt("MAKE PREVIEWS TO SEE THIS", fr->label, "Make previews measures your frame rate at each setting and shows it here. Use the Make previews row at the bottom of the Graphics page.");
                    } else {
                        c.Picture(Pic("pv_asp_16x9"), x, yb, w, h);
                        c.Rect(x, yb, w, h, Hex(0x010A06, 215));
                        const float cardh = std::min(190.0f, (h - 270) / float(conds.size()) - 14), gx = x + 40, gw = w - 80;
                        float yy = yb + 36;
                        for (const Cond& k : conds) {
                            const PvPace& p = *PaceOf(k.name);
                            Glass(c, gx, yy, gw, cardh, 14, kEdgeDim, Hex(0x0A3426, 150), Hex(0x041811, 210));
                            c.Spaced(kCondB, 24, gx + 24, yy + 16, kMintText, k.label, 3);
                            char big[64], sub[96];
                            std::snprintf(big, sizeof big, "%.0f", p.shown);
                            std::snprintf(sub, sizeof sub, "pictures a second   game logic %.0f a second   %.1f ms between pictures", p.fps, p.ms);
                            c.T(kCond, 64, gx + 24, yy + 44, kText, big);
                            c.T(kRegular, 15, gx + 24 + c.W(kCond, 64, big) + 14, yy + 72, kDim, sub, gw * 0.5f);
                            // the last frame times as bars (0 to 40 ms), the 60 fps line across
                            const float bx = gx + gw * 0.48f, bw2 = gw * 0.48f - 20, by0 = yy + cardh - 18, bh2 = cardh - 50;
                            const size_t nn = p.t.size();
                            for (size_t i = 0; i < nn; i++) {
                                const float v = std::clamp(p.t[i] / 40.0f, 0.02f, 1.0f);
                                c.Rect(bx + bw2 * float(i) / float(nn), by0 - bh2 * v, std::max(1.0f, bw2 / float(nn) - 1), bh2 * v, p.t[i] > 20 ? Hex(0xFFC21A, 230) : Hex(0x5CF0AA, 230));
                            }
                            c.Rect(bx, by0 - bh2 * (16.7f / 40.0f), bw2, 1, Hex(0xFFFFFF, 90));
                            c.Tr(kMono, 12, bx + bw2, by0 - bh2 * (16.7f / 40.0f) - 16, kDim, "60 fps = 16.7 ms");
                            yy += cardh + 14;
                        }
                        caption(x, yb, w, h, "MEASURED ON THIS PC \xC2\xB7 ONE STILL FRAME", fr->label, what);
                    }
                    done = true;
                } else if (pname == "Display") {
                    c.Rect(x, yb, w, h, Hex(0x031209));
                    const std::string l = fr ? fr->label : "";
                    if (l == "Resolution" && Pic("pv_rn_720") && Pic("pv_rn_1080")) {
                        compare(Pic("pv_rn_720"), Pic("pv_rn_1080"), "1280x720", "", "1920x1080");
                        const std::string found = "YOUR SCREEN " + Sized(g_monitor.width, g_monitor.height) + " " + g_monitor.shape + " \xC2\xB7 AUTO DRAWS " + AutoRes();
                        const float fw = c.SpacedW(kCondB, 20, found.c_str(), 2) + 36;
                        Glass(c, x + (w - fw) / 2, yb + 78, fw, 42, 12, kEdgeHot, Hex(0x0A3426, 235), Hex(0x041811, 245));
                        c.Spaced(kCondB, 20, x + (w - fw) / 2 + 18, yb + 87, kMintText, found.c_str(), 2);
                        caption(x, yb, w, h, "PREVIEW \xC2\xB7 THE MIDDLE OF ONE FRAME",
                                "Resolution", "The same moment in a 1280x720 window and a 1920x1080 one, the middle of the picture shown at the pixels the game drew. More pixels, finer detail.");
                    } else if (l == "Aspect" && Pic("pv_asp_16x9") && Pic("pv_asp_21x9") && Pic("pv_asp_32x9")) {
                        const char* names[3] = {"16:9", "21:9", "32:9"};
                        const char* keys[3] = {"pv_asp_16x9", "pv_asp_21x9", "pv_asp_32x9"};
                        const float ratio[3] = {16.0f / 9, 21.0f / 9, 32.0f / 9};
                        const float avail_w = w - 80, avail_h = h - 250 - 36;
                        float total = 32;
                        for (float r : ratio) total += avail_w / r;
                        const float k = std::min(1.0f, avail_h / total);
                        float yy = yb + 30;
                        for (int i = 0; i < 3; i++) {
                            const float pw = avail_w * k, ph = pw / ratio[i], px = x + (w - pw) / 2;
                            c.Picture(Pic(keys[i]), px, yy, pw, ph);
                            const bool mine = g_monitor.shape == names[i];
                            CutLine(c, px, yy, pw, ph, 0, mine ? kEdgeHot : kEdgeDim, mine ? 3.0f : 1.2f);
                            const std::string lab = std::string(names[i]) + (mine ? "  \xC2\xB7  YOUR SCREEN" : "");
                            const float tw = c.SpacedW(kCondB, 20, lab.c_str(), 3) + 28;
                            Glass(c, px + 14, yy + 14, tw, 36, 10, kEdge, Hex(0x0A3426, 220), Hex(0x041811, 235));
                            c.Spaced(kCondB, 20, px + 28, yy + 20, mine ? kMintText : kText, lab.c_str(), 3);
                            yy += ph + 16;
                        }
                        caption(x, yb, w, h, "PREVIEW \xC2\xB7 THE GAME, ONE MOMENT AT THREE SCREEN SHAPES", "Aspect",
                                "Wider screens see more of the room at the sides. The health and focus bars stay near the middle, inside the 16:9 area.");
                    } else if (l == "Display mode" && ph(pname)) {  // LOCAL (PON) agent/launcher3: a frame of the game, the mode named
                        c.Picture(ph(pname), x, yb, w, h);
                        const char* modes[3] = {"FULLSCREEN", "BORDERLESS", "WINDOWED"};
                        const char* m = modes[std::min(uint32_t(Get().display_mode), 2u)];
                        if (Get().display_mode == DisplayMode::Windowed) {  // a window frame drawn round a smaller picture
                            const float fx2 = x + w * 0.14f, fy2 = yb + h * 0.08f, fw2 = w * 0.72f, fh2 = h * 0.56f;
                            c.Rect(x, yb, w, h, Hex(0x010A06, 200));
                            c.Rect(fx2 - 2, fy2 - 30, fw2 + 4, fh2 + 32, Hex(0x1C2B22));
                            c.T(kRegular, 15, fx2 + 10, fy2 - 24, kDim, "Path of Neo Remastered");
                            c.Picture(ph(pname), fx2, fy2, fw2, fh2);
                        }
                        const float tw = c.SpacedW(kCondB, 20, m, 3) + 32;
                        Glass(c, x + 26, yb + 24, tw, 38, 10, kEdge, Hex(0x0A3426, 220), Hex(0x041811, 235));
                        c.Spaced(kCondB, 20, x + 42, yb + 31, kMintText, m, 3);
                        caption(x, yb, w, h, "THE WINDOW AROUND THE GAME", l,
                                "These change the window around the game, not what is drawn inside it. Fullscreen (normal) fills your screen at its own video mode, so Alt+Tab stays quick; Borderless looks the same; Windowed is a window you can move and size.");
                    } else if (l == "Display mode") {
                        prompt("NOTHING IN THE PICTURE CHANGES", l,
                               "Fullscreen, Borderless and Windowed change the window around the game, not what is drawn inside it, so there is nothing to compare. Borderless fills the screen and lets you switch to other apps quickly.");
                    } else if ((l == "Resolution" || l == "Aspect") && ph(pname)) {
                        // LOCAL (PON) agent/launcher3: no window-size / screen-shape shots (a hidden run cannot resize): a frame of the game
                        c.Picture(ph(pname), x, yb, w, h);
                        caption(x, yb, w, h, "DISPLAY", l, fr ? fr->help : "");
                    } else if (l == "Resolution" || l == "Aspect") {
                        prompt("MAKE PREVIEWS TO SEE THIS", l, "No picture for this setting yet. Use the Make previews row at the bottom of the Graphics page.");
                    } else if (const Picture* bg = ph(pname)) {  // LOCAL (PON) agent/launcher3: a frame of the game, the row's help over it
                        c.Picture(bg, x, yb, w, h);
                        caption(x, yb, w, h, "DISPLAY", l.empty() ? "Display" : l, fr ? fr->help : "");
                    } else {
                        prompt("NO PICTURE FOR THIS ONE", l.empty() ? "Display" : l, fr ? fr->help : "");
                    }
                    done = true;
                } else if (pname == "Controls") {
                    c.Rect(x, yb, w, h, Hex(0x031209));
                    if (const Picture* bg = ph(pname)) c.Picture(bg, x, yb, w, h), c.Rect(x, yb, w, h, Hex(0x010A06, 175));  // LOCAL (PON) agent/launcher3
                    else if (game_art) backdrop(x, yb, w, h, 0.3f);
                    input::Pad p{};
                    for (int port = 0; port < 4; port++)
                        if ((p = input::Poll(port)).connected) break;
                    {  // LOCAL (PON): our own controller drawing (launcher_pad.h): DualSense-like or Xbox-like, every input on its own
                        namespace pa = app::padart;
                        int port = 0;
                        while (port < 3 && !input::Poll(port).connected) port++;
                        const float uw = 2 * pa::kHalfW, uh = pa::kBottom - pa::kTop;
                        const float room_h = h - 240;  // the caption sits below
                        const float k = std::max(0.3f, std::min((w - 40) / uw, (room_h - 40) / uh));
                        const float top = yb + std::max(16.0f, (room_h - uh * k) / 2);
                        const input::PadKind kind = input::Kind(port);
                        const uint32_t* layout = launcher::ValueKey("pad_layout");
                        static const bool edge_env = std::getenv("PON_PAD_EDGE") != nullptr;  // test: draw the Edge's extra keys
                        const uint32_t extras = input::Extras(port);
                        pa::View v{c.dl, (x + w / 2) * c.s, (top - pa::kTop * k) * c.s, k * c.s, c.Fo(kCondB, int(26 * c.s)), c.Fo(kCond, int(28 * c.s)),
                                   ui.device == 2 ? 1 : ui.device == 3 ? 2 : 0, !layout || *layout != 0,
                                   edge_env || (kind.vendor == 0x054C && kind.product == 0x0DF2) || (extras & 0x78) != 0, extras};
                        pa::DrawPad(v, p);
                    }
                    title = p.connected ? "Controller test" : "No controller found";
                    body = p.connected ? "Move a stick or press a button and it lights up here. Nothing you press here changes a setting."
                                       : "Plug in a controller, or play with the keyboard and mouse.";
                    caption(x, yb, w, h, "CONTROLS", title, body);
                    done = true;
                } else if (pname == "Audio") {
                    c.Rect(x, yb, w, h, Hex(0x031209));
                    if (const Picture* bg = ph(pname)) c.Picture(bg, x, yb, w, h), c.Rect(x, yb, w, h, Hex(0x010A06, 150));  // LOCAL (PON) agent/launcher3
                    else if (game_art) backdrop(x, yb, w, h, 0.3f);
                    const Settings& st = Get();
                    const std::pair<const char*, uint32_t> mix[2] = {{"Effects", st.vol_effects}, {"Music and voices", st.vol_streams}};
                    float yy = yb + h * 0.25f;
                    const float bx = x + w * 0.12f, bw = w * 0.76f;
                    for (auto& [name, v] : mix) {
                        const int val = int(v * st.vol_master / 100);
                        c.Spaced(kCondB, 28, bx, yy, kText, name, 2);
                        const std::string t = std::to_string(val) + "%";
                        c.Tr(kMono, 22, bx + bw, yy + 4, kMintText, t.c_str());
                        CutFill(c, bx, yy + 46, bw, 18, 6, Hex(0x15281B));
                        if (val > 0) CutFill(c, bx, yy + 46, bw * val / 100.0f, 18, 6, Hex(0x2BD77E), Hex(0x0F8A4A));
                        yy += 120;
                    }
                    caption(x, yb, w, h, "AUDIO", "What you will hear", "Each volume after Master is applied.");
                    done = true;
                } else if (pname == "Game") {
                    c.Rect(x, yb, w, h, Hex(0x031209));
                    // LOCAL (PON): a picture per row and value, loaded from launcher_art (pv_game_<row>_<value>.jpg); the old frame when missing
                    const std::string gl = fr ? fr->label : std::string();
                    std::string gkey;
                    if (gl == "Skip intro logos") gkey = std::string("pv_game_skip_") + (V("skip_intro") ? "1" : "0");
                    else if (gl == "Launcher animation") gkey = std::string("pv_game_anim_") + (Get().launcher_intro ? "1" : "0");
                    else if (gl == "Keep last checkpoint") gkey = std::string("pv_game_checkpoint_") + (V("keep_checkpoint") ? "1" : "0");
                    else if (gl == "On-screen stats") gkey = "pv_game_stats_" + std::to_string(std::min<uint32_t>(Get().stats_overlay, 2));
                    else if (gl == "Title bar statistics") gkey = std::string("pv_game_title_") + (Get().title_stats ? "1" : "0");
                    else if (gl == "Language") gkey = "pv_game_language";
                    const Picture* gp = gkey.empty() ? nullptr : Pic(gkey);
                    if (!gp && gl == "Title bar statistics") {  // no honest picture of a window title: a clean card
                        prompt("WINDOW TITLE", gl, std::string(Get().title_stats ? "On: the title bar of the game window shows the frame rate, frame times, CPU, GPU and memory, once a second. " : "Off: the game window's title bar stays plain. ") + fr->help);
                        done = true;
                    }
                    if (!done) {
                    c.Picture(gp ? gp : ph(pname) ? ph(pname) : Pic("pv_asp_16x9"), x, yb, w, h);  // LOCAL (PON) agent/launcher3: a frame of the game
                    if (gl != "Language") {  // LOCAL (PON): only the Language row shows a sample subtitle
                        caption(x, yb, w, h, gp ? "PREVIEW \xC2\xB7 THE GAME, ONE FRAME" : "GAME", gl, fr ? fr->help : "");
                        done = true;
                    }
                  if (!done) {
                    const LANGID ui_lang = PRIMARYLANGID(GetUserDefaultUILanguage());
                    const uint32_t lang = V("language") ? V("language") : ui_lang == LANG_FRENCH ? 4 : ui_lang == LANG_SPANISH ? 5 : 1;
                    const char* line = lang == 4 ? "Les sous-titres s'affichent en fran\xC3\xA7" "ais." : lang == 5 ? "Los subt\xC3\xADtulos se ven en espa\xC3\xB1ol." : "Subtitles will be shown in English.";
                    const float tw = c.W(kSemi, 26, line);
                    c.Rect(x + w / 2 - tw / 2 - 14, yb + h * 0.55f, tw + 28, 40, Hex(0, 184));
                    c.Tc(kSemi, 26, x + w / 2, yb + h * 0.55f + 4, IM_COL32_WHITE, line);
                    caption(x, yb, w, h, "SUBTITLES \xC2\xB7 HOW THEY WILL LOOK", "Language",
                            std::string("Changes the subtitles and menus to ") + (lang == 4 ? "French" : lang == 5 ? "Spanish" : "English") + " (from the next start). The voices stay English.");
                    done = true;
                  }
                  }
                }
                // LOCAL (PON): Saves, Packs, Help and Co-op keep their own look; a frame there only from the player's own previews
                std::error_code art_ec;
                const bool own_art = fs::is_directory(ExeDir() / L"launcher_art", art_ec) && fs::exists(ExeDir() / L"launcher_art" / L"pv_ph-office.jpg", art_ec);
                if (!done && fr && (((pname == "Saves" || pname == "Packs" || pname == "Help" || BetaPage(pname) || pname == "Developer") && own_art) || pname == "Graphics")) {
                    if (const Picture* bg = ph(pname)) {
                        c.Picture(bg, x, yb, w, h);
                        std::string kick = BetaPage(pname) ? std::string("LOCAL BETA \xC2\xB7 ONLINE PRE-ALPHA") : ShownPage(pname);
                        for (char& ch : kick) ch = char(std::toupper(static_cast<unsigned char>(ch)));
                        caption(x, yb, w, h, kick.c_str(), fr->label, fr->help);
                        done = true;
                    }
                }
                if (!done) hero(x, yb, w, h);
                c.dl->PopClipRect();
                CutLine(c, mx, cy0, mw, chh, 20, kEdge, 1.5f);
                Brackets(c, mx, cy0, mw, chh, 20);
            }
            IntroEnd(c.dl, mv, IntroP(0.3, 0.55), 0, 26, s);
            {  // the picture eases in when the row or page changes
                g_pic_sig = nullptr;
                if (pv_sig_now != pv_sig) pv_sig = pv_sig_now, pv_at = now;
                const float ke = EaseSince(pv_at, 0.2);
                VtxFade(c.dl, mv2, 0.35f + 0.65f * ke, 0, 8 * (1 - ke) * s);
            }

            // ---- the corrections window
            if (ui.fix_open) {
                c.Rect(0, 0, iw, ih, Hex(0x010402, 199));
                const float mw2 = 860, mx2 = (iw - mw2) / 2;
                const int m = int(warnings.size()), g = int(generic.size());
                std::vector<float> item_h;
                float items = 0;
                for (auto& w : warnings) item_h.push_back(32 + 26 + c.H(kRegular, 19, w.text.c_str(), mw2 - 80 - 200)), items += item_h.back();
                for (auto& t : generic) item_h.push_back(32 + c.H(kRegular, 19, t.c_str(), mw2 - 80)), items += item_h.back();
                const float mh = 36 + 46 + 50 + items + 20 + 54 + 36;
                const float my = std::max(20.0f, (ih - mh) / 2);
                Glass(c, mx2, my, mw2, mh, 20, Hex(0xFFB627, 160), Hex(0x14100A, 245), Hex(0x0A0804, 250));
                const std::string t = std::to_string(m + g) + (m + g == 1 ? " setting " : " settings ") + (g ? "will be corrected" : "to check");
                c.T(kBold, 34, mx2 + 40, my + 36, kText, t.c_str());
                c.T(kRegular, 20, mx2 + 40, my + 82, kBody,
                    g ? "These happen when you press Play. Change the setting now if you want something else."
                      : "Nothing is changed for you. Change the setting now if you want something else.",
                    mw2 - 80);
                float yy = my + 132;
                for (int i = 0; i < m + g; i++) {
                    c.Rect(mx2 + 40, yy, mw2 - 80, 1, Hex(0xFFB627, 64));
                    if (i < m) {
                        c.T(kBold, 22, mx2 + 40, yy + 16, kText, warnings[i].row->label);
                        c.T(kRegular, 19, mx2 + 40, yy + 42, kAmber, warnings[i].text.c_str(), mw2 - 80 - 200);
                        const float bx = mx2 + mw2 - 40 - 150, by = yy + item_h[i] / 2 - 24;
                        if (button(bx, by, 150, 48, "GO TO SETTING", ui.fix_focus == i, 18) || c.Over(bx, by, 150, 48)) {
                            if (moved) ui.fix_focus = i;
                            if (click) ui.GoTo(warnings[i]), ui.fix_open = false, click = false;
                        }
                    } else {
                        c.T(kRegular, 19, mx2 + 40, yy + 16, kAmber, generic[i - m].c_str(), mw2 - 80);
                    }
                    yy += item_h[i];
                }
                const float oy = yy + 20;
                if (button(mx2 + 40, oy, 110, 54, "OK", ui.fix_focus < 0, 22, 2) || c.Over(mx2 + 40, oy, 110, 54)) {
                    if (moved) ui.fix_focus = -1;
                    if (click) ui.fix_open = false, click = false;
                }
                if (click && !c.Over(mx2, my, mw2, mh)) ui.fix_open = false;
            }
            // ---- LOCAL (PON): the dropdown of a row: every value at once, the current one ticked, the highlighted one on the green bar
            if (ui.dd >= 0 && ui.dd < n && rows[ui.dd]->list) {
                Row& r = *rows[ui.dd];
                const std::vector<std::string> items = r.list();
                const int m = int(items.size());
                const int cur = r.list_cur ? r.list_cur() : -1;
                ui.dd_hi = std::clamp(ui.dd_hi, 0, std::max(0, m - 1));
                const float ke = EaseSince(ui.dd_at, 0.16);
                const float item_h = 42, pad = 10;
                float widest = 0;
                for (auto& t : items) widest = std::max(widest, c.W(kSemi, 19, t.c_str()));
                const float pw = std::min(std::max(ui.dd_w + 70, widest + 100), iw2 + 20);
                const float full = m * item_h + 2 * pad;
                const float ph2 = std::min(full, std::max(item_h * 3, ui.dd_bot - ui.dd_top - 10));
                const float px2 = ui.dd_x - 6 - pw;
                const float py2 = std::clamp(ui.dd_mid - ph2 / 2, ui.dd_top + 5, std::max(ui.dd_top + 5, ui.dd_bot - ph2 - 5));
                c.Rect(0, 0, iw, ih, Hex(0x010402, int(110 * ke)));
                const int m0 = VtxMark(c.dl);
                CutGlow(c, px2, py2, pw, ph2, 14, kG3, 12, 70);
                Glass(c, px2, py2, pw, ph2, 14, kEdgeHot, Hex(0x0A3426, 245), Hex(0x041811, 250));
                // keep the highlighted entry in view
                const float view = ph2 - 2 * pad, hi_top = ui.dd_hi * item_h, maxs = std::max(0.0f, m * item_h - view);
                if (ui.dd_scroll > 1e8f) ui.dd_scroll = std::clamp(hi_top - view / 2 + item_h / 2, 0.0f, maxs);
                if (hi_top < ui.dd_scroll) ui.dd_scroll = hi_top;
                if (hi_top + item_h > ui.dd_scroll + view) ui.dd_scroll = hi_top + item_h - view;
                ui.dd_scroll = std::clamp(ui.dd_scroll, 0.0f, maxs);
                const bool over = c.Over(px2, py2, pw, ph2);
                if (wheel != 0 && over) ui.dd_hi = std::clamp(ui.dd_hi + (wheel > 0 ? -1 : 1), 0, m - 1);
                c.dl->PushClipRect(c.P(px2 + 4, py2 + pad), c.P(px2 + pw - 4, py2 + ph2 - pad), true);
                for (int i = 0; i < m; i++) {
                    const float iy = py2 + pad + i * item_h - ui.dd_scroll;
                    if (iy + item_h < py2 || iy > py2 + ph2) continue;
                    const bool hov = over && c.Over(px2 + 4, iy, pw - 8, item_h) && c.Over(px2, py2 + pad, pw, ph2 - 2 * pad);
                    if (hov && moved) ui.dd_hi = i;
                    const bool hi = i == ui.dd_hi;
                    if (hi) {
                        CutFill(c, px2 + 8, iy + 2, pw - 16 - (full > ph2 ? 8 : 0), item_h - 4, 8, Hex(0x0D3F27), Hex(0x062818));
                        CutLine(c, px2 + 8, iy + 2, pw - 16 - (full > ph2 ? 8 : 0), item_h - 4, 8, kEdgeHot, 1.8f);
                    }
                    if (i == cur) {  // the current value: a tick
                        const float tx = px2 + 24, ty2 = iy + item_h / 2;
                        c.dl->AddPolyline(std::array<ImVec2, 3>{c.P(tx, ty2), c.P(tx + 4, ty2 + 4), c.P(tx + 11, ty2 - 5)}.data(), 3, hi ? kMintText : kG3, 0, 2.6f * c.s);
                    }
                    c.T(kSemi, 19, px2 + 46, iy + item_h / 2 - 12, hi ? IM_COL32_WHITE : i == cur ? kMintText : kText, items[i].c_str());
                    if (hov && click) {
                        r.list_set(i);
                        Note("Not saved yet");
                        ui.dd = -1;
                        click = false;
                    }
                }
                c.dl->PopClipRect();
                if (full > ph2) {  // its own scroll bar
                    const float hh = view * view / (m * item_h), y0 = py2 + pad + (view - hh) * ui.dd_scroll / std::max(1.0f, maxs);
                    c.Rect(px2 + pw - 10, py2 + pad, 3, view, Hex(0x5CF0AA, 30));
                    c.Rect(px2 + pw - 10, y0, 3, hh, kG3);
                }
                VtxFade(c.dl, m0, 0.15f + 0.85f * ke, 0, -10 * (1 - ke) * s);
                if (click && ui.dd >= 0 && !over) ui.dd = -1, click = false;  // a click outside closes it
            }
            if (g_credits && mw <= 200) {  // no middle column: credits as a window
                c.Rect(0, 0, iw, ih, Hex(0x010402, 199));
                const float mw2 = 900, mh = 470, mx2 = (iw - mw2) / 2, my = (ih - mh) / 2;
                Glass(c, mx2, my, mw2, mh);
                c.T(kSerif, 40, mx2 + 40, my + 30, kCream, "Twilight Orchard");
                c.T(kRegular, 19, mx2 + 40, my + 96, kBody,
                    "The Matrix: Path of Neo Remastered, a fan-made port. Developed by Twilight Orchard. Created by TheRealAfsan.\n\n"
                    "Built on XboxXBE-Recomp by TGP482 (MIT). SDL (zlib), Dear ImGui (MIT), toml++ (MIT), Zydis (MIT), DirectX Shader Compiler.\n"
                    "Fonts: Barlow, Barlow Condensed, IBM Plex Mono and Playfair Display (SIL Open Font License 1.1).\n\n"
                    "The game and its names belong to their owners. You need your own copy of the game.",
                    mw2 - 80);
            }
        };

        // ================================================================ the disc screens
        auto draw_disc = [&] {
            if (!g_dropped.empty() && !setup::Get().busy) {
                const std::wstring path = g_dropped;
                g_dropped.clear();
                ui.Check(path);
            }
            setup::Snapshot st = setup::Get();
            if (ui.disc_busy && !st.busy) {  // it just finished
                ui.disc_busy = false;
                if (st.ready) {
                    g_game = ProbeGame();
                    ui.screen = Screen::Main;
                    Note("Game disc verified. Ready to play");
                    if (ui.play_after) ui.play = true, ui.play_after = false;
                    return;
                }
                if (st.file.mark == setup::Mark::Failed) {  // the details of a wrong disc
                    const GameProbe p = CheckGamePath(ui.disc_path);
                    ui.wrong_title = p.title.empty() ? "This disc will not work" : p.title;
                    ui.wrong_body = p.detail.empty() ? st.file.text : p.detail;
                    ui.wrong_found = p.found.empty() ? "Not this game" : p.found;
                } else if (!ui.cancelled) {  // a later step failed: say which
                    ui.wrong_title = st.integrity.mark == setup::Mark::Failed ? "Some game files are damaged" : "The game could not be prepared";
                    ui.wrong_body = st.integrity.mark == setup::Mark::Failed ? st.integrity.text : st.prepare.text;
                    ui.wrong_found = "Path of Neo, original Xbox, North America";
                }
            }
            // LOCAL (PON): the same look as the main screen: the card and the buttons' column on the left, one glass panel on
            // the right in the place of the picture and the settings
            const float lx = x0, lw = side_w;
            const float px0 = lx + lw + gap, pw0 = x0 + cw - px0;
            const char* kicker = st.busy ? (ui.disc_busy && ui.disc_file.size() ? "CHECKING YOUR GAME FILES" : "SETTING UP") : !ui.wrong_title.empty() ? "THIS DISC WILL NOT WORK"
                                 : g_game.state == 1 ? "CHANGE GAME DISC" : "FIRST TIME SETUP";  // LOCAL (PON) agent/launcher3
            {
                const char* desc = "Your own copy of the Xbox game, rebuilt to run natively. Nothing from the game is included with this port.";
                const float desc_h = c.H(kRegular, 17, desc, lw - 56), card_h = 24 + 18 + 10 + 44 + 12 + desc_h + 24;
                Glass(c, lx, top_y, lw, card_h);
                Brackets(c, lx, top_y, lw, card_h, 20);
                c.Spaced(kMono, 13, lx + 28, top_y + 24, kG3, kicker, 3.5f);
                c.Spaced(kCond, 40, lx + 28, top_y + 50, kText, "PATH OF NEO", 2);
                c.Spaced(kCond, 40, lx + 28 + c.SpacedW(kCond, 40, "PATH OF NEO ", 2), top_y + 50, kG3, "REMASTERED", 2);
                c.T(kRegular, 17, lx + 28, top_y + 106, kBody, desc, lw - 56);
                const char* fine = "You need your own copy of the game. This is a fan-made port and does not include any game files. Your disc file stays on this computer.";
                const float fh = c.H(kRegular, 16, fine, lw - 8);
                c.T(kRegular, 16, lx + 4, bot_y - fh - 4, kDim, fine, lw - 8);
                char ver[32];
                std::snprintf(ver, sizeof ver, "v%s", kVersion);
                c.T(kMono, 14, lx + 4, bot_y - fh - 34, kDim, ver);
            }
            Glass(c, px0, top_y, pw0, bot_y - top_y);
            Brackets(c, px0, top_y, pw0, bot_y - top_y, 20);
            const float x = px0 + 64, w = pw0 - 128;
            // LOCAL (PON) agent/prompts: device 3 = Switch (accept is the south button, labelled B)
            const Cap a = ui.device == 2 ? Cap{"", Hex(0x8DB6FF), true, -1, 1} : ui.device == 1 ? Cap{"A", Hex(0x7BE07F), true} : ui.device == 3 ? Cap{"B", Hex(0xE6E6E6), true} : Cap{"Enter"};
            const Cap b = ui.device == 2 ? Cap{"", Hex(0xFF8C93), true, -1, 2} : ui.device == 1 ? Cap{"B", Hex(0xFF8078), true} : ui.device == 3 ? Cap{"A", Hex(0xE6E6E6), true} : Cap{"Esc"};
            auto prompts = [&](const char* back) {
                const float py = bot_y - 44;
                float px = x;
                px += DrawCap(c, px, py, a) + 8;
                c.T(kRegular, 16, px, py - 10, kDim, "Select");
                px += c.W(kRegular, 16, "Select") + 26;
                if (back) {
                    px += DrawCap(c, px, py, b) + 8;
                    c.T(kRegular, 16, px, py - 10, kDim, back);
                }
            };
            auto heading = [&](const char* kick, const std::string& head, ImU32 kc = 0) {
                c.Spaced(kMono, 15, x, top_y + 56, kc ? kc : kMintText, kick, 4);
                std::string up = head;
                for (char& ch : up) ch = char(std::toupper(static_cast<unsigned char>(ch)));
                c.Spaced(kCond, 68, x, top_y + 84, kText, up.c_str(), 3);
            };
            if (st.busy) {
                heading(ui.disc_busy ? "THIS TAKES A FEW MINUTES" : "WORKING", "Setting up your game");
                c.T(kMono, 17, x, top_y + 170, kSoft, ui.disc_file.c_str());
                const setup::Line* lines[3] = {&st.file, &st.integrity, &st.prepare};
                const char* names[3] = {"Identify disc", "Verify files", "Prepare game"};
                const char* idle[3] = {"Finding out which game and version this is", "Checking that every file is complete", "Getting the files ready for this computer"};
                float yy = top_y + 220, total = 0;
                const float rh = 112;
                for (int i = 0; i < 3; i++) {
                    const setup::Line& l = *lines[i];
                    const bool done = l.mark == setup::Mark::Done, run = l.mark == setup::Mark::Running, bad = l.mark == setup::Mark::Failed;
                    total += done ? 1.0f : run ? l.fraction : 0;
                    Glass(c, x, yy, w, rh - 14, 12, run ? kEdgeHot : kEdgeDim, Hex(0x0A3426, run ? 150 : 90), Hex(0x041811, 200));
                    const float cy = yy + (rh - 14) / 2;
                    CutFill(c, x + 20, cy - 24, 48, 48, 10, done ? Hex(0x2BD77E) : Hex(0x0A3220, 220));
                    CutLine(c, x + 20, cy - 24, 48, 48, 10, done || run ? kEdgeHot : bad ? kAmberIcon : kEdgeDim, 1.6f);
                    const std::string num = std::to_string(i + 1);
                    c.Tc(kMono, 20, x + 44, cy - 13, done ? kInk : kText, num.c_str());
                    c.Spaced(kCondB, 28, x + 90, cy - 34, kText, names[i], 2);
                    const std::string text = l.text.empty() || l.mark == setup::Mark::Waiting ? idle[i] : l.text;
                    c.T(kRegular, 18, x + 90, cy + 2, bad ? kAmber : kBody, text.c_str(), w - 90 - 170);
                    const std::string state = done ? "DONE" : run ? std::to_string(int(l.fraction * 100)) + "%" : bad ? "PROBLEM" : "WAITING";
                    c.Tr(kMono, 20, x + w - 24, cy - 13, bad ? kAmber : done || run ? kMintText : kDim, state.c_str());
                    yy += rh;
                }
                CutFill(c, x, yy + 6, w, 10, 4, Hex(0x15281B));
                const float f = std::clamp(total / 3, 0.0f, 1.0f);
                if (f > 0.01f) CutFill(c, x, yy + 6, w * f, 10, 4, Hex(0x2BD77E), Hex(0x0F8A4A));
                const float by = yy + 40;
                const bool hov = button(x, by, 220, 62, "CANCEL", true, 24);
                c.T(kRegular, 18, x + 244, by + 20, kBody, "Stops straight away. Your disc file is not changed.");
                prompts(nullptr);
                if ((press & (kAccept | kBack)) || (click && hov)) {
                    LOGR("launcher: setup cancelled");
                    setup::Cancel();
                    setup::Reset();  // waits for the job to stop, then forgets it: the first screen comes back
                    ui.cancelled = true;
                    ui.play_after = false;
                    ui.disc_busy = false;
                    ui.wrong_title.clear();
                    ui.disc_focus = 0;
                }
                return;
            }
            if (!ui.wrong_title.empty()) {
                const float hy = top_y + 56;
                c.Warn(x, hy - 2, 26);
                c.Spaced(kMono, 15, x + 38, hy + 2, kAmber, "THIS DISC WILL NOT WORK", 4);
                std::string up = ui.wrong_title;
                for (char& ch : up) ch = char(std::toupper(static_cast<unsigned char>(ch)));
                c.Spaced(kCond, 56, x, hy + 34, kText, up.c_str(), 3);
                const float bw0 = std::min(820.0f, w);
                c.T(kRegular, 22, x, hy + 108, kSoft, ui.wrong_body.c_str(), bw0);
                float yy = hy + 108 + c.H(kRegular, 22, ui.wrong_body.c_str(), bw0) + 34;
                const float gh = 28 + 3 * 36;
                Glass(c, x, yy, w, gh, 12, Hex(0xFFB627, 120), Hex(0x2A1C04, 150), Hex(0x1A1203, 210));
                const char* keys[3] = {"Your file", "Found", "Needed"};
                const std::string vals[3] = {ui.disc_file, ui.wrong_found, "Original Xbox version, North America"};
                for (int i = 0; i < 3; i++) {
                    c.T(kRegular, 19, x + 24, yy + 20 + i * 36, Hex(0xD8C49A), keys[i]);
                    c.T(i == 0 ? kMono : kRegular, i == 0 ? 18 : 19, x + 24 + 160, yy + 20 + i * 36, kText, vals[i].c_str(), w - 200);
                }
                yy += gh + 34;
                const char* names[3] = {"CHOOSE ANOTHER FILE", "CHECK THIS FILE AGAIN", "CANCEL"};
                if (press & kLeft) ui.disc_focus = std::max(0, ui.disc_focus - 1);
                if (press & kRight) ui.disc_focus = std::min(2, ui.disc_focus + 1);
                float bx = x;
                int hit = (press & kAccept) ? ui.disc_focus : -1;
                for (int i = 0; i < 3; i++) {
                    const float bw = c.SpacedW(kCondB, 24, names[i], 3) + 64;
                    const bool hov = button(bx, yy, bw, 62, names[i], ui.disc_focus == i, 24, i == 0 && ui.disc_focus != 0 ? 0 : 0);
                    if (hov) {
                        if (moved) ui.disc_focus = i;
                        if (click) hit = i, click = false;
                    }
                    bx += bw + 14;
                }
                if (press & kBack) hit = 2;
                prompts("Cancel");
                if (hit == 0 && focused) PickGameFile(GetActiveWindow()), before = ~0u;
                else if (hit == 1) g_dropped = ui.disc_path;
                else if (hit == 2) setup::Reset(), ui.wrong_title.clear(), ui.cancelled = true, ui.disc_focus = 0;
                return;
            }
            // the first screen
            heading(g_game.state == 1 ? "YOUR GAME IS SET UP" : "FREE YOUR DISC \xC2\xB7 YOU ONLY DO THIS ONCE", g_game.state == 1 ? "Change game disc" : "Load your game disc");  // LOCAL (PON) agent/launcher3
            c.T(kRegular, 22, x, top_y + 170, kSoft,
                ui.cancelled ? "Cancelled. Nothing was changed. Choose a file when you are ready."
                : g_game.state == 1 ? "Your game is set up already. Choose another disc file to use that one instead, or go back."
                                    : "It takes a few minutes. Your disc file is read, never changed.");
            const float dy = top_y + 230, dh = std::min(360.0f, bot_y - top_y - 460);
            const bool drag = g_drag_over;
            Glass(c, x, dy, w, dh, 14, drag ? kEdgeHot : kEdgeDim, Hex(0x0A3426, drag ? 200 : 90), Hex(0x041811, 210));
            {
                const ImU32 dash = Hex(0x7DFFA0, drag ? 200 : 110);
                for (float d = 18; d < w - 18; d += 12) c.Rect(x + d, dy + 10, 6, 2, dash), c.Rect(x + d, dy + dh - 12, 6, 2, dash);
                for (float d = 18; d < dh - 18; d += 12) c.Rect(x + 10, dy + d, 2, 6, dash), c.Rect(x + w - 12, dy + d, 2, 6, dash);
            }
            const ImU32 ic = drag ? kGreen : Hex(0x7DAE8C);
            const float icx = x + w / 2, icy = dy + dh / 2 - 50;
            c.dl->AddCircle(c.P(icx, icy), 40 * s, ic, 48, 2 * s);
            c.dl->AddCircle(c.P(icx, icy), 12 * s, ic, 32, 2 * s);
            c.Tc(kBold, 30, icx, icy + 56, kText, drag ? "Let go to check this disc" : "Drag your disc file here");
            c.Tc(kRegular, 19, icx, icy + 100, kBody, "Original Xbox version, North America, as an .iso file");
            const float by = dy + dh + 30;
            // LOCAL (PON): after a cancel the way out reads BACK, and Esc / B takes it on this screen too
            // LOCAL (PON) agent/launcher3: opened from the main screen with a game already set up (Help > Change game disc), the way
            // out is BACK too: "Set up later" read as if the game would be lost
            const bool back_out = ui.cancelled || g_game.state == 1;
            const char* laterLabel = back_out ? "BACK" : "SET UP LATER";
            const float w0 = c.SpacedW(kCondB, 26, "CHOOSE A FILE", 3) + 72, w1 = c.SpacedW(kCondB, 26, laterLabel, 3) + 72;
            if (press & kLeft) ui.disc_focus = 0;
            if (press & kRight) ui.disc_focus = 1;
            ui.disc_focus = std::clamp(ui.disc_focus, 0, 1);
            const bool h0 = button(x, by, w0, 66, "CHOOSE A FILE", ui.disc_focus == 0, 26, 2 * 0);
            const bool h1 = button(x + w0 + 14, by, w1, 66, laterLabel, ui.disc_focus == 1, 26);
            if (moved && h0) ui.disc_focus = 0;
            if (moved && h1) ui.disc_focus = 1;
            const bool pick = (click && h0) || ((press & kAccept) && ui.disc_focus == 0);
            const bool later = (click && h1) || ((press & kAccept) && ui.disc_focus == 1) || (press & kBack);
            prompts(back_out ? "Back" : "Set up later");
            if (pick && focused) PickGameFile(GetActiveWindow()), before = ~0u;
            else if (later) {
                ui.screen = Screen::Main;
                ui.play_after = false;
                if (g_game.state != 1) Note("Load your game disc before you play");
            }
        };

        // ================================================================ this frame
        if (ui.screen == Screen::Main) {
            draw_main();
            // Play with no usable game: the disc screen first; with the game code not built yet: build it first
            if (ui.play && !in_game && !test) {
                GameFiles game;
                if (g_game.state != 1) {
                    ui.play = false;
                    ui.play_after = true;
                    ui.screen = Screen::Disc;
                    setup::Reset();
                } else if (ReadGame(g_game.path, game) && !GameCodeCurrent(game)) {
                    ui.play = false;
                    ui.play_after = true;
                    ui.screen = Screen::Disc;
                    ui.disc_path = g_game.path.wstring();
                    ui.disc_file = g_game.name;
                    ui.disc_busy = true;
                    setup::Prepare(g_game.path);
                }
            }
            if (ui.play) ui.screen = Screen::Starting, ui.start_at = now;
        } else if (ui.screen == Screen::Disc) {
            draw_disc();
            if (ui.play && ui.screen == Screen::Main) ui.screen = Screen::Starting, ui.start_at = now;
        } else if (ui.screen == Screen::Starting) {
            if (in_game) ui.done = true;
            else {
                draw_main();
                c.Rect(0, 0, iw, ih, Hex(0x010302, 219));
                const float k = std::clamp(float((now - ui.start_at) / 1.1), 0.0f, 1.0f);
                c.Tc(kCond, 132, iw / 2, ih / 2 - 230, kText, "Starting");
                c.Rect(iw / 2 - 260, ih / 2 - 34, 520, 3, Hex(0x1E3426));
                c.Rect(iw / 2 - 260, ih / 2 - 34, 520 * k, 3, kRed);
                c.Tc(kRegular, 28, iw / 2, ih / 2, kText, "The game window opens in a moment.");
                const char* t = "The launcher no longer listens to your controller. The game has it now.";
                const float tw = c.W(kRegular, 21, t) + 58, tx = iw / 2 - tw / 2, ty = ih / 2 + 66;
                c.dl->AddRect(c.P(tx + 6, ty + 4), c.P(tx + 38, ty + 24), kBody, 9 * s, 0, 2 * s);  // a pad, struck through
                c.dl->AddLine(c.P(tx + 2, ty), c.P(tx + 42, ty + 28), Hex(0xFF5A6E), 2.6f * s);
                c.T(kRegular, 21, tx + 58, ty + 2, kBody, t);
                if (!generic.empty()) c.Tc(kRegular, 20, iw / 2, ih / 2 + 136, kAmber, ("Corrected: " + generic[0]).c_str());
                if (k >= 1 && pending_shot.empty()) ui.done = true;
            }
        }

        ImGui::Render();
        ID3D11RenderTargetView* target = gfx.target.Get();
        const float clear[4] = {3 / 255.0f, 6 / 255.0f, 4 / 255.0f, 1};
        gfx.context->OMSetRenderTargets(1, &target, nullptr);
        gfx.context->ClearRenderTargetView(target, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        if (!pending_shot.empty() && ++shot_wait >= 3) {
            if (shot_dir && *shot_dir) {
                fs::create_directories(shot_dir, ec);
                const fs::path file = fs::path(shot_dir) / (pending_shot + ".png");
                LOGR("launcher: shot %s %s", PathText(file).c_str(), SaveBackBuffer(gfx, file) ? "saved" : "FAILED");
            }
            pending_shot.clear();
        }
        if (!script.empty() && script_at >= script.size() && pending_shot.empty() && ui.screen != Screen::Starting && !setup::Get().busy &&
            !launcher::mp::RoomBusy() && !ui.play && !launcher::online::Get().in_room && launcher::online::Get().match == launcher::online::Match::Off &&
            now - script_t0 >= script.back().at + 0.5)  // LOCAL (PON) agent/netroom: a waiting room keeps a test open; typed keys land first
            ui.done = true;
        if (const HRESULT phr = gfx.chain->Present(1, 0); FAILED(phr)) {
            LOGR("launcher: Present failed 0x%08lx (device removed reason 0x%08lx): the launcher ends", static_cast<unsigned long>(phr),
                 static_cast<unsigned long>(gfx.device->GetDeviceRemovedReason()));
            ui.play = ui.done = true;
        }
        else Sleep(1);
    }

    LOGR("launcher: state at the end: page %s, row %d, zone %s, look %s, play %d, quit game %d", ui.pages[ui.page].name.c_str(), ui.focus,
         ui.zone == Zone::List ? "rows" : "side", kLookName[ui.look], int(ui.play), int(g_quit_game));
    setup::Stop();
    launcher::StopMusic();  // LOCAL (PON): also in the analyse test
    input::SetRaw(false);
    if (tick_off > 0) input::Rumble(0, 0, 0);
    if (ole) RevokeDragDrop(hwnd);
    // LOCAL (PON): every launcher picture goes before the game starts: the textures, and the game's start screen art
    LOGR("launcher: pictures: %u read, %u dropped, held %.0f MB at the end, peak %.0f MB, most reading in one frame %.0f ms", g_picture_loads,
         g_picture_drops, g_picture_bytes / 1048576.0, g_picture_peak / 1048576.0, std::max(g_worst_load_ms, g_frame_load_ms));
    g_pictures.clear();
    g_have_picture.clear();
    g_game_art.clear();
    g_picture_bytes = g_picture_peak = 0;
    g_picture_loads = g_picture_drops = 0;
    g_frame_load_ms = g_worst_load_ms = 0;
    g_forget_previews = false;
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    g_gfx = nullptr;
    g_device = nullptr;
    g_fonts.scale = 0;
    gfx.context->ClearState();
    DestroyWindow(hwnd);
    UnregisterClassW(cls.c_str(), inst);
    if (ole) OleUninitialize();
    launcher::online::Shutdown();  // LOCAL (PON) agent/launcher2: leaves the lobby room
    launcher::mp::RoomShutdown();  // LOCAL (PON) agent/netroom: the game binds the room's port next
    // LOCAL (PON) agent/netroom: PON_LAUNCHER_PLAY_TEST=1: a scripted test may start the game (and saves on Play like a
    // player's run: use PON_SETTINGS_FILE for a copy), for the online room's two-instance proof
    const char* play_test_env = std::getenv("PON_LAUNCHER_PLAY_TEST");
    const bool play_test = test && play_test_env && *play_test_env == '1';
    const bool play = ui.play && (!test || play_test);
    // LOCAL (PON) agent/launcher3: Quit (or closing the window) keeps what was changed too; it used to be lost without a word
    if (g_dirty && !play && !in_game && !test) LOGR("launcher: closed with changes not saved: saving them");
    if ((play || in_game || g_dirty) && (!test || play_test)) {
        std::vector<std::string> ignore;
        Validate(true, ignore);
        Save();
        if (play && !in_game && !test) FocusGameLater();  // LOCAL (PON) agent/netroom: never a test window to the front
    }
    LOGR("launcher: %s", g_quit_game ? "quit game" : play ? "play" : "closed");
    return play;
}

}  // namespace app

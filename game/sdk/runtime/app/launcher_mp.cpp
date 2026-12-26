// LOCAL (PON): the launcher's Multiplayer page and the co-op settings it writes (coop_settings.h, the contract in
// research\mplaunch_contract.md). Built from the Shinobi port's launcher Online / Local Co-op screens (host a room, join
// with a code, Quick Match, your name, who is player 2, split direction) in this launcher's own row style.
//
// Online co-op here is NATIVE: each player runs their own copy of the game from their own launcher and only buttons
// travel between the PCs. Nothing is ever streamed, and the page never offers streaming.
//
// The launcher only collects choices. A part whose game side is not built yet (MarkReady) shows "Coming soon"; its
// preferences (name, player 2's controller, split, input delay, lobby code) are saved for when it arrives.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <chrono>
#include <thread>
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <cwchar>

#include <imgui.h>
#include <toml++/toml.hpp>

#include "app/app.h"  // ProbeGame (G-N4 S3)
#include "app/coop_settings.h"
#include "app/launcher_api.h"
#include "app/launcher_mp.h"
#include "app/launcher_online.h"  // LOCAL (PON): the lobby browser
#include "core/input.h"
#include "core/log.h"

namespace app::coop {

namespace {
Settings g_settings;
uint32_t g_ready = 0;
std::function<std::string()> g_status;

const char* const kModeNames[] = {"off", "local", "online"};
const char* const kRoleNames[] = {"host", "join", "quickmatch"};
const char* const kSplitNames[] = {"side_by_side", "top_bottom"};
const char* const kPadNames[] = {"auto", "pad1", "pad2", "pad3", "pad4", "keyboard"};

template <size_t N>
uint32_t Find(const char* const (&names)[N], const std::string& v, uint32_t fallback) {
    for (uint32_t i = 0; i < N; i++)
        if (v == names[i]) return i;
    return fallback;
}
uint32_t EnvReady() {
    static const uint32_t bits = [] {
        uint32_t b = 0;
        if (const char* e = std::getenv("PON_COOP_READY")) {
            const std::string s = e;
            if (s.find("local") != std::string::npos) b |= kPartLocal;
            if (s.find("online") != std::string::npos) b |= kPartOnline;
            if (s.find("quickmatch") != std::string::npos) b |= kPartQuickMatch;
        }
        return b;
    }();
    return bits;
}
size_t Utf8Count(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s) n += (c & 0xC0) != 0x80;
    return n;
}
std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t')) a++;
    return s.substr(a);
}
// a join entry: a 6-character code goes upper case; otherwise kept as typed (an address)
std::string CleanJoin(std::string s) {
    s = Trim(std::move(s));
    if (s.size() > kMaxJoin) s.resize(kMaxJoin);
    if (s.size() >= 6 && s.size() <= 8 && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isalnum(c) != 0; }))
        for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
int g_ping = -1;
}  // namespace

// G-N4 S14: decode UTF-8, keep only characters the fonts draw, cap the length (a bad byte drops that character)
std::string CleanName(const std::string& in) {
    std::string out;
    size_t n = 0;
    for (size_t i = 0; i < in.size() && n < kMaxName;) {
        const unsigned char b = static_cast<unsigned char>(in[i]);
        uint32_t cp = b;
        size_t len = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : (b >> 3) == 30 ? 4 : 1;
        if (len > 1) {
            if (i + len > in.size()) break;
            cp = b & (0xFF >> (len + 1));
            for (size_t k = 1; k < len; k++) cp = (cp << 6) | (static_cast<unsigned char>(in[i + k]) & 63);
        }
        i += len;
        if (!NameCharOk(cp) || (cp == ' ' && (out.empty() || out.back() == ' '))) continue;  // (dropped letters leave no double space)
        if (cp < 0x80) out += char(cp);
        else out += char(0xC0 | (cp >> 6)), out += char(0x80 | (cp & 63));
        n++;
    }
    return Trim(out);
}
void SetPing(int ms) { g_ping = ms; }
int Ping() {
    static const int test = [] { const char* e = std::getenv("PON_COOP_TEST_PING"); return e && *e ? std::atoi(e) : -1; }();
    return g_ping >= 0 ? g_ping : test;
}

Settings& Get() { return g_settings; }
const char* ModeName(uint32_t m) { return kModeNames[std::min(m, 2u)]; }
const char* RoleName(uint32_t r) { return kRoleNames[std::min(r, 2u)]; }
const char* SplitName(uint32_t s) { return kSplitNames[std::min(s, 1u)]; }
const char* P2PadName(uint32_t p) { return kPadNames[std::min(p, 5u)]; }

// LOCAL (PON): see coop_settings.h
namespace {
uint32_t g_p1_play = kP2Auto, g_p2_play = kP2Auto, g_their_device = 0;
bool g_pads_bound = false;
int g_online_side = -1;
bool PadThere(int port) {
    const input::PadKind k = input::Kind(port);
    return k.real || k.fake;
}
}  // namespace
uint32_t P1PadPlay() { return g_p1_play; }
uint32_t P2PadPlay() { return g_pads_bound ? g_p2_play : g_settings.p2_pad; }
int OnlineSide() { return g_online_side; }
void EndOnline() { g_online_side = -1; }  // LOCAL (PON) overlay
uint32_t TheirDevice() { return g_their_device; }
const char* DeviceName(uint32_t d) {
    static const char* const names[] = {"Not known", "Xbox controller", "DualShock 4", "DualSense", "Switch controller", "Keyboard and mouse"};
    return names[d <= 5 ? d : 0];
}
uint32_t MyDevice() {
    const uint32_t p = g_settings.p1_pad;
    if (p == kP2Keyboard) return kDeviceKeyboard;
    if (p >= kP2Pad1 && p <= kP2Pad4 && PadThere(int(p - kP2Pad1))) return uint32_t(input::Family(int(p - kP2Pad1)));
    for (int i = 0; i < 4; i++)
        if (PadThere(i)) return uint32_t(input::Family(i));
    return kDeviceKeyboard;
}
void BindPads() {
    const uint32_t mode = EffectiveMode();
    if (mode == kOff || g_settings.p1_pad == kP2Auto) return;  // as before: the first controller, or the keys
    uint32_t p1 = g_settings.p1_pad, p2 = mode == kLocal ? g_settings.p2_pad : uint32_t(kP2Auto);
    // without the launcher the controllers are only being found now: wait for the chosen ones (1.5 s at the most)
    const auto here = [&] {
        const auto one = [](uint32_t c) { return c < kP2Pad1 || c > kP2Pad4 || PadThere(int(c - kP2Pad1)); };
        const bool any = PadThere(0) || PadThere(1) || PadThere(2) || PadThere(3);
        return one(p1) && one(p2) && (any || mode != kLocal || p1 != kP2Keyboard || p2 == kP2Keyboard);
    };
    input::Init();  // (once; the launcher has done it already)
    // LOCAL (PON) overlay: raw reads. A plain Poll runs the game's pad hooks, and netplay's read its settings there and keeps
    // them: before ArmOnline (next) that was "no session", so every online start with a chosen controller played alone.
    const bool raw = input::Raw();
    input::SetRaw(true);
    for (int i = 0; i < 75; i++) {
        input::Poll(0);
        if (here()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    input::SetRaw(raw);
    if (p1 != kP2Keyboard && !PadThere(int(p1 - kP2Pad1))) {
        LOGR("coop: the chosen controller (%s) is not there: automatic", P2PadName(p1));
        return;
    }
    const uint32_t device = MyDevice();  // (before the ports trade)
    if (p2 == p1) p2 = kP2Auto;
    if (p1 == kP2Keyboard) {
        for (const Option& o : app::kGame.options)
            if (o.flag && !std::strcmp(o.key, "keyboard_mouse")) *o.flag = true;  // chosen here: on, whatever the Controls page says
        if (mode == kLocal && p2 == kP2Auto)
            for (int i = 0; i < 4 && p2 == kP2Auto; i++)
                if (PadThere(i)) p2 = uint32_t(kP2Pad1 + i);
        if (mode == kLocal && p2 == kP2Auto) p2 = kP2Pad1;  // none yet: the first one plugged in is hers
        if (p2 > kP2Pad1 && p2 <= kP2Pad4) input::Swap(0, int(p2 - kP2Pad1)), p2 = kP2Pad1;  // keyboard.cpp's "player 2 has the first controller"
    } else if (const uint32_t n = p1 - kP2Pad1) {
        input::Swap(0, int(n));
        if (p2 == kP2Pad1) p2 = kP2Pad1 + n;  // it moved to where player 1's was
        p1 = kP2Pad1;
    }
    g_p1_play = p1, g_p2_play = p2;
    g_pads_bound = true;
    LOGR("coop: this PC's player 1 plays with %s (chosen %s), player 2 %s", DeviceName(device),
         P2PadName(g_settings.p1_pad), P2PadName(p2));
}

void MarkReady(Part p) { g_ready |= p; }
bool Ready(Part p) { return ((g_ready | EnvReady()) & p) != 0; }
uint32_t EffectiveMode() {
    const uint32_t m = g_settings.mode;
    if (m == kLocal && LocalReady()) return kLocal;
    if (m == kOnline && OnlineReady()) return kOnline;
    return kOff;
}

void SetStatusProvider(std::function<std::string()> status) { g_status = std::move(status); }
std::string Status() {
    if (g_status) return g_status();
    if (Ping() >= 0) return "Ping " + std::to_string(Ping()) + " ms";
    if (!OnlineReady()) return "Offline";
    return "Not in a room";
}

void Load(const void* table) {
    const toml::table& t = *static_cast<const toml::table*>(table);
    Settings& s = g_settings;
    s.mode = Find(kModeNames, t["coop_mode"].value_or(std::string(ModeName(s.mode))), s.mode);
    s.role = Find(kRoleNames, t["coop_role"].value_or(std::string(RoleName(s.role))), s.role);
    s.join = CleanJoin(t["coop_join"].value_or(s.join));
    s.name = CleanName(t["coop_name"].value_or(s.name));
    s.input_delay = uint32_t(std::clamp<int64_t>(t["coop_input_delay"].value_or(int64_t(s.input_delay)), 0, kMaxInputDelay));
    s.p2_pad = Find(kPadNames, t["coop_p2_pad"].value_or(std::string(P2PadName(s.p2_pad))), s.p2_pad);
    s.p1_pad = Find(kPadNames, t["coop_p1_pad"].value_or(std::string(P2PadName(s.p1_pad))), s.p1_pad);
    s.split = Find(kSplitNames, t["coop_split"].value_or(std::string(SplitName(s.split))), s.split);
    {  // LOCAL (PON) agent/split60: seconds until a fallen player is back beside the other one
        const std::string r = t["coop_respawn"].value_or(std::string("30"));
        s.respawn = r == "off" ? 2u : r == "10" ? 1u : 0u;
    }
    s.public_lobby = t["coop_public"].value_or(s.public_lobby);
    s.stats = t["coop_stats"].value_or(s.stats);  // LOCAL (PON) overlay
    s.lobby = t["coop_lobby"].value_or(s.lobby);  // LOCAL (PON) agent/launcher2
    // test overrides (cotest's two instances), the file's own words
    if (const char* e = std::getenv("PON_COOP_MODE")) s.mode = Find(kModeNames, e, s.mode);
    if (const char* e = std::getenv("PON_COOP_ROLE")) s.role = Find(kRoleNames, e, s.role);
    if (const char* e = std::getenv("PON_COOP_JOIN")) s.join = CleanJoin(e);
    if (const char* e = std::getenv("PON_COOP_NAME")) s.name = CleanName(e);
    if (const char* e = std::getenv("PON_COOP_DELAY")) s.input_delay = uint32_t(std::clamp(std::atoi(e), 0, int(kMaxInputDelay)));
    if (const char* e = std::getenv("PON_COOP_P2_PAD")) s.p2_pad = Find(kPadNames, e, s.p2_pad);
    if (const char* e = std::getenv("PON_COOP_P1_PAD")) s.p1_pad = Find(kPadNames, e, s.p1_pad);
    if (const char* e = std::getenv("PON_COOP_SPLIT")) s.split = Find(kSplitNames, e, s.split);
}

void Save(void* table) {
    toml::table& t = *static_cast<toml::table*>(table);
    const Settings& s = g_settings;
    t.insert_or_assign("coop_mode", std::string(ModeName(s.mode)));
    t.insert_or_assign("coop_role", std::string(RoleName(s.role)));
    t.insert_or_assign("coop_join", s.join);
    t.insert_or_assign("coop_name", s.name);
    t.insert_or_assign("coop_input_delay", int64_t(s.input_delay));
    t.insert_or_assign("coop_p2_pad", std::string(P2PadName(s.p2_pad)));
    t.insert_or_assign("coop_p1_pad", std::string(P2PadName(s.p1_pad)));
    t.insert_or_assign("coop_split", std::string(SplitName(s.split)));
    t.insert_or_assign("coop_respawn", std::string(s.respawn == 2 ? "off" : s.respawn == 1 ? "10" : "30"));
    t.insert_or_assign("coop_public", s.public_lobby);
    t.insert_or_assign("coop_stats", s.stats);  // LOCAL (PON) overlay
    if (!s.lobby.empty()) t.insert_or_assign("coop_lobby", s.lobby);
}

namespace {
const char kCodeAlpha[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";  // 32 symbols
}
std::string RoomCodeEncode(uint32_t ip) {
    std::string s(7, 'A');
    for (int i = 6; i >= 0; i--) { s[i] = kCodeAlpha[ip & 31]; ip >>= 5; }
    return s;
}
bool RoomCodeDecode(const std::string& code, uint32_t& ip) {
    if (code.size() != 7) return false;
    uint64_t v = 0;
    for (char c : code) {
        const char* p = std::strchr(kCodeAlpha, std::toupper(static_cast<unsigned char>(c)));
        if (!p || !*p) return false;
        v = (v << 5) | uint64_t(p - kCodeAlpha);
    }
    if (v > 0xFFFFFFFFull) return false;
    ip = uint32_t(v);
    return true;
}

// LOCAL (PON) agent/netroom: what ArmOnline did, for the H menu and the launcher over the game
namespace {
bool g_armed = false;
std::string g_armed_code, g_met_peer;
uint16_t g_met_port = 0;  // LOCAL (PON) agent/launcher2
}  // namespace
bool Armed() { return g_armed; }
const std::string& ArmedRoomCode() { return g_armed_code; }
namespace { std::string g_session_code; }  // LOCAL (PON) overlay
const std::string& SessionRoomCode() { return g_session_code; }
void SetMetPeer(const std::string& ip_port, uint16_t my_port) { g_met_peer = ip_port, g_met_port = my_port; }

void ArmOnline() {
    Settings& s = g_settings;
    if (EffectiveMode() != kOnline) return;
    if (std::getenv("PON_NET")) return;  // tests / cotest set the session by hand
    // LOCAL (PON) agent/netroom: one-shot FIRST, whatever happens next (a bad code, Quick Match not built): the next plain
    // PLAY is a normal game. PON_COOP_MODE (env tests) leaves the file alone.
    const uint32_t role = s.role;
    if (!std::getenv("PON_COOP_MODE")) {
        s.mode = kOff;
        s.role = kHost;
        app::Save();
        LOGR("coop: one-shot: coop_mode reset to off, coop_role to host in the settings file");
    }
    if (role == kQuickMatch) { LOGR("coop: Quick Match is not built yet: playing single player"); return; }
    const uint16_t port = DirectPort();
    std::string peer;
    if (role == kJoin) {
        if (!g_met_peer.empty()) {  // LOCAL (PON) agent/launcher2: the launcher's room met the host at this address
            peer = g_met_peer;
        } else if (s.join.find_first_of(".:") != std::string::npos) {
            peer = s.join;
            if (peer.find(':') == std::string::npos) peer += ":" + std::to_string(port);
        } else {
            uint32_t ip = 0;
            if (!RoomCodeDecode(s.join, ip)) { LOGR("coop: Join: no valid room code or address typed: playing single player"); return; }
            peer = std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 255) + "." + std::to_string((ip >> 8) & 255) + "." +
                   std::to_string(ip & 255) + ":" + std::to_string(port);
        }
        _putenv_s("PON_NET_PORT", std::to_string(g_met_port ? g_met_port : port + 1).c_str());  // the port the launcher's room used (the router knows it)
    } else {
        // host: the guest is learned from its first packet, unless the launcher's room met it on this PC (tests: loopback)
        peer = g_met_peer.empty() ? std::string("0.0.0.0:0") : g_met_peer;
        _putenv_s("PON_NET_PORT", std::to_string(port).c_str());
    }
    _putenv_s("PON_NET", role == kJoin ? "join" : "host");
    _putenv_s("PON_NET_PEER", peer.c_str());
    if (!std::getenv("PON_NET_P2")) _putenv_s("PON_NET_P2", "1");  // the joining player plays player 2 (Trinity), not Neo
    if (s.input_delay) _putenv_s("PON_NET_DELAY", std::to_string(s.input_delay).c_str());
    g_armed = true;
    g_online_side = role == kJoin ? 1 : 0;  // LOCAL (PON)
    g_their_device = app::launcher::mp::RoomTheirDevice();
    LOGR("coop: the other player plays with: %s", DeviceName(g_their_device));
    if (role == kHost) g_armed_code = app::launcher::mp::RoomCode();  // the code the launcher showed (H menu)
    g_session_code = app::launcher::mp::RoomCode();  // LOCAL (PON) overlay: a lobby room's, or the host's direct code
    if (g_session_code.empty() && role == kJoin) {   // a direct join: the code typed (never an address)
        const std::string& t = app::launcher::mp::RoomTarget();
        if (t.find_first_of(".:") == std::string::npos) g_session_code = t;
    }
    LOGR("coop: online %s armed (direct connection, UDP %u, player 2 on port 2)", role == kJoin ? "join" : "host", unsigned(port));
}

void LogSettings() {
    const Settings& s = g_settings;
    // no names or addresses in logs (players attach them to issues): a lobby code is shown, an address only as "address"
    const bool code = s.join.size() >= 6 && s.join.size() <= 8 && s.join.find_first_of(".:") == std::string::npos;
    const std::string join = s.join.empty() ? std::string("none") : code ? s.join : std::string("address");
    const std::string delay = s.input_delay ? std::to_string(s.input_delay) + " ticks" : std::string("auto");
    LOGR("coop: mode=%s role=%s join=%s name=%s input_delay=%s p2_pad=%s split=%s public=%s | built: local=%s online=%s quickmatch=%s | runs: %s",
         ModeName(s.mode), RoleName(s.role), join.c_str(), s.name.empty() ? "default" : "set", delay.c_str(), P2PadName(s.p2_pad),
         SplitName(s.split), s.public_lobby ? "yes" : "no", LocalReady() ? "yes" : "no", OnlineReady() ? "yes" : "no",
         QuickMatchReady() ? "yes" : "no", ModeName(EffectiveMode()));
    if (s.mode != kOff && EffectiveMode() == kOff)
        LOGR("coop: %s co-op is not in this build yet: playing single player", ModeName(s.mode));
}

}  // namespace app::coop

namespace app::launcher::mp {

namespace {

using app::launcher::Row;
namespace coop = app::coop;

bool g_play = false;

bool InGame() { return std::wcsstr(GetCommandLineW(), L"--in-game-launcher") != nullptr; }

// ---------------------------------------------------------------- the text entry

enum Kind { kName, kJoin, kSearch };  // LOCAL (PON): kSearch = the lobby browser's search box
struct Edit {
    bool open = false;
    Kind kind = kName;
    std::string text;
    int row = 1, col = 0;  // the on-screen key with the focus
    bool upper = true;
    int opened = 0;        // ImGui frame it opened on (its own Accept or Space is not typed)
    bool paste_err = false;
    bool dropped = false;  // a character the fonts can't draw was typed or pasted (S14)
    bool join_after = false;  // LOCAL (PON) agent/netroom: opened by Join: Done connects
    void (*done)(const std::string&) = nullptr;  // LOCAL (PON) agent/launcher2: the Online screen's code box
} g_edit;

const char* const kKeyRows[4] = {"1234567890", "QWERTYUIOP", "ASDFGHJKL-", "ZXCVBNM._:"};
const char* const kSpecial[6] = {"Shift", "Space", "Delete", "Paste", "Cancel", "Done"};

bool Allowed(Kind k, unsigned int ch) {
    if (ch < 32 || ch == 127) return false;
    if (k != kJoin) {
        if (!coop::NameCharOk(ch)) g_edit.dropped = true;
        return coop::NameCharOk(ch);
    }
    return ch < 128 && (std::isalnum(int(ch)) || std::strchr(".:-_[]", int(ch)) != nullptr);
}
size_t MaxOf(Kind k) { return k != kJoin ? coop::kMaxName : coop::kMaxJoin; }
void AppendUtf8(std::string& s, unsigned int ch) {
    if (ch < 0x80) s += char(ch);
    else if (ch < 0x800) s += char(0xC0 | (ch >> 6)), s += char(0x80 | (ch & 63));
    else s += char(0xE0 | (ch >> 12)), s += char(0x80 | ((ch >> 6) & 63)), s += char(0x80 | (ch & 63));
}
void Type(unsigned int ch) {
    if (!Allowed(g_edit.kind, ch) || coop::Utf8Count(g_edit.text) >= MaxOf(g_edit.kind)) return;
    AppendUtf8(g_edit.text, ch);
}
void Backspace() {
    std::string& s = g_edit.text;
    while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80) s.pop_back();
    if (!s.empty()) s.pop_back();
}
void Paste() {
    g_edit.paste_err = true;
    if (!OpenClipboard(nullptr)) return;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (const wchar_t* w = static_cast<const wchar_t*>(GlobalLock(h))) {
            for (const wchar_t* p = w; *p && *p != L'\r' && *p != L'\n'; p++) Type(unsigned(*p));
            g_edit.paste_err = false;
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
}
void Open(Kind k) {
    g_edit = Edit{};
    g_edit.open = true;
    g_edit.kind = k;
    g_edit.text = k == kName ? coop::Get().name : coop::Get().join;
    g_edit.upper = k == kJoin || g_edit.text.empty();
    g_edit.opened = ImGui::GetFrameCount();
}
bool Commit() {
    if (g_edit.kind == kSearch) {
        g_edit.open = false;
        if (g_edit.done) g_edit.done(coop::CleanName(g_edit.text));
        return false;
    }
    std::string& target = g_edit.kind == kName ? coop::Get().name : coop::Get().join;
    const std::string v = g_edit.kind == kName ? coop::CleanName(g_edit.text) : coop::CleanJoin(g_edit.text);
    g_edit.open = false;
    if (g_edit.done) g_edit.done(v);
    if (g_edit.kind == kJoin && g_edit.join_after) RoomJoin(v);  // LOCAL (PON) agent/netroom: Join's code entry: Done connects
    if (v == target) return false;
    target = v;
    return true;
}
// a special key or a letter key at (row, col)
bool PressKey(int row, int col) {
    if (row < 4) {
        char ch = kKeyRows[row][col];
        if (!g_edit.upper) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        Type(unsigned(ch));
        if (g_edit.kind == kName && g_edit.upper && std::isalpha(static_cast<unsigned char>(ch)) && coop::Utf8Count(g_edit.text) == 1) g_edit.upper = false;
        return false;
    }
    switch (col) {
        case 0: g_edit.upper = !g_edit.upper; return false;
        case 1: Type(' '); return false;
        case 2: Backspace(); return false;
        case 3: Paste(); return false;
        case 4: g_edit.open = false; return false;
        default: return Commit();
    }
}
}  // namespace

bool EditOpen() { return g_edit.open; }
void OpenJoinEntry() {  // LOCAL (PON) agent/netroom: Join (and Try again on a join error): the code entry, Done connects
    Open(kJoin);
    g_edit.join_after = true;
}
void OpenNameEntry() { Open(kName); }  // LOCAL (PON) agent/launcher2
void OpenCodeEntry(void (*done)(const std::string&)) {
    Open(kJoin);
    g_edit.done = done;
}
void OpenSearchEntry(const std::string& now, void (*done)(const std::string&)) {
    Open(kSearch);
    g_edit.text = now;
    g_edit.done = done;
}
static int g_device = 1;
void SetDevice(int device) { g_device = device; }
const char* KeyName(uint32_t bit) {  // by position: 0 keyboard, 1 Xbox, 2 PlayStation, 3 Switch
    static const char* const names[4][4] = {{"Enter", "Esc", "C", "Enter"}, {"A", "B", "X", "Start"}, {"Cross", "Circle", "Square", "Options"}, {"B", "A", "Y", "+"}};
    const char* const* n = names[g_device >= 0 && g_device < 4 ? g_device : 1];
    return bit == kAccept ? n[0] : bit == kBack ? n[1] : bit == kMusic ? n[2] : n[3];
}
bool TakePlay() {
    if (const int role = RoomTakeResult(); role >= 0) {  // LOCAL (PON) agent/netroom: the room met the other game: start online
        coop::Get().mode = coop::kOnline;
        coop::Get().role = uint32_t(role);
        g_play = true;
    }
    const bool p = g_play;
    g_play = false;
    return p;
}

bool EditFrame(uint32_t press, ImDrawList* dl, float s, float iw, float ih, ImFont* (*font)(int, int)) {
    if (!g_edit.open) return false;
    bool changed = false;
    // the keyboard: the window's typed characters (Backspace, Enter, Esc and Ctrl+V arrive as control characters)
    ImGuiIO& io = ImGui::GetIO();
    if (ImGui::GetFrameCount() > g_edit.opened + 1) {
        for (int i = 0; i < io.InputQueueCharacters.Size && g_edit.open; i++) {
            const unsigned int ch = io.InputQueueCharacters[i];
            if (ch == 8) Backspace();
            else if (ch == 13) changed |= Commit();
            else if (ch == 27) g_edit.open = false;
            else if (ch == 22) Paste();
            else Type(ch);
        }
    }
    // the pad (or a test script): move over the on-screen keys, A types, B deletes, START is Done
    int& r = g_edit.row;
    int& c = g_edit.col;
    if (g_edit.open) {
        if (press & kUp) {
            if (r == 4) c = std::min(9, (c * 10 + 5) / 6);
            r = (r + 4) % 5;
            if (r == 4) c = std::min(5, c * 6 / 10);
        }
        if (press & kDown) {
            if (r == 4) c = std::min(9, (c * 10 + 5) / 6);
            r = (r + 1) % 5;
            if (r == 4) c = std::min(5, c * 6 / 10);
        }
        const int cols = r == 4 ? 6 : 10;
        if (press & kLeft) c = (c + cols - 1) % cols;
        if (press & kRight) c = (c + 1) % cols;
        if (press & kAccept) changed |= PressKey(r, c);
        else if (press & kBack) Backspace();
        else if (press & kStart) changed |= Commit();
    }

    // ---- drawing (design pixels, 1080 tall, scaled by s)
    auto P = [s](float x, float y) { return ImVec2(std::round(x * s), std::round(y * s)); };
    auto text = [&](int fam, int size, float x, float y, ImU32 col, const char* t) {
        dl->AddText(font(fam, size), std::round(size * s), P(x, y), col, t);
    };
    auto width = [&](int fam, int size, const char* t) {
        return font(fam, size)->CalcTextSizeA(std::round(size * s), FLT_MAX, 0, t).x / s;
    };
    // LOCAL (PON) agent/lobby: the Shinobi look (neutral panels, white)
    const ImU32 dim = IM_COL32(0, 0, 0, 215), glass = IM_COL32(14, 15, 15, 252), edge = IM_COL32(90, 92, 92, 255),
                hot = IM_COL32(255, 255, 255, 255), white = IM_COL32(255, 255, 255, 255), soft = IM_COL32(214, 216, 216, 255),
                body = IM_COL32(160, 165, 163, 255), keybg = IM_COL32(38, 39, 39, 240), keyhot = IM_COL32(110, 112, 112, 255),
                amber = IM_COL32(255, 194, 77, 255);
    dl->AddRectFilled(P(0, 0), P(iw, ih), dim);
    const float kw = 64, kh = 52, gap = 8, grid_w = 10 * kw + 9 * gap;
    const float pw = 820, ph = 600, px = std::round((iw - pw) / 2), py = std::round((ih - ph) / 2);
    dl->AddRectFilled(P(px, py), P(px + pw, py + ph), glass, 2 * s);
    dl->AddRect(P(px, py), P(px + pw, py + ph), edge, 2 * s, 0, std::max(1.0f, 1.5f * s));
    const bool name = g_edit.kind == kName;
    text(2, 28, px + 40, py + 30, white, name ? "Your name in the Matrix" : g_edit.kind == kSearch ? "Search the open rooms" : "Type the host's code");
    text(0, 17, px + 40, py + 72, body,
         name ? "Shown to the other player online, and the name of your room. Up to 24 letters."
              : g_edit.kind == kSearch ? "Part of a host's name, a room code or a country." : "The 6-letter room code from their screen (or a 7-letter direct code on the same network).");
    // the text box
    const float bx = px + 40, by = py + 112, bw = pw - 80, bh = 58;
    dl->AddRectFilled(P(bx, by), P(bx + bw, by + bh), IM_COL32(12, 12, 12, 255), 2 * s);
    dl->AddRect(P(bx, by), P(bx + bw, by + bh), hot, 2 * s, 0, std::max(1.0f, 1.5f * s));
    const std::string shown = g_edit.text.empty() ? std::string() : g_edit.text;
    const float tx = bx + 18, ty = by + 15;
    if (shown.empty()) text(1, 22, tx, ty, IM_COL32(115, 118, 118, 255), name ? "Type your name" : g_edit.kind == kSearch ? "Morpheus" : "K7QX2F");
    else text(1, 22, tx, ty, white, shown.c_str());
    if (std::fmod(ImGui::GetTime(), 1.0) < 0.6) {
        const float cx = tx + (shown.empty() ? 0 : width(1, 22, shown.c_str())) + 2;
        dl->AddRectFilled(P(cx, ty + 1), P(cx + 2, ty + 27), hot);
    }
    {
        char count[32];
        std::snprintf(count, sizeof(count), "%zu / %zu", coop::Utf8Count(g_edit.text), MaxOf(g_edit.kind));
        text(4, 16, bx + bw - 16 - width(4, 16, count), by + bh + 8, body, count);
    }
    if (g_edit.paste_err) text(0, 17, bx, by + bh + 6, amber, "Nothing to paste: copy the code first.");
    else if (g_edit.dropped) text(0, 17, bx, by + bh + 6, amber, "Some letters were left out: names use Latin letters (no emoji).");
    // the on-screen keys
    const float gx = px + (pw - grid_w) / 2, gy = py + 216;
    const bool mouse = ImGui::IsMouseClicked(0);
    for (int row = 0; row < 5; row++) {
        const int cols = row == 4 ? 6 : 10;
        const float w = row == 4 ? (grid_w - 5 * gap) / 6 : kw;
        for (int col = 0; col < cols; col++) {
            const float x = gx + col * (w + gap), y = gy + row * (kh + gap);
            const bool focus = row == r && col == c;
            dl->AddRectFilled(P(x, y), P(x + w, y + kh), focus ? keyhot : keybg, 2 * s);
            dl->AddRect(P(x, y), P(x + w, y + kh), focus ? hot : edge, 2 * s, 0, std::max(1.0f, (focus ? 2.0f : 1.0f) * s));
            char one[2] = {row < 4 ? kKeyRows[row][col] : char(0), 0};
            if (row < 4 && !g_edit.upper) one[0] = char(std::tolower(static_cast<unsigned char>(one[0])));
            const char* label = row < 4 ? one : (row == 4 && col == 5 && g_edit.join_after) ? "Join" : kSpecial[col];
            const bool lit = row == 4 && col == 0 && g_edit.upper;
            const int size = row < 4 ? 22 : 18;
            text(1, size, x + (w - width(1, size, label)) / 2, y + (kh - size * 1.2f) / 2, focus ? white : lit ? hot : soft, label);
            if (mouse && ImGui::IsMouseHoveringRect(P(x, y), P(x + w, y + kh), false) && g_edit.open) {
                r = row, c = col;
                changed |= PressKey(row, col);
            }
        }
    }
    {
        const std::string done = g_edit.join_after ? "joins" : "is done";
        const std::string keys = g_device == 0 ? "Type, then Enter " + done + ". Esc cancels, Ctrl+V pastes."
                                               : std::string(KeyName(kAccept)) + " types   " + KeyName(kBack) + " deletes   " + KeyName(kStart) + " " + done + "   \xC2\xB7   or use the keyboard";
        text(0, 17, gx, py + ph - 46, body, keys.c_str());
    }
    return changed;
}

namespace {

// ---------------------------------------------------------------- the page's rows

const char* kPage = "Multiplayer";

Row WithHead(Row r, const char* head) {
    r.head = head;
    return r;
}
Row WithGloss(Row r, const char* gloss) {
    r.gloss = gloss;
    return r;
}
Row Visible(Row r, std::function<bool()> v) {
    r.visible = std::move(v);
    return r;
}
// a button that opens the text entry; its caption is the text (or "Not set")
Row EditRow(const char* label, Kind k, const char* empty, const char* help) {
    Row r = app::launcher::Action(label, "", [k] { Open(k); }, help);
    r.show = [k, empty] {
        const std::string& v = k == kName ? coop::Get().name : coop::Get().join;
        return v.empty() ? std::string(empty) : v;
    };
    return r;
}
// G-N4 S3: this PC's own game file (the launcher's check, read once); PON_COOP_TEST_NO_GAME=1 acts as if missing
bool HaveGame() {
    static const bool have = [] {
        if (const char* e = std::getenv("PON_COOP_TEST_NO_GAME"); e && *e == '1') return false;
        return app::ProbeGame().state == 1;
    }();
    return have;
}
bool g_need_game = false;  // the lobby browser was asked for without a game file

struct Register {
    Register() {
        using namespace app::launcher;
        coop::Settings* s = &coop::Get();
        auto any_ready = [] { return coop::LocalReady() || coop::OnlineReady(); };
        auto online_ready = [] { return coop::OnlineReady(); };

        // ---- co-op on or off
        {
            static const char* const names[] = {"Off", "Local co-op", "Online co-op"};
            auto ok = [](uint32_t m) { return m == coop::kOff || (m == coop::kLocal && coop::LocalReady()) || (m == coop::kOnline && coop::OnlineReady()); };
            Row r = Info("Co-op", [] { return std::string(); },
                         "Off: Neo walks alone. Local co-op: Neo and Trinity in split screen on this PC. Online co-op: each player on their own PC with their own copy of the game.");
            r.info = false;
            r.gloss = "local split screen or online";
            r.head = "Two minds, one Matrix";
            r.show = [s] { return std::string(names[std::min(s->mode, 2u)]); };
            r.step = [s, ok](int dir) {
                for (int m = int(s->mode) + (dir > 0 ? 1 : -1); m >= 0 && m <= 2; m += dir > 0 ? 1 : -1)
                    if (ok(uint32_t(m))) {
                        s->mode = uint32_t(m);
                        return;
                    }
            };
            r.list = [ok] {
                std::vector<std::string> out;
                for (uint32_t m = 0; m < 3; m++) out.push_back(std::string(names[m]) + (ok(m) ? "" : " \xC2\xB7 not available"));
                return out;
            };
            r.list_cur = [s] { return int(std::min(s->mode, 2u)); };
            r.list_set = [s, ok](int i) {
                if (i >= 0 && i <= 2 && ok(uint32_t(i))) s->mode = uint32_t(i);
            };
            r.visible = any_ready;
            AddRow(kPage, r);
        }

        // ---- local co-op
        {  // LOCAL (PON): this PC's player: online, and player 1 in split screen
            Row r = Choice("You play with", &s->p1_pad, {"Automatic", "Controller 1", "Controller 2", "Controller 3", "Controller 4", "Keyboard and mouse"},
                           "What you play co-op with on this PC: online, and as player 1 in split screen. Automatic: the controller or keyboard you use.");
            r.gloss = "online, and player 1 in split screen";
            r.head = "Controllers and split screen";
            AddRow(kPage, r);
        }
        {
            Row r = Choice("Player 2 controller", &s->p2_pad, {"Automatic", "Controller 1", "Controller 2", "Controller 3", "Controller 4", "Keyboard and mouse"},
                           "What Trinity is played with in local co-op. Automatic: the second controller, or the keyboard and mouse when only player 1 has a controller. "
                           "Keyboard and mouse: the same keys as in a one-player game, player 1 on a controller.");
            r.gloss = "Trinity";
            r.head = "";
            r.show = [s] {
                static const char* const names[] = {"Automatic", "Controller 1", "Controller 2", "Controller 3", "Controller 4", "Keyboard and mouse"};
                const uint32_t p = std::min(s->p2_pad, 5u);
                std::string v = names[p];
                if (p >= coop::kP2Pad1 && p <= coop::kP2Pad4) v += input::Poll(int(p) - 1).connected ? " \xC2\xB7 connected" : " \xC2\xB7 not found";
                return v;
            };
            AddRow(kPage, r);
        }
        AddRow(kPage, WithGloss(Choice("Split screen", &s->split, {"Side by side", "Top and bottom"},
                                       "How the screen is shared in local co-op: left and right halves, or top and bottom."),
                                "the two halves"));
        AddRow(kPage, WithGloss(Choice("Respawn", &s->respawn, {"After 30 seconds", "After 10 seconds", "Off"},  // LOCAL (PON) agent/split60
                                       "Local co-op: when one player goes down, they come back beside the other with full health after this time. "
                                       "If both are down at once the mission fails. Online co-op always uses 30 seconds."),
                                "when one player goes down"));

        // ---- online co-op
        {  // LOCAL (PON) agent/netroom: the launcher over a game in an online session (F1): what the H menu shows too
            Row r = WithGloss(Info("Online session", [] { return std::string("In progress"); },
                                   "You are playing online co-op. Gameplay settings (button layout, turn speed, responsive movement, keep "
                                   "checkpoint) stay as both games started: they must match on both PCs. Pictures and sound are yours to change."),
                              "gameplay settings locked");
            r.visible = [] { return InGame() && coop::OnlineSessionShownOverGame(); };
            r.head = "Online co-op (pre-alpha) \xC2\xB7 in progress";
            AddRow(kPage, r);
        }
        {
            Row r = WithGloss(EditRow("Your name", kName, "Not set", "Your name in the Matrix: the other player sees it, and it names your room. A controller gets on-screen keys."),
                              "the other player sees it");
            r.head = "Online co-op \xC2\xB7 pre-alpha";
            AddRow(kPage, r);
        }
        // LOCAL (PON): one way in: the lobby browser (host, join, quick match and the direct code are all there)
        AddRow(kPage, WithGloss(Visible(Action("Lobby browser", "Open", [] {
                                                   if (!HaveGame()) g_need_game = true;
                                                   else app::launcher::online_ui::OpenOnline();
                                               },
                                               "Every open room in one list: join one as Trinity, host your own as Neo, use a friend's code, or let Quick match find someone."),
                                        [online_ready] { return online_ready() && !InGame(); }),
                                "host, join or quick match"));
        AddRow(kPage, WithGloss(Toggle("List my room publicly", &s->public_lobby,
                                       "On: anyone can find your room in the lobby browser and join it. Off: only someone with the code can join."),
                                "off: code only"));
        AddRow(kPage, WithGloss(Toggle("Connection statistics", &s->stats,  // LOCAL (PON) overlay
                                       "A small panel bottom left during online co-op: room, ping, packet loss, input delay and the sync check. "
                                       "Off: it only appears when something needs you (waiting, paused, player left, out of sync). Shift+F4 switches it in game."),
                                "online: the panel bottom left"));
        AddRow(kPage, WithGloss(Steps("Input delay", &s->input_delay, Range(0, coop::kMaxInputDelay, 1),
                                      [](uint32_t v) {
                                          if (!v) return std::string("Automatic");
                                          return std::to_string(v) + (v == 1 ? " tick \xC2\xB7 " : " ticks \xC2\xB7 ") + std::to_string((v * 1000 + 15) / 30) + " ms";
                                      },
                                      "How far ahead both games plan your buttons. Automatic follows your ping. Lower feels quicker, higher hides a slow connection."),
                                "automatic follows your ping"));
        {
            Row r = WithGloss(Info("Connection", [] { return coop::Status(); }, "The line to the other player: connected or not, and the ping."),
                              "the other player and the ping");
            r.warn = [] {  // G-N4 S15
                const int p = coop::Ping();
                return p > coop::kPingWarnMs ? "Ping " + std::to_string(p) + " ms is high: the input delay goes up and play may feel slow."
                                             : std::string();
            };
            AddRow(kPage, r);
        }

        // ---- good to know
        {
            Row r = WithHead(WithGloss(Info("Both players need their own copy", [] { return std::string(HaveGame() ? "You have yours" : "Missing"); },
                                            "Online co-op runs the game on both PCs, so each player needs their own Path of Neo disc image and "
                                            "this port, the same version."),
                                       "of the game, the same version"),
                             "Good to know");
            r.warn = [] {  // G-N4 S3
                return HaveGame() ? std::string()
                                  : std::string(g_need_game ? "You need your own copy of the game to play online: " : "No game file yet: ") +
                                        "choose it with Help > Change game disc.";
            };
            AddRow(kPage, r);
        }
        AddRow(kPage, WithGloss(Info("Nothing is streamed", [] { return std::string("Native"); },
                                     "Each PC runs its own game at its own resolution and frame rate. Only the buttons travel between you, "
                                     "so there is no video lag or blur."),
                                "each PC runs its own game"));

        AddResetter([s] {
            const std::string name = s->name;  // a reset keeps who you are
            *s = coop::Settings{};
            s->name = name;
        });
    }
} g_register;

}  // namespace

}  // namespace app::launcher::mp

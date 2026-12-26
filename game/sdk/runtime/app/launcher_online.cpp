// LOCAL (PON) agent/launcher2: see launcher_online.h. The layout, the wording and the behaviour follow the Shinobi
// launcher's Online Co-op and Local Co-op screens (launcher_assets\launcher.html, classes o3* and coopboard).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include <imgui.h>

#include "app/coop_settings.h"
#include "app/launcher_lobby.h"
#include "app/launcher_mp.h"
#include "app/launcher_online.h"
#include "core/input.h"  // LOCAL (PON): the controller choice

namespace app::launcher::online_ui {
namespace {

namespace coop = app::coop;
namespace mp = app::launcher::mp;
namespace net = app::launcher::online;

enum class Screen { Closed, Browser, Online, Local };  // Browser: the open rooms; Online: host, join or my room
Screen g_screen = Screen::Closed;
std::string g_focus, g_test, g_code, g_shot, g_shot_sig, g_search;
bool g_play_local = false;
double g_refresh_at = 0, g_copied_at = -10, g_opened_at = 0;
int g_scroll = 0, g_shot_n = 0, g_sort = 0, g_test_tries = 0;
bool g_open_only = false, g_was_in_room = false, g_was_busy = false;
double g_list_at = -1, g_connect_t0 = 0;
std::vector<std::string> g_shown;  // the browser's rows, top to bottom (room codes)

struct Widget {
    std::string id;
    float x, y, w, h;
    bool enabled;
    std::function<void()> run;
};

ImU32 Grey(int v, int a = 255) { return IM_COL32(v, v, v, a); }
const ImU32 kPanel = IM_COL32(14, 15, 15, 252), kColumn = IM_COL32(20, 21, 21, 255), kLine = IM_COL32(58, 60, 60, 255),
            kTextC = IM_COL32(238, 240, 239, 255), kSub = IM_COL32(160, 165, 163, 255), kWhite = IM_COL32(255, 255, 255, 255),
            kInkC = IM_COL32(12, 13, 13, 255), kGood = IM_COL32(95, 230, 150, 255), kWait = IM_COL32(255, 196, 80, 255),
            kBad = IM_COL32(255, 105, 100, 255), kBlue = IM_COL32(120, 200, 255, 255);

struct Ctx {
    ImDrawList* dl;
    float s;
    ImFont* (*font)(int, int);
    std::vector<Widget> widgets;
    ImVec2 P(float x, float y) const { return {std::round(x * s), std::round(y * s)}; }
    float Width(int fam, int size, const std::string& t) const {
        return font(fam, size)->CalcTextSizeA(std::round(size * s), FLT_MAX, 0, t.c_str()).x / s;
    }
    float Height(int fam, int size, const std::string& t, float wrap) const {
        return font(fam, size)->CalcTextSizeA(std::round(size * s), FLT_MAX, wrap * s, t.c_str()).y / s;
    }
    void Text(int fam, int size, float x, float y, ImU32 col, const std::string& t, float wrap = 0) const {
        dl->AddText(font(fam, size), std::round(size * s), P(x, y), col, t.c_str(), nullptr, wrap > 0 ? wrap * s : 0.0f);
    }
    void Centre(int fam, int size, float cx, float y, ImU32 col, const std::string& t) const { Text(fam, size, cx - Width(fam, size, t) / 2, y, col, t); }
    void Fill(float x, float y, float w, float h, ImU32 col, float r = 4) const { dl->AddRectFilled(P(x, y), P(x + w, y + h), col, r * s); }
    void Edge(float x, float y, float w, float h, ImU32 col, float r = 4, float t = 1) const {
        dl->AddRect(P(x, y), P(x + w, y + h), col, r * s, 0, std::max(1.0f, t * s));
    }
    bool Focused(const std::string& id) const { return g_focus == id; }
    void Add(const std::string& id, float x, float y, float w, float h, bool enabled, std::function<void()> run) {
        widgets.push_back({id, x, y, w, h, enabled, std::move(run)});
    }
    // Shinobi's button: dark face, a white bar down each end; primary = the big white one
    void Button(const std::string& id, float x, float y, float w, float h, const std::string& label, std::function<void()> run, bool enabled = true,
                bool primary = false, int size = 20) {
        const bool f = Focused(id);
        if (primary) {
            Fill(x, y, w, h, enabled ? (f ? kWhite : Grey(228)) : Grey(70), 4);
        } else {
            dl->AddRectFilledMultiColor(P(x, y), P(x + w, y + h), Grey(f ? 62 : 36), Grey(f ? 62 : 36), Grey(f ? 40 : 18), Grey(f ? 40 : 18));
            Edge(x, y, w, h, Grey(64), 3);
            const ImU32 bar = enabled ? kWhite : Grey(110);
            Fill(x, y + 2, 4, h - 4, bar, 2);
            Fill(x + w - 4, y + 2, 4, h - 4, bar, 2);
        }
        if (f) Edge(x - 3, y - 3, w + 6, h + 6, kWhite, 6, 2);
        const ImU32 col = primary ? (enabled ? kInkC : Grey(170)) : (enabled ? kWhite : Grey(130));
        Centre(5, size, x + w / 2, y + h / 2 - size * 0.62f, col, label);
        Add(id, x, y, w, h, enabled, std::move(run));
    }
    void Input(const std::string& id, float x, float y, float w, float h, const std::string& value, const std::string& placeholder,
               std::function<void()> run, int size = 20) {
        const bool f = Focused(id);
        Fill(x, y, w, h, Grey(12), 3);
        Edge(x, y, w, h, f ? kWhite : Grey(78), 3, f ? 2.0f : 1.0f);
        Text(value.empty() ? 0 : 1, size, x + 16, y + h / 2 - size * 0.62f, value.empty() ? Grey(110) : kWhite, value.empty() ? placeholder : value);
        Add(id, x, y, w, h, true, std::move(run));
    }
};

void Copy(const std::string& text) {
    if (std::getenv("ETM_LAUNCHER_SCRIPT")) return;  // tests never touch the clipboard
    if (!OpenClipboard(nullptr)) return;
    EmptyClipboard();
    if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, text.size() + 1)) {
        std::memcpy(GlobalLock(h), text.c_str(), text.size() + 1);
        GlobalUnlock(h);
        SetClipboardData(CF_TEXT, h);
    }
    CloseClipboard();
}

void ShowBrowser() {
    g_screen = Screen::Browser;
    g_focus = "refresh";
    g_refresh_at = 0;
}
void ShowRoom(const char* focus) {
    g_screen = Screen::Online;
    g_focus = focus;
}

void JoinTyped() {
    if (g_code.empty()) {
        mp::OpenCodeEntry([](const std::string& v) { g_code = v; });
        return;
    }
    if (g_code.size() == 6 && g_code.find_first_of(".:") == std::string::npos) net::Join(g_code);
    else mp::RoomJoin(g_code);  // a 7 letter direct code or an address: no lobby
}

// back: from host / join to the browser, else out (a room stays open: the main screen's button says so)
void GoBack() {
    if (g_screen == Screen::Online && !net::Get().in_room) ShowBrowser();
    else g_screen = Screen::Closed;
}

void Header(Ctx& c, float x, float y, float w, const char* title) {
    c.Text(5, 24, x + 24, y + 18, kWhite, title);
    c.Fill(x, y + 62, w, 1, kLine, 0);
    const std::string id = "close";
    if (c.Focused(id)) c.Edge(x + w - 62, y + 10, 44, 44, kWhite, 4, 2);
    const ImVec2 a = c.P(x + w - 48, y + 24), b = c.P(x + w - 32, y + 40), d = c.P(x + w - 32, y + 24), e = c.P(x + w - 48, y + 40);
    c.dl->AddLine(a, b, kWhite, std::max(1.5f, 2.0f * c.s));
    c.dl->AddLine(d, e, kWhite, std::max(1.5f, 2.0f * c.s));
    c.Add(id, x + w - 62, y + 10, 44, 44, true, [] { GoBack(); });
}

// ---------------------------------------------------------------- what a player plays with

bool PadThere(uint32_t choice) {
    if (choice < coop::kP2Pad1 || choice > coop::kP2Pad4) return true;
    const input::PadKind k = input::Kind(int(choice - coop::kP2Pad1));
    return k.real || k.fake;
}
void StepPad(uint32_t* value, uint32_t taken, int dir) {  // automatic, the controllers that are plugged in, the keyboard
    uint32_t v = *value;
    for (int i = 0; i < 6; i++) {
        v = (v + (dir > 0 ? 1 : 5)) % 6;
        if (PadThere(v) && (v == coop::kP2Auto || v != taken)) break;
    }
    *value = v;
}
// < DualSense >: the controller lights up while one of its buttons is held, to tell two of the same apart
void PadPicker(Ctx& c, const std::string& id, float x, float y, float w, uint32_t* value, uint32_t taken, const char* about_auto) {
    const uint32_t v = std::min<uint32_t>(*value, 5);
    std::string name = "Automatic", sub = about_auto;
    bool used = false;
    if (v == coop::kP2Keyboard) name = "Keyboard and mouse", sub = "The keys on the Controls page";
    else if (v != coop::kP2Auto) {
        const int port = int(v - coop::kP2Pad1);
        const bool there = PadThere(v);
        name = there ? coop::DeviceName(uint32_t(std::max(1, input::Family(port)))) : "Controller " + std::to_string(port + 1);
        sub = there ? "Controller " + std::to_string(port + 1) + ": hold a button to light it up" : "Not connected: Automatic is used";
        if (there) {
            const input::Pad p = input::Poll(port);
            used = p.buttons != 0;
            for (const uint8_t a : p.analog) used |= a > 60;
        }
    }
    c.Fill(x, y, w, 76, Grey(24), 4);
    c.Edge(x, y, w, 76, used ? kGood : Grey(80), 4, used ? 2.0f : 1.0f);
    c.Button(id + "prev", x + 10, y + 12, 52, 52, "<", [value, taken] { StepPad(value, taken, -1); }, true, false, 22);
    c.Button(id + "next", x + w - 62, y + 12, 52, 52, ">", [value, taken] { StepPad(value, taken, 1); }, true, false, 22);
    c.Centre(2, 20, x + w / 2, y + 14, used ? kGood : kWhite, name);
    c.Centre(0, 14, x + w / 2, y + 46, PadThere(v) ? kSub : kWait, sub);
}
const char* const kAutoMine = "Whichever controller or keyboard you use";

// ---------------------------------------------------------------- the host side / my room

std::string Plays(bool mine) {  // " · DualSense"
    const uint32_t d = mine ? coop::MyDevice() : mp::RoomTheirDevice();
    return d ? std::string(" \xC2\xB7 ") + coop::DeviceName(d) : std::string();
}
void HostColumn(Ctx& c, float x, float y, float w, float h) {
    const net::State& st = net::Get();
    const bool lobby = net::Configured();
    if (!st.in_room) {
        c.Text(5, 30, x, y, kWhite, "HOST A GAME");
        c.Text(0, 17, x, y + 42, kSub, "You are Neo. Your settings and your save are the ones used.");
        c.Text(0, 17, x, y + 90, kTextC, "Your name in the Matrix (also the name of your room)");
        c.Input("name", x, y + 116, w, 56, coop::Get().name, "Choose a name", [] { mp::OpenNameEntry(); });
        const bool pub = coop::Get().public_lobby;
        const float cy = y + 204;
        if (c.Focused("public")) c.Edge(x - 8, cy - 8, w + 16, 60, kWhite, 5, 2);
        c.Edge(x, cy + 8, 28, 28, lobby ? Grey(200) : Grey(90), 2, 2);
        if (pub && lobby) c.Fill(x + 6, cy + 14, 16, 16, kWhite, 1);
        c.Text(2, 19, x + 46, cy, lobby ? kWhite : Grey(130), "List my room publicly");
        c.Text(0, 15, x + 46, cy + 26, kSub, "On: anyone can find you in the lobby browser. Off: only people with the code.");
        c.Add("public", x, cy - 4, w, 52, lobby, [] { coop::Get().public_lobby = !coop::Get().public_lobby; });
        if (!lobby)
            c.Text(0, 16, x, y + 290, kWait,
                   "The lobby is switched off in settings.toml, so there is no room list or quick match. A direct code "
                   "still works on the same network (or with UDP 47100 forwarded).", w);
        c.Text(0, 17, x, y + 376, kTextC, "You play with");
        PadPicker(c, "mypad", x, y + 402, w, &coop::Get().p1_pad, 99, kAutoMine);
        c.Button("direct", x, y + h - 144, w, 52, "DIRECT LINE (NO LOBBY, SAME NETWORK)", [] { mp::RoomHost(); }, true, false, 17);
        c.Button("create", x, y + h - 72, w, 72, st.creating ? "OPENING THE LINE..." : "OPEN A ROOM", [] { net::Create(false); }, lobby && !st.creating,
                 true, 28);
        return;
    }
    const bool host = st.is_host;
    const std::string host_name = st.host.present ? st.host.name : std::string("The host");
    std::string title = host ? std::string("YOUR ROOM") : host_name + "'S ROOM";
    for (char& ch : title) ch = char(std::toupper(static_cast<unsigned char>(ch)));  // (ASCII letters; others stay)
    c.Text(5, 30, x, y, kWhite, title);
    c.Text(0, 17, x, y + 42, kSub, host ? "You are Neo. Your settings and your save are the ones used." : "You are Trinity, on your own copy of the game.");
    // the code
    c.Fill(x, y + 80, w, 92, Grey(10), 4);
    c.Edge(x, y + 80, w, 92, kLine, 4);
    c.Text(0, 14, x + 20, y + 90, kSub, "Room code: give this to your player 2");
    c.Text(4, 46, x + 20, y + 112, kWhite, st.code);
    const std::string code = st.code;
    c.Button("copy", x + w - 130, y + 102, 112, 48, ImGui::GetTime() - g_copied_at < 2 ? "COPIED" : "COPY", [code] {
        Copy(code);
        g_copied_at = ImGui::GetTime();
    }, true, false, 17);
    // the status line
    const bool both = st.host.present && st.guest.present, connected = mp::RoomConnected();
    std::string msg;
    ImU32 col = kWait;
    if (st.offline) msg = "No signal from the lobby. Trying again...", col = kBad;
    else if (both && st.host.ver != st.guest.ver) msg = "Different game versions: both players need the same download.", col = kBad;
    else if (host) {
        if (st.started) msg = "Starting the game...", col = kBlue;
        else if (connected) msg = (st.guest.present ? st.guest.name : std::string("Player 2")) + " has jacked in. Press START GAME.", col = kGood;
        else if (st.guest.present) msg = st.guest.name + " picked up. Connecting your two PCs...";
        else if (st.quick) msg = "Quick match: a player was found. Waiting for them to join...";
        else msg = "The line is open. Waiting for player 2 to pick up.";
    } else {
        if (st.started) msg = "The host has started: jacking in...", col = kGood;
        else if (connected) msg = "Connected. Waiting for " + host_name + " to start the game.", col = kGood;
        else msg = "You are on the line. Connecting to " + host_name + "'s PC...";
    }
    c.Fill(x, y + 192, 10, 10, col, 5);
    c.Text(1, 17, x + 22, y + 186, col, msg, w - 22);
    // the two seats
    c.Text(5, 20, x, y + 246, kWhite, "PLAYERS");
    const int n = (st.host.present || host ? 1 : 0) + (st.guest.present || !host ? 1 : 0);
    c.Text(4, 16, x + w - 46, y + 250, kSub, std::to_string(n) + " / 2");
    for (int i = 0; i < 2; i++) {
        const float yy = y + 280 + i * 86;
        const bool mine = (i == 0) == host;
        const net::Seat& seat = i == 0 ? st.host : st.guest;
        const bool in = seat.present || mine;
        c.Fill(x, yy, w, 76, in ? Grey(30) : Grey(14), 4);
        c.Edge(x, yy, w, 76, in ? Grey(90) : kLine, 4);
        c.Fill(x + 14, yy + 16, 44, 44, in ? kWhite : Grey(45), 4);
        c.Centre(5, 24, x + 36, yy + 23, in ? kInkC : Grey(150), std::to_string(i + 1));
        std::string name = seat.present ? seat.name : mine ? (coop::Get().name.empty() ? std::string("You") : coop::Get().name) : std::string();
        if (name.empty()) name = i == 1 ? "Waiting for Trinity..." : "The host is not answering";
        else if (mine) name += " (you)";
        c.Text(2, 20, x + 74, yy + 14, in ? kWhite : Grey(140), name);
        c.Text(0, 15, x + 74, yy + 44, kSub, !in ? (i == 1 ? "Send them the room code" : "Their launcher may be closed")
                                                 : (seat.playing ? std::string("In the Matrix") : std::string("On the line")) + Plays(mine));
        const std::string tag = i == 0 ? "HOST \xC2\xB7 NEO" : "PLAYER 2 \xC2\xB7 TRINITY";
        c.Text(4, 14, x + w - 16 - c.Width(4, 14, tag), yy + 30, kSub, tag);
    }
    const std::string saves = mp::RoomSaveWarning();  // LOCAL (PON) agent/online
    if (!saves.empty()) c.Text(0, 15, x, y + 462, kWait, saves, w);
    else c.Text(0, 15, x, y + 462, kSub, "Each PC runs its own game; only the buttons travel. Nothing is streamed.", w);
    c.Text(5, 20, x, y + 510, kWhite, "YOU PLAY WITH");
    PadPicker(c, "mypad", x, y + 542, w, &coop::Get().p1_pad, 99, kAutoMine);
    if (host)
        c.Button("go", x, y + h - 72, w - 220, 72, st.started ? "JACKING IN..." : "START GAME", [] { net::Start(); }, connected && !st.started, true, 28);
    else
        c.Button("go", x, y + h - 72, w - 220, 72, st.started ? "JACKING IN..." : "WAITING FOR THE HOST", [] {}, false, true, 24);
    c.Button("leave", x + w - 200, y + h - 72, 200, 72, host ? "CLOSE ROOM" : "LEAVE", [] {
        if (net::Get().quick) net::CancelMatch();
        net::Leave();
    });
}

// ---------------------------------------------------------------- joining

void JoinColumn(Ctx& c, float x, float y, float w, float h) {
    const net::State& st = net::Get();
    const bool lobby = net::Configured();
    c.Text(5, 30, x, y, kWhite, "JOIN A GAME");
    c.Text(0, 17, x, y + 42, kSub, "You are Trinity, on your own copy of the game.");
    // quick match
    const bool looking = st.match != net::Match::Off;
    std::string title = "Quick match", text = "Pairs you with whoever is searching right now. Your PCs talk directly, so someone near you plays best.";
    if (!lobby) text = "Needs the lobby, which is switched off in settings.toml.";
    if (looking) {
        const int secs = int(st.match_secs);
        char t[16];
        std::snprintf(t, sizeof t, "%d:%02d", secs / 60, secs % 60);
        title = st.match == net::Match::Looking ? "Quick match: searching" : "Quick match: found a player";
        if (!st.match_err.empty()) text = st.match_err;
        else if (st.match == net::Match::Hosting) text = "Found " + (st.partner.empty() ? std::string("a player") : st.partner) + "! Opening the line...";
        else if (st.match == net::Match::Waiting) text = "Found " + (st.partner.empty() ? std::string("a player") : st.partner) + "! Waiting for them to pick up...";
        else if (st.match == net::Match::Joining) text = "Found " + (st.partner.empty() ? std::string("a player") : st.partner) + "! Waiting for their line...";
        else text = std::string("Searching the Matrix for another player... ") + t + (st.looking > 1 ? " \xC2\xB7 " + std::to_string(st.looking) + " searching" : std::string()) +
                    ". Leave this open: the game starts by itself.";
    }
    c.Fill(x, y + 76, w, 104, Grey(26), 4);
    c.Edge(x, y + 76, w, 104, looking ? kGood : Grey(90), 4, looking ? 2.0f : 1.0f);
    c.Text(2, 17, x + 16, y + 86, kWhite, title);
    c.Text(0, 15, x + 16, y + 112, looking && !st.match_err.empty() ? kBad : kSub, text, w - 220);
    c.Button("qm", x + w - 184, y + 102, 168, 52, looking ? "CANCEL" : "FIND A PLAYER", [looking] {
        if (looking) net::CancelMatch();
        else net::FindMatch();
    }, lobby || looking, false, 17);
    // a code
    c.Text(0, 17, x, y + 198, kTextC, "Have a code from a friend?");
    c.Input("code", x, y + 224, w - 130, 56, g_code, "ROOM CODE (6 LETTERS) OR DIRECT CODE (7)",
            [] { mp::OpenCodeEntry([](const std::string& v) { g_code = v; }); }, g_code.empty() ? 17 : 24);
    c.Button("join", x + w - 114, y + 224, 114, 56, "JOIN", [] { JoinTyped(); }, !st.joining);
    // the lobby browser
    c.Text(0, 17, x, y + 312, kTextC, "No code?");
    c.Button("browse", x, y + 340, w, 64, "BROWSE OPEN ROOMS" + (st.rooms.empty() ? std::string() : " \xC2\xB7 " + std::to_string(st.rooms.size())),
             [] { ShowBrowser(); }, lobby, false, 22);
}

// my room, the right side: what has to be true before the game can start, ticked off as it happens
void LineCheck(Ctx& c, float x, float y, float w) {
    const net::State& st = net::Get();
    const bool both = st.host.present && st.guest.present, connected = mp::RoomConnected(), same = both && st.host.ver == st.guest.ver;
    if (!both || connected) g_connect_t0 = 0;
    else if (!g_connect_t0) g_connect_t0 = ImGui::GetTime();
    c.Text(5, 30, x, y, kWhite, "LINE CHECK");
    c.Text(0, 17, x, y + 42, kSub, "All four turn green before the game can start.");
    const std::string saves = mp::RoomSaveWarning();
    struct Step {
        const char* name;
        std::string text;
        int state;  // 0 waiting, 1 good, 2 bad
    } steps[] = {
        {"Both players on the line", both ? st.host.name + " and " + st.guest.name : std::string("Waiting for the other player"), both ? 1 : 0},
        {"Same version of the port", !both ? "Checked when both are here" : same ? "Yes" : "No: both PCs need the same download", !both ? 0 : same ? 1 : 2},
        {"The two PCs can reach each other", connected ? "Connected directly" : both ? "Trying..." : "Checked when both are here", connected ? 1 : 0},
        {"Same gameplay settings", connected ? "Yes" : "Checked once connected", connected ? 1 : 0},
    };
    float yy = y + 84;
    for (const Step& t : steps) {
        const ImU32 col = t.state == 1 ? kGood : t.state == 2 ? kBad : Grey(110);
        c.Fill(x, yy, w, 66, Grey(t.state ? 28 : 16), 4);
        c.Edge(x, yy, w, 66, kLine, 4);
        c.Fill(x, yy, 5, 66, col, 2);
        c.Text(2, 18, x + 24, yy + 10, t.state ? kWhite : Grey(170), t.name);
        c.Text(0, 15, x + 24, yy + 36, t.state == 2 ? kBad : kSub, t.text);
        yy += 76;
    }
    if (g_connect_t0 && ImGui::GetTime() - g_connect_t0 > 8)
        c.Text(0, 16, x, yy + 12, kWait,
               "Still trying. On both PCs, let Path of Neo Remastered through the Windows firewall (tick private and public networks). "
               "If it never connects, the router of the host may need UDP port 47100 forwarded.", w);
    else
        c.Text(0, 16, x, yy + 12, kSub,
               "The first time you play online Windows may ask to let the game through its firewall. Allow it on both PCs, or they "
               "cannot reach each other.", w);
    if (!saves.empty()) c.Text(0, 16, x, yy + 100, kWait, "Load no old saves: start a New Game together.", w);
}

// ---------------------------------------------------------------- the lobby browser

std::string Lower(std::string t) {
    for (char& ch : t) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return t;
}
// a two letter country code by name (the usual ones; others show the code)
std::string Country(const std::string& cc) {
    static const char* const names[][2] = {
        {"GB", "United Kingdom"}, {"IE", "Ireland"}, {"US", "United States"}, {"CA", "Canada"}, {"MX", "Mexico"}, {"BR", "Brazil"}, {"AR", "Argentina"},
        {"CL", "Chile"}, {"CO", "Colombia"}, {"PE", "Peru"}, {"FR", "France"}, {"DE", "Germany"}, {"ES", "Spain"}, {"PT", "Portugal"}, {"IT", "Italy"},
        {"NL", "Netherlands"}, {"BE", "Belgium"}, {"LU", "Luxembourg"}, {"CH", "Switzerland"}, {"AT", "Austria"}, {"PL", "Poland"}, {"CZ", "Czechia"},
        {"SK", "Slovakia"}, {"HU", "Hungary"}, {"RO", "Romania"}, {"BG", "Bulgaria"}, {"GR", "Greece"}, {"HR", "Croatia"}, {"RS", "Serbia"},
        {"SE", "Sweden"}, {"NO", "Norway"}, {"DK", "Denmark"}, {"FI", "Finland"}, {"IS", "Iceland"}, {"EE", "Estonia"}, {"LV", "Latvia"},
        {"LT", "Lithuania"}, {"UA", "Ukraine"}, {"TR", "Turkey"}, {"IL", "Israel"}, {"SA", "Saudi Arabia"}, {"AE", "UAE"}, {"EG", "Egypt"},
        {"MA", "Morocco"}, {"ZA", "South Africa"}, {"NG", "Nigeria"}, {"IN", "India"}, {"PK", "Pakistan"}, {"BD", "Bangladesh"}, {"JP", "Japan"},
        {"KR", "South Korea"}, {"CN", "China"}, {"TW", "Taiwan"}, {"HK", "Hong Kong"}, {"SG", "Singapore"}, {"MY", "Malaysia"}, {"TH", "Thailand"},
        {"VN", "Vietnam"}, {"PH", "Philippines"}, {"ID", "Indonesia"}, {"AU", "Australia"}, {"NZ", "New Zealand"}, {"RU", "Russia"}};
    for (const auto& n : names)
        if (cc == n[0]) return n[1];
    return cc.empty() ? std::string("Unknown") : cc;
}
std::string Clip(const Ctx& c, int fam, int size, std::string t, float w) {  // cut with dots to fit
    if (c.Width(fam, size, t) <= w) return t;
    while (!t.empty() && c.Width(fam, size, t + "...") > w) {
        while (!t.empty() && (static_cast<unsigned char>(t.back()) & 0xC0) == 0x80) t.pop_back();
        if (!t.empty()) t.pop_back();
    }
    return t + "...";
}
bool Joinable(const net::RoomInfo& r) { return r.ver == net::Version() && r.players < 2 && !r.playing; }

void BrowserScreen(Ctx& c, float iw, float ih) {
    const net::State& st = net::Get();
    const bool lobby = net::Configured();
    const double now = ImGui::GetTime();
    if (g_was_busy && !st.rooms_busy) g_list_at = now;
    g_was_busy = st.rooms_busy;
    const float w = std::min(1600.0f, iw - 60), h = 960, x = std::round((iw - w) / 2), y = std::round((ih - h) / 2);
    c.Fill(x, y, w, h, kPanel, 6);
    c.Edge(x, y, w, h, kLine, 6);
    Header(c, x, y, w, "ONLINE CO-OP \xC2\xB7 PRE-ALPHA");
    const float lx = x + 36, rw = w - 72, rx = lx + rw;
    c.Text(4, 14, lx, y + 82, kGood, "FOLLOW THE WHITE RABBIT");
    c.Text(5, 34, lx, y + 104, kWhite, "LOBBY BROWSER");
    c.Text(0, 17, lx, y + 150, kSub, "Pick an open room to jack in as Trinity, or open your own and play as Neo.");
    {
        std::string left = !lobby ? "Lobby switched off" : !st.rooms_err.empty() ? "No signal" : !st.rooms_loaded ? "Tracing..." : std::to_string(st.total) + (st.total == 1 ? " open room" : " open rooms");
        const ImU32 col = !lobby || !st.rooms_err.empty() ? kBad : st.rooms_loaded ? kGood : kWait;
        const float tw = c.Width(2, 18, left);
        c.Fill(rx - tw - 20, y + 113, 10, 10, col, 5);
        c.Text(2, 18, rx - tw, y + 106, kWhite, left);
        if (g_list_at >= 0) {
            const int ago = int(now - g_list_at);
            const std::string t = "Updated " + (ago < 2 ? std::string("just now") : std::to_string(ago) + " s ago");
            c.Text(4, 14, rx - c.Width(4, 14, t), y + 134, kSub, t);
        }
    }
    // the tools
    const float ty = y + 192;
    c.Input("search", lx, ty, 380, 48, g_search, "Search by name, code or country", [] { mp::OpenSearchEntry(g_search, [](const std::string& v) { g_search = v; g_scroll = 0; }); }, 17);
    float bx = lx + 392;
    if (!g_search.empty()) c.Button("clear", bx, ty, 100, 48, "CLEAR", [] { g_search.clear(); g_scroll = 0; }, true, false, 16), bx += 112;
    c.Button("openonly", bx, ty, 200, 48, g_open_only ? "SHOWING: JOINABLE" : "SHOWING: ALL", [] { g_open_only = !g_open_only; g_scroll = 0; }, true, false, 16);
    static const char* const sorts[] = {"SORT: NEWEST", "SORT: NAME", "SORT: COUNTRY"};
    c.Button("sort", bx + 212, ty, 200, 48, sorts[g_sort], [] { g_sort = (g_sort + 1) % 3; g_scroll = 0; }, true, false, 16);
    c.Button("refresh", rx - 160, ty, 160, 48, st.rooms_busy ? "TRACING..." : "REFRESH", [] { net::Dismiss(); net::Refresh(); }, lobby, false, 16);
    // the rows: what can be joined first, then by the chosen order
    std::vector<const net::RoomInfo*> list;
    const std::string want = Lower(g_search);
    for (const net::RoomInfo& r : st.rooms) {
        if (g_open_only && !Joinable(r)) continue;
        if (!want.empty() && Lower(r.name + " " + r.room + " " + r.country + " " + Country(r.country)).find(want) == std::string::npos) continue;
        list.push_back(&r);
    }
    std::stable_sort(list.begin(), list.end(), [](const net::RoomInfo* a, const net::RoomInfo* b) {
        if (Joinable(*a) != Joinable(*b)) return Joinable(*a);
        if (g_sort == 1) return Lower(a->name) < Lower(b->name);
        if (g_sort == 2) return Country(a->country) < Country(b->country);
        return a->age < b->age;
    });
    g_shown.clear();
    for (const net::RoomInfo* r : list) g_shown.push_back(r->room);
    // the table
    const float hy = ty + 64, ly = hy + 36, foot = y + h - 150, lh = foot - ly, row_h = 62;
    const float cName = lx + 20, cCode = lx + rw * 0.33f, cCountry = lx + rw * 0.45f, cPlayers = lx + rw * 0.61f, cStatus = lx + rw * 0.69f, cOpen = lx + rw * 0.81f;
    const std::pair<float, const char*> heads[] = {{cName, "HOST"}, {cCode, "CODE"}, {cCountry, "COUNTRY"}, {cPlayers, "PLAYERS"}, {cStatus, "STATUS"}, {cOpen, "OPEN FOR"}};
    for (const auto& [hx, t] : heads) c.Text(4, 14, hx, hy + 10, kSub, t);
    c.Edge(lx, ly, rw, lh, kLine, 4);
    c.Fill(lx + 1, ly + 1, rw - 2, lh - 2, Grey(10), 4);
    const int n = int(list.size()), shown = std::max(1, int((lh - 4) / row_h));
    if (!n) {
        std::string t = "No one is on the line", sub = "Open a room and let them come to you, or try Quick match.";
        if (!lobby) t = "The lobby is switched off", sub = "coop_lobby is off in settings.toml. A direct code still works on the same network.";
        else if (!st.rooms_err.empty()) t = "No signal from the lobby", sub = st.rooms_err + " Check your internet connection, then press Refresh.";
        else if (!st.rooms_loaded) t = "Tracing open rooms...", sub = "Asking the lobby who is on the line.";
        else if (!st.rooms.empty()) t = "No room matches", sub = "Clear the search or show all rooms.";
        c.Centre(5, 30, x + w / 2, ly + lh / 2 - 44, kWhite, t);
        c.Centre(0, 17, x + w / 2, ly + lh / 2 + 2, kSub, sub);
    }
    if (g_focus.rfind("room:", 0) == 0) {  // the focused room is kept in view
        const auto at = std::find(g_shown.begin(), g_shown.end(), g_focus.substr(5));
        if (at != g_shown.end()) g_scroll = std::clamp(g_scroll, int(at - g_shown.begin()) - shown + 1, int(at - g_shown.begin()));
    }
    const float wheel = std::getenv("ETM_LAUNCHER_SCRIPT") ? 0 : ImGui::GetIO().MouseWheel;
    if (wheel != 0 && !mp::EditOpen()) {
        g_scroll -= wheel > 0 ? 1 : -1;
        if (g_focus.rfind("room:", 0) == 0) g_focus = "refresh";  // (else the focused row would pull the list back)
    }
    g_scroll = std::clamp(g_scroll, 0, std::max(0, n - shown));
    for (int i = g_scroll; i < n && i < g_scroll + shown; i++) {
        const net::RoomInfo& r = *list[size_t(i)];
        const float yy = ly + 3 + (i - g_scroll) * row_h;
        const std::string id = "room:" + r.room, code = r.room;
        const bool other = r.ver != net::Version(), full = r.players >= 2, can = Joinable(r) && !st.joining && !st.creating;
        if (c.Focused(id)) c.Fill(lx + 2, yy, rw - 4, row_h - 2, Grey(34), 3);
        c.Fill(lx + 2, yy + 8, 4, row_h - 18, Joinable(r) ? kGood : Grey(70), 2);
        const ImU32 main = Joinable(r) ? kWhite : Grey(150);
        c.Text(2, 19, cName, yy + 18, main, Clip(c, 2, 19, r.name, cCode - cName - 16));
        c.Text(4, 17, cCode, yy + 20, main, r.room);
        c.Text(0, 17, cCountry, yy + 19, main, Clip(c, 0, 17, Country(r.country), cPlayers - cCountry - 12));
        c.Text(4, 17, cPlayers, yy + 20, main, std::to_string(std::max(1, r.players)) + " / 2");
        c.Text(1, 16, cStatus, yy + 20, other ? kWait : Joinable(r) ? kGood : Grey(150), other ? "Other version" : r.playing ? "In the Matrix" : full ? "Full" : "Waiting");
        const std::string age = r.age < 60 ? std::to_string(std::max(0, r.age)) + " s" : r.age < 3600 ? std::to_string(r.age / 60) + " min" : std::to_string(r.age / 3600) + " h " + std::to_string(r.age / 60 % 60) + " min";
        c.Text(4, 16, cOpen, yy + 21, Grey(170), age);
        c.Button(id, rx - 136, yy + 8, 122, row_h - 18, other ? "UPDATE" : r.playing ? "IN GAME" : full ? "FULL" : "JACK IN", [code] { net::Join(code); }, can, false, 16);
        c.Fill(lx + 8, yy + row_h - 2, rw - 16, 1, Grey(30), 0);
    }
    if (n > shown) {
        const float th = std::max(30.0f, lh * shown / n), tyy = ly + (lh - th) * g_scroll / float(n - shown);
        c.Fill(rx - 6, tyy + 3, 4, th - 6, Grey(150), 2);
    }
    // the last word from the lobby, or how the search goes
    const bool looking = st.match != net::Match::Off;
    std::string line = st.notice;
    ImU32 lc = kWait;
    if (st.joining) line = "Dialling in...";
    else if (st.creating) line = "Opening the line...";
    else if (looking) {
        const int secs = int(st.match_secs);
        char t[16];
        std::snprintf(t, sizeof t, "%d:%02d", secs / 60, secs % 60);
        line = !st.match_err.empty() ? st.match_err
                                     : std::string("Searching the Matrix for another player... ") + t + (st.looking > 1 ? " \xC2\xB7 " + std::to_string(st.looking) + " searching" : std::string());
        lc = st.match_err.empty() ? kGood : kBad;
    } else if (line.empty() && std::any_of(st.rooms.begin(), st.rooms.end(), [](const net::RoomInfo& r) { return r.ver != net::Version(); })) {
        line = "Rooms marked \"Other version\" need the same download of the port as yours.";
        lc = kSub;
    }
    c.Text(1, 16, lx, foot + 14, lc, Clip(c, 1, 16, line, rw));
    // the ways in
    const float fy = y + h - 100, fw = (rw - 24) / 3;
    c.Button("host", lx, fy, fw, 68, "HOST A GAME", [] { ShowRoom("create"); }, true, true, 26);
    c.Button("qm", lx + fw + 12, fy, fw, 68, looking ? "CANCEL SEARCH" : "QUICK MATCH", [looking] {
        if (looking) net::CancelMatch();
        else net::FindMatch();
    }, lobby || looking, false, 24);
    c.Button("bycode", lx + 2 * (fw + 12), fy, fw, 68, "JOIN WITH A CODE", [] {
        mp::OpenCodeEntry([](const std::string& v) {
            g_code = v;
            if (!v.empty()) JoinTyped();
        });
    }, !st.joining, false, 24);
}

// ---------------------------------------------------------------- local co-op

void LocalScreen(Ctx& c, float iw, float ih) {
    const float w = 1040, h = 700, x = std::round((iw - w) / 2), y = std::round((ih - h) / 2);
    c.Fill(x, y, w, h, kPanel, 6);
    c.Edge(x, y, w, h, kLine, 6);
    Header(c, x, y, w, "LOCAL CO-OP");
    coop::Settings& s = coop::Get();
    c.Text(0, 17, x + 40, y + 84, kSub, "Two minds, one Matrix. Player 1 is Neo and player 2 is Trinity, in split screen on this PC.");
    for (int i = 0; i < 2; i++) {
        const float cx = x + 40 + i * 490, cy = y + 120;
        c.Fill(cx, cy, 470, 190, Grey(24), 4);
        c.Edge(cx, cy, 470, 190, Grey(80), 4);
        c.Text(5, 22, cx + 20, cy + 16, kWhite, i ? "PLAYER 2 \xC2\xB7 TRINITY" : "PLAYER 1 \xC2\xB7 NEO");
        PadPicker(c, i ? "p2" : "p1", cx + 20, cy + 70, 430, i ? &s.p2_pad : &s.p1_pad, i ? s.p1_pad : s.p2_pad,
                  i ? "The first controller player 1 is not using, else the keyboard" : "The first controller, else the keyboard");
    }
    auto chips = [&](float yy, const char* label, const char* id, const std::vector<const char*>& names, uint32_t* value) {
        c.Text(2, 19, x + 40, yy + 12, kWhite, label);
        for (int i = 0; i < int(names.size()); i++) {
            const float bx = x + 330 + i * 225;
            const bool on = *value == uint32_t(i);
            const std::string wid = std::string(id) + std::to_string(i);
            c.Button(wid, bx, yy, 210, 48, names[i], [value, i] { *value = uint32_t(i); }, true, on, 17);
        }
    };
    chips(y + 342, "Split screen", "split", {"LEFT / RIGHT", "TOP / BOTTOM"}, &s.split);
    chips(y + 408, "Respawn", "respawn", {"AFTER 30 S", "AFTER 10 S", "OFF"}, &s.respawn);
    const bool on = s.mode == coop::kLocal;
    c.Button("playcoop", x + 40, y + 510, w - 80, 72, "JACK IN TOGETHER", [] {
        coop::Get().mode = coop::kLocal;
        g_play_local = true;
        g_screen = Screen::Closed;
    }, coop::LocalReady(), true, 28);
    c.Text(0, 16, x + 40, y + 604, kSub,
           on ? "Co-op is on: PLAY GAME also starts split screen." : "Friend on another PC? Use ONLINE CO-OP on the main screen.", w - 320);
    if (on)
        c.Button("coopoff", x + w - 260, y + 596, 220, 48, "TURN CO-OP OFF", [] { coop::Get().mode = coop::kOff; }, true, false, 17);
}

}  // namespace

void OpenOnline() {
    // the lobby browser first; a room that is still open comes back as it was left
    const bool in_room = net::Get().in_room || net::Get().creating || net::Get().joining;
    g_screen = in_room ? Screen::Online : Screen::Browser;
    g_focus = in_room ? "go" : "refresh";
    g_was_in_room = net::Get().in_room;
    g_opened_at = ImGui::GetTime();
    g_refresh_at = 0;
}
void OpenLocal() {
    g_screen = Screen::Local;
    g_focus = "playcoop";
    g_opened_at = ImGui::GetTime();
}
bool IsOpen() { return g_screen != Screen::Closed; }
bool TakePlayLocal() {
    const bool p = g_play_local;
    g_play_local = false;
    return p;
}
void Test(const std::string& widget) { g_test = widget, g_test_tries = 0; }
std::string TakeShot() {
    std::string s;
    s.swap(g_shot);
    return s;
}

void Frame(uint32_t press, bool click, bool moved, ImDrawList* dl, float s, float iw, float ih, ImFont* (*font)(int, int)) {
    if (g_screen == Screen::Closed) return;
    Ctx c{dl, s, font, {}};
    const double now = ImGui::GetTime();
    const net::State& st = net::Get();
    dl->AddRectFilled(c.P(0, 0), c.P(iw, ih), IM_COL32(0, 0, 0, 215));
    const bool typing = mp::EditOpen();
    // a room just opened or joined: show it, from wherever the player was
    if (st.in_room && !g_was_in_room && g_screen == Screen::Browser) ShowRoom("go");
    g_was_in_room = st.in_room;
    if (g_screen == Screen::Browser) {
        // the list: at once on opening, then every 15 s (Shinobi)
        if (net::Configured() && now >= g_refresh_at) g_refresh_at = now + 15, net::Refresh();
        BrowserScreen(c, iw, ih);
    } else if (g_screen == Screen::Online) {
        const float w = std::min(1400.0f, iw - 60), h = 900, x = std::round((iw - w) / 2), y = std::round((ih - h) / 2);
        c.Fill(x, y, w, h, kPanel, 6);
        c.Fill(x + w / 2 + 1, y + 63, w / 2 - 2, h - 64, kColumn, 0);
        c.Edge(x, y, w, h, kLine, 6);
        c.Fill(x + w / 2, y + 63, 1, h - 63, kLine, 0);
        Header(c, x, y, w, "ONLINE CO-OP \xC2\xB7 PRE-ALPHA");
        const float colw = w / 2 - 72, top = y + 92, colh = h - 92 - 60;
        HostColumn(c, x + 36, top, colw, colh);
        if (st.in_room) LineCheck(c, x + w / 2 + 36, top, colw);
        else JoinColumn(c, x + w / 2 + 36, top, colw, colh);
        if (!st.notice.empty()) {
            c.Text(1, 16, x + 36, y + h - 38, kWait, st.notice);
        }
    } else {
        LocalScreen(c, iw, ih);
    }

    // ---- input
    auto find = [&](const std::string& id) -> Widget* {
        for (Widget& wd : c.widgets)
            if (wd.id == id) return &wd;
        return nullptr;
    };
    std::function<void()> run;
    if (!g_test.empty()) {
        // (room:<n> = the nth room shown; a widget of the other online screen: go there and press it on the next frame)
        if (g_test.rfind("room:", 0) == 0 && g_test.size() < 9 && size_t(std::atoi(g_test.c_str() + 5)) < g_shown.size())
            g_test = "room:" + g_shown[size_t(std::atoi(g_test.c_str() + 5))];
        Widget* wd = find(g_test);
        if (wd && wd->enabled) run = wd->run, g_focus = g_test;
        if (!wd && g_test_tries++ < 2 && !st.in_room && g_screen != Screen::Local) {
            if (g_screen == Screen::Browser) ShowRoom("create");
            else ShowBrowser();
        } else {
            g_test.clear();
        }
    }
    if (!typing) {
        if (!find(g_focus) && !c.widgets.empty()) g_focus = find("go") ? "go" : find("create") ? "create" : find("refresh") ? "refresh" : c.widgets.back().id;
        for (Widget& wd : c.widgets) {
            const bool over = ImGui::IsMouseHoveringRect(c.P(wd.x, wd.y), c.P(wd.x + wd.w, wd.y + wd.h), false);
            if (over && moved) g_focus = wd.id;
            if (over && click && wd.enabled && now - g_opened_at > 0.2) run = wd.run, g_focus = wd.id;
        }
        uint32_t dirs = press & (mp::kUp | mp::kDown | mp::kLeft | mp::kRight);
        // up and down through the rooms: also those scrolled out of view
        if (g_screen == Screen::Browser && (dirs & (mp::kUp | mp::kDown)) && g_focus.rfind("room:", 0) == 0) {
            const auto at = std::find(g_shown.begin(), g_shown.end(), g_focus.substr(5));
            const int to = at == g_shown.end() ? -1 : int(at - g_shown.begin()) + ((dirs & mp::kDown) ? 1 : -1);
            if (to >= 0 && to < int(g_shown.size())) g_focus = "room:" + g_shown[size_t(to)], dirs = 0;
            else if (to >= int(g_shown.size())) g_focus = "host", dirs = 0;
            else if (to < 0) g_focus = "search", dirs = 0;
        } else if (g_screen == Screen::Browser && (dirs & (mp::kUp | mp::kDown)) && !g_shown.empty()) {
            // from the tools down into the list, from the big buttons up into it
            const bool low = g_focus == "host" || g_focus == "qm" || g_focus == "bycode";
            const size_t last = std::min(g_shown.size() - 1, size_t(g_scroll) + 7);
            if (low && (dirs & mp::kUp)) g_focus = "room:" + g_shown[last], dirs = 0;
            else if (!low && g_focus != "close" && (dirs & mp::kDown)) g_focus = "room:" + g_shown[size_t(std::max(0, g_scroll))], dirs = 0;
        }
        if (dirs) {
            if (Widget* from = find(g_focus)) {
                const float fx = from->x + from->w / 2, fy = from->y + from->h / 2;
                const Widget* best = nullptr;
                float best_d = 1e9f;
                for (const Widget& wd : c.widgets) {
                    const float dx = wd.x + wd.w / 2 - fx, dy = wd.y + wd.h / 2 - fy;
                    float along = 0, across = 0;
                    if (dirs & mp::kUp) along = -dy, across = std::max(0.0f, std::fabs(dx) - (wd.w + from->w) / 2);
                    else if (dirs & mp::kDown) along = dy, across = std::max(0.0f, std::fabs(dx) - (wd.w + from->w) / 2);
                    else if (dirs & mp::kLeft) along = -dx, across = std::max(0.0f, std::fabs(dy) - (wd.h + from->h) / 2);
                    else along = dx, across = std::max(0.0f, std::fabs(dy) - (wd.h + from->h) / 2);
                    if (along <= 4 || wd.id == from->id) continue;
                    const float d = along + 4 * across;
                    if (d < best_d) best_d = d, best = &wd;
                }
                if (best) g_focus = best->id;
            }
        }
        if (press & mp::kAccept) {
            Widget* wd = find(g_focus);
            if (wd && wd->enabled) run = wd->run;
        }
        if ((press & mp::kBack) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) GoBack();
    }
    if (run) run();

    // tests: a picture each time what is shown changes
    static const bool shots = [] {
        const char* e = std::getenv("PON_ROOM_AUTOSHOT");
        return e && *e == '1';
    }();
    if (shots && g_screen == Screen::Online) {
        const std::string sig = std::to_string(st.in_room) + std::to_string(st.is_host) + std::to_string(st.guest.present) + std::to_string(mp::RoomConnected()) + mp::RoomSaveWarning() +
                                std::to_string(st.started) + std::to_string(int(st.match)) + std::to_string(!st.notice.empty()) + std::to_string(st.offline);
        if (sig != g_shot_sig) g_shot_sig = sig, g_shot = "online" + std::to_string(++g_shot_n) + "_" + sig;
    }
}

}  // namespace app::launcher::online_ui

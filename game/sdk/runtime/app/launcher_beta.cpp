// LOCAL (PON) agent/launcher3: the launcher's Co-op & Online page (BETA) for builds without the co-op code.
//
// The co-op branches (agent/coop, agent/online, agent/netroom) bring the full page (launcher_mp.cpp, page "Multiplayer") and
// the settings contract (coop_settings.h, research\mplaunch_contract.md). When that header is in the build, this file does
// nothing: their page is shown, under the name "Co-op & Online" with a BETA tag (launcher.cpp, ShownPage / BetaPage).
// Without it, this file gives the same page in short, over the SAME settings.toml keys (coop_mode, coop_role, coop_join,
// coop_p2_pad, coop_split, coop_input_delay, coop_public, coop_name kept as read), so a player's choices carry over when the
// co-op code lands and nothing has to be merged by hand. The game side of this build does not read these keys, so the page
// says so instead of offering a button that does nothing.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <string>

#include <toml++/toml.hpp>

#include "app/launcher_api.h"
#include "core/input.h"

namespace app {

#if __has_include("app/coop_settings.h")

// the co-op code is in this build: its own coop::Load / coop::Save read and write the keys (settings.cpp)
void BetaCoopLoad(const void*) {}
void BetaCoopSave(void*) {}

#else

namespace {

struct BetaCoop {
    uint32_t mode = 0;         // coop_mode: off / local / online
    uint32_t role = 0;         // coop_role: host / join / quickmatch
    uint32_t p2_pad = 0;       // coop_p2_pad: auto / pad1..pad4 / keyboard
    uint32_t split = 0;        // coop_split: side_by_side / top_bottom
    uint32_t input_delay = 0;  // coop_input_delay: 0 auto, 1..8 ticks
    bool public_lobby = false; // coop_public
    std::string join, name;    // coop_join, coop_name: kept as read (typed on the co-op build's page)
};
BetaCoop g_beta;

const char* const kModes[] = {"off", "local", "online"};
const char* const kRoles[] = {"host", "join", "quickmatch"};
const char* const kPads[] = {"auto", "pad1", "pad2", "pad3", "pad4", "keyboard"};
const char* const kSplits[] = {"side_by_side", "top_bottom"};

template <size_t N>
uint32_t Word(const toml::table& t, const char* key, const char* const (&words)[N], uint32_t fallback) {
    const std::string v = t[key].value_or(std::string(words[fallback]));
    for (size_t i = 0; i < N; i++)
        if (v == words[i]) return uint32_t(i);
    return fallback;
}

}  // namespace

void BetaCoopLoad(const void* table) {
    if (!table) return;
    const toml::table& t = *static_cast<const toml::table*>(table);
    BetaCoop& b = g_beta;
    b.mode = Word(t, "coop_mode", kModes, 0);
    b.role = Word(t, "coop_role", kRoles, 0);
    b.p2_pad = Word(t, "coop_p2_pad", kPads, 0);
    b.split = Word(t, "coop_split", kSplits, 0);
    b.input_delay = uint32_t(std::clamp<int64_t>(t["coop_input_delay"].value_or(int64_t(0)), 0, 8));
    b.public_lobby = t["coop_public"].value_or(false);
    b.join = t["coop_join"].value_or(std::string());
    b.name = t["coop_name"].value_or(std::string());
}

void BetaCoopSave(void* table) {
    if (!table) return;
    toml::table& t = *static_cast<toml::table*>(table);
    const BetaCoop& b = g_beta;
    t.insert_or_assign("coop_mode", kModes[std::min(b.mode, 2u)]);
    t.insert_or_assign("coop_role", kRoles[std::min(b.role, 2u)]);
    t.insert_or_assign("coop_join", b.join);
    t.insert_or_assign("coop_name", b.name);
    t.insert_or_assign("coop_input_delay", int64_t(std::min(b.input_delay, 8u)));
    t.insert_or_assign("coop_p2_pad", kPads[std::min(b.p2_pad, 5u)]);
    t.insert_or_assign("coop_split", kSplits[std::min(b.split, 1u)]);
    t.insert_or_assign("coop_public", b.public_lobby);
}

namespace {

using launcher::Row;
const char* kPage = "Co-op & Online";

Row Gloss(Row r, const char* gloss, const char* head = "") {
    r.gloss = gloss;
    r.head = head;
    return r;
}

struct Register {
    Register() {
        using namespace launcher;
        BetaCoop* b = &g_beta;
        AddRow(kPage, Gloss(Info("Co-op and online", [] { return std::string("BETA"); },
                                 "Two-player co-op is in beta: local split screen on one PC, and online co-op where each player runs their own "
                                 "copy of the game and only the buttons travel. This build saves your choices; split screen and online play "
                                 "arrive with the co-op beta update, which reads these same settings."),
                            "in beta: settings saved for the co-op update", "Co-op \xC2\xB7 BETA"));
        AddRow(kPage, Gloss(Choice("Co-op mode", &b->mode, {"Off", "Local co-op", "Online co-op"},
                                   "Off: one player. Local co-op: two players on this PC, split screen. Online co-op: each player on their own PC "
                                   "with their own copy of the game. Saved now, used once the co-op beta is in your build."),
                            "what Play starts once co-op is in"));
        {
            Row r = Choice("Player 2 controller", &b->p2_pad, {"Automatic", "Controller 1", "Controller 2", "Controller 3", "Controller 4", "Keyboard"},
                           "Who plays player 2 in local co-op. Automatic: the first controller that is not player 1's. Keyboard: player 2 on "
                           "the keys, player 1 on a controller.");
            r.show = [b] {
                static const char* const names[] = {"Automatic", "Controller 1", "Controller 2", "Controller 3", "Controller 4", "Keyboard"};
                const uint32_t p = std::min(b->p2_pad, 5u);
                std::string v = names[p];
                if (p >= 1 && p <= 4) v += input::Poll(int(p) - 1).connected ? " \xC2\xB7 connected" : " \xC2\xB7 not found";
                return v;
            };
            AddRow(kPage, Gloss(r, "player 1 keeps their own", "Local co-op \xC2\xB7 split screen"));
        }
        AddRow(kPage, Gloss(Choice("Split screen", &b->split, {"Side by side", "Top and bottom"},
                                   "How the screen is shared in local co-op: left and right halves, or top and bottom."),
                            "the two halves"));
        AddRow(kPage, Gloss(Choice("Online role", &b->role, {"Host a room", "Join a room"},
                                   "Host: you are player 1; your game shows a room code to give your friend. Join: you are player 2 and type the "
                                   "host's code. Each player needs their own copy of the game, the same version."),
                            "host shares a code, the other joins", "Online co-op \xC2\xB7 room code"));
        AddRow(kPage, Gloss(Info("Room code", [b] { return b->join.empty() ? std::string("Typed when you join") : b->join; },
                                 "The host's room code: seven letters on the host's screen. You type it on this page when you join, once the "
                                 "online beta is in your build."),
                            "from the host"));
        AddRow(kPage, Gloss(Toggle("List my room publicly", &b->public_lobby,
                                   "On: anyone waiting can see your room and join it. Off: only someone with the code can join."),
                            "off: code only"));
        AddRow(kPage, Gloss(Steps("Input delay", &b->input_delay, Range(0, 8, 1),
                                  [](uint32_t v) {
                                      if (!v) return std::string("Automatic");
                                      return std::to_string(v) + (v == 1 ? " tick \xC2\xB7 " : " ticks \xC2\xB7 ") + std::to_string((v * 1000 + 15) / 30) + " ms";
                                  },
                                  "How far ahead both games plan your buttons online. Automatic follows your ping. Lower feels quicker, higher hides a "
                                  "slow connection."),
                            "automatic follows your ping"));
        AddRow(kPage, Gloss(Info("Nothing is streamed", [] { return std::string("Native"); },
                                 "Each PC runs its own game at its own resolution and frame rate. Only the buttons travel between you, so there "
                                 "is no video lag or blur."),
                            "each PC runs its own game", "Good to know"));
        AddResetter([b] {
            const std::string name = b->name;  // a reset keeps who you are
            *b = BetaCoop{};
            b->name = name;
        });
    }
} g_register;

}  // namespace

#endif

}  // namespace app

// LOCAL (PON) agent/launcher2: the online lobby client (launcher_lobby.cpp): the public room list, rooms with a 6-letter
// code and seats, and quick match. It follows the user's Shinobi launcher (launcher_webview.cpp "room screen" and the
// page's quick match) and talks to PON's own copy of that lobby worker (lobby\src\index.js). The lobby only swaps the two
// players' addresses; the games then talk to each other directly (launcher_room.cpp, netplay.cpp).
//
// Lobby address: PON_LOBBY, else coop_lobby in settings.toml, else PON_DEFAULT_LOBBY. "" or "off": no lobby (the Online
// screen then offers direct room codes only).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

// LOCAL (PON) agent/online: the pon-lobby worker (lobby\README.md), deployed 26 Dec with the owner's approval.
#define PON_DEFAULT_LOBBY "https://pon-lobby.shinobi-online.workers.dev"

namespace app::launcher::online {

struct RoomInfo {
    std::string room, name, country;
    int age = 0, players = 0;
    uint32_t ver = 0;
    bool playing = false;
};
struct Seat {
    bool present = false, playing = false;
    std::string name;
    uint32_t ver = 0;
};
enum class Match { Off, Looking, Hosting, Joining, Waiting };  // Hosting: making the room; Waiting: host, player 2 coming

struct State {
    // the room list
    std::vector<RoomInfo> rooms;
    int total = 0;
    bool rooms_loaded = false, rooms_busy = false;
    std::string rooms_err;
    // my room
    bool in_room = false, creating = false, joining = false, is_host = false, is_public = false, quick = false;
    bool offline = false;  // the lobby stopped answering
    std::string code;      // the 6-letter room code
    Seat host, guest;
    bool started = false;  // the host's game is starting
    // quick match
    Match match = Match::Off;
    std::string partner, match_err;
    int looking = 0;
    double match_secs = 0;
    // the last thing to tell the player (a room closed, a full room ...); cleared by Dismiss()
    std::string notice;
};

const std::string& LobbyUrl();
bool Configured();
uint32_t Version();       // shown in the room list (the build)
uint32_t MatchVersion();  // quick match pairs only equal ones (build and gameplay settings)
const State& Get();

void Refresh();                        // ask for the open rooms
void Create(bool quick = false);       // host a room
void Join(const std::string& code);    // sit in a room as player 2
void Leave();                          // close my room / leave
void Start();                          // the host's Start game
void FindMatch();
void CancelMatch();
void Dismiss();
void Poll();      // every launcher frame
void Shutdown();  // the launcher closes: leaves the room, stops the thread

}  // namespace app::launcher::online

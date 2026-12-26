// LOCAL (PON): co-op settings, the contract between the launcher's Multiplayer page (launcher_mp.cpp) and the game side
// (agents net, p2, split). The launcher only collects the choices and writes them to settings.toml; the game reads them
// here at start. Keys and values: research\mplaunch_contract.md (keep both in step).
//
//   #include "app/coop_settings.h"
//   const app::coop::Settings& c = app::coop::Get();
//   if (c.mode == app::coop::kOnline && app::coop::OnlineReady()) ... c.role, c.join, c.name, c.input_delay ...
//
// Online co-op is NATIVE: each player runs their own copy of the game on their own PC, from their own launcher, and only
// buttons travel between the PCs (lockstep). There is no streaming of pictures or sound, ever (user's rule).
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>  // LOCAL (PON) agent/netroom

namespace app::coop {

enum Mode : uint32_t { kOff = 0, kLocal = 1, kOnline = 2 };              // coop_mode = "off" | "local" | "online"
enum Role : uint32_t { kHost = 0, kJoin = 1, kQuickMatch = 2 };          // coop_role = "host" | "join" | "quickmatch"
enum Split : uint32_t { kSideBySide = 0, kTopBottom = 1 };               // coop_split = "side_by_side" | "top_bottom"
// coop_p2_pad = "auto" | "pad1" .. "pad4" | "keyboard": who plays player 2 in local co-op
enum P2Pad : uint32_t { kP2Auto = 0, kP2Pad1 = 1, kP2Pad2 = 2, kP2Pad3 = 3, kP2Pad4 = 4, kP2Keyboard = 5 };
constexpr uint32_t kMaxInputDelay = 8;  // coop_input_delay = 0 (auto) or 1..8 logic ticks (one tick = 1/30 s)
constexpr size_t kMaxName = 24;         // coop_name: up to 24 characters (UTF-8)
// G-N4 S14: a name holds only what the launcher's (and the game overlay's) fonts can draw: U+0020-U+007E, U+00A0-U+017F
// (Latin with accents). Emoji, other scripts and control characters are dropped when typed, pasted or read.
inline bool NameCharOk(uint32_t cp) { return (cp >= 0x20 && cp <= 0x7E) || (cp >= 0xA0 && cp <= 0x17F); }
std::string CleanName(const std::string& utf8);  // trimmed, only NameCharOk characters, at most kMaxName
constexpr size_t kMaxJoin = 64;         // coop_join: a 6-character lobby code, or an address "host:port"

struct Settings {
    uint32_t mode = kOff;
    uint32_t role = kHost;
    std::string join;              // the lobby to join (role join): code (upper case) or address; empty = none typed
    std::string name;              // the player's name shown to the other player; empty = "Player 1" / "Player 2"
    uint32_t input_delay = 0;      // 0 auto (net measures the round trip), else fixed ticks
    uint32_t p2_pad = kP2Auto;     // auto = the first connected controller that is not player 1's
    uint32_t p1_pad = kP2Auto;     // LOCAL (PON): coop_p1_pad = the same words: what THIS PC's player plays with online, and player 1 in local co-op
    uint32_t split = kSideBySide;  // local co-op: the screen's two halves
    uint32_t respawn = 0;          // LOCAL (PON) agent/split60: coop_respawn = "30" (0) | "10" (1) | "off" (2): seconds until a fallen player is back (local; online 30)
    bool public_lobby = false;     // coop_public: a hosted lobby is listed for everyone (else code only)
    bool stats = true;             // LOCAL (PON) overlay: coop_stats: the connection panel bottom left (off: problems only)
    std::string lobby;             // LOCAL (PON) agent/launcher2: coop_lobby = the lobby server's address (empty: built in)
};

Settings& Get();
// settings.cpp: read from / write into the settings file's toml::table (passed as void*, like GameInfo::load / save).
// Load also applies the test overrides PON_COOP_MODE, PON_COOP_ROLE, PON_COOP_JOIN, PON_COOP_NAME, PON_COOP_DELAY,
// PON_COOP_P2_PAD, PON_COOP_SPLIT (same words as the file).
void Load(const void* table);
void Save(void* table);
// main.cpp: one "coop:" log line when the game starts (after the launcher), with what this build can really do
void LogSettings();

// What the game side really has. Each part is off until the agent that builds it says so, from its own file:
//   static const bool r = (app::coop::MarkReady(app::coop::kPartOnline), true);
// The launcher shows a part that is not ready as "Coming soon" (never a choice that does nothing).
// Tests: PON_COOP_READY=local,online,quickmatch (any of them) marks parts ready without code.
enum Part : uint32_t { kPartLocal = 1, kPartOnline = 2, kPartQuickMatch = 4 };
void MarkReady(Part p);
bool Ready(Part p);
inline bool LocalReady() { return Ready(kPartLocal); }
inline bool OnlineReady() { return Ready(kPartOnline); }
inline bool QuickMatchReady() { return Ready(kPartOnline) && Ready(kPartQuickMatch); }
// The mode the game should really run: the saved mode if that part is ready, else kOff (logged once by LogSettings).
uint32_t EffectiveMode();

// net: the launcher's "Connection" row asks this each frame (keep it cheap: a cached line such as "Lobby reachable ·
// ping 23 ms"). Not set: the row says what is missing.
void SetStatusProvider(std::function<std::string()> status);
std::string Status();
// G-N4 S15: the round trip to the lobby / other player in ms (-1 = not known). net calls SetPing as it measures; the
// Connection row shows it and warns above kPingWarnMs. Tests: PON_COOP_TEST_PING=<ms>.
constexpr int kPingWarnMs = 120;
void SetPing(int ms);
int Ping();

// net (direct connection, first online release): a room code is the host's IPv4 address in 7 letters/digits (alphabet
// without 0 O 1 I), the game port is always 47100. The host shows it in the game window title and log; the guest types it
// (or an "ip" / "ip:port" address) into Join. STUN / lobby servers come later (they would also find the public address).
std::string RoomCodeEncode(uint32_t ipv4_host_order);
bool RoomCodeDecode(const std::string& code, uint32_t& ipv4_host_order);
constexpr uint16_t kDirectPort = 47100;
// main.cpp, right after LogSettings: an online start from the launcher becomes PON_NET / PON_NET_PEER for netplay.cpp, and the
// choice is one-shot (coop_mode goes back to off in the saved settings, so a plain PLAY never hosts or joins by accident).
void ArmOnline();

// LOCAL (PON) agent/netroom: the launcher's room (launcher_room.cpp). Host and Join meet in the launcher first, over the same
// UDP port the game then uses: a short hello that checks both games can play together (same exe build, same gameplay
// settings), then both start their own game. Nothing but this hello and later the inputs travel.
//   build id     = FNV-1a of the exe file (netplay.cpp's BuildId: the same number; PON_NET_BUILDID overrides it in tests)
//   gameplay set = the settings that change what the game does (GameplayKeys below); both games must have the same values
uint32_t ExeBuildId();
uint16_t DirectPort();  // kDirectPort, or PON_ROOM_PORT (tests): the host's room and game port; the guest's is this + 1
struct GameplayValue {
    const char* key;    // settings.toml key
    const char* label;  // shown to the player
    uint32_t value;     // this run's value (the one the game really uses)
};
std::vector<GameplayValue> GameplayValues();
uint32_t GameplayHash();  // FNV-1a over the values in GameplayValues' order
// an online session: put these values back into the settings (after the launcher over the game read the file again);
// true if one had changed. The changed values are not saved over: they apply after the session.
bool RestoreGameplay(const std::vector<GameplayValue>& values);
bool OnlineSessionShownOverGame();  // this process is the launcher over a game in an online session (PON_ONLINE_SESSION)
std::string ShowGameplayValue(const char* key, uint32_t value);  // "French", "On", "Modern"
// ArmOnline's result: an online session was started by this run (host or join), and the host's room code (empty for a join)
bool Armed();
const std::string& ArmedRoomCode();
const std::string& SessionRoomCode();  // LOCAL (PON) overlay: the room both players met in (host and guest; may be empty)
// the address learned in the launcher's room (host: the guest's, "ip:port"; empty: learn it from the first packet)
void SetMetPeer(const std::string& ip_port, uint16_t my_port = 0);  // LOCAL (PON) agent/launcher2: my_port = the guest's room port
// tests: PON_SETTINGS_FILE=<path> reads and writes that file instead of settings.toml beside the exe (settings.cpp)

// the words used in the file, for logs and tools
const char* ModeName(uint32_t mode);
const char* RoleName(uint32_t role);
const char* SplitName(uint32_t split);
const char* P2PadName(uint32_t pad);
// LOCAL (PON): the players' choice of controller. BindPads (main.cpp, as the game starts, before ArmOnline) puts the chosen
// controller on port 1, so prompts, rumble and haptics follow; from then on P1PadPlay / P2PadPlay are what is really used.
void BindPads();
uint32_t P1PadPlay();  // kP2Auto until bound
uint32_t P2PadPlay();
int OnlineSide();      // this run's online session: 0 host (Neo), 1 joined (Trinity), -1 none
void EndOnline();      // LOCAL (PON) overlay: the other player is gone: this PC is a single player again (OnlineSide -1)
// what somebody plays with: 0 unknown, 1 Xbox or other, 2 PS4, 3 PS5, 4 Switch (as input::Family), 5 keyboard and mouse
constexpr uint32_t kDeviceKeyboard = 5;
uint32_t MyDevice();     // this PC's player, by the choice above
uint32_t TheirDevice();  // the other PC's, as its launcher's room said
const char* DeviceName(uint32_t device);

}  // namespace app::coop

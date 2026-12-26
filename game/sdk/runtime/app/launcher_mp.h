// LOCAL (PON): the launcher's Multiplayer page (launcher_mp.cpp). Its rows register themselves like any page's
// (launcher_api.h); these are the two things launcher.cpp asks of it each frame.
#pragma once
#include <cstdint>
#include <string>  // LOCAL (PON) agent/netroom

struct ImDrawList;
struct ImFont;

namespace app::launcher::mp {

// the launcher's press bits (launcher.cpp's kUp ... enum; launcher.cpp checks they match)
enum : uint32_t { kUp = 1, kDown = 2, kLeft = 4, kRight = 8, kAccept = 16, kBack = 32, kPrev = 64, kNext = 128, kStart = 256, kMusic = 512 /* X */ };

// the text entry (player name, lobby code or address) is open: it takes every key and press
bool EditOpen();
// one frame of it: press = this frame's presses from the pad or a test script (keyboard Accept / Back / page keys left
// out: typed letters come from the window's characters); s = design pixel scale, iw x ih the window in design pixels;
// font(family, size) = the launcher's fonts (0 regular, 1 semi bold, 2 bold, 4 mono). True when the text was changed.
bool EditFrame(uint32_t press, ImDrawList* dl, float s, float iw, float ih, ImFont* (*font)(int family, int size));
// Host a lobby / Join / Quick Match asked to start the game (once)
bool TakePlay();

// LOCAL (PON) agent/netroom: the online room (launcher_room.cpp): Host shows the room code and waits, Join connects; both check
// the other game (build, gameplay settings) and then start. RoomPoll: every launcher frame, even minimised. RoomFrame: draws
// the room over the page and takes its keys while RoomOpen. RoomBusy: waiting or connected (a test script keeps the launcher
// open). RoomShutdown: the launcher closes (frees the port for the game).
void RoomHost();
void RoomJoin(const std::string& code_or_address);
void RoomCancel();
bool RoomOpen();
bool RoomBusy();
void RoomPoll();
void RoomShutdown();
int RoomTakeResult();  // app::coop::kHost / kJoin once both games are ready, else -1
const std::string& RoomTarget();
const std::string& RoomCode();  // the host's room code, as shown (empty: not hosted)
// true: the guest's error screen asked to type the code again
void OpenJoinEntry();  // the code entry; its Done joins
// LOCAL (PON) agent/launcher2: a lobby room (launcher_lobby.cpp): the same hello, with the addresses from the lobby and
// the host's Start game. It is not drawn here (RoomOpen stays false).
bool RoomOpenLobby(bool host);
const std::string& RoomLobbyError();
bool RoomCandidates(std::string& out);       // "PON1:ip:port[,ip:port]" once this PC knows them
void RoomSetPeers(const std::string& text);  // the other PC's, as it wrote them
bool RoomConnected();                        // both games met and agree
bool RoomStart();                            // the host's Start game (false: player 2 not connected)
uint32_t RoomTheirDevice();                    // LOCAL (PON): what the other player plays with (coop::DeviceName), 0 not known
std::string RoomSaveWarning();                 // LOCAL (PON): connected, but the save games differ (else empty)
bool RoomStarting();                         // Start was pressed (the lobby room closing no longer matters)
bool RoomTakeError(std::string& out);        // what went wrong, once
// the text entry for the Online screen: done(text) when the player confirms
void OpenNameEntry();
void OpenCodeEntry(void (*done)(const std::string&));
void OpenSearchEntry(const std::string& now, void (*done)(const std::string&));  // the lobby browser's search box
// the device the player last used (0 keyboard, 1 Xbox, 2 PlayStation, 3 Switch): key names in the text entry and the room
void SetDevice(int device);
const char* KeyName(uint32_t bit);  // kAccept, kBack, kMusic, kStart
std::string RoomTakeShot();  // tests, PON_ROOM_AUTOSHOT=1: the name of a launcher shot to take of a new room screen (once)
bool RoomFrame(uint32_t press, ImDrawList* dl, float s, float iw, float ih, ImFont* (*font)(int family, int size));

}  // namespace app::launcher::mp

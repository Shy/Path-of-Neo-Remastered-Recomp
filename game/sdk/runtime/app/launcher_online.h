// LOCAL (PON) agent/launcher2: the Online co-op and Local co-op screens (launcher_online.cpp), laid out as the user's
// Shinobi launcher has them: Host a game | Join a game (quick match, code, open rooms), and a card per player for local.
#pragma once
#include <cstdint>
#include <string>

struct ImDrawList;
struct ImFont;

namespace app::launcher::online_ui {

void OpenOnline();
void OpenLocal();
bool IsOpen();
// one frame: press = this frame's pad / key presses (launcher_mp.h bits), click / moved = the mouse. family: 0 regular,
// 1 semi bold, 2 bold, 4 mono, 5 condensed bold
void Frame(uint32_t press, bool click, bool moved, ImDrawList* dl, float s, float iw, float ih, ImFont* (*font)(int family, int size));
bool TakePlayLocal();                 // "Play co-op" was pressed (once)
void Test(const std::string& widget);  // test scripts: press a widget by its name on the next frame
std::string TakeShot();                // tests, PON_ROOM_AUTOSHOT=1: a name when what the screen shows has changed

}  // namespace app::launcher::online_ui

// LOCAL (PON): developer level select (src/game/levelselect.cpp, UI in src/common/levelselect_ui.cpp)
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace pon_ls {
struct Level {
    int level = 0, section = 0;
    std::string id, name, file, deps;
    int flag = 0;
    bool present = true;  // the level file is on disk (the table also lists debug levels without data; warping to those crashes)
};
bool Enabled();
void Enable(bool on);
void StartupWarp(const std::string& spec);  // "4:0" or a level name: once, after the front end is up
std::vector<Level> Levels();                // empty until the game has built its table
void Request(int level, int section);       // warp on the game thread's next frame end
void CurrentLevel(int* level, int* section);
void SkipCutscene();                        // films end at once for 4 s (Start would only pause the game)
bool WarpSkipping();                        // films end at once: for 2 minutes after a warp, or while C was pressed

bool UnlockAll();                           // developer tools: the game's own menus show every shipped level (and extras) unlocked, in memory only
void SetUnlockAll(bool on);
void GiveWeapons();                         // developer tools: tops up the ammo of every weapon in Neo's inventory (game thread, next frame)
bool Focus();                               // developer tools: the Focus ability on (bit 27 of [[0x2CF220]+0x98] every frame)
void SetFocus(bool on);
bool God();
void SetGod(bool on);
}  // namespace pon_ls

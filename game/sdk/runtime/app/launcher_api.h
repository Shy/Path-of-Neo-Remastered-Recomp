// LOCAL (ETM): how a setting gets a row in the launcher. See research\launcher.md.
//
//   #include "app/launcher_api.h"
//   static app::launcher::RegisterRow r1("Audio", app::launcher::Steps("Music volume", &etm_music, app::launcher::Range(0, 100, 10),
//                                                                     app::launcher::Percent, "How loud the music is."));
//
// Pages by name (LOCAL (PON), as the launcher design has them): Display, Graphics, Controls, Audio, Game, Saves, Packs, Help
// (shown in that order, empty ones hidden); any other name makes a new page before Help. The row's value must outlive the
// launcher (a global or a static). Nothing here draws: the launcher does, with the pad, the mouse and the keyboard.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace app::launcher {

struct Row {
    const char* label = "";
    const char* help = "";                  // the tooltip: one or two short sentences, shown when the row is focused
    std::function<std::string()> show;      // the value as text
    std::function<void(int)> step;          // -1 or +1; Accept on the row steps +1
    std::function<bool()> visible;          // empty: always shown
    bool info = false;                      // read only: no arrows
    bool action = false;                    // a button: step(1) runs it, the value is its caption
    // LOCAL (PON): the launcher design's extras
    const char* gloss = "";                 // a few words under the label ("background blur")
    const char* head = "";                  // a section heading drawn above the row ("Key bindings")
    std::function<float()> fill;            // a slider: how full, 0 to 1
    std::function<std::string()> warn;      // an amber line under the row (a conflict, a setting that will be corrected)
    std::function<void(int)> bind;          // a key row: Accept waits for a key or mouse button, then bind(virtual key)
    bool soon = false;                      // in the design but not built yet: shown dimmed, "Coming soon"
    bool toggle = false;                    // On / Off: drawn as a switch, A flips it
    // LOCAL (PON): a row with a list of values: Accept opens a dropdown of all of them (Steps, Choice, Resolution)
    std::function<std::vector<std::string>()> list;  // every value as text
    std::function<int()> list_cur;                   // the index of the current one
    std::function<void(int)> list_set;               // pick one by index
};

Row Toggle(const char* label, bool* value, const char* help);
Row ToggleKey(const char* label, const char* key, const char* help);   // a GameInfo::options flag by key
Row StepsKey(const char* label, const char* key, std::vector<uint32_t> steps,
             std::function<std::string(uint32_t)> show, const char* help);  // ... a value by key
// a number through a sorted list; a hand written value in between moves to its neighbour; stops at the ends
Row Steps(const char* label, uint32_t* value, std::vector<uint32_t> steps, std::function<std::string(uint32_t)> show,
          const char* help);
// 0, 1, 2 ... named; stops at the ends (two names: flips)
Row Choice(const char* label, uint32_t* value, std::vector<const char*> names, const char* help);
// LOCAL (PON): a number from..to by step, drawn as a slider, shown with unit ("%", " nits")
Row Slider(const char* label, uint32_t* value, uint32_t from, uint32_t to, uint32_t by, const char* unit, const char* help);
Row Info(const char* label, std::function<std::string()> show, const char* help);
Row Action(const char* label, const char* caption, std::function<void()> run, const char* help);
// LOCAL (PON): a key binding; show gives the key's name
Row Bind(const char* label, std::function<std::string()> show, std::function<void(int)> set, const char* help);
Row Soon(const char* label, const char* gloss, const char* help);  // LOCAL (PON)
std::vector<uint32_t> Range(uint32_t from, uint32_t to, uint32_t by);
std::string Percent(uint32_t v);

void AddRow(const char* page, Row row);
// called each frame with fix false (collect short notes for the player, change nothing) and once on Save and Play
// with fix true (also correct what is invalid)
void AddValidator(std::function<void(bool fix, std::vector<std::string>& notes)> check);
// called by RESET TO DEFAULTS, after the built in defaults
void AddResetter(std::function<void()> reset);

struct RegisterRow {
    RegisterRow(const char* page, Row row) { AddRow(page, std::move(row)); }
};

}  // namespace app::launcher

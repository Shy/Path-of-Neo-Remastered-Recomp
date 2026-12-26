// LOCAL (PON) agent/skip: Options (Start) skips cutscenes and films (skip.cpp).
#pragma once
#include <cstdint>

namespace input { struct Pad; }

// keyboard.cpp: the key bound to the pad's Start ("" if none)
const char* PonStartKeyName();

namespace pon_skip {
void Pad(int port, input::Pad& pad);                 // last in the pad chain: sees what the game would read
void FrameEnd();                                     // every frame end, game thread (hooks.cpp)
void Ui();                                           // the hint and the cover
bool Turbo();                                        // a scene is being run through
}  // namespace pon_skip

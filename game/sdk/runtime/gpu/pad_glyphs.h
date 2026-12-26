// LOCAL (PON): button prompts that follow the connected controller (research/prompts.md).
// The game draws every button prompt (tutorial tips, HUD hints, QTE prompts, menus) from one 32x32 texture per Xbox button
// (X_A_Green_button.tga, X_Left_trigger.tga ... in wad1.dfu), and its text names the button with a control character
// that picks one of those textures, through the player's control scheme. So swapping the textures at bind time is enough:
// the texture pack path (texturedumper) asks here for each texture's key, and a known Xbox button texture gets a
// PlayStation or Nintendo picture drawn in code (no Sony or Nintendo art is used) when such a pad is in use.
#pragma once
#include <cstdint>
#include <vector>

namespace gpu::padglyphs {

// 0 Xbox (the game's own pictures), 1 PlayStation 4 (Share), 2 PlayStation 5 (Create), 3 Nintendo
enum Style : int { kXbox = 0, kPs4 = 1, kPs5 = 2, kNintendo = 3, kKeyboard = 4 };  // kKeyboard: only player 2 (local co-op)

// render thread, once a frame: looks at the setting and the pad on port 1 (four times a second); true when the style
// changed, so every texture must look up its key again
bool Update();
// a style other than the game's own is active
bool Active();
int CurrentStyle();
// the key a texture is drawn by: one of ours for a known button texture while a style is active, else key
uint64_t Remap(uint64_t key);
// one of our keys: its picture, BGRA8 straight alpha, size x size, level 0 only
bool Render(uint64_t key, std::vector<uint8_t>& bgra, uint32_t& size);
bool Ours(uint64_t key);
// LOCAL (PON) agent/split60: the picture player 2's HUD draws for a texture (its name = the key it has for player 1): 0 the same, 1 the
// game's own, else one of our keys
uint64_t ForPlayer2(uint64_t name);
// LOCAL (PON) agent/coopsweep: the picture a tip both players read draws: 0 the same, else one of our keys (both devices)
uint64_t ForBoth(uint64_t name);

// the glyph a game texture stands for, -1 none (tests and the sheet)
int GlyphOfKey(uint64_t game_key);
// draws glyph g (Glyph below) in a style (tests, the sheet)
void Draw(int glyph, int style, uint8_t* bgra, int size);

enum Glyph : int {
    kA, kB, kX, kY, kWhite, kBlack, kLT, kRT, kBack, kStart, kDpad, kDpadUp, kDpadDown, kDpadLR, kGlyphCount
};

}  // namespace gpu::padglyphs

// LOCAL (PON): settings key button_prompts: 0 Auto (the pad in use), 1 Xbox, 2 PlayStation, 3 Nintendo
extern uint32_t pon_button_prompts;

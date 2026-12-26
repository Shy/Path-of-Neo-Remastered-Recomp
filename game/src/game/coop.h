// LOCAL (PON): co-op player 2 (agent/p2). Interface agreed in research/coop_plan.md 2.1 (agent/coop).
#pragma once
#include <cstdint>

struct X86Context;

namespace coop {
constexpr int kMaxPlayers = 2;
// guest address of player i's character (0 = none); i = 0 is Neo ([[0x2EEC54]+0x144]), i = 1 the actor pad 2 drives
uint32_t PlayerEntity(int i);
uint32_t RealP1();  // LOCAL (PON): player 1 also while the game sees player 2 as THE player (her passes), where PlayerEntity(0) is her
// the game's per-player input command (0x2EED68 + i * 0x134; built each logic tick from the player's control block)
inline uint32_t InputCommand(int i) { return 0x2EED68u + uint32_t(i) * 0x134u; }
// the control block (pad state after the game's dead zone / slots) that feeds player i: [0x310188 + i * 4]
uint32_t ControlBlock(int i);
bool Active();          // a player 2 actor is chosen and driven
int Context();          // whose code is running now (0/1), for hooked "get player" readers (not used yet)
void SetContext(int i);
bool CutsceneMode();     // the game's own cutscene mode is on, or ended less than half a second ago (same on both PCs online)
bool P2Hud();            // player 2 has the game's own HUD in her half (PON_P2_HUD=0: the old panel)
}  // namespace coop

// cam2.cpp: player 2's own camera. Enter / Leave around everything the game does with her as THE player (nesting counts).
namespace cam2 {
void Enter();
void Leave();
bool Ready();
bool Apply(uint32_t view);  // her matrix, eye and field of view into this view object
bool Eye(float* xyz);
bool Matrix(float* m16);  // test (PON_YAWLOG)
void Snap(X86Context& ctx);
}  // namespace cam2

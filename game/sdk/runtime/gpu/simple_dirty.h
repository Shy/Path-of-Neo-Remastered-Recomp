#pragma once
#include <array>
#include <cstdint>

// State::simple pieces the title wrote since the render thread was last sent them, a bit per 16 states (64 bytes), so
// the 8 KB of them is not compared every draw. Only a Direct3D layer that marks every write sets g_simple_tracked; a
// title's own copy that does not mark keeps the whole compare.
namespace gpu {

constexpr uint32_t kSimplePiece = 16;
inline std::array<uint64_t, 2> g_simple_dirty = {~0ull, ~0ull};
inline bool g_simple_tracked = false;

inline void MarkSimple(uint32_t index) {
    uint32_t piece = index / kSimplePiece;
    g_simple_dirty[piece / 64] |= 1ull << (piece % 64);
}

inline void MarkAllSimple() { g_simple_dirty = {~0ull, ~0ull}; }

// LOCAL (PON) agent/opt: the same for State::vsc (192 registers, a bit per 4 registers = 64 bytes): ~2000 draws a frame
// compared its 3 KB each. d3d8.cpp marks every write; PON_VSC_VERIFY=1 compares anyway and logs a piece it missed.
inline uint64_t g_vsc_dirty = ~0ull;
inline bool g_vsc_tracked = false;
inline void MarkVsc(uint32_t reg, uint32_t count = 1) {
    for (uint32_t r = reg; r < reg + count && r < 192; r += 4 - (r & 3)) g_vsc_dirty |= 1ull << (r / 4);
}
inline void MarkAllVsc() { g_vsc_dirty = ~0ull; }

}  // namespace gpu

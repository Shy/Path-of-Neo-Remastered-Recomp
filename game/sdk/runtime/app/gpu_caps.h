// LOCAL (PON): what the graphics card can do for DLSS / FSR, for the launcher and the settings without starting the
// renderer. The game writes gpu_caps.txt beside the exe once Streamline has answered (gpu/streamline.cpp SaveCaps); the
// launcher reads it. Without the file (the game never ran on this PC) a cheap DXGI guess from the adapter's name is used.
#pragma once
#include <cstdint>
#include <string>

namespace app {

struct GpuCaps {
    std::string adapter;      // "NVIDIA GeForce RTX 5080"
    uint32_t vendor = 0;      // PCI vendor: 0x10DE NVIDIA, 0x1002 AMD, 0x8086 Intel
    bool dlss = false;        // DLSS Super Resolution / DLAA (RTX 20 and later)
    bool dlssg = false;       // DLSS Frame Generation (RTX 40 and later)
    uint32_t fg_max = 0;      // generated frames per real one (1 = 2x ... 5 = 6x); 0 unknown
    bool fg_dynamic = false;  // dynamic multi frame generation
    bool reflex = false;
    std::string ngx;          // DLSS (NGX) version, "310.9.16"
    std::string dlssg_ngx;    // DLSS-G (NGX) version
    bool from_game = false;   // false: guessed from the adapter's name
    bool Nvidia() const { return vendor == 0x10DE; }
};

const GpuCaps& Caps();            // read once (file, else guess)
void WriteCaps(const GpuCaps& c);  // the game: gpu_caps.txt beside the exe

}  // namespace app

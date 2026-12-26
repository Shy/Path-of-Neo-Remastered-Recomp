// LOCAL (PON) agent/perflow: graphics presets for every kind of PC (Low / Medium / High / Ultra) and Auto, which looks at
// the graphics card (vendor, model, video memory) and the processor (cores) on the first run and picks the preset that
// holds 60 fps there. Measurements and the reasoning behind each value: research\perflow_status.md.
//
// settings.toml keys (all written by the game, read by the launcher and the H menu):
//   graphics_preset = "auto"     # auto | low | medium | high | ultra | custom (custom: the player changed a row since)
//   auto_hardware = "..."        # the PC Auto last chose for; Auto chooses again only when this changes (new card)
//   hd_texture_max = 0           # HD pack images larger than this many pixels on a side load smaller (0 = full size)
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace app::perf {

enum Preset : uint32_t { kCustom = 0, kLow = 1, kMedium = 2, kHigh = 3, kUltra = 4, kAuto = 5, kPresets = 6 };
extern const char* const kPresetKeys[kPresets];   // "custom", "low", ... as in settings.toml
extern const char* const kPresetNames[kPresets];  // "Custom", "Low", ... for the launcher and the H menu

// what Auto looks at
struct Hardware {
    std::string gpu;              // "NVIDIA GeForce GTX 1050"
    uint32_t vendor = 0;          // PCI vendor: 0x10DE NVIDIA, 0x1002 AMD, 0x8086 Intel
    uint32_t device = 0;          // PCI device id
    uint64_t vram_mb = 0;         // dedicated video memory
    uint64_t shared_mb = 0;       // shared system memory the GPU may use
    bool integrated = false;      // an iGPU / APU (little or no dedicated memory)
    uint32_t cores = 0;           // physical processor cores
    uint32_t threads = 0;         // logical processors
    uint64_t ram_mb = 0;          // system memory
    std::string Signature() const;  // "10DE:2C02:16303:8:16": what auto_hardware stores
};
Hardware Detect();  // the adapter the renderer takes first (high performance), cached

// the GPU's rough class from its name and memory: 0 integrated / very weak, 1 entry (GTX 1050, RX 560, Steam Deck),
// 2 mid (GTX 1060-1660, RX 580-5600), 3 upper (RTX 2060-3070, RX 6600-6800), 4 high end (RTX 3080+, 40, 50, RX 7800+)
uint32_t GpuTier(const Hardware& h);
// the preset Auto picks for this PC, and the reason in one line ("GeForce GTX 1050 (2 GB), 4 cores: Low")
Preset Pick(const Hardware& h, std::string* why = nullptr);

// the stored setting (graphics_preset), and the one in effect (Auto resolved to what it picked)
uint32_t& Setting();
Preset Effective();
uint32_t& HdTextureMax();  // hd_texture_max (0 = full size)

// sets every row the preset owns (render resolution, upscaler, texture filtering, HD textures and their size, effects,
// depth of field). Auto: picks first. Does not save.
void Apply(Preset p);
// the rows (launcher labels) that differ from what preset p sets; empty: the settings are exactly that preset
std::vector<std::string> Differences(Preset p);
// what the launcher / H menu show beside "Graphics preset": "Auto (Medium)", "Low", "Custom"
std::string Describe();

// settings.cpp: after the file is read (table null: no settings file yet, the first run) and when it is written
void OnLoad(const void* toml_table);
void OnSave(void* toml_table);

}  // namespace app::perf

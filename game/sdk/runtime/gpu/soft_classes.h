// LOCAL (PON): soft particle fade classes by texture name (the HD pack / textures\index.csv hash of stage 0).
// Generated from textures\index.csv: names with fog = long fade; splash, drops, puddles, rain, ripples, water foam = short.
// Everything else on the particle draw class is smoke/steam (medium); additive cards are glows (short). research\fx_change_plan.md M2
#pragma once
#include <cstdint>
namespace gpu {
inline constexpr uint64_t kSoftFogNames[] = {
    0x2622a96b97ceaea1ull,  // laser_fog_a.tga
    0x8faf2d97b5285902ull,  // SS_TunnelFog.tga
    0xcc1a0f6ddb86390eull,  // TS2_TunnelFog_b1.tga
    0x2f8131418c0b9761ull,  // B7CT_FogLayer.tga
    0x15cbf641a5b6d879ull,  // fog_a.tga
    0xb93902e72b82f8e1ull,  // MEGA_DarkFog.tga
};
inline constexpr uint64_t kSoftShortNames[] = {
    0x015a6fd70b838f73ull,  // ROOF_Puddle.tga
    0x0dbc16a358478e7aull,  // splash_a.tga
    0x15f0026966469a48ull,  // bansheeripple_b.tga
    0x36c5d0685504f4f4ull,  // waterripples_a.tga
    0x4517911756685124ull,  // splash_c.tga
    0x4a27164c82258e74ull,  // rainsplattera.tga
    0x5c2ae85a20408aebull,  // csplash01.tga
    0x5c62f05c7eb996e2ull,  // wtr_splash_1.tga
    0x5f518c296f17f4a2ull,  // ROOF_Puddle_Edge.tga
    0x6c03ad890d8ddbe5ull,  // raina.tga
    0x7459bb46ce4d9bdfull,  // wtr_whisp_styl.tga
    0x77b84dc282aa6120ull,  // waterdropleta.tga
    0x79f14819e61b5ce0ull,  // wtr_wake_2.tga
    0x91e4421e919a8229ull,  // raindrops.tga
    0x99a71025f1184ab0ull,  // waterdrop.tga
    0xad3180bfeb1b640cull,  // splashbullet.tga
    0xb66e319d90fd0590ull,  // wtr_foam2.tga
    0xc59691667fccfd2eull,  // splash_a.tga
    0xdb4a960b91354ea7ull,  // AI_RainSheetClouds.tga
    0xdca3b852d28e9eafull,  // fastdraw_rain.tga
    0xdd2174082d590315ull,  // waterdropletb.tga
    0xf5569037cbeb5eacull,  // rainsplatterasmall.tga
    0xf7188a486cc91a7bull,  // rainb.tga
    0xf884c21721796cc1ull,  // ripplea04.tga
    0xf8bc961d46b8e7cbull,  // splash_c_dupe.tga
    0x0d5d1026cbdd476eull,  // waterdrop_a.tga
    0xb453f48a3493f752ull,  // lavasplash_a.tga
    0xb58c711d4d74a781ull,  // ripplea02_add.tga
    0xe44ab0a13dc9799full,  // cpuddlea01.tga
    0x036ec41d87ef0d5full,  // splash_c.tga
    0x4b16880937e71020ull,  // splash_g.tga
    0x65a577a69b2ebb3aull,  // ripplea06.tga
    0x705c5ff2c42a0910ull,  // ripplea08_add.tga
    0x802e4e3fc8f49653ull,  // waterdrop.tga
    0xba3273a87028c9a3ull,  // ripplea07_add.tga
    0xbaf067c9ab52e59cull,  // splash_f.tga
    0xdf61be5de503f81bull,  // splash_b.tga
    0xeb93985ff60b9ef9ull,  // splash_a.tga
    0xf5785cf5bd8029dbull,  // waterdropletb.tga
};
}  // namespace gpu

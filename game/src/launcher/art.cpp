// The launcher's own pictures and fonts, built into the executable (#embed). Pictures: original drawings made by
// make_art.html (scripts/make_launcher_art.py), no game images. Fonts (SIL Open Font License 1.1, unmodified): Barlow and
// Barlow Condensed (fonts/OFL_Barlow.txt), IBM Plex Mono (fonts/OFL_IBMPlexMono.txt), Playfair Display, the variable font
// at its default weight (fonts/OFL_PlayfairDisplay.txt). The game's own pictures are never here: the launcher reads them
// from the player's copy at run time (sdk/runtime/app/launcher_gameart.cpp).
#include <cstddef>

#pragma clang diagnostic ignored "-Wc23-extensions"

namespace app::launcher {
struct Blob {
    const char* name;
    const unsigned char* data;
    size_t size;
};
}  // namespace app::launcher

namespace {
const unsigned char k_bg_16x9_jpg[] = {
#embed "art/bg_16x9.jpg"
};
const unsigned char k_bg_21x9_jpg[] = {
#embed "art/bg_21x9.jpg"
};
const unsigned char k_bg_32x9_jpg[] = {
#embed "art/bg_32x9.jpg"
};
const unsigned char k_bg_paused_jpg[] = {
#embed "art/bg_paused.jpg"
};
const unsigned char k_dp_16x9_jpg[] = {
#embed "art/dp_16x9.jpg"
};
const unsigned char k_dp_21x9_jpg[] = {
#embed "art/dp_21x9.jpg"
};
const unsigned char k_dp_32x9_jpg[] = {
#embed "art/dp_32x9.jpg"
};
const unsigned char k_pv_aa0_jpg[] = {
#embed "art/pv_aa0.jpg"
};
const unsigned char k_pv_ao0_jpg[] = {
#embed "art/pv_ao0.jpg"
};
const unsigned char k_pv_bloom0_jpg[] = {
#embed "art/pv_bloom0.jpg"
};
const unsigned char k_pv_bloom2_jpg[] = {
#embed "art/pv_bloom2.jpg"
};
const unsigned char k_pv_bloom3_jpg[] = {
#embed "art/pv_bloom3.jpg"
};
const unsigned char k_pv_dof1_jpg[] = {
#embed "art/pv_dof1.jpg"
};
const unsigned char k_pv_dof2_jpg[] = {
#embed "art/pv_dof2.jpg"
};
const unsigned char k_pv_dof3_jpg[] = {
#embed "art/pv_dof3.jpg"
};
const unsigned char k_pv_filter0_jpg[] = {
#embed "art/pv_filter0.jpg"
};
const unsigned char k_pv_plain_jpg[] = {
#embed "art/pv_plain.jpg"
};
const unsigned char k_pv_red_jpg[] = {
#embed "art/pv_red.jpg"
};
const unsigned char k_pv_res1_jpg[] = {
#embed "art/pv_res1.jpg"
};
const unsigned char k_pv_res2_jpg[] = {
#embed "art/pv_res2.jpg"
};
const unsigned char k_pv_res3_jpg[] = {
#embed "art/pv_res3.jpg"
};
const unsigned char k_pv_soft_jpg[] = {
#embed "art/pv_soft.jpg"
};
const unsigned char k_pv_tex0_jpg[] = {
#embed "art/pv_tex0.jpg"
};
const unsigned char k_Barlow_Regular_ttf[] = {
#embed "fonts/Barlow-Regular.ttf"
};
const unsigned char k_Barlow_SemiBold_ttf[] = {
#embed "fonts/Barlow-SemiBold.ttf"
};
const unsigned char k_Barlow_Bold_ttf[] = {
#embed "fonts/Barlow-Bold.ttf"
};
const unsigned char k_BarlowCondensed_ExtraBold_ttf[] = {
#embed "fonts/BarlowCondensed-ExtraBold.ttf"
};
const unsigned char k_BarlowCondensed_Bold_ttf[] = {
#embed "fonts/BarlowCondensed-Bold.ttf"
};
const unsigned char k_IBMPlexMono_Medium_ttf[] = {
#embed "fonts/IBMPlexMono-Medium.ttf"
};
const unsigned char k_PlayfairDisplay_ttf[] = {
#embed "fonts/PlayfairDisplay.ttf"
};
}  // namespace

namespace app::launcher {
extern const Blob kArt[] = {
    {"bg_16x9.jpg", k_bg_16x9_jpg, sizeof k_bg_16x9_jpg},
    {"bg_21x9.jpg", k_bg_21x9_jpg, sizeof k_bg_21x9_jpg},
    {"bg_32x9.jpg", k_bg_32x9_jpg, sizeof k_bg_32x9_jpg},
    {"bg_paused.jpg", k_bg_paused_jpg, sizeof k_bg_paused_jpg},
    {"dp_16x9.jpg", k_dp_16x9_jpg, sizeof k_dp_16x9_jpg},
    {"dp_21x9.jpg", k_dp_21x9_jpg, sizeof k_dp_21x9_jpg},
    {"dp_32x9.jpg", k_dp_32x9_jpg, sizeof k_dp_32x9_jpg},
    {"pv_aa0.jpg", k_pv_aa0_jpg, sizeof k_pv_aa0_jpg},
    {"pv_ao0.jpg", k_pv_ao0_jpg, sizeof k_pv_ao0_jpg},
    {"pv_bloom0.jpg", k_pv_bloom0_jpg, sizeof k_pv_bloom0_jpg},
    {"pv_bloom2.jpg", k_pv_bloom2_jpg, sizeof k_pv_bloom2_jpg},
    {"pv_bloom3.jpg", k_pv_bloom3_jpg, sizeof k_pv_bloom3_jpg},
    {"pv_dof1.jpg", k_pv_dof1_jpg, sizeof k_pv_dof1_jpg},
    {"pv_dof2.jpg", k_pv_dof2_jpg, sizeof k_pv_dof2_jpg},
    {"pv_dof3.jpg", k_pv_dof3_jpg, sizeof k_pv_dof3_jpg},
    {"pv_filter0.jpg", k_pv_filter0_jpg, sizeof k_pv_filter0_jpg},
    {"pv_plain.jpg", k_pv_plain_jpg, sizeof k_pv_plain_jpg},
    {"pv_red.jpg", k_pv_red_jpg, sizeof k_pv_red_jpg},
    {"pv_res1.jpg", k_pv_res1_jpg, sizeof k_pv_res1_jpg},
    {"pv_res2.jpg", k_pv_res2_jpg, sizeof k_pv_res2_jpg},
    {"pv_res3.jpg", k_pv_res3_jpg, sizeof k_pv_res3_jpg},
    {"pv_soft.jpg", k_pv_soft_jpg, sizeof k_pv_soft_jpg},
    {"pv_tex0.jpg", k_pv_tex0_jpg, sizeof k_pv_tex0_jpg},
    {"Barlow-Regular.ttf", k_Barlow_Regular_ttf, sizeof k_Barlow_Regular_ttf},
    {"Barlow-SemiBold.ttf", k_Barlow_SemiBold_ttf, sizeof k_Barlow_SemiBold_ttf},
    {"Barlow-Bold.ttf", k_Barlow_Bold_ttf, sizeof k_Barlow_Bold_ttf},
    {"BarlowCondensed-ExtraBold.ttf", k_BarlowCondensed_ExtraBold_ttf, sizeof k_BarlowCondensed_ExtraBold_ttf},
    {"BarlowCondensed-Bold.ttf", k_BarlowCondensed_Bold_ttf, sizeof k_BarlowCondensed_Bold_ttf},
    {"IBMPlexMono-Medium.ttf", k_IBMPlexMono_Medium_ttf, sizeof k_IBMPlexMono_Medium_ttf},
    {"PlayfairDisplay.ttf", k_PlayfairDisplay_ttf, sizeof k_PlayfairDisplay_ttf},
};
extern const size_t kArtCount = sizeof kArt / sizeof kArt[0];
}  // namespace app::launcher

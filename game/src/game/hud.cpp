// LOCAL (PON): HUD opacity (setting hud_opacity, percent). The HUD is Louie overlays, each a LouieFile subclass with
// its own vtable (RTTI): CHealthBarOverlay 0x29E464, CWeaponSelectorOverlay 0x29E518, CNPCHealthBarOverlay 0x29E53C,
// CReticleOverlay 0x29E560, CFocusBarOverlay 0x29E584. Subtitles, prompts, the pause menu and films are other classes
// and stay as they are.
//
// 0x148589 (thiscall on the viewport: object, file, parent, ...) takes one render object of a file. Text (type 3) is
// drawn there at once (0x1481e8 -> 0x147023), reading its colour through 0x145F36 (GetColor: float* r, g, b, a from the
// packed colour at +0x38). Every other type is copied into a pool (0x148159) and the copy, returned in eax, is queued
// and turned into vertices later (GetColor from 0x144A89 inside 0x1454BC); its packed colour at +0x38 is 0xRRGGBBAA
// (0x10FEA4). So: text has the alpha GetColor gives scaled while it draws, other objects have the copy's alpha byte
// scaled once. The copy is made again from the object every frame, so nothing builds up. 0x1481f9 multiplies a
// parent's alpha into a child's copy; logged at 50 % (PON_HUD_LOG, removed) the bar fills' copies still held alpha FF
// before the scaling, so nothing was scaled twice, and the fills measured at about half strength.
// The old version scaled GetColor for every object while 0x148589 ran: that only reached text and the parent colour
// reads in 0x1481f9, so frames and portraits never faded and the fills (children) went at the square of the setting.
#include <algorithm>
#include <cstring>

#include "app/app.h"
#include "common/features.h"
#include "xdk/hle.h"

namespace {
bool g_hud = false;  // the title's render thread only

bool IsHud(uint32_t file) {
    if (!file) return false;
    switch (kernel::R32(file)) {
        case 0x29E464: case 0x29E518: case 0x29E53C: case 0x29E560: case 0x29E584: return true;
        default: return false;
    }
}
}  // namespace

static float HudScale() { return app::ArtHideHud() ? 0.0f : float(std::min<uint32_t>(features::Cfg().hud_opacity, 100)) / 100.0f; }

X86_EXTERN_FUNC(__imp__sub_00148589);
X86_FUNC(sub_00148589) {
    const bool was = g_hud;
    const uint32_t obj = kernel::R32(ctx.esp + 4);
    const bool hud_file = IsHud(kernel::R32(ctx.esp + 8));
    if (hud_file) app::NoteHudDrawn();  // LOCAL (PON): launcher previews wait for the HUD (the player has control)
    const bool hud = (features::Cfg().hud_opacity < 100 || app::ArtHideHud()) && hud_file;  // ArtHideHud: launcher art
    g_hud = hud && obj && kernel::R32(obj + 0x14) == 3;  // text: drawn inside this call
    __imp__sub_00148589(ctx, base);
    g_hud = was;
    if (hud && ctx.eax) {  // the queued copy
        const uint32_t c = kernel::R32(ctx.eax + 0x38);
        const uint32_t a = std::min<uint32_t>(uint32_t(float(c & 0xFF) * HudScale() + 0.5f), 255);
        kernel::W32(ctx.eax + 0x38, (c & 0xFFFFFF00u) | a);
    }
}

X86_EXTERN_FUNC(__imp__sub_00145F36);
X86_FUNC(sub_00145F36) {
    const uint32_t a = kernel::R32(ctx.esp + 16);  // float* alpha, the fourth argument
    __imp__sub_00145F36(ctx, base);
    if (!g_hud || !a) return;
    uint32_t v = kernel::R32(a);
    float f;
    std::memcpy(&f, &v, 4);
    f *= HudScale();
    std::memcpy(&v, &f, 4);
    kernel::W32(a, v);
}

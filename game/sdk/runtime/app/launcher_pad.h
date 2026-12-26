// LOCAL (PON): the Controls page's controller, drawn in code (our own shapes; no photos, logos or anyone's art): a
// DualSense-like layout for PlayStation pads, an Xbox-like one for the others (Nintendo letters for a Switch pad). Every
// input lights on its own, the triggers show how far they are pulled, and the labels say what the game does with each
// button under the chosen button layout. Vector shapes, so it is sharp at any window size.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

#include <imgui.h>

#include "core/input.h"

namespace app::padart {

struct View {
    ImDrawList* dl;
    float ox, oy, k;       // screen pixels of the drawing's origin (middle of the pad's top), pixels per drawing unit
    ImFont* bold;          // label fonts
    ImFont* text;
    int style;             // 0 Xbox, 1 PlayStation, 2 Nintendo
    bool modern;           // button layout
    bool edge;             // a DualSense Edge: its back buttons and Fn keys are drawn
    uint32_t extras;       // input::Extras bits
    ImVec2 P(float x, float y) const { return {ox + x * k, oy + y * k}; }
};

namespace detail {
inline ImU32 C(uint32_t rgb, int a = 255) { return IM_COL32((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255, a); }
constexpr uint32_t kRim = 0x4C7A64, kRimHot = 0x7DFFC0, kShell = 0x1B2721, kShellTop = 0x35473D, kShellLow = 0x0D1511,
                   kKey = 0x0A100D, kKeyTop = 0x2B3A32, kOn = 0x3CF08C, kMint = 0xBFFFD6, kDim = 0x7E9C8D, kInk = 0x04140B;

// vertices from v0 on: top colour to bottom colour (the anti-aliased fringe stays clear)
inline void VGrad(ImDrawList* dl, int v0, float y0, float y1, ImU32 top, ImU32 bot) {
    for (int i = v0; i < dl->VtxBuffer.Size; i++) {
        ImDrawVert& v = dl->VtxBuffer[i];
        const float t = std::clamp((v.pos.y - y0) / std::max(1.0f, y1 - y0), 0.0f, 1.0f);
        const uint32_t a = v.col >> IM_COL32_A_SHIFT;
        ImU32 out = a << IM_COL32_A_SHIFT;
        for (int sh = 0; sh < 24; sh += 8) {
            const float p = float((top >> sh) & 255), q = float((bot >> sh) & 255);
            out |= ImU32(p + (q - p) * t + 0.5f) << sh;
        }
        v.col = out;
    }
}
struct Cubic { float x1, y1, x2, y2, x, y; };
// a closed shape that is mirror-symmetric: the right half as cubic curves from (0, top) to (0, bottom)
template <int N>
inline void HalfPath(const View& v, float top, const Cubic (&c)[N], float grow) {
    const float s = 1.0f + grow;
    auto Q = [&](float x, float y) { return v.P(x * s, y + (y - 190) * grow); };
    ImDrawList* dl = v.dl;
    dl->PathLineTo(Q(0, top));
    for (const Cubic& q : c) dl->PathBezierCubicCurveTo(Q(q.x1, q.y1), Q(q.x2, q.y2), Q(q.x, q.y), 28);
    for (int i = N - 1; i >= 0; i--) {  // the left half: the same curves backwards, mirrored
        const float px = i ? c[i - 1].x : 0, py = i ? c[i - 1].y : top;
        dl->PathBezierCubicCurveTo(Q(-c[i].x2, c[i].y2), Q(-c[i].x1, c[i].y1), Q(-px, py), 28);
    }
    dl->_Path.Size--;  // the last point is the first one again
}
template <int N>
inline void Body(const View& v, float top, const Cubic (&c)[N], float bottom) {
    ImDrawList* dl = v.dl;
    HalfPath(v, top, c, 0.035f);  // a soft shadow round it
    dl->PathFillConcave(C(0x000000, 110));
    const int v0 = dl->VtxBuffer.Size;
    HalfPath(v, top, c, 0.0f);
    dl->PathFillConcave(C(kShell));
    VGrad(dl, v0, v.P(0, top).y, v.P(0, bottom).y, C(kShellTop), C(kShellLow));
    HalfPath(v, top, c, 0.0f);
    dl->PathStroke(C(kRim), ImDrawFlags_Closed, 2.2f * v.k);
}
// a rounded key: dark, lit green when held
inline void Key(const View& v, float x0, float y0, float x1, float y1, float r, bool on, ImDrawFlags round = 0) {
    ImDrawList* dl = v.dl;
    if (on) dl->AddRectFilled(v.P(x0 - 5, y0 - 5), v.P(x1 + 5, y1 + 5), C(kOn, 60), (r + 5) * v.k, round);
    const int v0 = dl->VtxBuffer.Size;
    dl->AddRectFilled(v.P(x0, y0), v.P(x1, y1), C(on ? kOn : kKeyTop), r * v.k, round);
    VGrad(dl, v0, v.P(0, y0).y, v.P(0, y1).y, C(on ? 0x8CFFC0 : kKeyTop), C(on ? 0x22B863 : kKey));
    dl->AddRect(v.P(x0, y0), v.P(x1, y1), C(on ? kRimHot : kRim), r * v.k, round, 1.6f * v.k);
}
inline void Round(const View& v, float x, float y, float r, bool on) {
    ImDrawList* dl = v.dl;
    if (on) dl->AddCircleFilled(v.P(x, y), (r + 6) * v.k, C(kOn, 60), 48);
    dl->AddCircleFilled(v.P(x, y + 2), (r + 2) * v.k, C(0x000000, 120), 48);
    const int v0 = dl->VtxBuffer.Size;
    dl->AddCircleFilled(v.P(x, y), r * v.k, C(on ? kOn : kKeyTop), 48);
    VGrad(dl, v0, v.P(x, y - r).y, v.P(x, y + r).y, C(on ? 0x8CFFC0 : kKeyTop), C(on ? 0x22B863 : kKey));
    dl->AddCircle(v.P(x, y), r * v.k, C(on ? kRimHot : kRim), 48, 1.6f * v.k);
}
inline void Stick(const View& v, float x, float y, int16_t ax, int16_t ay, bool click) {
    ImDrawList* dl = v.dl;
    dl->AddCircleFilled(v.P(x, y), 49 * v.k, C(0x040806), 56);
    dl->AddCircle(v.P(x, y), 49 * v.k, C(kRim), 56, 1.6f * v.k);
    const float cx = x + ax / 32767.0f * 13, cy = y - ay / 32767.0f * 13;
    const bool moved = std::abs(int(ax)) > 6000 || std::abs(int(ay)) > 6000;
    Round(v, cx, cy, 36, click);
    dl->AddCircle(v.P(cx, cy), 25 * v.k, click ? C(kInk, 120) : C(moved ? kOn : 0x1A2620), 48, (moved ? 3.0f : 2.0f) * v.k);
}
inline void DPad(const View& v, float x, float y, uint16_t b, bool split) {
    // four separate arms; split = the PlayStation's four keys, else a cross in one dish
    if (!split) v.dl->AddCircleFilled(v.P(x, y), 58 * v.k, C(0x070C0A), 56);
    const float a = 16, l = 50, g = split ? 7.0f : 0.0f;
    Key(v, x - a, y - l, x + a, y - a - g, 7, b & 1, ImDrawFlags_RoundCornersTop);
    Key(v, x - a, y + a + g, x + a, y + l, 7, b & 2, ImDrawFlags_RoundCornersBottom);
    Key(v, x - l, y - a, x - a - g, y + a, 7, b & 4, ImDrawFlags_RoundCornersLeft);
    Key(v, x + a + g, y - a, x + l, y + a, 7, b & 8, ImDrawFlags_RoundCornersRight);
    if (!split) v.dl->AddRectFilled(v.P(x - a, y - a), v.P(x + a, y + a), C(kKey));
    const ImU32 m = C(kDim);
    auto tri = [&](float tx, float ty, float dx, float dy) {
        v.dl->AddTriangleFilled(v.P(tx + dx * 7, ty + dy * 7), v.P(tx - dy * 6, ty + dx * 6), v.P(tx + dy * 6, ty - dx * 6), m);
    };
    if (!(b & 1)) tri(x, y - 35, 0, -1);
    if (!(b & 2)) tri(x, y + 35, 0, 1);
    if (!(b & 4)) tri(x - 35, y, -1, 0);
    if (!(b & 8)) tri(x + 35, y, 1, 0);
}
// a face button's mark: 0 bottom, 1 right, 2 left, 3 top (the pad's A B X Y)
inline void Mark(const View& v, ImVec2 m, float u, int i, bool lit) {
    ImDrawList* dl = v.dl;
    if (v.style == 1) {
        const ImU32 pc[4] = {C(0x8DB6FF), C(0xFF8C93), C(0xF2A6E0), C(0x6FE3C8)};
        const ImU32 col = lit ? C(kInk) : pc[i];
        const float g = 9.0f * u, th = 2.6f * u;
        if (i == 0) dl->AddLine({m.x - g, m.y - g}, {m.x + g, m.y + g}, col, th), dl->AddLine({m.x - g, m.y + g}, {m.x + g, m.y - g}, col, th);
        else if (i == 1) dl->AddCircle(m, g * 1.1f, col, 32, th);
        else if (i == 2) dl->AddRect({m.x - g, m.y - g}, {m.x + g, m.y + g}, col, 0, 0, th);
        else dl->AddTriangle({m.x, m.y - g * 1.2f}, {m.x + g * 1.15f, m.y + g * 0.8f}, {m.x - g * 1.15f, m.y + g * 0.8f}, col, th);
        return;
    }
    const bool nin = v.style == 2;
    const char* xl[4] = {nin ? "B" : "A", nin ? "A" : "B", nin ? "Y" : "X", nin ? "X" : "Y"};
    const ImU32 xc[4] = {nin ? C(0xE6E6E6) : C(0x7BE07F), nin ? C(0xE6E6E6) : C(0xFF8078), nin ? C(0xE6E6E6) : C(0x6FA8FF),
                         nin ? C(0xE6E6E6) : C(0xFFD54D)};
    const float size = 26 * u;
    const ImVec2 t = v.bold->CalcTextSizeA(size, FLT_MAX, 0, xl[i]);
    dl->AddText(v.bold, size, {m.x - t.x / 2, m.y - t.y / 2}, lit ? C(kInk) : xc[i], xl[i]);
}
inline void Text(const View& v, ImFont* f, float size, float x, float y, ImU32 col, const char* s, int align = 0) {
    const float px = size * v.k;
    const ImVec2 t = f->CalcTextSizeA(px, FLT_MAX, 0, s);
    ImVec2 p = v.P(x, y);
    p.x -= align == 1 ? t.x / 2 : align == 2 ? t.x : 0;
    p.y -= t.y / 2;
    v.dl->AddText(f, px, {std::round(p.x), std::round(p.y)}, col, s);
}
// one line of the legend: the button's name in a little cap, then what the game does with it
inline void Label(const View& v, float x, float y, bool right, const char* name, const char* does, bool on, int face = -1) {
    const float w = 76, h = 36, cx = right ? x : x - w;
    Key(v, cx, y - h / 2, cx + w, y + h / 2, 9, on);
    if (face >= 0) Mark(v, v.P(cx + w / 2, y), v.k * 0.92f, face, on);
    else Text(v, v.bold, 24, cx + w / 2, y, on ? C(kInk) : C(kMint), name, 1);
    Text(v, v.text, 26, right ? cx + w + 16 : cx - 16, y, on ? C(kOn) : C(0xE4F2EA), does, right ? 0 : 2);
}
}  // namespace detail

// the drawing's size in units: from -kHalfW to +kHalfW across, kTop to kBottom down
constexpr float kHalfW = 730, kTop = -68, kBottom = 472;

inline void DrawPad(const View& v, const input::Pad& p) {
    using namespace detail;
    ImDrawList* dl = v.dl;
    const bool ps = v.style == 1;
    const bool lt = p.analog[6] > 30, rt = p.analog[7] > 30, lb = p.analog[5] > 60, rb = p.analog[4] > 60;

    // triggers first (they sit behind the shell), filled from the bottom as far as they are pulled
    for (int side = 0; side < 2; side++) {
        const float sgn = side ? 1.0f : -1.0f, cx = sgn * 196, pull = p.analog[6 + side] / 255.0f;
        const float x0 = cx - 46, x1 = cx + 46, y0 = -62, y1 = 40;
        dl->AddRectFilled(v.P(x0, y0), v.P(x1, y1), C(kKey), 28 * v.k, ImDrawFlags_RoundCornersTop);
        if (pull > 0.01f) {
            dl->PushClipRect(v.P(x0 - 2, y1 - 28 - (y1 - 28 - y0) * pull), v.P(x1 + 2, y1), true);
            dl->AddRectFilled(v.P(x0, y0), v.P(x1, y1), C(kOn), 28 * v.k, ImDrawFlags_RoundCornersTop);
            dl->PopClipRect();
        }
        dl->AddRect(v.P(x0, y0), v.P(x1, y1), C(pull > 0.12f ? kRimHot : kRim), 28 * v.k, ImDrawFlags_RoundCornersTop, 1.8f * v.k);
        Text(v, v.bold, 24, cx, -40, pull > 0.55f ? C(kInk) : C(kMint), ps ? (side ? "R2" : "L2") : v.style == 2 ? (side ? "ZR" : "ZL") : (side ? "RT" : "LT"), 1);
        char pc[8];
        std::snprintf(pc, sizeof pc, "%d%%", int(pull * 100 + 0.5f));
        Text(v, v.text, 18, cx, -17, pull > 0.75f ? C(kInk) : C(kDim), pc, 1);
    }
    // the bumpers
    for (int side = 0; side < 2; side++) {
        const float sgn = side ? 1.0f : -1.0f, cx = sgn * 196;
        Key(v, cx - 62, 4, cx + 62, 44, 17, side ? rb : lb, ImDrawFlags_RoundCornersTop);
        Text(v, v.bold, 21, cx, 20, (side ? rb : lb) ? C(kInk) : C(kDim), ps ? (side ? "R1" : "L1") : v.style == 2 ? (side ? "R" : "L") : (side ? "RB" : "LB"), 1);
    }

    if (ps) {
        static const Cubic kBody[] = {{70, 30, 140, 27, 196, 32},    {262, 37, 296, 58, 312, 110},
                                      {338, 196, 364, 296, 356, 370}, {350, 428, 320, 458, 284, 450},
                                      {242, 440, 218, 372, 184, 320}, {164, 292, 146, 284, 112, 284},
                                      {80, 286, 40, 286, 0, 286}};
        Body(v, 30, kBody, 450);
    } else {
        static const Cubic kBody[] = {{40, 46, 90, 30, 172, 30},      {250, 30, 302, 62, 322, 128},
                                      {350, 218, 376, 316, 358, 386}, {344, 440, 296, 456, 264, 424},
                                      {232, 390, 204, 326, 160, 312}, {120, 302, 70, 306, 0, 306}};
        Body(v, 48, kBody, 446);
    }

    const bool guide = v.extras & 1, touch = v.extras & 2, misc = v.extras & 4;
    if (ps) {
        // touchpad, with the light strips beside it
        const int v0 = dl->VtxBuffer.Size;
        dl->AddRectFilled(v.P(-108, 40), v.P(108, 146), C(kKeyTop), 20 * v.k);
        VGrad(dl, v0, v.P(0, 40).y, v.P(0, 146).y, C(touch ? 0x8CFFC0 : 0x26352D), C(touch ? 0x22B863 : 0x131C17));
        dl->AddRect(v.P(-108, 40), v.P(108, 146), C(touch ? kRimHot : kRim), 20 * v.k, 0, 1.8f * v.k);
        for (float sgn : {-1.0f, 1.0f}) dl->AddBezierCubic(v.P(sgn * 116, 46), v.P(sgn * 120, 90), v.P(sgn * 112, 130), v.P(sgn * 100, 152), C(kOn, 170), 3.0f * v.k);
        // Create and Options
        Key(v, -150, 56, -132, 92, 9, p.buttons & 32);
        Key(v, 132, 56, 150, 92, 9, p.buttons & 16);
        DPad(v, -218, 146, p.buttons, true);
        const float bx = 218, by = 146;
        const float f[4][2] = {{bx, by + 45}, {bx + 45, by}, {bx - 45, by}, {bx, by - 45}};
        for (int i = 0; i < 4; i++) {
            Round(v, f[i][0], f[i][1], 24, p.analog[i] > 60);
            Mark(v, v.P(f[i][0], f[i][1]), v.k, i, p.analog[i] > 60);
        }
        Stick(v, -106, 224, p.lx, p.ly, p.buttons & 64);
        Stick(v, 106, 224, p.rx, p.ry, p.buttons & 128);
        Round(v, 0, 222, 17, guide);  // PS button: a plain ring, no logo
        dl->AddCircle(v.P(0, 222), 8 * v.k, C(guide ? kInk : kDim), 32, 2.0f * v.k);
        Key(v, -18, 252, 18, 263, 5, misc);  // mute
        for (int i = 0; i < 9; i++) dl->AddCircleFilled(v.P(-32.0f + i * 8, 174), 1.8f * v.k, C(kDim, 150), 8);  // speaker
    } else {
        Round(v, 0, 82, 27, guide);
        dl->AddCircle(v.P(0, 82), 13 * v.k, C(guide ? kInk : kOn), 32, 2.4f * v.k);
        Round(v, -46, 140, 15, p.buttons & 32);  // view
        dl->AddRect(v.P(-53, 134), v.P(-43, 143), C(p.buttons & 32 ? kInk : kDim), 0, 0, 1.6f * v.k);
        dl->AddRect(v.P(-49, 138), v.P(-39, 147), C(p.buttons & 32 ? kInk : kDim), 0, 0, 1.6f * v.k);
        Round(v, 46, 140, 15, p.buttons & 16);  // menu
        for (int i = -1; i <= 1; i++) dl->AddLine(v.P(39, 140.0f + i * 5), v.P(53, 140.0f + i * 5), C(p.buttons & 16 ? kInk : kDim), 1.8f * v.k);
        Key(v, -13, 168, 13, 181, 6, misc);  // share
        Stick(v, -202, 136, p.lx, p.ly, p.buttons & 64);
        DPad(v, -108, 236, p.buttons, false);
        const float bx = 204, by = 136;
        const float f[4][2] = {{bx, by + 46}, {bx + 46, by}, {bx - 46, by}, {bx, by - 46}};
        for (int i = 0; i < 4; i++) {
            Round(v, f[i][0], f[i][1], 24, p.analog[i] > 60);
            Mark(v, v.P(f[i][0], f[i][1]), v.k, i, p.analog[i] > 60);
        }
        Stick(v, 108, 236, p.rx, p.ry, p.buttons & 128);
    }
    // DualSense Edge: the two back buttons (on the grips) and the two Fn keys under the sticks
    if (v.edge) {
        for (int side = 0; side < 2; side++) {
            const float sgn = side ? 1.0f : -1.0f;
            const bool back = v.extras & (side ? 8u : 16u), fn = v.extras & (side ? 32u : 64u);
            Key(v, sgn * 272 - 23, 262, sgn * 272 + 23, 352, 20, back);
            Text(v, v.bold, 17, sgn * 272, 307, back ? C(kInk) : C(kDim), side ? "RB" : "LB", 1);
            Key(v, sgn * 106 - 22, 279, sgn * 106 + 22, 297, 8, fn);
            Text(v, v.text, 14, sgn * 106, 288, fn ? C(kInk) : C(kDim), "Fn", 1);
        }
    }

    // what the game does with each button
    const bool nin = v.style == 2;
    const char* n_lt = ps ? "L2" : nin ? "ZL" : "LT";
    const char* n_lb = ps ? "L1" : nin ? "L" : "LB";
    const char* n_rt = ps ? "R2" : nin ? "ZR" : "RT";
    const char* n_rb = ps ? "R1" : nin ? "R" : "RB";
    const float L = -390, R = 390;
    Label(v, L, -22, false, n_lt, v.modern ? "Take cover / action" : "Focus", lt);
    Label(v, L, 36, false, n_lb, v.modern ? "Focus" : "Not used", lb);
    Label(v, L, 146, false, "D-PAD", "Weapons / inventory", (p.buttons & 15) != 0);
    Label(v, L, 224, false, "LS", "Move", std::abs(int(p.lx)) > 6000 || std::abs(int(p.ly)) > 6000 || (p.buttons & 64));
    Label(v, R, -22, true, n_rt, "Fire / throw", rt);
    Label(v, R, 30, true, n_rb, v.modern ? "Cover (also)" : "Take cover / action", rb);
    Label(v, R, 90, true, "", "Strike", p.analog[3] > 60, 3);
    Label(v, R, 136, true, "", "Special attack", p.analog[1] > 60, 1);
    Label(v, R, 182, true, "", "Evade", p.analog[2] > 60, 2);
    Label(v, R, 228, true, "", "Jump", p.analog[0] > 60, 0);
    Label(v, R, 288, true, "RS", "Camera / targets", std::abs(int(p.rx)) > 6000 || std::abs(int(p.ry)) > 6000);
    Label(v, R, 334, true, "R3", "Target lock, camera", p.buttons & 128);
    Label(v, L, 288, false, ps ? "OPT" : "MENU", "Pause", p.buttons & 16);
}

}  // namespace app::padart

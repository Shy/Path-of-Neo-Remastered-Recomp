// LOCAL (PON): button prompts that follow the connected controller. See pad_glyphs.h and research/prompts.md.
// Every picture here is drawn from signed distance functions at load time: our own shapes, no console maker's art.
#include "gpu/pad_glyphs.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>

#ifndef PAD_GLYPHS_STANDALONE
#include <chrono>

#include "core/input.h"
#include "gpu/backend.h"  // LOCAL (PON) agent/split60: g_split_view
#include "core/log.h"
#endif

uint32_t pon_button_prompts = 0;  // settings key button_prompts (src/common/game_info.cpp)
#ifndef PAD_GLYPHS_STANDALONE
extern uint32_t etm_pad_bind[16];  // core/input.cpp: pad_bind_<button>, 0 = itself, else the button it acts as + 1
#else
uint32_t etm_pad_bind[16] = {};
#endif

#ifndef PAD_GLYPHS_STANDALONE
// LOCAL (PON) agent/split60: src/common/keyboard.cpp
#include "app/coop_settings.h"  // LOCAL (PON)
bool PonP2OnKeyboard();
int PonP2Key(int glyph);  // the virtual key player 2 has for a button (Glyph), 0 none
const char* PonKeyLabel(int vk);  // its short name, "" unknown
bool PonP1OnKeyboard();           // LOCAL (PON) agent/coopsweep: player 1 last used the keyboard or mouse
int PonP1Key(int glyph);
bool PonP2TookPad1();             // player 2 has the first controller, player 1 the keyboard
#endif
namespace gpu::padglyphs {
namespace {

// ---------------------------------------------------------------------------------------------------------------------
// The game's button textures (wad1.dfu, all 32x32 DXT5; scripts/extract_textures.py names them, the key is the
// renderer's texture key). The trigger pictures carry the language's letter (L/G/I/S, R/D): every copy maps the same.
struct Known { uint64_t key; Glyph g; };
constexpr Known kKnown[] = {
    {0xbd6506f02053cbddull, kA},        // X_A_Green_button
    {0x15a7c541aa7a0f45ull, kB},        // X_B_Red_button
    {0x6fd5363ac067d595ull, kX},        // X_X_Blue_button
    {0xdf4d57860e2cf6daull, kY},        // X_Y_Yellow_button
    {0xe55bfd4e832b09c7ull, kWhite},    // X_White_button
    {0x9812b256d5a8c01dull, kBlack},    // X_Black_button
    {0xa47420cf91ce4c93ull, kLT},       // X_Left_trigger (four languages)
    {0xa8459c54d39a4b56ull, kLT},
    {0x19bc815cd14cdaa5ull, kLT},
    {0x67d7f29e8c683e5aull, kLT},
    {0xc69b2a3d493a580aull, kRT},       // X_Right_trigger (two)
    {0xf19f1087853d7e93ull, kRT},
    {0x7a884270716cfcaaull, kBack},     // X_Box_Back
    {0x0294a95c9e0242a4ull, kStart},    // X_Box_Start
    {0x1f4274f3e679bd7bull, kDpad},     // X_D_Pad_control
    {0x40f78d6a0fdaaf57ull, kDpadUp},   // X_D_Pad_control_UP
    {0x41a75d0cd1f8179full, kDpadDown}, // X_D_Pad_control_DOWN
    {0x11e9e8a272515970ull, kDpadLR},   // X_D_Pad_control_RIGHT_LEFT
};
// left as they are: the stick pictures (a stick looks the same on every pad)

constexpr uint64_t kOurTag = 0x5052'4D00'0000'0000ull;  // "PRM": our keys are kOurTag | style << 16 | glyph << 8
constexpr uint64_t kOurMask = 0xFFFF'FF00'0000'0000ull;
constexpr uint32_t kSize = 128;
// LOCAL (PON) agent/coopsweep: one picture for both players (kOurTag | kBothBit | player 1's part | player 2's part << 16)
constexpr uint64_t kBothBit = 1ull << 39;

std::atomic<int> g_style{kXbox};
std::atomic<int> g_style2{-1};  // LOCAL (PON) agent/split60: player 2's, -1 = as player 1 (no local co-op)

// ---------------------------------------------------------------------------------------------------------------------
// Drawing: layers of signed distance shapes in unit space (0..1, y down), composited with analytic anti-aliasing.
struct V { float x, y; };
inline V operator-(V a, V b) { return {a.x - b.x, a.y - b.y}; }
inline V operator+(V a, V b) { return {a.x + b.x, a.y + b.y}; }
inline V operator*(V a, float k) { return {a.x * k, a.y * k}; }
inline float Dot(V a, V b) { return a.x * b.x + a.y * b.y; }
inline float Len(V a) { return std::sqrt(Dot(a, a)); }

struct Rgba { float r, g, b, a; };
constexpr Rgba Hex(uint32_t c, float a = 1.0f) {
    return {float((c >> 16) & 255) / 255.0f, float((c >> 8) & 255) / 255.0f, float(c & 255) / 255.0f, a};
}

float Segment(V p, V a, V b) {
    const V pa = p - a, ba = b - a;
    const float h = std::clamp(Dot(pa, ba) / std::max(Dot(ba, ba), 1e-8f), 0.0f, 1.0f);
    return Len(pa - ba * h);
}
float Circle(V p, V c, float r) { return Len(p - c) - r; }
// box of half size h, corners rounded by r
float RoundBox(V p, V c, V h, float r) {
    const V q{std::fabs(p.x - c.x) - h.x + r, std::fabs(p.y - c.y) - h.y + r};
    const V m{std::max(q.x, 0.0f), std::max(q.y, 0.0f)};
    return Len(m) + std::min(std::max(q.x, q.y), 0.0f) - r;
}
// a box whose top corners have radius rt and bottom corners rb
float RoundBox2(V p, V c, V h, float rt, float rb) { return RoundBox(p, c, h, p.y < c.y ? rt : rb); }
// a simple polygon (Inigo Quilez's sdPolygon)
template <size_t N>
float Polygon(V p, const std::array<V, N>& v) {
    float d = Dot(p - v[0], p - v[0]), s = 1.0f;
    for (size_t i = 0, j = N - 1; i < N; j = i, i++) {
        const V e = v[j] - v[i], w = p - v[i];
        const V b = w - e * std::clamp(Dot(w, e) / Dot(e, e), 0.0f, 1.0f);
        d = std::min(d, Dot(b, b));
        const bool c1 = p.y >= v[i].y, c2 = p.y < v[j].y, c3 = e.x * w.y > e.y * w.x;
        if ((c1 && c2 && c3) || (!c1 && !c2 && !c3)) s = -s;
    }
    return s * std::sqrt(d);
}

// strokes of a character in a unit cell (x 0..1, y 0..1 down); each list a polyline, {-1,-1} ends one
const std::vector<V>& Strokes(char c) {
    static const std::unordered_map<char, std::vector<V>> k = {
        {'L', {{0.18f, 0}, {0.18f, 1}, {0.82f, 1}}},
        {'R', {{0.2f, 1}, {0.2f, 0}, {0.6f, 0}, {0.76f, 0.07f}, {0.82f, 0.25f}, {0.76f, 0.43f}, {0.6f, 0.5f}, {0.2f, 0.5f},
               {-1, -1}, {0.52f, 0.5f}, {0.84f, 1}}},
        {'1', {{0.26f, 0.22f}, {0.56f, 0}, {0.56f, 1}}},
        {'2', {{0.18f, 0.2f}, {0.3f, 0.05f}, {0.5f, 0}, {0.7f, 0.05f}, {0.81f, 0.22f}, {0.77f, 0.4f}, {0.18f, 1},
               {0.84f, 1}}},
        {'Z', {{0.18f, 0}, {0.82f, 0}, {0.18f, 1}, {0.82f, 1}}},
        {'A', {{0.12f, 1}, {0.5f, 0}, {0.88f, 1}, {-1, -1}, {0.27f, 0.64f}, {0.73f, 0.64f}}},
        {'B', {{0.22f, 0}, {0.22f, 1}, {-1, -1}, {0.22f, 0}, {0.58f, 0}, {0.74f, 0.07f}, {0.78f, 0.24f}, {0.72f, 0.4f},
               {0.56f, 0.48f}, {0.22f, 0.48f}, {-1, -1}, {0.56f, 0.48f}, {0.76f, 0.56f}, {0.82f, 0.74f}, {0.76f, 0.92f},
               {0.6f, 1}, {0.22f, 1}}},
        {'X', {{0.16f, 0}, {0.84f, 1}, {-1, -1}, {0.84f, 0}, {0.16f, 1}}},
        {'Y', {{0.14f, 0}, {0.5f, 0.52f}, {-1, -1}, {0.86f, 0}, {0.5f, 0.52f}, {0.5f, 1}}},
        {'+', {{0.5f, 0.1f}, {0.5f, 0.9f}, {-1, -1}, {0.1f, 0.5f}, {0.9f, 0.5f}}},
        {'-', {{0.1f, 0.5f}, {0.9f, 0.5f}}},
        // LOCAL (PON) agent/split60: the rest, for key names
        {'C', {{0.84f, 0.2f}, {0.66f, 0.02f}, {0.4f, 0}, {0.2f, 0.18f}, {0.14f, 0.5f}, {0.2f, 0.82f}, {0.4f, 1}, {0.66f, 0.98f}, {0.84f, 0.8f}}},
        {'D', {{0.18f, 0}, {0.18f, 1}, {0.5f, 1}, {0.76f, 0.84f}, {0.84f, 0.5f}, {0.76f, 0.16f}, {0.5f, 0}, {0.18f, 0}}},
        {'E', {{0.82f, 0}, {0.2f, 0}, {0.2f, 1}, {0.82f, 1}, {-1, -1}, {0.2f, 0.5f}, {0.7f, 0.5f}}},
        {'F', {{0.82f, 0}, {0.2f, 0}, {0.2f, 1}, {-1, -1}, {0.2f, 0.5f}, {0.7f, 0.5f}}},
        {'G', {{0.84f, 0.2f}, {0.66f, 0.02f}, {0.4f, 0}, {0.2f, 0.18f}, {0.14f, 0.5f}, {0.2f, 0.82f}, {0.4f, 1}, {0.68f, 0.98f}, {0.85f, 0.8f}, {0.85f, 0.55f}, {0.55f, 0.55f}}},
        {'H', {{0.18f, 0}, {0.18f, 1}, {-1, -1}, {0.82f, 0}, {0.82f, 1}, {-1, -1}, {0.18f, 0.5f}, {0.82f, 0.5f}}},
        {'I', {{0.5f, 0}, {0.5f, 1}, {-1, -1}, {0.28f, 0}, {0.72f, 0}, {-1, -1}, {0.28f, 1}, {0.72f, 1}}},
        {'J', {{0.74f, 0}, {0.74f, 0.76f}, {0.6f, 0.98f}, {0.36f, 0.98f}, {0.2f, 0.76f}}},
        {'K', {{0.2f, 0}, {0.2f, 1}, {-1, -1}, {0.82f, 0}, {0.2f, 0.58f}, {-1, -1}, {0.4f, 0.4f}, {0.84f, 1}}},
        {'M', {{0.1f, 1}, {0.1f, 0}, {0.5f, 0.6f}, {0.9f, 0}, {0.9f, 1}}},
        {'N', {{0.18f, 1}, {0.18f, 0}, {0.82f, 1}, {0.82f, 0}}},
        {'O', {{0.5f, 0}, {0.24f, 0.1f}, {0.12f, 0.5f}, {0.24f, 0.9f}, {0.5f, 1}, {0.76f, 0.9f}, {0.88f, 0.5f}, {0.76f, 0.1f}, {0.5f, 0}}},
        {'P', {{0.2f, 1}, {0.2f, 0}, {0.6f, 0}, {0.8f, 0.1f}, {0.84f, 0.27f}, {0.8f, 0.44f}, {0.6f, 0.54f}, {0.2f, 0.54f}}},
        {'Q', {{0.5f, 0}, {0.24f, 0.1f}, {0.12f, 0.5f}, {0.24f, 0.9f}, {0.5f, 1}, {0.76f, 0.9f}, {0.88f, 0.5f}, {0.76f, 0.1f}, {0.5f, 0}, {-1, -1}, {0.6f, 0.7f}, {0.9f, 1.04f}}},
        {'S', {{0.82f, 0.16f}, {0.64f, 0.01f}, {0.36f, 0.01f}, {0.18f, 0.2f}, {0.26f, 0.42f}, {0.74f, 0.58f}, {0.84f, 0.8f}, {0.64f, 0.99f}, {0.34f, 0.99f}, {0.16f, 0.84f}}},
        {'T', {{0.1f, 0}, {0.9f, 0}, {-1, -1}, {0.5f, 0}, {0.5f, 1}}},
        {'U', {{0.18f, 0}, {0.18f, 0.72f}, {0.32f, 0.96f}, {0.68f, 0.96f}, {0.82f, 0.72f}, {0.82f, 0}}},
        {'V', {{0.12f, 0}, {0.5f, 1}, {0.88f, 0}}},
        {'W', {{0.06f, 0}, {0.28f, 1}, {0.5f, 0.35f}, {0.72f, 1}, {0.94f, 0}}},
        {'0', {{0.5f, 0}, {0.28f, 0.1f}, {0.18f, 0.5f}, {0.28f, 0.9f}, {0.5f, 1}, {0.72f, 0.9f}, {0.82f, 0.5f}, {0.72f, 0.1f}, {0.5f, 0}}},
        {'3', {{0.2f, 0.12f}, {0.4f, 0}, {0.64f, 0.02f}, {0.78f, 0.22f}, {0.66f, 0.44f}, {0.44f, 0.48f}, {0.68f, 0.52f}, {0.82f, 0.74f}, {0.66f, 0.97f}, {0.38f, 1}, {0.18f, 0.86f}}},
        {'4', {{0.68f, 1}, {0.68f, 0}, {0.14f, 0.7f}, {0.88f, 0.7f}}},
        {'5', {{0.78f, 0}, {0.26f, 0}, {0.22f, 0.44f}, {0.54f, 0.38f}, {0.8f, 0.56f}, {0.78f, 0.84f}, {0.54f, 1}, {0.2f, 0.9f}}},
        {'6', {{0.74f, 0.04f}, {0.4f, 0.14f}, {0.2f, 0.5f}, {0.22f, 0.82f}, {0.48f, 1}, {0.76f, 0.86f}, {0.78f, 0.6f}, {0.54f, 0.45f}, {0.24f, 0.58f}}},
        {'7', {{0.16f, 0}, {0.84f, 0}, {0.4f, 1}}},
        {'8', {{0.5f, 0.47f}, {0.26f, 0.34f}, {0.28f, 0.08f}, {0.5f, 0}, {0.72f, 0.08f}, {0.74f, 0.34f}, {0.5f, 0.47f}, {0.2f, 0.66f}, {0.24f, 0.92f}, {0.5f, 1}, {0.76f, 0.92f}, {0.8f, 0.66f}, {0.5f, 0.47f}}},
        {'9', {{0.26f, 0.96f}, {0.6f, 0.86f}, {0.8f, 0.5f}, {0.78f, 0.18f}, {0.52f, 0}, {0.24f, 0.14f}, {0.22f, 0.4f}, {0.46f, 0.55f}, {0.76f, 0.42f}}},
    };
    static const std::vector<V> none;
    auto it = k.find(c);
    return it == k.end() ? none : it->second;
}
// distance to the strokes of text centred at c, glyph cell w x h, gap between cells
float Text(V p, const char* s, V c, float w, float h, float gap) {
    const size_t n = std::strlen(s);
    const float total = float(n) * w + float(n ? n - 1 : 0) * gap;
    float d = 1e9f;
    for (size_t i = 0; i < n; i++) {
        const V o{c.x - total / 2 + float(i) * (w + gap), c.y - h / 2};
        const std::vector<V>& st = Strokes(s[i]);
        for (size_t j = 1; j < st.size(); j++) {
            if (st[j].x < 0 || st[j - 1].x < 0) continue;
            d = std::min(d, Segment(p, o + V{st[j - 1].x * w, st[j - 1].y * h}, o + V{st[j].x * w, st[j].y * h}));
        }
    }
    return d;
}

constexpr float kScale = 0.88f;  // the game's button pictures fill about 88 % of their cell

struct Canvas {
    int n;
    std::vector<float> px;  // premultiplied RGBA
    explicit Canvas(int size) : n(size), px(size_t(size) * size * 4, 0.0f) {}
    // fill where sdf(p) < 0; colour may vary with p
    template <class Sdf, class Col>
    void Fill(Sdf sdf, Col col) {
        const float pix = 1.0f / float(n);
        for (int y = 0; y < n; y++)
            for (int x = 0; x < n; x++) {
                // the shapes are drawn a little inside the cell, the size the game's own pictures have
                const V p = (V{(float(x) + 0.5f) * pix, (float(y) + 0.5f) * pix} - V{0.5f, 0.5f}) * (1.0f / kScale) + V{0.5f, 0.5f};
                const float cov = std::clamp(0.5f - sdf(p) * kScale / pix, 0.0f, 1.0f);
                if (cov <= 0.0f) continue;
                const Rgba c = col(p);
                const float a = c.a * cov;
                float* d = &px[(size_t(y) * n + x) * 4];
                d[0] = c.r * a + d[0] * (1 - a);
                d[1] = c.g * a + d[1] * (1 - a);
                d[2] = c.b * a + d[2] * (1 - a);
                d[3] = a + d[3] * (1 - a);
            }
    }
    template <class Sdf>
    void Fill(Sdf sdf, Rgba c) { Fill(sdf, [c](V) { return c; }); }
    void Out(uint8_t* bgra) const {
        for (size_t i = 0; i < size_t(n) * n; i++) {
            const float a = px[i * 4 + 3];
            auto byte = [](float v) { return uint8_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
            bgra[i * 4 + 0] = a > 0 ? byte(px[i * 4 + 2] / a) : 0;
            bgra[i * 4 + 1] = a > 0 ? byte(px[i * 4 + 1] / a) : 0;
            bgra[i * 4 + 2] = a > 0 ? byte(px[i * 4 + 0] / a) : 0;
            bgra[i * 4 + 3] = byte(a);
        }
    }
};

// the shared look: a dark body shaded top to bottom, a soft drop shadow and a light rim (like the game's own icons,
// which sit on light and dark tip boxes alike)
constexpr Rgba kRim = Hex(0xA8AEB8);
constexpr Rgba kInk = Hex(0xF2F4F7);
Rgba Body(V p) {
    const float t = std::clamp((p.y - 0.05f) / 0.9f, 0.0f, 1.0f);
    return {0.24f - 0.15f * t, 0.25f - 0.15f * t, 0.29f - 0.17f * t, 1.0f};
}
template <class Sdf>
void Base(Canvas& c, Sdf shape) {
    c.Fill([&](V p) { return shape(p - V{0.0f, 0.022f}) - 0.012f; }, Hex(0x000000, 0.45f));  // shadow
    c.Fill(shape, Body);
    c.Fill([&](V p) { return std::fabs(shape(p) + 0.022f) - 0.014f; }, kRim);
}

constexpr float kStroke = 0.042f;  // half width of a symbol's line

void PsFace(Canvas& c, Glyph g) {
    auto disc = [](V p) { return Circle(p, {0.5f, 0.5f}, 0.47f); };
    Base(c, disc);
    const V m{0.5f, 0.5f};
    switch (g) {
        case kA: {  // cross
            c.Fill([&](V p) { return std::min(Segment(p, {0.33f, 0.33f}, {0.67f, 0.67f}),
                                              Segment(p, {0.67f, 0.33f}, {0.33f, 0.67f})) - kStroke; },
                   Hex(0x8DB6EC));
            break;
        }
        case kB:  // circle
            c.Fill([&](V p) { return std::fabs(Circle(p, m, 0.19f)) - kStroke; }, Hex(0xF2737D));
            break;
        case kX:  // square
            c.Fill([&](V p) { return std::fabs(RoundBox(p, m, {0.175f, 0.175f}, 0.02f)) - kStroke; }, Hex(0xE592D3));
            break;
        case kY: {  // triangle
            const V a{0.5f, 0.285f}, b{0.705f, 0.64f}, d{0.295f, 0.64f};
            const V k{0.0f, -0.025f};
            c.Fill([&](V p) {
                return std::min({Segment(p, a + k, b + k), Segment(p, b + k, d + k), Segment(p, d + k, a + k)}) - kStroke;
            }, Hex(0x52D3B5));
            break;
        }
        default: break;
    }
}

void LetterFace(Canvas& c, const char* s) {
    Base(c, [](V p) { return Circle(p, {0.5f, 0.5f}, 0.47f); });
    c.Fill([&](V p) { return Text(p, s, {0.5f, 0.5f}, 0.30f, 0.38f, 0.0f) - kStroke; }, kInk);
}

// LOCAL (PON) agent/split60: a key of the keyboard (or a mouse button) by its short name
void KeyCap(Canvas& c, const char* s) {
    const float n = float(std::strlen(s)), gap = n > 2 ? 0.045f : 0.06f, w = std::min(0.32f, (0.74f - gap * (n - 1)) / std::max(n, 1.0f));
    const float h = n > 2 ? 0.27f : 0.38f, half = n > 2 ? 0.30f : 0.40f;
    Base(c, [=](V p) { return RoundBox(p, {0.5f, 0.5f}, {n > 2 ? 0.48f : 0.40f, half}, 0.09f); });
    c.Fill([&](V p) { return Text(p, s, {0.5f, 0.49f}, w, h, gap) - (n > 3 ? 0.024f : n > 2 ? 0.03f : 0.04f); }, kInk);
}

// shoulder button (L1 R1, L R) or trigger (L2 R2, ZL ZR): text on a body
void Shoulder(Canvas& c, const char* s, bool trigger) {
    if (trigger)
        Base(c, [](V p) { return RoundBox2(p, {0.5f, 0.52f}, {0.44f, 0.36f}, 0.26f, 0.07f); });
    else
        Base(c, [](V p) { return RoundBox(p, {0.5f, 0.5f}, {0.46f, 0.28f}, 0.11f); });
    const float w = std::strlen(s) > 1 ? 0.22f : 0.26f;
    c.Fill([&](V p) { return Text(p, s, {0.5f, trigger ? 0.54f : 0.5f}, w, 0.3f, 0.07f) - 0.036f; }, kInk);
}

// Options: three bars; Create / Share: three rays from a point; on a capsule
void Menu(Canvas& c, bool options) {
    Base(c, [](V p) { return RoundBox(p, {0.5f, 0.5f}, {0.40f, 0.25f}, 0.25f); });
    if (options) {
        c.Fill([](V p) {
            float d = 1e9f;
            for (float y : {0.39f, 0.5f, 0.61f}) d = std::min(d, Segment(p, {0.36f, y}, {0.64f, y}));
            return d - 0.03f;
        }, kInk);
    } else {
        // a burst: three short rays fanning up from a point, apart from it and from each other
        c.Fill([](V p) {
            const V o{0.5f, 0.68f};
            float d = 1e9f;
            for (float deg : {-50.0f, 0.0f, 50.0f}) {
                const float r = deg * 3.14159265f / 180.0f;
                const V dir{std::sin(r), -std::cos(r)};
                d = std::min(d, Segment(p, o + dir * 0.13f, o + dir * 0.33f));
            }
            return d - 0.03f;
        }, kInk);
    }
}

// Nintendo minus / plus: a small disc
void SmallSign(Canvas& c, char sign) {
    Base(c, [](V p) { return Circle(p, {0.5f, 0.5f}, 0.36f); });
    const char s[2] = {sign, 0};
    c.Fill([&](V p) { return Text(p, s, {0.5f, 0.5f}, 0.36f, 0.36f, 0.0f) - 0.04f; }, kInk);
}

// four separate arrow pads pointing in (PlayStation) on a dark disc like the face buttons; lit: bit 0 up, 1 down,
// 2 left, 3 right (the direction the prompt asks for, bright); all = the plain d-pad (every pad light)
void PsDpad(Canvas& c, int lit, bool all) {
    Base(c, [](V p) { return Circle(p, {0.5f, 0.5f}, 0.47f); });
    // the up pad, pointing at the centre; the others are it turned
    const std::array<V, 5> up = {V{0.405f, 0.13f}, V{0.595f, 0.13f}, V{0.595f, 0.33f}, V{0.5f, 0.425f}, V{0.405f, 0.33f}};
    auto turned = [&](int dir) {
        std::array<V, 5> v = up;
        for (V& q : v) {
            const V d = q - V{0.5f, 0.5f};
            V r = d;
            if (dir == 1) r = {-d.x, -d.y};       // down
            if (dir == 2) r = {d.y, -d.x};        // left
            if (dir == 3) r = {-d.y, d.x};        // right
            q = r + V{0.5f, 0.5f};
        }
        return v;
    };
    for (int dir = 0; dir < 4; dir++) {
        const std::array<V, 5> v = turned(dir);
        auto shape = [v](V p) { return Polygon(p, v) - 0.018f; };
        const bool on = all || (lit >> dir & 1);
        c.Fill(shape, on ? (all ? Hex(0xD5D9E0) : kInk) : Hex(0x6A707A));
    }
}

// the physical button the player presses for the game's button g, after the launcher's own assignments (pad_bind_*)
Glyph Physical(Glyph g) {
    // etm_pad_bind index: 0..7 up down left right start back l3 r3, 8..15 a b x y black white lt rt
    static const int kIndex[kGlyphCount] = {8, 9, 10, 11, 13, 12, 14, 15, 5, 4, -1, -1, -1, -1};
    static const Glyph kOf[16] = {kDpadUp, kDpadDown, kDpad, kDpad, kStart, kBack, kGlyphCount, kGlyphCount,
                                  kA, kB, kX, kY, kBlack, kWhite, kLT, kRT};
    const int want = kIndex[g];
    if (want < 0) return g;
    auto target = [](int i) { return etm_pad_bind[i] && etm_pad_bind[i] <= 16 ? int(etm_pad_bind[i]) - 1 : i; };
    if (target(want) == want) return g;  // the button still does its own job
    for (int i = 0; i < 16; i++)
        if (target(i) == want && kOf[i] != kGlyphCount) return kOf[i];
    return g;
}

#ifndef PAD_GLYPHS_STANDALONE
// vk 8 bits, style 3, glyph 4; 0 = this player has no picture for it
uint32_t BothPart(int style, int g, bool second) {
    int vk = 0;
    Glyph shown = Glyph(g);
    if (style == kKeyboard) {
        vk = second ? PonP2Key(g) : PonP1Key(g);
        if (vk <= 0 || !*PonKeyLabel(vk)) return 0;
    } else if (style == kNintendo && g >= kDpad) style = kXbox;  // no Nintendo d-pad picture
    else if (style != kXbox) shown = Physical(shown);
    return 0x8000 | uint32_t(vk & 0xFF) | uint32_t(style) << 8 | uint32_t(shown) << 11;
}
#endif

int StyleFromFamily(int family) {
    switch (family) {
        case 2: return kPs4;
        case 3: return kPs5;
        case 4: return kNintendo;
        default: return kXbox;
    }
}

}  // namespace

void Draw(int glyph, int style, uint8_t* bgra, int size) {
    Canvas c(size);
    const Glyph g = Glyph(glyph);
    if (style == kXbox) {  // LOCAL (PON) agent/coopsweep: only for the picture for both players
        auto face = [&](const char* s, uint32_t col) {
            Base(c, [](V p) { return Circle(p, {0.5f, 0.5f}, 0.47f); });
            c.Fill([&](V p) { return Text(p, s, {0.5f, 0.5f}, 0.34f, 0.44f, 0.0f) - 0.055f; }, Hex(col));
        };
        switch (g) {
            case kA: face("A", 0x6FD35F); break;
            case kB: face("B", 0xF2606B); break;
            case kX: face("X", 0x6AA8F0); break;
            case kY: face("Y", 0xF0C94A); break;
            case kWhite: Shoulder(c, "LB", false); break;
            case kBlack: Shoulder(c, "RB", false); break;
            case kLT: Shoulder(c, "LT", true); break;
            case kRT: Shoulder(c, "RT", true); break;
            case kBack: Menu(c, false); break;
            case kStart: Menu(c, true); break;
            case kDpad: PsDpad(c, 0, true); break;
            case kDpadUp: PsDpad(c, 1, false); break;
            case kDpadDown: PsDpad(c, 2, false); break;
            case kDpadLR: PsDpad(c, 12, false); break;
            default: break;
        }
    } else if (style == kPs4 || style == kPs5) {
        switch (g) {
            case kA: case kB: case kX: case kY: PsFace(c, g); break;
            case kWhite: Shoulder(c, "L1", false); break;
            case kBlack: Shoulder(c, "R1", false); break;
            case kLT: Shoulder(c, "L2", true); break;
            case kRT: Shoulder(c, "R2", true); break;
            case kBack: Menu(c, false); break;
            case kStart: Menu(c, true); break;
            case kDpad: PsDpad(c, 0, true); break;
            case kDpadUp: PsDpad(c, 1, false); break;
            case kDpadDown: PsDpad(c, 2, false); break;
            case kDpadLR: PsDpad(c, 12, false); break;
            default: break;
        }
    } else if (style == kNintendo) {
        // Nintendo letters by position: the south button is B, east A, west Y, north X
        switch (g) {
            case kA: LetterFace(c, "B"); break;
            case kB: LetterFace(c, "A"); break;
            case kX: LetterFace(c, "Y"); break;
            case kY: LetterFace(c, "X"); break;
            case kWhite: Shoulder(c, "L", false); break;
            case kBlack: Shoulder(c, "R", false); break;
            case kLT: Shoulder(c, "ZL", true); break;
            case kRT: Shoulder(c, "ZR", true); break;
            case kBack: SmallSign(c, '-'); break;
            case kStart: SmallSign(c, '+'); break;
            default: break;  // d-pad: the game's own cross is right
        }
    }
    c.Out(bgra);
}

int GlyphOfKey(uint64_t game_key) {
    for (const Known& k : kKnown)
        if (k.key == game_key) return k.g;
    return -1;
}

bool Ours(uint64_t key) { return (key & kOurMask) == kOurTag; }

int CurrentStyle() { return g_style.load(std::memory_order_relaxed); }
bool Active() { return CurrentStyle() != kXbox || g_style2.load(std::memory_order_relaxed) > kXbox; }

#ifndef PAD_GLYPHS_STANDALONE
uint64_t ForPlayer2(uint64_t name) {
    const int style = g_style2.load(std::memory_order_relaxed);
    if (style < 0 || !name || (style == CurrentStyle() && style != kKeyboard)) return 0;
    const int g = Ours(name) ? int((name >> 8) & 0xFF) : GlyphOfKey(name);
    if (g < 0 || g >= kGlyphCount) return 0;
    if (style == kXbox) return 1;
    const Glyph shown = Ours(name) ? Glyph(g) : style == kKeyboard ? Glyph(g) : Physical(Glyph(g));
    if (style == kKeyboard) {
        const int vk = PonP2Key(int(shown));
        return vk > 0 && *PonKeyLabel(vk) ? kOurTag | uint64_t(vk & 0xFF) << 24 | uint64_t(kKeyboard) << 16 | uint64_t(shown) << 8 : 0;
    }
    if (style == kNintendo && shown >= kDpad) return 1;
    return kOurTag | uint64_t(style) << 16 | uint64_t(shown) << 8;
}

// LOCAL (PON) agent/coopsweep: a full screen tip box is one for both players: each button shows both devices' pictures
uint64_t ForBoth(uint64_t name) {
    const int s1 = CurrentStyle(), s2 = g_style2.load(std::memory_order_relaxed);
    if (s2 < 0 || !name || (s1 == s2 && s1 != kKeyboard)) return 0;
    const int g = Ours(name) ? int((name >> 8) & 0xFF) : GlyphOfKey(name);
    if (g < 0 || g >= kGlyphCount) return 0;
    // an Ours name already holds the physical button: take player 1's picture as it is
    const uint32_t a = Ours(name) ? 0x8000 | uint32_t((name >> 24) & 0xFF) | uint32_t((name >> 16) & 7) << 8 | uint32_t(g) << 11 : BothPart(s1, g, false);
    const uint32_t b = BothPart(s2, g, true);
    if (!a || !b) return 0;
    return kOurTag | kBothBit | uint64_t(a) | uint64_t(b) << 16;
}
#endif

uint64_t Remap(uint64_t key) {
    const int style = CurrentStyle();
    if (style == kXbox) return key;
    const int g = GlyphOfKey(key);
    if (g < 0) return key;
#ifndef PAD_GLYPHS_STANDALONE
    if (style == kKeyboard) {  // LOCAL (PON) agent/coopsweep: player 1's keys by name
        const int vk = PonP1Key(g);
        return vk > 0 && *PonKeyLabel(vk) ? kOurTag | uint64_t(vk & 0xFF) << 24 | uint64_t(kKeyboard) << 16 | uint64_t(g) << 8 : key;
    }
#endif
    if (style == kNintendo && g >= kDpad) return key;  // the game's own d-pad
    const Glyph shown = Physical(Glyph(g));
    if (style == kNintendo && shown >= kDpad) return key;
    return kOurTag | uint64_t(style) << 16 | uint64_t(shown) << 8;
}

bool Render(uint64_t key, std::vector<uint8_t>& bgra, uint32_t& size) {
    if (!Ours(key)) return false;
#ifndef PAD_GLYPHS_STANDALONE
    if (key & kBothBit) {  // LOCAL (PON) agent/coopsweep: player 1's picture top left, player 2's bottom right
        size = kSize;
        bgra.assign(size_t(kSize) * kSize * 4, 0);
        constexpr uint32_t kSmall = 78;
        for (int n = 0; n < 2; n++) {
            const uint32_t part = uint32_t(key >> (16 * n)) & 0xFFFF, vk = part & 0xFF, st = part >> 8 & 7, g = part >> 11 & 15;
            std::vector<uint8_t> one(size_t(kSmall) * kSmall * 4, 0);
            if (int(st) == kKeyboard) {
                Canvas c{int(kSmall)};
                KeyCap(c, PonKeyLabel(int(vk)));
                c.Out(one.data());
            } else
                Draw(int(g), int(st), one.data(), int(kSmall));
            const uint32_t off = n ? kSize - kSmall : 0;
            for (uint32_t y = 0; y < kSmall; y++)
                for (uint32_t x = 0; x < kSmall; x++) {
                    const uint8_t* s = &one[(size_t(y) * kSmall + x) * 4];
                    uint8_t* d = &bgra[(size_t(y + off) * kSize + x + off) * 4];
                    const uint32_t sa = s[3], da = d[3] * (255 - sa) / 255, oa = sa + da;
                    if (!oa) continue;
                    for (int k = 0; k < 3; k++) d[k] = uint8_t((s[k] * sa + d[k] * da) / oa);
                    d[3] = uint8_t(oa);
                }
        }
        return true;
    }
#endif
    const int style = int((key >> 16) & 0xFF), g = int((key >> 8) & 0xFF);
#ifndef PAD_GLYPHS_STANDALONE
    if (style == kKeyboard) {  // LOCAL (PON) agent/split60
        Canvas c{int(kSize)};
        KeyCap(c, PonKeyLabel(int(key >> 24 & 0xFF)));
        size = kSize;
        bgra.assign(size_t(kSize) * kSize * 4, 0);
        c.Out(bgra.data());
        return true;
    }
#endif
    if (g >= kGlyphCount || style == kXbox || style > kNintendo) return false;
    size = kSize;
    bgra.assign(size_t(kSize) * kSize * 4, 0);
    Draw(g, style, bgra.data(), int(kSize));
    return true;
}

#ifndef PAD_GLYPHS_STANDALONE
bool Update() {
    static uint64_t last = 0;
    static uint32_t binds_hash = 0;
    const uint64_t now = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    if (last && now - last < 250) return false;
    last = now;
    // PON_PROMPTS=auto|xbox|ps4|ps5|ps|playstation|switch|nintendo (tests) wins over the setting
    int want = -1;
    if (const char* e = std::getenv("PON_PROMPTS"); e && *e) {
        if (!std::strcmp(e, "xbox")) want = kXbox;
        else if (!std::strcmp(e, "ps4")) want = kPs4;
        else if (!std::strcmp(e, "ps5") || !std::strcmp(e, "ps") || !std::strcmp(e, "playstation")) want = kPs5;
        else if (!std::strcmp(e, "switch") || !std::strcmp(e, "nintendo")) want = kNintendo;
    }
    // LOCAL (PON): online each half shows its own player's buttons: this PC's controller is on port 1 whoever plays here, the other
    // player's is what their launcher said
    const int side = app::coop::OnlineSide();
    const int own = PonP1OnKeyboard() ? int(kKeyboard) : StyleFromFamily(input::Family(0));
    const int far_style = app::coop::TheirDevice() == app::coop::kDeviceKeyboard ? int(kKeyboard) : StyleFromFamily(int(app::coop::TheirDevice()));
    // player 1's; a picture for both (menu, cutscene) shows this PC's own
    const int mine = side == 1 && g_split_view.load(std::memory_order_relaxed) >= 0 ? far_style : own;
    if (want < 0) {
        switch (side == 1 && mine != own ? 0u : pon_button_prompts) {
            case 1: want = kXbox; break;
            case 2: want = input::Family(0) == 2 ? kPs4 : kPs5; break;
            case 3: want = kNintendo; break;
            default: want = mine; break;
        }
    }
#ifndef PAD_GLYPHS_STANDALONE
    if (const char* e = std::getenv("PON_PROMPTS"); e && !std::strcmp(e, "keyboard")) want = kKeyboard;
#endif
    // a changed button assignment changes which picture a prompt shows, too
    uint32_t h = 2166136261u;
    for (uint32_t b : etm_pad_bind) h = (h ^ b) * 16777619u;
    const bool binds_changed = binds_hash && h != binds_hash;
    binds_hash = h;
    // LOCAL (PON) agent/split60: local co-op: player 2's own device (port 1's pad, or the keyboard). PON_PROMPTS2 = as PON_PROMPTS, or keyboard
    int want2 = -1;
    if (g_split_view.load(std::memory_order_relaxed) >= 0) {
        // LOCAL (PON) agent/coopsweep: her own device, whatever player 1 has
        want2 = side == 1 ? own : side == 0 ? far_style : PonP2OnKeyboard() ? int(kKeyboard) : StyleFromFamily(input::Family(PonP2TookPad1() ? 0 : 1));
        if (const char* e = std::getenv("PON_PROMPTS2"); e && *e)
            want2 = !std::strcmp(e, "keyboard") ? kKeyboard : !std::strcmp(e, "ps4") ? kPs4 : !std::strcmp(e, "ps5") ? kPs5 : !std::strcmp(e, "switch") ? kNintendo : kXbox;
    }
    const int was2 = g_style2.load(std::memory_order_relaxed);
    const bool changed2 = want2 >= 0 && want2 != was2;  // without a split picture (cutscene, menu) the last one stays: no new keys each time
    if (changed2) { g_style2 = want2; LOGR("prompts: player 2's button pictures: style %d", want2); }
    const int was = g_style.exchange(want);
    if (was == want && !changed2 && !(binds_changed && want != kXbox)) return false;
    if (was == want) return true;
    static const char* kNames[] = {"Xbox", "PlayStation 4", "PlayStation 5", "Nintendo", "keyboard"};
    LOGR("prompts: button pictures now %s (setting %u, pad on port 1 family %d)", kNames[want], pon_button_prompts,
         input::Family(0));
    return true;
}
#endif

}  // namespace gpu::padglyphs

#ifdef PAD_GLYPHS_STANDALONE
// test sheet: every glyph in every style, written as a 32-bit BMP
#include <cstdio>
int main(int argc, char** argv) {
    using namespace gpu::padglyphs;
    const int S = 128, cols = kGlyphCount, rows = 3;
    const int W = cols * S, H = rows * S;
    std::vector<uint8_t> img(size_t(W) * H * 4);
    std::vector<uint8_t> g(size_t(S) * S * 4);
    const int styles[rows] = {kPs4, kPs5, kNintendo};
    for (int r = 0; r < rows; r++)
        for (int i = 0; i < cols; i++) {
            Draw(i, styles[r], g.data(), S);
            for (int y = 0; y < S; y++)
                for (int x = 0; x < S; x++) {
                    // on a checker of the tip box green and mid grey, to see the edges
                    const bool chk = ((x / 16) + (y / 16)) & 1;
                    const float bg[3] = {chk ? 0.25f : 0.35f, chk ? 0.38f : 0.45f, chk ? 0.25f : 0.35f};
                    const uint8_t* s = &g[(size_t(y) * S + x) * 4];
                    const float a = s[3] / 255.0f;
                    uint8_t* d = &img[(size_t(H - 1 - (r * S + y)) * W + i * S + x) * 4];
                    for (int k = 0; k < 3; k++) d[k] = uint8_t(s[k] * a + bg[2 - k] * 255 * (1 - a));
                    d[3] = 255;
                }
        }
    FILE* f = std::fopen(argc > 1 ? argv[1] : "glyphs.bmp", "wb");
    if (!f) return 1;
    uint8_t h[54] = {'B', 'M'};
    auto put = [&](int o, uint32_t v) { std::memcpy(h + o, &v, 4); };
    put(2, 54 + uint32_t(img.size())); put(10, 54); put(14, 40); put(18, W); put(22, H);
    h[26] = 1; h[28] = 32; put(34, uint32_t(img.size()));
    std::fwrite(h, 1, 54, f);
    std::fwrite(img.data(), 1, img.size(), f);
    std::fclose(f);
    return 0;
}
#endif

// LOCAL (PON): the launcher's pictures from the player's own copy of the game, read at run time.
//
// Path of Neo's start screen (Levels\StartScreen.lvl_3) holds its menu art: the PATH OF NEO logo, the code-fractal
// backgrounds, the HUD corner and highlight pieces and the extras gallery pictures. The launcher draws its look from
// them. Nothing from the game is in this source, in git or in the executable: the pixels come from the player's files,
// and when the game is not found the launcher uses its own drawings (src/launcher/art).
//
// Level file: a table of chunks at 0x80 (count at +4; 16 bytes each: ?, offset, size, type). A chunk that starts with
// SHINYBINSX3MaterialLibrary lists its textures (+0x60 the count); each record: +0 name, +0x30 width, +0x34 height,
// +0x38 D3DFORMAT, +0x3C bytes with mips, +0x40 mips, +0x64 pixel offset from the library start, +0x68 bytes again.
// HUD libraries keep the pixels inline after the record. Same reading as scripts/extract_textures.py.
// When the HD texture pack is installed (textures\replacement beside the exe, named WxH_<key>_<FMT>.png by the
// renderer's texture key), its bigger picture is used instead.
#define NOMINMAX
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "gpu/shaders.h"
#include "kernel/disc.h"

namespace app {

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

struct GameImage {
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;
};

namespace {

uint32_t U32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

uint32_t BlockBytes(uint32_t f) { return f == 0x0C ? 8 : 16; }
bool Compressed(uint32_t f) { return f == 0x0C || f == 0x0E || f == 0x0F; }
uint32_t Bpp(uint32_t f) {
    switch (f) {
        case 0x06: case 0x07: return 4;
        case 0x02: case 0x04: case 0x05: case 0x1A: return 2;
        case 0x00: case 0x01: case 0x19: return 1;
        default: return 0;
    }
}
uint32_t LevelSize(uint32_t f, uint32_t w, uint32_t h) {
    if (Compressed(f)) return ((w + 3) / 4) * ((h + 3) / 4) * BlockBytes(f);
    return w * h * Bpp(f);
}

void Rgb565(uint16_t c, uint8_t* o) {
    o[0] = uint8_t(((c >> 11) & 31) * 255 / 31);
    o[1] = uint8_t(((c >> 5) & 63) * 255 / 63);
    o[2] = uint8_t((c & 31) * 255 / 31);
}

// DXT1/3/5 to RGBA
void DecodeDxt(uint32_t f, uint32_t w, uint32_t h, const uint8_t* src, uint8_t* out) {
    const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
    for (uint32_t by = 0; by < bh; by++)
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t* b = src + (by * bw + bx) * BlockBytes(f);
            uint8_t alpha[16];
            std::fill(alpha, alpha + 16, uint8_t(255));
            const uint8_t* cb = b;
            if (f == 0x0E) {
                for (int i = 0; i < 16; i++) alpha[i] = uint8_t(((b[i / 2] >> ((i & 1) * 4)) & 15) * 17);
                cb = b + 8;
            } else if (f == 0x0F) {
                uint8_t a[8] = {b[0], b[1]};
                if (a[0] > a[1])
                    for (int i = 1; i < 7; i++) a[i + 1] = uint8_t(((7 - i) * a[0] + i * a[1]) / 7);
                else {
                    for (int i = 1; i < 5; i++) a[i + 1] = uint8_t(((5 - i) * a[0] + i * a[1]) / 5);
                    a[6] = 0, a[7] = 255;
                }
                uint64_t bits = 0;
                for (int i = 0; i < 6; i++) bits |= uint64_t(b[2 + i]) << (8 * i);
                for (int i = 0; i < 16; i++) alpha[i] = a[(bits >> (3 * i)) & 7];
                cb = b + 8;
            }
            const uint16_t c0 = uint16_t(cb[0] | cb[1] << 8), c1 = uint16_t(cb[2] | cb[3] << 8);
            uint8_t col[4][4];
            Rgb565(c0, col[0]);
            Rgb565(c1, col[1]);
            col[0][3] = col[1][3] = 255;
            if (c0 > c1 || f != 0x0C) {
                for (int k = 0; k < 3; k++) col[2][k] = uint8_t((2 * col[0][k] + col[1][k]) / 3), col[3][k] = uint8_t((col[0][k] + 2 * col[1][k]) / 3);
                col[2][3] = col[3][3] = 255;
            } else {
                for (int k = 0; k < 3; k++) col[2][k] = uint8_t((col[0][k] + col[1][k]) / 2), col[3][k] = 0;
                col[2][3] = 255, col[3][3] = 0;
            }
            const uint32_t idx = U32(cb + 4);
            for (int i = 0; i < 16; i++) {
                const uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x >= w || y >= h) continue;
                uint8_t* o = out + (size_t(y) * w + x) * 4;
                const uint8_t* c = col[(idx >> (2 * i)) & 3];
                o[0] = c[0], o[1] = c[1], o[2] = c[2];
                o[3] = f == 0x0C ? c[3] : alpha[i];
            }
        }
}

// swizzled (Morton order) uncompressed formats to RGBA
void DecodePlain(uint32_t f, uint32_t w, uint32_t h, const uint8_t* src, uint8_t* out) {
    const uint32_t bpp = Bpp(f);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint64_t m = 0;
            int p = 0;
            for (int i = 0; i < 14; i++) {
                if ((1u << i) < w) m |= uint64_t((x >> i) & 1) << p++;
                if ((1u << i) < h) m |= uint64_t((y >> i) & 1) << p++;
            }
            const uint8_t* s = src + m * bpp;
            uint8_t* o = out + (size_t(y) * w + x) * 4;
            if (bpp == 4) o[0] = s[2], o[1] = s[1], o[2] = s[0], o[3] = f == 0x07 ? 255 : s[3];
            else if (bpp == 1) {
                o[0] = o[1] = o[2] = f == 0x19 ? 255 : s[0];
                o[3] = f == 0x00 ? 255 : s[0];
            } else {
                const uint16_t v = uint16_t(s[0] | s[1] << 8);
                auto bits = [&](int shift, int n) { return uint8_t(((v >> shift) & ((1 << n) - 1)) * 255 / ((1 << n) - 1)); };
                if (f == 0x02) o[0] = bits(10, 5), o[1] = bits(5, 5), o[2] = bits(0, 5), o[3] = bits(15, 1);
                else if (f == 0x04) o[0] = bits(8, 4), o[1] = bits(4, 4), o[2] = bits(0, 4), o[3] = bits(12, 4);
                else if (f == 0x05) o[0] = bits(11, 5), o[1] = bits(5, 6), o[2] = bits(0, 5), o[3] = 255;
                else o[0] = o[1] = o[2] = s[0], o[3] = s[1];
            }
        }
}

const char* FormatName(uint32_t f) {
    switch (f) {
        case 0x00: return "L8"; case 0x01: return "AL8"; case 0x02: return "A1R5G5B5"; case 0x04: return "A4R4G4B4";
        case 0x05: return "R5G6B5"; case 0x06: return "A8R8G8B8"; case 0x07: return "X8R8G8B8"; case 0x0C: return "DXT1";
        case 0x0E: return "DXT3"; case 0x0F: return "DXT5"; case 0x19: return "A8"; case 0x1A: return "A8L8";
        default: return nullptr;
    }
}

struct Found {
    uint32_t w = 0, h = 0, f = 0;
    const uint8_t* px = nullptr;
};

// a texture record whose width is at p: its size checks out against its format and mips
bool Record(const uint8_t* c, size_t n, size_t p, Found& r, std::string& name, uint32_t& total) {
    if (p < 0x2C || p + 20 > n) return false;
    const uint32_t w = U32(c + p), h = U32(c + p + 4), f = U32(c + p + 8), s = U32(c + p + 12), mips = U32(c + p + 16);
    if (!w || w > 4096 || (w & (w - 1)) || !h || h > 4096 || (h & (h - 1)) || !FormatName(f) || mips < 1 || mips > 13) return false;
    uint32_t need = 0;
    for (uint32_t l = 0; l < mips; l++) need += LevelSize(f, std::max(w >> l, 1u), std::max(h >> l, 1u));
    if (s < need || s >= need + 256) return false;
    const char* nm = reinterpret_cast<const char*>(c + p - 0x2C);
    name.assign(nm, strnlen(nm, 0x28));
    r.w = w, r.h = h, r.f = f;
    total = s;
    return true;
}

bool ReadFile(const fs::path& p, std::vector<uint8_t>& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return !out.empty();
}

// a PNG from the HD pack
bool LoadPng(const fs::path& p, GameImage& img) {
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> conv;
    UINT w = 0, h = 0;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
        FAILED(wic->CreateDecoderFromFilename(p.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) ||
        FAILED(dec->GetFrame(0, &frame)) || FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
        FAILED(conv->GetSize(&w, &h)) || w > 8192 || h > 8192)
        return false;
    img.w = int(w), img.h = int(h);
    img.rgba.resize(size_t(w) * h * 4);
    return SUCCEEDED(conv->CopyPixels(nullptr, w * 4, UINT(img.rgba.size()), img.rgba.data()));
}

}  // namespace

// the wanted textures by their names in the game (first match by prefix, the biggest copy wins), decoded; the HD pack's
// picture when there is one. Empty when the game's files are not found.
std::map<std::string, GameImage> LoadGameArt(const fs::path& game, const std::vector<std::pair<std::string, std::string>>& wanted) {
    std::map<std::string, GameImage> out;
    std::vector<uint8_t> d;
    std::error_code ec;
    const char* level = "Levels\\StartScreen.lvl_3";
    if (game.empty()) return out;
    if (fs::is_directory(game, ec) || game.extension() == ".xbe") {
        const fs::path dir = fs::is_directory(game, ec) ? game : game.parent_path();
        if (!ReadFile(dir / "Levels" / "StartScreen.lvl_3", d)) return out;
    } else {
        kernel::Disc disc;
        std::string error;
        if (!disc.Open(game, error) || !disc.Load(level, d)) return out;
    }
    if (d.size() < 0x100) return out;
    static const char kMagic[] = "SHINYBINSX3MaterialLibrary";
    struct Best {
        Found f;
        uint32_t area = 0;
    };
    std::map<std::string, Best> best;
    auto consider = [&](const std::string& name, const Found& f) {
        for (auto& [key, prefix] : wanted)
            if (!_strnicmp(name.c_str(), prefix.c_str(), prefix.size())) {
                Best& b = best[key];
                if (f.w * f.h > b.area) b.f = f, b.area = f.w * f.h;
                return;
            }
    };
    const uint32_t chunks = U32(d.data() + 4);
    for (uint32_t i = 0; i < chunks && 0x80 + i * 16 + 16 <= d.size(); i++) {
        const uint32_t off = U32(d.data() + 0x80 + i * 16 + 4), size = U32(d.data() + 0x80 + i * 16 + 8);
        if (size_t(off) + size > d.size() || size < 0x70) continue;
        const uint8_t* c = d.data() + off;
        if (std::memcmp(c, kMagic, sizeof(kMagic) - 1)) continue;
        const uint32_t count = U32(c + 0x60);
        uint32_t got = 0;
        std::string name;
        // from the width's position q: the pixel offset at q+0x38, the byte count again at q+0x3C
        for (size_t q = 0x2C; q + 0x40 <= size && got < count; q += 4) {
            Found f;
            uint32_t total = 0;
            if (!Record(c, size, q, f, name, total)) continue;
            const uint32_t px = U32(c + q + 0x38), again = U32(c + q + 0x3C);
            if (again == total && px && size_t(px) + LevelSize(f.f, f.w, f.h) <= size) {
                f.px = c + px;
                consider(name, f);
                got++;
            }
        }
        // HUD and font libraries: the pixels inline, after the byte count at q+0x38
        for (size_t q = 0x2C; !got && count && q + 0x44 <= size; q += 4) {
            Found f;
            uint32_t total = 0;
            if (!Record(c, size, q, f, name, total)) continue;
            if (U32(c + q + 0x38) == total && q + 0x3C + total <= size) {
                f.px = c + q + 0x3C;
                consider(name, f);
            }
        }
    }
    const fs::path pack = ExeDir() / "textures" / "replacement";
    for (auto& [key, b] : best) {
        if (!b.f.px) continue;
        const Found& f = b.f;
        GameImage img;
        const uint32_t bytes = LevelSize(f.f, f.w, f.h);
        const uint32_t shape[] = {f.f, f.w, f.h};
        uint64_t k = gpu::Hash(f.px, bytes, gpu::Hash(shape, sizeof(shape)));
        if (!k) k = 1;
        char file[96];
        std::snprintf(file, sizeof file, "%ux%u_%016llx_%s.png", f.w, f.h, static_cast<unsigned long long>(k), FormatName(f.f));
        if (fs::is_regular_file(pack / file, ec) && LoadPng(pack / file, img)) {
            out[key] = std::move(img);
            continue;
        }
        img.w = int(f.w), img.h = int(f.h);
        img.rgba.assign(size_t(f.w) * f.h * 4, 0);
        if (Compressed(f.f)) DecodeDxt(f.f, f.w, f.h, f.px, img.rgba.data());
        else DecodePlain(f.f, f.w, f.h, f.px, img.rgba.data());
        out[key] = std::move(img);
    }
    LOGR("launcher: %zu of %zu pictures from the game's start screen", out.size(), wanted.size());
    for (const auto& [key, name] : wanted)
        if (!out.count(key)) LOGR("launcher: not in the start screen: %s", name.c_str());
    return out;
}

}  // namespace app

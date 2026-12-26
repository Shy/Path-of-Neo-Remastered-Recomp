// Films (CRI Sofdec through sgMoviePlayer_CRI / sgTexture_Movie). LOCAL (PON)
//
// sgMoviePlayer_CRI::Update (0x165A99, game thread, once a frame) takes a decoded picture (mwPlyGetCurFrm 0x1D0A30),
// converts it (mwPlyFxCnvFrmARGB8888) and copies it into the back one of two 512x256 textures of sgTexture_Movie
// (textures [this+0x24/0x28], index [this+0x2c]): Lock 0x165380 = tex[1-idx] LockRect (flags 0, so the XDK blocks on
// the resource: D3D_BlockOnResource 0x221C50), Unlock 0x1653AD flips idx. The material binds tex[1-idx] (0x16535C).
// The film is drawn before Update in a frame, so the lock is of the texture drawn earlier that frame: the console's
// block waits for the GPU to read it first. 24 fps films on 30 frames a second: every 5th frame has no new picture.
//
// PON_FILMLOG=1: "film wrote ... seq N ... hash H" for every picture written; the renderer logs "film drawn present P
// ... hash H" for what it drew (gpu/d3d12.cpp). scripts/film_order.py matches them: no step back = no judder.
#define NOMINMAX
#include <windows.h>

#include <bit>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <map>
#include <string_view>

#include "app/app.h"
#include "gpu/film_hd.h"
#include "xdk/hle.h"
#include "game/levelselect.h"
#include "core/input.h"
#include <atomic>

namespace pon_net { bool Active(); bool FilmShared(); uint8_t FilmBoth(); bool AgreedStart(); bool OnGameThread(); }

// LOCAL (PON): START (Options) ends a full screen film. The game's pad hook (game_info.cpp) notes the button before the
// frame-rate latch, which holds one state while a film runs. A press made during a film never reaches the game.
namespace {
std::atomic<bool> g_start_down[4];
}
void PonFilmPad(int port, input::Pad& pad) {
    static bool keep[4];
    if (port < 0 || port > 3 || pon_net::Active()) return;
    const bool down = (pad.buttons & 0x10) != 0;
    g_start_down[port] = down;
    if (app::FilmFreshMs() < 500) keep[port] = down;
    else if (!down) keep[port] = false;
    if (keep[port]) pad.buttons &= uint16_t(~0x10);
}
namespace {
// the player told it is at its end stays there until it stops; only a new press counts
uint32_t SkipFilm(uint32_t ply, uint32_t status) {
    static const bool off = [] { const char* v = std::getenv("PON_SKIP"); return v && *v == '0'; }();
    static uint32_t ended = 0;
    static bool was = true;
    if (off || pon_net::Active()) return status;
    if (ended && ended == ply) {
        if (status == 2 || status == 3) return 3;
        ended = 0;
    }
    if (app::FilmFreshMs() > 500 || app::LauncherOverGame()) { was = true; return status; }
    if (status != 2) return status;
    input::Poll(0), input::Poll(1);
    const bool down = g_start_down[0] || g_start_down[1];
    const bool press = down && !was;
    was = down;
    if (!press) return status;
    ended = ply;
    LOGR("skip: START ends the film (player %08X)", ply);
    return 3;
}
}  // namespace

// LOCAL (PON): online co-op: a full screen film ends on the same game frame on both PCs. Each PC's decoder runs on its own clock (out of
// sync where the transition film of level 4:0 ended, one picture apart). So each says in its input that its film is over ("over" bit and
// the film's number, so a late one cannot end the next film), and both games are told "ended" only when both have said it. Until then the
// game reads "playing". START of either player (the agreed input) makes the film over on both.
namespace {
uint32_t g_over_frame = 0, g_films_over = 0, g_over_ply = 0, g_skip_film = ~0u;
uint8_t g_over_bits = 0;
bool g_full_film = false;  // the last picture written was a full screen one
uint32_t SharedFilm(uint32_t ply, uint32_t status) {
    static const bool skips = [] { const char* v = std::getenv("PON_SKIP"); return !(v && *v == '0'); }();
    static uint32_t at = 0;
    static bool was = true;
    const uint32_t frame = app::g_net_frame.load();
    bool press = false;
    if (frame != at) {
        const bool down = pon_net::AgreedStart();
        press = skips && down && !was && frame == at + 1;  // a button already held when a film comes up is not a press
        was = down, at = frame;
    }
    if (g_over_ply == ply) {
        if (status == 2 || status == 3) return 3;
        g_over_ply = 0;
    }
    if (status < 1 || status > 3) return status;
    if (press && g_full_film) {
        g_skip_film = g_films_over;
        LOGR("skip: START ends the film on both games (net frame %u)", frame);
    }
    if (status != 3 && !(status == 2 && g_skip_film == g_films_over)) return status;
    g_over_bits = uint8_t(2 | (g_films_over & 63) << 2), g_over_frame = frame;
    if (pon_net::FilmBoth() != g_over_bits) {
        if (g_full_film) app::NoteFilmPicture();  // still a film to everything that asks, on both PCs alike
        return 2;
    }
    LOGR("film: player %08X over on both games (net frame %u)", ply, frame);
    g_over_ply = ply, g_films_over++;
    return 3;
}
}  // namespace
// netplay.cpp, with this PC's input: the film bits, while the game still asks about a film that is over here
uint8_t PonFilmFlag() { return g_over_bits && app::g_net_frame.load() - g_over_frame <= 2 ? g_over_bits : uint8_t(0); }

namespace {
bool FilmLog() {
    static const bool on = std::getenv("PON_FILMLOG") != nullptr;
    return on;
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_001653AD);  // sgTexture_Movie Unlock: the back texture holds the new picture, make it current
X86_FUNC(sub_001653AD) {
    const uint32_t self = ctx.ecx;
    __imp__sub_001653AD(ctx, base);
    // LOCAL (PON) agent/cutcomposite: only a film that fills the screen is a cutscene (all of those are 512x256). The smaller ones are
    // pictures inside a level: 12:3's cinema screen (serpahfight_256, 256x128) and 17:0's power bubble (256x256). They used to
    // hold the whole level in the cutscene state while they ran. PON_FILM_ANYSIZE=1: as before
    static const bool any = std::getenv("PON_FILM_ANYSIZE") != nullptr;
    const uint32_t w = kernel::R32(self + 4), h = kernel::R32(self + 8);
    static uint32_t seen = 0;
    if ((w << 16 | h) != seen) seen = w << 16 | h, LOGR("film: pictures of %ux%u%s", w, h, w == 512 && h == 256 ? "" : ", inside the level: no cutscene");
    g_full_film = w == 512 && h == 256;
    if (any || (w == 512 && h == 256)) app::NoteFilmPicture();
    for (uint32_t i = 0; i < 2 && w == 512 && h == 256; i++)  // the wide screen code knows a film by its two pictures (xdk/d3d8.cpp PonFilmFill)
        if (const uint32_t t = kernel::R32(self + 0x24 + i * 4)) app::g_film_tex[i] = kernel::R32(t + 0x24 + 4) & 0x7FFFFFFFu;
    if (w == 512 && h == 256) gpu::filmhd::Wrote(kernel::R32(kernel::R32(self + 0x24 + (kernel::R32(self + 0x2c) & 1) * 4) + 0x24 + 4));
    if (!FilmLog() || w != 512 || h != 256) return;
    static uint32_t seq = 0;
    const uint32_t idx = kernel::R32(self + 0x2c) & 1;
    const uint32_t data = kernel::R32(kernel::R32(self + 0x24 + idx * 4) + 0x24 + 4) | 0x80000000u;  // D3D header + 4
    const uint32_t hash = uint32_t(
        std::hash<std::string_view>{}(std::string_view(static_cast<const char*>(kernel::HostPtr(data)), 512 * 256 * 4)));
    LOGI("film wrote idx %u seq %u data %08X hash %08X", idx, seq++, data, hash);
}

// LOCAL (PON) agent/cutcomposite: PON_FILMLOG=1: each picture CRI hands out: its number and its time in the film (MWS_PLY_FRM words 0..11),
// and when, on the log's clock: the film's clock against the sound's (cutscene_standard.md rule 5) and the pictures left out (rule 2).
X86_EXTERN_FUNC(__imp__sub_001D0A30);
X86_FUNC(sub_001D0A30) {
    const uint32_t ply = kernel::R32(ctx.esp + 4), frm = kernel::R32(ctx.esp + 8);
    __imp__sub_001D0A30(ctx, base);
    if (!frm || !kernel::R32(frm)) return;
    // word 7: pictures a second * 1000 (24000; wb_logo 30000)
    if (const uint32_t r = kernel::R32(frm + 28); r >= 10000 && r <= 60000 && kernel::R32(frm + 8) == 512) app::g_film_period_ns = int64_t(1e12 / r);
    if (kernel::R32(frm + 8) == 512 && kernel::R32(frm + 12) == 256) gpu::filmhd::Got(kernel::R32(frm + 32));
    if (!FilmLog()) return;
    // a stretch of over 80 ms without a picture: did this thread work, or was it kept waiting?
    static ULONGLONG cpu_then = 0;
    static auto then = std::chrono::steady_clock::now();
    ULONGLONG c = 0, e = 0, k = 0, u = 0, pk = 0, pu = 0;
    GetThreadTimes(GetCurrentThread(), reinterpret_cast<FILETIME*>(&c), reinterpret_cast<FILETIME*>(&e), reinterpret_cast<FILETIME*>(&k), reinterpret_cast<FILETIME*>(&u));
    GetProcessTimes(GetCurrentProcess(), reinterpret_cast<FILETIME*>(&c), reinterpret_cast<FILETIME*>(&e), reinterpret_cast<FILETIME*>(&pk), reinterpret_cast<FILETIME*>(&pu));
    static ULONGLONG proc_then = 0;
    const auto now = std::chrono::steady_clock::now();
    const double gap = std::chrono::duration<double, std::milli>(now - then).count();
    if (gap > 80 && gap < 1000)
        LOGR("film gap: %.0f ms before picture %u; this thread worked %.0f ms of it, the whole game %.0f ms", gap, kernel::R32(frm + 32),
             double(k + u - cpu_then) / 1e4, double(pk + pu - proc_then) / 1e4);
    then = now, cpu_then = k + u, proc_then = pk + pu;
    uint32_t w[12];
    for (uint32_t i = 0; i < 12; i++) w[i] = kernel::R32(frm + i * 4);
    LOGI("film got %08X: %X %d %d %d | %d %d %d %d | %d %d %d %d", ply, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11]);
}

// LOCAL (PON) agent/cutcomposite: the film clock. The game tells CRI (0x1659A7) that a blank comes 59.94 times a second, as on an
// NTSC television; its movie loop (0x1BFB50) gets one 60.000 times a second at every frame rate (d3d8.cpp BlockUntilVerticalBlank),
// so films ran 0.1 % fast against their sound: -44 ms at the end of a 55 s film. CRI is told 60. PON_FILM_CLOCK=0: the old rate.
X86_EXTERN_FUNC(__imp__sub_001CFF70);
X86_FUNC(sub_001CFF70) {
    const uint32_t init = kernel::R32(ctx.esp + 4);
    static const bool on = [] { const char* v = std::getenv("PON_FILM_CLOCK"); return !(v && v[0] == '0'); }();
    if (init) {
        const float was = std::bit_cast<float>(kernel::R32(init));
        if (on && was > 59.0f && was < 60.0f) kernel::W32(init, std::bit_cast<uint32_t>(60.0f));
        LOGR("film clock: the title says %.3f blanks a second, CRI is told %.3f", was, std::bit_cast<float>(kernel::R32(init)));
    }
    __imp__sub_001CFF70(ctx, base);
}

// LOCAL (PON): CRI mwPlyGetStat (cdecl, player): 1 prepares, 2 playing, 3 play end, 4 error. After a developer warp (levelselect.cpp, PON_WARP_SKIP=0
// off) every film reports "ended" at once, so the level's transition film and opening movies are skipped.
X86_EXTERN_FUNC(__imp__sub_001D7AD0);
X86_FUNC(sub_001D7AD0) {
    const uint32_t ply = kernel::R32(ctx.esp + 4);
    __imp__sub_001D7AD0(ctx, base);
    if (pon_ls::WarpSkipping()) {
        static uint32_t last = 99, calls = 0;
        if (ctx.eax != last || (++calls % 600) == 0) { last = ctx.eax; LOGR("levelselect: film status %u", ctx.eax); }
    }
    // test: PON_FILM_MAX=seconds ends every film after that long (walks through all films quickly; no button skips one in Extras)
    static const double film_max = [] { const char* v = std::getenv("PON_FILM_MAX"); return v ? std::atof(v) : 0.0; }();
    if (film_max > 0.0) {
        using clk = std::chrono::steady_clock;
        // each player its own time: another one that stands still was asked in between and set the time back (Extras)
        static std::map<uint32_t, clk::time_point> all;
        clk::time_point& began = all[ply];
        static std::map<uint32_t, uint32_t> states;
        if (states[ply] != ctx.eax) states[ply] = ctx.eax, LOGR("film: player %08X state %u", ply, ctx.eax);
        if (ctx.eax != 2) began = clk::time_point{};  // 1 prepares, 2 plays, 3 at its end, 4 error
        else if (began == clk::time_point{}) began = clk::now();
        else if (std::chrono::duration<double>(clk::now() - began).count() > film_max) {
            static uint32_t n = 0;
            if (n++ % 60 == 0) LOGR("film: player %08X told to be at its end (PON_FILM_MAX)", ply);
            ctx.eax = 3;
        }
    }
    if ((ctx.eax == 3 || ctx.eax == 2) && pon_ls::WarpSkipping()) {
        static uint32_t n = 0;
        if (n++ < 3) LOGR("levelselect: film ended early (warp skip)");
        ctx.eax = 4;
    }
    ctx.eax = SkipFilm(ply, ctx.eax);  // LOCAL (PON)
    if (pon_net::FilmShared() && pon_net::OnGameThread()) ctx.eax = SharedFilm(ply, ctx.eax);  // LOCAL (PON)
}

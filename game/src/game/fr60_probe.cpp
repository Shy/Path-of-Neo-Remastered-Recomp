// LOCAL (PON): frame-rate probe and two tick gates (agent fr60, bug sheet BUG-23/24/25/26/39). PON_FR60LOG=1 only; without it every hook
// here just runs the original. It logs, on every frame that runs logic, the logic state (Neo's position and focus energy,
// the game speed ramp [gc+0x2B0..0x2BC] that focus/bullet time uses, the input command flags) with the real time, and once
// a second the frames, ticks, physics steps and their dt, and how often each "once per frame" function of the frame
// function 0x44A80 ran on frames WITH and WITHOUT a logic tick. Same build at 30/60/144 fps gives comparable numbers.
#include "xdk/hle.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "app/app.h"
#include "core/input.h"
#include "core/log.h"

namespace fr60 {
bool g_tick_frame = true;  // set by hooks.cpp sub_00040D80: this frame runs at least one logic tick
bool On() { static const bool on = std::getenv("PON_FR60LOG") != nullptr; return on; }
}  // namespace fr60

namespace {
float RF(uint32_t a) { uint32_t v = kernel::R32(a); float f; std::memcpy(&f, &v, 4); return f; }
enum { kB48CB, k44154, k14ECBF, k3ED1A, k148C1F, kC5BFF, kRimTrig, kRimOn, kTextPage, kSubtitle, kN };
const char* kNames[kN] = {"B48CB", "44154", "14ECBF", "3ED1A", "148C1F", "C5BFF", "rimTrig", "rimTrigOn", "textPage", "subtitle"};
uint32_t g_calls[kN][2];  // [fn][0 = frame without tick, 1 = tick frame]
uint32_t g_phys = 0, g_frames = 0;
double g_phys_dt = 0;
void Count(int k) { if (fr60::On()) g_calls[k][fr60::g_tick_frame ? 1 : 0]++; }
double Now() {
    static const auto t0 = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}
}  // namespace

void PonFr60Phys(float dt) { if (fr60::On()) { g_phys++; g_phys_dt += dt; } }

// called from hooks.cpp sub_00161208 (frame end of the renderer), once per drawn frame
void PonFr60FrameEnd() {
    if (!fr60::On()) return;
    g_frames++;
    const double t = Now();
    const uint32_t gs = kernel::R32(0x2EEC54), gc = kernel::R32(0x2EEC5C);
    const uint32_t pl = gs ? kernel::R32(gs + 0x144) : 0;
    {   // PON_FR60_ANCHOR=L:S: the pad script (XBE_PAD_SCRIPT_ANCHOR=1) starts PON_FR60_ANCHOR_TICKS (300) logic ticks after
        // Neo is first seen in that level, so the presses land in free control however slow the start was
        static const char* want = std::getenv("PON_FR60_ANCHOR");
        static const unsigned long long wait = std::getenv("PON_FR60_ANCHOR_TICKS") ? std::strtoull(std::getenv("PON_FR60_ANCHOR_TICKS"), nullptr, 10) : 300;
        static unsigned long long seen = 0; static bool fired = false;
        unsigned wl = 0, ws = 0;
        if (want && !fired && pl && std::sscanf(want, "%u:%u", &wl, &ws) == 2 && kernel::R32(gs + 0x120) == wl && kernel::R32(gs + 0x124) == ws) {
            const unsigned long long tk = app::g_game_ticks.load();
            if (!seen) seen = tk ? tk : 1;
            if (tk - seen >= wait) { fired = true; input::SetScriptAnchor(); LOGI("fr60: pad script anchor at t %.3f tick %llu", t, tk); }
        }
    }
    if (fr60::g_tick_frame && pl && gc) {
        LOGI("fr60: t %.4f tk %llu pos %.3f %.3f %.3f foc %.3f spd %.4f tgt %.4f k %.4f ramp %.3f pause %u cmd %08X lvl %u:%u fdt %.5f", t,
             (unsigned long long)app::g_game_ticks.load(), RF(pl + 0x70), RF(pl + 0x74), RF(pl + 0x78), RF(pl + 0x3D0),
             RF(gc + 0x2B0), RF(gc + 0x2BC), RF(gc + 0x2B4), RF(gc + 0x2B8), kernel::R32(0x2EEC94) >> 8 & 0xFF,
             kernel::R32(0x2EED68), kernel::R32(gs + 0x120), kernel::R32(gs + 0x124), RF(0x2EED2C));
    }
    static double last = 0;
    static unsigned long long ticks_last = 0;
    if (t - last >= 1.0) {
        const unsigned long long tk = app::g_game_ticks.load();
        char buf[512]; int n = 0;
        for (int k = 0; k < kN; k++) n += std::snprintf(buf + n, sizeof buf - n, " %s %u/%u", kNames[k], g_calls[k][1], g_calls[k][0]);
        uint32_t v410 = 0;
        if (gs && kernel::R32(gs + 0x410)) v410 = kernel::R32(kernel::R32(kernel::R32(gs + 0x410)) + 8);
        LOGI("fr60sec: t %.2f fps %.1f frames %u ticks %llu phys %u dt %.5f calls(tick/notick)%s v410 %08X", t, app::GameFps(), g_frames,
             tk - ticks_last, g_phys, g_phys ? g_phys_dt / g_phys : 0.0, buf, v410);
        std::memset(g_calls, 0, sizeof g_calls);
        g_frames = 0; g_phys = 0; g_phys_dt = 0; ticks_last = tk; last = t;
    }
}

// the "once per frame" functions of 0x44A80 (outside the tick loop 0x44C56..0x44D21)
X86_EXTERN_FUNC(__imp__sub_000B48CB);
// LOCAL (PON) fr60, BUG-25: two of them count FRAMES as logic time. Above 30 fps they now run only on frames with a logic
// tick (at 30 fps every frame has one, so nothing changes there):
//  0xB48CB removes an actor marked done ([a+0x94] = -1) after its counter [a+0x49C] reaches 2 (list +0x150) or 3 (list
//  +0x14C), +1 per call: at 144 fps that was inside one tick, so the body / ragdoll got no last world updates.
//  0x44154 handles the pause button and its 45-frame cooldown [0x2EEC74] (1.5 s at 30, 0.31 s at 144); the pad latch only
//  shows a press on a tick frame anyway. PON_FR60_NOGATE=1 runs them every frame (old behaviour, A/B tests).
static bool GateToTick() {
    static const bool off = std::getenv("PON_FR60_NOGATE") != nullptr;
    return !off && !fr60::g_tick_frame && app::GameFps() > 30.0;
}
X86_FUNC(sub_000B48CB) { if (GateToTick()) { ctx.esp += 4; return; } Count(kB48CB); __imp__sub_000B48CB(ctx, base); }  // dead actor removal
X86_EXTERN_FUNC(__imp__sub_00044154);
X86_FUNC(sub_00044154) { if (GateToTick()) { ctx.esp += 4; return; } Count(k44154); __imp__sub_00044154(ctx, base); }  // pause + cooldown
extern void PonPackTest(X86Context& ctx);  // LOCAL (PON): area.cpp, PON_PACK_PUT / PON_PACK_TOUR
X86_EXTERN_FUNC(__imp__sub_0014ECBF);
X86_FUNC(sub_0014ECBF) { Count(k14ECBF); PonPackTest(ctx); __imp__sub_0014ECBF(ctx, base); }  // resource manager "finished loading" check
X86_EXTERN_FUNC(__imp__sub_0003ED1A);
X86_FUNC(sub_0003ED1A) { Count(k3ED1A); __imp__sub_0003ED1A(ctx, base); }  // popup object at 0x2EEC14 (button driven)
X86_EXTERN_FUNC(__imp__sub_00148C1F);
X86_FUNC(sub_00148C1F) { Count(k148C1F); __imp__sub_00148C1F(ctx, base); }  // camera manager update
X86_EXTERN_FUNC(__imp__sub_000C5BFF);
X86_FUNC(sub_000C5BFF) { Count(kC5BFF); __imp__sub_000C5BFF(ctx, base); }  // BG prop culling / ambient emitters
// RIM (level script) trigger commands, BUG-39: the handlers registered at 0x12B493 (TriggerTouched / group, 0x12A455) and
// 0x12B4F5 (IsTriggerOn, 0x12A9C7). Counted to see whether level scripts test triggers on logic ticks only.
X86_EXTERN_FUNC(__imp__sub_0012A455);
X86_FUNC(sub_0012A455) { Count(kRimTrig); __imp__sub_0012A455(ctx, base); }
X86_EXTERN_FUNC(__imp__sub_0012A9C7);
X86_FUNC(sub_0012A9C7) { Count(kRimOn); __imp__sub_0012A9C7(ctx, base); }
// BUG-24 prompts: text paging countdown ([o+0xA0] frames, 0x146772, called from 0x14693B) and the subtitle overlay update
// (0xF5F31: subtitle queue, a cancelled line stays at least 30 FRAMES [o+0x2C4], "cancelled after only %d frames"). Counted to see whether these frame counts run on frames without a tick.
X86_EXTERN_FUNC(__imp__sub_00146772);
X86_FUNC(sub_00146772) { Count(kTextPage); __imp__sub_00146772(ctx, base); }
X86_EXTERN_FUNC(__imp__sub_000F5F31);
X86_FUNC(sub_000F5F31) { Count(kSubtitle); __imp__sub_000F5F31(ctx, base); }

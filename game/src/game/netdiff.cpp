// LOCAL (PON): agent/netdiff: state-diff tool for the online co-op lockstep divergence (research/log_netdiff.md).
// PON_NET_DIFF=<path prefix> turns it on (needs deterministic mode / a net session). For the game frames in
// PON_NET_DIFF_FRAMES (ranges "a-b,c-d", default 0-12,165-200: the start and the warp's level load) it writes, per instance:
//   <prefix>.tick  one line per frame: the frame-tick routine 0x40D80's inputs/outputs and the clock globals it reads
//   <prefix>.calls every update of the "jitter" objects (0xAB5CC -> 0xA9F5F -> rand wrapper 0x4BE19) with this, vtable and
//                  the guest return-address chain (ebp walk), so two instances name the object one of them lacks
// PON_NET_DIFF_MEM=f1,f2: every committed guest page 0x10000..0x04000000 at those frames -> <prefix>.mem<f>.bin
// (record: u32 va, u32 size, bytes). scripts/netdiff_compare.py diffs two instances.
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "core/log.h"
#include "xdk/hle.h"
#include "kernel/memory.h"

namespace pon_net { bool Active(); uint32_t Frame(); bool OnGameThread(); }

namespace pon_netdiff {
namespace {
struct Cfg {
    std::string prefix;
    std::vector<std::pair<uint32_t, uint32_t>> frames;
    std::vector<uint32_t> mem_at;
};
const Cfg& C() {
    static const Cfg c = [] {
        Cfg r;
        if (const char* e = std::getenv("PON_NET_DIFF")) r.prefix = e;
        const char* fr = std::getenv("PON_NET_DIFF_FRAMES");
        for (const char* q = fr && *fr ? fr : "0-12,165-200"; *q;) {
            const uint32_t a = uint32_t(std::strtoul(q, const_cast<char**>(&q), 10));
            uint32_t b = a;
            if (*q == '-') b = uint32_t(std::strtoul(q + 1, const_cast<char**>(&q), 10));
            r.frames.emplace_back(a, b);
            while (*q == ',') q++;
        }
        if (const char* e = std::getenv("PON_NET_DIFF_MEM"))
            for (const char* q = e; *q;) { r.mem_at.push_back(uint32_t(std::strtoul(q, const_cast<char**>(&q), 10))); while (*q == ',') q++; }
        return r;
    }();
    return c;
}
bool On() { return !C().prefix.empty() && pon_net::Active(); }
bool Want(uint32_t f) {
    for (const auto& [a, b] : C().frames)
        if (f >= a && f <= b) return true;
    return false;
}
FILE* Open(const char* ext) {
    std::string p = C().prefix + ext;
    FILE* f = std::fopen(p.c_str(), "w");
    if (f) setvbuf(f, nullptr, _IOFBF, 1 << 16);
    return f;
}
float RF(uint32_t a) { uint32_t v = kernel::R32(a); float f; std::memcpy(&f, &v, 4); return f; }
bool GuestPtr(uint32_t p) { return (p >= 0x10000 && p < 0x04000000) || (p >= 0x80000000u && p < mem::PhysicalEnd()); }

// guest return addresses: [esp] at entry, then the ebp chain
std::string Chain(X86Context& ctx, int depth) {
    char b[24];
    std::string s;
    std::snprintf(b, sizeof b, "%X", kernel::R32(ctx.esp));
    s += b;
    uint32_t e = ctx.ebp;
    for (int i = 0; i < depth && GuestPtr(e) && e > ctx.esp && e - ctx.esp < 0x100000; i++) {
        const uint32_t r = kernel::R32(e + 4);
        std::snprintf(b, sizeof b, "<%X", r);
        s += b;
        const uint32_t n = kernel::R32(e);
        if (n <= e) break;
        e = n;
    }
    return s;
}
}  // namespace

// hooks.cpp TickCount: around the frame-tick routine (before = true: inputs, false: results)
void Tick(X86Context& ctx, bool before, uint32_t arg_byte, uint32_t out) {
    if (!On() || !pon_net::OnGameThread()) return;
    const uint32_t f = pon_net::Frame();  // already counted: the frame now starting is f-1
    if (!f || !Want(f - 1)) return;
    static FILE* t = Open(".tick");
    if (!t) return;
    const uint32_t gp = kernel::R32(0x2EF594);
    std::fprintf(t, "%u %s eax=%X out=%u arg=%02X p144=%X A4=%g A8=%g AC=%u B0=%g B4=%g B8=%g CC=%g C4=%g C8=%g step=%g fc=%u\n",
                 f - 1, before ? "pre " : "post", before ? 0u : ctx.eax, GuestPtr(out) ? kernel::R32(out) : 0xFFFFFFFFu,
                 arg_byte & 0xFF, GuestPtr(gp) ? kernel::R32(gp + 0x144) : 0xFFFFFFFFu, RF(0x2EECA4), RF(0x2EECA8),
                 kernel::R32(0x2EECAC), RF(0x2EECB0), RF(0x2EECB4), RF(0x2EECB8), RF(0x2EECCC), RF(0x2EECC4), RF(0x2EECC8),
                 RF(0x2E14A4), kernel::R32(0x2EEC8C));
    std::fflush(t);
}

void Call(X86Context& ctx, const char* what) {
    if (!On() || !pon_net::OnGameThread()) return;
    const uint32_t f = pon_net::Frame();
    if (!Want(f) && !Want(f - 1)) return;
    static FILE* c = Open(".calls");
    if (!c) return;
    const uint32_t th = ctx.ecx;
    std::fprintf(c, "%u %s this=%X vt=%X ret=%s\n", f, what, th, GuestPtr(th) ? kernel::R32(th) : 0u, Chain(ctx, 10).c_str());
    std::fflush(c);
}

// netplay.cpp FrameStart: frame f is about to start (the state the previous frames left)
void FrameStart(uint32_t f) {
    if (!On()) return;
    if (std::find(C().mem_at.begin(), C().mem_at.end(), f) == C().mem_at.end()) return;
    const std::string p = C().prefix + ".mem" + std::to_string(f) + ".bin";
    FILE* o = std::fopen(p.c_str(), "wb");
    if (!o) return;
    uint64_t total = 0;
    for (uint32_t va = 0x10000; va < 0x04000000;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(kernel::HostPtr(va), &mbi, sizeof mbi)) break;
        const uintptr_t end = uintptr_t(mbi.BaseAddress) + mbi.RegionSize;
        uint32_t next = uint32_t(std::min<uintptr_t>(end - uintptr_t(kernel::HostPtr(0)), 0x04000000));
        if (next <= va) next = va + 0x1000;
        if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            const uint32_t size = next - va;
            std::fwrite(&va, 4, 1, o);
            std::fwrite(&size, 4, 1, o);
            std::fwrite(kernel::HostPtr(va), 1, size, o);
            total += size;
        }
        va = next;
    }
    std::fclose(o);
    LOGR("netdiff: frame %u: %.1f MB of committed guest memory -> %s", f, total / 1048576.0, p.c_str());
}
}  // namespace pon_netdiff

// 0x16AACE (thiscall, 1 arg, ret 4): TRY to take the world's busy flag [0x33EBEC] (taken by the renderer side through the
// spinning lock 0x14AACF from 0x14E755 and 0x162090, freed by 0x16AB06). The game thread's per-frame world updates only
// TRY it: 0x159438 (from 0x159447: the world update 0x1593E3, which runs the view's jitter object 0xAB5CC and more) and
// 0x16AE1E (from 0x16AE44: the environment update 0x1587CA). When the flag is held at that moment the update is SKIPPED
// for the frame: host timing decides game state (the lockstep divergence: 3 rand calls fewer per frame on one PC).
// In deterministic mode those two tries wait for the flag instead (PON_NET_TRYWAIT=0: old behaviour, failures logged).
X86_EXTERN_FUNC(__imp__sub_0016AACE);
X86_FUNC(sub_0016AACE) {
    const uint32_t ret = kernel::R32(ctx.esp);
    if (!pon_net::Active() || (ret != 0x15944C && ret != 0x16AE49) || !pon_net::OnGameThread()) {
        if (pon_net::Active()) {  // who else takes the flag (deadlock check: the holder must never wait for the game thread)
            static std::mutex m;
            static int n = 0;
            std::lock_guard lock(m);
            if (n < 12 && ret == 0x14AAEB) {
                n++;
                // 0x14AACF's own caller: [esp+4] arg, then 0x14AACF pushed esi, edi before calling: its return at [esp+0x10]
                LOGR("netdiff: busy flag lock (spinning) on %s thread %X, caller %X", pon_net::OnGameThread() ? "the GAME" : "another",
                     kernel::Current() ? kernel::Current()->id : 0, kernel::R32(ctx.esp + 0x10));
            }
        }
        __imp__sub_0016AACE(ctx, base);
        return;
    }
    static const bool wait = [] { const char* v = std::getenv("PON_NET_TRYWAIT"); return !(v && *v == '0'); }();
    const uint32_t esp = ctx.esp, arg = kernel::R32(ctx.esp + 4), self = ctx.ecx;
    __imp__sub_0016AACE(ctx, base);
    if (ctx.eax & 0xFF) return;
    static uint32_t fails = 0;
    const uint32_t f = pon_net::Frame();
    if (++fails <= 40) LOGR("netdiff: world busy flag held at frame %u (try from %X)%s", f, ret, wait ? ": waiting for it (det mode)" : ": update SKIPPED");
    pon_netdiff::Call(ctx, ret == 0x15944C ? "busy-159438" : "busy-16AE1E");
    if (!wait) return;
    const auto t0 = GetTickCount64();
    LARGE_INTEGER q0;
    QueryPerformanceCounter(&q0);
    for (int i = 0;; i++) {
        if (i < 64) SwitchToThread(); else Sleep(1);
        ctx.esp = esp;
        kernel::W32(esp, ret);
        kernel::W32(esp + 4, arg);
        ctx.ecx = self;
        __imp__sub_0016AACE(ctx, base);
        if (ctx.eax & 0xFF) break;
        if (GetTickCount64() - t0 > 5000) {  // never hang: a flag held for 5 s is a bug of this wait (logged), the frame skips as before
            LOGE("netdiff: TIMEOUT!!! world busy flag still held after 5 s at frame %u (try from %X): skipping as the title does - IN NETPLAY THIS IS A DESYNC", f, ret);
            return;
        }
    }
    LARGE_INTEGER q1, qf;
    QueryPerformanceCounter(&q1);
    QueryPerformanceFrequency(&qf);
    const double ms = double(q1.QuadPart - q0.QuadPart) * 1000.0 / double(qf.QuadPart);
    static double total = 0, worst = 0;
    static uint32_t over4 = 0;
    total += ms;
    worst = std::max(worst, ms);
    over4 += ms > 4;
    LOGR("netdiff: waitms %.3f frame %u site %X", ms, f, ret);  // every wait (p99 from the log)
    if (fails <= 40 || ms > 4) LOGR("netdiff: got the world busy flag after %.0f ms (frame %u; waits %u, total %.0f ms, max %.0f ms, %u over 4 ms)", ms, f, fails, total, worst, over4);
    else if (fails % 100 == 0) LOGR("netdiff: busy-flag waits %u, total %.0f ms, max %.0f ms, %u over 4 ms", fails, total, worst, over4);
}

// 0xB2AD7 (cdecl: gs, actor): the actor's "active this frame" test (clears [actor+0x8A] bit 2, sets it when in view:
// 0xABA1B, 0x45180, frustum 0x4C4B8). Player 2's bit had a 4-frame period with a different phase on the two games (cy1).
// PON_NET_P2DUMP range: log every call for player 2 with its inputs and result.
namespace coop { uint32_t PlayerEntity(int i); }
X86_EXTERN_FUNC(__imp__sub_000B2AD7);
X86_FUNC(sub_000B2AD7) {
    static uint32_t d0 = 1, d1 = 0;
    static const bool parsed = [] { if (const char* e = std::getenv("PON_NET_P2DUMP")) std::sscanf(e, "%u-%u", &d0, &d1); return true; }();
    (void)parsed;
    const uint32_t actor = kernel::R32(ctx.esp + 8), gs = kernel::R32(ctx.esp + 4);
    const uint32_t f = pon_net::Active() ? pon_net::Frame() : 0;
    const bool log = pon_net::Active() && f >= d0 && f <= d1 && actor && actor == coop::PlayerEntity(1);
    uint32_t vis = 0, visf = 0;
    if (log) { vis = kernel::R32(actor + 0x1A0); visf = vis ? kernel::R32(vis) : 0; }
    const uint32_t f88 = log ? kernel::R32(actor + 0x88) : 0;
    uint32_t s1b0 = 0, fr = 0;
    if (log) {
        const uint32_t s = kernel::R32(0x2EF594);
        s1b0 = s ? kernel::R32(s + 0x1B0) : 0;
        const uint32_t cam = kernel::R32(0x2EEC5C);
        if (cam) for (uint32_t o = 0; o < 6 * 16; o += 4) fr = fr * 31 + kernel::R32(cam + 0x1D4 + o);
    }
    __imp__sub_000B2AD7(ctx, base);
    if (log)
        LOGR("p2act t=%u s1b0 %08X frustum %08X | ret %u f88 %08X->%08X vis %08X [%08X] gs144 %08X gs164 %08X f94 %08X f498 %u thread %X", f, s1b0, fr, ctx.eax & 0xFF, f88,
             kernel::R32(actor + 0x88), vis, visf, kernel::R32(gs + 0x144), kernel::R32(gs + 0x164), kernel::R32(actor + 0x94),
             kernel::R32(actor + 0x498) & 0xFF, kernel::Current() ? kernel::Current()->id : 0);
}

// 0x4BE58: builds a camera's view frustum planes (+0x1D4, read by the "active" test 0x4C4B8). Log who calls it, per frame.
X86_EXTERN_FUNC(__imp__sub_0004BE58);
X86_FUNC(sub_0004BE58) {
    static uint32_t d0 = 1, d1 = 0;
    static const bool parsed = [] { if (const char* e = std::getenv("PON_NET_P2DUMP")) std::sscanf(e, "%u-%u", &d0, &d1); return true; }();
    (void)parsed;
    const uint32_t ret = kernel::R32(ctx.esp), ecx = ctx.ecx, a1 = kernel::R32(ctx.esp + 4);
    // inputs (ps3, fix v2: the planes still differ at t=397): camera regions the builder reads + the screen globals
    uint32_t hin[6] = {}, w[6] = {};
    if (a1) {
        static const uint32_t rg[6][2] = {{0x00, 0x40}, {0x40, 0x70}, {0x70, 0x94}, {0x94, 0x114}, {0x238, 0x290}, {0x290, 0x400}};
        for (int i = 0; i < 6; i++) for (uint32_t o = rg[i][0]; o < rg[i][1]; o += 4) hin[i] = hin[i] * 31 + kernel::R32(a1 + o);
        static const uint32_t wo[6] = {0x48, 0x4C, 0x70, 0x84, 0x88, 0x8C};
        for (int i = 0; i < 6; i++) w[i] = kernel::R32(a1 + wo[i]);
    }
    __imp__sub_0004BE58(ctx, base);
    const uint32_t f = pon_net::Active() ? pon_net::Frame() : 0;
    if (pon_net::Active() && f >= d0 && f <= d1) {
        const uint32_t cam = kernel::R32(0x2EEC5C);
        uint32_t fr = 0;
        if (cam) for (uint32_t o = 0; o < 6 * 16; o += 4) fr = fr * 31 + kernel::R32(cam + 0x1D4 + o);
        LOGR("frustum t=%u from %X ecx %08X a1 %08X cam %08X hash %08X game %d thread %X | in %08X %08X %08X %08X %08X %08X | 48 %08X 4C %08X 70 %08X "
             "84 %08X 88 %08X 8C %08X | g %08X %08X %08X | dt %08X eca8 %08X ecc4 %08X ecc8 %08X f5a4 %08X 328328 %08X 32c534 %08X",
             f, ret, ecx, a1, cam, fr, pon_net::OnGameThread() ? 1 : 0, kernel::Current() ? kernel::Current()->id : 0, hin[0], hin[1], hin[2], hin[3],
             hin[4], hin[5], w[0], w[1], w[2], w[3], w[4], w[5], kernel::R32(0x2EF260), kernel::R32(0x2EF264), kernel::R32(0x2EF270),
             kernel::R32(0x2E14A4), kernel::R32(0x2EECA8), kernel::R32(0x2EECC4), kernel::R32(0x2EECC8), kernel::R32(0x2EF5A4), kernel::R32(0x328328),
             kernel::R32(0x32C534));
    }
}

// 0x1587CA: the environment update (rain 0x3126A0.., [0x3126F0], sign [0x2E1154]): these differ A/B at frame 395 (pc1).
// Count its calls per lockstep frame and who makes them (PON_NET_ENVLOG=1: every call in the PON_NET_P2DUMP range + a
// per-frame summary from frame 150 on, plus the first 40 calls on threads other than the game thread).
// THE FIX (2nd lockstep divergence): the loading screen's tick 0x16AE1E (thread 0x1C, from 0x16AE7B, ~every 54 ms while a
// level loads) updates the environment once per loading-screen frame: how many times depends on how long the load takes
// on each PC (dc1: 223 vs 14 calls before frame 0, 55 vs 57 at the frame-174 level load). The environment state then feeds
// the camera, its frustum (0x4BE58 -> [cam+0x1D4]), player 2's "active" test 0xB2AD7 ([+0x88] bit 0x40000, 4-frame phase)
// and from there the game state. In deterministic / net mode only the FIRST off-game-thread call runs (its one-time setup,
// at frame 0 on every PC); later loading-screen calls are skipped, so the environment only moves with lockstep frames.
// PON_NET_ENVFIX=0: the old behaviour.
X86_EXTERN_FUNC(__imp__sub_001587CA);
X86_FUNC(sub_001587CA) {
    static const bool on = std::getenv("PON_NET_ENVLOG") != nullptr;
    static const bool fix = [] { const char* v = std::getenv("PON_NET_ENVFIX"); return !(v && *v == '0'); }();
    if (fix && pon_net::Active() && !pon_net::OnGameThread()) {
        static std::atomic<uint32_t> calls{0};
        const uint32_t n = calls.fetch_add(1);
        // pq5 (the first call allowed): still different at frame 1 (A 0x3126C0 = 9.97, B 6.82 = seconds of loading; init bits
        // [0x312738] 1 vs 3): the update runs on the loading thread's wall clock, so even its first call depends on the PC.
        // PON_NET_ENVFIX=1 (default): skip every loading-screen call; =first: let the first one run (the pe build).
        static const bool first_ok = [] { const char* v = std::getenv("PON_NET_ENVFIX"); return v && !std::strcmp(v, "first"); }();
        if (n > 0 || !first_ok) {
            if ((on && n < 40) || n == 0) LOGR("envupd: loading-screen call #%u skipped (det mode) at frame %u", n, pon_net::Frame());
            ctx.esp += 4;  // thiscall, plain ret: skip the body
            return;
        }
        LOGR("envupd: first loading-screen environment update runs (frame %u); later ones are skipped in det mode", pon_net::Frame());
    }
    if (!on || !pon_net::Active()) { __imp__sub_001587CA(ctx, base); return; }
    static uint32_t d0 = 1, d1 = 0;
    static const bool parsed = [] { if (const char* e = std::getenv("PON_NET_P2DUMP")) std::sscanf(e, "%u-%u", &d0, &d1); return true; }();
    (void)parsed;
    const uint32_t ret = kernel::R32(ctx.esp), f = pon_net::Frame();
    const bool game = pon_net::OnGameThread();
    const uint32_t b54 = kernel::R32(0x2E1154), bf0 = kernel::R32(0x3126F0);
    __imp__sub_001587CA(ctx, base);
    static uint32_t other = 0, last_f = ~0u, n_in_f = 0;
    if (f != last_f) { last_f = f; n_in_f = 0; }
    n_in_f++;
    if (!game && other < 40) { other++; LOGR("envupd: NOT game thread %X, frame %u from %X", kernel::Current() ? kernel::Current()->id : 0, f, ret); }
    if ((f >= d0 && f <= d1) || n_in_f > 1)
        LOGR("envupd t=%u #%u from %X game %d 2E1154 %08X->%08X 3126F0 %08X->%08X", f, n_in_f, ret, game ? 1 : 0, b54, kernel::R32(0x2E1154), bf0,
             kernel::R32(0x3126F0));
}

// the jitter objects' updates (the rand wrapper's callers that differ between two games at frame 1)
X86_EXTERN_FUNC(__imp__sub_000AB5CC);
X86_FUNC(sub_000AB5CC) {
    pon_netdiff::Call(ctx, "AB5CC");
    __imp__sub_000AB5CC(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_000A9F5F);
X86_FUNC(sub_000A9F5F) {
    pon_netdiff::Call(ctx, "A9F5F");
    __imp__sub_000A9F5F(ctx, base);
}

// pu4 (fix v2): the main view's matrix [view+0x238..0x290] changes between the render's 2nd and 3rd view prepare
// (0xA86B1 .. 0xA87F2) on one game and not on the other (A at t=396, B at t=397) -> different frustum -> player 2's
// "active" bit. Find the writer: in the PON_NET_P2DUMP range, hash the view matrix around the render's callees.
namespace {
uint32_t ViewHash() {
    const uint32_t v = kernel::R32(0x2EEC5C);
    uint32_t h = 0;
    if (v) for (uint32_t o = 0x238; o < 0x290; o += 4) h = h * 31 + kernel::R32(v + o);
    return h;
}
bool InP2Range() {
    static uint32_t d0 = 1, d1 = 0;
    static const bool parsed = [] { if (const char* e = std::getenv("PON_NET_P2DUMP")) std::sscanf(e, "%u-%u", &d0, &d1); return true; }();
    (void)parsed;
    const uint32_t f = pon_net::Active() ? pon_net::Frame() : 0;
    return pon_net::Active() && f >= d0 && f <= d1;
}
uint32_t g_last_view_hash = 0;
void ViewWatch(X86Context& ctx, const char* name, bool after) {
    if (!InP2Range()) return;
    const uint32_t h = ViewHash();
    if (h != g_last_view_hash)
        LOGR("viewm t=%u %s %s ret %X: view %08X matrix %08X -> %08X thread %X", pon_net::Frame(), after ? "after" : "before", name,
             kernel::R32(ctx.esp), kernel::R32(0x2EEC5C), g_last_view_hash, h, kernel::Current() ? kernel::Current()->id : 0);
    g_last_view_hash = h;
}
}  // namespace
#define PON_VIEW_WATCH(addr, name)                                   \
    X86_EXTERN_FUNC(__imp__sub_##addr);                              \
    X86_FUNC(sub_##addr) {                                           \
        const uint32_t ret_ = kernel::R32(ctx.esp);                  \
        (void)ret_;                                                  \
        ViewWatch(ctx, name, false);                                 \
        __imp__sub_##addr(ctx, base);                                \
        ViewWatch(ctx, name, true);                                  \
    }
PON_VIEW_WATCH(0015F1CC, "15F1CC")
PON_VIEW_WATCH(0015F134, "15F134")
PON_VIEW_WATCH(0015F30D, "15F30D")
PON_VIEW_WATCH(000A82FC, "A82FC")
// LOCAL (PON) agent/objsmooth: 0x15F444, 0xA83C9 and 0xA8647 are hooked in objsmooth.cpp, which calls this
namespace pon_netdiff { void ViewWatchHook(X86Context& ctx, const char* name, bool after) { ViewWatch(ctx, name, after); } }
PON_VIEW_WATCH(000A7E72, "A7E72")
PON_VIEW_WATCH(0011209F, "11209F")

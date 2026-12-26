// LOCAL (PON): online co-op: level parts loaded during play arrive on the same game frame on both PCs.
//
// The title loads in the background: a job worker (0x16C1DE: read, unpack, put the actors and the geometry in) and a file reader
// (0x157372). Both ran at the PC's own speed, so a part was in some frames later on the PC with the slower disk or processor; the
// characters, the streaming heap and then the players themselves differed (the user's first game with a laptop, 2026-12-26: "out of
// sync" a minute into level 3; seen again here with PON_SLOW_READ on one side, scripts/slowpair.py).
//
// Now, in lockstep only: the two workers wait at a gate that is open only at the start of a game frame (netplay.cpp FrameStart), and the
// frame does not start before they have nothing left to do. A job asked for in frame N is done when frame N+1 starts, on every PC.
// The gate is also open while the game thread itself waits: asleep, or in a loading loop that starts no frames (kStuckMs).
// Sound banks too: a cutscene asks for its sound (script command RimLoadSound) and waits for it (RimGetIsSoundLoaded). Such a
// request has more to do after its disk read (register the sounds, wait for them), one step a sound update, so the shot cut landed
// some frames apart. They are finished at the gate as well.
// Single player and split screen: none of this runs. PON_NET_LOADGATE=0: as before.
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string>

#include "core/log.h"
#include "xdk/hle.h"

namespace pon_net { bool Active(); uint32_t Frame(); bool OnGameThread(); }

namespace pon_netload {
namespace {
constexpr uint32_t kQueue = 0x30FDE8;      // -> the job manager: +0x28 jobs not finished, +0x150 jobs waiting
constexpr uint32_t kReadList = 0x311E44;   // the file reader's list: a request leaves it when all of it is read
constexpr uint64_t kStuckMs = 250, kGiveUpMs = 3000;
std::atomic<bool> g_open{true}, g_asleep{false};
std::atomic<int> g_busy{0};
std::atomic<uint32_t> g_done{0};
std::atomic<uint64_t> g_frame_at{0};
std::atomic<X86Context*> g_worker{nullptr};
// where a stuck worker is: the words on its stack that look like return addresses
void LogWhere(const char* who, X86Context* c) {
    if (!c) return;
    char s[700];
    int n = 0, found = 0;
    const uint32_t esp = c->esp;
    for (uint32_t a = esp; a < esp + 0x800 && found < 60 && !IsBadReadPtr(kernel::HostPtr(a), 4); a += 4) {
        const uint32_t v = kernel::R32(a);
        if (v > 0x11000 && v < 0x230000) n += std::snprintf(s + n, sizeof s - n, "%X ", v), found++;
    }
    LOGE("netload: %s at esp %08X: %s", who, esp, s);
}

bool On() {
    static const bool off = [] { const char* v = std::getenv("PON_NET_LOADGATE"); return v && *v == '0'; }();
    return !off && pon_net::Active();
}
bool MayRun() {
    return !On() || g_open.load() || g_asleep.load() || GetTickCount64() - g_frame_at.load() > kStuckMs;
}
X86Context* g_ctx = nullptr;  // the game thread's, at the call of pon_net::FrameStart (hooks.cpp)
uint32_t Guest(uint32_t fn, uint32_t self, std::initializer_list<uint32_t> args) {
    const X86Context keep = *g_ctx;
    g_ctx->ecx = self;
    const uint32_t r = kernel::CallGuest(*g_ctx, fn, args);
    *g_ctx = keep;
    return r;
}
// the disk manager's requests (sound, speech, animations, level parts): list at +0xC0; a request's state is at +0x28: 1 asked for,
// 2 being read, 3 read, 4 failed. A cutscene's next shot waits for its own (11:7 cut 3 frames later on the slow PC)
uint32_t DiskRequests(std::string* what = nullptr) {
    const uint32_t disk = kernel::R32(0x2EB708);
    if (!disk || !g_ctx || !kernel::R32(disk + 4)) return 0;
    const uint32_t list = disk + 0xC0;
    uint32_t n = 0;
    for (uint32_t id = Guest(0x13833, list, {}); id != 0xFFFFFFFFu && n < 256; id = Guest(0x12299, list, {id})) {
        const uint32_t e = Guest(kernel::R32(kernel::R32(list) + 0xC), list, {id});
        if (what) *what += " " + std::to_string(e ? kernel::R32(e + 0x28) : 99u) + (e && (kernel::R32(e + 4) & 2) ? "s" : "");
        n++;
    }
    return n;
}
// the sound manager's bank requests (0xD5CE3 asks, 0xD5B59 moves them on): list at +8, state at +0xC: 1 to 5 loading, 6 loaded
constexpr uint32_t kSoundBanks = 0x30ACA4;
uint32_t SoundLoads(std::string* what = nullptr) {
    const uint32_t mgr = kernel::R32(kSoundBanks);
    if (!mgr || !g_ctx || !kernel::R32(mgr + 4)) return 0;
    const uint32_t list = mgr + 8;
    uint32_t n = 0, i = 0;
    for (uint32_t id = Guest(0x13833, list, {}); id != 0xFFFFFFFFu && i < 256; id = Guest(0xCE4F9, list, {id}), i++) {
        const uint32_t e = Guest(kernel::R32(kernel::R32(list) + 0xC), list, {id});
        const uint32_t state = e && kernel::R32(e + 4) ? kernel::R32(e + 0xC) : 0u;
        if (state < 1 || state > 5) continue;
        if (what) *what += " " + std::to_string(state);
        n++;
    }
    return n;
}
bool Quiet() {
    const uint32_t before = g_done.load(), q = kernel::R32(kQueue);
    // (+0x28, the jobs not finished, is not asked: a job may end in the game thread's own frame)
    const bool empty = !kernel::R32(kReadList) && (!q || !kernel::R32(q + 0x150)) && !g_busy.load() && !DiskRequests() && !SoundLoads();
    return empty && !g_busy.load() && g_done.load() == before;
}
}  // namespace

void SetContext(X86Context* ctx) { g_ctx = ctx; }

// game thread, once a game frame, before its logic
void FrameStart() {
    if (!On()) return;
    if (!Quiet()) {
        const uint64_t t0 = GetTickCount64();
        g_open = true;
        bool gave_up = false;
        for (int i = 0; !Quiet(); i++) {
            // the workers' reads go through the disk manager, which only moves on when the game thread updates it (once a frame; the
            // title's own waits, 0x14C1A3, do the same)
            if (const uint32_t disk = kernel::R32(0x2EB708); disk && g_ctx) Guest(0xF4ECB, disk, {1u});
            if (SoundLoads()) {
                Guest(0xD5B59, kernel::R32(kSoundBanks), {});
                // and the sounds themselves (the sound system's own step, 0xCEFF0 runs it once an update)
                if (const uint32_t snd = kernel::R32(0x2EA6D8); snd && kernel::R32(snd + 4)) Guest(0xCD1E2, snd, {0u});
                // their data comes in through the sound engine's reader, moved on by the engine's update (the end of 0xCEFF0)
                if (const uint32_t engine = kernel::R32(0x30ACA8); engine && kernel::R32(engine + 4)) Guest(0xEA3C2, engine, {1u, 1u});
            }
            if (i < 200) SwitchToThread(); else Sleep(1);
            if (GetTickCount64() - t0 > kGiveUpMs) { gave_up = true; break; }
        }
        static uint32_t waits = 0, long_waits = 0;
        static uint64_t total = 0, worst = 0;
        const uint64_t ms = GetTickCount64() - t0;
        waits++, total += ms, worst = std::max(worst, ms), long_waits += ms > 50;
        if (gave_up) {
            const uint32_t q = kernel::R32(kQueue);
            LOGE("netload: load gate TIMEOUT at frame %u: jobs %u, waiting %u, reads %08X, busy %d: the frame goes on (may go out of sync)", pon_net::Frame(),
                 q ? kernel::R32(q + 0x28) : 0u, q ? kernel::R32(q + 0x150) : 0u, kernel::R32(kReadList), g_busy.load());
            std::string what;
            const uint32_t n = DiskRequests(&what);
            LOGE("netload: disk requests %u, states%s", n, what.c_str());
            what.clear();
            const uint32_t banks = SoundLoads(&what);
            LOGE("netload: sound banks loading %u, states%s", banks, what.c_str());
            LogWhere("worker", g_worker.load());
        } else if (ms > 50 && long_waits <= 60) {
            LOGR("netload: frame %u waited %llu ms for its level parts (waits %u, %llu ms in all, longest %llu)", pon_net::Frame(), (unsigned long long)ms,
                 waits, (unsigned long long)total, (unsigned long long)worst);
        }
    }
    g_frame_at = GetTickCount64();
    g_open = false;
    for (int i = 0; g_busy.load() && i < 100000; i++) SwitchToThread();  // a worker just looking at the empty list
}
}  // namespace pon_netload

// the job worker: take one job and do it (0x16C1DE calls it again and again)
X86_EXTERN_FUNC(__imp__sub_0016C145);
X86_FUNC(sub_0016C145) {
    pon_netload::g_busy++;  // first: FrameStart closes the gate and then waits for this to be 0
    if (!pon_netload::MayRun()) {
        pon_netload::g_busy--;
        Sleep(1);
        ctx.esp += 4;
        return;
    }
    pon_netload::g_worker = &ctx;
    __imp__sub_0016C145(ctx, base);
    pon_netload::g_done++;
    pon_netload::g_busy--;
}

// ReadFile, called by the file reader
X86_EXTERN_FUNC(__imp__sub_0017CAB8);
X86_FUNC(sub_0017CAB8) {
    const uint32_t ret = kernel::R32(ctx.esp);
    if (ret == 0x15745A || ret == 0x157488)
        while (!pon_netload::MayRun()) Sleep(1);
    __imp__sub_0017CAB8(ctx, base);
}

// SleepEx: the file reader looks for work every 30 ms, online every 1 ms (the frame waits for it); the game thread asleep opens the gate
X86_EXTERN_FUNC(__imp__sub_0017C079);
X86_FUNC(sub_0017C079) {
    if (pon_netload::On()) {
        if (kernel::R32(ctx.esp) == 0x17C0E8 && kernel::R32(ctx.esp + 12) == 0x1573AE) kernel::W32(ctx.esp + 4, 1);
        if (pon_net::OnGameThread()) {
            pon_netload::g_asleep = true;
            __imp__sub_0017C079(ctx, base);
            pon_netload::g_asleep = false;
            return;
        }
    }
    __imp__sub_0017C079(ctx, base);
}

// PON_NET_TRACE: the level scripts' tests (0x12C07F returns the next command: taken or not) and commands (0x12BA19), so the first
// line that differs between two PCs names what a cutscene waited for
namespace pon_net { void Trace(const char* tag, uint32_t value, uint32_t caller); bool Tracing(); }
X86_EXTERN_FUNC(__imp__sub_0012C07F);
X86_FUNC(sub_0012C07F) {
    const uint32_t cmd = pon_net::Tracing() ? kernel::R32(ctx.esp + 12) : 0;
    __imp__sub_0012C07F(ctx, base);
    if (cmd) pon_net::Trace("script-if", ctx.eax, cmd);
}
X86_EXTERN_FUNC(__imp__sub_0012BA19);  // thiscall (record, command, result {kind, value} or 0)
X86_FUNC(sub_0012BA19) {
    const uint32_t cmd = pon_net::Tracing() ? kernel::R32(ctx.esp + 8) : 0;
    const uint32_t out = cmd ? kernel::R32(ctx.esp + 12) : 0, tab = cmd ? kernel::R32(ctx.ecx + 0x28 + (kernel::R32(cmd) & 0xFFFF) * 4) : 0;
    __imp__sub_0012BA19(ctx, base);
    if (cmd) pon_net::Trace("script-cmd", out ? kernel::R32(out + 4) : ctx.eax & 0xFF, tab ? kernel::R32(kernel::R32(tab + 8) + (kernel::R32(cmd) >> 16) * 4) : 0);
}

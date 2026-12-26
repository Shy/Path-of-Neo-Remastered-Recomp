// LOCAL (PON) agent/stream: co-op only, the two players may be very far apart and everything stays loaded for both (research\stream_plan.md).
//
// What the game does for one player, and what co-op changes:
//  1. The level is split into parts ("packs"), loaded and unloaded by triggers. The unload is what takes the world away from the one left
//     behind. In co-op no part is unloaded (packs.cpp asks KeepAll), while the streaming heap has room.
//  2. The streaming heap is one fixed 37.5 MB pool (made in main(), 0x156783), and the parts have fixed places in it, chosen by the level
//     build for the sets the game keeps together (0x14A307 -> 0x465A7). In co-op the pool is kSTREAM_MB, taken from a second physical range
//     above the console's 64 MB (kernel/memory.cpp), and the fixed places are ignored (first fit), so any set of parts fits.
//  3. An actor whose room is not in the camera's view is put to sleep (0xABA1B, from 0xB24D9 and 0xB2AD7). In co-op a room also counts
//     when it was in either half's view just now, or a player stands in it or next to it.
// Single player: none of this runs. PON_COOP_STREAM=0: all off (1: on without co-op, for tests); PON_STREAM_MEM / _KEEP / _AWAKE=0: one
// part off. PON_STREAM_LOG=1: the heaps and the actors every 5 s.
#include "xdk/hle.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "app/coop_settings.h"
#include "coop.h"
#include "core/log.h"
#include "kernel/memory.h"

namespace pon_net { bool Online(); bool Active(); uint32_t Frame(); }  // netplay.cpp

namespace stream {
namespace {
// "lately in a view": view prepares, or in netplay the lockstep frame (a PC that holds a frame prepares it again: counting
// prepares would age the rooms on that PC only, and an actor would sleep there and not on the other)
uint32_t Stamp(uint32_t prepares) { return pon_net::Active() ? pon_net::Frame() + 1 : prepares; }
uint32_t Window() { return pon_net::Active() ? 8 : 12; }
constexpr uint32_t kGs = 0x2EEC54;
constexpr uint32_t kHeaps = 0x2F2DC8, kHeapStride = 0x48;  // +0x1C size, +0x20 used, +0x24 allocation records, +0x28 used, +0x40 peak bytes, +0x44 peak records
constexpr uint32_t kPoolBytes = 120u << 20;                 // the co-op streaming heap (the console's: 37,500,000)
constexpr uint32_t kRecords = 8000;                         // the console's: 1000
constexpr uint32_t kGeneralExtra = 16u << 20;               // of the extra, this much goes to the general heap 0 inside the pool (0x4682F)
constexpr uint32_t kFloor = 8u << 20;                       // less free than this: parts are unloaded again, as in single player
uint32_t g_extra = 0;                                       // bytes added to the pool (0: the pool is the console's)

bool Ok(uint32_t a) { return (a >= 0x10000 && a < 0x04000000) || (a >= 0x80000000u && a < mem::PhysicalEnd()); }
bool Env(const char* name) { const char* v = std::getenv(name); return !(v && *v == '0'); }

bool Session() {
    static const bool on = [] {
        const char* v = std::getenv("PON_COOP_STREAM");
        if (v && *v) return *v != '0';
        const char* p2 = std::getenv("PON_P2");
        if (p2 && *p2) return std::strcmp(p2, "off") != 0 && std::strcmp(p2, "0") != 0;
        // online: ArmOnline has reset coop_mode to off, so the session says it; both games answer the same
        return pon_net::Online() || app::coop::EffectiveMode() != app::coop::kOff;
    }();
    return on;
}

uint32_t Heap(int i, uint32_t field) { return kernel::R32(kHeaps + i * kHeapStride + field); }

// rooms: 0xF0 each at [[gs+0x13C]+0x9C], count at +0x4C; +0x48 portals, +0x74 the portal array, 0x9C each, [0] = the neighbour
struct Rooms { uint32_t table = 0, count = 0; };
Rooms Level() {
    const uint32_t gs = kernel::R32(kGs), world = Ok(gs) ? kernel::R32(gs + 0x13C) : 0;
    Rooms r;
    if (!Ok(world)) return r;
    r.table = kernel::R32(world + 0x9C), r.count = kernel::R32(world + 0x4C);
    if (!Ok(r.table) || r.count > 2000) r.table = r.count = 0;
    return r;
}
int Index(const Rooms& r, uint32_t room) {
    return room >= r.table && room < r.table + r.count * 0xF0 && (room - r.table) % 0xF0 == 0 ? int((room - r.table) / 0xF0) : -1;
}
std::vector<uint32_t> g_seen;  // per room: the frame it was last in a view
uint32_t g_seen_table = 0, g_prepare = 0, g_woken = 0;

bool Near(const Rooms& r, int room) {
    for (int i = 0; i < 2; i++) {
        const uint32_t a = coop::PlayerEntity(i), own = Ok(a) ? kernel::R32(a + 0x1A0) : 0;
        const int k = Index(r, own);
        if (k < 0) continue;
        if (k == room) return true;
        const uint32_t n = kernel::R32(own + 0x48), portals = kernel::R32(own + 0x74);
        for (uint32_t p = 0; Ok(portals) && p < n && p < 32; p++) {
            const uint32_t other = kernel::R32(portals + p * 0x9C);
            if (other == uint32_t(room) || Index(r, other) == room) return true;
        }
    }
    return false;
}

void Report() {
    static const bool log = std::getenv("PON_STREAM_LOG") != nullptr;
    if (!log) return;
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(5)) return;
    last = now;
    const uint32_t gs = kernel::R32(kGs);
    if (!Ok(gs)) return;
    for (int i = 0; i < 3; i++)
        if (Heap(i, 4) == 1)
            LOGI("stream: level %u:%u heap %d used %u KB of %u KB (peak %u KB), records %u of %u (peak %u)", kernel::R32(gs + 0x120), kernel::R32(gs + 0x124), i,
                 Heap(i, 0x20) >> 10, Heap(i, 0x1C) >> 10, Heap(i, 0x40) >> 10, Heap(i, 0x28), Heap(i, 0x24), Heap(i, 0x44));
    uint32_t total = 0, awake = 0, guard = 0;
    for (uint32_t o = kernel::R32(gs + 0x14C); Ok(o) && guard < 512; o = kernel::R32(o + 0x80), guard++) total++, awake += (kernel::R32(o + 0x88) & 0x20000000u) != 0;
    const mem::Stats s = mem::Query();
    const uint32_t p1 = coop::PlayerEntity(0), p2 = coop::PlayerEntity(1);
    float d = -1;
    if (Ok(p1) && Ok(p2)) {
        float a[3], b[3];
        std::memcpy(a, kernel::HostPtr(p1 + 0x70), 12), std::memcpy(b, kernel::HostPtr(p2 + 0x70), 12);
        d = std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
    }
    LOGI("stream: actors %u, awake %u, kept awake by co-op %u; contiguous %u KB; players %.0f apart", total, awake, g_woken, s.contiguous_used * 4, d);
    g_woken = 0;
}
}  // namespace

// test PON_STREAM_ALL=<checks>: from then on, every part of the level is asked for, one every 60 checks of 0x14ECBF (manager in ecx), so
// that the log shows what the whole level needs
void TestAll(X86Context& ctx) {
    static const char* v = std::getenv("PON_STREAM_ALL");
    if (!v) return;
    static uint32_t level = 0, n = 0, next = 0;
    const uint32_t gs = kernel::R32(kGs), m = ctx.ecx;
    if (!Ok(gs) || !Ok(m)) return;
    const uint32_t id = (kernel::R32(gs + 0x120) << 16) | (kernel::R32(gs + 0x124) & 0xFFFF);
    if (id != level) level = id, n = next = 0;
    if (++n < uint32_t(std::atoi(v)) || (n - std::atoi(v)) % 30 || (id >> 16) == 19) return;
    uint32_t k = 0, guard = 0;
    for (uint32_t l = kernel::R32(m + 0x14); Ok(l) && guard < 64; l = kernel::R32(l), guard++) {
        if (!kernel::R32(l + 0x11C)) continue;
        const uint32_t count = kernel::R32(l + 0x110), p0 = kernel::R32(l + 0x118);
        for (uint32_t i = 0; Ok(p0) && i < count && i < 256; i++, k++) {
            if (k != next) continue;
            next++;
            LOGI("stream: TEST asks for part %u of level %u:%u", k, id >> 16, id & 0xFFFF);
            const X86Context keep = ctx;
            ctx.ecx = m;
            kernel::CallGuest(ctx, 0x14E967, {p0 + i * 0x54, 0u});
            ctx = keep;
            return;
        }
    }
    if (next && k == next) LOGI("stream: TEST all %u parts of level %u:%u asked for", k, id >> 16, id & 0xFFFF), next++;
}

// packs.cpp: a part is not unloaded (and one that is there is not loaded once more)
bool KeepAll() {
    static const bool on = Env("PON_STREAM_KEEP");
    if (!on || !g_extra || Heap(1, 4) != 1) return false;
    const bool room = Heap(1, 0x1C) - Heap(1, 0x20) > kFloor && Heap(1, 0x28) + 500 < Heap(1, 0x24);
    // the general heap inside the pool takes the rest of the pool as one allocation, so the parts' room is what lies before it
    if (!room) LOG_FIRST(20, "stream: the streaming heap is full (%u KB free): this part is unloaded as in single player", (Heap(1, 0x1C) - Heap(1, 0x20)) >> 10);
    return room;
}
}  // namespace stream

// CSX3Heap::setup (thiscall; index, bytes, records, align), ret 0x10
X86_EXTERN_FUNC(__imp__sub_000477E3);
X86_FUNC(sub_000477E3) {
    using namespace stream;
    const uint32_t index = kernel::R32(ctx.esp + 4), bytes = kernel::R32(ctx.esp + 8);
    static const bool mem_on = Env("PON_STREAM_MEM");
    if (index != 1 || !mem_on || !Session() || bytes >= kPoolBytes || !mem::EnableHighContiguous()) {
        __imp__sub_000477E3(ctx, base);
        if (std::getenv("PON_STREAM_LOG")) LOGI("stream: heap %u made, %u bytes", index, bytes);
        return;
    }
    g_extra = kPoolBytes - bytes;
    kernel::W32(ctx.esp + 8, kPoolBytes), kernel::W32(ctx.esp + 0xC, kRecords);
    mem::PreferHighContiguous(true);
    __imp__sub_000477E3(ctx, base);
    mem::PreferHighContiguous(false);
    if (Heap(1, 4) != 1) g_extra = 0, LOGE("stream: the co-op streaming heap could not be made");
    else LOGI("stream: co-op streaming heap %u MB (console: %u bytes) at %08X, %u records", kPoolBytes >> 20, bytes, Heap(1, 0x14), kRecords);
}

// the general heap 0 is made inside the pool behind the level's own fixed layout (cdecl: that layout's size): it takes all the rest. In
// co-op the parts need that rest, so heap 0 starts further up: it keeps the console's size plus kGeneralExtra.
X86_EXTERN_FUNC(__imp__sub_0004682F);
X86_FUNC(sub_0004682F) {
    using namespace stream;
    const uint32_t layout = kernel::R32(ctx.esp + 4);
    if (g_extra > kGeneralExtra) {
        kernel::W32(ctx.esp + 4, layout + g_extra - kGeneralExtra);
        if (std::getenv("PON_STREAM_LOG")) LOGI("stream: the level's layout is %u KB; the general heap starts %u KB higher", layout >> 10, (g_extra - kGeneralExtra) >> 10);
    }
    __imp__sub_0004682F(ctx, base);
}

// "the next allocation goes to this place in the heap" (cdecl: offset): the fixed places of the level build, ignored in co-op. Heap 0's own
// place (called from 0x46875) stays.
X86_EXTERN_FUNC(__imp__sub_000465A7);
X86_FUNC(sub_000465A7) {
    if (stream::g_extra && kernel::R32(ctx.esp) != 0x4687A) { ctx.esp += 4; return; }
    __imp__sub_000465A7(ctx, base);
}

// is this actor's room one that is being looked at (cdecl actor, returns 0 / 1); 0 puts him to sleep
X86_EXTERN_FUNC(__imp__sub_000ABA1B);
X86_FUNC(sub_000ABA1B) {
    using namespace stream;
    const uint32_t actor = kernel::R32(ctx.esp + 4);
    __imp__sub_000ABA1B(ctx, base);
    static const bool on = Env("PON_STREAM_AWAKE");
    if (ctx.eax || !on || !Session() || !coop::Active() || !Ok(actor)) return;
    const Rooms r = Level();
    const int k = r.table ? Index(r, kernel::R32(actor + 0x1A0)) : -1;
    if (k < 0) return;
    const bool seen = r.table == g_seen_table && size_t(k) < g_seen.size() && g_seen[k] && Stamp(g_prepare) - g_seen[k] < Window();
    if (seen || Near(r, k)) ctx.eax = 1, g_woken++;
}

// end of a view's prepare (0x41F84 -> cdecl view, rooms, count): the "in view" bits (1, 4) of this view's rooms are up now; the next
// view's prepare clears them
X86_EXTERN_FUNC(__imp__sub_00045DB0);
X86_FUNC(sub_00045DB0) {
    using namespace stream;
    __imp__sub_00045DB0(ctx, base);
    if (!Session()) return;
    const Rooms r = Level();
    if (r.table != g_seen_table) g_seen_table = r.table, g_seen.assign(r.count, 0);
    g_prepare++;
    for (uint32_t i = 0; i < r.count && i < g_seen.size(); i++)
        if (kernel::R32(r.table + i * 0xF0) & 5) g_seen[i] = Stamp(g_prepare);
    Report();
}

// LOCAL (PON): level packs (the parts of a level that are streamed in and out): an unload of a pack that is not loaded does nothing.
//
// The crash: 0x14D201 -> 0x12BEE9 with a null node, in the game's unload 0x14D1AE. The streaming check (0x14ECBF, every frame) asks each pack's LOAD
// triggers and each pack's UNLOAD triggers "is THE player in it" and calls LOAD (0x14E967) / UNLOAD on EVERY check while he is. A LOAD puts the
// pack on the loaded list (manager +0x40; node: next, prev, pack) once more and adds a use to each of its parts (+0x26); an UNLOAD takes one
// entry off and one use away. Nothing in the pack's state says "not on the list any more", so one UNLOAD too many finds no entry (0x3DF2D
// gives 0) and removes null. The number of loads and unloads depends only on how many frames he stood in the trigger.
// Now an UNLOAD of a pack that is not on the list does nothing: exactly the case in which the game crashed, nothing else changes. State bits: 2 = never on the list, 4 = LOAD asked for in
// this check (put on the list at its end, 0x14B658), 8 = unload still going on (parts pending), 0x10 = just arrived.
// PON_PACK_ONCE=0: the game's own way (test); 2: a LOAD of a pack that is on the list does nothing either (test: it would unload a pack
// too early that two scripts loaded). PON_PACK_LOG=1 (2: all triggers too): each level's packs with their triggers, then every load and unload with the uses.
#include "xdk/hle.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <windows.h>

#include "core/log.h"
#include "kernel/memory.h"

namespace fr60 { extern bool g_tick_frame; }  // hooks.cpp: this frame runs a logic tick
namespace stream { bool KeepAll(); }       // stream.cpp: co-op keeps every part it has loaded

namespace packs {
constexpr int kEnd = 1 << 22;  // the list grows on every check while he stands on a LOAD marker: it is followed to its end, this only stops a ring
// co-op (area.cpp) sets these: keep this pack for now (a player is still in it); a load that is already there / a new part of the level
bool (*g_keep)(uint32_t manager, uint32_t pack) = nullptr;
bool (*g_load)(uint32_t manager, uint32_t pack) = nullptr;
namespace {
uint32_t g_manager = 0;  // for the log
bool Ok(uint32_t a) { return (a >= 0x10000 && a < 0x04000000) || (a >= 0x80000000u && a < mem::PhysicalEnd()); }
bool Log() { static const bool on = std::getenv("PON_PACK_LOG") != nullptr || std::getenv("PON_COOP_AREA_LOG") != nullptr; return on; }
float RF(uint32_t a) { const uint32_t v = kernel::R32(a); float f; std::memcpy(&f, &v, 4); return f; }
int Entries(uint32_t manager, uint32_t pack) {
    int k = 0;
    uint32_t n = kernel::R32(manager + 0x40);
    for (int i = 0; Ok(n) && i < kEnd; i++, n = kernel::R32(n)) k += kernel::R32(n + 8) == pack;
    return k;
}
std::string Uses(uint32_t pack) {  // the use counts of the pack's parts
    std::string o;
    const uint32_t parts = kernel::R32(pack + 0x3C);
    for (uint32_t i = 0; Ok(parts) && i < kernel::R32(pack + 0x38) && i < 24; i++) o += (i ? " " : "") + std::to_string(kernel::R32(kernel::R32(parts + 4 * i) + 0x24) >> 16);
    return o;
}
std::string Mem() {  // guest memory in use, and whether this frame has a logic tick
    const mem::Stats s = mem::Query();
    char b[80];
    std::snprintf(b, sizeof b, " [free pages %u, virtual %u%s]", s.available_pages, s.virtual_committed, fr60::g_tick_frame ? "" : ", no tick");
    return b;
}
// every pack of the level with the triggers that load and unload it (0x14EE64..0x14F010 walks the same tables)
void Dump(uint32_t manager) {
    if (!Ok(manager)) return;
    static uint32_t seen = 0;
    std::unordered_set<uint32_t> ids;
    const uint32_t gs = kernel::R32(0x2EEC54), id = Ok(gs) ? (kernel::R32(gs + 0x120) << 16) | (kernel::R32(gs + 0x124) & 0xFFFF) : 0;
    if (id == seen) return;
    seen = id;
    int guard = 0;
    for (uint32_t l = kernel::R32(manager + 0x14); Ok(l) && guard < 64; l = kernel::R32(l), guard++) {
        if (!kernel::R32(l + 0x11C)) continue;
        const uint32_t n = kernel::R32(l + 0x110), p0 = kernel::R32(l + 0x118);
        for (uint32_t i = 0; Ok(p0) && i < n && i < 256; i++) {
            const uint32_t p = p0 + i * 0x54, counts = kernel::R32(p + 0x24);
            std::string t;
            char b[96];
            for (int kind = 0; kind < 2; kind++) {
                const uint32_t arr = kernel::R32(p + (kind ? 0x30 : 0x28)), c = kind ? counts >> 16 : counts & 0xFFFF;
                t += kind ? " | UNLOAD" : "LOAD";
                for (uint32_t k = 0; Ok(arr) && k < c && k < 32; k++) {
                    const uint32_t tr = kernel::R32(arr + 4 * k);
                    if (!Ok(tr)) continue;
                    std::snprintf(b, sizeof b, " %08X(%X at %.0f %.0f %.0f)", kernel::R32(tr + 0x34), kernel::R32(tr + 0x30), RF(tr + 0x38), RF(tr + 0x3C), RF(tr + 0x40));
                    t += b;
                    ids.insert(kernel::R32(tr + 0x34));
                }
            }
            std::string parts;
            const uint32_t pa = kernel::R32(p + 0x3C);
            for (uint32_t k = 0; Ok(pa) && k < kernel::R32(p + 0x38) && k < 24; k++) { std::snprintf(b, sizeof b, " %X", kernel::R32(pa + 4 * k)); parts += b; }
            LOGI("pack: level %u:%u pack %u %08X state %X parts%s: %s", id >> 16, id & 0xFFFF, i, p, kernel::R32(p + 0x20), parts.c_str(), t.c_str());
        }
    }
    // PON_PACK_LOG=2: every trigger of the level too (rooms 0x118C96), with its name from the script's table
    std::unordered_map<uint32_t, uint32_t> all;  // id -> trigger
    if (const char* v = std::getenv("PON_PACK_LOG"); v && *v == '2') {
        const uint32_t world = Ok(gs) ? kernel::R32(gs + 0x13C) : 0, rooms = Ok(world) ? kernel::R32(world + 0x9C) : 0;
        for (uint32_t i = 0; Ok(rooms) && i < kernel::R32(world + 0x4C) && i < 1000; i++) {
            const uint32_t room = rooms + i * 0xF0, t0 = kernel::R32(room + 0x6C);
            for (uint32_t k = 0; Ok(t0) && k < kernel::R32(room + 0x34) && k < 1000; k++) {
                const uint32_t tr = t0 + k * 0x88;
                if ((kernel::R32(tr + 0x64) >> 16) == 0xC) break;
                all[kernel::R32(tr + 0x34)] = tr, ids.insert(kernel::R32(tr + 0x34));
            }
        }
    }
    // where else guest memory names these triggers: script commands hold the id at +0x1C (0x12A976 = "set touched")
    const uint8_t* const from = static_cast<const uint8_t*>(static_cast<const void*>(kernel::HostPtr(0x80010000u)));
    const uint8_t* const to = from + 0x03FF0000;
    MEMORY_BASIC_INFORMATION mi;
    for (const uint8_t* p = from; p < to && VirtualQuery(p, &mi, sizeof mi);) {
        const uint8_t* end = static_cast<const uint8_t*>(mi.BaseAddress) + mi.RegionSize;
        if (end > to) end = to;
        if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            for (; p + 4 <= end; p += 4) {
                uint32_t v;
                std::memcpy(&v, p, 4);
                if (v < 0x10000 || !ids.count(v)) continue;
                const uint32_t at = 0x80010000u + uint32_t(p - from);
                if (const auto t = all.find(v); t != all.end() && mem::IsCommitted(at + 4) && kernel::R32(at + 4) == t->second) {
                    char name[21] = {};
                    std::memcpy(name, kernel::HostPtr(at - 0x1C), 20);
                    for (char& c : name) if (c && (c < 32 || c > 126)) c = '?';
                    const uint32_t tr = t->second;
                    LOGI("pack: trigger %08X '%s' flags %X at %.2f %.2f %.2f / %.2f %.2f %.2f %.2f", v, name, kernel::R32(tr + 0x30), RF(tr + 0x38), RF(tr + 0x3C), RF(tr + 0x40), RF(tr + 0x44),
                         RF(tr + 0x48), RF(tr + 0x4C), RF(tr + 0x50));
                    if (const uint32_t c = kernel::R32(tr + 0x5C); (kernel::R32(tr + 0x30) & 0xF) != 1 && Ok(c)) {  // its planes
                        std::string pl;
                        char b[64];
                        for (int i = 0; i < 6; i++) std::snprintf(b, sizeof b, " (%.2f %.2f %.2f %.0f)", RF(c + i * 16), RF(c + i * 16 + 4), RF(c + i * 16 + 8), RF(c + i * 16 + 12)), pl += b;
                        LOGI("pack:   planes%s", pl.c_str());
                    }
                    continue;
                }
                if (all.count(v)) continue;
                std::string o;
                char b[16];
                for (uint32_t q = at - 0x1C; q <= at + 0x10; q += 4) { std::snprintf(b, sizeof b, " %X", mem::IsCommitted(q) ? kernel::R32(q) : 0); o += b; }
                LOGI("pack: id %08X at %08X:%s", v, at, o.c_str());
            }
        p = end;
    }
}
}  // namespace

int Mode() { static const int m = [] { const char* v = std::getenv("PON_PACK_ONCE"); return v ? std::atoi(v) : 1; }(); return m; }
void LogLevel() { if (Log()) Dump(g_manager); }
void LogState(const char* what) {  // test: every pack of the loaded list, and the memory
    const uint32_t gs = kernel::R32(0x2EEC54), m = Ok(gs) ? g_manager : 0;
    std::string o;
    char b[64];
    std::unordered_map<uint32_t, int> count;
    uint32_t n = m ? kernel::R32(m + 0x40) : 0;
    for (int i = 0; Ok(n) && i < kEnd; i++, n = kernel::R32(n)) count[kernel::R32(n + 8)]++;
    for (const auto& [p, k] : count) { std::snprintf(b, sizeof b, " %08X x%d (%X: ", p, k, kernel::R32(p + 0x20)); o += b + Uses(p) + ")"; }
    LOGI("pack: %s: list%s%s", what, o.c_str(), Mem().c_str());
}
bool Listed(uint32_t manager, uint32_t pack) {
    uint32_t n = kernel::R32(manager + 0x40);
    for (int i = 0; Ok(n) && i < kEnd; i++, n = kernel::R32(n)) if (kernel::R32(n + 8) == pack) return true;
    return false;
}
}  // namespace packs

// both thiscall (manager; pack, flag), ret 8
X86_EXTERN_FUNC(__imp__sub_0014E967);
X86_FUNC(sub_0014E967) {
    const uint32_t m = ctx.ecx, p = kernel::R32(ctx.esp + 4);
    if (!packs::Ok(p)) { __imp__sub_0014E967(ctx, base); return; }
    const uint32_t state = kernel::R32(p + 0x20);
    const bool skip = (packs::g_load && packs::g_load(m, p)) || (packs::Mode() == 2 || stream::KeepAll()) && !(state & (2 | 4 | 8)) && packs::Listed(m, p);
    if (packs::Log()) {
        packs::g_manager = m;
        LOG_FIRST(3000, "pack: %08X LOAD state %X entries %d uses %s%s%s", p, state, packs::Entries(m, p), packs::Uses(p).c_str(), packs::Mem().c_str(), skip ? ": is loaded" : "");
    }
    if (skip) { ctx.esp += 12; return; }
    __imp__sub_0014E967(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_0014D1AE);
X86_FUNC(sub_0014D1AE) {
    const uint32_t m = ctx.ecx, p = kernel::R32(ctx.esp + 4);
    if (!packs::Ok(p)) { __imp__sub_0014D1AE(ctx, base); return; }
    const uint32_t state = kernel::R32(p + 0x20);
    const bool skip = packs::Mode() && !(state & (2 | 8)) && !packs::Listed(m, p) || !(state & 8) && stream::KeepAll() && packs::Listed(m, p) ||
                      packs::g_keep && packs::g_keep(m, p);
    if (packs::Log()) LOG_FIRST(3000, "pack: %08X UNLOAD state %X entries %d uses %s%s%s", p, state, packs::Entries(m, p), packs::Uses(p).c_str(), packs::Mem().c_str(), skip ? ": not loaded or kept" : "");
    if (skip) { ctx.eax &= ~0xFFu, ctx.esp += 12; return; }  // al = 0: nothing pending
    __imp__sub_0014D1AE(ctx, base);
}
// script command "set touched" (cdecl: command with the trigger's id at +0x1C, ..., arguments): only logged
X86_EXTERN_FUNC(__imp__sub_0012A976);
X86_FUNC(sub_0012A976) {
    if (packs::Log()) {
        const uint32_t c = kernel::R32(ctx.esp + 4);
        LOG_FIRST(400, "pack: script touches trigger %08X", packs::Ok(c) ? kernel::R32(c + 0x1C) : 0);
    }
    __imp__sub_0012A976(ctx, base);
}

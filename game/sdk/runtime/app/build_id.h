#pragma once
// LOCAL (PON) agent/netdc: the number two online games compare before playing together (netplay hello + the launcher's
// room handshake must use THIS function, so both refuse the same pairs). Two games are the same game only if they run the
// same executable AND the same translated game code: FNV-1a of the exe file, then of the raw bytes of every code section
// of <exe>.dll (the game code built at first start). Only code sections: the DLL's header (link time stamp) and debug
// data (folder paths) differ between PCs even when the code is the same. PON_NET_BUILDID (hex) overrides (tests).
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace app::coop {

inline uint32_t Fnv(uint32_t h, const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

// FNV of the code sections of a PE file (0 = none / unreadable)
inline uint32_t CodeSectionsHash(const std::wstring& path, uint32_t h) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return 0;
    std::vector<uint8_t> d;
    std::fseek(f, 0, SEEK_END);
    d.resize(size_t(std::ftell(f)));
    std::fseek(f, 0, SEEK_SET);
    const size_t got = std::fread(d.data(), 1, d.size(), f);
    std::fclose(f);
    if (got != d.size() || d.size() < 0x100) return 0;
    uint32_t pe;
    std::memcpy(&pe, d.data() + 0x3C, 4);
    if (size_t(pe) + 24 > d.size() || std::memcmp(d.data() + pe, "PE\0\0", 4)) return 0;
    uint16_t nsec, opt;
    std::memcpy(&nsec, d.data() + pe + 6, 2);
    std::memcpy(&opt, d.data() + pe + 20, 2);
    const size_t sec = size_t(pe) + 24 + opt;
    bool any = false;
    for (uint16_t i = 0; i < nsec && sec + (i + 1) * 40 <= d.size(); i++) {
        const uint8_t* s = d.data() + sec + i * 40;
        uint32_t raw_size, raw_at, flags;
        std::memcpy(&raw_size, s + 16, 4);
        std::memcpy(&raw_at, s + 20, 4);
        std::memcpy(&flags, s + 36, 4);
        if (!(flags & IMAGE_SCN_CNT_CODE) || size_t(raw_at) + raw_size > d.size()) continue;
        h = Fnv(h, d.data() + raw_at, raw_size);
        any = true;
    }
    return any ? h : 0;
}

// The DLL is made by the launcher's first-time setup, after the launcher may already have asked for this number: it is
// worked out again when the DLL's size or time changes (looked at once a second at most), so the first online game after
// setup does not say "different version".
inline uint32_t GameBuildId() {
    static const uint32_t fixed = [] {
        const char* e = std::getenv("PON_NET_BUILDID");
        return e && *e ? uint32_t(std::strtoul(e, nullptr, 16)) : 0u;
    }();
    if (fixed) return fixed;
    static const std::wstring exe = [] {
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        return std::wstring(path);
    }();
    static const uint32_t exe_hash = [] {
        uint32_t h = 2166136261u;
        if (FILE* f = _wfopen(exe.c_str(), L"rb")) {
            static uint8_t buf[1 << 16];
            for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) h = Fnv(h, buf, n);
            std::fclose(f);
        }
        return h;
    }();
    static std::mutex m;
    static uint32_t id = 0;
    static uint64_t stamp[2] = {~0ull, ~0ull}, looked = 0;
    std::lock_guard<std::mutex> lk(m);
    const uint64_t now = GetTickCount64();
    if (id && now - looked < 1000) return id;
    looked = now;
    std::wstring dll = exe;
    if (const size_t dot = dll.rfind(L'.'); dot != std::wstring::npos) dll = dll.substr(0, dot);
    dll += L".dll";
    WIN32_FILE_ATTRIBUTE_DATA a{};
    const bool there = GetFileAttributesExW(dll.c_str(), GetFileExInfoStandard, &a) != 0;
    const uint64_t size = there ? (uint64_t(a.nFileSizeHigh) << 32 | a.nFileSizeLow) : 0;
    const uint64_t time = there ? (uint64_t(a.ftLastWriteTime.dwHighDateTime) << 32 | a.ftLastWriteTime.dwLowDateTime) : 0;
    if (id && size == stamp[0] && time == stamp[1]) return id;
    const uint32_t c = there ? CodeSectionsHash(dll, exe_hash) : 0;
    id = c ? c : exe_hash;  // no DLL yet (launcher before the first build): exe only
    stamp[0] = there && !c ? ~0ull : size, stamp[1] = time;  // there but unreadable (being written): look again
    return id;
}

}  // namespace app::coop

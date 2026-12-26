// LOCAL (PON) agent/netroom: the launcher's online room: Host shows a room code and waits for player 2, Join connects to a
// code or address; both games check they can play together (same exe build, same gameplay settings) and only then start.
//
// This is NOT streaming and not the game session: two launchers swap one small hello over UDP (the same port the game then
// uses, 47100), then each starts its own game and netplay.cpp takes over (inputs only). The hello carries: protocol, exe
// build id, the port version text, the gameplay settings (values), and the player's name. No addresses or names are logged.
//
//   guest -> host  HELLO    (every 300 ms until answered, 15 s timeout)
//   host  -> guest WELCOME  (same build, same gameplay settings)   or REFUSE (reason: build / settings / busy)
//   guest -> host  READY    (every 100 ms while its "Connected" screen shows)  -> host shows "Connected" too
//   both: 1.5 s "Connected - starting", then the game starts (coop_mode online, one-shot: ArmOnline resets it)
//
// Tests: PON_ROOM_LOOPBACK=1 (host listens on 127.0.0.1 only and its code is 127.0.0.1's; nothing leaves the PC, no
// firewall prompt), PON_ROOM_PORT=<port> (instead of 47100; the guest's own port is +1), PON_NET_BUILDID (a fake build).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
#include <filesystem>
#include <fstream>

#include <imgui.h>

#include "app/app.h"
#include "app/coop_settings.h"
#include "app/launcher_api.h"
#include "app/launcher_mp.h"
#include "app/launcher_lobby.h"  // LOCAL (PON) overlay: the room code
#include "core/log.h"
#include "app/build_id.h"  // LOCAL (PON) agent/netdc

#pragma comment(lib, "ws2_32.lib")

namespace app::coop {

// LOCAL (PON) agent/netdc: the same number netplay uses: exe + the game code DLL's code sections (app/build_id.h). Before the
// game code is built (first start) it is the exe's alone, as netplay's would be.
uint32_t ExeBuildId() { return GameBuildId(); }

namespace {
const Option* FindOption(const char* key) {
    for (const Option& o : kGame.options)
        if (!std::strcmp(o.key, key)) return &o;
    return nullptr;
}
uint32_t OptionValue(const char* key) {
    const Option* o = FindOption(key);
    if (!o) return 0xFFFFFFFFu;  // not in this build: still compared (a build without it is another version anyway)
    return o->flag ? uint32_t(*o->flag) : o->value ? *o->value : 0u;
}
}  // namespace

// The settings that change what the game DOES (both games must run the same game). Pictures, sound, display, frame
// generation and the like are each player's own. Order is part of the protocol (kRoomProto).
std::vector<GameplayValue> GameplayValues() {
    return {
        {"language", "Language", g_xbox_language.load()},           // this run's language (Automatic resolved): text files
        {"skip_intro", "Skip intro", uint32_t(g_skip_logos.load())},  // this run's: the frames before the menu
        {"keep_checkpoint", "Keep checkpoint", OptionValue("keep_checkpoint")},
        {"responsive_movement", "Responsive movement", OptionValue("responsive_movement")},
        {"pad_layout", "Button layout", OptionValue("pad_layout")},
        {"turn_speed", "Turn speed", OptionValue("turn_speed")},
        {"developer_tools", "Developer tools", OptionValue("developer_tools")},
        {"dev_unlock_all", "Unlock all (developer)", OptionValue("dev_unlock_all")},
    };
}

uint32_t GameplayHash() {
    uint32_t h = 2166136261u;
    for (const GameplayValue& v : GameplayValues())
        for (int i = 0; i < 4; i++) h = (h ^ ((v.value >> (8 * i)) & 255)) * 16777619u;
    return h;
}

bool RestoreGameplay(const std::vector<GameplayValue>& values) {
    bool changed = false;
    for (const GameplayValue& v : values) {
        // language / skip_intro: this run's values (resolved at start) do not follow the file anyway
        if (!std::strcmp(v.key, "language") || !std::strcmp(v.key, "skip_intro")) continue;
        const Option* o = FindOption(v.key);
        if (!o || v.value == 0xFFFFFFFFu) continue;
        if (o->flag && uint32_t(*o->flag) != v.value) *o->flag = v.value != 0, changed = true;
        else if (o->value && *o->value != v.value) *o->value = v.value, changed = true;
    }
    return changed;
}

bool OnlineSessionShownOverGame() {
    static const bool on = [] { const char* e = std::getenv("PON_ONLINE_SESSION"); return e && *e == '1'; }();
    return on;
}

std::string ShowGameplayValue(const char* key, uint32_t v) {
    const std::string k = key;
    if (v == 0xFFFFFFFFu) return "missing";
    if (k == "language") return v == 1 ? "English" : v == 4 ? "French" : v == 5 ? "Spanish" : "language " + std::to_string(v);
    if (k == "pad_layout") return v ? "Modern" : "Original";
    if (k == "turn_speed") return v == 0 ? "Normal" : v == 1 ? "Fast" : v == 2 ? "Very fast" : std::to_string(v);
    return v ? "On" : "Off";
}

uint16_t DirectPort() {
    static const uint16_t p = [] {
        const char* e = std::getenv("PON_ROOM_PORT");
        const int v = e && *e ? std::atoi(e) : 0;
        return uint16_t(v > 0 && v < 65535 ? v : kDirectPort);
    }();
    return p;
}

}  // namespace app::coop

namespace app::launcher::mp {

namespace {

namespace coop = app::coop;
using Clock = std::chrono::steady_clock;

constexpr uint32_t kRoomMagic = 0x524E4F50u;  // "PONR" (netplay.cpp's packets have another magic: they never mix)
constexpr uint8_t kRoomProto = 1;
enum : uint8_t { kHello = 1, kWelcome = 2, kRefuse = 3, kReady = 4, kBye = 5, kPunch = 6, kGo = 7 };  // 6, 7: lobby rooms
enum : uint8_t { kWhyNone = 0, kWhyBuild = 1, kWhySettings = 2, kWhyBusy = 3, kWhyProto = 4 };
constexpr double kTimeout = 15.0, kConnectedShow = 1.6, kSavesShow = 8.0;  // LOCAL (PON): time to read the saves warning

struct Msg {
    uint8_t type = 0, proto = 0, why = 0;
    uint32_t build = 0, hash = 0;
    uint32_t saves = 0;  // LOCAL (PON) agent/online: digest of the save games
    bool has_saves = false;
    uint32_t device = 0;  // LOCAL (PON): what that player plays with (coop::MyDevice)
    std::vector<uint32_t> values;
    std::string version, name;
};

// LOCAL (PON) agent/online: each PC loads its OWN save files, which lockstep cannot make equal: the room compares a digest of
// them (file names and contents, plus the port's checkpoint file; not the save's icons) and tells both players. 0 = no save.
uint32_t SaveDigest() {
    static uint32_t value = 0;
    static Clock::time_point at{};
    if (at != Clock::time_point{} && Clock::now() - at < std::chrono::seconds(5)) return value;
    at = Clock::now();
    namespace fs = std::filesystem;
    const fs::path drive = app::ExeDir() / (app::Instance() > 1 ? L"hdd" + std::to_wstring(app::Instance()) : std::wstring(L"hdd"));
    std::vector<uint32_t> files;
    auto add = [&files](const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return;
        uint32_t h = 2166136261u;
        for (const wchar_t c : p.filename().wstring()) h = (h ^ uint32_t(c)) * 16777619u;
        char buf[4096];
        for (size_t total = 0; total < (4u << 20) && (f.read(buf, sizeof buf), f.gcount() > 0); total += size_t(f.gcount()))
            for (std::streamsize i = 0; i < f.gcount(); i++) h = (h ^ uint8_t(buf[i])) * 16777619u;
        files.push_back(h);
    };
    std::error_code ec;
    for (fs::recursive_directory_iterator it(drive / L"E" / L"UDATA", ec), end; !ec && it != end && files.size() < 256; it.increment(ec))
        if (it->is_regular_file(ec) && it->path().extension() != L".xbx") add(it->path());
    add(drive / L"pon_checkpoint.txt");
    std::sort(files.begin(), files.end());
    uint32_t h = files.empty() ? 0 : 2166136261u;
    for (const uint32_t v : files) h = (h ^ v) * 16777619u;
    return value = h;
}
constexpr const char* kSavesDiffer = "Your save games differ: start a New Game. Loading a save can put the two games out of sync.";

std::vector<uint8_t> Pack(uint8_t type, uint8_t why) {
    std::vector<uint8_t> b;
    auto u32 = [&b](uint32_t v) { for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i))); };
    auto str = [&b](const std::string& s) {
        const size_t n = std::min<size_t>(s.size(), 64);
        b.push_back(uint8_t(n));
        b.insert(b.end(), s.begin(), s.begin() + n);
    };
    u32(kRoomMagic);
    b.push_back(kRoomProto);
    b.push_back(type);
    b.push_back(why);
    u32(coop::ExeBuildId());
    u32(coop::GameplayHash());
    const auto vals = coop::GameplayValues();
    b.push_back(uint8_t(vals.size()));
    for (const auto& v : vals) u32(v.value);
    str(app::kVersion);
    str(coop::Get().name);
    u32(SaveDigest());  // LOCAL (PON) agent/online: last, optional for the reader
    b.push_back(uint8_t(coop::MyDevice()));  // (and this)
    return b;
}

bool Unpack(const uint8_t* p, int n, Msg& m) {
    int at = 0;
    auto need = [&](int k) { return at + k <= n; };
    auto u32 = [&](uint32_t& v) {
        if (!need(4)) return false;
        v = uint32_t(p[at]) | uint32_t(p[at + 1]) << 8 | uint32_t(p[at + 2]) << 16 | uint32_t(p[at + 3]) << 24;
        at += 4;
        return true;
    };
    auto str = [&](std::string& s) {
        if (!need(1)) return false;
        const int k = p[at++];
        if (!need(k)) return false;
        s.assign(reinterpret_cast<const char*>(p + at), size_t(k));
        at += k;
        return true;
    };
    uint32_t magic = 0;
    if (!u32(magic) || magic != kRoomMagic || !need(3)) return false;
    m.proto = p[at++];
    m.type = p[at++];
    m.why = p[at++];
    if (m.proto != kRoomProto) return true;  // another protocol: only the type and proto are trusted (shown as "different version")
    if (!u32(m.build) || !u32(m.hash) || !need(1)) return false;
    const int nv = p[at++];
    for (int i = 0; i < nv; i++) {
        uint32_t v;
        if (!u32(v)) return false;
        m.values.push_back(v);
    }
    if (!str(m.version) || !str(m.name)) return false;
    m.name = coop::CleanName(m.name);
    m.has_saves = u32(m.saves);
    if (need(1)) m.device = std::min<uint32_t>(p[at++], coop::kDeviceKeyboard);
    return true;
}

// "Language: yours English, theirs French" for each gameplay setting that differs
std::vector<std::string> Differences(const std::vector<uint32_t>& theirs, const char* who) {
    std::vector<std::string> out;
    const auto mine = coop::GameplayValues();
    for (size_t i = 0; i < mine.size(); i++) {
        const uint32_t t = i < theirs.size() ? theirs[i] : 0xFFFFFFFFu;
        if (t != mine[i].value)
            out.push_back(std::string(mine[i].label) + ": yours " + coop::ShowGameplayValue(mine[i].key, mine[i].value) + ", " + who + " " +
                          coop::ShowGameplayValue(mine[i].key, t));
    }
    return out;
}

std::string Hex8(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "%08X", v);
    return b;
}

enum class St { Idle, HostWait, Trying, Connected, Error };

struct Room {
    St st = St::Idle;
    bool host = false;
    SOCKET sock = INVALID_SOCKET;
    std::string code, lan;        // host: the room code, this PC's network address (shown, never logged)
    std::string target;           // guest: what was typed (code or address)
    sockaddr_in to{};             // guest: the host; host: the guest once met
    bool have_peer = false;
    Clock::time_point t0, sent, connected_at, copied_at;
    std::string title, body, hint;  // the error screen
    uint32_t their_device = 0;      // LOCAL (PON)
    std::string their_name, note;   // note: host, a refused attempt
    int result = -1;                // the role to start the game as (taken once)
    int attempts = 0;
    bool saves_differ = false;  // LOCAL (PON) agent/online
    bool started = false;  // the result was given (once)
    bool loop = false;
    // LOCAL (PON) agent/launcher2: a lobby room. The addresses travel through the lobby (launcher_lobby.cpp), both PCs call
    // each other (which opens their routers), and the host's Start game starts both.
    bool lobby = false;
    std::vector<sockaddr_in> peers;           // the other PC's addresses, from the lobby
    std::string peers_text;
    sockaddr_in stun{};                       // the STUN server (finds this PC's public address); 0: none
    uint8_t stun_id[12] = {};
    std::string public_addr;                  // "ip:port" as the STUN server saw it
    uint32_t lan_ip = 0;
    uint16_t local_port = 0;
    Clock::time_point opened, stun_sent, heard, start_at;
    bool starting = false;
    std::string lobby_error;                  // read once by RoomTakeError
} g_room;

double Since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

bool WsaUp() {
    static const bool ok = [] {
        WSADATA w;
        return WSAStartup(MAKEWORD(2, 2), &w) == 0;
    }();
    return ok;
}

void CloseSock() {
    if (g_room.sock != INVALID_SOCKET) closesocket(g_room.sock);
    g_room.sock = INVALID_SOCKET;
}

void Fail(const std::string& title, const std::string& body, const std::string& hint = std::string()) {
    CloseSock();
    g_room.st = St::Error;
    g_room.title = title;
    g_room.body = body;
    g_room.hint = hint;
    LOGR("room: %s", title.c_str());
}

SOCKET OpenUdp(uint32_t bind_ip_host_order, uint16_t port, bool allow_any_port) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return s;
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    BOOL excl = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof excl);
    // a UDP "port unreachable" from a PC with nobody hosting would otherwise make every later recvfrom fail
    BOOL no = FALSE;
    DWORD ret = 0;
    WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &no, sizeof no, nullptr, 0, &ret, nullptr, nullptr);
    sockaddr_in me{};
    me.sin_family = AF_INET;
    me.sin_addr.s_addr = htonl(bind_ip_host_order);
    me.sin_port = htons(port);
    if (bind(s, reinterpret_cast<sockaddr*>(&me), sizeof me) != 0) {
        if (!allow_any_port) {
            closesocket(s);
            return INVALID_SOCKET;
        }
        me.sin_port = 0;
        if (bind(s, reinterpret_cast<sockaddr*>(&me), sizeof me) != 0) {
            closesocket(s);
            return INVALID_SOCKET;
        }
    }
    return s;
}

// this PC's address on its network (the route out; a UDP connect sends nothing), 0 when there is none
uint32_t LanAddress() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    uint32_t ip = 0;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(9);
    inet_pton(AF_INET, "192.0.2.1", &to.sin_addr);
    sockaddr_in me{};
    int ml = sizeof me;
    if (s != INVALID_SOCKET && connect(s, reinterpret_cast<sockaddr*>(&to), sizeof to) == 0 &&
        getsockname(s, reinterpret_cast<sockaddr*>(&me), &ml) == 0)
        ip = ntohl(me.sin_addr.s_addr);
    if (s != INVALID_SOCKET) closesocket(s);
    return ip;
}

std::string IpText(uint32_t ip) {
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 255) + "." + std::to_string((ip >> 8) & 255) + "." + std::to_string(ip & 255);
}

void Send(uint8_t type, uint8_t why, const sockaddr_in& to) {
    const auto b = Pack(type, why);
    sendto(g_room.sock, reinterpret_cast<const char*>(b.data()), int(b.size()), 0, reinterpret_cast<const sockaddr*>(&to), sizeof to);
}

bool Loopback() {
    const char* e = std::getenv("PON_ROOM_LOOPBACK");
    return e && *e == '1';
}

std::string AddrText(const sockaddr_in& a) { return IpText(ntohl(a.sin_addr.s_addr)) + ":" + std::to_string(ntohs(a.sin_port)); }
bool ParseAddr(const std::string& s, sockaddr_in& out) {
    const size_t c = s.rfind(':');
    if (c == std::string::npos) return false;
    const int port = std::atoi(s.c_str() + c + 1);
    out = sockaddr_in{};
    out.sin_family = AF_INET;
    if (port <= 0 || port > 65535 || inet_pton(AF_INET, s.substr(0, c).c_str(), &out.sin_addr) != 1) return false;
    const uint32_t ip = ntohl(out.sin_addr.s_addr);
    if (ip == 0 || ip == 0xFFFFFFFFu || (ip >> 28) >= 14) return false;
    out.sin_port = htons(uint16_t(port));
    return true;
}

// STUN (RFC 5389) binding request: the smallest way to learn the address the internet sees for this socket. The server
// is Shinobi's (stun.l.google.com:19302); PON_STUN=host:port replaces it, PON_STUN=off skips it. Loopback tests skip it
// unless PON_STUN names a server.
void StunStart() {
    Room& r = g_room;
    const char* e = std::getenv("PON_STUN");
    std::string server = e ? e : r.loop ? "off" : "stun.l.google.com:19302";
    if (server == "off" || server.empty()) return;
    const size_t c = server.rfind(':');
    const std::string host = server.substr(0, c), port = c == std::string::npos ? "3478" : server.substr(c + 1);
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) return;
    r.stun = *reinterpret_cast<sockaddr_in*>(res->ai_addr);
    freeaddrinfo(res);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    uint64_t x = uint64_t(t.QuadPart) ^ (uint64_t(GetCurrentProcessId()) << 32);
    for (auto& b : r.stun_id) x = x * 6364136223846793005ull + 1442695040888963407ull, b = uint8_t(x >> 56);
}
void StunSend() {
    Room& r = g_room;
    uint8_t q[20] = {0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42};
    std::memcpy(q + 8, r.stun_id, 12);
    sendto(r.sock, reinterpret_cast<const char*>(q), sizeof q, 0, reinterpret_cast<const sockaddr*>(&r.stun), sizeof r.stun);
    r.stun_sent = Clock::now();
}
bool StunAnswer(const uint8_t* p, int n) {
    Room& r = g_room;
    if (n < 20 || p[0] != 0x01 || p[1] != 0x01 || std::memcmp(p + 8, r.stun_id, 12)) return false;
    for (int at = 20; at + 4 <= n;) {
        const int type = p[at] << 8 | p[at + 1], len = p[at + 2] << 8 | p[at + 3];
        if (at + 4 + len > n) break;
        if ((type == 0x0020 || type == 0x0001) && len >= 8 && p[at + 5] == 1) {  // (XOR-)MAPPED-ADDRESS, IPv4
            uint16_t port = uint16_t(p[at + 6] << 8 | p[at + 7]);
            uint32_t ip = uint32_t(p[at + 8]) << 24 | uint32_t(p[at + 9]) << 16 | uint32_t(p[at + 10]) << 8 | p[at + 11];
            if (type == 0x0020) port ^= 0x2112, ip ^= 0x2112A442u;
            r.public_addr = IpText(ip) + ":" + std::to_string(port);
            if (type == 0x0020) break;
        }
        at += 4 + ((len + 3) & ~3);
    }
    return true;
}
bool FromPeerIp(const sockaddr_in& from) {
    for (const sockaddr_in& p : g_room.peers)
        if (p.sin_addr.s_addr == from.sin_addr.s_addr) return true;
    return false;
}

}  // namespace

// ---------------------------------------------------------------- starting

void RoomHost() {
    Room& r = g_room;
    CloseSock();
    r = Room{};
    r.host = true;
    r.t0 = Clock::now();
    if (!WsaUp()) return Fail("No network", "Windows did not let the game use the network.");
    r.loop = Loopback();
    const uint32_t ip = r.loop ? 0x7F000001u : LanAddress();
    if (!ip) return Fail("No network found", "This PC is not on a network. Connect it to your router (cable or Wi-Fi) and try again.");
    r.sock = OpenUdp(r.loop ? 0x7F000001u : INADDR_ANY, coop::DirectPort(), false);
    if (r.sock == INVALID_SOCKET)
        return Fail("The game port is busy", "UDP port " + std::to_string(coop::DirectPort()) + " is in use on this PC: another copy of the game may be hosting. Close it and try again.");
    r.code = coop::RoomCodeEncode(ip);
    r.lan = IpText(ip);
    r.st = St::HostWait;
    LOGR("room: hosting, room code %s, waiting for player 2 (UDP %u%s)", r.code.c_str(), unsigned(coop::DirectPort()), r.loop ? ", this PC only" : "");
}

void RoomJoin(const std::string& typed) {
    Room& r = g_room;
    CloseSock();
    r = Room{};
    r.host = false;
    r.target = typed;
    r.t0 = r.sent = Clock::now() - std::chrono::seconds(1);
    if (!WsaUp()) return Fail("No network", "Windows did not let the game use the network.");
    // a room code, or an address "a.b.c.d" / "a.b.c.d:port"
    uint32_t ip = 0;
    uint16_t port = coop::DirectPort();
    const bool address = typed.find_first_of(".:") != std::string::npos;
    if (typed.empty())
        return Fail("No room code typed", "Type the room code the host sees on their screen.", "A room code is 7 letters and digits, like K7QX2FA.");
    if (address) {
        std::string host = typed;
        if (const size_t c = typed.rfind(':'); c != std::string::npos && typed.find(':') == c) {
            host = typed.substr(0, c);
            const int p = std::atoi(typed.c_str() + c + 1);
            if (p <= 0 || p > 65535) return Fail("That address is not right", "The port after the colon must be a number from 1 to 65535.", "Example: 203.0.113.5 or 203.0.113.5:47100");
            port = uint16_t(p);
        }
        in_addr a{};
        if (inet_pton(AF_INET, host.c_str(), &a) != 1)
            return Fail("That address is not right", "\"" + typed + "\" is not an IPv4 address.", "An address is four numbers with dots, like 203.0.113.5. A room code has no dots.");
        ip = ntohl(a.s_addr);
    } else if (!coop::RoomCodeDecode(typed, ip)) {
        return Fail("That is not a room code", "\"" + typed + "\" is not a room code.",
                    "A room code is exactly 7 letters and digits, like K7QX2FA (there is no 0, O, 1 or I in a code).");
    }
    if (ip == 0 || ip == 0xFFFFFFFFu || (ip >> 28) >= 14)
        return Fail("That is not a room code", "That code does not point at a PC.", "Check the code with the host: 7 letters and digits.");
    r.loop = (ip >> 24) == 127;
    r.to.sin_family = AF_INET;
    r.to.sin_addr.s_addr = htonl(ip);
    r.to.sin_port = htons(port);
    // the guest's own game port (the game uses it next): its router keeps the way back open for the game too
    r.sock = OpenUdp(r.loop ? 0x7F000001u : INADDR_ANY, uint16_t(coop::DirectPort() + 1), true);
    if (r.sock == INVALID_SOCKET) return Fail("No network", "The game could not open a network port on this PC.");
    r.st = St::Trying;
    LOGR("room: joining %s (UDP %u)", address ? "an address" : typed.c_str(), unsigned(port));
}

// ---------------------------------------------------------------- LOCAL (PON) agent/launcher2: lobby rooms

bool RoomOpenLobby(bool host) {
    Room& r = g_room;
    CloseSock();
    r = Room{};
    r.host = host;
    r.lobby = true;
    r.t0 = r.opened = Clock::now();
    if (!WsaUp()) return r.lobby_error = "Windows did not let the game use the network.", false;
    r.loop = Loopback();
    r.lan_ip = r.loop ? 0x7F000001u : LanAddress();
    if (!r.lan_ip) return r.lobby_error = "This PC is not on a network.", false;
    // the port the game uses next (host 47100, player 2 47101): what the routers learn now still holds for the game
    const uint16_t port = uint16_t(coop::DirectPort() + (host ? 0 : 1));
    r.sock = OpenUdp(r.loop ? 0x7F000001u : INADDR_ANY, port, !host);
    if (r.sock == INVALID_SOCKET)
        return r.lobby_error = "UDP port " + std::to_string(port) + " is in use on this PC: close the other copy of the game and try again.", false;
    sockaddr_in me{};
    int ml = sizeof me;
    getsockname(r.sock, reinterpret_cast<sockaddr*>(&me), &ml);
    r.local_port = ntohs(me.sin_port);
    r.st = host ? St::HostWait : St::Trying;
    StunStart();
    if (r.stun.sin_port) StunSend();
    return true;
}
const std::string& RoomLobbyError() { return g_room.lobby_error; }

// this PC's addresses for the lobby: the public one (if the STUN server answered) and the one on this network
bool RoomCandidates(std::string& out) {
    const Room& r = g_room;
    if (!r.lobby || r.sock == INVALID_SOCKET) return false;
    if (r.stun.sin_port && r.public_addr.empty() && Since(r.opened) < 2.0) return false;
    const std::string lan = IpText(r.lan_ip) + ":" + std::to_string(r.local_port);
    out = "PON1:" + (r.public_addr.empty() || r.public_addr == lan ? lan : r.public_addr + "," + lan);
    return true;
}
void RoomSetPeers(const std::string& text) {
    Room& r = g_room;
    if (!r.lobby || text == r.peers_text || text.rfind("PON1:", 0) != 0) return;
    r.peers_text = text;
    r.peers.clear();
    for (size_t at = 5; at < text.size() && r.peers.size() < 4;) {
        size_t end = text.find(',', at);
        if (end == std::string::npos) end = text.size();
        sockaddr_in a{};
        if (ParseAddr(text.substr(at, end - at), a)) r.peers.push_back(a);
        at = end + 1;
    }
    r.t0 = Clock::now();
    r.sent = Clock::time_point{};
    if (!r.peers.empty()) LOGR("room: the lobby gave the other PC's addresses (%d), calling", int(r.peers.size()));
}
bool RoomConnected() { return g_room.lobby && g_room.st == St::Connected; }
uint32_t RoomTheirDevice() { return g_room.have_peer ? g_room.their_device : 0; }
std::string RoomSaveWarning() { return g_room.st == St::Connected && g_room.saves_differ ? kSavesDiffer : std::string(); }
bool RoomStart() {
    Room& r = g_room;
    if (!r.lobby || !r.host || r.st != St::Connected) return false;
    if (!r.starting) {
        r.starting = true;
        r.start_at = Clock::now();
        LOGR("room: Start game");
    }
    return true;
}
bool RoomStarting() { return g_room.lobby && g_room.starting; }
bool RoomTakeError(std::string& out) {
    if (g_room.lobby_error.empty()) return false;
    out.swap(g_room.lobby_error);
    g_room.lobby_error.clear();
    return true;
}

void RoomCancel() {
    if (g_room.have_peer && g_room.sock != INVALID_SOCKET) Send(kBye, kWhyNone, g_room.to);
    if (g_room.st != St::Idle) LOGR("room: closed");
    CloseSock();
    g_room.st = St::Idle;
}

bool RoomOpen() { return !g_room.lobby && g_room.st != St::Idle; }  // (a lobby room is drawn by the Online screen)
bool RoomBusy() { return !g_room.lobby && (g_room.st == St::HostWait || g_room.st == St::Trying || g_room.st == St::Connected); }
int RoomTakeResult() {
    const int r = g_room.result;
    g_room.result = -1;
    return r;
}

// ---------------------------------------------------------------- the network, every launcher frame (also minimised)

void RoomPoll() {
    Room& r = g_room;
    if (r.sock == INVALID_SOCKET) return;
    uint8_t buf[1024];
    for (;;) {
        sockaddr_in from{};
        int fl = sizeof from;
        const int n = recvfrom(r.sock, reinterpret_cast<char*>(buf), sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &fl);
        if (n <= 0) break;
        if (r.lobby && r.stun.sin_port && from.sin_port == r.stun.sin_port && from.sin_addr.s_addr == r.stun.sin_addr.s_addr) {
            StunAnswer(buf, n);
            continue;
        }
        Msg m;
        if (!Unpack(buf, n, m)) continue;
        if (r.lobby && m.type == kPunch) continue;  // it has opened the way; the hello does the rest
        const bool same_peer = r.have_peer && from.sin_addr.s_addr == r.to.sin_addr.s_addr && from.sin_port == r.to.sin_port;
        if (r.host) {
            if (same_peer && m.device) r.their_device = m.device;
            if (m.type == kHello) {
                uint8_t why = kWhyNone;
                if (m.proto != kRoomProto) why = kWhyProto;
                else if (m.build != coop::ExeBuildId()) why = kWhyBuild;
                else if (m.hash != coop::GameplayHash()) why = kWhySettings;
                else if (r.have_peer && !same_peer) why = kWhyBusy;
                if (why != kWhyNone) {
                    if (r.lobby && why != kWhyBusy) r.lobby_error = why == kWhySettings
                        ? "Player 2 cannot play with you: different gameplay settings (" + [&] { const auto d = Differences(m.values, "player 2's"); return d.empty() ? std::string("?") : d[0]; }() + ")."
                        : "Player 2 cannot play with you: their game is a different version.";
                    sockaddr_in back = from;
                    Send(kRefuse, why, back);
                    if (why == kWhyBusy) continue;
                    if (why == kWhySettings) {
                        const auto d = Differences(m.values, "player 2's");
                        r.note = "Player 2 could not join: different gameplay settings (" + (d.empty() ? std::string("?") : d[0]) + ").";
                    } else {
                        r.note = "Player 2 could not join: their game is a different version (" + (m.version.empty() ? std::string("older") : m.version) + ").";
                    }
                    LOGR("room: refused a player (%s)", why == kWhySettings ? "gameplay settings differ" : "different build");
                    continue;
                }
                if (m.has_saves) {
                    const bool differ = m.saves != SaveDigest();
                    if (differ && !r.saves_differ) LOGR("room: the two players' save games differ");
                    r.saves_differ = differ;
                }
                if (!r.have_peer) {
                    r.have_peer = true;
                    r.to = from;
                    r.their_name = m.name;
                    LOGR("room: player 2 says hello (same build %08X, same gameplay settings %08X)", m.build, m.hash);
                }
                if (same_peer || !r.lobby) r.heard = Clock::now();
                Send(kWelcome, kWhyNone, r.to);
            } else if (m.type == kReady && same_peer && r.st == St::Connected) {
                r.heard = Clock::now();
            } else if (m.type == kReady && same_peer && r.st == St::HostWait) {
                r.heard = Clock::now();
                r.st = St::Connected;
                r.connected_at = Clock::now();
                char ip[32];
                inet_ntop(AF_INET, &r.to.sin_addr, ip, sizeof ip);
                // a loopback guest (tests on one PC): tell netplay where it is (it binds loopback then); otherwise netplay learns
                // the guest from its first packet (the guest's router may give it another port)
                if ((ntohl(r.to.sin_addr.s_addr) >> 24) == 127 && !r.lobby) coop::SetMetPeer(std::string(ip) + ":" + std::to_string(coop::DirectPort() + 1));
                LOGR("room: connected to player 2");
            } else if (m.type == kBye && same_peer) {
                r.have_peer = false;
                r.their_name.clear();
                if (r.st == St::Connected) r.st = St::HostWait;
                r.note = "Player 2 left before the game started.";
                LOGR("room: player 2 left");
            }
        } else {
            // lobby: the answer may come from any of the host's addresses (or the port its router chose)
            if (r.lobby && !r.have_peer) {
                if (!FromPeerIp(from)) continue;
            } else if (from.sin_addr.s_addr != r.to.sin_addr.s_addr || from.sin_port != r.to.sin_port) {
                continue;
            }
            r.heard = Clock::now();
            if (m.device) r.their_device = m.device;
            if (m.type == kGo && r.lobby && r.st == St::Connected) {
                if (!r.starting) r.starting = true, r.start_at = Clock::now(), LOGR("room: the host pressed Start");
            } else if (m.type == kWelcome && r.st == St::Trying) {
                if (m.has_saves && (r.saves_differ = m.saves != SaveDigest())) LOGR("room: the two players' save games differ");
                if (r.lobby) r.to = from;
                r.have_peer = true;
                r.their_name = m.name;
                r.st = St::Connected;
                r.connected_at = Clock::now();
                LOGR("room: connected to the host (same build %08X, same gameplay settings %08X)", m.build, m.hash);
            } else if (m.type == kRefuse && r.st == St::Trying) {
                if (r.lobby) r.lobby_error = m.why == kWhyBuild || m.why == kWhyProto ? "Different version: both players need the same download (update the older one)."
                                             : m.why == kWhySettings ? "Different gameplay settings: " + [&] { const auto d = Differences(m.values, "host's"); return d.empty() ? std::string("?") : d[0]; }() + ". Change them so both match."
                                             : "Someone else has already joined this room.";
                if (m.why == kWhyBuild || m.why == kWhyProto) {
                    Fail("Different version", "The host's game is a different version of Path of Neo Remastered (host " +
                                                  (m.version.empty() ? std::string("older") : m.version) + " build " + Hex8(m.build) + ", yours " +
                                                  app::kVersion + " build " + Hex8(coop::ExeBuildId()) + ").",
                         "Both players need the same download. Update the older one and try again.");
                } else if (m.why == kWhySettings) {
                    const auto d = Differences(m.values, "host's");
                    std::string list;
                    for (size_t i = 0; i < d.size() && i < 4; i++) list += (i ? "\n" : "") + d[i];
                    Fail("Different gameplay settings", "Both games must play the same game. These settings differ:\n" + list,
                         "Change them in Settings (Game, Controls) on one PC so they match, then try again.");
                } else {
                    Fail("The room is full", "Someone else has already joined this room.", "Ask the host to host again for you.");
                }
            } else if (m.type == kBye) {
                if (r.lobby) r.lobby_error = "The host left: the room is closed.";
                Fail("The host left", "The host closed the room before the game started.", "Ask them to host again, then try again.");
            }
        }
    }
    // timers
    if (r.lobby) {
        if (r.sock == INVALID_SOCKET) return;
        if (r.stun.sin_port && r.public_addr.empty() && Since(r.opened) < 3.0 && Since(r.stun_sent) >= 0.5) StunSend();
        const bool due = Since(r.sent) >= 0.25;
        if (due && !r.peers.empty() && (r.st == St::HostWait || r.st == St::Trying)) {
            for (const sockaddr_in& p : r.peers) Send(r.host ? kPunch : kHello, kWhyNone, p);
            r.sent = Clock::now();
        }
        if (due && r.st == St::Connected) {
            Send(r.starting && r.host ? kGo : r.host ? kWelcome : kReady, kWhyNone, r.to);
            r.sent = Clock::now();
        }
        if (!r.host && r.st == St::Trying && !r.peers.empty() && Since(r.t0) > kTimeout) {
            r.lobby_error = "The two PCs could not reach each other. The host's router may block it: forward UDP 47100 on it, or use a direct code on one network.";
            return Fail("No answer from the host", r.lobby_error);
        }
        if (r.st == St::Connected && !r.starting && Since(r.heard) > 8.0) {
            if (r.host) {
                r.st = St::HostWait;
                r.have_peer = false;
                r.peers.clear();
                r.peers_text.clear();
                r.lobby_error = "Player 2 stopped answering.";
                LOGR("room: player 2 stopped answering");
            } else {
                r.lobby_error = "The host stopped answering.";
                return Fail("The host left", r.lobby_error);
            }
        }
        if (r.st == St::Connected && r.starting && !r.started && Since(r.start_at) >= 1.0) {
            r.started = true;
            r.code = online::Get().code;  // LOCAL (PON) overlay: RoomCode() for the game's panel
            coop::SetMetPeer(AddrText(r.to), r.host ? uint16_t(0) : r.local_port);
            r.result = r.host ? int(coop::kHost) : int(coop::kJoin);
            LOGR("room: starting the game as %s", r.host ? "host (player 1)" : "player 2");
        }
        return;
    }
    if (!r.host && r.st == St::Trying) {
        if (Since(r.sent) >= 0.3) {
            Send(kHello, kWhyNone, r.to);
            r.sent = Clock::now();
            r.attempts++;
        }
        if (Since(r.t0) > kTimeout + 1.0)
            Fail("No answer from the host", "Nothing answered at " + std::string(r.target.find_first_of(".:") != std::string::npos ? "that address" : "room " + r.target) +
                                                 " for 15 seconds.",
                 "Check the code. The host must still be on the screen that shows it. Over the internet the host must forward "
                 "UDP 47100 on their router and you type their public address instead of the code.");
    }
    if (!r.host && r.st == St::Connected && Since(r.sent) >= 0.1) {
        Send(kReady, kWhyNone, r.to);
        r.sent = Clock::now();
    }
    if (r.st == St::Connected && Since(r.connected_at) >= (r.saves_differ ? kSavesShow : kConnectedShow) && !r.started) {
        r.started = true;
        // keep the socket open until the launcher closes (the guest's READYs keep flowing); the game binds the port after
        r.result = r.host ? int(coop::kHost) : int(coop::kJoin);
        LOGR("room: both ready, starting the game as %s", r.host ? "host (player 1)" : "player 2");
    }
}

void RoomShutdown() {  // the launcher is closing: free the port for the game
    if (g_room.sock != INVALID_SOCKET) {
        if (g_room.lobby && g_room.host && g_room.starting)
            for (int i = 0; i < 3; i++) Send(kGo, kWhyNone, g_room.to);
        if (!g_room.host && g_room.st == St::Connected)
            for (int i = 0; i < 3; i++) Send(kReady, kWhyNone, g_room.to);  // last word: the host sees us even if earlier ones were lost
        CloseSock();
    }
}

// ---------------------------------------------------------------- the screen

namespace {
std::string g_shot;  // tests (PON_ROOM_AUTOSHOT=1): a launcher shot of each new room screen, taken by launcher.cpp
St g_shot_st = St::Idle;
int g_shot_n = 0;
}  // namespace
std::string RoomTakeShot() {
    std::string s;
    s.swap(g_shot);
    return s;
}

bool RoomFrame(uint32_t press, ImDrawList* dl, float s, float iw, float ih, ImFont* (*font)(int, int)) {
    Room& r = g_room;
    if (r.st == St::Idle) return false;
    if (r.st != g_shot_st) {
        g_shot_st = r.st;
        static const bool on = [] { const char* e = std::getenv("PON_ROOM_AUTOSHOT"); return e && *e == '1'; }();
        static const char* const kNames[] = {"idle", "wait", "trying", "connected", "error"};
        if (on) g_shot = "room" + std::to_string(++g_shot_n) + "_" + (r.host ? "host_" : "join_") + kNames[int(r.st)];
    }
    // keys: B / Esc cancel or back; A / Enter: try again on an error; X / C / Ctrl+C copy the code
    ImGuiIO& io = ImGui::GetIO();
    bool copy = (press & kMusic) != 0, back = (press & kBack) != 0, again = (press & kAccept) != 0;
    for (int i = 0; i < io.InputQueueCharacters.Size; i++) {
        const unsigned c = io.InputQueueCharacters[i];
        if (c == 27) back = true;
        else if (c == 13) again = true;
        else if (c == 3 || c == 'c' || c == 'C') copy = true;
    }
    auto P = [s](float x, float y) { return ImVec2(std::round(x * s), std::round(y * s)); };
    auto text = [&](int fam, int size, float x, float y, ImU32 col, const std::string& t, float wrap = 0) {
        dl->AddText(font(fam, size), std::round(size * s), P(x, y), col, t.c_str(), nullptr, wrap > 0 ? wrap * s : 0.0f);
    };
    auto width = [&](int fam, int size, const std::string& t) { return font(fam, size)->CalcTextSizeA(std::round(size * s), FLT_MAX, 0, t.c_str()).x / s; };
    auto centre = [&](int fam, int size, float cx, float y, ImU32 col, const std::string& t) { text(fam, size, cx - width(fam, size, t) / 2, y, col, t); };
    // LOCAL (PON) agent/lobby: the Shinobi look
    const ImU32 dim = IM_COL32(0, 0, 0, 215), glass = IM_COL32(14, 15, 15, 252), edge = IM_COL32(90, 92, 92, 255),
                hot = IM_COL32(255, 255, 255, 255), white = IM_COL32(255, 255, 255, 255), body = IM_COL32(170, 175, 173, 255),
                amber = IM_COL32(255, 194, 77, 255), red = IM_COL32(255, 110, 110, 255), keybg = IM_COL32(38, 39, 39, 240);
    dl->AddRectFilled(P(0, 0), P(iw, ih), dim);
    const float pw = 900, ph = r.st == St::Error ? 420 : 620, px = std::round((iw - pw) / 2), py = std::round((ih - ph) / 2), cx = px + pw / 2;
    dl->AddRectFilled(P(px, py), P(px + pw, py + ph), glass, 2 * s);
    dl->AddRect(P(px, py), P(px + pw, py + ph), r.st == St::Error ? red : edge, 2 * s, 0, std::max(1.0f, 1.5f * s));
    const double t = ImGui::GetTime();
    const std::string dots = std::string(size_t(std::fmod(t * 2, 4.0)), '.');
    auto button = [&](float x, float y, float w, const char* key, const char* label, bool primary) {
        dl->AddRectFilled(P(x, y), P(x + w, y + 50), primary ? IM_COL32(110, 112, 112, 255) : keybg, 2 * s);
        dl->AddRect(P(x, y), P(x + w, y + 50), primary ? hot : edge, 2 * s, 0, std::max(1.0f, 1.5f * s));
        const std::string l = std::string(key) + "   " + label;
        text(1, 20, x + (w - width(1, 20, l)) / 2, y + 13, white, l);
        return ImGui::IsMouseClicked(0) && ImGui::IsMouseHoveringRect(P(x, y), P(x + w, y + 50), false);
    };

    if (r.st == St::HostWait || (r.st == St::Connected && r.host)) {
        text(2, 28, px + 40, py + 30, white, "Direct line: hosting");
        text(0, 18, px + 40, py + 72, body, "You are Neo. Give player 2 this direct code:");
        // the code, big, in boxes (mono: no 0/O 1/I mix-ups, and the alphabet has none of them anyway)
        const float bw = 96, bh = 120, gap = 14, total = 7 * bw + 6 * gap, bx = cx - total / 2, by = py + 116;
        for (int i = 0; i < 7 && i < int(r.code.size()); i++) {
            const float x = bx + i * (bw + gap);
            dl->AddRectFilled(P(x, by), P(x + bw, by + bh), IM_COL32(12, 12, 12, 255), 2 * s);
            dl->AddRect(P(x, by), P(x + bw, by + bh), hot, 2 * s, 0, std::max(1.0f, 2.0f * s));
            const std::string ch(1, r.code[size_t(i)]);
            text(4, 80, x + (bw - width(4, 80, ch)) / 2, by + 10, white, ch);
        }
        const bool copied = Since(r.copied_at) < 2.0;
        if (r.st == St::Connected) {
            centre(2, 34, cx, py + 270, hot, "Trinity has jacked in" + std::string(r.their_name.empty() ? "" : ": " + r.their_name));
            centre(0, 20, cx, py + 318, body, "Same version, same settings. Jacking in" + dots);
        } else {
            centre(2, 30, cx, py + 270, hot, "The line is open. Waiting for player 2" + dots);
            centre(0, 18, cx, py + 314, body, copied ? "Code copied: paste it to player 2 (Ctrl+V)." : "On their PC: Online co-op, Join with a code, then this code.");
        }
        text(1, 19, px + 40, py + 360, white, "Same network (home Wi-Fi or cable): the code is all player 2 needs.");
        text(0, 18, px + 40, py + 392, body,
             "Over the internet: forward UDP 47100 on your router to this PC (" + r.lan + "), then give player 2 your public IP "
             "address instead of the code (search \"what is my IP\").", pw - 80);
        if (r.st == St::Connected && r.saves_differ) text(0, 18, px + 40, py + 470, amber, kSavesDiffer, pw - 80);
        else if (!r.note.empty()) text(0, 18, px + 40, py + 470, amber, r.note, pw - 80);
        const bool c1 = button(px + 40, py + ph - 80, 300, KeyName(kMusic), copied ? "Copied" : "Copy code", false);
        const bool c2 = button(px + pw - 340, py + ph - 80, 300, KeyName(kBack), "Cancel", false);
        if ((copy || c1) && OpenClipboard(nullptr)) {
            EmptyClipboard();
            if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, r.code.size() + 1)) {
                std::memcpy(GlobalLock(h), r.code.c_str(), r.code.size() + 1);
                GlobalUnlock(h);
                SetClipboardData(CF_TEXT, h);
            }
            CloseClipboard();
            r.copied_at = Clock::now();
        }
        if ((back || c2) && r.st == St::HostWait) RoomCancel();
    } else if (r.st == St::Trying || r.st == St::Connected) {
        text(2, 28, px + 40, py + 30, white, "Direct line: joining");
        const bool addr = r.target.find_first_of(".:") != std::string::npos;
        text(0, 18, px + 40, py + 72, body, addr ? "You are Trinity. Dialling the host's address:" : "You are Trinity. Dialling the code:");
        centre(4, addr ? 48 : 80, cx, py + 120, white, addr ? r.target : r.target);
        if (r.st == St::Connected) {
            centre(2, 34, cx, py + 270, hot, "Connected to the host" + std::string(r.their_name.empty() ? "" : ": " + r.their_name));
            centre(0, 20, cx, py + 318, body, "Same version, same settings. Jacking in" + dots);
        } else {
            centre(2, 30, cx, py + 270, hot, "Dialling" + dots);
            char left[64];
            std::snprintf(left, sizeof left, "Waiting for the host to answer (%d s left)", std::max(0, int(kTimeout + 1.0 - Since(r.t0) + 0.5)));
            centre(0, 18, cx, py + 314, body, left);
        }
        text(0, 18, px + 40, py + 380, body, "Each PC runs its own game; only the buttons travel. Nothing is streamed.", pw - 80);
        if (r.st == St::Connected && r.saves_differ) text(0, 18, px + 40, py + 430, amber, kSavesDiffer, pw - 80);
        if (button(px + pw - 340, py + ph - 80, 300, KeyName(kBack), "Cancel", false) || (back && r.st == St::Trying)) RoomCancel();
    } else if (r.st == St::Error) {
        text(2, 28, px + 40, py + 30, red, r.title);
        text(0, 20, px + 40, py + 90, white, r.body, pw - 80);
        const float body_h = font(0, 20)->CalcTextSizeA(std::round(20 * s), FLT_MAX, (pw - 80) * s, r.body.c_str()).y / s;
        if (!r.hint.empty()) text(0, 18, px + 40, py + 90 + body_h + 24, body, r.hint, pw - 80);
        const bool a = button(px + 40, py + ph - 80, 300, KeyName(kAccept), "Try again", true);
        const bool b = button(px + pw - 340, py + ph - 80, 300, KeyName(kBack), "Back", false);
        if (a || again) {
            if (r.host) RoomHost();
            else return true;  // the caller opens the code entry again (the typed code may be what is wrong)
        } else if (b || back) {
            RoomCancel();
        }
    }
    return false;
}

const std::string& RoomTarget() { return g_room.target; }
const std::string& RoomCode() { return g_room.code; }

}  // namespace app::launcher::mp

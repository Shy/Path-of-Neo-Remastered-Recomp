// LOCAL (PON): online co-op as native lockstep netplay (agent/net, research/net_status.md).
// Each PC runs its own copy of the game; only the players' pad inputs travel (UDP), one input per game frame. A frame's
// input is used only once both players' inputs for it are known, so both games get identical input on identical frames.
// Deterministic mode (app::Deterministic: 30 fps, one logic tick per frame, fixed random seeds, frame-based input) makes
// "same input -> same game". A per-frame state hash (PON_NET_HASH / --net-hash) proves it and is exchanged for desync
// detection. Command line and hash log format: research/net_status.md (the contract other agents use).
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>  // LOCAL (PON) agent/netdc
#include <ctime>
#include <deque>
#include <filesystem>
#include <map>
#include <random>
#include <set>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/app.h"
#include "app/coop_settings.h"
#include "app/build_id.h"  // LOCAL (PON) agent/netdc
#include "coop.h"
#include "levelselect.h"  // LOCAL (PON) agent/online: PON_NET_WARPS
#include "core/input.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "xdk/hle.h"
#include "kernel/memory.h"
#include "app/test_dialog.h"  // LOCAL (PON): no modal dialogs in self tests
#include "common/net_panel.h"  // LOCAL (PON) overlay

namespace features { bool MenuOpen(); }
uint8_t PonFilmFlag();  // LOCAL (PON): films.cpp
void PonBootPad(int, input::Pad&);  // boot.cpp: the autosave notice answer, by game frame in this mode (the same on both PCs)

namespace pon_netload { void FrameStart(); }  // LOCAL (PON): netload.cpp
namespace pon_netdiff { void FrameStart(uint32_t f); }  // LOCAL (PON): agent/netdiff (netdiff.cpp)
namespace pon_net {
void Shutdown();
bool OnGameThread();  // LOCAL (PON) agent/netdc
namespace {

// ---- configuration: command line first, then the environment ---------------------------------------------------------
std::vector<std::wstring> Args() {
    int n = 0;
    std::vector<std::wstring> v;
    if (LPWSTR* a = CommandLineToArgvW(GetCommandLineW(), &n)) {
        for (int i = 0; i < n; i++) v.emplace_back(a[i]);
        LocalFree(a);
    }
    return v;
}
std::string Narrow(const std::wstring& w) { return std::string(w.begin(), w.end()); }
// value of "--name value" (or "--name=value"); has = the flag is present at all
std::string Opt(const char* name, const char* env, bool* has = nullptr) {
    static const std::vector<std::wstring> args = Args();
    const std::wstring key(name, name + std::strlen(name));
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == key) {
            if (has) *has = true;
            return i + 1 < args.size() && args[i + 1].rfind(L"--", 0) != 0 ? Narrow(args[i + 1]) : std::string("1");
        }
        if (args[i].rfind(key + L"=", 0) == 0) {
            if (has) *has = true;
            return Narrow(args[i].substr(key.size() + 1));
        }
    }
    if (env) {
        if (const char* e = std::getenv(env); e && *e) {
            if (has) *has = true;
            return e;
        }
    }
    return {};
}

struct Config {
    int role = 0;  // 0 no session, 1 host (player 1), 2 join (player 2)
    bool det = false, p2 = false;
    uint16_t port = 0;
    std::string peer_ip;
    uint16_t peer_port = 0;
    uint32_t delay = 2;
    bool delay_fixed = false;       // LOCAL (PON) agent/netdc: --net-delay given: fixed; else automatic from the measured round trip
    uint32_t delay_min = 2;         // LOCAL (PON) agent/netdc: --net-delay-min / PON_NET_DELAY_MIN: the automatic delay's floor
    uint32_t hold_ms = 66;          // LOCAL (PON) agent/netdc: a frame waits at most this long for the other's input, then the
                                    // game is held (drawn, no logic tick) and the frame is tried again: the picture never freezes
    uint32_t busy_ms = 90000;       // LOCAL (PON) agent/netdc: the other game is alive but not moving on (loading?): wait this long
    std::string sim;                // LOCAL (PON) agent/netdc: --net-sim / PON_NET_SIM "lat=40,jit=10,loss=2,cut=900:5000" (tests)
    std::string hash_file, fine_file, pad_script;
    uint32_t shot_every = 0;
    uint32_t wait_gone_ms = 10000;  // LOCAL (PON) agent/netdc: nothing at all from the other game this long = connection lost (was 15 s)
    bool keep_going = false;        // --net-keep-going: after a desync stay in the session (planted-fault tests)
    std::string trace_file;       // --net-trace <file>: game-thread events per frame (Mersenne draws with caller, ...)
    std::vector<uint32_t> dump_at;
    uint32_t plant_frame = 0, plant_addr = 0, plant_value = 0;  // --net-plant f:addr:value (hex addr/value): a planted fault  // --net-dump f1,f2: raw .data/.bss beside the hash log at those frames (<hash>.<f>.bin)
};
const Config& Cfg() {
    static const Config c = [] {
        Config r;
        const std::string net = Opt("--net", "PON_NET");
        r.role = net == "host" ? 1 : net == "join" ? 2 : 0;
        r.det = app::Deterministic() || r.role != 0;
        r.p2 = !Opt("--net-p2", "PON_NET_P2").empty();
        const std::string port = Opt("--net-port", "PON_NET_PORT");
        r.port = uint16_t(port.empty() ? (r.role == 2 ? 47101 : 47100) : std::atoi(port.c_str()));
        std::string peer = Opt("--net-peer", "PON_NET_PEER");
        if (peer.empty()) peer = r.role == 2 ? "127.0.0.1:47100" : "127.0.0.1:47101";
        const size_t colon = peer.rfind(':');
        r.peer_ip = colon == std::string::npos ? peer : peer.substr(0, colon);
        r.peer_port = uint16_t(colon == std::string::npos ? 47100 : std::atoi(peer.c_str() + colon + 1));
        const std::string d = Opt("--net-delay", "PON_NET_DELAY");
        if (!d.empty() && d != "auto") { r.delay = uint32_t(std::clamp(std::atoi(d.c_str()), 0, 30)); r.delay_fixed = true; }
        if (const std::string dm = Opt("--net-delay-min", "PON_NET_DELAY_MIN"); !dm.empty()) r.delay_min = uint32_t(std::clamp(std::atoi(dm.c_str()), 0, 15));
        if (!r.delay_fixed) r.delay = std::max(r.delay, r.delay_min);
        if (const std::string h = Opt("--net-hold-ms", "PON_NET_HOLD_MS"); !h.empty()) r.hold_ms = uint32_t(std::max(0, std::atoi(h.c_str())));
        if (const std::string b = Opt("--net-busy-ms", "PON_NET_BUSY_MS"); !b.empty()) r.busy_ms = uint32_t(std::max(1000, std::atoi(b.c_str())));
        r.sim = Opt("--net-sim", "PON_NET_SIM");
        r.hash_file = Opt("--net-hash", "PON_NET_HASH");
        r.fine_file = Opt("--net-fine", "PON_NET_FINE");
        r.keep_going = !Opt("--net-keep-going", "PON_NET_KEEP_GOING").empty();
        r.trace_file = Opt("--net-trace", "PON_NET_TRACE");
        r.pad_script = Opt("--net-pad", "PON_PAD_TICKS");
        if (r.pad_script.empty()) r.pad_script = Opt("--net-pad-cotest", "PON_PAD_TICKSCRIPT");  // cotest's canonical name
        const std::string s = Opt("--net-shot-every", "PON_NET_SHOT_EVERY");
        r.shot_every = s.empty() ? 0 : uint32_t(std::max(0, std::atoi(s.c_str())));
        for (const std::string dl = Opt("--net-dump", "PON_NET_DUMP"); const char* q = dl.c_str(); ) {
            while (*q) { r.dump_at.push_back(uint32_t(std::strtoul(q, const_cast<char**>(&q), 10))); while (*q == ',') q++; }
            break;
        }
        if (const std::string pl = Opt("--net-plant", "PON_NET_PLANT"); !pl.empty())
            std::sscanf(pl.c_str(), "%u:%x:%x", &r.plant_frame, &r.plant_addr, &r.plant_value);
        const std::string g = Opt("--net-gone-ms", "PON_NET_GONE_MS");
        if (!g.empty()) r.wait_gone_ms = uint32_t(std::max(1000, std::atoi(g.c_str())));
        return r;
    }();
    return c;
}

float RF(uint32_t a) { uint32_t v = kernel::R32(a); float f; std::memcpy(&f, &v, 4); return f; }
void WF(uint32_t a, float f) { uint32_t v; std::memcpy(&v, &f, 4); kernel::W32(a, v); }
bool GuestPtr(uint32_t p) { return (p >= 0x10000 && p < 0x04000000) || (p >= 0x80000000u && p < mem::PhysicalEnd()); }

// ---- one frame's input --------------------------------------------------------------------------------------------------
constexpr uint8_t kFlagMenu = 1;  // this player's settings menu (F1) is open: both games hold the logic that frame
// the other bits are the film's (films.cpp PonFilmFlag): this player's full screen film is over, and which one
uint8_t g_film_both = 0;          // the film bits both players sent for this frame, 0 when they differ
struct In {
    uint16_t buttons = 0;
    uint8_t analog[8] = {};
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    uint8_t flags = 0;
};
constexpr size_t kInBytes = 19;
void Put(uint8_t* p, const In& in) {
    std::memcpy(p, &in.buttons, 2);
    std::memcpy(p + 2, in.analog, 8);
    std::memcpy(p + 10, &in.lx, 2);
    std::memcpy(p + 12, &in.ly, 2);
    std::memcpy(p + 14, &in.rx, 2);
    std::memcpy(p + 16, &in.ry, 2);
    p[18] = in.flags;
}
In Get(const uint8_t* p) {
    In in;
    std::memcpy(&in.buttons, p, 2);
    std::memcpy(in.analog, p + 2, 8);
    std::memcpy(&in.lx, p + 10, 2);
    std::memcpy(&in.ly, p + 12, 2);
    std::memcpy(&in.rx, p + 14, 2);
    std::memcpy(&in.ry, p + 16, 2);
    in.flags = p[18];
    return in;
}
In FromPad(const input::Pad& p) {
    In in;
    in.buttons = p.buttons;
    std::memcpy(in.analog, p.analog, 8);
    in.lx = p.lx; in.ly = p.ly; in.rx = p.rx; in.ry = p.ry;
    return in;
}
input::Pad ToPad(const In& in) {
    input::Pad p;
    p.connected = true;
    p.buttons = in.buttons;
    std::memcpy(p.analog, in.analog, 8);
    p.lx = in.lx; p.ly = in.ly; p.rx = in.rx; p.ry = in.ry;
    return p;
}
In Merge(const In& a, const In& b) {  // both players on Neo (no player 2 yet): buttons of either, the moved stick wins
    In o = a;
    o.buttons |= b.buttons;
    for (int i = 0; i < 8; i++) o.analog[i] = std::max(a.analog[i], b.analog[i]);
    if (!a.lx && !a.ly) { o.lx = b.lx; o.ly = b.ly; }
    if (!a.rx && !a.ry) { o.rx = b.rx; o.ry = b.ry; }
    o.flags = a.flags | b.flags;
    return o;
}

// ---- frame-based pad script ("frame:names[:frames held]") ---------------------------------------------------------------
struct ScriptStep { uint32_t at = 0, held = 3; In in; };
std::vector<ScriptStep> ParseScript(const std::string& s) {
    std::vector<ScriptStep> v;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t end = s.find(',', pos);
        if (end == std::string::npos) end = s.size();
        const std::string tok = s.substr(pos, end - pos);
        pos = end + 1;
        unsigned at = 0, held = 3;
        char names[96] = {};
        if (std::sscanf(tok.c_str(), "%u:%95[a-z0-9+]:%u", &at, names, &held) < 2) continue;
        ScriptStep st;
        st.at = at;
        st.held = std::max(1u, held);
        for (char* name = names; name && *name;) {
            char* plus = std::strchr(name, '+');
            if (plus) *plus = 0;
            static const char* kDigital[] = {"up", "down", "left", "right", "start", "back", "l3", "r3"};
            for (int i = 0; i < 8; i++)
                if (!std::strcmp(name, kDigital[i])) st.in.buttons |= uint16_t(1 << i);
            static const char* kAnalog[][3] = {{"a", "", ""}, {"b", "", ""}, {"x", "", ""}, {"y", "", ""},
                                               {"black", "rb", "r1"}, {"white", "lb", "l1"}, {"lt", "l2", ""}, {"rt", "r2", ""}};
            for (int i = 0; i < 8; i++)
                for (const char* alias : kAnalog[i])
                    if (*alias && !std::strcmp(name, alias)) st.in.analog[i] = 0xFF;
            if (!std::strcmp(name, "walk")) st.in.ly = 32767;
            if (!std::strcmp(name, "walkb")) st.in.ly = -32768;
            if (!std::strcmp(name, "walkl")) st.in.lx = -32768;
            if (!std::strcmp(name, "walkr")) st.in.lx = 32767;
            if (!std::strcmp(name, "look")) st.in.rx = 24000;
            if (!std::strcmp(name, "lookl")) st.in.rx = -24000;
            if (!std::strcmp(name, "looku")) st.in.ry = 24000;
            if (!std::strcmp(name, "lookd")) st.in.ry = -24000;
            name = plus ? plus + 1 : nullptr;
        }
        v.push_back(st);
    }
    return v;
}
bool ScriptAt(uint32_t frame, In& out) {
    static const std::vector<ScriptStep> steps = ParseScript(Cfg().pad_script);
    if (steps.empty()) return false;
    In o;
    for (const ScriptStep& s : steps)
        if (frame >= s.at && frame < s.at + s.held) o = Merge(o, s.in);
    out = o;
    return true;
}

// ---- state hash ---------------------------------------------------------------------------------------------------------
struct Hasher {
    uint64_t h = 0xCBF29CE484222325ull;
    void Add(uint64_t v) { h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2); h *= 0x100000001B3ull; }
    void Bytes(const void* p, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        size_t i = 0;
        for (; i + 8 <= n; i += 8) { uint64_t v; std::memcpy(&v, b + i, 8); Add(v); }
        for (; i < n; i++) Add(b[i]);
    }
};
constexpr uint32_t kDataStart = 0x2CD000, kDataEnd = 0x4A0000;  // .data + .bss of default.xbe (page aligned)
constexpr uint32_t kPages = (kDataEnd - kDataStart) / 0x1000;
std::atomic<uint64_t> g_rand_calls{0}, g_rand_mix{0}, g_rand_other{0};
DWORD g_game_thread = 0;

// ---- session state (game thread only, except the counters) -------------------------------------------------------------
uint32_t g_frame = 0;            // hook calls so far = the frame being started
In g_cur[2];                     // the inputs the game reads this frame (port 1, port 2)
input::Pad g_live;               // this PC's own pad, as last polled (before netplay replaced it)
bool g_live_menu = false;
FILE* g_hash = nullptr;
FILE* g_fine = nullptr;
std::map<uint32_t, uint64_t> g_my_checks;  // frame -> G hash (every 30 frames)
// LOCAL (PON) agent/online: the wider check beside G: every character, and the streaming heap (co-op's 120 MB pool above 64 MB
// holds the level parts and the general heap). A part may arrive a moment apart on two PCs, so only a difference that lasts over
// kMemBad checks in a row ends the session. PON_NET_MEMCHECK=0: off.
std::map<uint32_t, uint32_t> g_my_mem;  // frame -> wider hash
constexpr int kMemBad = 3;
uint64_t g_checks_ok = 0, g_desyncs = 0;
uint32_t g_first_desync = UINT32_MAX;

// ---- UDP lockstep ---------------------------------------------------------------------------------------------------------
constexpr uint8_t kProto = 1, kTypeInput = 1, kTypeBye = 2, kTypeAlive = 3;
constexpr uint32_t kMagic = 0x504F4E31;  // "PON1"
constexpr uint32_t kMaxResend = 24;
SOCKET g_sock = INVALID_SOCKET;
sockaddr_in g_peer{};
std::mutex g_peer_m;                       // LOCAL (PON) agent/netdc: g_peer is read by the keep-alive / simulator threads too
std::map<uint32_t, In> g_local, g_remote;  // by frame
uint32_t g_local_next = 0;                 // first frame not stamped yet
uint32_t g_remote_next = 0;                // first frame of theirs we do not have (contiguous)
uint32_t g_acked = 0;                      // they hold all of ours below this
uint64_t g_waits = 0, g_wait_us = 0, g_sent = 0, g_recv = 0;
std::atomic<uint64_t> g_last_rx_us{0};     // LOCAL (PON) agent/netdc: set by the receive thread at each packet's arrival
uint64_t g_last_tx_us = 0;
std::atomic<bool> g_peer_gone{false}, g_connected{false}, g_peer_known{true};
bool g_mismatch = false;
uint64_t NowUs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
sockaddr_in Peer() { std::lock_guard lk(g_peer_m); return g_peer; }

// ---- LOCAL (PON) agent/netdc: link quality ----------------------------------------------------------------------------------
// Every packet ends with a Tail: its number (loss), the sender's clock, an echo of the last clock it heard from us and how
// long it held that (so the round trip leaves out both games' frame waits), its input delay and how many
// of our packets it lost lately (our automatic delay covers one lost packet when there is loss).
struct Tail { uint32_t seq = 0, ts = 0, echo_ts = 0; uint16_t echo_age = 0; uint8_t delay = 0, loss = 0; };  // loss: of the other's packets, 0.1 %
constexpr size_t kTailBytes = 16;
void PutTail(uint8_t* p, const Tail& t) {
    std::memcpy(p, &t.seq, 4); std::memcpy(p + 4, &t.ts, 4); std::memcpy(p + 8, &t.echo_ts, 4); std::memcpy(p + 12, &t.echo_age, 2);
    p[14] = t.delay; p[15] = t.loss;
}
Tail GetTail(const uint8_t* p) {
    Tail t;
    std::memcpy(&t.seq, p, 4); std::memcpy(&t.ts, p + 4, 4); std::memcpy(&t.echo_ts, p + 8, 4); std::memcpy(&t.echo_age, p + 12, 2);
    t.delay = p[14]; t.loss = p[15];
    return t;
}
struct Link {
    std::mutex m;
    double rtt = -1, jit = 0;                       // ms, smoothed
    double rtt_sum = 0; uint64_t rtt_n = 0;         // session average
    uint32_t peer_ts = 0; uint64_t peer_ts_rx = 0;  // the other's last clock (0.1 ms) and when it arrived (us)
    uint32_t seq_lo = 0, seq_hi = 0; uint64_t got = 0; bool seq_any = false; uint64_t win_start = 0;  // this 2 s window
    double loss_in = 0;                             // % of the other's packets lost in the last window
    uint64_t lost_total = 0, got_total = 0;
    uint8_t peer_delay = 0, peer_loss = 0;  // the other's delay; how many of OUR packets it lost (0.1 %)
    uint32_t peer_frame = 0;
};
Link& L() { static Link* l = new Link; return *l; }  // never freed: the threads may outlive static destruction
std::atomic<uint32_t> g_seq{0};
std::atomic<bool> g_waiting{false};      // our game thread has waited 0.3 s+ for the other's input (sent in keep-alives)
std::atomic<uint64_t> g_peer_waiting_us{0};  // when the other last said it is waiting for ours (0: not)
std::atomic<uint32_t> g_delay{2};          // this PC's input delay now (frames)
Tail MakeTail() {
    Tail t;
    t.seq = ++g_seq;
    t.ts = uint32_t(NowUs() / 100);
    {
        std::lock_guard lk(L().m);
        if (L().peer_ts_rx) { t.echo_ts = L().peer_ts; t.echo_age = uint16_t(std::min<uint64_t>((NowUs() - L().peer_ts_rx) / 100, 65535)); }
    }
    t.delay = uint8_t(std::min<uint32_t>(g_delay.load(), 255));
    {
        std::lock_guard lk(L().m);
        t.loss = uint8_t(std::min(L().loss_in * 10.0, 255.0));
    }
    return t;
}
void NoteTail(const Tail& t, uint64_t arrival) {
    std::lock_guard lk(L().m);
    Link& l = L();
    l.peer_ts = t.ts; l.peer_ts_rx = arrival;
    l.peer_delay = t.delay; l.peer_loss = t.loss;
    if (t.echo_ts) {
        const int64_t d = int64_t(uint32_t(uint32_t(arrival / 100) - t.echo_ts)) - int64_t(t.echo_age);
        const double ms = double(d) / 10.0;
        if (ms >= 0 && ms < 5000) {
            if (l.rtt < 0) l.rtt = ms;
            else { l.jit = l.jit * 0.9 + std::fabs(ms - l.rtt) * 0.1; l.rtt = l.rtt * 0.9 + ms * 0.1; }
            l.rtt_sum += ms; l.rtt_n++;
        }
    }
    if (!l.seq_any) { l.seq_lo = l.seq_hi = t.seq; l.got = 0; l.seq_any = true; l.win_start = arrival; }
    l.seq_lo = std::min(l.seq_lo, t.seq); l.seq_hi = std::max(l.seq_hi, t.seq); l.got++;
    if (arrival - l.win_start > 2000000) {  // close the window: the numbers that never came are lost
        const uint64_t expect = uint64_t(l.seq_hi - l.seq_lo) + 1;
        const uint64_t lost = expect > l.got ? expect - l.got : 0;
        l.loss_in = expect ? 100.0 * double(lost) / double(expect) : 0;
        l.lost_total += lost; l.got_total += l.got;
        l.seq_any = false;
    }
}

// ---- LOCAL (PON) agent/netdc: network simulator (tests only) ----------------------------------------------------------------
// --net-sim / PON_NET_SIM "lat=40,jit=10,loss=2,cut=900:5000": this game's outgoing packets are delayed lat ms (+- jit ms,
// so they may arrive out of order), loss % are dropped, and from game frame F every packet is dropped for MS ms (an outage).
// Set on both games for a symmetric link: round trip = 2 x lat.
struct Sim { double lat = 0, jit = 0, loss = 0; uint32_t cut_frame = 0, cut_ms = 0; bool on = false; };
const Sim& SimCfg() {
    static const Sim s = [] {
        Sim r;
        const std::string& v = Cfg().sim;
        if (v.empty()) return r;
        size_t pos = 0;
        while (pos < v.size()) {
            size_t end = v.find(',', pos);
            if (end == std::string::npos) end = v.size();
            const std::string tok = v.substr(pos, end - pos);
            pos = end + 1;
            double x = 0; unsigned a = 0, b = 0;
            if (std::sscanf(tok.c_str(), "lat=%lf", &x) == 1) r.lat = std::max(0.0, x);
            else if (std::sscanf(tok.c_str(), "jit=%lf", &x) == 1) r.jit = std::max(0.0, x);
            else if (std::sscanf(tok.c_str(), "loss=%lf", &x) == 1) r.loss = std::clamp(x, 0.0, 100.0);
            else if (std::sscanf(tok.c_str(), "cut=%u:%u", &a, &b) == 2) { r.cut_frame = a; r.cut_ms = b; }
        }
        r.on = true;
        return r;
    }();
    return s;
}
struct SimQ {
    std::mutex m;
    std::condition_variable cv;
    std::multimap<uint64_t, std::vector<uint8_t>> q;
    std::mt19937 rng{12345};
    uint64_t dropped = 0, cut = 0, queued = 0;
};
SimQ& Q() { static SimQ* q = new SimQ; return *q; }
std::atomic<uint64_t> g_cut_until{0};
void SendNow(const uint8_t* b, size_t n) {
    const sockaddr_in to = Peer();
    sendto(g_sock, reinterpret_cast<const char*>(b), int(n), 0, reinterpret_cast<const sockaddr*>(&to), sizeof to);
}
void SimThread() {
    SimQ& s = Q();
    std::unique_lock lk(s.m);
    for (;;) {
        if (s.q.empty()) { s.cv.wait(lk); continue; }
        const uint64_t due = s.q.begin()->first, now = NowUs();
        if (due > now) { s.cv.wait_for(lk, std::chrono::microseconds(due - now)); continue; }
        std::vector<uint8_t> pkt = std::move(s.q.begin()->second);
        s.q.erase(s.q.begin());
        lk.unlock();
        SendNow(pkt.data(), pkt.size());
        lk.lock();
    }
}
// every packet of a session leaves through here (the simulator, when on, sits in between)
void RawSend(const uint8_t* b, size_t n) {
    if (g_sock == INVALID_SOCKET || !g_peer_known) return;
    const Sim& sim = SimCfg();
    if (!sim.on) { SendNow(b, n); return; }
    const uint64_t now = NowUs();
    SimQ& s = Q();
    std::lock_guard lk(s.m);
    if (now < g_cut_until.load()) { s.cut++; return; }
    if (sim.loss > 0 && std::uniform_real_distribution<double>(0, 100)(s.rng) < sim.loss) { s.dropped++; return; }
    double ms = sim.lat;
    if (sim.jit > 0) ms += std::uniform_real_distribution<double>(-sim.jit, sim.jit)(s.rng);
    s.q.emplace(now + uint64_t(std::max(0.0, ms) * 1000.0), std::vector<uint8_t>(b, b + n));
    s.queued++;
    s.cv.notify_one();
}

// ---- LOCAL (PON) agent/netdc: receive thread ---------------------------------------------------------------------------------
// Packets are read as they arrive (their arrival time is the true one for the round trip, even while the game thread draws
// or loads) and queued; the game thread takes them in Receive(). The event wakes a game thread that waits for an input.
struct Pkt { std::vector<uint8_t> d; sockaddr_in from{}; };
struct RxQ { std::mutex m; std::deque<Pkt> q; HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); };
RxQ& Rx() { static RxQ* r = new RxQ; return *r; }
size_t InputTailAt(const uint8_t* buf, int n) {  // where an input packet's Tail starts (0: an old packet without one)
    if (n < 27) return 0;
    const size_t at = 27 + size_t(buf[14]) * kInBytes + 4;
    return size_t(n) >= at + kTailBytes ? at : 0;
}
void RxThread() {
    uint8_t buf[2048];
    for (;;) {
        fd_set rs;
        FD_ZERO(&rs);
        FD_SET(g_sock, &rs);
        timeval tv{0, 100000};
        if (select(0, &rs, nullptr, nullptr, &tv) <= 0) continue;
        for (;;) {
            sockaddr_in from{};
            int fl = sizeof from;
            const int n = recvfrom(g_sock, reinterpret_cast<char*>(buf), sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &fl);
            if (n <= 0) break;
            if (n < 6 || buf[1] != kProto || std::memcmp(buf + 2, &kMagic, 4)) continue;
            if (g_peer_known) {  // another address's packets never count (silence, round trip, inputs): see Receive()
                const sockaddr_in pe = Peer();
                if (from.sin_addr.s_addr != pe.sin_addr.s_addr || from.sin_port != pe.sin_port) {
                    std::lock_guard lk(Rx().m);
                    Rx().q.push_back(Pkt{std::vector<uint8_t>(buf, buf + n), from});  // Receive() logs and drops it
                    continue;
                }
            }
            const uint64_t arrival = NowUs();
            g_last_rx_us = arrival;
            if (buf[0] == kTypeInput) { if (const size_t at = InputTailAt(buf, n)) NoteTail(GetTail(buf + at), arrival); }
            else if (buf[0] == kTypeAlive && n >= 10 + int(kTailBytes)) NoteTail(GetTail(buf + 10), arrival);
            {
                std::lock_guard lk(Rx().m);
                Rx().q.push_back(Pkt{std::vector<uint8_t>(buf, buf + n), from});
            }
            SetEvent(Rx().ev);
        }
    }
}
// keep-alive, 4 a second, from its own thread: the other game hears from us even while our game thread loads a level
// [type 3][proto][magic][our game frame u32][tail][u8 1 = waiting for your input]
void AliveThread() {
    for (;;) {
        Sleep(250);
        if (!g_connected || !g_peer_known || g_peer_gone) continue;
        uint8_t b[10 + kTailBytes + 1] = {kTypeAlive, kProto};
        std::memcpy(b + 2, &kMagic, 4);
        const uint32_t f = app::g_net_frame.load();
        std::memcpy(b + 6, &f, 4);
        PutTail(b + 10, MakeTail());
        b[10 + kTailBytes] = g_waiting ? 1 : 0;  // LOCAL (PON) agent/netdc: "I am stuck waiting for your input"
        RawSend(b, sizeof b);
    }
}

// ---- LOCAL (PON) agent/netdc: the on-screen message (src/common/net_overlay.cpp draws it) -----------------------------------
struct Overlay { std::mutex m; std::string title, text; int kind = 0; uint64_t until = 0; };
Overlay& Ov() { static Overlay* o = new Overlay; return *o; }
// kind 0 good news (green), 1 waiting (amber), 2 the session ended (red); secs 0 = stays until replaced or cleared
void Say(int kind, const std::string& title, const std::string& text, uint32_t secs) {
    bool changed;
    {
        std::lock_guard lk(Ov().m);
        changed = Ov().title != title || Ov().until == 1;
        Ov().title = title; Ov().text = text; Ov().kind = kind;
        Ov().until = secs ? NowUs() + uint64_t(secs) * 1000000 : 0;
    }
    if (changed) {
        LOGR("net: on screen: %s%s%s", title.c_str(), text.empty() ? "" : " / ", text.c_str());
        static const bool shot = std::getenv("PON_NET_SHOT_OVERLAY") != nullptr;  // tests: a renderer capture of each new message
        if (shot) gpu::g_capture_next_present = true;
    }
}
void Unsay() { std::lock_guard lk(Ov().m); Ov().title.clear(); Ov().text.clear(); }

// ---- LOCAL (PON) agent/netdc: desync report ----------------------------------------------------------------------------------
struct Comp { uint64_t g = 0, ticks = 0, rc = 0; uint32_t fc = 0, mt = 0, mi = 0, pl = 0, p2 = 0; int level = -1, section = -1; };
std::map<uint32_t, Comp> g_my_comps;  // frame -> the parts of G at that check
struct HistRow { uint32_t f = UINT32_MAX; In a, b; };
HistRow g_hist[900];                  // the frames' agreed inputs (port 1, port 2), last 30 s
std::string g_report;                 // the report's path, once written
FILE* g_netlog = nullptr;             // <hash file>.net: the link figures every 10 s (tests)
std::string WriteReport(uint32_t frame, uint64_t mine, uint64_t theirs);

// ends the online session: the other game is told (if it can hear), each plays on alone
void EndSession(int kind, const std::string& title, const std::string& text) {
    if (!g_peer_gone) {
        uint8_t b[6] = {kTypeBye, kProto};
        std::memcpy(b + 2, &kMagic, 4);
        for (int i = 0; i < 3; i++) RawSend(b, 6);
    }
    g_peer_gone = true;
    Say(kind, title, text, 10);
}

bool OpenSocket() {
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w)) return false;
    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_sock == INVALID_SOCKET) return false;
    u_long nb = 1;
    ioctlsocket(g_sock, FIONBIO, &nb);
    g_peer.sin_family = AF_INET;
    g_peer.sin_port = htons(Cfg().peer_port);
    if (inet_pton(AF_INET, Cfg().peer_ip.c_str(), &g_peer.sin_addr) != 1) {
        LOGE("net: bad peer address %s", Cfg().peer_ip.c_str());
        return false;
    }
    g_peer_known = g_peer.sin_addr.s_addr != 0;  // LOCAL (PON): a host from the launcher does not know the joiner yet: learned from its first packet
    sockaddr_in me{};
    me.sin_family = AF_INET;
    me.sin_port = htons(Cfg().port);
    // a loopback peer (tests) binds loopback only: nothing leaves the PC and no firewall prompt
    const bool loop = g_peer_known && (ntohl(g_peer.sin_addr.s_addr) >> 24) == 127;
    me.sin_addr.s_addr = loop ? htonl(INADDR_LOOPBACK) : htonl(INADDR_ANY);
    if (bind(g_sock, reinterpret_cast<sockaddr*>(&me), sizeof me)) {
        LOGE("net: cannot bind UDP port %u (%d)", unsigned(Cfg().port), WSAGetLastError());
        return false;
    }
    LOGR("net: %s, UDP %s:%u -> %s:%u, input delay %u frames%s", Cfg().role == 1 ? "host (player 1)" : "join (player 2)",
         loop ? "127.0.0.1" : "0.0.0.0", unsigned(Cfg().port), Cfg().peer_ip.c_str(), unsigned(Cfg().peer_port), Cfg().delay,
         Cfg().p2 ? ", player 2 on port 2" : ", both players on Neo");
    return true;
}

// LOCAL (PON) agent/netdc: the exe AND the game code DLL's code sections (app/build_id.h, shared with the launcher's room
// handshake): two games are the same build only if both match. PON_NET_BUILDID overrides (tests)
uint32_t BuildId() { return app::coop::GameBuildId(); }

// [type u8][proto u8][magic u32][ack u32 = first frame of theirs we lack][first u32][count u8][check frame u32][check hash u64][entries][build id u32][tail]
void SendInputs() {
    if (g_sock == INVALID_SOCKET || !g_peer_known || g_peer_gone) return;  // LOCAL (PON) agent/netdc: nothing after the session ended
    uint8_t buf[40 + kMaxResend * kInBytes + kTailBytes];
    uint32_t first = std::max(g_acked, g_local_next > kMaxResend ? g_local_next - kMaxResend : 0u);
    if (!g_local.empty()) first = std::max(first, g_local.begin()->first);
    const uint32_t count = g_local_next > first ? std::min<uint32_t>(g_local_next - first, kMaxResend) : 0;
    buf[0] = kTypeInput;
    buf[1] = kProto;
    std::memcpy(buf + 2, &kMagic, 4);
    std::memcpy(buf + 6, &g_remote_next, 4);
    std::memcpy(buf + 10, &first, 4);
    buf[14] = uint8_t(count);
    uint32_t cf = 0;
    uint64_t ch = 0;
    if (!g_my_checks.empty()) { cf = g_my_checks.rbegin()->first; ch = g_my_checks.rbegin()->second; }
    std::memcpy(buf + 15, &cf, 4);
    std::memcpy(buf + 19, &ch, 8);
    size_t n = 27;
    for (uint32_t i = 0; i < count; i++, n += kInBytes) Put(buf + n, g_local[first + i]);
    const uint32_t bid = BuildId();  // the same exe on both PCs is needed for the same game: a different build is refused
    std::memcpy(buf + n, &bid, 4);
    n += 4;
    PutTail(buf + n, MakeTail());  // LOCAL (PON) agent/netdc
    n += kTailBytes;
    const auto mit = g_my_mem.find(cf);  // LOCAL (PON) agent/online: after the tail: the wider hash of the same check frame
    if (mit != g_my_mem.end()) { std::memcpy(buf + n, &mit->second, 4); n += 4; }
    RawSend(buf, n);
    g_sent++;
    g_last_tx_us = NowUs();
}

void Desynced(uint32_t frame, uint64_t mine, uint64_t theirs, const char* what) {
    g_desyncs++;
    if (g_first_desync == UINT32_MAX) g_first_desync = frame;
    if (g_desyncs <= 20) LOGR("net: DESYNC at frame %u%s (mine %016llX, theirs %016llX)", frame, what, (unsigned long long)mine, (unsigned long long)theirs);
    if (g_desyncs == 1) {  // LOCAL (PON) agent/netdc: a report file and a clear message
        const std::string rep = WriteReport(frame, mine, theirs);
        const std::string where = rep.empty() ? std::string("(no report file)") : "Report saved: " + rep;
        if (!Cfg().keep_going && !g_peer_gone) {  // the two games disagree: end the session cleanly (each plays on alone)
            EndSession(2, "Out of sync - online session ended",
                       "The two games no longer agree (frame " + std::to_string(frame) + "). Playing on alone. " + where);
            LOGR("net: the two games no longer agree (frame %u): online session ended, playing on alone", frame);
        } else if (Cfg().keep_going) {
            Say(2, "Out of sync (test: session kept going)", "Frame " + std::to_string(frame) + ". " + where, 10);
        }
    }
}
void CompareCheck(uint32_t frame, uint64_t theirs) {
    static uint32_t last_compared = 0;
    if (!frame || frame <= last_compared) return;
    const auto it = g_my_checks.find(frame);
    if (it == g_my_checks.end()) return;
    last_compared = frame;
    if (it->second == theirs) g_checks_ok++;
    else Desynced(frame, it->second, theirs, "");
}
void CompareMem(uint32_t frame, uint32_t theirs) {  // LOCAL (PON) agent/online
    static uint32_t last_compared = 0;
    static int bad = 0;
    if (!frame || frame <= last_compared) return;
    const auto it = g_my_mem.find(frame);
    if (it == g_my_mem.end()) return;
    last_compared = frame;
    if (it->second == theirs) { bad = 0; return; }
    LOGR("net: characters / loaded level differ at frame %u (%d in a row; mine %08X, theirs %08X)", frame, bad + 1, it->second, theirs);
    if (++bad >= kMemBad) Desynced(frame, it->second, theirs, " (characters or loaded level)");
}

void Receive() {
    if (g_sock == INVALID_SOCKET) return;
    std::deque<Pkt> got;
    {
        std::lock_guard lk(Rx().m);
        got.swap(Rx().q);
    }
    for (const Pkt& pk : got) {
        const uint8_t* buf = pk.d.data();
        const int n = int(pk.d.size());
        if (g_peer_known) {  // LOCAL (PON) agent/netdc: only the other game's address counts (run ld5: a stray game's packet
            const sockaddr_in pe = Peer();  // on our port ended the session as "a different build")
            if (pk.from.sin_addr.s_addr != pe.sin_addr.s_addr || pk.from.sin_port != pe.sin_port) {
                static int noted = 0;
                if (noted++ < 5) LOGR("net: ignored a packet from another address (port %u)", unsigned(ntohs(pk.from.sin_port)));
                continue;
            }
        }
        if (!g_peer_known) {
            { std::lock_guard lk(g_peer_m); g_peer = pk.from; }
            g_peer_known = true;
            LOGR("net: the other game found us (player 2 joined)");
        }
        if (!g_connected) { g_connected = true; LOGR("net: connected to the other game (frame %u)", g_frame); }
        if (buf[0] == kTypeBye) {
            if (!g_peer_gone) {
                LOGR("net: the other player left (frame %u): playing on alone", g_frame);
                g_peer_gone = true;
                Say(1, "The other player left", "Playing on alone.", 8);
            }
            continue;
        }
        if (buf[0] == kTypeAlive) {
            if (n >= 10) { uint32_t pf; std::memcpy(&pf, buf + 6, 4); std::lock_guard lk(L().m); L().peer_frame = pf; }
            if (n >= 10 + int(kTailBytes) + 1) g_peer_waiting_us = buf[10 + kTailBytes] ? NowUs() : 0;
            continue;
        }
        if (buf[0] != kTypeInput || n < 27) continue;
        g_recv++;
        uint32_t ack, first, cf;
        uint64_t ch;
        std::memcpy(&ack, buf + 6, 4);
        std::memcpy(&first, buf + 10, 4);
        const uint32_t count = buf[14];
        std::memcpy(&cf, buf + 15, 4);
        std::memcpy(&ch, buf + 19, 8);
        if (size_t(n) < 27 + count * kInBytes) continue;
        if (size_t(n) >= 27 + count * kInBytes + 4) {
            uint32_t theirs_id;
            std::memcpy(&theirs_id, buf + 27 + count * kInBytes, 4);
            if (theirs_id != BuildId()) {
                if (!g_mismatch) {
                    g_mismatch = true;
                    for (int k = 0; k < 3; k++) SendInputs();  // LOCAL (PON) agent/netdc: our id once more, so the other game refuses too (run bid: it waited forever)
                    g_peer_gone = true;
                    LOGR("net: the other game is a different build (%08X, ours %08X): online session refused, playing on alone", theirs_id, BuildId());
                    Say(2, "Online co-op: different versions", "Both players need the same download. Playing on alone.", 12);
                    if (!std::getenv("PON_NET_NOBOX")) std::thread([] {
                        app::TestSafeMessageBoxW(nullptr, L"The other player's game is a different version of Path of Neo Remastered.\n\nBoth players need the same download. The online session was not started; this game carries on alone.",
                                    L"Online co-op: different versions", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
                    }).detach();
                }
                continue;
            }
        }
        g_acked = std::max(g_acked, ack);
        for (uint32_t i = 0; i < count; i++) {
            const uint32_t f = first + i;
            if (f >= g_remote_next && !g_remote.count(f)) g_remote[f] = Get(buf + 27 + i * kInBytes);
        }
        while (g_remote.count(g_remote_next)) g_remote_next++;
        CompareCheck(cf, ch);
        const size_t mem_at = 27 + count * kInBytes + 4 + kTailBytes;  // LOCAL (PON) agent/online
        if (size_t(n) >= mem_at + 4) {
            uint32_t mh;
            std::memcpy(&mh, buf + mem_at, 4);
            CompareMem(cf, mh);
        }
    }
    while (!g_local.empty() && g_local.begin()->first + 64 < g_acked) g_local.erase(g_local.begin());
    while (!g_remote.empty() && g_remote.begin()->first + 64 < g_frame) g_remote.erase(g_remote.begin());
    while (g_my_checks.size() > 64) g_my_checks.erase(g_my_checks.begin());
    while (g_my_comps.size() > 64) g_my_comps.erase(g_my_comps.begin());
    while (g_my_mem.size() > 64) g_my_mem.erase(g_my_mem.begin());
}

// this PC's input for frame f (stamped D frames ahead)
// LOCAL (PON) agent/netdc: while a menu that stops the game is open here (F10, F1 launcher over the game, launcher previews),
// the frame's input is neutral + the menu flag: both games hold the same frames, and the presses that drive the menu never
// reach either game (netroom run f1b: F1 paused only one PC -> desync at frame 30)
In LocalSample(uint32_t f) {
    In in;
    if (g_live_menu) { in.flags = uint8_t(kFlagMenu | PonFilmFlag()); return in; }
    if (!ScriptAt(f, in)) in = FromPad(g_live);
    in.flags |= PonFilmFlag();  // LOCAL (PON)
    return in;
}
bool LocalPauseOpen() {
    static const char* test = std::getenv("PON_NET_TEST_PAUSE");  // tests: "from:to" game frames with the pause open here
    if (test && *test) {
        unsigned a = 0, b = 0;
        if (std::sscanf(test, "%u:%u", &a, &b) == 2 && g_frame >= a && g_frame < b) return true;
    }
    return features::MenuOpen() || app::LauncherOverGame() || app::PreviewFreeze();
}

// LOCAL (PON) agent/netdc: the other player's input for frame f. 1 = here; 0 = not here within budget_us (the caller holds
// this frame: the game is drawn without a logic tick and the frame is tried again next time, so the picture never freezes);
// -1 = the other game is gone (neutral input). Budget 0 = wait until it comes or the other game is gone (before the first
// packet, and frames that cannot be held).
uint32_t g_wait_frame = UINT32_MAX;
uint64_t g_wait_start = 0, g_wait_note = 0, g_holds = 0, g_win_waits = 0;
bool g_wait_shown = false, g_busy_shown = false;
bool g_peer_paused = false;  // the other player's menu holds both games (its message is up)
constexpr uint32_t kNoHoldBefore = 300;  // game frames: start-up and player 2's arrival (frame 183) are never held
// LOCAL (PON) agent/objsmooth: PON_DET_REDRAW=K (deterministic mode without a session, tests only): K frames per tick, K-1 of them drawn
// without logic as above 30 fps, with the alphas 1/K .. 1, so the state hash can be compared with the interpolation on and off
uint32_t g_redraw_k = 0, g_redraw_i = 0;
bool g_redraw = false;
bool g_stall = false;  // this PC holds the current game frame (see FrameStart)
std::atomic<uint64_t> g_stall_rand{0}, g_stall_mt{0};  // game-thread draws during held frames (answered by their own generator)
int RemoteFor(uint32_t f, uint64_t budget_us, In& out) {
    const uint64_t t0 = NowUs();
    if (g_wait_frame != f) { g_wait_frame = f; g_wait_start = t0; g_wait_note = t0; }
    for (;;) {
        Receive();
        if (g_peer_gone) { g_waiting = false; out = In{}; return -1; }  // LOCAL (PON) agent/netdc: ended stays ended (c15b: late packets said "back")
        if (auto it = g_remote.find(f); it != g_remote.end()) {
            out = it->second;
            g_waiting = false;
            const uint64_t waited = NowUs() - g_wait_start;
            if (waited > 1000) { g_waits++; g_wait_us += waited; }
            if (waited > 4000) g_win_waits++;
            if (g_wait_shown) {
                g_wait_shown = false;
                LOGR("net: the other game is back (frame %u, waited %.1f s): carrying on together", f, waited / 1e6);
                Say(0, "Connection back", "Carrying on together.", 3);
            } else if (g_busy_shown) {
                Unsay();  // their game was only busy: the message just goes
            }
            g_busy_shown = false;
            return 1;
        }
        if (g_peer_gone) { out = In{}; return -1; }
        const uint64_t now = NowUs();
        if (g_connected) {
            const uint64_t silent = now - g_last_rx_us.load(), waiting = now - g_wait_start;
            if (silent > uint64_t(Cfg().wait_gone_ms) * 1000) {
                LOGR("net: nothing from the other game for %u ms (frame %u): connection lost, playing on alone", Cfg().wait_gone_ms, f);
                EndSession(2, "Connection lost", "The other player did not come back. Playing on alone.");
                out = In{};
                return -1;
            }
            if (waiting > uint64_t(Cfg().busy_ms) * 1000) {
                LOGR("net: the other game has not moved on for %u ms (frame %u): online session ended, playing on alone", Cfg().busy_ms, f);
                EndSession(2, "Online session ended", "The other player's game stopped answering. Playing on alone.");
                out = In{};
                return -1;
            }
            if (waiting > 1000000 && !g_live_menu && !g_peer_paused) {  // a second without their input: tell the player (not over a pause)
                if (silent > 1000000) {
                    g_wait_shown = true;
                    const int left = int((uint64_t(Cfg().wait_gone_ms) * 1000 - silent) / 1000000) + 1;
                    Say(1, "Connection lost - waiting for the other player...",
                        "Carrying on together if they are back within " + std::to_string(left) + " s", 0);
                } else if (!g_wait_shown) {
                    g_busy_shown = true;
                    Say(1, "Waiting for the other player's game...", "Still connected (their game is loading or busy)", 0);
                }
            }
        }
        if (now - g_last_tx_us > 5000) SendInputs();
        if (now - g_wait_note > 2000000) {
            g_wait_note = now;
            LOGR("net: waiting for the other player (frame %u, %.1f s)%s", f, (now - g_wait_start) / 1e6, g_connected ? "" : " - not connected yet");
        }
        // hold only in a real outage: the other game silent 0.5 s+ (keep-alives come 4 a second) and past the start-up frames.
        // Runs s150 / c15 / l5 (2026-12-23): a held frame near the start or player 2's arrival made Neo's spawn snap one frame
        // early on that PC and G split later (rc, p2 at 173); mid-game holds (c5: 59 held frames in a 5 s outage) stayed
        // identical. A short wait, or a peer that is alive but loading, is waited out as before (no hold).
        // (or both games are stuck waiting for each other: a one-way outage, where one of them still hears keep-alives)
        g_waiting = now - g_wait_start > 300000;
        const uint64_t pw = g_peer_waiting_us.load();
        const bool outage = now - g_last_rx_us.load() > 500000 || (g_waiting && pw && now - pw < 600000);
        if (budget_us && now - t0 >= budget_us && f >= kNoHoldBefore && outage) return 0;
        WaitForSingleObject(Rx().ev, 2);
    }
}

// One line per game frame (the state the previous frame left), cotest's v1 layout: t= first, then key=value tokens that a
// compare matches by name. G = the gameplay set (each part also printed: tk fc mt mi rc rm pl lvl), D = .data/.bss pages.
uint32_t H32(uint64_t h) { return uint32_t(h ^ (h >> 32)); }
uint32_t WiderHash() {  // LOCAL (PON) agent/online
    Hasher w;
    const uint32_t gs = kernel::R32(0x2EEC54);
    uint32_t n = 0;
    if (GuestPtr(gs)) {
        for (uint32_t a = kernel::R32(gs + 0x14C); GuestPtr(a) && n < 512; a = kernel::R32(a + 0x80), n++) {
            w.Add(kernel::R32(a + 0x14C));
            w.Bytes(kernel::HostPtr(a + 0x70), 12);
            w.Add(kernel::R32(a + 0x3C0));
        }
    }
    w.Add(n);
    constexpr uint32_t kStreamHeap = 0x2F2DC8 + 0x48;  // heap 1: size, bytes used, allocations
    w.Add(kernel::R32(kStreamHeap + 0x1C));
    w.Add(kernel::R32(kStreamHeap + 0x20));
    w.Add(kernel::R32(kStreamHeap + 0x28));
    return H32(w.h);
}
void WriteHash(uint32_t frame) {
    const bool want_check = g_sock != INVALID_SOCKET && frame % 30 == 0;
    if (!g_hash && !g_fine && !want_check) return;
    const uint64_t ticks = app::g_game_ticks.load();
    const uint32_t fc = kernel::R32(0x2EEC8C);  // the title's frame counter
    Hasher mt;
    mt.Bytes(kernel::HostPtr(0x30ACF8), 0x9C0);  // Mersenne twister state
    const uint32_t mi = kernel::R32(0x2D5958);
    const uint64_t rc = g_rand_calls.load(), rm = g_rand_mix.load();
    const uint32_t gs = kernel::R32(0x2EEC54);
    const uint32_t pl = GuestPtr(gs) ? kernel::R32(gs + 0x144) : 0;
    int level = -1, section = -1;
    if (GuestPtr(gs)) { level = int(kernel::R32(gs + 0x120)); section = int(kernel::R32(gs + 0x124)); }
    Hasher ph;
    float x = 0, y = 0, z = 0, health = 0;
    if (GuestPtr(pl)) {
        ph.Bytes(kernel::HostPtr(pl + 0x40), 0x40);
        ph.Add(kernel::R32(pl + 0x3C0));
        x = RF(pl + 0x70); y = RF(pl + 0x74); z = RF(pl + 0x78); health = RF(pl + 0x3C0);
    }
    uint32_t p2 = coop::PlayerEntity(1);  // LOCAL (PON): player 2 (agent/p2): its state joins the hash once chosen
    Hasher p2h;
    if (GuestPtr(p2)) {
        p2h.Bytes(kernel::HostPtr(p2 + 0x40), 0x40);
        p2h.Add(kernel::R32(p2 + 0x3C0));
        p2h.Add(kernel::R32(p2 + 0x88));
        p2h.Add(kernel::R32(p2 + 0xA0));
        p2h.Add(kernel::R32(p2 + 0x14C));
    }
    {  // LOCAL (PON) agent/netdiff: PON_NET_P2DUMP=a-b: player 2's hashed fields per frame in the log (which one diverges)
        static uint32_t d0 = 1, d1 = 0;
        static const bool parsed = [] { if (const char* e = std::getenv("PON_NET_P2DUMP")) std::sscanf(e, "%u-%u", &d0, &d1); return true; }();
        (void)parsed;
        if (GuestPtr(p2) && frame >= d0 && frame <= d1) {
            char s[400];
            int n = 0;
            for (uint32_t o = 0x40; o < 0x80; o += 4) n += std::snprintf(s + n, sizeof s - n, "%08X ", kernel::R32(p2 + o));
            LOGR("p2dump t=%u m %s| hp %08X f88 %08X fA0 %08X id %08X | f94 %08X f164 %08X | in1 %04X %02X %02X", frame, s, kernel::R32(p2 + 0x3C0),
                 kernel::R32(p2 + 0x88), kernel::R32(p2 + 0xA0), kernel::R32(p2 + 0x14C), kernel::R32(p2 + 0x94),
                 GuestPtr(kernel::R32(p2 + 0x164)) ? kernel::R32(kernel::R32(p2 + 0x164)) : 0, g_cur[1].buttons, g_cur[1].analog[0], g_cur[1].analog[7]);
        }
    }
    Hasher g;
    if (GuestPtr(p2)) g.Add(p2h.h);
    g.Add(ticks); g.Add(fc); g.Add(mt.h); g.Add(mi); g.Add(rc); g.Add(rm); g.Add(ph.h);
    g.Add(uint32_t(level)); g.Add(uint32_t(section));
    if (want_check) {
        g_my_checks[frame] = g.h;
        static const bool memcheck = [] { const char* v = std::getenv("PON_NET_MEMCHECK"); return !(v && *v == '0'); }();
        if (memcheck) g_my_mem[frame] = WiderHash();
        g_my_comps[frame] = Comp{g.h, ticks, rc, fc, H32(mt.h), mi, H32(ph.h), GuestPtr(p2) ? H32(p2h.h) : 0u, level, section};  // LOCAL (PON) agent/netdc
    }
    if (!g_hash && !g_fine) return;
    Hasher d;
    static uint32_t pages[kPages];
    for (uint32_t i = 0; i < kPages; i++) {
        Hasher pg;
        pg.Bytes(kernel::HostPtr(kDataStart + i * 0x1000), 0x1000);
        pages[i] = H32(pg.h);
        d.Add(pages[i]);
    }
    // LOCAL (PON) agent/online: LOG ONLY (not in G): every character (id, place, health) and the streaming heaps' use. G holds
    // Neo and player 2 alone, so an enemy or a loaded level part that differs showed only later, through the random numbers.
    Hasher ac, sh;
    uint32_t actors = 0;
    if (GuestPtr(gs)) {
        for (uint32_t a = kernel::R32(gs + 0x14C); GuestPtr(a) && actors < 512; a = kernel::R32(a + 0x80), actors++) {
            ac.Add(kernel::R32(a + 0x14C));
            ac.Bytes(kernel::HostPtr(a + 0x70), 12);
            ac.Add(kernel::R32(a + 0x3C0));
        }
    }
    for (uint32_t h = 0x2F2DC8; h < 0x2F2DC8 + 3 * 0x48; h += 0x48) { sh.Add(kernel::R32(h + 0x20)); sh.Add(kernel::R32(h + 0x28)); }
    if (g_hash) {
        std::fprintf(g_hash, "t=%u tk=%llu G=%016llX D=%016llX fc=%u mt=%08X mi=%u rc=%llu rm=%08X ro=%llu pl=%08X p2=%08X lvl=%d:%d x=%.3f y=%.3f z=%.3f hp=%.2f p0=%04X%02X%02X p1=%04X%02X%02X ac=%08X n=%u sh=%08X x2=%.1f y2=%.1f z2=%.1f hp2=%.0f\n",
                     frame, (unsigned long long)ticks, (unsigned long long)g.h, (unsigned long long)d.h, fc, H32(mt.h), mi,
                     (unsigned long long)rc, H32(rm), (unsigned long long)g_rand_other.load(), H32(ph.h), GuestPtr(p2) ? H32(p2h.h) : 0u, level, section, x, y, z, health,
                     g_cur[0].buttons, g_cur[0].analog[0], g_cur[0].analog[7], g_cur[1].buttons, g_cur[1].analog[0], g_cur[1].analog[7],
                     H32(ac.h), actors, H32(sh.h),
                     GuestPtr(p2) ? RF(p2 + 0x70) : 0.f, GuestPtr(p2) ? RF(p2 + 0x74) : 0.f, GuestPtr(p2) ? RF(p2 + 0x78) : 0.f, GuestPtr(p2) ? RF(p2 + 0x3C0) : 0.f);
        if (frame % 30 == 0) std::fflush(g_hash);
    }
    if (!Cfg().hash_file.empty() && std::find(Cfg().dump_at.begin(), Cfg().dump_at.end(), frame) != Cfg().dump_at.end()) {
        const std::string path = Cfg().hash_file + "." + std::to_string(frame) + ".bin";
        if (FILE* f = std::fopen(path.c_str(), "wb")) {
            std::fwrite(kernel::HostPtr(kDataStart), 1, kDataEnd - kDataStart, f);
            std::fclose(f);
            LOGR("net: dumped .data/.bss at frame %u to %s", frame, path.c_str());
        }
    }
    if (g_fine) {
        std::fwrite(&frame, 4, 1, g_fine);
        std::fwrite(pages, 4, kPages, g_fine);
        if (frame % 30 == 0) std::fflush(g_fine);
    }
}

void Start() {
    static bool done = false;
    if (done) return;
    done = true;
    g_game_thread = GetCurrentThreadId();
    app::g_net_game_tid.store(g_game_thread);
    std::atexit([] { pon_net::Shutdown(); });
    const Config& c = Cfg();
    if (!c.hash_file.empty()) {
        g_hash = std::fopen(c.hash_file.c_str(), "w");
        if (g_hash) { setvbuf(g_hash, nullptr, _IOFBF, 1 << 20); std::fprintf(g_hash, "# pon_net_hash v2 (cotest-hash v1 layout) instance %d\n", app::Instance()); }
        LOGR("net: state hash log %s %s", c.hash_file.c_str(), g_hash ? "open" : "FAILED");
    }
    if (!c.fine_file.empty()) {
        g_fine = std::fopen(c.fine_file.c_str(), "wb");
        if (g_fine) { const uint32_t hdr[3] = {0x454E4946u, kDataStart, kPages}; std::fwrite(hdr, 4, 3, g_fine); }
    }
    if (c.det) LOGR("net: deterministic mode (30 fps, one tick a frame, fixed seeds, frame-based input)%s", c.pad_script.empty() ? "" : ", frame pad script");
    if (c.role && !OpenSocket()) {
        LOGE("net: no network session (socket failed): playing alone");
        if (g_sock != INVALID_SOCKET) closesocket(g_sock);
        g_sock = INVALID_SOCKET;
    }
    if (g_sock != INVALID_SOCKET) {  // LOCAL (PON) agent/netdc: receive + keep-alive threads, the simulator when asked
        g_delay = c.delay;
        if (!c.hash_file.empty()) g_netlog = std::fopen((c.hash_file + ".net").c_str(), "w");
        LOGR("net: input delay %s (%u frames now, floor %u), a frame waits up to %u ms then the game is held, connection lost after %u ms of silence",
             c.delay_fixed ? "fixed" : "automatic", c.delay, c.delay_min, c.hold_ms, c.wait_gone_ms);
        LOGR("net: build id %08X (exe + game code DLL)", BuildId());
        std::thread(RxThread).detach();
        std::thread(AliveThread).detach();
        if (SimCfg().on) {
            std::thread(SimThread).detach();
            LOGR("net: NETWORK SIMULATOR (test): outgoing +%.0f ms +-%.0f ms, %.1f%% lost%s", SimCfg().lat, SimCfg().jit, SimCfg().loss,
                 SimCfg().cut_ms ? (", outage of " + std::to_string(SimCfg().cut_ms) + " ms at frame " + std::to_string(SimCfg().cut_frame)).c_str() : "");
        }
    }
    if (c.role == 1 && g_sock != INVALID_SOCKET && !g_peer_known) {  // host from the launcher: show the room code
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(9);
        inet_pton(AF_INET, "192.0.2.1", &to.sin_addr);  // a UDP connect sends nothing: it only picks this PC's outgoing address
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in me{};
        int ml = sizeof me;
        if (s != INVALID_SOCKET && connect(s, reinterpret_cast<sockaddr*>(&to), sizeof to) == 0 &&
            getsockname(s, reinterpret_cast<sockaddr*>(&me), &ml) == 0) {
            const std::string code = app::coop::RoomCodeEncode(ntohl(me.sin_addr.s_addr));
            char ip[32];
            inet_ntop(AF_INET, &me.sin_addr, ip, sizeof ip);
            LOGR("net: HOSTING. Room code %s (this PC's address on its network, UDP %u). Same network: give the code to player 2. "
                 "Over the internet: forward UDP %u to this PC and give player 2 your public address instead.", code.c_str(), unsigned(app::coop::kDirectPort), unsigned(app::coop::kDirectPort));
            (void)ip;
            static std::wstring title;
            title = L"The Matrix: Path of Neo - HOSTING, room code " + std::wstring(code.begin(), code.end()) + L" (waiting for player 2)";
            EnumWindows([](HWND h, LPARAM) -> BOOL {
                DWORD pid = 0;
                GetWindowThreadProcessId(h, &pid);
                if (pid == GetCurrentProcessId() && GetWindow(h, GW_OWNER) == nullptr) SetWindowTextW(h, title.c_str());
                return TRUE;
            }, 0);
        }
        if (s != INVALID_SOCKET) closesocket(s);
    }
}

// ---- LOCAL (PON) agent/netdc: once a second (game thread): automatic input delay, ping ---------------------------------
// Delay: enough frames to cover half the round trip plus twice its jitter, never below the floor, +1 frame while the other
// game loses 0.5 %+ of our packets (+2 from 8 %): a lost packet's input comes again in the next one, a frame later. Waits
// from one game simply being slower are NOT a delay matter (more delay only lets the faster one run further ahead), so
// they do not change it (2026-12-23 run s0: a waits-driven rise ran away to 8 frames). Each game sets its own delay: its
// stream still has one input per frame (a rise stamps one frame more ahead now, a fall stamps none this frame), so both
// games stay in step.
uint64_t g_sec_at = 0, g_conn_at = 0;
uint32_t g_conn_frame = 0, g_delay_lo = UINT32_MAX, g_delay_hi = 0, g_low_since = 0;
void PerSecond() {
    const uint64_t now = NowUs();
    if (!g_sec_at) g_sec_at = now;
    if (now - g_sec_at < 1000000) return;
    g_sec_at = now;
    double rtt, jit;
    uint8_t peer_loss;
    {
        std::lock_guard lk(L().m);
        rtt = L().rtt; jit = L().jit; peer_loss = L().peer_loss;
    }
    if (rtt >= 0) app::coop::SetPing(int(rtt + 0.5));
    if (Cfg().delay_fixed || rtt < 0 || !g_connected || g_peer_gone) return;
    const uint32_t lossx = peer_loss >= 80 ? 2u : peer_loss >= 5 ? 1u : 0u;
    const uint32_t want = std::clamp(uint32_t(std::ceil((rtt * 0.5 + 2.0 * jit + 3.0) / (1000.0 / 30.0))) + lossx, Cfg().delay_min, 15u);
    // up at once; down after 3 s of wanting less, to the most it wanted in those 3 s (a jitter spike does not make it
    // flicker). Was one frame per 5 s: soak5 (2026-12-23) took ~100 s to come back from 11 to 3 frames (367 ms of input lag)
    // after a busy-PC start. A fall of several frames is safe: our stream simply stamps nothing until f + delay passes the
    // last stamped frame, so both games stay in step. // LOCAL (PON) agent/netdc
    static uint32_t low_max = 0;
    uint32_t d = g_delay;
    if (want > d) { d = want; g_low_since = 0; low_max = 0; }
    else if (want < d) { low_max = std::max(low_max, want); if (++g_low_since >= 3) { d = low_max; g_low_since = 0; low_max = 0; } }
    else { g_low_since = 0; low_max = 0; }
    if (d != g_delay) {
        LOGR("net: input delay %u -> %u frames (round trip %.1f ms, jitter %.1f ms, the other lost %.1f%% of ours)", g_delay.load(), d, rtt, jit, peer_loss / 10.0);
        g_delay = d;
    }
}
// every 300 frames (10 s) and at the end: frames a second, waits, holds, the link
void Stats(uint32_t f, bool final) {
    static uint64_t t_last = 0;
    static uint32_t f_last = 0;
    static uint64_t holds_last = 0, waits_last = 0, wait_us_last = 0;
    const uint64_t now = NowUs();
    if (!t_last && !final) { t_last = now; f_last = f; return; }
    double rtt, jit, loss, rtt_avg;
    uint64_t lost, got;
    uint8_t pd;
    uint32_t pf;
    {
        std::lock_guard lk(L().m);
        rtt = L().rtt; jit = L().jit; loss = L().loss_in; lost = L().lost_total; got = L().got_total; pd = L().peer_delay; pf = L().peer_frame;
        rtt_avg = L().rtt_n ? L().rtt_sum / double(L().rtt_n) : -1;
    }
    const app::LiveStats ls = app::ReadLiveStats();
    char line[512];
    if (!final) {
        const double secs = (now - t_last) / 1e6;
        std::snprintf(line, sizeof line,
                      "net: stats frame %u: %.1f frames/s (shown %.0f fps), waits %llu (%.0f ms), holds %llu, rtt %.1f ms jitter %.1f, lost in %.1f%%, delay %u (%.0f ms) theirs %u, their frame %u",
                      f, (f - f_last) / std::max(secs, 1e-3), ls.fps, (unsigned long long)(g_waits - waits_last), (g_wait_us - wait_us_last) / 1000.0,
                      (unsigned long long)(g_holds - holds_last), rtt, jit, loss, g_delay.load(), g_delay.load() * 1000.0 / 30.0, unsigned(pd), pf);
    } else {
        const double secs = g_conn_at ? (now - g_conn_at) / 1e6 : 0;
        const uint64_t sd = SimCfg().on ? Q().dropped : 0, sc = SimCfg().on ? Q().cut : 0;
        std::snprintf(line, sizeof line,
                      "net: SESSION frames %u in %.1f s = %.2f frames/s, waits %llu (%.0f ms), holds %llu, rtt avg %.1f ms (last %.1f, jitter %.1f), their packets lost %.2f%% (%llu of %llu), delay %u..%u frames, sim dropped %llu cut %llu, checks ok %llu desyncs %llu, held-frame draws rand %llu mt %llu",
                      f - g_conn_frame, secs, secs > 0 ? (f - g_conn_frame) / secs : 0.0, (unsigned long long)g_waits, g_wait_us / 1000.0,
                      (unsigned long long)g_holds, rtt_avg, rtt, jit, got + lost ? 100.0 * double(lost) / double(got + lost) : 0.0,
                      (unsigned long long)lost, (unsigned long long)(got + lost), g_delay_lo == UINT32_MAX ? g_delay.load() : g_delay_lo,
                      std::max(g_delay_hi, g_delay.load()), (unsigned long long)sd, (unsigned long long)sc, (unsigned long long)g_checks_ok,
                      (unsigned long long)g_desyncs, (unsigned long long)g_stall_rand.load(), (unsigned long long)g_stall_mt.load());
    }
    LOGR("%s", line);
    if (g_netlog) { std::fprintf(g_netlog, "%s\n", line); std::fflush(g_netlog); }
    t_last = now; f_last = f; holds_last = g_holds; waits_last = g_waits; wait_us_last = g_wait_us;
}

// the desync report: both hashes, the frame, this game's parts of the hash at the last checks, the link, the last 300 frames'
// agreed inputs. Beside the hash log when there is one (tests), else in the logs folder.
std::string WriteReport(uint32_t frame, uint64_t mine, uint64_t theirs) {
    namespace fs = std::filesystem;
    std::time_t tt = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &tt);
    char stamp[32];
    std::strftime(stamp, sizeof stamp, "%Y%m%d_%H%M%S", &tm);
    fs::path path;
    if (!Cfg().hash_file.empty()) path = Cfg().hash_file + ".desync.txt";
    else {
        fs::path dir = logx::Path().empty() ? app::ExeDir() / "logs" : fs::path(logx::Path()).parent_path();
        std::error_code ec;
        fs::create_directories(dir, ec);
        path = dir / ("netplay_desync_" + std::string(stamp) + "_frame" + std::to_string(frame) + ".txt");
    }
    FILE* f = _wfopen(path.wstring().c_str(), L"w");
    if (!f) { LOGE("net: cannot write the desync report %s", path.string().c_str()); return {}; }
    double rtt, jit, loss;
    {
        std::lock_guard lk(L().m);
        rtt = L().rtt; jit = L().jit; loss = L().loss_in;
    }
    std::fprintf(f, "Path of Neo Remastered - online co-op desync report (%s)\n", stamp);
    std::fprintf(f, "role %s, build %08X, instance %d, player 2 %s\n", Cfg().role == 1 ? "host" : "join", BuildId(), app::Instance(), Cfg().p2 ? "on port 2" : "merged on Neo");
    std::fprintf(f, "first differing check: frame %u\nthis game's hash  %016llX\nthe other's hash  %016llX\n", frame,
                 (unsigned long long)mine, (unsigned long long)theirs);
    std::fprintf(f, "game frame now %u, input delay %u, round trip %.1f ms, jitter %.1f ms, lost in %.1f%%, waits %llu, holds %llu, checks ok %llu\n",
                 g_frame, g_delay.load(), rtt, jit, loss, (unsigned long long)g_waits, (unsigned long long)g_holds, (unsigned long long)g_checks_ok);
    std::fprintf(f, "\nthis game's hash parts at its checks (frame G ticks fc mt mi rc Neo P2 level):\n");
    for (const auto& [fr, c] : g_my_comps)
        std::fprintf(f, "  %u%s G=%016llX tk=%llu fc=%u mt=%08X mi=%u rc=%llu pl=%08X p2=%08X lvl=%d:%d\n", fr, fr == frame ? " <-" : "",
                     (unsigned long long)c.g, (unsigned long long)c.ticks, c.fc, c.mt, c.mi, (unsigned long long)c.rc, c.pl, c.p2, c.level, c.section);
    std::fprintf(f, "\nagreed inputs, last 300 frames (frame: port1 buttons/A/RT/lx/ly | port2 ...):\n");
    for (uint32_t k = g_frame > 300 ? g_frame - 300 : 0; k < g_frame; k++) {
        const HistRow& h = g_hist[k % 900];
        if (h.f != k) continue;
        std::fprintf(f, "  %u: %04X %02X %02X %d %d | %04X %02X %02X %d %d%s\n", k, h.a.buttons, h.a.analog[0], h.a.analog[7], h.a.lx, h.a.ly,
                     h.b.buttons, h.b.analog[0], h.b.analog[7], h.b.lx, h.b.ly, (h.a.flags | h.b.flags) & kFlagMenu ? " menu" : "");
    }
    std::fprintf(f, "\nTo find the cause: run both games with --net-hash and compare the logs (scripts/net_hash_compare.py).\n");
    std::fclose(f);
    g_report = path.string();
    LOGR("net: desync report written: %s", g_report.c_str());
    return g_report;
}

// the launcher's Multiplayer page: online is built (direct connection); Quick Match is not
const bool g_marked = (app::coop::MarkReady(app::coop::kPartOnline), app::coop::SetStatusProvider([] {
                           if (g_mismatch) return std::string("Refused: the other game is a different version");
                           if (app::coop::Ping() >= 0) return "Direct connection \xC2\xB7 ping " + std::to_string(app::coop::Ping()) + " ms";
                           return std::string(g_connected ? "Connected to the other game" : "Direct connection \xC2\xB7 room code or address");
                       }), true);

}  // namespace

bool Active() { return Cfg().det; }
bool Session() { return g_sock != INVALID_SOCKET; }
// LOCAL (PON) agent/online: this run is an online session (read without Cfg(), as OnlinePlayer2 below)
bool Online() {
    static bool yes = false;
    if (!yes) {
        const std::string role = Opt("--net", "PON_NET");
        yes = role == "host" || role == "join";
    }
    return yes;
}
// LOCAL (PON) agent/online: an online session with the joining player on port 2 (ArmOnline sets PON_NET / PON_NET_P2). Read
// without Cfg(): that one freezes on its first call, and coop may ask before the session is armed. The same on both PCs.
bool OnlinePlayer2() {
    static bool yes = false;
    if (!yes) {
        const std::string role = Opt("--net", "PON_NET");
        yes = (role == "host" || role == "join") && !Opt("--net-p2", "PON_NET_P2").empty();
    }
    return yes;
}

// The title's frame starts (hooks.cpp, sub_00040D80, before the original): log the state the previous frame left, then
// settle this frame's inputs (waiting for the other player's if needed).
// LOCAL (PON) agent/netdc: can_hold = this frame may be held (the title asked for its tick count). When the other's input
// is not here within hold_ms the frame is held (drawn, no logic tick, like an open menu) and the same game frame is tried
// again at the next call: the picture and the on-screen message keep going while the connection is down.
void FrameStart(bool can_hold) {
    const Config& c = Cfg();
    if (!c.det && c.hash_file.empty()) return;
    Start();
    const uint32_t f = g_frame;
    const bool retry = g_stall;  // the last call held this frame: its hash, plant and shot are done
    g_stall = false;
    if (c.det) WF(0x2EECCC, 30.0f);  // the measured frame rate: never "running behind", so never catch-up ticks
    {   // LOCAL (PON) agent/objsmooth
        static const uint32_t k = [] { const char* v = std::getenv("PON_DET_REDRAW"); return v ? uint32_t(std::clamp(std::atoi(v), 1, 8)) : 1u; }();
        g_redraw_k = c.det && !c.role ? k : 1;
        g_redraw = false;
        if (g_redraw_k > 1 && can_hold && f > 0 && !retry && ++g_redraw_i < g_redraw_k) { g_redraw = true; return; }
        g_redraw_i = 0;
    }
    if (!retry) {
        WriteHash(f);
        pon_netdiff::FrameStart(f);  // LOCAL (PON): agent/netdiff: guest memory dump at PON_NET_DIFF_MEM frames
        if (c.plant_addr && f == c.plant_frame) {  // test of the tools: one byte changed on this PC only
            kernel::G<uint8_t>(c.plant_addr) = uint8_t(c.plant_value);
            LOGR("net: PLANTED fault at frame %u: byte %08X = %02X", f, c.plant_addr, c.plant_value & 0xFF);
        }
        if (c.shot_every && f && f % c.shot_every == 0) {
            gpu::g_capture_next_present = true;
            LOGR("net: shot frame %u (the draws of frame %u)", f, f + 1);
        }
        if (SimCfg().cut_ms && f == SimCfg().cut_frame && g_sock != INVALID_SOCKET) {
            g_cut_until = NowUs() + uint64_t(SimCfg().cut_ms) * 1000;
            LOGR("net: SIMULATED OUTAGE from frame %u: nothing sent for %u ms", f, SimCfg().cut_ms);
        }
    }
    if (!c.det) { g_frame++; app::g_net_frame.store(g_frame); return; }
    if (!retry) {  // LOCAL (PON) agent/online test: PON_NET_WARPS="frame:level:section,...": section changes on the same frame on both games
        static const char* w = std::getenv("PON_NET_WARPS");
        for (const char* s = w; s && *s; s = std::strchr(s, ',') ? std::strchr(s, ',') + 1 : nullptr) {
            unsigned at = 0;
            int lv = 0, sc = 0;
            if (std::sscanf(s, "%u:%d:%d", &at, &lv, &sc) == 3 && at == f) {
                LOGR("net: TEST warp to %d:%d at frame %u", lv, sc, f);
                pon_ls::Request(lv, sc);
            }
        }
    }
    g_live_menu = LocalPauseOpen();  // LOCAL (PON) agent/netdc: F10, F1 over the game, previews (was F10 only)
    // LOCAL (PON) overlay: the other player is gone (left, quit, timed out, desync, refused): this PC plays on alone with its own
    // input as player 1's, no delay, on BOTH sides (the guest was left driving Trinity beside a Neo nobody moved)
    if (g_sock != INVALID_SOCKET && g_peer_gone) {
        static bool said = false;
        if (!said) {
            said = true;
            app::coop::EndOnline();  // prompts, rumble and haptics: this PC's controller is player 1's
            g_peer_paused = false, g_waiting = false;
            LOGR("net: playing on alone from frame %u: this PC's input drives player 1", f);
        }
        std::lock_guard lk(Rx().m);
        Rx().q.clear();  // nobody reads the socket any more
    }
    if (g_sock != INVALID_SOCKET && !g_peer_gone) {
        Receive();
        PerSecond();
        // stamp our input for f + delay (the first call also fills frames 0..delay-1 with neutral input)
        const uint32_t to = f + g_delay;
        for (; g_local_next <= to; g_local_next++)
            g_local[g_local_next] = g_local_next < c.delay ? In{} : LocalSample(g_local_next);
        SendInputs();
        const In mine = g_local.count(f) ? g_local[f] : In{};
        In theirs;
        const bool may_hold = can_hold && g_connected && !g_peer_gone && c.hold_ms > 0;
        if (RemoteFor(f, may_hold ? uint64_t(c.hold_ms) * 1000 : 0, theirs) == 0) {
            g_stall = true;  // held: g_cur stays the last frame's, g_frame does not move on
            g_holds++;
            if (g_holds <= 40 || g_holds % 100 == 0)
                LOGR("net: hold %llu at frame %u (draws in held frames so far: rand %llu, Mersenne %llu)", (unsigned long long)g_holds, f,
                     (unsigned long long)g_stall_rand.load(), (unsigned long long)g_stall_mt.load());
            if (g_netlog && g_holds <= 200) std::fprintf(g_netlog, "hold %llu at frame %u\n", (unsigned long long)g_holds, f);
            return;
        }
        if (g_connected && !g_conn_at) { g_conn_at = NowUs(); g_conn_frame = f; }
        g_delay_lo = std::min(g_delay_lo, g_delay.load());
        g_delay_hi = std::max(g_delay_hi, g_delay.load());
        g_film_both = (mine.flags & ~kFlagMenu) == (theirs.flags & ~kFlagMenu) ? uint8_t(mine.flags & ~kFlagMenu) : uint8_t(0);  // LOCAL (PON)
        const In& host = c.role == 1 ? mine : theirs;
        const In& guest = c.role == 1 ? theirs : mine;
        if (c.p2) { g_cur[0] = host; g_cur[1] = guest; }
        else { g_cur[0] = Merge(host, guest); g_cur[1] = In{}; }
        {  // LOCAL (PON) agent/netdc: the other player paused: say so here (both games hold these frames)
            bool& shown = g_peer_paused;
            const bool theirs_paused = (theirs.flags & kFlagMenu) && !(mine.flags & kFlagMenu);
            if (theirs_paused && !shown) { shown = true; LOGR("net: the other player paused (frame %u)", f); Say(1, "Paused by the other player", "The game goes on when they close their menu.", 0); }
            else if (!theirs_paused && shown) { shown = false; LOGR("net: the other player resumed (frame %u)", f); Say(0, "The other player is back", "", 2); }
        }
        if (f % 900 == 0 && f)
            LOGR("net: frame %u: waits %llu (%.0f ms), sent %llu recv %llu, checks ok %llu, desyncs %llu", f, (unsigned long long)g_waits,
                 g_wait_us / 1000.0, (unsigned long long)g_sent, (unsigned long long)g_recv, (unsigned long long)g_checks_ok,
                 (unsigned long long)g_desyncs);
        if (f % 300 == 0 && g_connected) { Stats(f, false); Stats(f, true); }  // LOCAL (PON) agent/netdc: the running SESSION total too (a closed window may skip exit)
    } else {
        In in;
        if (!ScriptAt(f, in)) in = FromPad(g_live);
        if (g_live_menu) in.flags |= kFlagMenu;
        g_cur[0] = in;
        g_cur[1] = In{};
        // LOCAL (PON) agent/split60 test: PON_PAD2_TICKS = player 2's frame script in the one-game deterministic mode (--net-det --net-p2)
        static const std::vector<ScriptStep> steps2 = ParseScript(std::getenv("PON_PAD2_TICKS") ? std::getenv("PON_PAD2_TICKS") : "");
        for (const ScriptStep& s : steps2)
            if (f >= s.at && f < s.at + s.held) g_cur[1] = Merge(g_cur[1], s.in);
    }
    g_hist[f % 900] = HistRow{f, g_cur[0], g_cur[1]};
    pon_netload::FrameStart();  // LOCAL (PON): what the last frame asked to be loaded is there before this one's logic, on both PCs
    g_frame++;
    app::g_net_frame.store(g_frame);
}
void FrameStart() { FrameStart(false); }

// Hold the logic this frame (a player's menu is open): the same answer on both PCs, from the frame's inputs.
// LOCAL (PON) agent/netdc: or this PC is waiting for the other's input (g_stall: the frame is tried again)
bool RedrawFrame(float& alpha) {  // LOCAL (PON) agent/objsmooth
    if (g_redraw_k > 1) alpha = float(g_redraw_i + 1) / float(g_redraw_k);
    return g_redraw;
}
bool HoldLogic() { return Cfg().det && (g_redraw || g_stall || ((g_cur[0].flags | g_cur[1].flags) & kFlagMenu)); }
// LOCAL (PON) agent/netdc: a held frame runs on this PC only. Run s0 (2026-12-23): G split at frame 497 in rc (game-thread
// rand calls) on the PC that held frames: a held frame still draws random numbers. Those draws get their own generator,
// so the game's sequences stay the same as on the other PC.
bool InStallFrame() { return g_stall && OnGameThread(); }
void NoteStallDraw(bool mt) { (mt ? g_stall_mt : g_stall_rand).fetch_add(1, std::memory_order_relaxed); }

// LOCAL (PON) agent/netdc: the on-screen message (render thread, src/common/net_overlay.cpp); false: none
bool OverlayNow(std::string& title, std::string& text, int& kind) {
    std::lock_guard lk(Ov().m);
    if (Ov().title.empty()) return false;
    if (Ov().until && NowUs() > Ov().until) { Ov().title.clear(); return false; }
    title = Ov().title; text = Ov().text; kind = Ov().kind;
    return true;
}

bool PeerGone() { return g_peer_gone; }  // LOCAL (PON) overlay: coop.cpp removes player 2

// LOCAL (PON) overlay: the panel's numbers (render thread; counters are read as they are, for display only). g_sock is
// looked at first: Cfg() freezes on its first call and must not be made before the game thread's Start().
bool PanelNow(Panel& p) {
    if (g_sock == INVALID_SOCKET) return false;
    p = Panel{};
    p.host = Cfg().role == 1;
    p.connected = g_connected;
    p.peer_gone = g_peer_gone;
    p.mismatch = g_mismatch;
    p.peer_paused = g_peer_paused;
    p.delay_auto = !Cfg().delay_fixed;
    p.delay = g_delay;
    const uint64_t now = NowUs();
    p.together_s = g_conn_at ? (now - g_conn_at) / 1e6 : 0;
    p.waiting_s = g_waiting ? (now - g_wait_start) / 1e6 : 0;
    p.waits = g_waits;
    p.wait_ms = g_wait_us / 1000;
    p.checks_ok = g_checks_ok;
    p.desyncs = g_desyncs;
    uint32_t their_delay;
    {
        std::lock_guard lk(L().m);
        p.rtt_ms = L().rtt; p.jitter_ms = L().jit; p.loss_in = L().loss_in; p.loss_out = L().peer_loss / 10.0;
        their_delay = L().peer_delay;
    }
    // their newest input was stamped for their frame + their delay, about half a round trip ago. - 2: g_frame has moved on
    // past the frame being played, and their newest packet read is the one before this frame's (two equal PCs read 0)
    if (g_conn_at && g_remote_next)
        p.ahead = double(g_frame) - 2.0 - (double(g_remote_next) - 1.0 - their_delay) - std::max(0.0, p.rtt_ms) * 0.5 / (1000.0 / 30.0);
    return true;
}

// Last in the pad chain (game_info.cpp): this PC's pad is kept as the local sample, the game gets the frame's input.
void Pad(int port, input::Pad& p) {
    if (!Cfg().det) return;
    if (port == 0) g_live = p;
    if (port == 0) p = ToPad(g_cur[0]);
    else if (port == 1 && Cfg().p2 && !g_peer_gone) p = ToPad(g_cur[1]);  // LOCAL (PON) overlay: gone: no pad 2
    else p = input::Pad{};  // every other port: no controller, on every PC
    PonBootPad(port, p);
}

uint32_t Frame() { return g_frame; }

// LOCAL (PON): the game ends with std::_Exit (atexit never runs), so the exit path calls this: the other PC hears the goodbye
// at once instead of waiting out its silence limit
void SayBye() {
    if (g_sock == INVALID_SOCKET || g_peer_gone) return;
    uint8_t b[6] = {kTypeBye, kProto};
    std::memcpy(b + 2, &kMagic, 4);
    for (int i = 0; i < 3; i++) RawSend(b, 6);
}

void Shutdown() {
    if (g_sock != INVALID_SOCKET) {
        uint8_t b[6] = {kTypeBye, kProto};
        std::memcpy(b + 2, &kMagic, 4);
        for (int i = 0; i < 3; i++) sendto(g_sock, reinterpret_cast<const char*>(b), 6, 0, reinterpret_cast<const sockaddr*>(&g_peer), sizeof g_peer);
        Stats(g_frame, true);  // LOCAL (PON) agent/netdc
        LOGR("net: session end at frame %u: waits %llu (%.0f ms), checks ok %llu, desyncs %llu (first %d)", g_frame, (unsigned long long)g_waits,
             g_wait_us / 1000.0, (unsigned long long)g_checks_ok, (unsigned long long)g_desyncs, g_first_desync == UINT32_MAX ? -1 : int(g_first_desync));
    }
    if (g_hash) std::fflush(g_hash);
    if (g_fine) std::fflush(g_fine);
}

bool OnGameThread() { return GetCurrentThreadId() == g_game_thread; }
// LOCAL (PON): for films.cpp: two games in lockstep right now; the film bits both sent; either player holds Start this frame
bool FilmShared() { return Cfg().det && g_sock != INVALID_SOCKET && !g_peer_gone; }
uint8_t FilmBoth() { return g_film_both; }
bool AgreedStart() { return ((g_cur[0].buttons | g_cur[1].buttons) & 0x10) != 0; }
bool Tracing() { return !Cfg().trace_file.empty(); }  // LOCAL (PON)

// --net-trace: "<frame> <tag> <hex value> <hex caller>" lines; the first line that differs between two PCs names the leak
void Trace(const char* tag, uint32_t value, uint32_t caller) {
    static FILE* f = Cfg().trace_file.empty() ? nullptr : std::fopen(Cfg().trace_file.c_str(), "w");
    if (!f) return;
    static std::mutex m;
    std::lock_guard lock(m);
    std::fprintf(f, "%u %s %X %X%s\n", g_frame, tag, value, caller, OnGameThread() ? "" : " other");
    static uint32_t last_flush = 0;
    if (g_frame != last_flush && g_frame % 30 == 0) { last_flush = g_frame; std::fflush(f); }
}

bool OnGameThread();
// caller = return into the rand wrapper, up1 = the wrapper's caller, bp = the wrapper's saved ebp (its caller's frame):
// walks two more frames so the trace names who asked (up1 / the caller's caller / and its caller)
void TraceRand(uint32_t caller, uint32_t up1, uint32_t bp) {
    if (!OnGameThread()) return;
    uint32_t r2 = 0, r3 = 0;
    if (GuestPtr(bp)) {
        r2 = kernel::R32(bp + 4);
        const uint32_t bp2 = kernel::R32(bp);
        if (GuestPtr(bp2)) r3 = kernel::R32(bp2 + 4);
    }
    char tag[48];
    std::snprintf(tag, sizeof tag, "rand %X %X", up1, r2);
    Trace(tag, r3, caller);
}

void NoteRand(uint32_t value) {
    if (GetCurrentThreadId() == g_game_thread) {
        g_rand_calls.fetch_add(1, std::memory_order_relaxed);
        g_rand_mix.store(g_rand_mix.load(std::memory_order_relaxed) * 31 + value, std::memory_order_relaxed);
    } else {
        g_rand_other.fetch_add(1, std::memory_order_relaxed);
    }
}

}  // namespace pon_net

// ---- random seeds (deterministic mode) ----------------------------------------------------------------------------------
// srand (CRT, cdecl seed): the title seeds it once from the clock (0x43538: srand(ftol(time))). Both games: the same seed.
X86_EXTERN_FUNC(__imp__sub_001F9A04);
X86_FUNC(sub_001F9A04) {
    if (pon_net::Active()) {
        LOGR("net: srand(%u) -> srand(12345) (fixed seed)", kernel::R32(ctx.esp + 4));
        kernel::W32(ctx.esp + 4, 12345u);
    }
    __imp__sub_001F9A04(ctx, base);
}
// rand (CRT): counted on the game thread for the state hash (the seed is per thread)
X86_EXTERN_FUNC(__imp__sub_001F9A11);
X86_FUNC(sub_001F9A11) {
    const uint32_t caller = kernel::R32(ctx.esp);
    // LOCAL (PON) agent/objsmooth: 0xC0792 picks one of several equal variants of a level object the first time a PICTURE shows it (visibility pass
    // 0xC3AE9). With pictures between the ticks one more object can come into view, and that draw moved the game's sequence: 7:0 played on differently
    // from tick 675. The pick is only looks: it gets its own numbers, always, so what the camera sees never decides what the game rolls
    if (caller == 0xC087F) {
        static std::mt19937 look_gen(0x4C4F4Fu);
        ctx.eax = (look_gen() >> 17) & 0x7FFF;
        ctx.esp += 4;  // ret
        return;
    }
    if (pon_net::Active() && pon_net::InStallFrame()) {  // LOCAL (PON) agent/netdc: a held frame (this PC only): its own numbers
        static std::mt19937 held_gen(0x4E4554u);
        pon_net::NoteStallDraw(false);
        ctx.eax = (held_gen() >> 17) & 0x7FFF;
        ctx.esp += 4;  // ret
        return;
    }
    __imp__sub_001F9A11(ctx, base);
    if (pon_net::Active()) {
        pon_net::NoteRand(ctx.eax);
        pon_net::TraceRand(caller, kernel::R32(ctx.esp + 4), kernel::R32(ctx.esp));  // after the call: [esp] saved ebp of the wrapper, [esp+4] the wrapper's caller
    }
}
// Mersenne twister seed (cdecl seed): the title seeds it on first use from a KeTickCount timer (0xF06EC -> 0xF064A)
X86_EXTERN_FUNC(__imp__sub_000F0697);
X86_FUNC(sub_000F0697) {
    if (pon_net::Active()) {
        LOGR("net: Mersenne seed %u -> 5489 (fixed seed)", kernel::R32(ctx.esp + 4));
        kernel::W32(ctx.esp + 4, 5489u);
    }
    __imp__sub_000F0697(ctx, base);
}

// Mersenne twister draw (0xF06D0, returns eax): the title's one generator is shared by every thread. The game thread's draws
// decide gameplay; other threads (sound, streaming) draw at moments the host's timing decides, which moved the game
// thread's sequence (det pair d2: MT index 51 vs 54 at frame 188). In det mode another thread gets its own generator,
// seeded from its guest thread id (threads are created in the same order on both PCs), and the shared state is left to the
// game thread.
namespace pon_net { bool OnGameThread(); void Trace(const char*, uint32_t, uint32_t); void TraceRand(uint32_t, uint32_t, uint32_t); bool InStallFrame(); void NoteStallDraw(bool); }
X86_EXTERN_FUNC(__imp__sub_000F06D0);
X86_FUNC(sub_000F06D0) {
    if (pon_net::Active() && pon_net::InStallFrame()) {  // LOCAL (PON) agent/netdc: a held frame (this PC only): its own numbers
        static std::mt19937 held_mt(0x4D54u);
        pon_net::NoteStallDraw(true);
        ctx.eax = held_mt();
        ctx.esp += 4;  // ret
        return;
    }
    if (!pon_net::Active() || pon_net::OnGameThread()) {
        const uint32_t caller = kernel::R32(ctx.esp), up = kernel::R32(ctx.esp + 4);
        // the NP3 sound engine (CNP3PresetInstance / CNP3SequenceInstance, 0xD4000..0xD9000) draws for gain / layer variety
        // when a sample starts or loops, which the sound card's clock decides (det pair d4: the same three draws at frame
        // 186 on one PC, 187 on the other). Sound gets its own generator, the game's sequence stays the game's.
        if (pon_net::Active() && caller == 0xF07E0 && up >= 0xD0000 && up < 0xDA000) {
            static std::mt19937 sound_gen(0x50ADu);
            ctx.eax = sound_gen();
            ctx.esp += 4;
            return;
        }
        __imp__sub_000F06D0(ctx, base);
        if (pon_net::Active()) pon_net::Trace("mt", caller, up);
        return;
    }
    const uint32_t tid = kernel::Current() ? kernel::Current()->id : 0;
    thread_local std::mt19937 gen(5489u ^ (tid * 0x9E3779B9u));
    static std::mutex m;
    static std::set<uint32_t> seen;
    const uint32_t caller = kernel::R32(ctx.esp);
    {
        std::lock_guard lock(m);
        if (seen.insert(caller).second && seen.size() <= 32) LOGR("net: Mersenne draw on thread %X from %08X: own generator", tid, caller);
    }
    ctx.eax = gen();
    ctx.esp += 4;  // ret
}

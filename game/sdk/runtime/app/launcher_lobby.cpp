// LOCAL (PON) agent/launcher2: see launcher_lobby.h. HTTP is the Shinobi port's ps2_net_http.cpp (WinHTTP) on a worker
// thread; the room and quick match steps are the Shinobi launcher's (seat every 3 s, list every 15 s, /match tickets).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

#include <toml++/toml.hpp>

#include "app/coop_settings.h"
#include "app/launcher_lobby.h"
#include "app/launcher_mp.h"
#include "core/log.h"

#pragma comment(lib, "winhttp.lib")

namespace app::launcher::online {
namespace {

namespace coop = app::coop;
namespace mp = app::launcher::mp;
using Clock = std::chrono::steady_clock;
double Now() { return std::chrono::duration<double>(Clock::now().time_since_epoch()).count(); }

// ---------------------------------------------------------------- HTTP

struct Result {
    int status = 0;  // 0 = no answer
    std::string body;
};
std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}
Result Http(const std::string& method, const std::string& url, const std::string& body, const std::string& headers, int timeout_ms) {
    Result r;
    const std::wstring wurl = Widen(url);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof parts;
    wchar_t host[256] = {}, path[1024] = {}, extra[512] = {};
    parts.lpszHostName = host, parts.dwHostNameLength = 256;
    parts.lpszUrlPath = path, parts.dwUrlPathLength = 1024;
    parts.lpszExtraInfo = extra, parts.dwExtraInfoLength = 512;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &parts)) return r;
    const std::wstring target = std::wstring(path) + extra;
    // a lobby on this PC (tests) is never sent through a proxy
    const bool local = !wcscmp(host, L"127.0.0.1") || !wcscmp(host, L"localhost");
    HINTERNET session = WinHttpOpen(L"PathOfNeoRemastered/1", local ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return r;
    WinHttpSetTimeouts(session, timeout_ms, timeout_ms, timeout_ms, timeout_ms);
    HINTERNET connect = WinHttpConnect(session, host, parts.nPort, 0);
    HINTERNET request = connect ? WinHttpOpenRequest(connect, Widen(method).c_str(), target.c_str(), nullptr, WINHTTP_NO_REFERER,
                                                     WINHTTP_DEFAULT_ACCEPT_TYPES, parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
                                : nullptr;
    const std::wstring hdr = L"Content-Type: text/plain\r\n" + Widen(headers);
    if (request && WinHttpSendRequest(request, hdr.c_str(), DWORD(-1L), body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data()),
                                      DWORD(body.size()), DWORD(body.size()), 0) &&
        WinHttpReceiveResponse(request, nullptr)) {
        DWORD status = 0, size = sizeof status;
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                            WINHTTP_NO_HEADER_INDEX);
        r.status = int(status);
        for (;;) {
            DWORD avail = 0, read = 0;
            if (!WinHttpQueryDataAvailable(request, &avail) || !avail) break;
            std::string chunk(avail, '\0');
            if (!WinHttpReadData(request, chunk.data(), avail, &read) || !read) break;
            r.body.append(chunk.data(), read);
            if (r.body.size() > 65536) break;
        }
    }
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return r;
}

struct Job {
    std::string method, url, body, headers;
    std::function<void(const Result&)> done;  // on the launcher's thread
    Result result;
};
struct Worker {
    std::mutex m;
    std::condition_variable cv;
    std::deque<Job> in, out;
    bool stop = false;
    std::thread thread;
} g_w;

void WorkerMain() {
    for (;;) {
        Job j;
        {
            std::unique_lock lk(g_w.m);
            g_w.cv.wait(lk, [] { return g_w.stop || !g_w.in.empty(); });
            if (g_w.in.empty()) return;
            j = std::move(g_w.in.front());
            g_w.in.pop_front();
        }
        j.result = Http(j.method, j.url, j.body, j.headers, 5000);
        std::lock_guard lk(g_w.m);
        g_w.out.push_back(std::move(j));
    }
}
void Send(const std::string& method, const std::string& path, const std::string& body = {}, std::function<void(const Result&)> done = {},
          const std::string& headers = {}) {
    if (!Configured()) return;
    std::lock_guard lk(g_w.m);
    if (!g_w.thread.joinable()) g_w.stop = false, g_w.thread = std::thread(WorkerMain);
    g_w.in.push_back({method, LobbyUrl() + path, body, headers, std::move(done), {}});
    g_w.cv.notify_one();
}

// ---------------------------------------------------------------- JSON (the lobby's small answers)

struct Json {
    enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
    double num = 0;
    std::string str;
    std::vector<Json> arr;
    std::map<std::string, Json> obj;
    const Json& operator[](const char* k) const {
        static const Json none;
        const auto it = obj.find(k);
        return it == obj.end() ? none : it->second;
    }
    int Int() const { return type == Num || type == Bool ? int(num) : 0; }
    uint32_t U32() const { return type == Num && num > 0 ? uint32_t(num) : 0u; }
};
struct Parser {
    const char* p;
    const char* end;
    int depth = 0;
    void Space() {
        while (p < end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++;
    }
    bool String(std::string& out) {
        if (p >= end || *p != '"') return false;
        for (p++; p < end && *p != '"'; p++) {
            if (*p != '\\') {
                out += *p;
                continue;
            }
            if (++p >= end) return false;
            if (*p == 'u') {
                if (end - p < 5) return false;
                const uint32_t cp = uint32_t(std::strtoul(std::string(p + 1, p + 5).c_str(), nullptr, 16));
                p += 4;
                if (cp < 0x80) out += char(cp);
                else if (cp < 0x800) out += char(0xC0 | (cp >> 6)), out += char(0x80 | (cp & 63));
                else out += char(0xE0 | (cp >> 12)), out += char(0x80 | ((cp >> 6) & 63)), out += char(0x80 | (cp & 63));
            } else {
                out += *p == 'n' ? '\n' : *p == 't' ? '\t' : *p;
            }
        }
        if (p >= end) return false;
        p++;
        return true;
    }
    bool Value(Json& v) {
        if (++depth > 16) return false;
        Space();
        if (p >= end) return false;
        bool ok = true;
        if (*p == '{' || *p == '[') {
            const bool obj = *p == '{';
            const char close = obj ? '}' : ']';
            v.type = obj ? Json::Obj : Json::Arr;
            p++;
            Space();
            while (ok && p < end && *p != close) {
                Json item;
                std::string key;
                if (obj) {
                    ok = String(key);
                    Space();
                    ok = ok && p < end && *p++ == ':';
                }
                ok = ok && Value(item);
                if (obj) v.obj[key] = std::move(item);
                else v.arr.push_back(std::move(item));
                Space();
                if (p < end && *p == ',') p++;
                Space();
            }
            ok = ok && p < end;
            if (ok) p++;
        } else if (*p == '"') {
            v.type = Json::Str;
            ok = String(v.str);
        } else if (end - p >= 4 && !std::strncmp(p, "true", 4)) {
            v.type = Json::Bool, v.num = 1, p += 4;
        } else if (end - p >= 5 && !std::strncmp(p, "false", 5)) {
            v.type = Json::Bool, p += 5;
        } else if (end - p >= 4 && !std::strncmp(p, "null", 4)) {
            p += 4;
        } else {
            char* q = nullptr;
            v.type = Json::Num;
            v.num = std::strtod(p, &q);
            ok = q != p;
            p = q;
        }
        depth--;
        return ok;
    }
};
Json Parse(const std::string& s) {
    Json v;
    Parser ps{s.c_str(), s.c_str() + s.size()};
    if (!ps.Value(v)) return Json{};
    return v;
}
std::string Quote(const std::string& s) {
    std::string o = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') o += '\\', o += c;
        else if (static_cast<unsigned char>(c) >= 32) o += c;
    }
    return o + "\"";
}

// ---------------------------------------------------------------- state

State g_s;
std::string g_token, g_id;
int g_room_gen = 0;    // an answer for a room already left is dropped
int g_match_gen = 0;   // likewise for quick match
double g_beat_at = 0, g_beat_busy = 0, g_guest_at = 0, g_match_at = 0, g_match_t0 = 0, g_wait_t0 = 0, g_peer_at = 0;
std::string g_host_cands;  // guest: the host's addresses, waiting for my own
bool g_sent_cands = false;
std::string g_ticket;
bool g_match_busy = false, g_room_sent = false;

std::string Id() {
    if (g_id.empty()) g_id = std::to_string(GetCurrentProcessId()) + "-" + std::to_string(uint64_t(Now() * 1000) % 1000000007ull);
    return g_id;
}
std::string Name() { return coop::Get().name.empty() ? std::string("Player") : coop::Get().name; }
std::string TokenHeader() { return "x-room-token: " + g_token + "\r\n"; }

void ResetRoom() {
    ++g_room_gen;
    g_s.in_room = g_s.creating = g_s.joining = g_s.is_host = g_s.is_public = g_s.quick = g_s.offline = g_s.started = false;
    g_s.code.clear();
    g_s.host = g_s.guest = Seat{};
    g_token.clear();
    g_host_cands.clear();
    g_sent_cands = false;
    g_beat_busy = 0;
}
void Fail(const std::string& why) {  // the room is over
    mp::RoomCancel();
    ResetRoom();
    g_s.notice = why;
    LOGR("online: %s", why.c_str());
}

Seat ReadSeat(const Json& j) {
    Seat s;
    if (j.type != Json::Obj) return s;
    s.present = true;
    s.name = coop::CleanName(j["name"].str);
    if (s.name.empty()) s.name = "Player";
    s.ver = j["ver"].U32();
    s.playing = j["playing"].Int() != 0;
    return s;
}

void Beat() {
    if (!g_s.in_room) return;
    g_beat_at = Now();
    g_beat_busy = Now();
    const int gen = g_room_gen;
    const std::string body = std::string("{\"role\":\"") + (g_s.is_host ? "host" : "guest") + "\",\"id\":" + Quote(Id()) + ",\"name\":" + Quote(Name()) +
                             ",\"ver\":" + std::to_string(Version()) + ",\"playing\":" + (g_s.is_host && g_s.started ? "true" : "false") +
                             ",\"public\":" + (g_s.is_public ? "true" : "false") + "}";
    Send("PUT", "/room/" + g_s.code + "/seat", body,
         [gen](const Result& r) {
             if (gen != g_room_gen) return;
             g_beat_busy = 0;
             g_s.offline = r.status == 0;
             if (mp::RoomStarting() && r.status != 200) return;  // the host's launcher closes the room as its game starts
             if (r.status == 404) return Fail(g_s.is_host ? "Your line went dead: open the room again." : "The host left: the room is closed.");
             if (r.status == 409) return Fail("That room already has two players.");
             if (r.status != 200) return;
             const Json j = Parse(r.body);
             g_s.host = ReadSeat(j["host"]);
             g_s.guest = ReadSeat(j["guest"]);
             if (!g_s.is_host && j["started"].Int()) g_s.started = true;
         },
         g_s.is_host ? TokenHeader() : std::string());
}

void EnterRoom(const std::string& code, bool host) {
    g_s.in_room = true;
    g_s.creating = g_s.joining = false;
    g_s.is_host = host;
    g_s.code = code;
    Beat();
}

std::string UpperCode(std::string c) {
    for (char& ch : c) ch = char(std::toupper(static_cast<unsigned char>(ch)));
    return c;
}

// ---------------------------------------------------------------- quick match

void MatchStop() {
    ++g_match_gen;
    g_s.match = Match::Off;
    g_ticket.clear();
    g_match_busy = g_room_sent = false;
}
void MatchNew() {
    g_ticket.clear();
    g_s.match = Match::Looking;
    g_s.partner.clear();
}
void MatchAnswer(const Result& r) {
    g_match_busy = false;
    const Json j = Parse(r.body);
    const std::string state = j["state"].str;
    if (r.status == 404 || state == "gone" || state == "lost") {
        if (state == "lost" && !g_s.partner.empty()) g_s.notice = g_s.partner + " hung up before the game started: still searching.";
        if (g_s.in_room) Leave();
        MatchNew();
        g_match_at = Now() + 0.8;
        return;
    }
    if (r.status != 200) {
        g_s.match_err = r.status == 429 ? "Too many searches from this connection."
                        : r.status == 0 ? "The lobby could not be reached. Retrying..."
                                        : "The lobby answered with an error (" + std::to_string(r.status) + "). Retrying...";
        g_match_at = Now() + 4.0;
        return;
    }
    g_s.match_err.clear();
    if (!j["ticket"].str.empty()) g_ticket = j["ticket"].str;
    g_s.looking = j["looking"].Int();
    if (!j["partner"].str.empty()) g_s.partner = coop::CleanName(j["partner"].str);
    g_match_at = Now() + 2.5;
    if (state == "host") {
        if (g_s.match == Match::Looking) {
            g_s.match = Match::Hosting;
            LOGR("online: quick match: a player was found, making the room");
            Create(true);
        }
    } else if (state == "guest") {
        g_s.match = Match::Joining;
        const std::string room = j["room"].str;
        if (room.empty()) {
            g_match_at = Now() + 1.5;
            return;
        }
        const std::string partner = g_s.partner;
        MatchStop();
        g_s.notice = "Matched with " + (partner.empty() ? std::string("a player") : partner) + ": dialling in...";
        Join(room);
        g_s.quick = true;
    }
}
void MatchPoll() {
    if (g_s.match == Match::Off || g_s.match == Match::Waiting || g_match_busy || Now() < g_match_at) return;
    const int gen = g_match_gen;
    auto done = [gen](const Result& r) {
        if (gen == g_match_gen) MatchAnswer(r);
    };
    g_match_busy = true;
    if (g_ticket.empty()) {
        Send("POST", "/match", "{\"id\":" + Quote(Id()) + ",\"name\":" + Quote(Name()) + ",\"ver\":" + std::to_string(MatchVersion()) + "}", done);
    } else if (g_s.match == Match::Hosting && g_s.in_room && !g_room_sent) {
        // my room exists: hand its code to the lobby for player 2
        g_room_sent = true;
        Send("POST", "/match/" + g_ticket + "/room", "{\"room\":" + Quote(g_s.code) + "}", [gen](const Result& r) {
            if (gen != g_match_gen) return;
            g_match_busy = false;
            if (r.status != 200) {
                g_room_sent = false;
                g_match_at = Now() + 1.0;
                return;
            }
            g_s.match = Match::Waiting;
            g_wait_t0 = Now();
        });
    } else {
        Send("GET", "/match/" + g_ticket, {}, done);
    }
}

}  // namespace

const std::string& LobbyUrl() {
    static const std::string url = [] {
        std::string u;
        if (const char* e = std::getenv("PON_LOBBY")) {
            u = e;
        } else {
            u = coop::Get().lobby.empty() ? std::string(PON_DEFAULT_LOBBY) : coop::Get().lobby;
        }
        while (!u.empty() && u.back() == '/') u.pop_back();
        if (u == "off" || u.rfind("http", 0) != 0) u.clear();
        return u;
    }();
    return url;
}
bool Configured() { return !LobbyUrl().empty(); }
uint32_t Version() {
    const uint32_t v = coop::ExeBuildId() & 0x7FFFFFFFu;
    return v ? v : 1u;
}
uint32_t MatchVersion() {
    const uint32_t v = (Version() ^ (coop::GameplayHash() * 16777619u)) & 0x7FFFFFFFu;
    return v ? v : 1u;
}
const State& Get() { return g_s; }
void Dismiss() { g_s.notice.clear(); }

void Refresh() {
    if (!Configured() || g_s.rooms_busy) return;
    g_s.rooms_busy = true;
    Send("GET", "/rooms?ver=" + std::to_string(Version()), {}, [](const Result& r) {
        g_s.rooms_busy = false;
        if (r.status != 200) {
            g_s.rooms.clear();
            g_s.total = 0;
            g_s.rooms_err = r.status == 0 ? "The lobby could not be reached." : "The lobby answered with an error (" + std::to_string(r.status) + ").";
            return;
        }
        const Json j = Parse(r.body);
        g_s.rooms_err.clear();
        g_s.rooms_loaded = true;
        g_s.total = j["total"].Int();
        g_s.rooms.clear();
        for (const Json& e : j["rooms"].arr) {
            RoomInfo ri;
            ri.room = e["room"].str;
            ri.name = coop::CleanName(e["name"].str);
            ri.country = e["country"].str.substr(0, 2);
            ri.age = e["age"].Int();
            ri.players = e["players"].Int();
            ri.ver = e["ver"].U32();
            ri.playing = e["playing"].Int() != 0;
            if (ri.room.size() == 6 && ri.room != g_s.code) g_s.rooms.push_back(std::move(ri));
        }
    });
}

void Create(bool quick) {
    if (!Configured() || g_s.creating || g_s.joining) return;
    if (g_s.in_room) Leave();
    ResetRoom();
    g_s.creating = true;
    g_s.is_host = true;
    g_s.quick = quick;
    g_s.is_public = !quick && coop::Get().public_lobby;
    g_s.notice.clear();
    if (!mp::RoomOpenLobby(true)) Fail(mp::RoomLobbyError());
}

void Join(const std::string& typed) {
    if (!Configured() || g_s.creating || g_s.joining) return;
    const std::string code = UpperCode(typed);
    if (code.size() != 6 || code.find_first_not_of("ABCDEFGHJKLMNPQRSTUVWXYZ23456789") != std::string::npos) {
        g_s.notice = "A room code is 6 letters and digits.";
        return;
    }
    if (g_s.in_room) Leave();
    ResetRoom();
    g_s.joining = true;
    if (!mp::RoomOpenLobby(false)) return Fail(mp::RoomLobbyError());
    const int gen = g_room_gen;
    Send("GET", "/room/" + code, {}, [gen, code](const Result& r) {
        if (gen != g_room_gen) return;
        if (r.status == 0) return Fail("The lobby could not be reached. Try again, or use the host's direct code.");
        if (r.status != 200) return Fail("There is no room " + code + " (check the code; a room closes when its host leaves).");
        g_host_cands = Parse(r.body)["host"].str;
        EnterRoom(code, false);
    });
}

void Leave() {
    if (g_s.in_room && Configured()) {
        Send("DELETE", "/room/" + g_s.code + "/seat",
             std::string("{\"role\":\"") + (g_s.is_host ? "host" : "guest") + "\",\"id\":" + Quote(Id()) + "}", {},
             g_s.is_host ? TokenHeader() : std::string());
        LOGR("online: %s room %s", g_s.is_host ? "closed" : "left", g_s.code.c_str());
    }
    mp::RoomCancel();
    ResetRoom();
}

void Start() {
    if (!g_s.in_room || !g_s.is_host || g_s.started) return;
    if (!mp::RoomStart()) {
        g_s.notice = "Player 2 is not on the line yet.";
        return;
    }
    g_s.started = true;
    Beat();
}

void FindMatch() {
    if (!Configured() || g_s.match != Match::Off) return;
    if (g_s.in_room) Leave();
    g_s.notice.clear();
    g_s.match_err.clear();
    g_match_t0 = Now();
    g_match_at = 0;
    ++g_match_gen;
    g_match_busy = g_room_sent = false;
    MatchNew();
    LOGR("online: quick match: looking for a player");
}
void CancelMatch() {
    if (g_s.match == Match::Off) return;
    const bool room = g_s.quick && g_s.is_host;
    if (!g_ticket.empty()) Send("DELETE", "/match/" + g_ticket);
    MatchStop();
    if (room) Leave();
    LOGR("online: quick match cancelled");
}

void Poll() {
    std::deque<Job> done;
    {
        std::lock_guard lk(g_w.m);
        done.swap(g_w.out);
    }
    for (Job& j : done)
        if (j.done) j.done(j.result);

    const double now = Now();
    // hosting: the room is made once this PC knows its addresses
    if (g_s.creating && !g_token.size()) {
        std::string mine;
        if (mp::RoomCandidates(mine)) {
            g_token = "?";  // (asked)
            const int gen = g_room_gen;
            Send("POST", "/room", mine, [gen](const Result& r) {
                if (gen != g_room_gen) return;
                const Json j = Parse(r.body);
                if (r.status != 200 || j["room"].str.empty()) {
                    const bool quick = g_s.quick;
                    Fail(r.status == 0 ? "The lobby could not be reached. Try again, or host with a direct code." : "The lobby could not make a room (" + std::to_string(r.status) + ").");
                    if (quick) MatchStop();
                    return;
                }
                g_token = j["token"].str;
                EnterRoom(j["room"].str, true);
                LOGR("online: room %s made%s", g_s.code.c_str(), g_s.is_public ? " (listed)" : " (code only)");
            });
        }
    }
    if (g_s.in_room) {
        if (now - g_beat_at >= 3.0 && (!g_beat_busy || now - g_beat_busy > 8.0)) Beat();
        const bool connected = mp::RoomConnected();
        if (!g_s.is_host) {
            // guest: publish my addresses, then call the host's
            std::string mine;
            if (!g_sent_cands && !g_host_cands.empty() && mp::RoomCandidates(mine)) {
                g_sent_cands = true;
                Send("PUT", "/room/" + g_s.code + "/guest", mine);
                mp::RoomSetPeers(g_host_cands);
            }
            std::string err;
            if (mp::RoomTakeError(err)) {
                Send("DELETE", "/room/" + g_s.code + "/seat", "{\"role\":\"guest\",\"id\":" + Quote(Id()) + "}");
                return Fail(err);
            }
        } else {
            // host: once player 2 has a seat, fetch their addresses and call them too (that opens this router)
            if (g_s.guest.present && !connected && now - g_guest_at >= 1.0) {
                g_guest_at = now;
                const int gen = g_room_gen;
                Send("GET", "/room/" + g_s.code + "/guest", {}, [gen](const Result& r) {
                    if (gen == g_room_gen && r.status == 200) mp::RoomSetPeers(Parse(r.body)["guest"].str);
                });
            }
            std::string err;
            if (mp::RoomTakeError(err)) g_s.notice = err;
            if (g_s.quick) {
                if (connected && !g_s.started) {
                    if (!g_peer_at) g_peer_at = now;
                    else if (now - g_peer_at > 1.5) g_peer_at = 0, Start(), MatchStop();
                } else {
                    g_peer_at = 0;
                    // player 2 never came in: close the room and look again
                    if (g_s.match == Match::Waiting && now - g_wait_t0 > 25.0 && !g_s.started) {
                        g_s.notice = (g_s.partner.empty() ? std::string("Player 2") : g_s.partner) + " did not pick up: searching again.";
                        Leave();
                        MatchStop();
                        FindMatch();
                    }
                }
            }
        }
    }
    if (g_s.match != Match::Off) g_s.match_secs = now - g_match_t0;
    MatchPoll();
}

void Shutdown() {
    if (g_s.match != Match::Off && !g_s.quick) CancelMatch();
    // a room whose game is starting is closed too: the two games already know each other
    if (g_s.in_room) {
        Send("DELETE", "/room/" + g_s.code + "/seat",
             std::string("{\"role\":\"") + (g_s.is_host ? "host" : "guest") + "\",\"id\":" + Quote(Id()) + "}", {},
             g_s.is_host ? TokenHeader() : std::string());
    }
    if (g_w.thread.joinable()) {
        {
            std::lock_guard lk(g_w.m);
            g_w.stop = true;
            g_w.cv.notify_all();
        }
        g_w.thread.join();
    }
    ResetRoom();
    MatchStop();
}

}  // namespace app::launcher::online

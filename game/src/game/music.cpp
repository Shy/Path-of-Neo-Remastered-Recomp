// LOCAL (PON) agent/music: the player's own music for chosen fights. custom_music\<slot>.<wav|mp3|flac|ogg> beside the exe; no
// file = the game exactly as before. The game's own music (CIMS, the interactive music: Sound\IMS) is turned down to nothing while
// the player's track plays; speech and effects are other sounds and stay.
//
//   PON_MUSIC=0        off
//   PON_MUSIC_LOG=1    research: the game's music style, script starts, cutscene mode, pause, by game tick
//   PON_MUSIC_SLOT="name,level,section,start,end"  tests: replaces the table below by this one row
//
// The game: updateVolume 0xC8018 (thiscall, the music object) runs for every music stream on every update; the stream's own level is
// +0x1DC, turned down here by the player's track. The track's loudness follows only the music volume setting (sound system
// [0x2EA6D8] +0x318 + 4 x category, category 1 = music): not the level's and scene's own ducking, which made one fight a quarter as
// loud as the others.
#include "xdk/hle.h"
#include "kernel/memory.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/app.h"
#include "audio/audio.h"
#include "audio/custom_music.h"
#include "common/features.h"
#include "coop.h"
#include "core/input.h"
#include "core/log.h"

namespace p2cam { bool MissionLost(); }

namespace {
namespace cm = audio::custom;
constexpr uint32_t kGame = 0x2EEC54, kPauseByte = 0x2EEC95;
// Every track is levelled to the same loudness by custom_music.cpp; this is its gain at full music volume (the game's own music reaches
// the mix at a quarter of its volume).
constexpr float kHeadroom = 0.25f;
constexpr float kFadeIn = 0.3f, kFadeOut = 0.8f, kFadeQuit = 0.4f;

// A slot: the file's name, the level, and the two moments. start / end are names of the level's scripted sequences (the part after
// the backslash). start "" = the first moment of play (no cutscene); else: after that sequence ran, the first moment of play.
// end: one or more names with '|' between; "" = only the end of the level. from: where in the file it starts and loops back to.
// checkpoints: the fight goes on past the level's checkpoints (else a game resumed from one is past the fight: no music).
struct Slot {
    std::string file;
    int level, section;
    std::string start, end;
    double from = 0;
    bool checkpoints = false;
    bool through = false;  // plays on through cutscenes, films hold it, and it goes on into the next finale section
    bool opening = false;  // starts with the level's first in-game cutscene (after its film) and plays through that one
    double intro = -1;     // >= 0: the track plays from here through that first cutscene, then goes to `from` when play begins
    const char* hint = "";  // a hint screen that comes up there: play begins when the player closes it with X
};
std::vector<Slot>& Slots() {
    static std::vector<Slot> s = [] {
        std::vector<Slot> v = {
            {"chateau_fight", 14, 0, "", "B11_Great_Hall_Merovingians_Hounds|RIM_Mero_Speech"},  // the user: it stops at the hounds cutscene
            {"burly_brawl", 13, 0, "", "NIm_B10_Burly_Win", 0, true},
            {"captains_meeting", 11, 0, "B8CM_3AgentsFight", "NIM_B8_Cptn_Meet_Neo_Told_to_Save_Captains", 84.5,
             false, false, false, 19.7, "FT_Agent_Regen_Tip"},  // the user: 0:16 in the cutscene after the film, 1:19 once its hint is closed, as VLC shows them after a seek: 19.7 and 84.5 s in truth
            // the user: one track over the last fights (street, sky, crater) with no breaks at cutscenes
            {"smith_final", 17, 1, "", "", 0, true, true, true},  // the user: from the street's first in-game cutscene
            {"smith_final", 17, 2, "", "", 0, true, true},  // the aerial battle: canyon, building, sky
            {"smith_final", 17, 3, "", "", 0, true, true},
            {"smith_final", 17, 4, "", "", 0, true, true},
            {"smith_final", 17, 0, "", "B13_Crater_Outro", 0, true, true},
        };
        if (const char* e = std::getenv("PON_MUSIC_SLOT")) {
            std::vector<std::string> p;
            std::string cur;
            for (const char* c = e;; c++) {
                if (*c == ',' || !*c) p.push_back(cur), cur.clear();
                else cur += *c;
                if (!*c) break;
            }
            if (p.size() == 5) v = {{p[0], std::atoi(p[1].c_str()), std::atoi(p[2].c_str()), p[3], p[4]}};
        }
        return v;
    }();
    return s;
}

bool Ptr(uint32_t p) { return (p >= 0x10000 && p < 0x08000000) || (p >= 0x80000000u && p < mem::PhysicalEnd()); }
float RF(uint32_t a) { float f; const uint32_t v = kernel::R32(a); std::memcpy(&f, &v, 4); return f; }
void WF(uint32_t a, float f) { uint32_t v; std::memcpy(&v, &f, 4); kernel::W32(a, v); }
bool Off() { static const bool off = [] { const char* v = std::getenv("PON_MUSIC"); return v && *v == '0'; }(); return off; }
bool LogOn() { static const bool on = std::getenv("PON_MUSIC_LOG") != nullptr; return on; }
unsigned long long Tick() { return (unsigned long long)app::g_game_ticks.load(); }

std::filesystem::path FindFile(const std::string& name) {
    std::error_code ec;
    const auto dir = app::ExeDir() / "custom_music";
    for (const char* ext : {".wav", ".mp3", ".flac", ".ogg"}) {
        auto p = dir / (name + ext);
        if (std::filesystem::is_regular_file(p, ec)) return p;
    }
    return {};
}

// the level's sequences (rimplay.cpp has the layout): script pointer -> name without the level's
std::unordered_map<uint32_t, std::string> g_names;
void Add(uint32_t count, uint32_t arr) {
    if (!Ptr(arr) || count > 4096) return;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t rec = arr + i * 0x7C, script = kernel::R32(rec + 0x44);
        if (!Ptr(script)) continue;
        char b[0x41] = {};
        std::memcpy(b, kernel::HostPtr(rec), 0x40);
        const char* s = std::strrchr(b, '\\');
        g_names[script] = s ? s + 1 : b;
    }
}
std::string NameOf(uint32_t script) {
    if (auto it = g_names.find(script); it != g_names.end()) return it->second;
    const uint32_t gs = kernel::R32(kGame), level = Ptr(gs) ? kernel::R32(gs + 0x13C) : 0;
    if (!Ptr(level)) return {};
    Add(kernel::R32(level + 0x54), kernel::R32(level + 0xB4));
    const uint32_t n = kernel::R32(level + 0x4C), secs = kernel::R32(level + 0x9C);
    for (uint32_t s = 0; Ptr(secs) && n <= 256 && s < n; s++) Add(kernel::R32(secs + s * 0xF0 + 0x5C), kernel::R32(secs + s * 0xF0 + 0x98));
    auto it = g_names.find(script);
    return it == g_names.end() ? std::string() : it->second;
}

enum class State { Waiting, Armed, Playing, Done };
State g_state = State::Waiting;
int g_slot = -1;                 // the slot of the level that is loaded
uint32_t g_level = 0;
uint32_t g_start_script = 0;     // the start sequence, once it was started
bool g_ended = false;            // the end sequence started (set by the script hook)
bool g_started_seen = false;
int g_play_frames = 0;           // frames of play in a row
std::filesystem::path g_file;
uint32_t g_checkpoint = 0;       // the checkpoint in memory when the level was set up
bool g_done_once[16] = {};        // this run saw the slot's fight end
double g_resume = 0;             // through slots: where the track had got to
bool g_film_held = false;        // through slots: held for a film, the game's own sound is left alone
bool g_carry = false;            // a through track sounds on while the next section loads
unsigned long long g_scene_from = 0;  // tick: an in-game cutscene (not a film) has been up since
bool g_film_seen = false;        // a film ran since the level was set up
bool g_intro = false;            // the track is in its cutscene part
unsigned long long g_hint_at = 0;  // tick: the slot's hint screen was started
bool g_hint_closed = false;      // and X was pressed on it
bool g_a_was = false;

float Gain() {
    const uint32_t sys = kernel::R32(0x2EA6D8);
    const float setting = Ptr(sys) ? RF(sys + 0x31C) : 1.0f;
    return (setting >= 0.0f && setting < 1.0f ? setting : 1.0f) * kHeadroom * audio::StreamsGain();
}
void Silence(float fade, const char* why) {
    if (g_state != State::Playing) return;
    if (g_slot >= 0 && Slots()[g_slot].through) g_resume = cm::Position();
    cm::Stop(fade);
    LOGR("music: stop %s (%s) tick %llu", Slots()[g_slot].file.c_str(), why, Tick());
}
void DropCarry(const char* why) {
    if (!g_carry) return;
    g_carry = false;
    g_resume = cm::Position();
    cm::Stop(kFadeQuit);
    LOGR("music: stop carried track (%s) tick %llu", why, Tick());
}
void Reset(const char* why) {
    if (g_state == State::Playing && g_slot >= 0 && Slots()[g_slot].through) g_carry = true;
    else Silence(kFadeQuit, why);
    g_state = State::Waiting;
    g_slot = -1;
    g_names.clear();
    g_start_script = 0;
    g_ended = g_started_seen = false;
    g_play_frames = 0;
    g_film_held = false;
    g_scene_from = 0;
    g_film_seen = g_intro = false;
    g_hint_at = 0;
    g_hint_closed = false;
}
}  // namespace

// checkpoint.cpp: a level is set up (first load, restart after death, checkpoint reload)
void PonMusicLevelSetup() {
    if (!Off()) Reset("level set up");
}

// rimplay.cpp: the engine started a scripted sequence
void PonMusicScript(uint32_t script) {
    if (Off()) return;
    if (!LogOn() && g_slot < 0) return;
    const std::string n = NameOf(script);
    if (g_state == State::Playing && !n.empty()) {
        static std::unordered_map<std::string, int> during;
        if (!during[n]++) LOGR("music: scene %s tick %llu", n.c_str(), Tick());
    }
    if (LogOn() && !n.empty()) {
        static std::unordered_map<std::string, int> seen;
        if (seen[n]++ < 3) LOGR("music: script %s tick %llu length %d", n.c_str(), Tick(), int(int16_t(kernel::R16(script + 6))));
    }
    if (g_slot < 0 || n.empty()) return;
    const Slot& s = Slots()[g_slot];
    if (*s.hint && n == s.hint && !g_hint_at) g_hint_at = Tick() + 1;
    if (!s.start.empty() && n == s.start) g_start_script = script, g_started_seen = true;
    if (("|" + s.end + "|").find("|" + n + "|") != std::string::npos) g_ended = true;
}

// game_info.cpp: what the game reads from a controller (or the keys): a new press of X / A closes the hint screen
void PonMusicPad(int port, const input::Pad& p) {
    if (port != 0) return;
    const bool a = p.analog[0] > 60;
    if (a && !g_a_was && g_hint_at && Tick() + 1 >= g_hint_at + 6) g_hint_closed = true;
    g_a_was = a;
}

// hooks.cpp, every frame end on the game thread
void PonMusicTick() {
    if (Off()) return;
    const uint32_t gs = kernel::R32(kGame);
    if (!Ptr(gs)) return;
    const uint32_t level = kernel::R32(gs + 0x13C);
    const int l = int(kernel::R32(gs + 0x120)), s = int(kernel::R32(gs + 0x124));
    const bool cut = (kernel::R32(gs) & 0x10) != 0;
    const bool pause = kernel::R32(kPauseByte) & 0xFF;
    // the game's pause menu mutes the music (the mute count of the sound system); the byte above does not change for it
    const uint32_t sys = kernel::R32(0x2EA6D8);
    const bool muted = Ptr(sys) && kernel::R32(sys + 0x338) != 0;
    const bool held = pause || muted || features::MenuOpen() || app::LauncherOverGame() || app::PreviewFreeze();
    if (LogOn()) {
        static int was = -1;
        const int now = int(cut) | int(pause) << 1 | int(p2cam::MissionLost()) << 2 | int(app::CutsceneActive()) << 3 | int(muted) << 4;
        if (now != was) was = now, LOGR("music: level %d:%d cutscene %d bars %d pause %d lost %d muted %d tick %llu", l, s, int(cut), (now >> 3) & 1, int(pause), (now >> 2) & 1, int(muted), Tick());
    }
    if (level != g_level) {
        g_level = level;
        Reset("level changed");
    }
    if (!Ptr(level) || !Ptr(kernel::R32(gs + 0x144))) {  // loading, menus
        const bool finale = l == 17 && s != 5;
        if (g_carry && finale) cm::SetPaused(app::FilmFreshMs() < 500);
        else DropCarry("left the finale");
        if (!(finale && g_state == State::Playing && g_slot >= 0 && Slots()[g_slot].through)) {
            Silence(kFadeQuit, "no level");
            if (g_state == State::Playing) g_state = State::Waiting;
        }
        return;
    }
    cm::SetPaused(held);
    if (g_slot < 0) {
        for (size_t i = 0; i < Slots().size(); i++) {
            if (Slots()[i].level != l || Slots()[i].section != s) continue;
            g_file = FindFile(Slots()[i].file);
            if (g_file.empty() && !LogOn()) return;
            g_slot = int(i);
            const uint32_t player = kernel::R32(0x2CF220);
            g_checkpoint = Ptr(player) ? kernel::R32(player + 0x4C) : 0;
            if (!g_checkpoint) g_done_once[i & 15] = false;  // the level from its beginning
            if (!g_checkpoint && l == 17 && s == 1) g_resume = 0;  // the finale from its beginning: the track too
            // from a checkpoint after the fight (a retry or a loaded game): the fight is not played again, nor is the track
            g_state = g_checkpoint && (g_done_once[i & 15] || !Slots()[i].checkpoints) ? State::Done : State::Waiting;
            if (g_state == State::Done) LOGR("music: %s: resumed at checkpoint %u, past the fight", Slots()[i].file.c_str(), g_checkpoint);
            if (g_carry && Slots()[i].through) g_state = State::Playing, g_carry = false;
            else DropCarry("another slot");
            if (!g_file.empty()) cm::Load(g_file);
            LOGR("music: level %d:%d, slot %s, file %s", l, s, Slots()[i].file.c_str(), g_file.empty() ? "none" : g_file.filename().string().c_str());
        }
        if (g_slot < 0) { DropCarry("no slot here"); return; }
    }
    const Slot& slot = Slots()[g_slot];
    const bool scene = cut || app::CutsceneActive();
    g_play_frames = scene || held ? 0 : g_play_frames + 1;
    if (!slot.through) g_resume = 0;
    // 2 s of letterbox with no film picture: the in-game cutscene, not the film before it nor the frames ahead of it
    if (!scene || held || app::FilmFreshMs() < 500) g_scene_from = 0;
    else if (!g_scene_from) g_scene_from = Tick();
    const bool opening = slot.opening && g_scene_from && Tick() - g_scene_from >= 60;
    // right after the film the cutscene is there at once; with no film before it, wait out the frames ahead of one
    if (app::FilmFreshMs() < 500) g_film_seen = true;
    const bool intro = slot.intro >= 0 && g_scene_from && Tick() - g_scene_from >= (g_film_seen ? 3u : 60u);
    if (slot.through && g_state == State::Playing) {
        const bool film = app::FilmFreshMs() < 500;
        static int was = -1;
        const int now = int(held) | int(film) << 1 | int(muted) << 2;
        if (now != was) was = now, LOGR("music: %s at %.1f s: held %d film %d muted %d tick %llu", slot.file.c_str(), cm::Position(), int(held), int(film), int(muted), Tick());
        g_film_held = film;
        cm::SetPaused(held || film);
    }
    // Neo down: alone when his health is gone; in co-op only when the mission is lost (one player gets up again)
    const uint32_t neo = kernel::R32(gs + 0x144);
    const bool lost = coop::Active() ? p2cam::MissionLost() : RF(neo + 0x3C0) <= 0.0f && RF(neo + 0x3C4) > 0.0f;
    if (static const char* kill = std::getenv("PON_MUSIC_TEST_KILL"); kill && g_state == State::Playing) {  // tests: Neo dies once
        static int frames = 0;
        static bool done = false;
        if (!done && ++frames > std::atoi(kill) * 30) done = true, WF(neo + 0x3C0, 0.0f), LOGR("music: TEST: Neo's health set to 0");
    }
    switch (g_state) {
    case State::Waiting:
        if (g_ended) { g_state = State::Done; break; }
        if (intro && !lost && !g_started_seen) {
            g_state = State::Playing, g_intro = true;
            if (!g_file.empty()) {
                cm::SetGain(Gain());
                cm::Play(kFadeIn, slot.intro, 0);
                LOGR("music: start %s, cutscene part from %.1f s, tick %llu", slot.file.c_str(), slot.intro, Tick());
            }
            break;
        }
        if ((slot.start.empty() || g_started_seen) && (g_play_frames >= 15 || opening) && !lost) {
            g_state = State::Playing;
            if (!g_file.empty()) {
                cm::SetGain(Gain());
                cm::Play(kFadeIn, slot.from, slot.through ? g_resume : 0);
                LOGR("music: start %s tick %llu", slot.file.c_str(), Tick());
            }
        }
        break;
    case State::Playing:
        cm::SetGain(Gain());
        if (g_intro && !lost && (g_hint_at ? g_hint_closed : g_play_frames >= 15)) {  // the cutscene is over: the fight part, looping from there
            g_intro = false;
            if (!g_file.empty()) cm::Stop(0.02f), cm::Play(kFadeIn, slot.from, 0);  // Play does nothing over a sounding track
            LOGR("music: %s: play begins, to %.1f s, tick %llu", slot.file.c_str(), slot.from, Tick());
        }
        if (g_ended) Silence(kFadeOut, "the end sequence"), g_state = State::Done, g_done_once[g_slot & 15] = true;
        else if (lost) Silence(kFadeOut * 2, "Neo is down"), g_state = State::Done;  // the retry sets the level up again
        break;
    default: break;
    }
}

// CIMS::updateVolume
X86_EXTERN_FUNC(__imp__sub_000C8018);
X86_FUNC(sub_000C8018) {
    const uint32_t self = ctx.ecx;
    if (Off() || !Ptr(self)) { __imp__sub_000C8018(ctx, base); return; }
    if (LogOn()) {
        static std::unordered_map<uint32_t, uint32_t> was;
        const uint32_t now = kernel::R32(self + 0x1C8) << 8 | (kernel::R32(self + 0x1C0) & 0xFF);
        auto [it, added] = was.try_emplace(self, now);
        if (added || (it->second >> 8) != (now >> 8))
            LOGR("music: game stream %08X style %d state %u own %.3f tick %llu", self, int(kernel::R32(self + 0x1C8)), kernel::R32(self + 0x1C0), RF(self + 0x1DC), Tick());
        it->second = now;
    }
    const float env = g_film_held ? 0.0f : cm::Envelope();
    if (env <= 0) { __imp__sub_000C8018(ctx, base); return; }  // no track of the player's sounding: untouched
    const float own = RF(self + 0x1DC);
    WF(self + 0x1DC, own * (1.0f - env));
    __imp__sub_000C8018(ctx, base);
    WF(self + 0x1DC, own);
    if (LogOn()) {
        static unsigned long long last = 0;
        if (Tick() - last >= 150) last = Tick(), LOGR("music: gain %.3f, game's stream own %.3f, sent x %.3f", Gain(), own, 1.0f - env);
    }
}

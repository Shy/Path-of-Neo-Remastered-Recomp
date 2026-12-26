// Above 30 fps only every (F/30)th frame runs the game's logic (hooks.cpp, 0x40D80), while the pad is read every frame and
// a "just pressed" edge lasts one read: a press first read on a frame without logic would never be seen. So the pad the
// game reads changes only on a read that the logic will see; a button that went down in between is held until then.
#include <algorithm>
#include <atomic>
#include <cstdlib>

#include "app/app.h"
#include "core/input.h"
#include "core/log.h"

namespace app {
namespace {
struct Held { bool init = false; uint32_t frame = ~0u; uint16_t buttons = 0; uint8_t analog[8] = {}; input::Pad out; };
std::atomic<bool> g_ticked{true}, g_next{true};
std::atomic<uint32_t> g_frame{0};  // frames decided so far
bool PadLog() {
    static const bool on = std::getenv("PON_PADLOG") != nullptr;
    return on;
}
int PadLogMax() {  // LOCAL (PON): PON_PADLOG_N = lines (default 400), for long frame-rate tests (fr60)
    static const int n = std::getenv("PON_PADLOG_N") ? std::atoi(std::getenv("PON_PADLOG_N")) : 400;
    return n;
}
}  // namespace

void NoteFrameTick(bool ticked, bool next_ticks) {
    g_ticked = ticked;
    g_next = next_ticks;  // hooks.cpp passes false above 30 fps: SetNextTick (frame end) decides the next frame
    g_frame.fetch_add(1, std::memory_order_relaxed);
    if (ticked) g_game_ticks.fetch_add(1, std::memory_order_relaxed);
    static int n = 0;
    if (PadLog() && n < PadLogMax()) n++, LOGI("padlog: frame tick %d next %d", ticked, next_ticks);
}

// LOCAL (PON) fr60, BUG-23/24: the tick decision of the next frame is known exactly at this frame's end (hooks.cpp: credit and
// the blanks this frame took), before the next frame polls the pad. The old guess in the tick hook assumed 2 blanks a
// frame; when frames were late (a 144 cap running at 70 fps) most ticks were not predicted, a press was shown only every
// 2-4 ticks, and a quick release between two taps was merged away (9 and 10 of 14 X taps reached the logic).
void SetNextTick(bool next_ticks) { g_next = next_ticks; }

void LatchPad(int port, input::Pad& p) {
    // LOCAL (PON) agent/controls2: the launcher (before the game, or F1 over it) reads the raw pad. Its reads come with no
    // game frames, so the latch below exposed the first state it saw and then held it for good: above 30 fps (smooth_60,
    // no frame generation) the launcher saw a pad frozen at rest, and its polls of port 1 also used up the held state.
    // PON_LATCH_LAUNCHER=1: the old behaviour (A/B test only).
    static const bool old_launcher = std::getenv("PON_LATCH_LAUNCHER") != nullptr;
    if (input::Raw() && !old_launcher) return;
    SmoothNotePoll();  // LOCAL (PON) agent/smooth: pacing log, when the frame read the pad
    static int n = 0;
    if (PadLog() && n < PadLogMax()) n++, LOGI("padlog: poll port %d buttons %04x a %d x %d lb %d", port, p.buttons, p.analog[0], p.analog[2], p.analog[5]);  // LOCAL (PON): x / white (fr60)
    if (port < 0 || port > 3 || GameFps() <= 30.0) return;
    // padlog order is "poll, frame tick": the frame's pad poll comes BEFORE its tick decision (0x40D80), so the frame that
    // reads the pad is the one the previous decision called "next". The game makes its "just pressed" edges per poll, so a
    // new state must first be seen on a poll of a ticking frame, or the edge is gone before a tick runs. One new state per
    // frame at most: the title also polls all four ports four times a second, and those must not use up a press.
    // PON_PAD_PREV=1: the old reading (the previous frame ticked).
    static const bool prev = std::getenv("PON_PAD_PREV") != nullptr;
    static Held h[4];
    Held& s = h[port];
    // what went down or moved since the last exposed state is kept until a tick can see it
    s.buttons |= p.buttons;
    for (int i = 0; i < 8; i++) s.analog[i] = std::max(s.analog[i], p.analog[i]);
    if (!s.init) { s.init = true; s.out = p; s.buttons = p.buttons; for (int i = 0; i < 8; i++) s.analog[i] = p.analog[i]; }
    const uint32_t frame = g_frame.load();
    if ((prev ? g_ticked.load() : g_next.load()) && s.frame != frame) {
        s.frame = frame;
        input::Pad o = p;
        o.buttons = uint16_t(s.buttons);
        std::copy(s.analog, s.analog + 8, o.analog);
        s.out = o;
        static int m = 0;  // LOCAL (PON): fr60, what the game is given
        if (PadLog() && m < PadLogMax()) m++, LOGI("padlog: expose port %d x %d lb %d a %d frame %u", port, o.analog[2], o.analog[5], o.analog[0], frame);
        s.buttons = p.buttons;
        std::copy(p.analog, p.analog + 8, s.analog);
    }
    p = s.out;
}

}  // namespace app

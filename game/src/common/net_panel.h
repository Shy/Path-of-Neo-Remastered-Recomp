// LOCAL (PON) overlay: the numbers of the online co-op panel (bottom left of the picture). netplay.cpp fills them,
// net_overlay.cpp draws them (render thread).
#pragma once
#include <cstdint>

namespace pon_net {

struct Panel {
    bool host = false, connected = false, peer_gone = false, mismatch = false, peer_paused = false;
    bool delay_auto = true;
    double together_s = 0;                                  // since the first frame both played
    double rtt_ms = -1, jitter_ms = 0, loss_in = 0, loss_out = 0;  // loss: %
    double ahead = 0;                                       // frames this game is ahead of the other (estimate)
    double waiting_s = 0;                                   // > 0: waiting for the other's input right now
    uint32_t delay = 0;
    uint64_t waits = 0, wait_ms = 0, checks_ok = 0, desyncs = 0;
};

bool PanelNow(Panel& p);  // false: no online session (single player: nothing is drawn)

}  // namespace pon_net

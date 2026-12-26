// LOCAL (PON) agent/netdc: the online co-op message on the picture ("Connection lost, waiting...", "Out of sync", ...).
// The text comes from src/game/netplay.cpp (pon_net::OverlayNow); drawn top centre by the render thread inside the host's
// ImGui frame (game_info.cpp kGame.ui). The game keeps being drawn while it waits (held frames), so this stays live.
// LOCAL (PON) overlay: and the connection panel bottom left, as in the user's Shinobi port (ps2xDrawLockstepPanel): who /
// how long, ping + jitter + loss, input delay + waits, the keys, the sync check. Lines are kept short: at 16:9 the panel
// stays left of the game's message box (it starts a quarter of the way across). coop_stats = false (Multiplayer page, H
// menu, Shift+F4): only what needs the player's attention. Nothing at all in single player.
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include <imgui.h>

#include "app/coop_settings.h"
#include "common/net_panel.h"

namespace pon_net { bool OverlayNow(std::string& title, std::string& text, int& kind); }

namespace {

void DrawPanel() {
    pon_net::Panel st;
    if (!pon_net::PanelNow(st)) return;
    const bool full = app::coop::Get().stats;
    const ImU32 white = IM_COL32(235, 235, 240, 255), grey = IM_COL32(170, 170, 180, 255), good = IM_COL32(60, 255, 110, 255),
                fair = IM_COL32(255, 214, 92, 255), bad = IM_COL32(255, 80, 80, 255);
    std::vector<std::pair<std::string, ImU32>> lines;
    char b[192];
    const std::string& code = app::coop::SessionRoomCode();
    const bool live = st.connected && !st.peer_gone;
    static double gone_at = -1;  // the "player gone" lines stay 20 s, then the picture is a single player's again
    if (!st.peer_gone) gone_at = -1;
    else if (gone_at < 0) gone_at = ImGui::GetTime();
    else if (ImGui::GetTime() - gone_at > 20.0) return;
    if (full || !st.connected) {
        std::string state;
        if (st.peer_gone) state = "on your own now";
        else if (!st.connected) state = st.host ? "waiting for player 2" : "joining the host's game...";
        else {
            const long sec = long(st.together_s);
            if (sec >= 3600) std::snprintf(b, sizeof b, "%ld:%02ld:%02ld", sec / 3600, sec / 60 % 60, sec % 60);
            else std::snprintf(b, sizeof b, "%ld:%02ld", sec / 60, sec % 60);
            state = b;
        }
        std::snprintf(b, sizeof b, "ONLINE%s%s  %s  -  %s", code.empty() ? "" : "  room ", code.c_str(),
                      st.host ? "host" : "guest", state.c_str());
        lines.push_back({b, live ? white : fair});
    }
    if (live && full) {
        const double loss = std::max(st.loss_in, st.loss_out);
        if (st.rtt_ms >= 0) {
            std::snprintf(b, sizeof b, "ping %.0f ms  jitter %.0f  loss in %.0f%% out %.0f%%", st.rtt_ms, st.jitter_ms,
                          st.loss_in, st.loss_out);
            lines.push_back({b, (st.rtt_ms > 120 || loss > 5) ? bad : (st.rtt_ms > 60 || loss > 1) ? fair : good});
        }
        std::snprintf(b, sizeof b, "delay %u%s  waits %llu (%.1f s)  ahead %+ld", st.delay, st.delay_auto ? " (auto)" : "",
                      (unsigned long long)st.waits, st.wait_ms / 1000.0, std::lround(st.ahead));
        lines.push_back({b, st.waiting_s > 0 ? fair : grey});
        lines.push_back({"F1: menu / quit    Shift+F4: hide", grey});
    }
    if (st.peer_gone) {
        if (st.mismatch) std::snprintf(b, sizeof b, "Different game versions - playing on alone");
        else if (st.desyncs) std::snprintf(b, sizeof b, "OUT OF SYNC - online session ended, playing on alone");
        else std::snprintf(b, sizeof b, "%s - playing on alone", st.host ? "Player 2 is gone" : "The host is gone");
        lines.push_back({b, bad});
    } else {
        if (st.peer_paused) lines.push_back({st.host ? "Player 2 paused the game" : "The host paused the game", fair});
        else if (st.connected && st.waiting_s >= 0.3) {
            std::snprintf(b, sizeof b, "Waiting for the other player...  %.1f s", st.waiting_s);
            lines.push_back({b, fair});
        }
        if (st.desyncs) {  // only a test run (--net-keep-going) stays in a session that split
            std::snprintf(b, sizeof b, "OUT OF SYNC  (%llu of %llu checks)", (unsigned long long)st.desyncs,
                          (unsigned long long)(st.desyncs + st.checks_ok));
            lines.push_back({b, bad});
        } else if (full && st.connected) {
            std::snprintf(b, sizeof b, "in sync  (%llu checks)", (unsigned long long)st.checks_ok);
            lines.push_back({b, good});
        }
    }
    if (lines.empty()) return;
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImFont* font = ImGui::GetFont();
    const float size = std::max(13.0f, float(int(ds.y / 70.0f)));
    const float line = size + size / 3, pad = size / 2, margin = std::max(8.0f, size / 2);
    float w = 0;
    for (const auto& l : lines) w = std::max(w, font->CalcTextSizeA(size, FLT_MAX, 0, l.first.c_str()).x);
    w += pad * 2;
    const float h = pad * 2 + line * float(lines.size()) - (line - size);
    const float x = margin, y = ds.y - margin - h;
    ImDrawList* dl = ImGui::GetBackgroundDrawList();  // over the game, under the menus
    dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h), IM_COL32(0, 0, 0, 140));
    for (size_t i = 0; i < lines.size(); i++)
        dl->AddText(font, size, ImVec2(x + pad, y + pad + line * float(i)), lines[i].second, lines[i].first.c_str());
}

}  // namespace

void PonNetUi() {
    DrawPanel();
    std::string title, text;
    int kind = 0;
    if (!pon_net::OverlayNow(title, text, kind)) return;
    ImGuiIO& io = ImGui::GetIO();
    const float h = io.DisplaySize.y;
    const float scale = std::max(0.7f, h / 1080.0f * 1.9f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_AlwaysAutoResize;
    const ImVec4 colour = kind == 0 ? ImVec4(0.35f, 1.0f, 0.45f, 1) : kind == 1 ? ImVec4(1.0f, 0.8f, 0.3f, 1) : ImVec4(1.0f, 0.4f, 0.35f, 1);
    ImGui::SetNextWindowBgAlpha(0.82f);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, h * 0.12f), ImGuiCond_Always, ImVec2(0.5f, 0));
    ImGui::Begin("##pon_net_msg", nullptr, flags);
    ImGui::SetWindowFontScale(scale);
    ImGui::TextColored(colour, "%s", title.c_str());
    if (!text.empty()) {
        ImGui::SetWindowFontScale(scale * 0.75f);
        ImGui::PushTextWrapPos(io.DisplaySize.x * 0.6f);
        ImGui::TextColored(ImVec4(0.9f, 0.9f, 0.9f, 1), "%s", text.c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::End();
}

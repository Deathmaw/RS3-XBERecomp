// The team panel on a wide frame (GameInfo::canvas_place, Settings::team_panel; user, 2026-12-10).
//
// In a Custom Mission (and wherever the team is shown) the bottom middle has the team panel: a frame (one split draw
// with the player's status panel, 4:3 clip -0.514..0.327 x, -0.848..-0.598 y) holding "FOLLOWING", the team's health
// bars and names (their own draws). At 4:3 the frame's bottom left runs under the player's panel, a lip joining the two
// (as on the Xbox). On a wide frame the player's panel goes to the left edge and the team panel cannot be both centred
// and joined: stretched to stay joined it made a long empty band (user screenshots, 16:9 and 21:9). So a choice:
// - Centred: everything stays in the middle; the frame drawn with two like ends (its left half the mirror of its
//   right, key_icons.cpp MirrorFrame), so the lip is gone
// - Joined: the frame and everything inside it go left with the player's panel, as one block. The icon above the
//   frame (not part of the panel; user) stays centred
#include <chrono>
#include <cstdint>

#include "app/app.h"

namespace {

// 4:3 clip space (y up), F9 2d trace in Alpines (2026-12-10)
constexpr float kX0 = -0.53f, kX1 = 0.34f;  // the frame, a little wider
constexpr float kY0 = -0.86f, kY1 = -0.58f;  // its bottom to its top: the icon above (-0.615..-0.44, middle -0.53) out
constexpr float kFrameBottom = -0.8f;         // a split piece reaching below this in the zone: the frame

int64_t Now() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int64_t g_frame_seen = -1000000;  // when the frame was last drawn: the zone is the team panel only while it is

bool InZone(const float b[4]) {
    float mx = (b[0] + b[2]) * 0.5f, my = (b[1] + b[3]) * 0.5f;
    return mx >= kX0 && mx <= kX1 && my >= kY0 && my <= kY1;
}

}  // namespace

int TeamPanelPlace(const float box[4], float* x) {
    if (!InZone(box)) return app::kPlaceNone;
    int64_t now = Now();
    if (x && box[1] < kFrameBottom) g_frame_seen = now;  // a piece of the frame's split draw, down at its bottom
    if (now - g_frame_seen > 250) return app::kPlaceNone;        // no team panel: other things there keep the rules
    if (app::Get().team_panel == app::kTeamJoined) return app::kPlaceLeft;
    // centred: left to the rules; the frame's lip is drawn away instead (key_icons.cpp MirrorFrame, @kbplaywide and
    // @padwide); the player's own health bar, in this draw too, goes left with the panel it sits on
    return app::kPlaceNone;
}


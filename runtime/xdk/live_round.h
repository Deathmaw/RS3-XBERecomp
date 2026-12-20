#pragma once

#include <chrono>
#include <cstring>
#include <cwchar>
#include "app/app.h"
#include "core/log.h"
#include "xdk/hle.h"
#include "xdk/live_relay.h"

namespace live {
// The title submits kills and deaths separately from its replicated
// scoreboard. The winner update can arrive after the stat write on a client.
template<auto Offset, auto Readable>
struct RoundResult {
    uint64_t room = 0, generation = 0;
    std::chrono::steady_clock::time_point until{}, next{};
    std::future<live::MatchReply> pending;
    uint32_t submitted = 0;
    bool teamResult = false;
    // Team rounds use the result message and team score in GameReplicationInfo.
    // TeamID 2 (green) and 3 (red) correspond to score slots 0 and 1.
    bool TeamResult(uint8_t* base, uint32_t controller, uint32_t info) {
        auto at = Offset(base, controller, "GameReplicationInfo");
        if (!at || !Readable(controller, at + 4)) return false;
        auto game = X86_MEM32(controller + at);
        if (!game || !info) return false;
        auto message = Offset(base, game, "m_strGameResultMsg");
        auto score = Offset(base, game, "m_aTeamScore");
        auto team = Offset(base, info, "TeamID");
        if (!message || !score || !team || !Readable(game, message + 8) ||
            !Readable(game, score + 8) || !Readable(info, team + 4)) return false;
        auto result = X86_MEM32(game + message);
        auto length = X86_MEM32(game + message + 4);
        if (length < 2 || length > 64 || !Readable(result, 2 * length)) return false;
        auto matches = [&](const wchar_t* label) {
            return length == std::wcslen(label) + 1 && !std::memcmp(base + result, label, length * 2);
        };
        unsigned winner = matches(L"GreenTeamWonRound") ? 2 : matches(L"RedTeamWonRound") ? 3 : 0;
        if (!winner) return false;
        auto green = X86_MEM32(game + score), red = X86_MEM32(game + score + 4);
        teamResult = true;
        if (submitted || X86_MEM32(info + team) != winner || green > 10000 || red > 10000 ||
            !(winner == 2 ? green : red)) return true;
        uint32_t round = green + red;
        std::string body(reinterpret_cast<const char*>(&room), 8);
        body.append(reinterpret_cast<const char*>(&round), 4);
        pending = live::CommunityRequest(L"team-win", std::move(body));
        submitted = round;
        return true;
    }

    void Poll(uint8_t* base, uint32_t controller) {
        using namespace std::chrono;
        if (!room) return;
        auto now = steady_clock::now();
        if (now > until) { room = 0; return; }
        if (now < next) return;
        next = now + milliseconds(250);
        if (live::Current().generation != generation || xnet::LiveRoom() != room) {
            room = 0;
            return;
        }
        if (pending.valid()) {
            if (pending.wait_for(seconds(0)) != std::future_status::ready) return;
            auto result = pending.get();
            LOGR("Live statistics: %s %u, status %u", teamResult ? "team victory in round" : "rounds won",
                 submitted, result.status);
            if (result.status != 200) {
                submitted = 0;
                next = now + seconds(2);
                return;
            }
        }
        auto at = Offset(base, controller, "PlayerReplicationInfo");
        if (!at || !Readable(controller, at + 4)) return;
        auto info = X86_MEM32(controller + at);
        if (TeamResult(base, controller, info) || teamResult) return;
        auto offset = info ? Offset(base, info, "m_iRoundsWon") : 0;
        if (!offset || !Readable(info, offset + 4)) return;
        auto wins = X86_MEM32(info + offset);
        if (wins <= submitted || wins > 10000) return;
        std::string body(reinterpret_cast<const char*>(&room), 8);
        body.append(reinterpret_cast<const char*>(&wins), 4);
        pending = live::CommunityRequest(L"round-wins", std::move(body));
        submitted = wins;
    }

    void Watch() {
        *this = {};
        room = xnet::LiveRoom();
        generation = live::Current().generation;
        until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    }
};
} // namespace live

#pragma once
#include <cstdint>
#include <string>
#include <future>

namespace live {
struct Config {
    bool enabled = false;
    std::string gamertag;
    std::string server = "http://127.0.0.1:30741";
    bool guest = false;
    bool operator==(const Config&) const = default;
};
enum class Phase { Offline, Pending, SignedIn, Failed };
struct State {
    Config config;
    uint64_t generation = 0;
    bool profile_offline = false;
    Phase phase = Phase::Offline;
    uint64_t id = 0;
    std::string status = "Signed out";
};
struct MatchReply {
    unsigned status = 0;
    uint32_t address = 0; // network-order IPv4 of the account server
    uint16_t port = 0;
    std::string data;
};
std::future<MatchReply> MatchRequest(std::wstring action, std::string payload);
std::future<MatchReply> CommunityRequest(std::wstring action, std::string payload);
void SetOffline(bool offline);
void NativePresence(uint32_t flags);
State Current();
void Configure(const Config& config);
bool Valid(const Config& config);
void AutoSignIn();
void ReleaseGuest();
void SignIn(bool create, std::string password = {});
void SignOut(bool forget = false);
}

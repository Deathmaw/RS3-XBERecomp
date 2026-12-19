#pragma once
#include <cstdint>
#include <string>

namespace live {
struct Config {
    bool enabled = false;
    std::string gamertag;
    std::string server = "http://127.0.0.1:30741";
    bool operator==(const Config&) const = default;
};
enum class Phase { Offline, Pending, SignedIn, Failed };
struct State {
    Config config;
    Phase phase = Phase::Offline;
    uint64_t id = 0;
    std::string status = "Signed out";
};
State Current();
void Configure(const Config& config);
bool Valid(const Config& config);
void SignIn(bool create, std::string password = {});
void SignOut(bool forget = false);
}

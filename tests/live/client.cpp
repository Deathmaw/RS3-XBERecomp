// Use a disposable server, tag and Windows credential. Run create, resume, then forget.
#include "app/app.h"
#include <cassert>
#include <chrono>
#include <cstdio>
#include <random>
#include <thread>

const app::GameInfo app::kGame = {.title_id = 0x55530037};

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    app::Settings defaults;
    assert(defaults.live_direct && defaults.live_upnp);
    assert(defaults.live_account.enabled && defaults.live_account.guest);
    live::Config config{true, argv[2], "http://127.0.0.1:30742"};
    assert(live::Valid(config));
    assert(!live::Valid({true, "Guest", "http://example.com"}));
    assert(!live::Valid({true, "Guest", "http://127.0.0.1:30742@elsewhere"}));
    live::Configure(config);
    auto wait = [] {
        for (int i = 0; i < 400 && live::Current().phase == live::Phase::Pending; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        auto s = live::Current();
        std::puts(s.status.c_str());
        return s;
    };
    std::string mode = argv[1];
    if (mode == "forget") {
        live::SignOut(true);
        live::SignIn(false);
        assert(wait().phase == live::Phase::Failed);
        return 0;
    }
    if (mode == "guest") {
        config.guest = true;
        config.enabled = false;
        live::Configure(config);
        live::AutoSignIn();
        assert(live::Current().phase == live::Phase::Offline);
        config.enabled = true;
        live::Configure(config);
        live::AutoSignIn();
        assert(wait().phase == live::Phase::SignedIn);
        auto id = live::Current().id;
        live::AutoSignIn();
        assert(live::Current().id == id);
        live::ReleaseGuest();
        assert(live::Current().phase == live::Phase::Offline);
        live::AutoSignIn();
    } else if (mode == "create") {
        live::SignIn(false, "wrong password");
        assert(wait().phase == live::Phase::Failed);
        std::random_device r;
        live::SignIn(true, std::to_string(r()) + "-" + std::to_string(r()) + "-" + std::to_string(r()));
    } else if (mode == "resume") live::AutoSignIn();
    else return 2;
    auto s = wait();
    assert(s.phase == live::Phase::SignedIn && s.id);
    std::printf("Account %016llx\n", (unsigned long long)s.id);
    live::SignOut();
    assert(!live::Current().id);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
}

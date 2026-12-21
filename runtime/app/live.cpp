#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <windows.h>
#include <wincred.h>
#include <winhttp.h>
#include <cctype>
#include <condition_variable>
#include <charconv>
#include <chrono>
#include <mutex>
#include <thread>
#include "app/app.h"
#include "app/live.h"

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "advapi32.lib")

namespace live {
namespace {
struct Account {
    std::mutex lock;
    std::condition_variable changed;
    State state;
    uint64_t generation = 0;
    std::string session;
    bool offline = false;
    uint32_t flags = 0; // private until the title reports its profile preference
    unsigned presence = 0, guestLogouts = 0;
};
// Workers only touch this process-lifetime state, never guest memory.
Account& Store() { static auto* store = new Account; return *store; }

struct Endpoint {
    std::wstring host;
    INTERNET_PORT port = 0;
    bool secure = false;
};
bool Parse(const std::string& url, Endpoint& out) {
    out.secure = url.starts_with("https://");
    if (url.size() > 192 || (!out.secure && !url.starts_with("http://127.0.0.1:"))) return false;
    auto authority = url.substr(out.secure ? 8 : 7);
    auto sep = authority.find(':');
    auto name = authority.substr(0, sep);
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != std::string::npos)
        return false;
    out.host.assign(name.begin(), name.end());
    out.port = 443;
    if (sep != std::string::npos) {
        auto end = authority.data() + authority.size();
        auto r = std::from_chars(authority.data() + sep + 1, end, out.port);
        if (r.ec != std::errc{} || r.ptr != end || !out.port) return false;
    }
    return true;
}

std::wstring Key(const Config& c) {
    std::string key = "RS3Community/" + c.server + "/" + c.gamertag;
    return {key.begin(), key.end()};
}
bool Remember(const Config& c, std::string& secret) {
    auto target = Key(c);
    CREDENTIALW cred{};
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = target.data();
    cred.CredentialBlob = reinterpret_cast<BYTE*>(secret.data());
    cred.CredentialBlobSize = DWORD(secret.size());
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
    return CredWriteW(&cred, 0) != 0;
}
std::string Recall(const Config& c) {
    PCREDENTIALW cred{};
    if (!CredReadW(Key(c).c_str(), CRED_TYPE_GENERIC, 0, &cred)) return {};
    std::string result(reinterpret_cast<char*>(cred->CredentialBlob), cred->CredentialBlobSize);
    SecureZeroMemory(cred->CredentialBlob, cred->CredentialBlobSize);
    CredFree(cred);
    return result;
}

struct Handle {
    HINTERNET h;
    ~Handle() { if (h) WinHttpCloseHandle(h); }
};
DWORD Post(const Config& c, const wchar_t* path, std::string& body, std::string& response, MatchReply* endpoint = nullptr) {
    Endpoint ep;
    if (!Parse(c.server, ep)) return 0;
    Handle session{WinHttpOpen(L"RS3Community/1", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0)};
    if (!session.h || !WinHttpSetTimeouts(session.h, 4000, 4000, 4000, 6000)) return 0;
    Handle server{WinHttpConnect(session.h, ep.host.c_str(), ep.port, 0)};
    if (!server.h) return 0;
    Handle req{WinHttpOpenRequest(server.h, L"POST", path, nullptr, nullptr, nullptr, ep.secure ? WINHTTP_FLAG_SECURE : 0)};
    DWORD disable = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    if (!req.h || !WinHttpSetOption(req.h, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof disable) ||
        !WinHttpSendRequest(req.h, nullptr, 0, body.data(), DWORD(body.size()), DWORD(body.size()), 0) ||
        !WinHttpReceiveResponse(req.h, nullptr)) return 0;
    if (endpoint) {
        WINHTTP_CONNECTION_INFO info{};
        info.cbSize = sizeof info;
        DWORD length = sizeof info;
        if (WinHttpQueryOption(req.h, WINHTTP_OPTION_CONNECTION_INFO, &info, &length) &&
            info.RemoteAddress.ss_family == AF_INET) {
            auto& address = reinterpret_cast<const sockaddr_in&>(info.RemoteAddress);
            endpoint->address = address.sin_addr.s_addr;
            endpoint->port = ep.port;
        }
    }
    DWORD code = 0, size = sizeof code;
    if (!WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &size, nullptr))
        return 0;
    char buf[128];
    DWORD n = 0;
    for (;;) {
        if (!WinHttpReadData(req.h, buf, sizeof buf, &n) || response.size() + n > 8192) return 0;
        if (!n) return code;
        response.append(buf, n);
    }
}

void Logout(Config c, std::string token) {
    if (token.empty()) return;
    if (c.guest) ++Store().guestLogouts;  // Caller holds the account lock.
    std::thread([c, token = std::move(token)]() mutable {
        std::string ignored;
        Post(c, L"/v1/logout", token, ignored);
        if (c.guest) {
            auto& a = Store();
            std::lock_guard guard(a.lock);
            --a.guestLogouts;
            a.changed.notify_all();
        }
    }).detach();
}

void Authenticate(Config c, uint64_t generation, bool create, std::string password) {
    auto& a = Store();
    if (!c.guest && !create && password.empty()) password = Recall(c);
    std::string body = c.guest ? c.gamertag : c.gamertag + "\n" + password, reply;
    DWORD code = c.guest ? Post(c, L"/v1/guest", body, reply) :
                 password.empty() ? 401 : Post(c, create ? L"/v1/register" : L"/v1/login", body, reply);
    SecureZeroMemory(body.data(), body.size());
    uint64_t id = 0;
    bool ok = code == 200 && reply.size() == 82 + c.gamertag.size() && reply[16] == ' ' && reply[81] == ' ' &&
              reply.substr(17, 64).find_first_not_of("0123456789abcdef") == std::string::npos &&
              _stricmp(reply.c_str() + 82, c.gamertag.c_str()) == 0;
    if (ok) {
        auto r = std::from_chars(reply.data(), reply.data() + 16, id, 16);
        ok = r.ec == std::errc{} && r.ptr == reply.data() + 16 && id;
    }
    std::unique_lock lock(a.lock);
    if (generation != a.generation) {
        SecureZeroMemory(password.data(), password.size());
        if (ok) Logout(c, reply.substr(17, 64));
        return;
    }
    auto& state = a.state;
    if (!ok) {
        SecureZeroMemory(password.data(), password.size());
        state.phase = Phase::Failed;
        state.status = !c.guest && password.empty() ? "Enter your community password in F10." :
            code == 409 ? "Gamertag taken. Sign in or choose another." :
            code == 401 ? "Incorrect gamertag or password." :
            code == 503 ? "Server busy. Try again." : "Cannot reach a compatible account server.";
        return;
    }
    bool saved = c.guest || Remember(c, password);
    SecureZeroMemory(password.data(), password.size());
    state.id = id;
    state.generation = generation;
    state.phase = Phase::SignedIn;
    state.status = (c.guest ? "Playing as guest " : "Signed in as ") + reply.substr(82) + (saved ? "" : " (password not saved)");
    a.session = reply.substr(17, 64);
    auto interval = std::chrono::seconds(c.guest ? 30 : 600);
    auto refresh = std::chrono::steady_clock::now() + interval;
    while (generation == a.generation) {
        auto token = a.session;
        auto version = a.presence;
        std::string update = token + (a.offline || !(a.flags & 1) ? "offline" :
                                      (a.flags & 2) ? "playing" : "online");
        lock.unlock();
        std::string ignored;
        Post(c, L"/v1/community/presence", update, ignored);
        lock.lock();
        a.changed.wait_for(lock, std::chrono::seconds(30), [&] {
            return generation != a.generation || version != a.presence;
        });
        if (generation != a.generation) break;
        if (std::chrono::steady_clock::now() < refresh) continue;
        refresh = std::chrono::steady_clock::now() + interval;
        lock.unlock();
        std::string result;
        DWORD rc = Post(c, L"/v1/refresh", token, result);
        lock.lock();
        if (generation == a.generation && (rc != 200 || result != "OK")) {
            state.id = 0;
            state.phase = Phase::Failed;
            state.status = "Session expired. Sign in again.";
            a.session.clear();
            break;
        }
    }
}
} // namespace

static std::future<MatchReply> ServiceRequest(std::wstring path, std::string payload) {
    auto& a = Store();
    std::lock_guard lock(a.lock);
    std::packaged_task<MatchReply()> request(
        [config = a.state.config, generation = a.generation, token = a.session,
         path = std::move(path), payload = std::move(payload)] {
            MatchReply result;
            if (token.empty()) return result;
            std::string body = token + payload;
            result.status = Post(config, path.c_str(), body, result.data, &result);
            SecureZeroMemory(body.data(), body.size());
            auto& account = Store();
            std::lock_guard guard(account.lock);
            if (account.generation != generation || account.state.phase != Phase::SignedIn)
                return MatchReply{};
            return result;
        });
    auto future = request.get_future();
    std::thread(std::move(request)).detach();
    return future;
}

std::future<MatchReply> MatchRequest(std::wstring action, std::string payload) {
    const auto prefix = app::kGame.title_id == 0x55530013 ? L"/v1/matches/rs3/" : L"/v1/matches/";
    return ServiceRequest(prefix + action, std::move(payload));
}

std::future<MatchReply> CommunityRequest(std::wstring action, std::string payload) {
    if (app::kGame.title_id == 0x55530013 &&
        (action == L"stat-read" || action == L"stat-write" || action == L"board" || action == L"stats" ||
         action == L"round-wins" || action == L"team-win" || action == L"record"))
        action = L"rs3/" + action;
    return ServiceRequest(L"/v1/community/" + action, std::move(payload));
}

void SetOffline(bool offline) {
    auto& a = Store();
    std::lock_guard lock(a.lock);
    if (offline == a.offline) return;
    a.offline = offline;
    ++a.presence;
    a.changed.notify_all();
}

void NativePresence(uint32_t flags) {
    auto& a = Store();
    std::lock_guard lock(a.lock);
    flags &= 3;
    if (a.flags == flags) return;
    a.flags = flags;
    a.state.profile_offline = !(flags & 1);
    ++a.presence;
    a.changed.notify_all();
}

bool Valid(const Config& c) {
    Endpoint ep;
    const auto& tag = c.gamertag;
    return tag.size() >= 3 && tag.size() <= 15 &&
        tag.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos &&
        std::isalpha(static_cast<unsigned char>(tag.front())) && Parse(c.server, ep);
}
State Current() {
    auto& a = Store();
    std::lock_guard lock(a.lock);
    return a.state;
}
void Configure(const Config& c) {
    auto& a = Store();
    std::lock_guard lock(a.lock);
    if (c == a.state.config) return;
    Logout(a.state.config, std::move(a.session));
    ++a.generation;
    a.changed.notify_all();
    a.flags = 0;
    a.state = State{c};
}
void AutoSignIn() {
    auto c = Current().config;
    if (c.enabled && Valid(c)) SignIn(false);
}

// Release the temporary name before the next process tries to reserve it.
void ReleaseGuest() {
    auto& a = Store();
    if (Current().config.guest) SignOut();
    std::unique_lock lock(a.lock);
    a.changed.wait_for(lock, std::chrono::seconds(2), [&] { return !a.guestLogouts; });
}

void SignIn(bool create, std::string password) {
    auto& a = Store();
    std::lock_guard lock(a.lock);
    auto& s = a.state;
    if (!s.config.enabled || s.phase == Phase::Pending || s.phase == Phase::SignedIn) return;
    // Count UTF-8 code points. Existing accounts may have a password
    // accepted by the earlier 10-byte minimum, so only enforce 10 on create.
    size_t characters = 0;
    for (unsigned char ch : password) characters += (ch & 0xC0) != 0x80;
    if (!Valid(s.config) || (s.config.guest && (create || !password.empty())) ||
        characters > 128 || (create && characters < 10)) {
        SecureZeroMemory(password.data(), password.size());
        s.phase = Phase::Failed;
        s.status = "Check server, gamertag and password length.";
        return;
    }
    s.phase = Phase::Pending;
    s.status = create ? "Creating account..." : "Signing in...";
    std::thread(Authenticate, s.config, ++a.generation, create, std::move(password)).detach();
}
void SignOut(bool forget) {
    auto& a = Store();
    std::lock_guard lock(a.lock);
    ++a.generation;
    a.changed.notify_all();
    auto& s = a.state;
    Logout(s.config, std::move(a.session));
    s.id = 0;
    a.flags = 0;
    s.profile_offline = false;
    s.phase = Phase::Offline;
    s.status = "Signed out";
    if (forget && !s.config.guest && Valid(s.config)) {
        if (CredDeleteW(Key(s.config).c_str(), CRED_TYPE_GENERIC, 0) || GetLastError() == ERROR_NOT_FOUND)
            s.status = "Saved password removed";
        else s.status = "Could not remove password";
    }
}
} // namespace live

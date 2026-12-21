#include <cassert>
#include "xdk/xnet.cpp"

// All tests run on loopback. Any attempt to contact the account service is a bug.
std::future<live::MatchReply> live::MatchRequest(std::wstring, std::string) {
    std::abort();
}
int instance = 0;
int app::Instance() { return instance; }
app::Settings& app::Get() { static Settings settings; return settings; }
std::recursive_mutex& app::UiLock() { static std::recursive_mutex lock; return lock; }
#ifdef TEST_ORIGINAL_RS3
constexpr uint32_t testTitle = 0x55530013;
#else
constexpr uint32_t testTitle = 0x55530037;
#endif
const app::GameInfo app::kGame = {.title_id = testTitle, .network_link = app::SystemLinkRequested()};

// Exercise the actual Winsock transport against a silent loopback peer.
// Keep the receive pump out of this deterministic clock test.
void TestDirect() {
    using namespace relay;
    WSADATA wsa{};
    assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    auto bindLocal = [](sockaddr_in& addr) {
        auto s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        assert(::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
        int len = sizeof addr;
        assert(!::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len));
        return s;
    };
    sockaddr_in local{}, peer{};
    auto game = bindLocal(local), remote = bindLocal(peer), server = bindLocal(route.server);
    route.id = 123;
    route.slot = 1;
    route.direct = true;
    route.key.fill(0x33);
    route.secret.fill(0xaa);
    Offer offer{2, {1}, peer.sin_addr.s_addr, ntohs(peer.sin_port)};
    Introduce({123, 0, 1, 1000, 1}, reinterpret_cast<uint8_t*>(&offer), sizeof offer);
    auto& path = route.paths[2][0];
    uint8_t buf[256]{};
    auto read = [&](SOCKET s) {
        assert(Wait(s, false, 1000));
        return ::recv(s, reinterpret_cast<char*>(buf), sizeof buf, 0);
    };
    auto send = [&] { assert(Forward(game, 1000, 2, buf, 1) == 1); };
    send();
    assert(read(server) == 37);
    path.attempts = 9;
    Maintain(game, 1000, GetTickCount64());
    assert(read(remote) == 36);
    Header reply{123, uint8_t(2 | ack), 1, 1000, 1};
    std::memcpy(buf, &reply, 20);
    std::memcpy(buf + 20, &path.sent, 8);
    assert(Mac('D', buf, 28, buf + 28, path.key.data()));
    buf[30] ^= 1;
    assert(Decode(game, buf, 44, peer, 1000) < 0 && !path.until);
    buf[30] ^= 1;
    assert(Decode(game, buf, 44, peer, 1000) < 0 && path.until && path.next < path.until);
    send();
    assert(read(remote) == 37);
    Maintain(game, 1000, path.until + 1);
    assert(!path.until);
    send();
    assert(read(server) == 37);
    // Ignore a stale introduction after revocation, then accept a new
    // admission on the same slot. A lease must expire even with fresh ACKs.
    Offer revoked{2};
    Introduce({123, 0, 1, 1000, 2}, reinterpret_cast<uint8_t*>(&revoked), sizeof revoked);
    Introduce({123, 0, 1, 1000, 1}, reinterpret_cast<uint8_t*>(&offer), sizeof offer);
    assert(!path.expires);
    offer.nonce[0] = 2;
    Introduce({123, 0, 1, 1000, 3}, reinterpret_cast<uint8_t*>(&offer), sizeof offer);
    assert(path.expires);
    path.until = path.expires + 500;
    Maintain(game, 1000, path.expires);
    assert(!path.until);
    send();
    assert(read(server) == 37);
    Reset();
    ::closesocket(server);
    ::closesocket(remote);
    ::closesocket(game);
    WSACleanup();
    std::puts("PASS: Live relay, authenticated direct UDP and timeout fallback");
}

// Exercise the actual COM argument layout without changing a real router.
struct TestGateway {
    std::wstring owner;
    unsigned added = 0, removed = 0;
    bool permanent = false, offline = false;

    HRESULT InvokeAction(BSTR action, VARIANT args, VARIANT* out, VARIANT*) {
        if (offline) return E_FAIL;
        auto field = [&](LONG i) {
            live_upnp::Value v;
            assert(SUCCEEDED(SafeArrayGetElement(args.parray, &i, &v)));
            assert(SUCCEEDED(VariantChangeType(&v, &v, 0, VT_BSTR)));
            return std::wstring(v.bstrVal);
        };
        assert(field(0).empty() && field(1) == L"1000" && field(2) == L"UDP");
        if (!wcscmp(action, L"AddPortMapping")) {
            assert(field(3) == L"1000" && field(4) == L"192.168.1.5" && field(7) == L"120");
            owner = field(6);
            ++added;
        } else if (!wcscmp(action, L"DeletePortMapping")) {
            assert(owner == L"RS3-test");
            owner.clear();
            ++removed;
        } else {
            assert(!wcscmp(action, L"GetSpecificPortMappingEntry"));
            if (owner.empty()) return UPNP_E_ACTION_SPECIFIC_BASE + 114;
            VariantClear(out);
            out->vt = VT_ARRAY | VT_VARIANT;
            out->parray = SafeArrayCreateVector(VT_VARIANT, 0, 5);
            const wchar_t* fields[] = {L"1000", L"192.168.1.5", L"1", owner.c_str(), permanent ? L"0" : L"119"};
            for (LONG i = 0; i < 5; ++i) {
                live_upnp::Value v;
                v.vt = VT_BSTR;
                v.bstrVal = SysAllocString(fields[i]);
                assert(SUCCEEDED(SafeArrayPutElement(out->parray, &i, &v)));
            }
        }
        return S_OK;
    }
};

void TestLeases() {
    TestGateway router;
    live_upnp::Mapping lease{L"1000", L"192.168.1.5", L"RS3-test"};
    assert(lease.Refresh(&router, false));
    assert(lease.Refresh(&router, true) && router.added == 2);
    lease.Remove(&router);
    assert(router.removed == 1 && router.owner.empty());
    router.permanent = true;
    assert(!lease.Refresh(&router, false) && router.removed == 2);
    router.owner = L"Other";
    assert(!lease.Refresh(&router, false) && !lease.Refresh(&router, true));
    lease.Remove(&router);
    router.offline = true;
    assert(!lease.Refresh(&router, false));
    assert(router.removed == 2 && router.added == 3);
    puts("PASS: UPnP lease renewal, cleanup, permanent refusal and foreign ownership");
}

int main() {
    TestLeases();
    TestDirect();
    app::Get().join_ip = "203.0.113.1";
    assert(JoinAddress() == 0);
    sockaddr_in outside{};
    outside.sin_family = AF_INET;
    outside.sin_addr.s_addr = htonl(0xcb007101);
    assert(SendOnce(INVALID_SOCKET, nullptr, 0, &outside) == SOCKET_ERROR);
    assert(WSAGetLastError() == WSAEACCES);
    app::Get().join_ip = "192.168.1.10";
    assert(JoinAddress() == htonl(0xc0a8010a));
    app::Get().join_ip.clear();
    assert(test_XNetGetEthernetLinkStatus({}) == (app::SystemLinkRequested() ? kLinkUp : 0));
    _putenv_s("RS3_SYSTEM_LINK", "0");
    assert(!app::SystemLinkRequested());
    _putenv_s("RS3_SYSTEM_LINK", "1");
    assert(app::SystemLinkRequested());
    _putenv_s("RS3_SYSTEM_LINK", "");
    instance = 1;
    assert(app::SystemLinkRequested());
    assert(test_XNetGetTitleXnAddr({64}) == kXnAddrEthernet);
    assert(R32(64) == htonl(0x7f000001));

    // A second peer on the same ephemeral port, using plain Winsock as a reference.
    SOCKET peer = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7f000002);
    int size = sizeof(addr);
    assert(::bind(peer, reinterpret_cast<sockaddr*>(&addr), size) == 0);
    assert(::getsockname(peer, reinterpret_cast<sockaddr*>(&addr), &size) == 0);
    auto sock = test_socket({AF_INET, SOCK_DGRAM, IPPROTO_UDP});
    auto& dest = kernel::G<sockaddr_in>(128);
    dest = addr;
    dest.sin_addr.s_addr = INADDR_ANY;
    assert(test_bind({sock, 128, sizeof(dest)}) == 0);
    // Count this ephemeral test socket as gameplay without claiming port 1000.
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_sockets.at(sock).port = htons(1000);
    }
    dest.sin_addr.s_addr = INADDR_BROADCAST;
    W32(160, 42);
    app::Get().join_ip = "127.0.0.2";  // should receive only one copy
    assert(test_sendto({sock, 160, 4, 0, 128, sizeof(dest)}) == 4);
    sockaddr_in source{};
    uint32_t data = 0;
    assert(Wait(peer, false, 1500));
    assert(::recvfrom(peer, reinterpret_cast<char*>(&data), 4, 0, reinterpret_cast<sockaddr*>(&source), &size) == 4);
    assert(data == 42 && source.sin_addr.s_addr == R32(64) && source.sin_port == addr.sin_port);
    assert(!Wait(peer, false, 100));
    ++data;
    assert(::sendto(peer, reinterpret_cast<char*>(&data), 4, 0, reinterpret_cast<sockaddr*>(&source), size) == 4);
    assert(Wait(Find(sock).s, false, 1500));
    assert(test_recvfrom({sock, 160, 4, 0, 192, 224}) == 4);
    assert(R32(160) == 43 && kernel::G<sockaddr_in>(192).sin_addr.s_addr == addr.sin_addr.s_addr);
    assert(Find(sock).tx.packets == 1 && Find(sock).rx.bytes == 4);
    xnet::ReportTraffic(5.0, 30.0);
    assert(Find(sock).tx.packets == 0 && Find(sock).rx.bytes == 0);
    Traffic timing{};
    timing.Record(SOCKET_ERROR, WSAEWOULDBLOCK);
    assert(timing.errors == 0);
    timing.Record(SOCKET_ERROR, WSAENETDOWN);
    assert(timing.errors == 1);
    // Exercise the LAN send path without transmitting a test packet off this PC.
    app::Get().join_ip.clear();
    g_instance = 0;
    g_broadcast = addr.sin_addr.s_addr;
    assert(test_sendto({sock, 160, 4, 0, 128, sizeof(dest)}) == 4);
    assert(Wait(peer, false, 1500));
    assert(::recvfrom(peer, reinterpret_cast<char*>(&data), 4, 0, reinterpret_cast<sockaddr*>(&source), &size) == 4);
    assert(data == 43 && source.sin_addr.s_addr == R32(64));
    BOOL enabled = FALSE;
    int optlen = sizeof(enabled);
    assert(::getsockopt(Find(sock).s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<char*>(&enabled), &optlen) == 0);
    assert(enabled);
    assert(test_closesocket({sock}) == 0);
    ::closesocket(peer);
    std::puts("PASS: link selection, loopback broadcast and reply");
    std::fflush(stdout);
    std::_Exit(0); // the runtime's detached receive pump runs for the life of the process
}

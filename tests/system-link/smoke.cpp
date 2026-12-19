#include <cassert>
#include "xdk/xnet.cpp"

// This test is LAN only. Any attempt to contact the account service is a bug.
std::future<live::MatchReply> live::MatchRequest(std::wstring, std::string) {
    std::abort();
}
int instance = 0;
int app::Instance() { return instance; }
app::Settings& app::Get() { static Settings settings; return settings; }
std::recursive_mutex& app::UiLock() { static std::recursive_mutex lock; return lock; }
const app::GameInfo app::kGame = {.title_id = 0x55530037, .network_link = app::SystemLinkRequested()};

int main() {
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

// System link on host Winsock. The game reaches the network only through the XNet winsock thunks, replaced
// here. The title's XNet object stays null, so the XNet calls not replaced (Live QoS and the like) fail with
// WSANOTINITIALISED on their own, and the XOnline calls with XONLINE_E_NOT_INITIALIZED.
// Addresses: an XNADDR's ina is the peer's real IPv4, so secure addresses map to IPs one to one.
// With --instance N the game binds 127.0.0.N and a broadcast goes to the other loopback instances.
// Both Rainbow Six games restrict System Link to private addresses. For other titles with a public Join IP,
// the system link search's broadcasts also go to that address, and the host's
// broadcasts (a LAN discovery may answer every search with one, to 255.255.255.255) go to the public addresses
// that have reached it. With one peer (co-op) a LAN address in an XNADDR, which only means something on its
// owner's LAN, stands for the peer's public one: the join address on the client, the address its packets come
// from on the host. Ports a NAT rewrote are answered on the port the peer's packets came from.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <bcrypt.h>
#include "xdk/live_relay.h"
#pragma comment(lib, "bcrypt.lib")

#include <algorithm>
#include <array>
#include <random>

#include "app/app.h"
#include "xdk/hle.h"
#include "xdk/live_upnp.h"

using kernel::HostPtr;
using kernel::R32;
using kernel::W32;

namespace {

// XNADDR: ina, inaOnline, wPortOnline, abEnet[6], abOnline[20]
constexpr uint32_t kXnAddrSize = 0x24;
constexpr uint32_t kXnAddrEnet = 0x0A;
// WSAOVERLAPPED: Internal, InternalHigh, Offset, OffsetHigh, hEvent
constexpr uint32_t kOvlStatus = 0x00;
constexpr uint32_t kOvlBytes = 0x04;
constexpr uint32_t kOvlEvent = 0x10;
constexpr uint32_t kOvlPending = 0x103;
// XNDNS: iStatus, cina, aina[8]
constexpr uint32_t kXnDnsSize = 0x28;
// fd_set: fd_count, fd_array[64]
constexpr uint32_t kFdSetMax = 64;

constexpr uint32_t kSocketError = 0xFFFFFFFF;
constexpr uint32_t kLinkUp = 0x01 | 0x02 | 0x08;          // active, 100 Mbps, full duplex
constexpr uint32_t kXnAddrEthernet = 0x02 | 0x04;         // ethernet, static address
constexpr DWORD kUdpConnReset = 0x9800000C;  // SIO_UDP_CONNRESET: off, or a send to a closed port fails the next recv
constexpr int kLoopbackInstances = 8;

// Application-level UDP timing. A gap covers both network delivery and the
// game's polling cadence. Keep no packet contents or per-player identifiers.
struct Traffic {
    ULONGLONG last = 0;
    unsigned packets = 0, bytes = 0, longest = 0, gaps = 0, errors = 0;
    void Record(int size, int error = 0) {
        if (size < 0) {
            if (error != WSAEWOULDBLOCK) ++errors;
            return;
        }
        auto now = GetTickCount64();
        if (last) {
            unsigned gap = unsigned(now - last);
            longest = std::max(longest, gap);
            if (gap >= 100) ++gaps;
        }
        last = now;
        ++packets;
        bytes += unsigned(size);
    }
    void Reset() { *this = Traffic{last}; }
};

struct Socket {
    SOCKET s = INVALID_SOCKET;
    bool udp = false;
    bool nonblocking = false;  // the guest's FIONBIO; the host socket is always nonblocking
    uint16_t port = 0;         // bound, network order
    Traffic tx{}, rx{};
};

struct Span {
    uint32_t ptr, len;
};

// the byte count and flags pointers are only written when the call completes at once, as in Winsock:
// a title may pass its flags on the stack
struct PendingRecv {
    uint32_t sock, ovl, from, fromlen;
    std::vector<Span> spans;  // copied: the title's WSABUF array may live on its stack
};

std::mutex g_lock;
std::unordered_map<uint32_t, Socket> g_sockets;
uint32_t g_next_socket = 0x100;
std::vector<PendingRecv> g_pending;

std::once_flag g_init;
int g_instance = 0;
uint32_t g_local = 0;  // network order
uint32_t g_broadcast = INADDR_BROADCAST;
std::array<uint8_t, 8> g_kid{};
std::unordered_map<uint32_t, std::array<uint8_t, kXnAddrSize>> g_peers;

thread_local uint32_t t_error = 0;

std::atomic<uint32_t> g_remote{0};  // the last public address a packet came from
std::mutex g_nat_lock;
std::unordered_map<uint64_t, uint16_t> g_nat;  // (peer address, our port) -> the port its packets come from
std::vector<uint32_t> g_public;                // public addresses packets came from, the latest last
constexpr size_t kMaxPublic = 8;

std::string Ip(uint32_t a) {
    char s[32];
    std::snprintf(s, sizeof(s), "%u.%u.%u.%u", a & 0xFF, (a >> 8) & 0xFF, (a >> 16) & 0xFF, a >> 24);
    return s;
}
std::string Addr(const sockaddr_in& a) { return Ip(a.sin_addr.s_addr) + ":" + std::to_string(ntohs(a.sin_port)); }

bool Private(uint32_t a) {
    uint8_t b0 = a & 0xFF, b1 = (a >> 8) & 0xFF;
    return b0 == 10 || b0 == 127 || (b0 == 172 && (b1 & 0xF0) == 16) || (b0 == 192 && b1 == 168) ||
           (b0 == 169 && b1 == 254);
}

// Live uses virtual peers from the benchmarking range. These addresses never
// reach Winsock. Each bound game socket registers itself with the relay so
// that replies traverse the same NAT mapping. All state is under g_lock.
namespace relay {
constexpr size_t maxPayload = 4096, tagBytes = 16;
#pragma pack(push, 1)
struct Header {
    uint64_t id;
    uint8_t src, dst;
    uint16_t port;
    uint64_t seq;
};
struct Offer {
    uint8_t slot;
    std::array<uint8_t, 16> nonce;
    uint32_t ip;
    uint16_t port;
};
#pragma pack(pop)
static_assert(sizeof(Offer) == 23);
static_assert(sizeof(Header) == 20);
constexpr unsigned maxSlot = 17; // dedicated server plus up to 16 players

struct Path {
    sockaddr_in addr{};
    std::array<uint8_t, 32> key{};
    std::array<uint8_t, 16> nonce{};
    uint64_t offerSeq = 0, received = 0, next = 0, until = 0, expires = 0;
    uint64_t sent = 0, sentAt = 0, control = 0;
    unsigned attempts = 0;
    bool mapped = false;
};

struct Route {
    bool direct = false, upnp = false;
    std::array<uint8_t, 32> secret{};
    Path paths[maxSlot + 1][2]{};
    uint64_t id = 0, seq = 0, nextBeat = 0;
    uint8_t index = 0, slot = 0;
    sockaddr_in server{};
    std::future<live::MatchReply> grant;
    std::array<uint8_t, 32> key{};
    std::vector<uint8_t> first;
    uint64_t received[maxSlot + 1][2]{};
} route;
uint64_t listings[31]{};

bool Virtual(uint32_t ip) {
    return (ntohl(ip) >> 16) == 0xc612;
}
uint32_t Address(unsigned index, unsigned slot) {
    return htonl(0xc6120000u | index << 8 | slot);
}

void Reset() {
    live_upnp::Stop();
    SecureZeroMemory(route.key.data(), route.key.size());
    SecureZeroMemory(route.secret.data(), route.secret.size());
    SecureZeroMemory(route.paths, sizeof route.paths);
    route = {};
}
void Begin(uint64_t id, unsigned index) {
    Reset();
    route.id = id;
    route.index = uint8_t(index);
    route.direct = app::Get().live_direct;
    route.upnp = !index && !g_instance && app::Get().live_upnp;
    route.grant = live::MatchRequest(L"route", std::string(reinterpret_cast<char*>(&id), 8) +
                                              (route.direct ? "D1" : ""));
}

// The direction byte is included in the MAC but is not transmitted.
bool Mac(uint8_t direction, const uint8_t* data, size_t size, uint8_t* out, uint8_t* key = route.key.data()) {
    static BCRYPT_ALG_HANDLE alg = [] {
        BCRYPT_ALG_HANDLE h{};
        BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG);
        return h;
    }();
    if (!alg || size > maxPayload + sizeof(Header)) return false;
    uint8_t input[1 + sizeof(Header) + maxPayload];
    input[0] = direction;
    std::memcpy(input + 1, data, size);
    return BCryptHash(alg, key, 32, input, ULONG(size + 1), out, 32) >= 0;
}

// The service signs introductions with each recipient's relay key. A
// separate per-admission key authenticates direct traffic on both ports.
constexpr uint8_t probe = 0x40, ack = 0x80;

int Direct(SOCKET socket, Path& path, Header h, const uint8_t* data, size_t length) {
    uint8_t packet[sizeof(Header) + maxPayload + 32];
    std::memcpy(packet, &h, sizeof h);
    if (length) std::memcpy(packet + sizeof h, data, length);
    auto size = sizeof h + length;
    if (!Mac('D', packet, size, packet + size, path.key.data())) return SOCKET_ERROR;
    return ::sendto(socket, reinterpret_cast<const char*>(packet), int(size + tagBytes), 0,
                    reinterpret_cast<const sockaddr*>(&path.addr), sizeof(path.addr));
}

void Fallback(Path& path, unsigned slot, unsigned port) {
    if (path.until) LOGR("Live UDP: relay fallback slot %u port %u", slot, port);
    path.until = 0;
}

void Maintain(SOCKET socket, uint16_t port, uint64_t now) {
    for (uint8_t slot = 1; slot <= maxSlot; ++slot) {
        auto& path = route.paths[slot][port == 1010];
        if (!path.expires) continue;
        if (path.until && (now >= path.until || now >= path.expires)) Fallback(path, slot, port);
        if (now >= path.expires || now < path.next) continue;
        path.next = now + (path.until ? 500 : path.attempts < 8 ? 250 : 3000);
        if (++path.attempts == 8 && !path.until)
            LOGR("Live UDP: continuing on relay slot %u port %u", unsigned(slot), unsigned(port));
        path.sent = ++route.seq;
        path.sentAt = now;
        Header request{route.id, uint8_t(route.slot | probe), slot, port, path.sent};
        Direct(socket, path, request, nullptr, 0);
        if (!path.until && path.mapped && path.addr.sin_port != htons(port)) {
            auto observed = path.addr.sin_port;
            path.addr.sin_port = htons(port);
            Direct(socket, path, request, nullptr, 0);
            path.addr.sin_port = observed;
        }
    }
}

bool Verify(uint8_t direction, uint8_t* key, const uint8_t* data, size_t size) {
    uint8_t mac[32];
    if (!Mac(direction, data, size, mac, key)) return false;
    unsigned diff = 0;
    for (size_t i = 0; i < tagBytes; ++i) diff |= mac[i] ^ data[size + i];
    return !diff;
}

void Introduce(const Header& h, const uint8_t* data, size_t length) {
    if (!route.direct || length != sizeof(Offer)) return;
    Offer offer;
    std::memcpy(&offer, data, sizeof offer);
    uint8_t slot = offer.slot & 0x7f;
    if (!slot || slot > maxSlot || slot == route.slot || (slot != 1 && route.slot != 1)) return;
    auto& path = route.paths[slot][h.port == 1010];
    if (h.seq <= path.offerSeq) return;
    if (!offer.port || path.nonce != offer.nonce) {
        path = {};
        path.nonce = offer.nonce;
    }
    path.offerSeq = h.seq;
    path.mapped = slot == 1 && (offer.slot & 0x80);
    if (!offer.port || !offer.ip || (ntohl(offer.ip) >> 24) >= 224 ||
        (Private(offer.ip) && !Private(route.server.sin_addr.s_addr))) return;
    if (route.slot == 1) {
        if (!Mac('P', data, 17, path.key.data(), route.secret.data())) return;
    } else {
        path.key = route.secret;
    }
    auto now = GetTickCount64();
    if (now >= path.until || path.addr.sin_addr.s_addr != offer.ip) {
        path.addr.sin_family = AF_INET;
        path.addr.sin_addr.s_addr = offer.ip;
        path.addr.sin_port = htons(offer.port);
    }
    path.expires = now + 14000;
}

int Forward(SOCKET socket, uint16_t port, uint8_t target, const uint8_t* data, int length) {
    if ((port != 1000 && port != 1010) || unsigned(length) > maxPayload || !route.slot) {
        WSASetLastError(WSAEINVAL);
        return SOCKET_ERROR;
    }
    Header header{route.id, route.slot, target, port, ++route.seq};
    if (target && target <= maxSlot) {
        auto& path = route.paths[target][port == 1010];
        auto now = GetTickCount64();
        if (now < path.until && now < path.expires) {
            if (Direct(socket, path, header, data, length) >= 0) return length;
            Fallback(path, target, port);
        }
    }
    uint8_t packet[sizeof(Header) + maxPayload + 32];
    std::memcpy(packet, &header, sizeof header);
    if (length) std::memcpy(packet + sizeof header, data, length);
    auto size = sizeof header + length;
    if (!Mac('C', packet, size, packet + size)) {
        WSASetLastError(WSAEACCES);
        return SOCKET_ERROR;
    }
    int n = ::sendto(socket, reinterpret_cast<const char*>(packet), int(size + tagBytes), 0,
                     reinterpret_cast<const sockaddr*>(&route.server), sizeof(route.server));
    return n < 0 ? SOCKET_ERROR : length;
}

void Tick() {
    if (!route.id) return;
    if (route.grant.valid()) {
        if (route.grant.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        auto result = route.grant.get();
        if (route.direct && result.status == 400) {
            // Older relays accept only the original eight-byte request.
            route.direct = false;
            route.grant = live::MatchRequest(L"route", std::string(reinterpret_cast<char*>(&route.id), 8));
            return;
        }
        route.direct = route.direct && result.data.size() == 65;
        if (result.status != 200 || (!route.direct && result.data.size() != 33) || !result.address ||
            result.data[0] < 1 || unsigned(result.data[0]) > maxSlot || (result.data[0] == 1) != (route.index == 0)) {
            LOGR("Live relay: route unavailable (HTTP %u)", result.status);
            // Do not open another HTTP request on every game packet.
            // The game closes this socket before the next join attempt.
            route.first.clear();
            return;
        }
        route.server.sin_family = AF_INET;
        route.server.sin_addr.s_addr = result.address;
        route.server.sin_port = htons(result.port);
        route.slot = uint8_t(result.data[0]);
        std::memcpy(route.key.data(), result.data.data() + 1, 32);
        if (route.direct) std::memcpy(route.secret.data(), result.data.data() + 33, 32);
        SecureZeroMemory(result.data.data(), result.data.size());
        if (route.direct && route.upnp && Private(g_local) && (g_local & 255) != 127) {
            unsigned ports = 0;
            for (auto& [handle, socket] : g_sockets) {
                if (socket.udp && socket.port == htons(1000)) ports |= 1;
                if (socket.udp && socket.port == htons(1010)) ports |= 2;
            }
            if (ports) live_upnp::Start(Ip(g_local), ports);
        }
        LOGR("Live relay: registered slot %u", unsigned(route.slot));
    }
    if (!route.slot) return;
    auto now = GetTickCount64();
    bool beat = now >= route.nextBeat;
    if (beat) route.nextBeat = now + 4000;
    for (auto& [handle, socket] : g_sockets) {
        auto port = ntohs(socket.port);
        if (!socket.udp || (port != 1000 && port != 1010)) continue;
        if (route.direct) Maintain(socket.s, port, now);
        if (!beat) continue;
        constexpr uint8_t mapped[] = {'m','a','p'};
        bool upnp = route.upnp && (live_upnp::worker.mapped & (port == 1000 ? 1 : 2));
        Forward(socket.s, port, 0, mapped, upnp ? sizeof mapped : 0);
        if (port == 1000 && !route.first.empty()) {
            Forward(socket.s, port, 1, route.first.data(), int(route.first.size()));
            route.first.clear();
        }
    }
}

int SendTo(SOCKET socket, const uint8_t* data, int len, const sockaddr_in& dest) {
    auto addr = ntohl(dest.sin_addr.s_addr);
    auto index = uint8_t(addr >> 8), target = uint8_t(addr);
    if (target == 1 && index && index <= 30 && listings[index] &&
        (!route.id || route.id != listings[index])) Begin(listings[index], index);
    if (route.id && route.index == index && target && target <= maxSlot && unsigned(len) <= maxPayload) {
        if (route.slot) return Forward(socket, ntohs(dest.sin_port), target, data, len);
        if (!route.grant.valid()) {
            WSASetLastError(WSAEHOSTUNREACH);
            return SOCKET_ERROR;
        }
        if (target == 1 && dest.sin_port == htons(1000) && route.first.empty())
            route.first.assign(data, data + len);
        return len;
    }
    WSASetLastError(WSAEACCES);
    return SOCKET_ERROR;
}

int Decode(SOCKET socket, uint8_t* data, int length, sockaddr_in& src, uint16_t port) {
    if (!route.slot || length < int(sizeof(Header) + tagBytes) ||
        length > int(sizeof(Header) + tagBytes + maxPayload)) return -1;
    Header h;
    std::memcpy(&h, data, sizeof h);
    if (h.id != route.id || h.dst != route.slot || h.port != port ||
        (port != 1000 && port != 1010)) return -1;
    auto size = length - tagBytes;
    bool server = src.sin_addr.s_addr == route.server.sin_addr.s_addr && src.sin_port == route.server.sin_port;
    if (server && !h.src) {
        if (Verify('S', route.key.data(), data, size))
            Introduce(h, data + sizeof h, size - sizeof h);
        return -1;
    }
    uint8_t kind = h.src & (probe | ack);
    h.src &= 0x3f;
    if (!h.src || h.src > maxSlot || h.src == route.slot || (route.slot != 1 && h.src != 1)) return -1;
    if (server) {
        auto& last = route.received[h.src][port == 1010];
        if (kind || h.seq <= last || !Verify('S', route.key.data(), data, size)) return -1;
        last = h.seq;
    } else {
        auto& path = route.paths[h.src][port == 1010];
        auto now = GetTickCount64();
        auto& last = kind ? path.control : path.received;
        if (now >= path.expires || src.sin_addr.s_addr != path.addr.sin_addr.s_addr ||
            h.seq <= last || !Verify('D', path.key.data(), data, size)) return -1;
        last = h.seq;
        if (kind == probe && size == sizeof h) {
            // A NAT can choose a different port for this destination.
            path.addr.sin_port = src.sin_port;
            Direct(socket, path, {route.id, uint8_t(route.slot | ack), h.src, port, ++route.seq},
                   reinterpret_cast<const uint8_t*>(&h.seq), sizeof h.seq);
            return -1;
        }
        if (kind == ack && size == sizeof h + 8 && path.sent && now - path.sentAt < 1500 &&
            !std::memcmp(data + sizeof h, &path.sent, 8)) {
            path.addr.sin_port = src.sin_port;
            if (!path.until) LOGR("Live UDP: direct slot %u port %u", unsigned(h.src), unsigned(port));
            // A successful slow retry must resume the fast keepalive cadence
            // before the direct deadline, even after a long map load.
            path.next = now + 500;
            path.until = now + 1800;
            path.sent = 0;
            return -1;
        }
        if (kind || path.addr.sin_port != src.sin_port) return -1;
    }
    src.sin_addr.s_addr = Address(route.index, h.src);
    src.sin_port = htons(port);
    std::memmove(data, data + sizeof h, size - sizeof h);
    return int(size - sizeof h);
}
} // namespace relay

bool LanOnly() { return app::kGame.title_id == 0x55530037 || app::kGame.title_id == 0x55530013; }

uint64_t NatKey(uint32_t address, uint16_t port) { return uint64_t(address) << 16 | port; }

// the F10 join address, resolved when it changes; 0 for none
uint32_t JoinAddress() {
    static std::mutex m;
    static std::string last;
    static uint32_t address = 0;
    std::string text;
    {
        std::lock_guard<std::recursive_mutex> ui(app::UiLock());
        text = app::Get().join_ip;
    }
    text.erase(0, text.find_first_not_of(" \t"));
    text.erase(text.find_last_not_of(" \t") + 1);
    std::lock_guard<std::mutex> lock(m);
    if (text == last) return address;
    last = text;
    address = 0;
    if (LanOnly()) {
        if (::inet_pton(AF_INET, text.c_str(), &address) != 1 || !Private(address)) address = 0;
        return address;
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    addrinfo* res = nullptr;
    if (!text.empty() && getaddrinfo(text.c_str(), nullptr, &hints, &res) == 0) {
        address = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr.s_addr;
        freeaddrinfo(res);
    }
    if (!text.empty()) LOGI("xnet: join %s -> %s", text.c_str(), address ? Ip(address).c_str() : "not found");
    return address;
}

uint32_t PrimaryAddress() {
    uint32_t addr = htonl(INADDR_LOOPBACK);
    SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(53);
    to.sin_addr.s_addr = htonl(0x08080808);  // no packet is sent: connect only picks the route
    sockaddr_in me{};
    int len = sizeof(me);
    if (s != INVALID_SOCKET && ::connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0 &&
        ::getsockname(s, reinterpret_cast<sockaddr*>(&me), &len) == 0 && me.sin_addr.s_addr)
        addr = me.sin_addr.s_addr;
    if (s != INVALID_SOCKET) ::closesocket(s);
    return addr;
}

// Send discovery through the same interface as the advertised XNADDR. A
// limited broadcast can take a VPN or virtual adapter on a multi-homed PC.
uint32_t LanBroadcast(uint32_t local) {
    SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return INADDR_BROADCAST;
    INTERFACE_INFO interfaces[64]{};
    DWORD bytes = 0;
    int rc = WSAIoctl(s, SIO_GET_INTERFACE_LIST, nullptr, 0, interfaces, sizeof(interfaces),
                      &bytes, nullptr, nullptr);
    ::closesocket(s);
    if (rc == 0) {
        for (size_t i = 0; i < bytes / sizeof(INTERFACE_INFO); ++i) {
            const auto& nic = interfaces[i];
            if (!(nic.iiFlags & IFF_UP) || !(nic.iiFlags & IFF_BROADCAST) ||
                (nic.iiFlags & IFF_LOOPBACK) || nic.iiAddress.AddressIn.sin_addr.s_addr != local) continue;
            uint32_t mask = nic.iiNetmask.AddressIn.sin_addr.s_addr;
            if (mask && ntohl(~mask) >= 3) return local | ~mask;
        }
    }
    return INADDR_BROADCAST;
}

void Pump();

void Init() {
    std::call_once(g_init, [] {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        g_instance = app::Instance();
        g_local = g_instance ? htonl(0x7F000000u | uint32_t(g_instance)) : PrimaryAddress();
        LOGR("xnet: %s address %s", g_instance ? "loopback instance" : "LAN", Ip(g_local).c_str());
        if (!g_instance && (app::kGame.network_link || (LanOnly() && app::Get().live_account.enabled))) {
            g_broadcast = LanBroadcast(g_local);
            LOGR("xnet: discovery broadcast %s", Ip(g_broadcast).c_str());
        }
        std::thread(Pump).detach();
    });
}

uint32_t Fail(int err) {
    t_error = uint32_t(err);
    return kSocketError;
}
int HostError() {
    int e = WSAGetLastError();
    return e == WSAECONNRESET ? WSAEWOULDBLOCK : e;  // a port unreachable reply from an earlier send
}

Socket Find(uint32_t sock) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = g_sockets.find(sock);
    return it == g_sockets.end() ? Socket{} : it->second;
}

sockaddr_in GuestAddr(uint32_t va) {
    sockaddr_in a{};
    std::memcpy(&a, HostPtr(va), sizeof(a));
    return a;
}

void Signal(uint32_t event) {
    if (!event) return;
    if (auto o = kernel::FromHandle(event)) kernel::SetEvent(*o);
}

bool Wait(SOCKET s, bool write, int ms) {
    fd_set f;
    FD_ZERO(&f);
    FD_SET(s, &f);
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    return ::select(0, write ? nullptr : &f, write ? &f : nullptr, nullptr, &tv) > 0;
}

std::vector<Span> Spans(uint32_t bufs, uint32_t count) {
    std::vector<Span> v;
    for (uint32_t i = 0; i < count; i++) v.push_back({R32(bufs + 8 * i + 4), R32(bufs + 8 * i)});
    return v;
}

// one datagram into guest buffers: bytes, or -1 with err
int Recv(uint32_t sock, SOCKET s, const std::vector<Span>& spans, uint32_t from, uint32_t fromlen, int& err) {
    thread_local std::vector<uint8_t> buf(65536);
    sockaddr_in src{};
    int sl = sizeof(src);
    int n = ::recvfrom(s, reinterpret_cast<char*>(buf.data()), int(buf.size()), 0, reinterpret_cast<sockaddr*>(&src), &sl);
    bool relayed = false;
    if (n >= 0 && relay::route.id && g_sockets.contains(sock)) {
        auto port = ntohs(g_sockets.at(sock).port);
        if (port == 1000 || port == 1010) {
            n = relay::Decode(s, buf.data(), n, src, port);
            if (n < 0) {
                err = WSAEWOULDBLOCK;
                return -1;
            }
            relayed = true;
        }
    }
    if (n >= 0 && !relayed && LanOnly() && !Private(src.sin_addr.s_addr)) {
        err = WSAEWOULDBLOCK;
        return -1;
    }
    if (n < 0) err = HostError();
    // Recv is called with g_lock held, including overlapped completions.
    if (auto it = g_sockets.find(sock); it != g_sockets.end() && it->second.port == htons(1000))
        it->second.rx.Record(n, n < 0 ? err : 0);
    if (n < 0) {
        if (err != WSAEWOULDBLOCK) LOG_FIRST(20, "xnet: recv %X failed (%d)", sock, err);
        return -1;
    }
    int done = 0;
    for (const Span& sp : spans) {
        int c = std::min<int>(n - done, int(sp.len));
        if (c <= 0) break;
        std::memcpy(HostPtr(sp.ptr), buf.data() + done, size_t(c));
        done += c;
    }
    if (done < n) LOG_FIRST(10, "xnet: %d byte datagram cut to %d", n, done);
    uint32_t peer = src.sin_addr.s_addr;
    if (!g_instance && ntohs(src.sin_port) == 1002 && peer != g_local) {
        static std::atomic<unsigned> received{0};
        unsigned count = ++received;
        if (count <= 8 || count % 60 == 0)
            LOGR("xnet: discovery RX #%u from %s (%d bytes)", count, Addr(src).c_str(), n);
    }
    if (!relayed && peer != g_local && !Private(peer)) {
        if (g_remote.exchange(peer) != peer) LOGI("xnet: peer %s", Addr(src).c_str());
        auto it = g_sockets.find(sock);
        std::lock_guard<std::mutex> lock(g_nat_lock);
        if (it != g_sockets.end() && it->second.port) g_nat[NatKey(peer, it->second.port)] = src.sin_port;
        std::erase(g_public, peer);
        g_public.push_back(peer);
        if (g_public.size() > kMaxPublic) g_public.erase(g_public.begin());
    }
    if (from) std::memcpy(HostPtr(from), &src, sizeof(src));
    if (fromlen) W32(fromlen, sizeof(src));
    return done;
}

int SendOnce(SOCKET s, const uint8_t* data, int len, const sockaddr_in* to) {
    if (!to) return ::send(s, reinterpret_cast<const char*>(data), len, 0);
    sockaddr_in d = *to;
    if (LanOnly() && d.sin_addr.s_addr != INADDR_BROADCAST && !Private(d.sin_addr.s_addr)) {
        WSASetLastError(WSAEACCES);
        return SOCKET_ERROR;
    }
    if (d.sin_addr.s_addr == INADDR_BROADCAST && !g_instance) {
        BOOL on = TRUE;
        if (::setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&on), sizeof(on)) != 0)
            return SOCKET_ERROR;
        std::vector<sockaddr_in> also;
        if (uint32_t join = JoinAddress()) {
            also.push_back(d);
            also.back().sin_addr.s_addr = join;
        }
        {
            std::lock_guard<std::mutex> lock(g_nat_lock);
            for (uint32_t peer : g_public) {
                also.push_back(d);
                also.back().sin_addr.s_addr = peer;
                if (auto it = g_nat.find(NatKey(peer, d.sin_port)); it != g_nat.end()) also.back().sin_port = it->second;
            }
        }
        for (const sockaddr_in& a : also)
            ::sendto(s, reinterpret_cast<const char*>(data), len, 0, reinterpret_cast<const sockaddr*>(&a), sizeof(a));
        d.sin_addr.s_addr = g_broadcast;
    } else if (d.sin_addr.s_addr != INADDR_BROADCAST) {
        std::lock_guard<std::mutex> lock(g_nat_lock);
        auto it = g_nat.find(NatKey(d.sin_addr.s_addr, d.sin_port));
        if (it != g_nat.end()) d.sin_port = it->second;
    }
    if (g_instance && d.sin_addr.s_addr == INADDR_BROADCAST) {
        for (int i = 1; i <= kLoopbackInstances; i++) {
            if (i == g_instance) continue;
            d.sin_addr.s_addr = htonl(0x7F000000u | uint32_t(i));
            ::sendto(s, reinterpret_cast<const char*>(data), len, 0, reinterpret_cast<sockaddr*>(&d), sizeof(d));
        }
        return len;
    }
    int sent = ::sendto(s, reinterpret_cast<const char*>(data), len, 0, reinterpret_cast<const sockaddr*>(&d), sizeof(d));
    if (!g_instance && ntohs(d.sin_port) == 1002) {
        int error = sent < 0 ? WSAGetLastError() : 0;
        static std::atomic<unsigned> attempts{0};
        unsigned count = ++attempts;
        if (count <= 8 || count % 60 == 0)
            LOGR("xnet: discovery TX #%u to %s (%d bytes, error %d)", count, Addr(d).c_str(), sent, error);
        if (error) WSASetLastError(error);
    }
    return sent;
}

int Send(uint32_t sock, SOCKET s, const uint8_t* data, int len, const sockaddr_in* to) {
    int n;
    if (to && LanOnly() && relay::Virtual(to->sin_addr.s_addr)) {
        std::lock_guard lock(g_lock);
        n = relay::SendTo(s, data, len, *to);
    } else {
        n = SendOnce(s, data, len, to);
    }
    int error = n < 0 ? WSAGetLastError() : 0;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        if (auto it = g_sockets.find(sock); it != g_sockets.end() && it->second.port == htons(1000))
            it->second.tx.Record(n, error);
    }
    if (n < 0) {
        LOG_FIRST(20, "xnet: send %X failed (%d)", sock, error);
        WSASetLastError(error);
    }
    return n;
}

std::vector<uint8_t> Gather(uint32_t bufs, uint32_t count) {
    std::vector<uint8_t> v;
    for (const Span& sp : Spans(bufs, count)) {
        auto p = static_cast<const uint8_t*>(HostPtr(sp.ptr));
        v.insert(v.end(), p, p + sp.len);
    }
    return v;
}

void Complete(uint32_t ovl, uint32_t status, uint32_t bytes) {
    W32(ovl + kOvlBytes, bytes);
    W32(ovl + kOvlStatus, status);
    Signal(R32(ovl + kOvlEvent));
}

// with g_lock held: false while no datagram is waiting
bool TryComplete(PendingRecv& p) {
    auto it = g_sockets.find(p.sock);
    if (it == g_sockets.end()) {
        Complete(p.ovl, WSAENOTSOCK, 0);
        return true;
    }
    int err = 0;
    int n = Recv(p.sock, it->second.s, p.spans, p.from, p.fromlen, err);
    if (n < 0 && err == WSAEWOULDBLOCK) return false;
    Complete(p.ovl, n < 0 ? uint32_t(err) : 0, n < 0 ? 0 : uint32_t(n));
    return true;
}

void Pump() {
    for (;;) {
        fd_set set;
        FD_ZERO(&set);
        {
            std::lock_guard<std::mutex> lock(g_lock);
            relay::Tick();
            for (auto& p : g_pending) {
                auto it = g_sockets.find(p.sock);
                if (it != g_sockets.end() && set.fd_count < FD_SETSIZE) FD_SET(it->second.s, &set);
            }
        }
        if (!set.fd_count) {
            Sleep(1);
            continue;
        }
        timeval tv{0, 2000};
        if (::select(0, &set, nullptr, nullptr, &tv) <= 0) {
            Sleep(1);
            continue;
        }
        std::lock_guard<std::mutex> lock(g_lock);
        for (size_t i = 0; i < g_pending.size();) {
            auto it = g_sockets.find(g_pending[i].sock);
            bool ready = it == g_sockets.end() || FD_ISSET(it->second.s, &set);
            if (ready && TryComplete(g_pending[i]))
                g_pending.erase(g_pending.begin() + ptrdiff_t(i));
            else
                i++;
        }
    }
}

void OwnXnAddr(uint8_t* x) {
    std::memset(x, 0, kXnAddrSize);
    std::memcpy(x, &g_local, 4);
    // Microsoft's OUI, then the address's last three bytes
    const uint8_t mac[6] = {0x00, 0x50, 0xF2, uint8_t(g_local >> 8), uint8_t(g_local >> 16), uint8_t(g_local >> 24)};
    std::memcpy(x + kXnAddrEnet, mac, 6);
}

void Random(uint32_t va, uint32_t n) {
    static std::mutex m;
    static std::mt19937 rng{std::random_device{}()};
    std::lock_guard<std::mutex> lock(m);
    auto p = static_cast<uint8_t*>(HostPtr(va));
    for (uint32_t i = 0; i < n; i++) p[i] = uint8_t(rng());
}

}  // namespace

namespace xnet {

uint32_t LiveListing(uint64_t id, unsigned index) {
    std::lock_guard lock(g_lock);
    if (index >= 30) return 0;
    relay::listings[index + 1] = id;
    return relay::Address(index + 1, 1);
}
void HostLive(uint64_t id) {
    std::lock_guard lock(g_lock);
    relay::Begin(id, 0);
}
uint64_t LiveRoom() {
    std::lock_guard lock(g_lock);
    return relay::route.slot ? relay::route.id : 0;
}
void StopLive() {
    std::lock_guard lock(g_lock);
    relay::Reset();
    std::fill_n(relay::listings, 31, 0);
}

void ReportTraffic(double seconds, double fps) {
    std::lock_guard<std::mutex> lock(g_lock);
    for (auto& [id, socket] : g_sockets) {
        if (!socket.udp || socket.port != htons(1000)) continue;
        auto& tx = socket.tx;
        auto& rx = socket.rx;
        LOGR("xnet: gameplay %X %.2fs %.1f fps | TX %u packets %u bytes maxgap %u ms gaps>=100ms %u errors %u "
             "| RX %u packets %u bytes maxgap %u ms gaps>=100ms %u errors %u",
             id, seconds, fps, tx.packets, tx.bytes, tx.longest, tx.gaps, tx.errors,
             rx.packets, rx.bytes, rx.longest, rx.gaps, rx.errors);
        tx.Reset();
        rx.Reset();
    }
}

void StopMappings() { live_upnp::Stop(true); }

void CloseSockets() {
    StopMappings();
    std::lock_guard<std::mutex> lock(g_lock);
    for (auto& [id, socket] : g_sockets) ::closesocket(socket.s);
    g_sockets.clear();
    g_pending.clear();
}

}  // namespace xnet

HLE_STDCALL(XNetStartup, 1) {
    Init();
    return 0;
}
HLE_STDCALL(WSAStartup, 2) {
    Init();
    if (a[1]) {
        std::memset(HostPtr(a[1]), 0, 400);
        W32(a[1], 0x02020202);  // wVersion, wHighVersion
    }
    return 0;
}
HLE_STDCALL(XNetGetEthernetLinkStatus, 0) {
    bool live_enabled = LanOnly() && app::Get().live_account.enabled;
    return app::kGame.network_link || live_enabled ? kLinkUp : 0;
}
HLE_STDCALL(XOnlineStartup, 1) { return 0; }
HLE_STDCALL(XOnlineCleanup, 0) { return 0; }
HLE_STDCALL(WSAGetLastError, 0) { return t_error; }

HLE_STDCALL(XNetRandom, 2) {
    Random(a[0], a[1]);
    return 0;
}
HLE_STDCALL(XNetCreateKey, 2) {
    Random(a[0], 8);
    Random(a[1], 16);
    kernel::G<uint8_t>(a[0]) &= 0x0F;
    return 0;
}
HLE_STDCALL(XNetRegisterKey, 2) {
    std::lock_guard<std::mutex> lock(g_lock);
    std::memcpy(g_kid.data(), HostPtr(a[0]), 8);
    return 0;
}
HLE_STDCALL(XNetUnregisterKey, 1) { return 0; }

HLE_STDCALL(XNetGetTitleXnAddr, 1) {
    Init();
    OwnXnAddr(static_cast<uint8_t*>(HostPtr(a[0])));
    return kXnAddrEthernet;
}
HLE_STDCALL(XNetXnAddrToInAddr, 3) {
    uint32_t ina = R32(a[0]);
    if (!ina) return WSAEINVAL;
    if (LanOnly() && !Private(ina) && !relay::Virtual(ina)) return WSAEACCES;
    if (!LanOnly() && ina != g_local && Private(ina) && !g_instance) {
        uint32_t join = JoinAddress(), remote = g_remote;
        if (join && !Private(join)) ina = join;
        else if (remote) ina = remote;
    }
    {
        std::lock_guard<std::mutex> lock(g_lock);
        std::memcpy(g_peers[ina].data(), HostPtr(a[0]), kXnAddrSize);
    }
    W32(a[2], ina);
    return 0;
}
HLE_STDCALL(XNetInAddrToXnAddr, 3) {
    uint32_t ina = a[0];
    uint8_t x[kXnAddrSize];
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = g_peers.find(ina);
    if (!ina || ina == g_local) {
        OwnXnAddr(x);
    } else if (it != g_peers.end()) {
        std::memcpy(x, it->second.data(), kXnAddrSize);
    } else {
        std::memset(x, 0, kXnAddrSize);
        std::memcpy(x, &ina, 4);
    }
    if (a[1]) std::memcpy(HostPtr(a[1]), x, kXnAddrSize);
    if (a[2]) std::memcpy(HostPtr(a[2]), g_kid.data(), 8);
    return 0;
}

HLE_STDCALL(XNetDnsLookup, 3) {
    std::string name = kernel::ReadCString(a[0], 256);
    uint32_t dns = mem::AllocSystem(kXnDnsSize);
    std::memset(HostPtr(dns), 0, kXnDnsSize);
    addrinfo hints{};
    hints.ai_family = AF_INET;
    addrinfo* res = nullptr;
    uint32_t count = 0;
    if (getaddrinfo(name.c_str(), nullptr, &hints, &res) == 0) {
        for (addrinfo* r = res; r && count < 8; r = r->ai_next)
            W32(dns + 8 + 4 * count++, reinterpret_cast<sockaddr_in*>(r->ai_addr)->sin_addr.s_addr);
        freeaddrinfo(res);
    }
    W32(dns, count ? 0 : WSAHOST_NOT_FOUND);
    W32(dns + 4, count);
    W32(a[2], dns);
    LOGI("xnet: dns %s -> %u addresses", name.c_str(), count);
    Signal(a[1]);
    return 0;
}
HLE_STDCALL(XNetDnsRelease, 1) {
    if (a[0]) mem::FreeSystem(a[0]);
    return 0;
}

static uint32_t AddSocket(SOCKET s, bool udp) {
    u_long on = 1;
    ::ioctlsocket(s, FIONBIO, &on);
    if (udp) {
        BOOL off = FALSE;
        DWORD ret = 0;
        WSAIoctl(s, kUdpConnReset, &off, sizeof(off), nullptr, 0, &ret, nullptr, nullptr);
    }
    std::lock_guard<std::mutex> lock(g_lock);
    uint32_t id = g_next_socket;
    g_next_socket += 4;
    g_sockets[id] = {s, udp, false, 0};
    return id;
}

HLE_STDCALL(socket, 3) {
    Init();
    uint32_t af = a[0], type = a[1];  // the protocol: UDP, or VDP, which is UDP between two copies of this
    if (af != AF_INET) return Fail(WSAEAFNOSUPPORT);
    bool udp = type == SOCK_DGRAM;
    if (!udp && type != SOCK_STREAM) return Fail(WSAESOCKTNOSUPPORT);
    SOCKET s = ::socket(AF_INET, int(type), udp ? IPPROTO_UDP : IPPROTO_TCP);
    if (s == INVALID_SOCKET) return Fail(HostError());
    return AddSocket(s, udp);
}
HLE_STDCALL(closesocket, 1) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = g_sockets.find(a[0]);
    if (it == g_sockets.end()) return Fail(WSAENOTSOCK);
    for (size_t i = 0; i < g_pending.size();) {
        if (g_pending[i].sock == a[0])
            g_pending.erase(g_pending.begin() + ptrdiff_t(i));
        else
            i++;
    }
    if (it->second.port == htons(1000) && relay::route.index && relay::route.slot) {
        constexpr uint8_t leave[] = {'l','e','a','v','e'};
        relay::Forward(it->second.s, 1000, 0, leave, sizeof leave);
    }
    if (::closesocket(it->second.s) == SOCKET_ERROR) {
        int error = WSAGetLastError();
        LOGR("xnet: close %X failed (%d)", a[0], error);
        return Fail(error);
    }
    if (it->second.port)
        LOGR("xnet: closed %X port %u", a[0], unsigned(ntohs(it->second.port)));
    if (it->second.port == htons(1000) && relay::route.index) relay::Reset();
    g_sockets.erase(it);
    return 0;
}
HLE_STDCALL(shutdown, 2) {
    Socket k = Find(a[0]);
    if (k.s == INVALID_SOCKET) return Fail(WSAENOTSOCK);
    return ::shutdown(k.s, int(a[1])) == 0 ? 0 : Fail(HostError());
}
HLE_STDCALL(ioctlsocket, 3) {
    std::lock_guard<std::mutex> lock(g_lock);
    auto it = g_sockets.find(a[0]);
    if (it == g_sockets.end()) return Fail(WSAENOTSOCK);
    if (a[1] == uint32_t(FIONBIO)) {
        it->second.nonblocking = R32(a[2]) != 0;
        return 0;
    }
    u_long v = R32(a[2]);
    if (::ioctlsocket(it->second.s, long(a[1]), &v) != 0) return Fail(HostError());
    W32(a[2], uint32_t(v));
    return 0;
}
HLE_STDCALL(setsockopt, 5) {
    Socket k = Find(a[0]);
    if (k.s == INVALID_SOCKET) return Fail(WSAENOTSOCK);
    if (::setsockopt(k.s, int(a[1]), int(a[2]), static_cast<const char*>(HostPtr(a[3])), int(a[4])) == 0) return 0;
    LOG_FIRST(10, "xnet: setsockopt %X level %X option %X ignored (%d)", a[0], a[1], a[2], WSAGetLastError());
    return 0;
}
HLE_STDCALL(getsockopt, 5) {
    Socket k = Find(a[0]);
    if (k.s == INVALID_SOCKET) return Fail(WSAENOTSOCK);
    int len = int(R32(a[4]));
    if (::getsockopt(k.s, int(a[1]), int(a[2]), static_cast<char*>(HostPtr(a[3])), &len) != 0) return Fail(WSAGetLastError());
    W32(a[4], uint32_t(len));
    return 0;
}
HLE_STDCALL(getsockname, 3) {
    Socket k = Find(a[0]);
    if (k.s == INVALID_SOCKET) return Fail(WSAENOTSOCK);
    sockaddr_in me{};
    int len = sizeof(me);
    if (::getsockname(k.s, reinterpret_cast<sockaddr*>(&me), &len) != 0) return Fail(HostError());
    std::memcpy(HostPtr(a[1]), &me, sizeof(me));
    W32(a[2], sizeof(me));
    return 0;
}
HLE_STDCALL(bind, 3) {
    Socket k = Find(a[0]);
    if (k.s == INVALID_SOCKET) return Fail(WSAENOTSOCK);
    sockaddr_in at = GuestAddr(a[1]);
    if (g_instance && at.sin_addr.s_addr == INADDR_ANY) at.sin_addr.s_addr = g_local;
    if (::bind(k.s, reinterpret_cast<sockaddr*>(&at), sizeof(at)) != 0) {
        int e = HostError();
        LOGR("xnet: bind %X to %s failed (%d)", a[0], Addr(at).c_str(), e);
        return Fail(e);
    }
    LOGR("xnet: bind %X to %s", a[0], Addr(at).c_str());
    sockaddr_in me{};
    int len = sizeof(me);
    ::getsockname(k.s, reinterpret_cast<sockaddr*>(&me), &len);
    std::lock_guard<std::mutex> lock(g_lock);
    if (auto it = g_sockets.find(a[0]); it != g_sockets.end()) it->second.port = me.sin_port;
    return 0;
}
HLE_STDCALL(connect, 3) {
    Socket k = Find(a[0]);
    if (k.s == INVALID_SOCKET) return Fail(WSAENOTSOCK);
    sockaddr_in to = GuestAddr(a[1]);
    if (LanOnly() && !Private(to.sin_addr.s_addr)) return Fail(WSAEACCES);
    if (::connect(k.s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0) return 0;
    int e = HostError();
    if (e != WSAEWOULDBLOCK || k.nonblocking) return Fail(e);
    if (!Wait(k.s, true, 10000)) return Fail(WSAETIMEDOUT);
    int err = 0, len = sizeof(err);
    ::getsockopt(k.s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len);
    return err ? Fail(err) : 0;
}
HLE_STDCALL(listen, 2) {
    Socket k = Find(a[0]);
    if (k.s == INVALID_SOCKET) return Fail(WSAENOTSOCK);
    return ::listen(k.s, int(a[1])) == 0 ? 0 : Fail(WSAGetLastError());
}
HLE_STDCALL(accept, 3) {
    for (;;) {
        Socket k = Find(a[0]);
        if (k.s == INVALID_SOCKET) return Fail(WSAENOTSOCK);
        sockaddr_in from{};
        int len = sizeof(from);
        SOCKET s = ::accept(k.s, reinterpret_cast<sockaddr*>(&from), &len);
        if (s != INVALID_SOCKET) {
            if (LanOnly() && !Private(from.sin_addr.s_addr)) {
                ::closesocket(s);
                return Fail(WSAEACCES);
            }
            if (a[1]) std::memcpy(HostPtr(a[1]), &from, sizeof(from));
            if (a[2]) W32(a[2], sizeof(from));
            LOGI("xnet: accept %X from %s", a[0], Addr(from).c_str());
            uint32_t id = AddSocket(s, false);
            std::lock_guard<std::mutex> lock(g_lock);
            g_sockets[id].nonblocking = k.nonblocking;  // as Winsock's accept: the listener's mode
            return id;
        }
        int e = WSAGetLastError();
        if (e != WSAEWOULDBLOCK || k.nonblocking) return Fail(e);
        Wait(k.s, false, 50);
    }
}
HLE_STDCALL(select, 5) {
    uint32_t guest[3] = {a[1], a[2], a[3]};
    fd_set host[3];
    std::vector<std::pair<uint32_t, SOCKET>> used[3];
    int total = 0;
    for (int i = 0; i < 3; i++) {
        FD_ZERO(&host[i]);
        if (!guest[i]) continue;
        uint32_t n = std::min(R32(guest[i]), kFdSetMax);
        for (uint32_t j = 0; j < n; j++) {
            uint32_t id = R32(guest[i] + 4 + 4 * j);
            Socket k = Find(id);
            if (k.s == INVALID_SOCKET) continue;
            FD_SET(k.s, &host[i]);
            used[i].push_back({id, k.s});
            total++;
        }
    }
    timeval tv{};
    timeval* ptv = nullptr;
    if (a[4]) {
        tv.tv_sec = long(R32(a[4]));
        tv.tv_usec = long(R32(a[4] + 4));
        ptv = &tv;
    }
    int r = 0;
    if (!total) {
        if (ptv) Sleep(DWORD(tv.tv_sec * 1000 + tv.tv_usec / 1000));
    } else {
        r = ::select(0, guest[0] ? &host[0] : nullptr, guest[1] ? &host[1] : nullptr, guest[2] ? &host[2] : nullptr, ptv);
        if (r < 0) return Fail(HostError());
    }
    for (int i = 0; i < 3; i++) {
        if (!guest[i]) continue;
        uint32_t k = 0;
        for (auto& [id, s] : used[i])
            if (FD_ISSET(s, &host[i])) W32(guest[i] + 4 + 4 * k++, id);
        W32(guest[i], k);
    }
    return uint32_t(r);
}

HLE_STDCALL(recvfrom, 6) {
    std::vector<Span> spans{{a[1], a[2]}};
    for (;;) {
        Socket k = Find(a[0]);
        if (k.s == INVALID_SOCKET) return Fail(WSAENOTSOCK);
        int err = 0;
        int n;
        {
            std::lock_guard<std::mutex> lock(g_lock);
            n = Recv(a[0], k.s, spans, a[4], a[5], err);
        }
        if (n >= 0) return uint32_t(n);
        if (err != WSAEWOULDBLOCK || k.nonblocking) return Fail(err);
        Wait(k.s, false, 50);
    }
}
// stream sockets; a reset connection is an error here, not a stale port unreachable reply
HLE_STDCALL(recv, 4) {
    for (;;) {
        Socket k = Find(a[0]);
        if (k.s == INVALID_SOCKET) return Fail(WSAENOTSOCK);
        int n = ::recv(k.s, static_cast<char*>(HostPtr(a[1])), int(a[2]), int(a[3]));
        if (n >= 0) return uint32_t(n);
        int e = WSAGetLastError();
        if (e != WSAEWOULDBLOCK || k.nonblocking) return Fail(e);
        Wait(k.s, false, 50);
    }
}
HLE_STDCALL(send, 4) {
    for (;;) {
        Socket k = Find(a[0]);
        if (k.s == INVALID_SOCKET) return Fail(WSAENOTSOCK);
        int n = ::send(k.s, static_cast<const char*>(HostPtr(a[1])), int(a[2]), int(a[3]));
        if (n >= 0) return uint32_t(n);
        int e = WSAGetLastError();
        if (e != WSAEWOULDBLOCK || k.nonblocking) return Fail(e);
        Wait(k.s, true, 50);
    }
}
HLE_STDCALL(sendto, 6) {
    Socket k = Find(a[0]);
    if (k.s == INVALID_SOCKET) return Fail(WSAENOTSOCK);
    sockaddr_in to{};
    if (a[4]) to = GuestAddr(a[4]);
    int n = Send(a[0], k.s, static_cast<const uint8_t*>(HostPtr(a[1])), int(a[2]), a[4] ? &to : nullptr);
    return n < 0 ? Fail(HostError()) : uint32_t(n);
}

namespace {

uint32_t SendOverlapped(uint32_t sock, uint32_t bufs, uint32_t count, uint32_t sent, uint32_t to_va, uint32_t ovl) {
    Socket k = Find(sock);
    if (k.s == INVALID_SOCKET) return Fail(WSAENOTSOCK);
    auto data = Gather(bufs, count);
    sockaddr_in to{};
    if (to_va) to = GuestAddr(to_va);
    int n = Send(sock, k.s, data.data(), int(data.size()), to_va ? &to : nullptr);
    if (n < 0) return Fail(HostError());
    if (sent) W32(sent, uint32_t(n));
    if (ovl) Complete(ovl, 0, uint32_t(n));
    return 0;
}

uint32_t RecvOverlapped(uint32_t sock, uint32_t bufs, uint32_t count, uint32_t received, uint32_t flags, uint32_t from,
                        uint32_t fromlen, uint32_t ovl) {
    PendingRecv p{sock, ovl, from, fromlen, Spans(bufs, count)};
    for (;;) {
        Socket k = Find(sock);
        if (k.s == INVALID_SOCKET) return Fail(WSAENOTSOCK);
        std::unique_lock<std::mutex> lock(g_lock);
        int err = 0;
        int n = Recv(sock, k.s, p.spans, from, fromlen, err);
        if (n >= 0) {
            if (received) W32(received, uint32_t(n));
            if (flags) W32(flags, 0);
            if (ovl) Complete(ovl, 0, uint32_t(n));
            return 0;
        }
        if (err != WSAEWOULDBLOCK) return Fail(err);
        if (ovl) {
            W32(ovl + kOvlStatus, kOvlPending);
            if (auto o = kernel::FromHandle(R32(ovl + kOvlEvent))) kernel::ResetEvent(*o);
            g_pending.push_back(std::move(p));
            return Fail(WSA_IO_PENDING);
        }
        if (k.nonblocking) return Fail(err);
        lock.unlock();
        Wait(k.s, false, 50);
    }
}

}  // namespace

HLE_STDCALL(WSARecvFrom, 9) { return RecvOverlapped(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]); }
HLE_STDCALL(WSARecv, 7) { return RecvOverlapped(a[0], a[1], a[2], a[3], a[4], 0, 0, a[5]); }
HLE_STDCALL(WSASendTo, 9) { return SendOverlapped(a[0], a[1], a[2], a[3], a[5], a[7]); }
HLE_STDCALL(WSASend, 7) { return SendOverlapped(a[0], a[1], a[2], a[3], 0, a[5]); }

HLE_STDCALL(WSAGetOverlappedResult, 5) {
    uint32_t ovl = a[1];
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(g_lock);
            auto it = std::find_if(g_pending.begin(), g_pending.end(), [&](const PendingRecv& p) { return p.ovl == ovl; });
            if (it == g_pending.end() || TryComplete(*it)) {
                if (it != g_pending.end()) g_pending.erase(it);
                uint32_t status = R32(ovl + kOvlStatus);
                if (status == kOvlPending) {
                    t_error = WSA_IO_INCOMPLETE;
                    return 0;
                }
                if (a[2]) W32(a[2], R32(ovl + kOvlBytes));
                if (a[4]) W32(a[4], 0);
                if (status) {
                    t_error = status;
                    return 0;
                }
                return 1;
            }
        }
        if (!a[3]) {
            t_error = WSA_IO_INCOMPLETE;
            return 0;
        }
        Sleep(1);
    }
}
HLE_STDCALL(WSACancelOverlappedIO, 1) {
    std::lock_guard<std::mutex> lock(g_lock);
    for (size_t i = 0; i < g_pending.size();) {
        if (g_pending[i].sock == a[0]) {
            Complete(g_pending[i].ovl, WSA_OPERATION_ABORTED, 0);
            g_pending.erase(g_pending.begin() + ptrdiff_t(i));
        } else {
            i++;
        }
    }
    return 0;
}

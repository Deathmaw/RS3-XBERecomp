import hmac
import socket
import tempfile
import unittest
from pathlib import Path

import accounts
from relay import HEADER, OFFER, TAG, Relay, sign


class RelayTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        path = Path(tmp.name) / "relay.sqlite3"
        self.db = accounts.Accounts(path)
        self.relay = self.enterContext(Relay(path, ("127.0.0.1", 0)))
        self.host = self.register("HostGame")
        self.player = self.register("PlayerOne")
        self.other = self.register("PlayerTwo")
        info = accounts.LISTING.pack(1, 1, 0, 0, *([0] * 18), b"")
        self.sid = self.db.request("matches/create", self.host + info)[1]

    def register(self, name):
        return self.db.request("register", name.encode() + b"\nonly-a-test-password")[1].split()[1].encode()

    def grant(self, token):
        status, data = self.relay.grant(token + self.sid)
        self.assertEqual(status, 200)
        return data[0], data[1:]

    def peer(self):
        sock = self.enterContext(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
        sock.bind(("127.0.0.1", 0))
        sock.settimeout(1)
        return sock

    def send(self, sock, grant, dst, seq, payload=b""):
        src, key = grant
        raw = HEADER.pack(self.sid, src, dst, 1000, seq) + payload
        sock.sendto(raw + sign(key, b"C", raw), self.relay.sock.getsockname())

    def receive(self, sock, grant, expected):
        raw = sock.recv(4096)
        packet = raw[:-TAG]
        self.assertEqual(sign(grant[1], b"S", packet), raw[-TAG:])
        self.assertEqual(packet[HEADER.size:], expected)
        return HEADER.unpack_from(packet)[-1]

    def direct(self, owner):
        status, data = self.relay.grant(owner + self.sid + b"D1")
        self.assertEqual((status, len(data)), (200, 65))
        return (data[0], data[1:33]), data[33:]

    def offer(self, sock, grant):
        data = sock.recv(512)
        packet = data[:-TAG]
        self.assertEqual(sign(grant[1], b"S", packet), data[-TAG:])
        self.assertEqual(HEADER.unpack_from(packet)[:4], (self.sid, 0, grant[0], 1000))
        return OFFER.unpack_from(packet, HEADER.size)

    def test_direct(self):
        host, player = self.peer(), self.peer()
        h, seed = self.direct(self.host)
        c, key = self.direct(self.player)
        self.send(host, h, 0, 1)
        self.send(player, c, 1, 1, b"join")
        self.receive(host, h, b"join")
        self.assertFalse(self.relay.participants)
        self.send(host, h, 2, 2, b"welcome")
        self.receive(player, c, b"welcome")
        slot, nonce, ip, port = self.offer(host, h)
        self.assertEqual((slot, ip, port), (2, socket.inet_aton("127.0.0.1"), player.getsockname()[1]))
        self.assertEqual(self.offer(player, c), (1, nonce, ip, host.getsockname()[1]))
        self.assertEqual(key, hmac.digest(seed, b"P" + bytes([slot]) + nonce, "sha256"))
        self.assertEqual(len(self.relay.participants), 2)
        # The fallback still works after an introduction.
        self.send(player, c, 1, 2, b"fallback")
        self.receive(host, h, b"fallback")
        self.send(player, c, 0, 3, b"leave")
        self.assertEqual(self.offer(host, h), (2, bytes(16), bytes(4), 0))
        replacement, fresh = self.direct(self.other)
        self.assertEqual(replacement[0], 2)
        self.assertNotEqual(key, fresh)

    def test_mapped_host(self):
        host, player = self.peer(), self.peer()
        h, _ = self.direct(self.host)
        c, _ = self.direct(self.player)
        self.send(host, h, 0, 1, b"map")
        self.send(player, c, 1, 1, b"join")
        self.receive(host, h, b"join")
        self.send(host, h, 2, 2, b"welcome")
        self.receive(player, c, b"welcome")
        self.assertEqual(self.offer(host, h)[0], 2)
        source, _, _, observed = self.offer(player, c)
        self.assertEqual((source, observed), (0x81, host.getsockname()[1]))

    def test_mixed_players(self):
        info = accounts.LISTING.pack(1, 2, 0, 0, *([0] * 18), b"")
        self.sid = self.db.request("matches/create", self.host + info)[1]
        host, player, legacy = self.peer(), self.peer(), self.peer()
        h, _ = self.direct(self.host)
        c, _ = self.direct(self.player)
        old = self.grant(self.other)
        self.send(host, h, 0, 1)
        for seq, (sock, grant) in enumerate(((legacy, old), (player, c)), start=2):
            self.send(sock, grant, 1, 1, b"join")
            self.receive(host, h, b"join")
            self.send(host, h, grant[0], seq, b"welcome")
            self.receive(sock, grant, b"welcome")
        self.assertEqual(self.offer(host, h)[0], 2)
        self.assertEqual(self.offer(player, c)[0], 1)
        self.send(host, h, 3, 4, b"still relayed")
        self.receive(legacy, old, b"still relayed")

    def test_relay_only_host(self):
        self.grant(self.host)
        status, data = self.relay.grant(self.player + self.sid + b"D1")
        self.assertEqual((status, len(data)), (200, 33))

    def test_shared_account_separate_games(self):
        request = self.db.request
        filters = accounts.FILTERS.pack(0, 0, 0, 0, 16, *([accounts.ANY] * 4))
        info = accounts.LISTING.pack(1, 1, 0, 0, *([0] * 18), b"")
        rs3 = request("matches/rs3/create", self.player + info)[1]
        for title, own, other, owner in (("", self.sid, rs3, self.host),
                                         ("rs3/", rs3, self.sid, self.player)):
            code, rows = request("matches/" + title + "search", self.other + filters)
            self.assertEqual((code, rows[:8], len(rows)), (200, own, 196))
            self.assertEqual(request("matches/" + title + "heartbeat", owner + own)[0], 200)
            self.assertEqual(self.relay.grant(owner + own, rs3=bool(title))[0], 200)
            self.assertEqual(self.relay.grant(self.other + other, rs3=bool(title))[0], 404)
            wrong = "" if title else "rs3/"
            self.assertEqual(request("matches/" + wrong + "delete", owner + own)[0], 404)

    def test_guest_host_and_join(self):
        request = self.db.request
        visitor = request("guest", b"Visitor")[1].split()[1].encode()
        for owner, peer in ((self.host, visitor), (visitor, self.host)):
            info = accounts.LISTING.pack(1, 1, 0, 0, *([0] * 18), b"")
            self.sid = request("matches/create", owner + info)[1]
            host, client = self.peer(), self.peer()
            h, c = self.grant(owner), self.grant(peer)
            self.send(host, h, 0, 1)
            self.send(client, c, 1, 1, b"join")
            self.receive(host, h, b"join")
            self.send(host, h, 2, 2, b"welcome")
            self.receive(client, c, b"welcome")
            self.relay.expire()
            self.assertEqual(request("matches/delete", owner + self.sid)[0], 200)
        board = request("community/stats", self.host)[1]
        self.assertIn("HostGame    2 sessions    1 hosted", board)
        self.assertNotIn("Visitor", board)

    def test_dedicated_capacity(self):
        attrs = [0] * 18
        attrs[2] = 1
        info = accounts.LISTING.pack(0, 2, 0, 0, *attrs, b"")
        self.sid = self.db.request("matches/create", self.host + info)[1]
        self.assertEqual(self.grant(self.host)[0], 1)
        self.assertEqual(self.grant(self.player)[0], 2)
        self.assertEqual(self.grant(self.other)[0], 3)
        extra = self.db.request("guest", b"Extra")[1].split()[1].encode()
        self.assertEqual(self.relay.grant(extra + self.sid)[0], 409)

    def test_datagrams(self):
        host, client = self.peer(), self.peer()
        h, c = self.grant(self.host), self.grant(self.player)
        self.assertEqual(self.relay.grant(self.other + self.sid)[0], 409)
        self.send(host, h, 0, 1)
        self.send(client, c, 1, 1, b"join")
        first = self.receive(host, h, b"join")
        self.relay.expire()
        self.assertIn("No recent", self.db.request("community/players", self.host)[1])
        self.send(host, h, 2, 2, b"welcome")
        self.receive(client, c, b"welcome")
        self.send(client, c, 1, 1, b"duplicate")
        self.send(client, (2, b"wrong key"), 1, 2, b"bad")
        self.send(client, c, 1, 2, b"move")
        self.assertGreater(self.receive(host, h, b"move"), first)
        new = self.grant(self.player)
        self.send(client, c, 1, 3, b"old key")
        self.send(client, new, 1, 1, b"rejoin")
        self.assertGreater(self.receive(host, h, b"rejoin"), first)
        self.relay.expire()
        self.assertEqual(self.db.request("community/players", self.host), (200, "PlayerOne"))
        board = self.db.request("community/stats", self.player)[1]
        self.assertIn("HostGame    1 sessions    1 hosted", board)
        self.assertIn("PlayerOne    1 sessions    0 hosted", board)
        self.assertNotIn("PlayerTwo", board)

    def test_revocation(self):
        self.assertEqual(self.relay.grant(b"x" * 64 + self.sid)[0], 401)
        self.grant(self.host)
        self.grant(self.player)
        self.db.request("logout", self.player)
        self.relay.expire()
        self.assertEqual(self.grant(self.other)[0], 2)
        self.db.request("matches/delete", self.host + self.sid)
        self.relay.expire()
        self.assertNotIn(self.sid, self.relay.rooms)
        self.assertEqual(self.relay.grant(self.other + self.sid)[0], 404)

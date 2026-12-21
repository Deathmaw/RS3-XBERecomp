import sqlite3
import struct
import tempfile
import time
import unittest
from unittest.mock import patch
from pathlib import Path
from contextlib import closing

import accounts
from title_stats import BOARD, FIELD, HEADER, encode


class NativeTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.db = accounts.Accounts(Path(folder.name) / "test.db")
        for name in ("Alpha", "Bravo"):
            uid, token, _ = self.db.request("register", name.encode() + b"\nTest-only-12345")[1].split()
            setattr(self, name, (int(uid, 16), token.encode()))

    def call(self, who, action, body=b"", code=200):
        status, result = self.db.request("community/" + action, who[1] + body)
        self.assertEqual(status, code, (action, result))
        return result

    def test_roster_and_inbox(self):
        a, b = self.Alpha, self.Bravo
        self.call(a, "request-id", str(b[0]).encode())
        self.assertEqual(struct.unpack("<Q16sI", self.call(b, "roster"))[2], 0x80000000)
        self.call(b, "accept-id", str(a[0]).encode())
        self.call(a, "presence", b"playing")
        self.assertEqual(struct.unpack("<Q16sI", self.call(b, "roster"))[2], 3)
        self.call(a, "message", b"Bravo\nReady?")
        uid, tag, _, _, body = struct.unpack("<Q16sII161s", self.call(b, "mail"))
        self.assertEqual((uid, tag.rstrip(b"\0"), body.rstrip(b"\0")), (a[0], b"Alpha", b"Ready?"))
        self.assertEqual(self.call(a, "mail"), b"")
        self.call(a, "remove-id", str(b[0]).encode())
        self.assertEqual(self.call(b, "roster"), b"")

    def test_competition(self):
        a, b = self.Alpha, self.Bravo
        self.assertEqual(len(self.call(a, "create-team", b"Red Team")), 40)
        self.call(a, "recruit")
        self.assertEqual(self.call(b, "recruiters"), "Red Team")
        self.assertEqual(self.call(b, "directory"), "Red Team")
        self.call(b, "enlist", b"red team")
        self.assertEqual(len(self.call(b, "members")), 56)
        self.call(b, "close-recruiting", code=403)
        self.call(b, "leave")
        self.call(a, "close-recruiting")
        self.call(b, "enlist", b"Red Team", 404)
        self.call(b, "create", b"Blue Team")
        code = self.call(a, "challenge", b"Blue Team").encode()
        self.assertEqual(len(self.call(b, "calendar")), 48)
        self.assertEqual(self.call(a, "event", code), "pending")
        self.assertEqual(self.call(b, "event", code), "incoming")
        self.call(a, "confirm", code, 409)
        self.call(b, "confirm", code)
        self.assertEqual(self.call(a, "claim-win", code), "active")
        self.assertEqual(self.call(b, "claim-win", code), "disputed")
        self.assertEqual(self.call(b, "concede", code), "final")
        self.call(a, "concede", code, 409)
        self.assertIn("final Red Team", self.call(a, "competitions"))
        self.assertIn("#1   Wins 1   Losses 0", self.call(a, "event", code))
        self.assertIn("#2   Wins 0   Losses 1", self.call(b, "event", code))

        cols = struct.pack("<3H", 20, 21, 65535)
        for view in (100, 101, 102):
            data = self.call(b, "board", BOARD.pack(0, 1, 2, view, 3) + cols)
            count, uid, name = struct.unpack_from("<IQ16s", data)
            self.assertEqual((count, uid >> 56, name.rstrip(bytes(1))), (2, 254, b"Red Team"))
            result = self.call(a, "stat-read", HEADER.pack(uid, view, 3) + cols)
            self.assertEqual(result, data[28:76])
            self.assertEqual(result, b"".join(encode(key, (1, 1)) for key in (20, 21, 65535)))

    def test_solo_completion(self):
        a, b = self.Alpha, self.Bravo
        stamp = 134422150523990000
        def result(player, view, score):
            key = 10 if view == 10 else 20
            values = [(1, score), (2, stamp), (3, 47.24), (1, 79), (1, 1), (1, 90), (1, 100)]
            return (HEADER.pack(player[0], view, 9)
                    + b"".join(encode(key + i, item) for i, item in enumerate(values))
                    + encode(60, (3, 0)) + encode(65534, (2, score)))

        for player, score in ((a, 56000), (b, 58317)):
            self.call(player, "stat-write", result(player, 12, score) + result(player, 10, score))
        for view, key in ((10, 10), (12, 20)):
            cols = struct.pack("<4H", key, key + 1, 65534, 65535)
            board = self.call(a, "board", BOARD.pack(0, 1, 1, view, 4) + cols)
            self.assertEqual(struct.unpack_from("<IQ", board), (2, b[0]))
            expected = (encode(key, (1, 58317)) + encode(key + 1, (2, stamp))
                        + encode(65534, (2, 58317)) + encode(65535, (1, 1)))
            self.assertEqual(board[28:], expected)
            self.assertEqual(self.call(b, "stat-read", HEADER.pack(b[0], view, 4) + cols), expected)
        self.call(a, "stat-write", HEADER.pack(a[0], 10, 1) + encode(10, (2, stamp)), 400)

    def test_coop_host_without_peer(self):
        a, b = self.Alpha, self.Bravo
        for mode in (3, 5):
            info = accounts.LISTING.pack(1, 3, 0, 0, 0, mode, *([0] * 16), b"")
            sid = self.db.request("matches/create", a[1] + info)[1]
            result = encode(23, (1, 1)) + encode(24, (1, 1))
            snapshot = HEADER.pack(a[0], 1, 2) + result
            self.call(a, "stat-write", snapshot)
            self.call(b, "stat-write", HEADER.pack(b[0], 1, 2) + result, 403)
            self.call(a, "stat-write", HEADER.pack(a[0], 4, 2) + result, 403)
            self.db.request("matches/delete", a[1] + sid)
            self.call(a, "stat-write", snapshot, 403)

    def test_rs3_does_not_qualify_for_black_arrow_stats(self):
        a = self.Alpha
        info = accounts.LISTING.pack(1, 3, 0, 0, 0, 3, *([0] * 16), b"")
        status, sid = self.db.request("matches/rs3/create", a[1] + info)
        self.assertEqual(status, 200)
        snapshot = HEADER.pack(a[0], 1, 2) + encode(23, (1, 1)) + encode(24, (1, 1))
        self.call(a, "stat-write", snapshot, 403)
        with closing(sqlite3.connect(self.db.path)) as db, db:
            db.execute("INSERT INTO participation VALUES(?,?,?,?,?)", (sid, a[0], 1, 3, 1))
        self.call(a, "stat-write", snapshot, 403)

    def test_squad_profile(self):
        a, b = self.Alpha, self.Bravo
        profile = b"Red Team\nRED\nTogether\nReady to play\nexample.org\n2"
        self.call(a, "request", b"Bravo")
        self.call(b, "accept", b"Alpha")
        self.call(a, "create-profile", profile)
        self.call(a, "invite", b"Bravo")
        self.call(b, "join", b"Red Team")
        self.call(b, "edit-profile", profile, 403)
        self.call(a, "edit-profile", profile[:-1] + b"9", 400)
        self.call(a, "edit-profile", profile.replace(b"RED", b"A" * 9), 400)
        self.call(a, "edit-profile", profile.replace(b"RED", b"NEW"))
        self.db = accounts.Accounts(self.db.path)
        detail = self.call(b, "team-profile")
        self.assertEqual(detail[:40], self.call(b, "teams"))
        self.assertEqual(detail[40:], struct.pack("<9s256s256s256sB", b"NEW", b"Together",
                                                 b"Ready to play", b"example.org", 2))
        self.call(a, "leave")
        self.call(b, "leave")
        self.call(b, "create", b"New Team")
        self.assertEqual(len(self.call(b, "team-profile")), 40)

    def test_squad_logo(self):
        a, b = self.Alpha, self.Bravo
        profile = b"Red Team\nCREW\nTogether\nReady\nexample.org\n2\n"
        self.call(a, "request", b"Bravo")
        self.call(b, "accept", b"Alpha")
        self.call(a, "create-profile", profile + b"0b1415143c14")
        self.call(a, "invite", b"Bravo")
        self.call(b, "join", b"Red Team")
        self.call(b, "edit-profile", profile + b"000000000000", 403)
        for bad in (b"0c0000000000", b"001500000000", b"000016000000",
                    b"000000150000", b"000000003d00", b"000000000015", b"nothex"):
            self.call(a, "edit-profile", profile + bad, 400)
        self.call(a, "edit-profile", profile.replace(b"CREW", b"CREWS") + b"000000000000", 400)
        self.db = accounts.Accounts(self.db.path)
        old = self.call(b, "team-profile")
        self.assertEqual(len(old), 818)
        self.assertEqual(self.call(b, "team-profile", b"logo"), old + bytes.fromhex("0b1415143c14"))
        self.call(a, "edit-profile", profile + b"000000000000")
        self.assertEqual(self.call(b, "team-profile", b"logo"), old + bytes(6))

    def test_ranking_categories(self):
        a, b = self.Alpha, self.Bravo
        guest, token, _ = self.db.request("guest", b"Visitor")[1].split()
        visitor = (int(guest, 16), token.encode())
        cols = struct.pack("<2H", 60, 65535)
        rating = encode(60, (3, 12.5))
        info = accounts.LISTING.pack(1, 1, 0, 0, *([0] * 18), b"")
        sid = self.db.request("matches/create", a[1] + info)[1]
        for view in range(1, 10):
            self.call(a, "stat-write", HEADER.pack(a[0], view, 1) + rating, 403)
        with closing(sqlite3.connect(self.db.path)) as db, db:
            db.execute("INSERT INTO participation VALUES(?,?,?,?,?)", (sid, a[0], 1, 1, 1))
        for view in range(1, 50):
            if view == 7:
                self.call(a, "stat-write", HEADER.pack(a[0], view, 1) + rating, 403)
                info = accounts.LISTING.pack(0, 4, 0, 0, 0, 8, 1, *([0] * 15), b"")
                sid = self.db.request("matches/create", a[1] + info)[1]
            if view == 10:
                self.db.request("matches/delete", a[1] + sid)
            self.call(visitor, "stat-write", HEADER.pack(visitor[0], view, 1) + rating)
            snapshot = HEADER.pack(a[0], view, 1) + rating
            self.call(b, "stat-write", snapshot, 403)
            self.call(a, "stat-write", snapshot)
            data = self.call(b, "board", BOARD.pack(0, 1, 2, view, 2) + cols)
            self.assertEqual(struct.unpack_from("<IQ", data), (1, a[0]))
            self.assertEqual(data[28:], rating + encode(65535, (1, 1)))
        self.call(a, "stat-write", HEADER.pack(a[0], 50, 1) + rating, 400)
        self.call(a, "stat-write", snapshot + HEADER.pack(a[0], 4, 1) + rating, 403)

    def test_rs3_leaderboards_and_shared_friends(self):
        a, b = self.Alpha, self.Bravo
        self.call(a, "request-id", str(b[0]).encode())
        self.call(b, "accept-id", str(a[0]).encode())
        self.call(a, "presence", b"playing")
        info = accounts.LISTING.pack(1, 1, 0, 0, 0, 8, *([0] * 16), b"")
        sid = self.db.request("matches/rs3/create", a[1] + info)[1]
        with closing(sqlite3.connect(self.db.path)) as db, db:
            for uid, _ in (a, b):
                db.execute("INSERT INTO participation VALUES(?,?,?,?,?)", (sid, uid, int(uid == a[0]), 8, 1))
        for player, kills, deaths, rating in [(a, 1, 3, 984.25), (b, 3, 1, 1016.5)]:
            snapshot = b""
            for view in (4, 6, 5):
                snapshot += HEADER.pack(player[0], view, 8)
                for key in (5000, 7000):
                    snapshot += encode(key, (1, kills)) + encode(key + 1, (1, deaths))
                    snapshot += encode(key + 2, (3, 61.3125))
                snapshot += encode(8000, (3, rating)) + encode(65534, (2, int(rating)))
            self.call(player, "rs3/stat-write", snapshot)
            self.call(player, "rs3/stat-write", snapshot)
            self.call(player, "stat-write", snapshot, 400)
        self.call(a, "rs3/stat-write", snapshot, 403)
        self.call(a, "rs3/stat-write", HEADER.pack(a[0], 4, 1) + encode(5002, (1, 12)), 400)
        self.call(a, "rs3/stat-write", HEADER.pack(a[0], 10, 1) + encode(8000, (3, 1)), 400)
        self.db = accounts.Accounts(self.db.path)
        self.assertEqual(struct.unpack("<Q16sI", self.call(b, "roster"))[2], 3)
        for view in (4, 5, 6):
            cols = struct.pack("<6H", 5000, 5001, 5002, 8000, 65534, 65535)
            query = BOARD.pack(0, 1, 7, view, 6) + cols
            board = self.call(a, "rs3/board", query)
            self.assertEqual(struct.unpack_from("<IQ", board), (2, b[0]))
            expected = (encode(5000, (1, 3)) + encode(5001, (1, 1)) + encode(5002, (3, 61.3125)) +
                        encode(8000, (3, 1016.5)) + encode(65534, (2, 1016)) + encode(65535, (1, 1)))
            self.assertEqual(board[28:124], expected)
            self.assertEqual(self.call(a, "rs3/stat-read", HEADER.pack(b[0], view, 6) + cols), expected)
            self.assertEqual(self.call(a, "board", query), bytes(4))
        self.assertIn("1 sessions", self.call(a, "rs3/stats"))
        self.assertIn("0 sessions", self.call(a, "stats"))
        # The same account can post a different score for the same view in Black Arrow.
        ba = HEADER.pack(a[0], 4, 2) + encode(25, (1, 11)) + encode(60, (3, 1200))
        self.call(a, "stat-write", ba, 403)
        sid = self.db.request("matches/create", a[1] + info)[1]
        with closing(sqlite3.connect(self.db.path)) as db, db:
            db.execute("INSERT INTO participation VALUES(?,?,?,?,?)", (sid, a[0], 1, 8, 1))
        self.call(a, "stat-write", ba)
        for prefix, key, kills, rank in (("", 25, 11, 1), ("rs3/", 7000, 1, 2)):
            read = HEADER.pack(a[0], 4, 2) + struct.pack("<HH", key, 65535)
            self.assertEqual(self.call(a, prefix + "stat-read", read),
                             encode(key, (1, kills)) + encode(65535, (1, rank)))
            self.assertIn("1 sessions", self.call(a, prefix + "stats"))
        self.call(b, "remove-id", str(a[0]).encode())
        self.assertFalse(self.call(a, "roster"))

    def test_rs3_coop_and_dedicated(self):
        a = self.Alpha
        for mode, dedicated, first, key in ((3, 0, 1, 3002), (8, 1, 7, 7500)):
            info = accounts.LISTING.pack(1, 3, 0, 0, 0, mode, dedicated, *([0] * 15), b"")
            self.db.request("matches/rs3/create", a[1] + info)
            for view in range(first, first + 3):
                field = encode(key, (3, 123.5))
                self.call(a, "rs3/stat-write", HEADER.pack(a[0], view, 2) + field + encode(8000, (3, 1000)))
                result = self.call(a, "rs3/board", BOARD.pack(0, 1, 7, view, 2) + struct.pack("<HH", key, 65535))
                self.assertEqual(result[28:], field + encode(65535, (1, 1)))

    def test_rs3_dedicated_uptime_recovery(self):
        clock = patch("accounts.time.time", return_value=int(time.time()))
        clock.start()
        self.addCleanup(clock.stop)
        a = self.Alpha
        info = accounts.LISTING.pack(1, 3, 0, 0, 0, 7, 1, *([0] * 15), b"")
        for raw, expected in ((120, 120), (60, 180), (240, 240)):
            self.db.request("matches/rs3/create", a[1] + info)
            with closing(sqlite3.connect(self.db.path)) as db, db:
                db.execute("UPDATE rs3_host_clock SET started=started-60")
            for counter in (raw, raw, raw - 1):
                body = HEADER.pack(a[0], 7, 3) + encode(7500, (3, counter))
                self.call(a, "rs3/stat-write", body + encode(8000, (3, counter)) + encode(65534, (2, counter)))
            result = self.call(a, "rs3/board", BOARD.pack(0, 1, 7, 7, 3) + struct.pack("<3H", 7500, 8000, 65534))
            self.assertEqual(result[28:], encode(7500, (3, expected)) + encode(8000, (3, expected)) +
                             encode(65534, (2, expected)))

    def test_rs3_survival_round_credit(self):
        a, b = self.Alpha, self.Bravo
        info = accounts.LISTING.pack(1, 1, 0, 0, 0, 6, *([0] * 16), b"")
        sid = self.db.request("matches/rs3/create", a[1] + info)[1]
        first = sid + struct.pack("<I", 1)
        self.call(a, "rs3/round-wins", first, 403)
        with closing(sqlite3.connect(self.db.path)) as db, db:
            for uid, _ in (a, b):
                db.execute("INSERT INTO participation VALUES(?,?,?,?,?)", (sid, uid, int(uid == a[0]), 6, 1))
        self.call(a, "round-wins", first, 403)
        self.call(a, "rs3/team-win", first, 403)
        # The replicated total can arrive after the stat write. Clients
        # report previous wins again, including after losing a round.
        for player, wins in ((b, 1), (a, 1), (b, 1), (a, 1), (b, 1), (b, 2), (b, 1)):
            self.call(player, "rs3/round-wins", sid + struct.pack("<I", wins))
        for player, kills, deaths, rating in ((a, 1, 2, 985.334), (b, 2, 1, 1014.666)):
            body = HEADER.pack(player[0], 4, 5)
            for key in (4000, 7000):
                body += encode(key, (1, kills)) + encode(key + 1, (1, deaths))
            self.call(player, "rs3/stat-write", body + encode(8000, (3, rating)))
        self.db.request("matches/rs3/delete", a[1] + sid)
        self.db = accounts.Accounts(self.db.path)
        self.call(a, "rs3/round-wins", first, 403)
        for player, rank, kills, deaths in ((a, 2, 1, 2), (b, 1, 2, 1)):
            record = self.call(player, "rs3/record")
            self.assertIn(f"Rank {rank}", record)
            self.assertIn(f"Kills {kills}   Deaths {deaths}   Rounds won {kills}", record)
            self.assertIn(record, self.call(player, "rs3/stats"))
            self.assertIn("Rounds won 0", self.call(player, "record"))

    def test_rs3_team_then_sharpshooter(self):
        red, green = self.Alpha, self.Bravo

        def host(mode):
            info = accounts.LISTING.pack(1, 1, 0, 0, 0, mode, *([0] * 16), b"")
            sid = self.db.request("matches/rs3/create", green[1] + info)[1]
            with closing(sqlite3.connect(self.db.path)) as db, db:
                for uid, _ in (red, green):
                    db.execute("INSERT INTO participation VALUES(?,?,?,?,?)", (sid, uid, int(uid == green[0]), mode, 1))
            return sid

        def snapshot(player, key, kills, deaths, total_kills, total_deaths, rating):
            fields = (encode(key, (1, kills)) + encode(key + 1, (1, deaths)) +
                      encode(7000, (1, total_kills)) + encode(7001, (1, total_deaths)) +
                      encode(8000, (3, rating)))
            self.call(player, "rs3/stat-write", b"".join(
                HEADER.pack(player[0], view, 5) + fields for view in (4, 6, 5)))

        team = host(7)
        for number, winner in enumerate((green, red, red), 1):
            report = team + struct.pack("<I", number)
            self.call(winner, "rs3/team-win", report)
            self.call(winner, "rs3/team-win", report)
            self.call(winner, "rs3/round-wins", report, 403)
        snapshot(red, 6000, 2, 1, 2, 1, 1017.334)
        snapshot(green, 6000, 1, 2, 1, 2, 982.666)
        self.assertIn("Rank 1", self.call(red, "rs3/record"))
        self.db.request("matches/rs3/delete", green[1] + team)

        sharp = host(8)
        snapshot(green, 5000, 2, 1, 3, 3, 998.993)
        snapshot(red, 5000, 1, 2, 3, 3, 1001.007)
        for _ in range(2):  # periodic updates are cumulative
            snapshot(green, 5000, 4, 1, 5, 3, 1029.7)
            snapshot(red, 5000, 1, 4, 3, 5, 970.3)
        self.assertIn("Rounds won 1", self.call(green, "rs3/record"))
        report = sharp + struct.pack("<I", 1)
        self.call(green, "rs3/team-win", report, 403)
        self.call(green, "rs3/round-wins", report)
        for player in (red, green):
            self.assertIn("Rounds won 2", self.call(player, "rs3/record"))
            self.assertIn("Rounds won 0", self.call(player, "record"))
        for view in (4, 5, 6):
            keys = (6000, 6001, 5000, 5001, 7000, 7001, 65535)
            query = BOARD.pack(0, 1, 2, view, len(keys)) + struct.pack("<7H", *keys)
            board = self.call(red, "rs3/board", query)
            expected = struct.pack("<I", 2)
            for player, tag, values in ((green, b"Bravo", (1, 2, 4, 1, 5, 3, 1)),
                                        (red, b"Alpha", (2, 1, 1, 4, 3, 5, 2))):
                expected += struct.pack("<Q16s", player[0], tag)
                expected += b"".join(encode(k, (1, v)) for k, v in zip(keys, values))
            self.assertEqual(board, expected)

    def test_team_round_credit(self):
        a, b = self.Alpha, self.Bravo
        info = accounts.LISTING.pack(1, 1, 0, 0, *([0] * 18), b"")
        for i, mode in enumerate((7, 9, 10), 1):
            sid = self.db.request("matches/create", a[1] + info)[1]
            report = sid + struct.pack("<I", 3)
            self.call(a, "team-win", report, 403)
            with closing(sqlite3.connect(self.db.path)) as db, db:
                db.execute("INSERT INTO participation VALUES(?,?,?,?,?)", (sid, a[0], 1, mode, 1))
            self.call(b, "team-win", report, 403)
            self.call(a, "round-wins", report, 403)
            self.call(a, "team-win", report)
            self.call(a, "team-win", report)
            self.assertIn(f"Rounds won {i}", self.call(a, "record"))
            self.assertIn("Rounds won 0", self.call(b, "record"))
            self.call(a, "team-win", sid + struct.pack("<I", 0), 400)
            self.db.request("matches/delete", a[1] + sid)
            self.call(a, "team-win", report, 403)

    def test_survival_wire_format(self):
        # The title sends doubles for both play time and ELO, and a
        # separate signed 64-bit score used by the native ranking display.
        a, b = self.Alpha, self.Bravo
        info = accounts.LISTING.pack(1, 1, 0, 0, *([0] * 18), b"")
        sid = self.db.request("matches/create", a[1] + info)[1]
        with closing(sqlite3.connect(self.db.path)) as db, db:
            for uid, _ in (a, b):
                db.execute("INSERT INTO participation VALUES(?,?,?,?,?)", (sid, uid, int(uid == a[0]), 6, 1))
        for player, kills, deaths, rating in [(a, 0, 1, 984), (b, 1, 0, 1016)]:
            snapshot = b""
            for view in (4, 6, 5):
                snapshot += HEADER.pack(player[0], view, 8)
                for key in (10, 25):
                    snapshot += struct.pack("<H2xIi4x", key, 1, kills)
                    snapshot += struct.pack("<H2xIi4x", key + 1, 1, deaths)
                    snapshot += struct.pack("<H2xId", key + 2, 3, 145.75)
                snapshot += struct.pack("<H2xId", 60, 3, rating + 0.25)
                snapshot += struct.pack("<H2xIq", 65534, 2, rating)
            self.call(player, "stat-write", snapshot)
        for view in (4, 5, 6):
            cols = struct.pack("<6H", 25, 26, 27, 60, 65534, 65535)
            top = self.call(a, "board", BOARD.pack(0, 1, 1, view, 6) + cols)
            self.assertEqual(struct.unpack_from("<IQ", top), (2, b[0]))
            self.assertEqual(struct.unpack_from("<d", top, 28 + 2 * 16 + 8)[0], 145.75)
            self.assertEqual(struct.unpack_from("<d", top, 28 + 3 * 16 + 8)[0], 1016.25)
            self.assertEqual(struct.unpack_from("<q", top, 28 + 4 * 16 + 8)[0], 1016)
        self.assertIn("Rank 2", self.call(a, "record"))
        self.assertIn("Kills 1   Deaths 0   Rounds won 0", self.call(b, "record"))

    def test_native_stats(self):
        a, b = self.Alpha, self.Bravo
        header = HEADER.pack(a[0], 4, 3)
        snapshot = header + encode(25, (1, 14)) + encode(26, (1, 3)) + encode(60, (3, 1520))
        self.call(a, "stat-write", snapshot, 403)
        self.call(b, "stat-write", snapshot, 403)
        info = accounts.LISTING.pack(1, 1, 0, 0, *([0] * 18), b"")
        sid = self.db.request("matches/create", a[1] + info)[1]
        with closing(sqlite3.connect(self.db.path)) as db, db:
            for uid, _ in (a, b):
                db.execute("INSERT INTO participation VALUES(?,?,?,?,?)", (sid, uid, int(uid == a[0]), 8, 1))
        self.assertEqual(len(self.call(a, "recent")), 24)
        for count in (1, 1, 2, 1):
            self.call(a, "round-wins", sid + struct.pack("<I", count))
        self.assertIn("Rounds won 2", self.call(a, "record"))
        self.assertIn("Rounds won 0", self.call(b, "record"))
        self.call(a, "round-wins", bytes(8) + struct.pack("<I", 1), 403)
        self.call(b, "round-wins", sid, 400)
        self.call(b, "round-wins", sid + bytes(4), 400)
        for _ in range(2):
            self.call(a, "stat-write", snapshot)
        self.call(a, "stat-write", snapshot[:-1], 400)
        self.call(a, "stat-write", snapshot + header, 400)
        cols = struct.pack("<HHH", 25, 26, 65535)
        result = self.call(b, "stat-read", header + cols)
        self.assertEqual(result, snapshot[16:48] + encode(65535, (1, 1)))
        board = self.call(b, "board", BOARD.pack(a[0], 1, 7, 4, 3) + cols)
        self.assertEqual(board, struct.pack("<IQ16s", 1, a[0], b"Alpha") + result)
        self.call(b, "board", BOARD.pack(b[0], 1, 7, 4, 3) + cols, 404)
        self.assertEqual(self.call(b, "board", BOARD.pack(0, 1, 7, 5, 3) + cols), bytes(4))

        # A higher rating leads even with fewer kills. Rank is assigned by
        # the service and a client cannot overwrite another player's total.
        self.call(b, "stat-write", snapshot, 403)
        second = HEADER.pack(b[0], 4, 3) + encode(25, (1, 7)) + encode(26, (1, 1)) + encode(60, (3, 1600))
        self.call(b, "stat-write", second)
        page = self.call(a, "board", BOARD.pack(0, 2, 1, 4, 3) + cols)
        self.assertEqual(page, struct.pack("<IQ16s", 2, a[0], b"Alpha") + snapshot[16:48] + encode(65535, (1, 2)))
        with closing(sqlite3.connect(self.db.path)) as db, db:
            db.execute("UPDATE matches SET expires=0")
        self.call(a, "stat-write", snapshot, 403)

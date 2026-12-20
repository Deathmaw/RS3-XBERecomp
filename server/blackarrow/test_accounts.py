import http.client
from contextlib import closing
import sqlite3
import tempfile
import threading
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from unittest.mock import patch

import accounts


class AccountTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.path = Path(tmp.name) / "test.sqlite3"
        self.db = accounts.Accounts(self.path)
        self.data = b"Test_User\nthrowaway-password"

    def test_persistence(self):
        status, reply = self.db.request("register", self.data)
        self.assertEqual(status, 200)
        restarted = accounts.Accounts(self.path)
        self.assertEqual(restarted.request("register", self.data.lower())[0], 409)
        self.assertEqual(restarted.request("login", self.data + b"x")[0], 401)
        status, login = restarted.request("login", self.data.lower())
        self.assertEqual(status, 200)
        self.assertEqual(login.split()[::2], reply.split()[::2])
        self.assertNotEqual(login.split()[1], reply.split()[1])
        self.assertNotIn(b"throwaway-password", self.path.read_bytes())
        self.assertNotIn(login.split()[1].encode(), self.path.read_bytes())

    def test_legacy_password(self):
        # Five accented code points qualified under the previous ten-byte rule.
        password = "\xe9".encode() * 5
        salt = bytes(16)
        with closing(sqlite3.connect(self.path)) as db, db:
            db.execute("INSERT INTO accounts VALUES(?,?,?,?)",
                       (123, "Legacy", salt, accounts.derive(password, salt)))
        self.assertEqual(self.db.request("login", b"Legacy\n" + password)[0], 200)
        self.assertEqual(self.db.request("register", b"Other\n" + password)[0], 400)

    def test_guest(self):
        request = self.db.request
        saved = request("register", self.data)[1].split()[1].encode()
        self.assertEqual(request("guest", b"test_user")[0], 409)
        self.assertEqual(request("guest", b"bad tag")[0], 400)
        first, token, tag = request("guest", b"Visitor")[1].encode().split()
        self.assertEqual(request("guest", b"visitor")[0], 409)
        self.assertEqual(request("register", tag + b"\nlong-password")[0], 409)
        self.assertEqual(request("login", tag + b"\nlong-password")[0], 401)
        self.assertEqual(request("community/create-team", token + b"Squad")[0], 403)
        self.assertEqual(request("community/request", saved + tag)[0], 404)
        self.assertEqual(request("community/request", token + b"Test_User")[0], 403)
        self.assertEqual(request("refresh", token)[0], 200)
        with patch("accounts.time.time", return_value=accounts.time.time() + accounts.GUEST_TTL + 1):
            self.assertEqual(request("refresh", token)[0], 401)
            second, new, _ = request("guest", tag)[1].encode().split()
            self.assertNotEqual(first, second)
            self.assertEqual(request("logout", new)[0], 204)
            self.assertEqual(request("register", tag + b"\nlong-password")[0], 200)

    def test_sessions(self):
        token = self.db.request("register", self.data)[1].split()[1].encode()
        self.assertEqual(self.db.request("refresh", token), (200, "OK"))
        self.assertEqual(self.db.request("logout", token)[0], 204)
        self.assertEqual(self.db.request("refresh", token)[0], 401)
        token = self.db.request("login", self.data)[1].split()[1].encode()
        with patch("accounts.time.time", return_value=2**40):
            self.assertEqual(self.db.request("refresh", token)[0], 401)

    def test_registration_race(self):
        with ThreadPoolExecutor(2) as pool:
            codes = pool.map(lambda data: self.db.request("register", data)[0], [self.data, self.data.lower()])
            self.assertEqual(sorted(codes), [200, 409])

    def test_community(self):
        a = self.db.request("register", self.data)[1].split()[1].encode()
        b = self.db.request("register", b"Second\nthrowaway-password")[1].split()[1].encode()

        def call(token, action, text="", expected=200):
            status, body = self.db.request("community/" + action, token + text.encode())
            self.assertEqual(status, expected, action)
            return body

        call(a, "request", "second")
        call(a, "accept", "Second", 403)
        call(a, "message", "Second\nHello", 403)
        call(a, "presence", "playing")
        self.assertNotIn("Playing", call(b, "friends"))
        call(b, "accept", "Test_User")
        self.assertIn("Playing", call(b, "friends"))
        with patch("accounts.time.time", return_value=accounts.time.time() + 80):
            self.assertIn("Offline", call(b, "friends"))
        call(a, "presence", "offline")
        self.assertIn("Offline", call(b, "friends"))
        call(a, "message", "Second\nHello")
        call(a, "message", "Second\nHey\nthere", 400)
        self.db = accounts.Accounts(self.path)
        self.assertIn("Hello", call(b, "inbox"))
        self.assertNotIn("Hello", call(a, "inbox"))
        call(a, "create", "Rainbow")
        call(b, "join", "Rainbow", 403)
        call(a, "invite", "Second")
        call(b, "join", "Rainbow")
        self.assertIn("Test_User (captain)", call(b, "squad"))
        call(a, "leave")
        self.assertIn("Second (captain)", call(b, "squad"))
        call(b, "leave")
        call(b, "create", "Rainbow")
        call(b, "remove", "Test_User")
        call(a, "message", "Second\nHello", 403)
        self.db.request("logout", b)
        call(b, "inbox", expected=401)

    def test_activity(self):
        with accounts.server(self.path, 0) as server, self.assertLogs("rs3.live", level="INFO") as logs:
            worker = threading.Thread(target=server.serve_forever)
            worker.start()
            try:
                def post(action, data):
                    with closing(http.client.HTTPConnection(*server.server_address, timeout=5)) as client:
                        client.request("POST", "/v1/" + action, data)
                        return client.getresponse().read()
                token = post("register", self.data).split()[1]
                post("community/message", token + b"Second\nprivate-text")
                post("matches/create", token + accounts.LISTING.pack(1, 1, 0, 0, *([0] * 18), b""))
            finally:
                server.shutdown()
                worker.join()
        output = "\n".join(logs.output)
        for value in ("Test_User", "Account created", "Community / message", "Create game", "players=1/2"):
            self.assertIn(value, output)
        for value in ("throwaway-password", token.decode(), "private-text"):
            self.assertNotIn(value, output)

    def test_http(self):
        with accounts.server(self.path, 0) as server:
            worker = threading.Thread(target=server.serve_forever)
            worker.start()
            try:
                for data, code in [(b"12a\n0123456789", 400), (b"Aaa\nshort", 400),
                                   (b"x" * 145, 400), (b"Nine\n" + "\xe9".encode() * 9, 400),
                                   (b"Ten\n" + "\xe9".encode() * 10, 200),
                                   (b"Max\n" + "\U0001f600".encode() * 128, 200),
                                   (b"Over\n" + b"a" * 129, 400), (self.data, 200)]:
                    with closing(http.client.HTTPConnection(*server.server_address, timeout=5)) as client:
                        client.request("POST", "/v1/register", data)
                        self.assertEqual(client.getresponse().status, code)
            finally:
                server.shutdown()
                worker.join()

    def test_health(self):
        from dedicated import health
        from relay import Relay
        previous = None
        for _ in range(2):
            with accounts.server(self.path, 0) as server:
                url = f"http://127.0.0.1:{server.server_port}"
                worker = threading.Thread(target=server.serve_forever)
                worker.start()
                try:
                    self.assertIsNone(health(url))
                    with Relay(self.path, ("127.0.0.1", 0)) as relay:
                        server.relay = relay
                        self.assertEqual(health(url), server.run_id)
                        self.assertNotEqual(server.run_id, previous)
                        previous = server.run_id
                    self.assertIsNone(health(url))
                finally:
                    server.shutdown()
                    worker.join()

    def test_dedicated_replacement(self):
        request = self.db.request
        def login():
            return request("login", self.data)[1].split()[1].encode()

        original = request("register", self.data)[1].split()[1].encode()
        other = request("register", b"Visitor\nthrowaway-password")[1].split()[1].encode()
        host = accounts.LISTING.pack(0, 4, 0, 0, 0, 8, 1, *([0] * 15), b"")
        listen = accounts.LISTING.pack(1, 3, 0, 0, 0, 8, 0, *([0] * 15), b"")
        old = request("matches/create", original + host)[1]
        unrelated = request("matches/create", other + host)[1]
        local = request("matches/create", login() + listen)[1]
        new = request("matches/create", login() + host)[1]
        self.assertNotEqual(old, new)
        with closing(sqlite3.connect(self.path)) as db:
            ids = {row[0] for row in db.execute("SELECT id FROM matches")}
        self.assertEqual(ids, {new, local, unrelated})
        self.assertEqual(request("matches/heartbeat", original + old)[0], 404)

    def test_match_directory(self):
        request = self.db.request
        host = request("register", self.data)[1].split()[1].encode()
        other = request("register", b"Visitor\nthrowaway-password")[1].split()[1].encode()
        attrs = [0] * 18
        attrs[14] = 4
        attrs[1] = 3
        attrs[17] = 2
        info = accounts.LISTING.pack(1, 7, 0, 0, *attrs, b"")
        def search(token, mode=accounts.ANY, category=accounts.ANY):
            filters = accounts.FILTERS.pack(4, mode, category, 0, 16, *([accounts.ANY] * 4))
            return request("matches/search", token + filters)

        self.assertEqual(request("matches/create", b"x"*64 + info)[0], 401)
        self.assertEqual(request("matches/create", host + info[:-1])[0], 400)
        status, sid = request("matches/create", host + info)
        self.assertEqual(status, 200)
        old = sid
        status, sid = request("matches/create", host + info)
        self.assertEqual(status, 200)
        self.assertNotEqual(old, sid)
        self.assertEqual(request("matches/delete", host + old)[0], 404)
        self.assertEqual(search(host), (200, b""))
        self.assertEqual(search(other, category=3), (200, b""))
        self.assertTrue(search(other, category=2)[1])
        self.assertEqual(search(other, 2), (200, b""))
        self.assertEqual(search(other, 3), (200, sid + info + "Test_User".encode("utf-16le").ljust(34, b"\0")))
        for action in ("update", "heartbeat", "delete"):
            self.assertEqual(request("matches/" + action, other + sid)[0], 404)
        full = accounts.LISTING.pack(8, 0, 0, 0, *attrs, b"")
        self.assertEqual(request("matches/update", host + sid + full)[0], 200)
        self.assertEqual(search(other), (200, b""))
        self.assertEqual(request("matches/heartbeat", host + sid)[0], 200)
        self.assertEqual(request("matches/delete", host + sid)[0], 200)
        sid = request("matches/create", host + info)[1]
        with patch("accounts.time.time", return_value=accounts.time.time() + accounts.LEASE + 1):
            self.assertEqual(search(other), (200, b""))
        request("matches/create", host + info)
        request("logout", host)
        self.assertEqual(search(other), (200, b""))

import http.client
from contextlib import closing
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

    def test_http(self):
        with accounts.server(self.path, 0) as server:
            worker = threading.Thread(target=server.serve_forever)
            worker.start()
            try:
                for data, code in [(b"12a\n0123456789", 400), (b"Aaa\nshort", 400),
                                   (b"x" * 145, 400), (self.data, 200)]:
                    with closing(http.client.HTTPConnection(*server.server_address, timeout=5)) as client:
                        client.request("POST", "/v1/register", data)
                        self.assertEqual(client.getresponse().status, code)
            finally:
                server.shutdown()
                worker.join()

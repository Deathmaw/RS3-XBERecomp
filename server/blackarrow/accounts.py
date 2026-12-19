"""RS3 community accounts. Run behind a TLS proxy for non-local clients."""
import argparse
import hashlib
import hmac
import re
import secrets
import sqlite3
import threading
import time
from contextlib import closing
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

TAG = re.compile(r"[A-Za-z][A-Za-z0-9_]{2,14}")
SESSION_TTL = 1800


def digest(value):
    return hashlib.sha256(value).digest()


def derive(password, salt):
    return hashlib.scrypt(password, salt=salt, n=2**15, r=8, p=2, maxmem=64 << 20)


class Accounts:
    def __init__(self, path):
        self.path = path
        with closing(sqlite3.connect(path)) as db:
            db.executescript("""
                PRAGMA journal_mode=WAL;
                CREATE TABLE IF NOT EXISTS accounts (
                    id INTEGER PRIMARY KEY, tag TEXT UNIQUE COLLATE NOCASE NOT NULL,
                    salt BLOB NOT NULL, verifier BLOB NOT NULL);
                CREATE TABLE IF NOT EXISTS sessions (
                    digest BLOB PRIMARY KEY, account INTEGER NOT NULL REFERENCES accounts(id),
                    expires INTEGER NOT NULL);
            """)

    def request(self, action, data):
        with closing(sqlite3.connect(self.path, timeout=5)) as db, db:
            now = int(time.time())
            if action in ("refresh", "logout"):
                if not re.fullmatch(rb"[0-9a-f]{64}", data):
                    return 400, ""
                key = digest(data)
                if action == "logout":
                    db.execute("DELETE FROM sessions WHERE digest=?", (key,))
                    return 204, ""
                cur = db.execute("UPDATE sessions SET expires=? WHERE digest=? AND expires>?",
                                 (now + SESSION_TTL, key, now))
                return (200, "OK") if cur.rowcount else (401, "")
            if action not in ("register", "login"):
                return 404, ""
            tag, _, password = data.partition(b"\n")
            try:
                tag = tag.decode("ascii")
            except UnicodeError:
                return 400, ""
            if not TAG.fullmatch(tag) or not 10 <= len(password) <= 128 or b"\0" in password:
                return 400, ""
            row = db.execute("SELECT id,tag,salt,verifier FROM accounts WHERE tag=?", (tag,)).fetchone()
            salt = row[2] if row else secrets.token_bytes(16)
            verifier = derive(password, salt)
            if action == "register":
                if row:
                    return 409, ""
                uid = secrets.randbits(62) + 1
                try:
                    db.execute("INSERT INTO accounts VALUES(?,?,?,?)", (uid, tag, salt, verifier))
                except sqlite3.IntegrityError:
                    return 409, ""
            else:
                if not row or not hmac.compare_digest(row[3], verifier):
                    return 401, ""
                uid, tag = row[:2]
            token = secrets.token_hex(32)
            db.execute("DELETE FROM sessions WHERE expires<=?", (now,))
            db.execute("INSERT INTO sessions VALUES(?,?,?)",
                       (digest(token.encode()), uid, now + SESSION_TTL))
            return 200, f"{uid:016x} {token} {tag}"


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass  # Do not log request bodies, headers or URLs.

    def do_POST(self):
        self.connection.settimeout(5)
        size = self.headers.get("Content-Length", "")
        if not re.fullmatch(r"[0-9]{1,3}", size) or not 1 <= int(size) <= 144:
            return self.reply(400)
        if not self.path.startswith("/v1/"):
            return self.reply(404)
        if not self.server.slots.acquire(blocking=False):
            return self.reply(503)
        try:
            data = self.rfile.read(int(size))
            if len(data) != int(size):
                return self.reply(400)
            try:
                status, body = self.server.accounts.request(self.path[4:], data)
            except sqlite3.Error:
                return self.reply(503)
            self.reply(status, body)
        finally:
            self.server.slots.release()

    def reply(self, status, text=""):
        payload = text.encode("ascii")
        self.send_response(status)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)


def server(path, port):
    accounts = Accounts(path)
    http = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    http.accounts = accounts
    http.slots = threading.BoundedSemaphore(4)
    return http


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--db", type=Path, default=Path(__file__).with_name("accounts.sqlite3"))
    parser.add_argument("--port", type=int, default=30741)
    args = parser.parse_args()
    with server(args.db, args.port) as http:
        print(f"RS3 community accounts listening on http://127.0.0.1:{http.server_port}", flush=True)
        try:
            http.serve_forever()
        except KeyboardInterrupt:
            pass

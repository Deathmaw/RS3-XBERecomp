"""RS3 community accounts. Run behind a TLS proxy for non-local clients."""
import argparse
import activity
import community
from activity import log
from relay import Relay
import hashlib
import hmac
import re
import secrets
import sqlite3
import struct
import threading
import time
from contextlib import closing
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

TAG = re.compile(r"[A-Za-z][A-Za-z0-9_]{2,14}")
SESSION_TTL = 1800
GUEST_TTL = 120


def purge_guests(db, now):
    # An empty verifier identifies a temporary name reservation. A guest
    # never has a credential and cannot be reached by password login.
    db.execute("DELETE FROM presence WHERE until<=?", (now,))
    db.execute("DELETE FROM matches WHERE expires<=?", (now,))
    db.execute('''DELETE FROM sessions WHERE expires<=? AND account IN
                  (SELECT id FROM accounts WHERE length(verifier)=0)''', (now,))
    db.execute('''DELETE FROM accounts WHERE length(verifier)=0
                  AND NOT EXISTS(SELECT 1 FROM sessions WHERE account=accounts.id)''')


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
                CREATE TABLE IF NOT EXISTS matches (
                    id BLOB PRIMARY KEY, owner BLOB UNIQUE NOT NULL,
                    info BLOB NOT NULL, expires INTEGER NOT NULL);
                CREATE TABLE IF NOT EXISTS accounts (
                    id INTEGER PRIMARY KEY, tag TEXT UNIQUE COLLATE NOCASE NOT NULL,
                    salt BLOB NOT NULL, verifier BLOB NOT NULL);
                CREATE TABLE IF NOT EXISTS sessions (
                    digest BLOB PRIMARY KEY, account INTEGER NOT NULL REFERENCES accounts(id),
                    expires INTEGER NOT NULL);
            """)
            db.executescript(community.SCHEMA)

    def request(self, action, data):
        with closing(sqlite3.connect(self.path, timeout=5)) as db, db:
            now = int(time.time())
            if action.startswith("community/"):
                return community.request(db, action[10:], digest(data[:64]), data[64:], now)
            if action.startswith("matches/"):
                return match_request(db, action[8:], data, now)
            if action in ("refresh", "logout"):
                if not re.fullmatch(rb"[0-9a-f]{64}", data):
                    return 400, ""
                key = digest(data)
                if action == "logout":
                    db.execute("DELETE FROM matches WHERE owner=?", (key,))
                    db.execute("DELETE FROM presence WHERE session=?", (key,))
                    db.execute("DELETE FROM sessions WHERE digest=?", (key,))
                    purge_guests(db, now)
                    return 204, ""
                cur = db.execute("""UPDATE sessions SET expires=? + CASE WHEN account IN
                    (SELECT id FROM accounts WHERE length(verifier)=0) THEN ? ELSE ? END
                    WHERE digest=? AND expires>?""", (now, GUEST_TTL, SESSION_TTL, key, now))
                return (200, "OK") if cur.rowcount else (401, "")
            if action == "guest":
                try:
                    tag = data.decode("ascii")
                except UnicodeError:
                    return 400, ""
                if not TAG.fullmatch(tag):
                    return 400, ""
                db.execute("BEGIN IMMEDIATE")
                purge_guests(db, now)
                uid = secrets.randbits(62) + 1
                try:
                    db.execute("INSERT INTO accounts VALUES(?,?,?,?)", (uid, tag, b"", b""))
                except sqlite3.IntegrityError:
                    return 409, ""
                token = secrets.token_hex(32)
                db.execute("INSERT INTO sessions VALUES(?,?,?)",
                           (digest(token.encode()), uid, now + GUEST_TTL))
                return 200, f"{uid:016x} {token} {tag}"
            if action not in ("register", "login"):
                return 404, ""
            tag, _, password = data.partition(b"\n")
            try:
                tag = tag.decode("ascii")
                characters = len(password.decode("utf-8"))
            except UnicodeError:
                return 400, ""
            legacy = action == "login" and 10 <= len(password) <= 128
            if not TAG.fullmatch(tag) or not (10 <= characters <= 128 or legacy) or b"\0" in password:
                return 400, ""
            if action == "register":
                purge_guests(db, now)
                db.commit()
            row = db.execute("SELECT id,tag,salt,verifier FROM accounts WHERE tag=?", (tag,)).fetchone()
            salt = row[2] if row and row[3] else secrets.token_bytes(16)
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
                if not row or not row[3] or not hmac.compare_digest(row[3], verifier):
                    return 401, ""
                uid, tag = row[:2]
            token = secrets.token_hex(32)
            db.execute("DELETE FROM sessions WHERE expires<=?", (now,))
            db.execute("DELETE FROM presence WHERE until<=?", (now,))
            db.execute("INSERT INTO sessions VALUES(?,?,?)",
                       (digest(token.encode()), uid, now + SESSION_TTL))
            return 200, f"{uid:016x} {token} {tag}"


# Slots, eighteen numeric attributes indexed in the title's publication order,
# and a bounded UTF-16 lobby label. No pointers or network addresses cross the API.
LISTING = struct.Struct("<4I18I66s")
FILTERS = struct.Struct("<9I")
ANY = 0xffffffff
LEASE = 90


def accepts(info, query):
    used, free, private, reserved, *attrs = LISTING.unpack(info)
    version, mode, category, minimum, maximum, *options = query
    if not free or not minimum <= used + free + private + reserved <= maximum:
        return False
    # Procedure 3. The original service's optional filter mapping is provisional.
    fields = (attrs[14], attrs[1], attrs[17], attrs[6], attrs[2], attrs[8], attrs[13])
    return all(want == ANY or want == got
               for want, got in zip((version, mode, category, *options), fields))


def match_request(db, action, data, now):
    # Reserve one byte in the opaque session ID for the game. Keep the
    # original prefix and API for existing Black Arrow installations.
    game = b"\x81" if action.startswith("rs3/") else b"\x80"
    action = action.removeprefix("rs3/")
    token, body = data[:64], data[64:]
    if not re.fullmatch(rb"[0-9a-f]{64}", token):
        return 401, ""
    owner = digest(token)
    db.execute("BEGIN IMMEDIATE")
    if not db.execute("SELECT 1 FROM sessions WHERE digest=? AND expires>?", (owner, now)).fetchone():
        return 401, ""
    db.execute("DELETE FROM matches WHERE expires<=?", (now,))
    if action == "search":
        if len(body) != FILTERS.size:
            return 400, ""
        filters = FILTERS.unpack(body)
        results = []
        for sid, info, tag in db.execute(
                "SELECT m.id,m.info,a.tag FROM matches m JOIN sessions s ON s.digest=m.owner "
                "JOIN accounts a ON a.id=s.account WHERE m.owner<>? AND s.expires>? AND substr(m.id,1,1)=? "
                "ORDER BY m.expires DESC,m.id", (owner, now, game)):
            if accepts(info, filters):
                results.append(sid + info + tag.encode("utf-16le").ljust(34, b"\0"))
                if len(results) == 30:
                    break
        return 200, b"".join(results)
    if action not in ("create", "update", "delete", "heartbeat"):
        return 404, ""
    if action != "create":
        sid, body = body[:8], body[8:]
        if sid[:1] != game or not db.execute("SELECT 1 FROM matches WHERE id=? AND owner=?", (sid, owner)).fetchone():
            return 404, ""
        if action in ("delete", "heartbeat"):
            if body:
                return 400, ""
            if action == "delete":
                db.execute("DELETE FROM matches WHERE id=?", (sid,))
            else:
                db.execute("UPDATE matches SET expires=? WHERE id=?", (now + LEASE, sid))
            return 200, b""
    if len(body) != LISTING.size:
        return 400, ""
    values = LISTING.unpack(body)
    if not 1 <= sum(values[:4]) <= 16 or max(values[4:-1]) > 65535:
        return 400, ""
    try:
        label = values[-1].decode("utf-16le").rstrip("\0")
    except UnicodeError:
        return 400, ""
    if len(label) > 32 or not label.isprintable() or not values[-1].endswith(b"\0\0"):
        return 400, ""
    if action == "create":
        # A restarted dedicated host signs in with a fresh session. Retire
        # its previous dedicated listing before publishing the replacement.
        if values[6] == 1:
            db.execute("""DELETE FROM matches WHERE substr(id,1,1)=? AND substr(info,25,4)=?
                          AND owner IN (SELECT digest FROM sessions WHERE account=(
                              SELECT account FROM sessions WHERE digest=?))""",
                       (game, struct.pack("<I", 1), owner))
        sid = game + secrets.token_bytes(7)
        if game == b"\x81" and values[6] == 1:
            # A saved dedicated reboot may contain old uptime counters.
            db.execute("DELETE FROM rs3_host_clock WHERE room NOT IN (SELECT id FROM matches)")
            db.executemany("INSERT INTO rs3_host_clock VALUES(?,?,?,NULL)",
                           [(sid, view, now) for view in (7, 8, 9)])
    db.execute("INSERT INTO matches VALUES(?,?,?,?) ON CONFLICT(owner) DO UPDATE SET "
               "id=excluded.id,info=excluded.info,expires=excluded.expires", (sid, owner, body, now + LEASE))
    return 200, sid


EVENTS = {
    "guest": "Guest sign-in", "register": "Account created / login", "login": "Sign in", "logout": "Sign out",
    "refresh": "Session refresh", "matches/create": "Create game", "matches/update": "Update game",
    "matches/delete": "Close game", "matches/search": "Search games",
    "matches/heartbeat": "Game heartbeat", "matches/route": "Relay admission",
    **{"community/" + name: "Community / " + name for name in community.ACTIONS},
}


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass  # Do not log request bodies, headers or URLs.

    def do_GET(self):
        # No account or lobby data. A new ID means all old relay grants
        # were invalidated, even if the outage fell between two probes.
        if self.path != "/v1/health":
            self.send_error(404)
            return
        relay = getattr(self.server, "relay", None)
        ready = relay and relay.thread.is_alive() and time.monotonic() - relay.last_poll < 10
        payload = self.server.run_id if ready else b""
        self.send_response(200 if ready else 503)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def do_POST(self):
        self.actor = "-"
        self.details = ""
        self.event = "Unknown request"
        self.quiet = False
        self.connection.settimeout(5)
        size = self.headers.get("Content-Length", "")
        limit = 8192 if self.path in ("/v1/community/stat-write", "/v1/community/stat-read",
                                      "/v1/community/rs3/stat-write", "/v1/community/rs3/stat-read") else 256
        if self.path in ("/v1/community/create-profile", "/v1/community/edit-profile"):
            limit = 1024
        if self.path in ("/v1/register", "/v1/login"):
            limit = 15 + 1 + 128 * 4
        if not re.fullmatch(r"[0-9]{1,4}", size) or not 1 <= int(size) <= limit:
            return self.reply(400)
        if not self.path.startswith("/v1/"):
            return self.reply(404)
        rs3 = self.path.startswith("/v1/matches/rs3/")
        action = self.path[4:].replace("matches/rs3/", "matches/", 1) if rs3 else self.path[4:]
        self.event = ("RS3 " if rs3 else "") + EVENTS.get(action, "Unknown request")
        if action == "register":
            self.event = "Registration"

        # Native sign-in starts presence, roster, squad, recent and inbox
        # requests together. Allow short bursts to drain through the same
        # bounded worker pool. Dedicated hosts also publish during this burst.
        if not self.server.slots.acquire(timeout=1 if action.startswith(("community/", "matches/")) else 0):
            return self.reply(503)
        try:
            data = self.rfile.read(int(size))
            if len(data) != int(size):
                return self.reply(400)
            try:
                if action in EVENTS and action not in ("register", "login", "guest"):
                    with closing(sqlite3.connect(self.server.accounts.path)) as db:
                        row = db.execute("""SELECT tag,state FROM sessions s JOIN accounts a ON s.account=a.id
                             LEFT JOIN presence p ON p.session=s.digest WHERE s.digest=? AND s.expires>?""",
                             (digest(data[:64]), int(time.time()))).fetchone()
                    if row:
                        self.actor = row[0]
                        if action == "community/presence":
                            self.quiet = bool(row[1]) and row[1].encode() == data[64:]
                if action == "matches/route" and hasattr(self.server, "relay"):
                    status, body = self.server.relay.grant(data, rs3=rs3)
                else:
                    status, body = self.server.accounts.request(self.path[4:], data)
            except sqlite3.Error:
                return self.reply(503)
            if status == 200:
                if action in ("register", "login", "guest"):
                    self.actor = body.split()[2]
                    self.event = EVENTS[action]
                elif action == "matches/search":
                    self.details = f"results={len(body) // (LISTING.size + 42)}"
                elif action in ("matches/create", "matches/update"):
                    used, free, private, reserved, *attrs = LISTING.unpack(data[-LISTING.size:])
                    self.details = (f"room={body.hex()[:8]} mode={attrs[1]} "
                                    f"players={used + private}/{used + free + private + reserved}")
                elif action == "matches/route":
                    self.details = f"room={data[64:].hex()[:8]} slot={body[0]}"
                elif action in ("matches/delete", "matches/heartbeat"):
                    self.details = f"room={data[64:].hex()[:8]}"
                elif action == "community/presence":
                    self.details = data[64:].decode("ascii")
            self.reply(status, body)
        finally:
            self.server.slots.release()

    def reply(self, status, text=""):
        if status >= 400 or not self.quiet:
            log.info("%3d  %-15s  %-23s %s", status, self.actor, self.event, self.details)
        payload = text if isinstance(text, bytes) else text.encode("ascii")
        self.send_response(status)
        self.send_header("Content-Type", "application/octet-stream" if isinstance(text, bytes) else "text/plain")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)


class AccountServer(ThreadingHTTPServer):
    next_cleanup = 0

    def service_actions(self):
        if time.monotonic() < self.next_cleanup:
            return
        self.next_cleanup = time.monotonic() + 30
        try:
            with closing(sqlite3.connect(self.accounts.path, timeout=0.05)) as db, db:
                purge_guests(db, int(time.time()))
        except sqlite3.OperationalError:
            log.warning("Guest cleanup deferred")


def server(path, port):
    accounts = Accounts(path)
    http = AccountServer(("127.0.0.1", port), Handler)
    http.run_id = secrets.token_hex(16).encode("ascii")
    http.accounts = accounts
    http.slots = threading.BoundedSemaphore(4)
    return http


if __name__ == "__main__":
    activity.configure()
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--db", type=Path, default=Path(__file__).with_name("accounts.sqlite3"))
    parser.add_argument("--port", type=int, default=30741)
    parser.add_argument("--udp-bind", default="127.0.0.1")
    parser.add_argument("--udp-port", type=int, help="UDP port, defaults to HTTP port")
    parser.add_argument("--watch", action="store_true", help="Restart the local service after crashes or freezes")
    args = parser.parse_args()
    if args.watch:
        import sys
        from dedicated import watch_backend
        if not 1 <= args.port <= 65535:
            parser.error("--watch requires a fixed port")
        try:
            watch_backend(Path(__file__).resolve(), [a for a in sys.argv[1:] if a != "--watch"], args.port)
        except KeyboardInterrupt:
            pass
        except OSError as error:
            parser.error(str(error))
        raise SystemExit(0)
    with server(args.db, args.port) as http, Relay(args.db, (args.udp_bind, args.udp_port or http.server_port)) as relay:
        # Live relay grants are process-local. A restart invalidates old rooms.
        with closing(sqlite3.connect(args.db)) as db, db:
            db.execute("DELETE FROM matches")
        http.relay = relay
        log.info("RS3 Live ready   HTTP 127.0.0.1:%d   UDP %s:%d", http.server_port, *relay.sock.getsockname())
        log.info("Time      HTTP  Gamertag         Event                    Details")
        try:
            http.serve_forever()
        except KeyboardInterrupt:
            pass

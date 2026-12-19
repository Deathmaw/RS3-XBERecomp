"""Authenticated, host-routed Black Arrow datagrams. No client-specified IPs."""
import hashlib
import hmac
import secrets
import socket
import sqlite3
import struct
import threading
import time
from contextlib import closing
from dataclasses import dataclass, field

HEADER = struct.Struct("<8sBBHQ")  # match, source, destination, game port, sequence
TAG = 16
MAX_PAYLOAD = 4096


def sign(key, direction, packet):
    return hmac.digest(key, direction + packet, "sha256")[:TAG]


@dataclass
class Peer:
    owner: bytes
    key: bytes = field(default_factory=lambda: secrets.token_bytes(32))
    endpoints: dict = field(default_factory=dict)
    outgoing: int = 0
    last_seen: float = field(default_factory=time.monotonic)


class Relay:
    def __init__(self, path, address):
        self.path = path
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(address)
        self.sock.settimeout(0.25)
        self.lock = threading.Lock()
        self.rooms = {}
        self.stopped = threading.Event()

    def grant(self, data):
        token, sid = data[:64], data[64:]
        if len(sid) != 8:
            return 400, b""
        owner = hashlib.sha256(token).digest()
        with closing(sqlite3.connect(self.path)) as db, self.lock:
            now = int(time.time())
            if not db.execute("SELECT 1 FROM sessions WHERE digest=? AND expires>?", (owner, now)).fetchone():
                return 401, b""
            row = db.execute("SELECT owner, info FROM matches WHERE id=? AND expires>?", (sid, now)).fetchone()
            if not row:
                return 404, b""
            room = self.rooms.setdefault(sid, {})
            used, free = struct.unpack_from("<II", row[1])
            if owner == row[0]:
                slot = 1
            else:
                if 1 not in room:
                    return 409, b""
                slot = next((i for i, peer in room.items() if peer.owner == owner), None)
                if slot is None:
                    if not free or len(room) - int(1 in room) >= used + free - 1:
                        return 409, b""
                    slot = next(i for i in range(2, 17) if i not in room)
            for members in self.rooms.values():
                for old, existing in list(members.items()):
                    if existing.owner == owner:
                        del members[old]
            room[slot] = peer = Peer(owner)
            return 200, bytes([slot]) + peer.key

    def expire(self):
        with closing(sqlite3.connect(self.path)) as db, self.lock:
            now = int(time.time())
            for sid, room in list(self.rooms.items()):
                if not db.execute("SELECT 1 FROM matches WHERE id=? AND expires>?", (sid, now)).fetchone():
                    del self.rooms[sid]
                    continue
                for i, peer in list(room.items()):
                    if (time.monotonic() - peer.last_seen > 30 or
                            not db.execute("SELECT 1 FROM sessions WHERE digest=? AND expires>?",
                                           (peer.owner, now)).fetchone()):
                        del room[i]

    def receive(self, raw, addr):
        if not HEADER.size + TAG <= len(raw) <= HEADER.size + TAG + MAX_PAYLOAD:
            return
        packet, mac = raw[:-TAG], raw[-TAG:]
        sid, src, dst, port, seq = HEADER.unpack_from(packet)
        if port not in (1000, 1010) or (dst and (src == dst or 1 not in (src, dst))):
            return
        with self.lock:
            room = self.rooms.get(sid, {})
            peer = room.get(src)
            if not peer or not hmac.compare_digest(mac, sign(peer.key, b"C", packet)):
                return
            if seq <= peer.endpoints.get(port, (0,))[0]:
                return
            peer.endpoints[port] = (seq, addr)
            peer.last_seen = time.monotonic()
            if not dst and packet[HEADER.size:] == b"leave":
                del room[src]
                return
            target = room.get(dst)
            if target and port in target.endpoints:
                # A returning player starts at sequence one with a fresh key.
                # Keep the host's receive counter increasing across slot reuse.
                target.outgoing += 1
                forwarded = HEADER.pack(sid, src, dst, port, target.outgoing) + packet[HEADER.size:]
                self.sock.sendto(forwarded + sign(target.key, b"S", forwarded), target.endpoints[port][1])

    def run(self):
        cleanup = time.monotonic()
        while not self.stopped.is_set():
            if time.monotonic() >= cleanup:
                try:
                    self.expire()
                except sqlite3.Error:
                    with self.lock:
                        self.rooms.clear()
                cleanup = time.monotonic() + 1
            try:
                self.receive(*self.sock.recvfrom(65535))
            except OSError:
                continue

    def __enter__(self):
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()
        return self

    def __exit__(self, *args):
        self.stopped.set()
        self.thread.join()
        self.sock.close()

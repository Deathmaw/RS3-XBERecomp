"""Authenticated, host-routed Black Arrow datagrams. No client-specified IPs."""
import hashlib
from activity import log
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
OFFER = struct.Struct("<B16s4sH")  # opposite slot, admission nonce, observed IPv4, UDP port
TAG = 16
MAX_PAYLOAD = 4096


def sign(key, direction, packet):
    return hmac.digest(key, direction + packet, "sha256")[:TAG]


@dataclass
class Peer:
    owner: bytes
    mode: int
    key: bytes = field(default_factory=lambda: secrets.token_bytes(32))
    endpoints: dict = field(default_factory=dict)
    direct: bytes = b""  # host seed or client nonce
    mapped: set = field(default_factory=set)
    offered: dict = field(default_factory=dict)
    outgoing: int = 0
    sent_game: bool = False
    received_game: bool = False
    counted: bool = False
    last_seen: float = field(default_factory=time.monotonic)


class Relay:
    def __init__(self, path, address):
        self.path = path
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(address)
        self.sock.settimeout(0.25)
        self.lock = threading.Lock()
        self.rooms = {}
        self.participants = []
        self.packets = 0
        self.volume = 0
        self.report_at = time.monotonic() + 15
        self.stopped = threading.Event()
        self.last_poll = time.monotonic()

    def grant(self, data, rs3=False):
        token, sid = data[:64], data[64:]
        direct = len(sid) == 10 and sid[8:] == b"D1"
        if direct:
            sid = sid[:8]
        if len(sid) != 8:
            return 400, b""
        if sid[0] != (0x81 if rs3 else 0x80):
            return 404, b""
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
            # Attribute 2 identifies dedicated mode. The server always
            # needs route 1 but occupies a player slot only on listen hosts.
            dedicated = struct.unpack_from("<I", row[1], 24)[0] == 1
            if owner == row[0]:
                slot = 1
            else:
                if 1 not in room:
                    return 409, b""
                slot = next((i for i, peer in room.items() if peer.owner == owner), None)
                if slot is None:
                    if not free or len(room) - 1 >= used + free - int(not dedicated):
                        return 409, b""
                    slot = next(i for i in range(2, 18) if i not in room)
            for old_id, members in self.rooms.items():
                for old, existing in list(members.items()):
                    if existing.owner == owner:
                        self.remove(old_id, members, old)
            room[slot] = peer = Peer(owner, struct.unpack_from("<I", row[1], 20)[0])
            reply = bytes([slot]) + peer.key
            if direct and slot == 1:
                peer.direct = secrets.token_bytes(32)
                reply += peer.direct
            elif direct and room[1].direct:
                peer.direct = secrets.token_bytes(16)
                # Deliver the pair key over the account connection only.
                reply += hmac.digest(room[1].direct, b"P" + bytes([slot]) + peer.direct, "sha256")
            return 200, reply

    def offer(self, sid, room, dst, src, port, nonce, endpoint):
        target = room[dst]
        target.outgoing += 1
        packet = HEADER.pack(sid, 0, dst, port, target.outgoing)
        packet += OFFER.pack(src, nonce, socket.inet_aton(endpoint[0]), endpoint[1])
        try:
            self.sock.sendto(packet + sign(target.key, b"S", packet), target.endpoints[port][1])
        except OSError:
            pass  # retry on the next registration

    def introduce(self, sid, room, slot, port):
        host, client = room.get(1), room[slot]
        if not (host and host.direct and client.direct and client.counted
                and port in host.endpoints and port in client.endpoints):
            return
        now = time.monotonic()
        if now - client.offered.get(port, -10) < 1:
            return
        client.offered[port] = now
        self.offer(sid, room, 1, slot, port, client.direct, client.endpoints[port][1])
        # Bit 7 enables a second probe to the fixed game port on the
        # observed host IP when the router confirmed a UPnP mapping.
        source = 0x81 if port in host.mapped else 1
        self.offer(sid, room, slot, source, port, client.direct, host.endpoints[port][1])

    def remove(self, sid, room, slot):
        departing = room.pop(slot)
        if not departing.direct:
            return
        for dst, other in room.items():
            if other.direct and 1 in (slot, dst):
                for port in other.endpoints:
                    self.offer(sid, room, dst, slot, port, bytes(16), ("0.0.0.0", 0))
                if slot == 1:
                    other.direct = b""

    def expire(self):
        with closing(sqlite3.connect(self.path)) as db, self.lock:
            now = int(time.time())
            for sid, room in list(self.rooms.items()):
                if not db.execute("SELECT 1 FROM matches WHERE id=? AND expires>?", (sid, now)).fetchone():
                    log.info("Relay closed   room=%s", sid.hex()[:8])
                    del self.rooms[sid]
                    continue
                for i, peer in list(room.items()):
                    if (time.monotonic() - peer.last_seen > 30 or
                            not db.execute("SELECT 1 FROM sessions WHERE digest=? AND expires>?",
                                           (peer.owner, now)).fetchone()):
                        self.remove(sid, room, i)
                        log.info("Relay timeout   room=%s slot=%d", sid.hex()[:8], i)
            pending, self.participants = self.participants, []
            if time.monotonic() >= self.report_at:
                if self.rooms or self.packets:
                    log.info("Relay 15s   rooms=%d peers=%d packets=%d bytes=%d",
                             len(self.rooms), sum(map(len, self.rooms.values())), self.packets, self.volume)
                self.packets = self.volume = 0
                self.report_at = time.monotonic() + 15
        if pending:
            try:
                with closing(sqlite3.connect(self.path, timeout=0.05)) as db, db:
                    db.executemany("""INSERT OR IGNORE INTO participation(match,player,hosted,mode,seen)
                        SELECT ?,s.account,?,?,? FROM sessions s JOIN accounts a ON a.id=s.account
                        WHERE s.digest=? AND length(a.verifier)>0""", pending)
            except sqlite3.Error:
                log.warning("Statistics write failed, retrying")
                with self.lock:
                    self.participants.extend(pending[:1024])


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
                log.info("Relay leave   room=%s slot=%d", sid.hex()[:8], src)
                self.remove(sid, room, src)
                return
            if not dst and src == 1 and peer.direct:
                if packet[HEADER.size:] == b"map":
                    peer.mapped.add(port)
                else:
                    peer.mapped.discard(port)
            if not dst and src != 1:
                self.introduce(sid, room, src, port)
            target = room.get(dst)
            if target and port in target.endpoints:
                # A returning player starts at sequence one with a fresh key.
                # Keep the host's receive counter increasing across slot reuse.
                target.outgoing += 1
                forwarded = HEADER.pack(sid, src, dst, port, target.outgoing) + packet[HEADER.size:]
                self.sock.sendto(forwarded + sign(target.key, b"S", forwarded), target.endpoints[port][1])
                self.packets += 1
                self.volume += len(packet) - HEADER.size
                if port == 1000 and len(packet) > HEADER.size:
                    client = target if src == 1 else peer
                    if src == 1:
                        client.received_game = True
                    else:
                        client.sent_game = True
                    if client.sent_game and client.received_game:
                        first = not client.counted
                        for slot, member in ((src, peer), (dst, target)):
                            if not member.counted:
                                member.counted = True
                                self.participants.append((sid, int(slot == 1), member.mode, int(time.time()), member.owner))
                                log.info("Gameplay traffic   room=%s slot=%d", sid.hex()[:8], slot)
                        if first:
                            for channel in client.endpoints:
                                self.introduce(sid, room, max(src, dst), channel)

    def run(self):
        cleanup = time.monotonic()
        while not self.stopped.is_set():
            self.last_poll = time.monotonic()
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

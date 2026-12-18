"""Private Black Arrow session directory. Python 3.11+, no dependencies."""
import argparse
import asyncio
import ipaddress
import logging
import struct

PORT = 30740
LIMIT = 32
TIMEOUT = 6
NETWORKS = tuple(map(ipaddress.ip_network, (
    "127.0.0.0/8", "10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16",
)))


def allowed(ip):
    return any(ip in network for network in NETWORKS)


class Directory:
    """A guest and its advertisement live only as long as its TCP connection."""

    def __init__(self, timeout=TIMEOUT):
        self.guests = {}
        self.timeout = timeout
        self.next_id = 1
        self.pending = 0

    async def handle(self, reader, writer):
        peer = ipaddress.IPv4Address(writer.get_extra_info("peername")[0])
        guest = None
        self.pending += 1
        try:
            if not allowed(peer) or self.pending > LIMIT * 2:
                return
            while True:
                async with asyncio.timeout(self.timeout):
                    message = await reader.readexactly(5)
                    if message[:4] != b"BA01" or message[4] > 1:
                        return
                    hosting = bool(message[4])
                    if guest is None:
                        if len(self.guests) >= LIMIT or peer in self.guests:
                            return
                        guest = self.next_id
                        self.next_id = guest % 0xffffffff + 1
                        logging.info("guest %d connected", guest)
                    if self.guests.get(peer) != hosting:
                        logging.info("guest %d %s", guest, "hosting" if hosting else "browsing")
                    self.guests[peer] = hosting
                    peers = [ip.packed for ip, host in self.guests.items()
                             if ip != peer and host != hosting]
                    writer.write(struct.pack("!4sIB", b"BA01", guest, len(peers)) + b"".join(peers))
                    await writer.drain()
                await asyncio.sleep(0.1)
        except (TimeoutError, asyncio.IncompleteReadError, ConnectionError):
            pass
        finally:
            self.pending -= 1
            if guest is not None:
                del self.guests[peer]
                logging.info("guest %d disconnected", guest)
            writer.close()


async def serve(bind):
    directory = Directory()
    server = await asyncio.start_server(directory.handle, str(bind), PORT, limit=1024)
    logging.info("Black Arrow directory listening on %s:%d", bind, PORT)
    async with server:
        await server.serve_forever()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bind", type=ipaddress.IPv4Address, default="127.0.0.1")
    args = parser.parse_args()
    if not allowed(args.bind):
        parser.error("Use a loopback or private LAN IPv4 address.")
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(message)s")
    try:
        asyncio.run(serve(args.bind))
    except KeyboardInterrupt:
        pass

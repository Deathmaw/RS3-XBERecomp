import asyncio
import ipaddress
import struct
import unittest

from directory import Directory, allowed


class Sessions(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.directory = Directory(timeout=1)
        self.server = await asyncio.start_server(self.directory.handle, "127.0.0.1", 0)
        self.port = self.server.sockets[0].getsockname()[1]

    async def asyncTearDown(self):
        self.server.close()
        await self.server.wait_closed()

    async def connect(self, ip):
        reader, writer = await asyncio.open_connection(
            "127.0.0.1", self.port, local_addr=(ip, 0))
        self.addCleanup(writer.close)
        return reader, writer

    async def poll(self, connection, hosting=False):
        reader, writer = connection
        writer.write(b"BA01" + bytes([hosting]))
        await writer.drain()
        async with asyncio.timeout(2):
            magic, guest, count = struct.unpack("!4sIB", await reader.readexactly(9))
            self.assertEqual(magic, b"BA01")
            self.assertGreater(guest, 0)
            return guest, [str(ipaddress.IPv4Address(await reader.readexactly(4)))
                           for _ in range(count)]

    async def test_advertise_search_and_rehost(self):
        a = await self.connect("127.0.0.1")
        b = await self.connect("127.0.0.2")
        guest, targets = await self.poll(a, True)
        self.assertEqual(targets, [])
        other, targets = await self.poll(b)
        self.assertNotEqual(guest, other)
        self.assertEqual(targets, ["127.0.0.1"])
        self.assertEqual(await self.poll(a, True), (guest, ["127.0.0.2"]))
        await self.poll(a, False)
        self.assertEqual(await self.poll(b), (other, []))
        await self.poll(b, True)
        self.assertEqual(await self.poll(a), (guest, ["127.0.0.2"]))
        b[1].close()
        await b[1].wait_closed()
        await asyncio.sleep(0.2)
        self.assertEqual(await self.poll(a), (guest, []))

    async def test_timeout_and_duplicate(self):
        host = await self.connect("127.0.0.1")
        await self.poll(host, True)
        duplicate = await self.connect("127.0.0.1")
        with self.assertRaises(asyncio.IncompleteReadError):
            await self.poll(duplicate)
        self.assertEqual(self.directory.guests, {ipaddress.IPv4Address("127.0.0.1"): True})
        self.assertEqual(await asyncio.wait_for(host[0].read(1), 2), b"")
        self.assertFalse(self.directory.guests)

    async def test_invalid(self):
        for ip in ("0.0.0.0", "203.0.113.1", "224.0.0.1"):
            self.assertFalse(allowed(ipaddress.ip_address(ip)))
        for packet in (b"BA02\x01", b"BA01\x02"):
            reader, writer = await self.connect("127.0.0.1")
            writer.write(packet)
            self.assertEqual(await asyncio.wait_for(reader.read(1), 2), b"")
            self.assertFalse(self.directory.guests)


if __name__ == "__main__":
    unittest.main()

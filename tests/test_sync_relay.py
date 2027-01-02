"""Local TLS tests for the optional Share snapshot relay."""
import asyncio
import base64
import json
from pathlib import Path
import secrets
import sqlite3
import ssl
import subprocess
import sys
import tempfile
import unittest

RELAY = "mauikit-share-relay"


async def send(writer, message):
    writer.write(json.dumps(message).encode() + b"\n")
    await writer.drain()


A, B, C = ("a" * 64, "b" * 64, "c" * 64)


class SyncRelayTest(unittest.IsolatedAsyncioTestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        root = Path(tmp.name)
        cert, key = root / "cert.pem", root / "key.pem"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                        "-nodes", "-days", "1", "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost",
                        "-keyout", key, "-out", cert], check=True, capture_output=True)
        cls.client_tls = ssl.create_default_context(cafile=cert)
        tokens = root / "tokens.json"
        cls.tokens = {i: secrets.token_hex(32) for i in (A, B, C)}
        tokens.write_text(json.dumps(cls.tokens))
        tokens.chmod(0o600)
        cls.args = [RELAY, "--cert", cert, "--key", key, "--tokens", tokens, "--port", "0"]
        cls.database = root / "snapshots.sqlite"

    async def start(self):
        self.server = await asyncio.create_subprocess_exec(*self.args, "--database", self.database,
                                                           stdout=asyncio.subprocess.PIPE)
        self.port = int(await asyncio.wait_for(self.server.stdout.readline(), 5))

    async def stop(self):
        if self.server.returncode is None:
            self.server.terminate()
        await asyncio.wait_for(self.server.wait(), 3)

    async def asyncSetUp(self):
        self.database.unlink(missing_ok=True)
        await self.start()
        self.db = sqlite3.connect(self.database, isolation_level=None)
        self.writers = []

    async def asyncTearDown(self):
        for writer in self.writers:
            writer.close()
        await asyncio.gather(*(asyncio.wait_for(w.wait_closed(), 2) for w in self.writers), return_exceptions=True)
        await self.stop()
        self.db.close()

    async def login(self, device, peers, token=None):
        reader, writer = await asyncio.wait_for(asyncio.open_connection("127.0.0.1", self.port,
                                                       ssl=self.client_tls, server_hostname="localhost"), 3)
        self.writers.append(writer)
        await send(writer, {"op": "hello", "id": device, "peers": peers,
                                  "token": token or self.tokens[device]})
        return reader, writer

    async def read(self, reader, op):
        msg = json.loads(await asyncio.wait_for(reader.readline(), 2))
        self.assertEqual(msg["op"], op)
        return msg

    async def put(self, writer, store, recipient=B):
        packet = base64.b64encode(secrets.token_bytes(100)).decode()
        await send(writer, {"op": "put", "to": recipient, "key": "tabs", "box": packet, "store": store})
        return packet

    async def test_live_and_reconnect(self):
        a, wa = await self.login(A, [B])
        self.assertEqual((await self.read(a, "ready"))["online"], [])
        b, wb = await self.login(B, [A])
        self.assertEqual((await self.read(b, "ready"))["online"], [A])
        await self.read(a, "online")
        packet = await self.put(wa, False)
        self.assertEqual((await self.read(b, "snapshot"))["box"], packet)
        wb.close()
        await self.read(a, "offline")
        b, wb = await self.login(B, [A])
        await self.read(b, "ready")
        await self.read(a, "online")
        await send(wb, {"op": "ping"})
        await self.read(b, "pong")
        self.assertEqual(self.db.execute("SELECT count(*) FROM pending").fetchone()[0], 0)

    async def test_offline_latest_only(self):
        a, wa = await self.login(A, [B])
        await self.read(a, "ready")
        await self.put(wa, True)
        latest = await self.put(wa, True)
        await send(wa, {"op": "ping"})
        await self.read(a, "pong")
        wa.close()
        await asyncio.wait_for(wa.wait_closed(), 2)
        b, wb = await self.login(B, [A])
        await self.read(b, "ready")
        self.assertEqual((await self.read(b, "snapshot"))["box"], latest)
        self.db.execute("UPDATE pending SET expires=0")
        await self.stop()
        await self.start()
        self.assertEqual(self.db.execute("SELECT count(*) FROM pending").fetchone()[0], 0)

    async def test_live_only_replaces_stored_snapshot(self):
        a, wa = await self.login(A, [B])
        await self.read(a, "ready")
        await self.put(wa, True)
        await self.put(wa, False)
        await send(wa, {"op": "ping"})
        await self.read(a, "pong")
        self.assertEqual(self.db.execute("SELECT count(*) FROM pending").fetchone()[0], 0)

    async def test_auth_and_scope(self):
        invalid, _ = await self.login(A, [B], self.tokens[C])
        self.assertEqual(await asyncio.wait_for(invalid.read(), 2), b"")
        a, wa = await self.login(A, [B])
        await self.read(a, "ready")
        b, wb = await self.login(B, [C])
        self.assertEqual((await self.read(b, "ready"))["online"], [])
        await self.put(wa, False)
        await send(wb, {"op": "ping"})
        await self.read(b, "pong")
        await self.put(wa, True, C)
        self.assertEqual(await asyncio.wait_for(a.read(), 2), b"")
        self.assertEqual(self.db.execute("SELECT count(*) FROM pending").fetchone()[0], 0)


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        RELAY = sys.argv.pop(1)
    unittest.main()

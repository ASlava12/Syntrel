"""Optional aiocoap integration. See examples/edge/README.md for the isolated test environment."""
import asyncio
from functools import partial
import json
from pathlib import Path
import select
import subprocess
import sys
import tempfile
from unittest.mock import patch

import aiocoap
import websockets

ORIGIN = "https://alpha.test"
HOST = "127.0.0.1"
PATH = "/.well-known/coap"


async def exercise(address):
    async def request(method, path, status, expected=b"", fmt=None, **options):
        msg = aiocoap.Message(code=method, uri=f"coap+ws://{address}/{path}", **options)
        reply = await asyncio.wait_for(client.request(msg).response, 8)
        assert reply.code == status, (method, path, status, reply.code)
        assert reply.payload == expected, (method, path, len(reply.payload))
        assert reply.opt.content_format == fmt, (method, path, reply.opt)

    # aiocoap leaves Origin unset. Supply the allowed Origin and resolve the test domain locally.
    connect = partial(websockets.connect, origin=ORIGIN, proxy=None, host=HOST)
    with patch.object(websockets, "connect", connect):
        for _ in range(2):
            client = await aiocoap.Context.create_client_context(transports=["ws"])
            try:
                await request(aiocoap.GET, "", aiocoap.CONTENT, b"ready", 0, accept=0)
                await request(aiocoap.GET, "", aiocoap.NOT_ACCEPTABLE, accept=42)
                await request(aiocoap.GET, "value", aiocoap.CONTENT, b"", 42, accept=42)
                data = bytes(range(256)) * 3
                await request(aiocoap.PUT, "value", aiocoap.CHANGED, payload=data, content_format=42)
                await request(aiocoap.GET, "value", aiocoap.NOT_ACCEPTABLE, accept=0)
                await request(aiocoap.GET, "value", aiocoap.CONTENT, data, 42, accept=42)
                await request(aiocoap.GET, "missing", aiocoap.NOT_FOUND, accept=42)
            finally:
                await asyncio.wait_for(client.shutdown(), 8)


def main(cli):
    src = Path(__file__).resolve().parents[2] / "examples/edge/src"
    with tempfile.TemporaryDirectory() as work:
        app = Path(work) / "edge"
        manifest = Path(work) / "sites.json"
        args = ["--package", src / "package.nlpkg", src / "ws_coap.lsyn"]
        subprocess.run([cli, "build", *args[:2], "-O2", args[2], app], check=True, timeout=90)
        for host in (HOST, "alpha.test"):
            manifest.write_text(json.dumps([dict(host=host, owner="alice", routes=[dict(path=PATH, body="coap")])]))
            for command in [[app], [cli, "start", *args], [cli, "start-jit", *args]]:
                with subprocess.Popen([*command, manifest, host, PATH, ORIGIN, "alice"],
                                      stdout=subprocess.PIPE) as server:
                    try:
                        assert select.select([server.stdout], [], [], 20)[0], "server startup timeout"
                        address = server.stdout.readline().strip().decode()
                        assert address.startswith(HOST + ":") and address.split(":")[1].isdigit(), address
                        asyncio.run(exercise(host + ":" + address.split(":")[1]))
                        print(host, command[1] if len(command) > 1 else "AOT", "OK")
                    finally:
                        server.terminate()


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())

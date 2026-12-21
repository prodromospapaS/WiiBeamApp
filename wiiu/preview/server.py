"""The real WiiBeam server with made-up games, and a converter that only pretends to work."""
import asyncio
import hashlib
import os
import struct
import sys
import tempfile
from pathlib import Path

import make_disc
from aiohttp import web as aioweb
from wiibeam import convert, web
from wiibeam.jobs import JobQueue
from wiibeam.store import Store

GAMES = sys.argv[1].split(",")


def build(disc, mode, store, out, progress, cancel, artwork):
    out.mkdir(parents=True)
    if disc.game_id == GAMES[1]:
        raise convert.ConvertError("This disc dump is damaged. Dump the disc again and replace the file.")
    for i in range(50):
        progress("Converting the disc", i / 50)
        if cancel.wait(0.1):
            raise convert.Cancelled
    files = []
    for n in range(3):
        data = os.urandom(1024) * 100000
        (out / f"0000000{n}.app").write_bytes(data)
        files.append({"name": f"0000000{n}.app", "size": len(data), "sha256": hashlib.sha256(data).hexdigest()})
    return files


async def main():
    root = Path(tempfile.mkdtemp())
    (root / "data").mkdir()
    store = Store(root / "data", root / "share")
    for n, game in enumerate(GAMES):
        head = bytearray(0x80)
        head[:6] = game.encode()
        struct.pack_into(">I", head, 0x18, 0x5D1C9EA3)
        with (store.games / f"{game}.iso").open("wb") as f:
            f.write(head)
            f.truncate(4_699_979_776 - n * 10 ** 8)
    store.set_keys = lambda keys: setattr(store, "keys", lambda: keys)
    make_disc.base_title(Path(os.environ["PREVIEW_BASE"]))
    store._code, store._attempts = ("ABCD2345", 9e12), 0
    runner = aioweb.AppRunner(web.console_app(store, JobQueue(store, "covers" in sys.argv, build)))
    await runner.setup()
    await aioweb.TCPSite(runner, "127.0.0.1", 8098).start()
    print("ready", flush=True)
    await asyncio.Event().wait()


asyncio.run(main())

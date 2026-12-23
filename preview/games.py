"""Made-up games for the preview: one that really converts, one that is damaged, and some that are only headers."""
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "/src/tests")
import make_disc

games = Path(sys.argv[1])
games.mkdir(parents=True)
make_disc.base_title(Path("/tmp/base"))
make_disc.disc_tree(Path("/tmp/tree"), b"RSPE01")
subprocess.run(["wit", "copy", "/tmp/tree", "--DEST", "/tmp/game.iso", "--iso", "--trunc", "--links", "-q"], check=True)
subprocess.run(["nodtool", "convert", "-c", "zstd:3", "/tmp/game.iso", games / "Sports.rvz"], check=True, capture_output=True)
for n, game in enumerate("RMCP01 RSBE01 SMNE01 RZDE01 SOUE01 RMGE01 SB4E01".split()):
    head = bytearray(0x80)
    head[:6] = game.encode()
    struct.pack_into(">I", head, 0x18, 0x5D1C9EA3)
    folder = games / f"Game {n}" if n % 2 else games
    folder.mkdir(exist_ok=True)
    with (folder / f"{game}.iso").open("wb") as f:
        f.write(head)
        f.truncate(4_699_979_776 - n * 10 ** 8)
(games / "holiday.iso").write_bytes(bytes(1000))

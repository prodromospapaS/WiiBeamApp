"""Build a tiny fake Wii disc and base title for tests. Contains no Nintendo data."""
import random
import struct
import sys
from pathlib import Path


def disc_tree(root: Path, game_id: bytes = b"RTSE01") -> None:
    rnd = random.Random(1)
    (root / "sys").mkdir(parents=True)
    (root / "files/data").mkdir(parents=True)
    boot = bytearray(0x440)
    boot[:6] = game_id
    struct.pack_into(">I", boot, 0x18, 0x5D1C9EA3)
    boot[0x20:0x2E] = b"WiiBeam & Test"
    (root / "sys/boot.bin").write_bytes(boot)
    (root / "sys/bi2.bin").write_bytes(bytes(0x2000))
    loader = bytearray(0x20 + 0x400)
    loader[:10] = b"2006/01/01"
    struct.pack_into(">III", loader, 0x10, 0x81200000, 0x400, 0)
    (root / "sys/apploader.img").write_bytes(loader)
    dol = bytearray(0x100 + 0x1000)
    struct.pack_into(">I", dol, 0x00, 0x100)
    struct.pack_into(">I", dol, 0x48, 0x80004000)
    struct.pack_into(">I", dol, 0x90, 0x1000)
    struct.pack_into(">I", dol, 0xE0, 0x80004000)
    (root / "sys/main.dol").write_bytes(dol)
    for i in range(3):
        (root / f"files/data/{i}.bin").write_bytes(rnd.randbytes(9_000_000 + i * 12345))


def base_title(root: Path) -> None:
    rnd = random.Random(2)
    for d in ("code", "content/assets", "meta"):
        (root / d).mkdir(parents=True)
    fw = bytearray(rnd.randbytes(300_000))
    for i, p in enumerate(("200723A2", "20074B0B", "400546A9", "1C054035", "237F1C02", "46534218", "1C058022",
                           "16131C02409A1C13", "4A714213D0D29B00", "789321102B02D1B7")):
        fw[0x1000 * (i + 1):0x1000 * (i + 1) + len(p) // 2] = bytes.fromhex(p)
    fw[0x40:0x48] = b"svn-r590"
    (root / "code/fw.img").write_bytes(fw)
    (root / "code/fw.tmd").write_bytes(rnd.randbytes(700))
    (root / "code/htk.bin").write_bytes(rnd.randbytes(16))
    (root / "code/frisbiiU.rpx").write_bytes(rnd.randbytes(50_000))
    (root / "code/cos.xml").write_text('<?xml version="1.0" encoding="utf-8"?><app type="complex"></app>')
    (root / "code/app.xml").write_text(
        '<?xml version="1.0" encoding="utf-8"?>\n<app type="complex" access="777">\n'
        '<version type="unsignedInt" length="4">16</version><os_version type="hexBinary" length="8">000500101000400A</os_version>'
        '<title_id type="hexBinary" length="8">0005000010101010</title_id><title_version type="hexBinary" length="2">0000</title_version>'
        '<sdk_version type="unsignedInt" length="4">21204</sdk_version><app_type type="hexBinary" length="4">8000002E</app_type>'
        '<group_id type="hexBinary" length="4">00001010</group_id></app>\n')
    names = "".join(f'<{k}name_{lang} type="string" length="512">Base</{k}name_{lang}>'
                    for k in ("long", "short") for lang in ("ja", "en", "fr", "de"))
    (root / "meta/meta.xml").write_text(
        '<?xml version="1.0" encoding="utf-8"?>\n<menu type="complex" access="777"><product_code type="string" length="32">'
        'WUP-N-BASE</product_code><title_id type="hexBinary" length="8">0005000010101010</title_id>'
        '<group_id type="hexBinary" length="4">00001010</group_id><drc_use type="unsignedInt" length="4">1</drc_use>'
        f'<reserved_flag2 type="hexBinary" length="4">00000000</reserved_flag2>{names}</menu>\n')
    (root / "meta/bootSound.btsnd").write_bytes(rnd.randbytes(2000))
    (root / "content/assets/x.bin").write_bytes(rnd.randbytes(40_000))


if __name__ == "__main__":
    disc_tree(Path(sys.argv[1]) / "disc")
    base_title(Path(sys.argv[1]) / "base")

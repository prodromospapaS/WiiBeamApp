"""A pretend Archive.org and Nintendo CDN inside the preview container, so downloads run without the internet or any real
game. Serves one made-up Wii game, one that is missing, and a made-up Wii U title for every Title ID. Slow on purpose."""
import json
import re
import ssl
import struct
import subprocess
import sys
import threading
import time
import zipfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

RATE = 1_000_000  # bytes per second for one connection
disc = Path(sys.argv[1])
work = Path("/tmp/fakenet")
work.mkdir()

with zipfile.ZipFile(work / "game.zip", "w", zipfile.ZIP_STORED) as z:
    z.write(disc, "Wii Sports (USA).rvz")
GAME = (work / "game.zip").read_bytes()
FILES = [("Wii Sports (USA).zip", len(GAME)), ("Wii Sports (Europe).zip", len(GAME)),
         ("Mario Kart Wii (USA).zip", 700_000_000), ("Big Game (USA).zip", 6_000_000_000)]
CONTENTS = [2_000_000, 60_000_000]
tmd = bytearray(0xB04 + 0x30 * len(CONTENTS))
struct.pack_into(">H", tmd, 0x1DE, len(CONTENTS))
for i, size in enumerate(CONTENTS):
    struct.pack_into(">IHHQ", tmd, 0xB04 + i * 0x30, i, i, 0x2001, size)


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def answer(self):
        path = self.path
        body = None
        if path.startswith("/metadata/"):
            files = [{"name": n, "size": str(s), "md5": ""} for n, s in FILES] if path.endswith("Part1") else []
            body = json.dumps({"files": files}).encode()
        elif path.startswith("/download/") and "Sports" in path:
            body = GAME
        elif path.endswith("/tmd"):
            body = bytes(tmd)
        elif m := re.search(r"/ccs/download/\w+/(\d{8})$", path):
            body = bytes(CONTENTS[int(m[1])])
        if body is None:
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        first, last = 0, len(body) - 1
        if m := re.match(r"bytes=(\d+)-(\d*)", self.headers.get("Range", "")):
            first, last = int(m[1]), min(int(m[2] or last), last)
            self.send_response(206)
            self.send_header("Content-Range", f"bytes {first}-{last}/{len(body)}")
        else:
            self.send_response(200)
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(last - first + 1))
        self.end_headers()
        if self.command == "HEAD":
            return
        try:
            for at in range(first, last + 1, 100_000):
                self.wfile.write(body[at:min(at + 100_000, last + 1)])
                if len(body) > 1_000_000:
                    time.sleep(100_000 / RATE)
        except OSError:
            pass  # the app cancelled

    do_GET = do_HEAD = answer


# Trusted only in this container: the certificate is added to the container's own copy of the app's list.
subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=archive.org",
                "-addext", "subjectAltName=DNS:archive.org", "-keyout", work / "key.pem", "-out", work / "cert.pem"],
               check=True, capture_output=True)
with open("/vol/content/cacert.pem", "a") as f:
    f.write("\n" + (work / "cert.pem").read_text())
with open("/etc/hosts", "a") as f:
    f.write("127.0.0.1 archive.org ccs.cdn.wup.shop.nintendo.net\n")
ThreadingHTTPServer.handle_error = lambda *args: None  # cancelled downloads close their connections
secure = ThreadingHTTPServer(("", 443), Handler)
context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
context.load_cert_chain(work / "cert.pem", work / "key.pem")
secure.socket = context.wrap_socket(secure.socket, server_side=True)
threading.Thread(target=secure.serve_forever, daemon=True).start()
plain = ThreadingHTTPServer(("", 80), Handler)
(work / "ready").touch()
plain.serve_forever()

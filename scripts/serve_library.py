#!/usr/bin/env python3
"""Serve a local folder of your own Wii disc dumps (or a list of local URLs) for WiiBeam's Remote library URL.

Examples:
    python scripts/serve_library.py "D:\\WiiGames"
    python scripts/serve_library.py --port 8080 "D:\\WiiGames"
    python scripts/serve_library.py --urls local_urls.txt --port 8080
"""
from __future__ import annotations

import argparse
import html
import http.server
import json
import os
import socket
import socketserver
import urllib.parse
from pathlib import Path

EXTENSIONS = {".iso", ".wbfs", ".rvz", ".wia"}


def _lan_ip() -> str:
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("192.168.1.1", 80))
            return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"


class RangeHandler(http.server.SimpleHTTPRequestHandler):
    """HTTP file server with Range support so WiiBeam can probe disc headers without downloading full files."""

    def send_head(self):
        path = self.translate_path(self.path)
        if os.path.isdir(path):
            return super().send_head()
        if not os.path.isfile(path):
            self.send_error(404, "File not found")
            return None

        size = os.path.getsize(path)
        range_header = self.headers.get("Range")
        start, end = 0, size - 1
        status = 200
        if range_header and range_header.startswith("bytes="):
            spec = range_header[6:].split(",", 1)[0].strip()
            a, _, b = spec.partition("-")
            try:
                if a:
                    start = int(a)
                    end = int(b) if b else size - 1
                elif b:
                    start = max(0, size - int(b))
                if start < 0 or end >= size or start > end:
                    self.send_error(416, "Requested Range Not Satisfiable")
                    return None
                status = 206
            except ValueError:
                pass

        f = open(path, "rb")
        f.seek(start)
        length = end - start + 1
        self.send_response(status)
        self.send_header("Content-Type", self.guess_type(path))
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(length))
        if status == 206:
            self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
        self.end_headers()
        self._range_remaining = length
        return f

    def copyfile(self, source, outputfile):
        remaining = getattr(self, "_range_remaining", None)
        if remaining is None:
            return super().copyfile(source, outputfile)
        buf = 256 * 1024
        while remaining > 0:
            chunk = source.read(min(buf, remaining))
            if not chunk:
                break
            outputfile.write(chunk)
            remaining -= len(chunk)


class UrlListHandler(http.server.BaseHTTPRequestHandler):
    """Serves a JSON index built from a text file of local URLs (one per line)."""

    urls: list[str] = []

    def do_GET(self):
        if self.path in ("/", "/index.json"):
            payload = json.dumps([{"url": u} for u in self.urls], indent=2).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
        else:
            self.send_response(404)
            self.end_headers()


class ReusableTCPServer(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True
    daemon_threads = True


def main() -> None:
    parser = argparse.ArgumentParser(description="Serve a local Wii disc folder or URL list for WiiBeam.")
    parser.add_argument("folder", nargs="?", default=".", help="Folder containing .iso/.wbfs/.rvz/.wia files")
    parser.add_argument("--port", type=int, default=8000, help="Port to listen on (default: 8000)")
    parser.add_argument("--urls", type=Path, help="Optional .txt file with one local URL per line")
    args = parser.parse_args()

    ip = _lan_ip()
    if args.urls:
        lines = [ln.strip() for ln in args.urls.read_text("utf-8").splitlines() if ln.strip() and not ln.strip().startswith("#")]
        UrlListHandler.urls = lines
        print(f"Serving {len(lines)} URL(s) from {args.urls}")
        print(f"Paste this into WiiBeam -> Remote library URL:\n  http://{ip}:{args.port}/")
        with ReusableTCPServer(("0.0.0.0", args.port), UrlListHandler) as srv:
            srv.serve_forever()
    else:
        root = Path(args.folder).resolve()
        if not root.is_dir():
            raise SystemExit(f"Folder not found: {root}")
        count = sum(1 for p in root.rglob("*") if p.is_file() and p.suffix.lower() in EXTENSIONS)
        print(f"Serving {count} disc file(s) from {root}")
        print(f"Paste this into WiiBeam -> Remote library URL:\n  http://{ip}:{args.port}/")
        os.chdir(root)
        with ReusableTCPServer(("0.0.0.0", args.port), RangeHandler) as srv:
            srv.serve_forever()


if __name__ == "__main__":
    main()

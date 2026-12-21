#!/usr/bin/env python3
"""
macOS / Linux CLI companion for ZecTrix NOTE4 LAN Portal.

Examples:
  python3 tools/note4_cli.py status --host 192.168.1.42
  python3 tools/note4_cli.py upload ~/Books/dune.epub --host 192.168.1.42
  python3 tools/note4_cli.py list --host 192.168.1.42
  python3 tools/note4_cli.py select dune.epub --host 192.168.1.42
  python3 tools/note4_cli.py memo "Review DSP problem set 4" --host 192.168.1.42 --show
  python3 tools/note4_cli.py screenshot note4_screen.bmp --host 192.168.1.42
"""

import argparse
import json
import os
import sys
import urllib.parse
import urllib.request
from pathlib import Path


def build_url(host: str, port: int, path: str) -> str:
    if host.startswith("http://") or host.startswith("https://"):
        return host.rstrip("/") + path
    if ":" in host:
        return f"http://{host}{path}"
    return f"http://{host}:{port}{path}" if port != 80 else f"http://{host}{path}"


def request_api(url: str, method: str = "GET", data: bytes | None = None,
                pin: str = "", timeout: int = 45) -> bytes:
    headers = {}
    if pin:
        headers["X-Note4-Pin"] = pin
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.read()


def main() -> int:
    ap = argparse.ArgumentParser(description="ZecTrix NOTE4 LAN Companion CLI")
    ap.add_argument("--host", default=os.environ.get("NOTE4_HOST", ""),
                    help="NOTE4 LAN IP address (or set NOTE4_HOST env var)")
    ap.add_argument("--port", type=int, default=int(os.environ.get("NOTE4_PORT", "80")))
    ap.add_argument("--pin", default=os.environ.get("NOTE4_PIN", ""),
                    help="Optional LAN upload PIN if configured in menuconfig")

    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("status", help="Show battery, rotation, LittleFS usage, and active book")
    sub.add_parser("list", help="List all books stored on NOTE4 LittleFS")

    up = sub.add_parser("upload", help="Upload an .epub, .txt, or .md file to NOTE4")
    up.add_argument("file", help="Path to local .epub / .txt / .md file")
    up.add_argument("--single", action="store_true",
                    help="Overwrite /files/book.epub via PUT /book instead of /files/books/<name>")

    sel = sub.add_parser("select", help="Switch active book on NOTE4")
    sel.add_argument("name", help="Book filename from `list`")

    rm = sub.add_parser("delete", help="Delete a book from NOTE4")
    rm.add_argument("name", help="Book filename from `list`")

    mm = sub.add_parser("memo", help="Push a sticky desk memo to NOTE4")
    mm.add_argument("text", help="Memo text (or '-' to read from stdin)")
    mm.add_argument("--show", action="store_true", help="Switch NOTE4 screen to Desk Memo card")

    sc = sub.add_parser("screenshot", help="Download live 1bpp e-paper framebuffer as BMP")
    sc.add_argument("output", nargs="?", default="note4_screen.bmp", help="Output .bmp filename")

    args = ap.parse_args()
    if not args.host:
        print("ERROR: Pass --host <NOTE4-IP> or export NOTE4_HOST=<NOTE4-IP>.", file=sys.stderr)
        return 2

    if args.cmd == "status":
        raw = request_api(build_url(args.host, args.port, "/api/status"), pin=args.pin)
        st = json.loads(raw.decode("utf-8"))
        print(json.dumps(st, indent=2))
        return 0

    if args.cmd == "list":
        raw = request_api(build_url(args.host, args.port, "/api/books"), pin=args.pin)
        books = json.loads(raw.decode("utf-8")).get("books", [])
        if not books:
            print("No books on device.")
            return 0
        for b in books:
            mark = "*" if b.get("active") else " "
            kb = b.get("size", 0) / 1024.0
            print(f" {mark} {b['name']:<34} {kb:8.1f} KB   ({b['path']})")
        return 0

    if args.cmd == "upload":
        fpath = Path(args.file).expanduser().resolve()
        if not fpath.is_file():
            print(f"ERROR: File not found: {fpath}", file=sys.stderr)
            return 1
        payload = fpath.read_bytes()
        if args.single:
            route = "/book"
        else:
            qname = urllib.parse.quote(fpath.name)
            route = f"/api/books?name={qname}"
        print(f"Uploading {fpath.name} ({len(payload) / 1024.0:.1f} KB) -> {route} ...")
        raw = request_api(build_url(args.host, args.port, route),
                          method="PUT", data=payload, pin=args.pin, timeout=120)
        print(raw.decode("utf-8"))
        return 0

    if args.cmd == "select":
        qname = urllib.parse.quote(args.name)
        raw = request_api(build_url(args.host, args.port, f"/api/books/select?name={qname}"),
                          method="POST", data=b"", pin=args.pin)
        print(raw.decode("utf-8"))
        return 0

    if args.cmd == "delete":
        qname = urllib.parse.quote(args.name)
        raw = request_api(build_url(args.host, args.port, f"/api/books?name={qname}"),
                          method="DELETE", pin=args.pin)
        print(raw.decode("utf-8"))
        return 0

    if args.cmd == "memo":
        txt = sys.stdin.read() if args.text == "-" else args.text
        show_flag = "1" if args.show else "0"
        raw = request_api(build_url(args.host, args.port, f"/api/memo?show={show_flag}"),
                          method="POST", data=txt.encode("utf-8"), pin=args.pin)
        print(raw.decode("utf-8"))
        return 0

    if args.cmd == "screenshot":
        bmp = request_api(build_url(args.host, args.port, "/api/screen.bmp"), pin=args.pin)
        out = Path(args.output).resolve()
        out.write_bytes(bmp)
        print(f"Saved {len(bmp)} bytes -> {out}")
        return 0

    return 0


if __name__ == "__main__":
    sys.exit(main())

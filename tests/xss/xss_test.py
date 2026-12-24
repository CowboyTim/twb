"""Attacks on pages in the real browser, as vectors.txt lists them.

Usage: xss_test.py TWB [WAY...]

Each of them is a page of its own, in a frame. Those marked as such have to work
where nothing forbids them, and none may where a policy does.
"""

import os
import re
import select
import struct
import subprocess
import sys
import threading
import time
import urllib.parse
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
with open(os.path.join(HERE, "vectors.txt"), encoding="utf-8") as f:
    VECTORS = [(line[0] == "+", line[2:].rstrip("\n")) for line in f if line[0] in "+-"]


def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


PNG = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0)) +
       chunk(b"IDAT", zlib.compress(b"\0\1\2\3")) + chunk(b"IEND", b""))

# Name: (headers, how the page takes in the attack, what its frame may do, whether it works).
MARKUP = "<!DOCTYPE html><html><body><p>Someone wrote: %s</body></html>"
SCRIPT = "<!DOCTYPE html><html><body><p id=here></p><script nonce=n0nce>try { %s } catch (e) {}</script></body></html>"
CSP = "Content-Security-Policy"
WAYS = {
    "none": ({}, MARKUP, None, True),
    "nonce": ({CSP: "script-src 'nonce-n0nce'"}, MARKUP, None, False),
    "hash": ({CSP: "script-src 'sha256-47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU='"}, MARKUP, None, False),
    "strict": ({CSP: "script-src 'nonce-n0nce' 'strict-dynamic' https: 'unsafe-inline'; object-src 'none'; base-uri 'none'"}, MARKUP, None, False),
    "default": ({CSP: "default-src 'none'"}, MARKUP, None, False),
    "header-sandbox": ({CSP: "sandbox allow-same-origin allow-forms"}, MARKUP, None, False),
    "sandbox": ({}, MARKUP, "allow-same-origin allow-forms allow-popups", False),
    "set-html": ({}, SCRIPT % "here.setHTML(ATTACK)", None, False),
    "trusted-types": ({CSP: "require-trusted-types-for 'script'"}, SCRIPT % "here.innerHTML = ATTACK", None, False),
    "trusted-types-write": ({CSP: "require-trusted-types-for 'script'"}, SCRIPT % "document.write(ATTACK)", None, False),
}


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def answer(self, kind, body, headers=(), status=200):
        self.send_response(status)
        for name, value in [("Content-Type", kind), ("Content-Length", str(len(body))), *headers]:
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        path, _, query = self.path.partition("?")
        if path == "/evil.js":
            return self.answer("text/javascript", urllib.parse.unquote(query).encode())
        if path == "/there.png":
            return self.answer("image/png", PNG)
        if m := re.fullmatch(r"/all/([a-z-]+)", path):
            sandbox = WAYS[m[1]][2]
            attribute = "" if sandbox is None else f' sandbox="{sandbox}"'
            frames = "".join(f"<iframe{attribute} src='/one/{m[1]}/{i}'></iframe>" for i in range(len(VECTORS)))
            return self.answer("text/html", f"<!DOCTYPE html><title>{m[1]}</title>{frames}".encode())
        if m := re.fullmatch(r"/one/([a-z-]+)/(\d+)", path):
            headers, page, *_ = WAYS[m[1]]
            attack = VECTORS[int(m[2])][1]
            code = f"console.log(`hit {m[2]}`)"
            # Written in another way, the call gets its name from what is there.
            attack = attack.replace("&#72;IT", "&#99;" + code[1:].replace(" ", "&#32;")).replace("%48IT", "%63" + code[1:]).replace("HIT", code)
            if "ATTACK" in page:
                text = "".join(f"\\u{ord(c):04x}" for c in attack)
                body = page.replace("ATTACK", f"'{text}'")
            else:
                body = page.replace("%s", attack)
            return self.answer("text/html; charset=utf-8", body.encode(), headers.items())
        self.answer("text/plain", b"nothing", status=404)

    def log_message(self, *_):
        pass


class Server(ThreadingHTTPServer):
    request_queue_size = 200

    def handle_error(self, *_):
        pass  # the browser ends while something is still being sent


def hits(twb, base, way):
    """The attacks that worked, and whether the browser came to the end."""
    p = subprocess.Popen([twb, "--headless", "--allow-partial-sandbox", f"{base}/all/{way}"],
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    out, pending, end, is_loaded = set(), b"", time.monotonic() + 60, False
    try:
        while (left := end - time.monotonic()) > 0 and select.select([p.stdout], [], [], left)[0]:
            data = os.read(p.stdout.fileno(), 65536)
            if not data:
                return out, False
            *lines, pending = (pending + data).split(b"\n")
            for line in lines:
                if m := re.fullmatch(rb"console log hit (\d+)", line):
                    out.add(int(m[1]))
                if line == b"crashed":
                    return out, False
                if line.startswith(b"loaded ") and not is_loaded:
                    is_loaded, end = True, time.monotonic() + 1  # for what comes later
        return out, is_loaded
    finally:
        p.kill()
        p.wait()


def main():
    twb, *ways = sys.argv[1:]
    server = Server(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    bad = 0

    def say(*what):
        nonlocal bad
        bad += 1
        print(*what)

    for way in ways or WAYS:
        found, is_whole = hits(twb, f"http://127.0.0.1:{server.server_port}", way)
        if not is_whole:
            say(f"{way}: the page was never complete")
        for i, (works, attack) in enumerate(VECTORS):
            if WAYS[way][3]:
                if (i in found) != works:
                    say(f"{way}: {'works' if i in found else 'does not work'}, unlike vectors.txt says: {attack}")
            elif i in found:
                say(f"{way}: got through: {attack}")
        print(f"{way}: {len(found)} of {len(VECTORS)} attacks work")
    server.shutdown()
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())

"""Runs the real browser with all its processes.

Usage: browser_test.py TWB [TEST]
"""

import os
import re
import select
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

TWB = None
TIMEOUT = 20
HEADER = (0x1F, 0x3A, 0x5F)
BACKGROUND = (0xF4, 0xF1, 0xEA)
PICTURE = (0xC0, 0x20, 0x20)
NOTICE_BACKGROUND = (0x3A, 0x3F, 0x44)  # of what the browser itself has to say


def png(width, height, rgb):
    def chunk(kind, data):
        body = kind + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body))
    rows = (b"\0" + bytes(rgb) * width) * height
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">2I5B", width, height, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


ARTICLE = """<!DOCTYPE html><title>An article</title><link rel=stylesheet href=/style.css>
<h1>Header</h1><img src=/picture.png><p><a href=/second>A link to the second page</a></p>
<div class=tall></div><h2 id=end>The end</h2><div class=tall></div>"""
STYLE = """body { margin: 0; background: #f4f1ea } p { margin: 0 }
h1 { margin: 0; height: 100px; background: #1f3a5f; color: white }
img, a { display: block; height: 100px } .tall { height: 3000px }"""
SECOND = "<title>Second</title><body style='background: #20c020'>"
FILES = {
    "/": ("text/html", ARTICLE.encode()),
    "/style.css": ("text/css", STYLE.encode()),
    "/picture.png": ("image/png", png(200, 100, PICTURE)),
    "/second": ("text/html; charset=utf-8", SECOND.encode()),
}


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        if self.path == "/redirect":
            self.send_response(302)
            self.send_header("Location", "/second")
            self.send_header("Content-Length", "0")
            return self.end_headers()
        found = self.path in FILES
        kind, body = FILES.get(self.path, ("text/html", b"<title>Not found</title>"))
        self.send_response(200 if found else 404)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


def environment():
    # Leaks within graphics drivers and libraries are not ours to fix.
    return os.environ | {"TWB_VULKAN_VALIDATION": "1", "ASAN_OPTIONS": "detect_leaks=0"}


def read_png(path):
    """Returns (width, height, pixel function) for the PNGs TWB writes."""
    with open(path, "rb") as f:
        data = f.read()
    width, height = struct.unpack(">II", data[16:24])
    at, packed = 8, b""
    while at < len(data):
        size, kind = struct.unpack(">I4s", data[at:at + 8])
        if kind == b"IDAT":
            packed += data[at + 8:at + 8 + size]
        at += size + 12
    rows, stride = zlib.decompress(packed), width * 4 + 1

    def pixel(x, y):
        return tuple(rows[y * stride + 1 + x * 4:][:3])
    return width, height, pixel


def children(pid):
    """Maps the names of a process's children to their pids."""
    out = {}
    for entry in filter(str.isdigit, os.listdir("/proc")):
        try:
            with open(f"/proc/{entry}/status") as f:
                status = dict(line.split(":\t", 1) for line in f if ":\t" in line)
        except OSError:
            continue
        if int(status["PPid"]) == pid and not status["State"].startswith("Z"):
            out[status["Name"].strip()] = int(entry)
    return out


def wait_until(condition, what):
    end = time.monotonic() + TIMEOUT
    while time.monotonic() < end:
        if result := condition():
            return result
        time.sleep(0.02)
    raise AssertionError(f"timed out waiting for {what}")


class Browser:
    def __init__(self, *args, env=None):
        self.process = subprocess.Popen([TWB, "--allow-partial-sandbox", *args],
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        env=env or environment())
        self.pending = b""

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.process.kill()
        self.process.wait()
        self.process.stdin.close()
        self.process.stdout.close()

    def send(self, line):
        self.process.stdin.write(line.encode() + b"\n")
        self.process.stdin.flush()

    def expect(self, pattern):
        """Reads events until one matches."""
        seen, end = [], time.monotonic() + TIMEOUT
        while True:
            while b"\n" in self.pending:
                line, self.pending = self.pending.split(b"\n", 1)
                if match := re.fullmatch(pattern, line.decode()):
                    return match
                seen.append(line.decode())
            left = end - time.monotonic()
            if left <= 0 or not select.select([self.process.stdout], [], [], left)[0]:
                raise AssertionError(f"no {pattern!r} among {seen}")
            data = os.read(self.process.stdout.fileno(), 65536)
            if not data:
                raise AssertionError(f"browser ended before {pattern!r}, after {seen}")
            self.pending += data

    def screenshot(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "shot.png")
            self.send(f"screenshot {path}")
            self.expect("saved .*")
            return read_png(path)

    def renderer(self):
        self.send("renderer-pid")
        return int(self.expect(r"pid (\d+)")[1])


class BrowserTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        cls.url = f"http://127.0.0.1:{cls.server.server_port}"

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()

    def open(self, path="/"):
        b = Browser("--headless", self.url + path)
        b.expect(f"loaded {re.escape(self.url)}.*")
        return b

    def assertArticle(self, browser, size=(1024, 768)):
        width, height, pixel = browser.screenshot()
        self.assertEqual((width, height), size)
        self.assertEqual(pixel(5, 5), HEADER)
        self.assertEqual(pixel(50, 150), PICTURE)
        self.assertEqual(pixel(width // 2, height - 5), BACKGROUND)

    def assertNotice(self, browser):
        width, height, pixel = browser.screenshot()
        self.assertEqual(pixel(5, 5), NOTICE_BACKGROUND)
        message = {pixel(x, y) for x in range(width // 2 - 100, width // 2 + 100)
                   for y in range(height // 2 - 40, height // 2)}
        self.assertIn((255, 255, 255), message)

    def assertSecondPage(self, browser):
        self.assertEqual(browser.screenshot()[2](5, 5), (0x20, 0xC0, 0x20))

    def test_shows_an_article(self):
        with Browser("--headless", self.url) as b:
            b.expect("title An article")
            b.expect("loaded .*")
            self.assertArticle(b)
            b.send("quit")
            self.assertEqual(b.process.wait(TIMEOUT), 0)

    def test_starts_without_an_address(self):
        with Browser("--headless") as b:
            b.expect("ready")
            self.assertNotice(b)
            b.send(f"go {self.url}")
            b.expect("loaded .*")
            self.assertArticle(b)

    def test_follows_a_link_in_a_new_process(self):
        with self.open() as b:
            old = b.renderer()
            b.send("click 20 215")
            b.expect("title Second")
            b.expect(f"loaded {self.url}/second")
            self.assertSecondPage(b)
            self.assertNotEqual(b.renderer(), old)
            wait_until(lambda: not os.path.exists(f"/proc/{old}"), "the old process to end")
            self.assertEqual(set(children(b.process.pid)),
                             {"twb-gpu", "twb-network", "twb-renderer", "twb-decoder"})

    def test_scrolls(self):
        with self.open() as b:
            b.send("wheel 100 100 0 100")
            b.expect("painted .*")
            self.assertEqual(b.screenshot()[2](50, 50), PICTURE)
            b.send("key end")
            b.expect("painted .*")
            self.assertEqual(b.screenshot()[2](50, 50), BACKGROUND)
            b.send("key home")
            b.expect("painted .*")
            self.assertArticle(b)

    def test_follows_redirects(self):
        with Browser("--headless", self.url + "/redirect") as b:
            b.expect(f"loaded {self.url}/second")
            self.assertSecondPage(b)

    def test_shows_error_pages(self):
        with Browser("--headless", self.url + "/missing") as b:
            b.expect("title Not found")
            b.expect("loaded .*")
            b.send("go http://127.0.0.1:1/")
            b.expect("failed http://127.0.0.1:1/: .*")
            self.assertNotice(b)
            for address in ("file:///etc/passwd", "javascript:alert(1)", "data:text/html,x", "http://"):
                b.send(f"go {address}")
                b.expect("failed .*: unsupported address")
            self.assertEqual(b.renderer(), 0)

    def test_survives_a_killed_renderer(self):
        with self.open() as b:
            for sig in (signal.SIGKILL, signal.SIGSEGV):
                old = b.renderer()
                os.kill(old, sig)
                b.expect("crashed")
                self.assertNotice(b)
                self.assertEqual(b.renderer(), 0)
                b.send("reload")
                b.expect("loaded .*")
                self.assertArticle(b)
                self.assertNotIn(b.renderer(), (0, old))

    def test_survives_a_killed_network_process(self):
        with self.open() as b:
            old = children(b.process.pid)["twb-network"]
            os.kill(old, signal.SIGKILL)
            wait_until(lambda: "twb-network" not in children(b.process.pid), "its end")
            self.assertArticle(b)
            b.send("reload")
            b.expect("loaded .*")
            self.assertArticle(b)

    def test_survives_a_killed_decoder(self):
        with self.open() as b:
            os.kill(children(b.process.pid)["twb-decoder"], signal.SIGKILL)
            self.assertArticle(b)
            b.send("reload")
            b.expect("loaded .*")
            self.assertArticle(b)

    def test_resizes(self):
        with self.open() as b:
            for i in range(1, 60):
                b.send(f"resize {300 + i * 5} {900 - i * 7}")
            b.expect("painted 595x487")
            self.assertArticle(b, (595, 487))

    def test_processes_are_sandboxed(self):
        with self.open() as b:
            found = children(b.process.pid)
            self.assertEqual(set(found), {"twb-gpu", "twb-network", "twb-renderer", "twb-decoder"})
            for pid in found.values():
                with open(f"/proc/{pid}/status") as f:
                    status = f.read()
                self.assertIn("NoNewPrivs:\t1", status)
                self.assertIn("Seccomp:\t2", status)

    def test_children_end_with_the_browser(self):
        with self.open() as b:
            pids = children(b.process.pid).values()
            self.assertEqual(len(pids), 4)
            b.process.kill()
            wait_until(lambda: not any(os.path.exists(f"/proc/{p}") and "Z" not in
                       open(f"/proc/{p}/stat").read().split()[2] for p in pids),
                       "the child processes to end")

    def test_ends_when_the_gpu_process_dies(self):
        with self.open() as b:
            os.kill(children(b.process.pid)["twb-gpu"], signal.SIGKILL)
            self.assertEqual(b.process.wait(TIMEOUT), 1)

    def test_refuses_an_incomplete_sandbox(self):
        # Where namespaces work this just runs; where not, it must not.
        with subprocess.Popen([TWB, "--headless", self.url], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, env=environment(), text=True) as p:
            line = p.stdout.readline()
            if line:
                p.communicate("quit\n", TIMEOUT)
            else:
                _, errors = p.communicate(timeout=TIMEOUT)
                self.assertEqual(p.returncode, 1)
                self.assertIn("cannot create namespaces", errors)

    def test_window_on_x11(self):
        if not all(map(shutil.which, ("Xvfb", "xdotool", "xwd"))):
            self.skipTest("needs Xvfb, xdotool and xwd")
        read_end, write_end = os.pipe()
        server = subprocess.Popen(
            ["Xvfb", "-displayfd", str(write_end), "-screen", "0", "1280x900x24", "-nolisten", "tcp"],
            pass_fds=[write_end], stderr=subprocess.DEVNULL)
        os.close(write_end)
        try:
            with os.fdopen(read_end) as f:
                display = f":{f.readline().strip()}"
            env = environment() | {"DISPLAY": display, "SDL_VIDEO_DRIVER": "x11"}
            env.pop("WAYLAND_DISPLAY", None)

            def tool(*args):
                return subprocess.run(["xdotool", *args], env=env, text=True, capture_output=True).stdout

            def shown(window, x, y):
                data = subprocess.run(["xwd", "-silent", "-id", window], env=env,
                                      capture_output=True).stdout
                if len(data) < 100:
                    return None
                header = struct.unpack(">25I", data[:100])
                at = header[0] + header[19] * 12 + y * header[12] + x * header[11] // 8
                b, g, r = data[at:at + 3]
                return r, g, b

            with Browser(self.url, env=env) as b:
                window = wait_until(lambda: tool("search", "--name", "^An article - TWB$").split(),
                                    "a window with the page's title")[0]
                wait_until(lambda: shown(window, 50, 150) == PICTURE, "the page")

                tool("windowsize", window, "640", "480")
                wait_until(lambda: "640x480" in tool("getwindowgeometry", window), "the new size")
                wait_until(lambda: shown(window, 630, 470) == BACKGROUND, "the resized page")

                tool("mousemove", "--window", window, "50", "150")
                tool("click", "5")  # the wheel, downwards
                wait_until(lambda: shown(window, 50, 50) == PICTURE, "the page to scroll")

                os.kill(children(b.process.pid)["twb-renderer"], signal.SIGKILL)
                wait_until(lambda: shown(window, 5, 5) == NOTICE_BACKGROUND, "the crash notice")
                tool("windowfocus", "--sync", window)
                tool("key", "F5")
                wait_until(lambda: shown(window, 5, 5) == HEADER, "the page after F5")

                tool("mousemove", "--window", window, "20", "215")
                tool("click", "1")
                wait_until(lambda: shown(window, 5, 5) == (0x20, 0xC0, 0x20), "the linked page")
                self.assertIsNone(b.process.poll())
        finally:
            server.terminate()
            server.wait()


if __name__ == "__main__":
    TWB = sys.argv[1]
    names = [f"BrowserTest.test_{n}" for n in sys.argv[2:]] or None
    program = unittest.main(argv=sys.argv[:1], defaultTest=names, exit=False)
    result = program.result
    sys.exit(1 if not result.wasSuccessful() else 77 if result.skipped else 0)

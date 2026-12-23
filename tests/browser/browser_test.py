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
import time
import unittest
import zlib

TWB = None
TIMEOUT = 20
PAGE_HEADER = (0x1F, 0x3A, 0x5F)
PAGE_BACKGROUND = (0xF4, 0xF1, 0xEA)
CRASH_BACKGROUND = (0x3A, 0x3F, 0x44)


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
    def assertPage(self, browser, size=(1024, 768)):
        width, height, pixel = browser.screenshot()
        self.assertEqual((width, height), size)
        self.assertEqual(pixel(5, 5), PAGE_HEADER)
        self.assertEqual(pixel(width - 5, height - 5), PAGE_BACKGROUND)

    def assertCrashed(self, browser):
        width, height, pixel = browser.screenshot()
        self.assertEqual(pixel(5, 5), CRASH_BACKGROUND)
        message = {pixel(x, y) for x in range(width // 2 - 100, width // 2 + 100)
                   for y in range(height // 2 - 40, height // 2)}
        self.assertIn((255, 255, 255), message)

    def test_paints_a_page(self):
        with Browser("--headless") as b:
            b.expect("painted 1024x768")
            self.assertPage(b)
            b.send("quit")
            self.assertEqual(b.process.wait(TIMEOUT), 0)

    def test_survives_a_killed_renderer(self):
        with Browser("--headless") as b:
            b.expect("painted .*")
            for sig in (signal.SIGKILL, signal.SIGSEGV):
                old = b.renderer()
                os.kill(old, sig)
                b.expect("crashed")
                self.assertCrashed(b)
                self.assertEqual(b.renderer(), 0)
                b.send("reload")
                b.expect("painted .*")
                self.assertPage(b)
                self.assertNotIn(b.renderer(), (0, old))

    def test_reload_replaces_the_process(self):
        with Browser("--headless") as b:
            b.expect("painted .*")
            old = b.renderer()
            b.send("reload")
            b.expect("painted .*")
            self.assertNotEqual(b.renderer(), old)
            self.assertFalse(os.path.exists(f"/proc/{old}"))
            self.assertPage(b)

    def test_resizes(self):
        with Browser("--headless") as b:
            b.expect("painted .*")
            for i in range(1, 60):
                b.send(f"resize {300 + i * 5} {700 - i * 7}")
            b.expect("painted 595x287")
            self.assertPage(b, (595, 287))

    def test_processes_are_sandboxed(self):
        with Browser("--headless") as b:
            b.expect("painted .*")
            found = children(b.process.pid)
            self.assertEqual(set(found), {"twb-gpu", "twb-renderer"})
            for pid in found.values():
                with open(f"/proc/{pid}/status") as f:
                    status = f.read()
                self.assertIn("NoNewPrivs:\t1", status)
                self.assertIn("Seccomp:\t2", status)

    def test_children_end_with_the_browser(self):
        with Browser("--headless") as b:
            b.expect("painted .*")
            pids = children(b.process.pid).values()
            self.assertEqual(len(pids), 2)
            b.process.kill()
            wait_until(lambda: not any(os.path.exists(f"/proc/{p}") and "Z" not in
                       open(f"/proc/{p}/stat").read().split()[2] for p in pids),
                       "the child processes to end")

    def test_ends_when_the_gpu_process_dies(self):
        with Browser("--headless") as b:
            b.expect("painted .*")
            os.kill(children(b.process.pid)["twb-gpu"], signal.SIGKILL)
            self.assertEqual(b.process.wait(TIMEOUT), 1)

    def test_refuses_an_incomplete_sandbox(self):
        # Where namespaces work this just runs; where not, it must not.
        with subprocess.Popen([TWB, "--headless"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, env=environment(), text=True) as p:
            line = p.stdout.readline()
            if line:
                self.assertEqual(line, "painted 1024x768\n")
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

            with Browser(env=env) as b:
                window = wait_until(lambda: tool("search", "--name", "^TWB$").split(), "a window")[0]
                wait_until(lambda: shown(window, 5, 5) == PAGE_HEADER, "the page")

                tool("windowsize", window, "640", "480")
                wait_until(lambda: "640x480" in tool("getwindowgeometry", window), "the new size")
                wait_until(lambda: shown(window, 630, 470) == PAGE_BACKGROUND, "the resized page")

                os.kill(children(b.process.pid)["twb-renderer"], signal.SIGKILL)
                wait_until(lambda: shown(window, 5, 5) == CRASH_BACKGROUND, "the crash page")
                tool("windowfocus", "--sync", window)
                tool("key", "F5")
                wait_until(lambda: shown(window, 5, 5) == PAGE_HEADER, "the page after F5")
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

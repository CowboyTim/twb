#!/usr/bin/env python3
"""Measures the start, memory, scrolling and disk writes of a release build.

Usage: measure.py [TWB]     (default: build/release/twb)

Takes about a minute, and prints a table for docs/MEASUREMENTS.md. Exits with 1 if
something is over its budget. Pages come from this script, so the network does not matter.
"""

import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests", "browser"))
import browser_test  # noqa: E402

TWB = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else os.path.join(ROOT, "build", "release", "twb")
WORDS = "the quick brown fox jumps over a lazy dog while seven wizards quietly mix jugs of liquid".split()
IDLE_SECONDS = 20
rows = []
failures = []


def article(seed):
    """A long page, with text, links, a table and boxes."""
    out = [f"<!DOCTYPE html><title>Article {seed}</title><style>body {{ max-width: 50em; margin: auto; font-size: 17px }}"
           ".box { border: 2px solid #357; border-radius: 9px; padding: 1em; background: #eef4fa }</style>"]
    for i in range(300):
        text = " ".join(WORDS[(seed + i * 7 + k * k) % len(WORDS)] for k in range(60))
        out.append(f"<h2>Part {i}</h2><p>{text} <a href='/{i}'>{WORDS[i % len(WORDS)]}</a> <b>{text[:90]}</b></p>")
        if i % 5 == 0:
            out.append(f"<div class=box>{text}</div><table>" + "<tr><td>one<td>two<td>three" * 5 + "</table>")
    return "".join(out).encode()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        number = self.path.strip("/")
        body = article(int(number)) if number.isdigit() else b"<!DOCTYPE html><title>Small</title><p>Hello"
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


def report(what, value, unit, budget=None):
    ok = budget is None or value <= budget
    rows.append((what, f"{value:.{0 if value >= 100 or value == int(value) else 1}f} {unit}",
                 "" if budget is None else f"{budget} {unit}", "" if ok else "over"))
    if not ok:
        failures.append(what)
    print(f"{what}: {rows[-1][1]}{'' if ok else '  OVER BUDGET'}", file=sys.stderr, flush=True)


def family(pid):
    """The process and all that it started, directly or not, by name."""
    parents, names = {}, {}
    for entry in filter(str.isdigit, os.listdir("/proc")):
        try:
            with open(f"/proc/{entry}/status") as f:
                status = dict(line.split(":", 1) for line in f if ":" in line)
        except OSError:
            continue
        parents[int(entry)] = int(status["PPid"])
        names[int(entry)] = status
    found = [pid]
    for p in found:
        found += [child for child, parent in parents.items() if parent == p]
    return {p: names[p] for p in found if p in names}


def private_memory(pid):
    """In MiB: what no other process shares. The rest of the kinds would count twice."""
    return sum(int(s.get("RssAnon", "0").split()[0]) for s in family(pid).values()) / 1024


def written(pid):
    total = 0
    for p in family(pid):
        with open(f"/proc/{p}/io") as f:
            total += sum(int(line.split()[1]) for line in f if line.startswith("write_bytes"))
    return total / 1024


def environment():
    return {k: v for k, v in os.environ.items() if not k.startswith("TWB_")}


def browser(*args):
    return browser_test.Browser("--headless", *args, env=environment())


def measure_start(url):
    times = []
    for _ in range(8):
        begin = time.monotonic()
        with browser(url) as b:
            b.expect("loaded .*")
            b.send("state")
            b.expect("state .*")
            times.append((time.monotonic() - begin) * 1000)
    # The first ones fill caches of the system and the driver.
    report("Start, until a small page is there (median)", statistics.median(times[2:]), "ms", 1000)


def measure_memory(url):
    with browser(f"{url}/small") as b:
        b.expect("loaded .*")
        time.sleep(1)
        one = private_memory(b.process.pid)
        report("Private memory of all processes, one small tab", one, "MiB", 100)
        for i in range(10):
            b.send("key ctrl+t")
            b.go(f"{url}/{i}")
        time.sleep(1)
        report("The same for each further tab with a long article", (private_memory(b.process.pid) - one) / 10, "MiB", 40)


def measure_scrolling(url):
    with browser(f"{url}/1") as b:
        b.expect("loaded .*")
        time.sleep(1)
        times = []
        for i in range(300):
            begin = time.monotonic()
            b.send(f"wheel 300 300 0 {120 if i < 200 else -120}")
            b.expect("painted .*")
            times.append((time.monotonic() - begin) * 1000)
        times.sort()
        # A screen with 60 pictures a second leaves 16.7 ms for each.
        report("Scrolling, one step until it is drawn (median)", statistics.median(times), "ms", 8)
        report("The same, slowest of a hundred", times[int(len(times) * 0.99)], "ms", 16.7)


def measure_disk(url, directory):
    # Without the sandbox, as nobody may look into its processes. It changes nothing in what they write.
    with browser("--no-sandbox", "--profile", directory, f"{url}/small") as b:
        b.expect("loaded .*")
        time.sleep(3)
        before = written(b.process.pid)
        time.sleep(IDLE_SECONDS)
        idle = written(b.process.pid)
        report(f"Written to disk in {IDLE_SECONDS} s without doing anything", idle - before, "KiB", 0)
        for i in range(10):
            b.go(f"{url}/small?{i}")
        time.sleep(3)
        report("Written to disk for each of ten small pages", (written(b.process.pid) - idle) / 10, "KiB", 32)
        b.quit()


def graphics():
    """What the log says that it is drawing with."""
    with subprocess.Popen([TWB, "--headless", "--allow-partial-sandbox"], env=environment() | {"TWB_LOG": "info"}, text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE) as process:
        timer = threading.Timer(20, process.kill)
        timer.start()
        found = next((line.split("] ", 1)[1].strip() for line in process.stderr if "drawing with" in line), "")
        timer.cancel()
        process.kill()
    return found


def machine():
    model = ""
    for path in ("/proc/device-tree/model", "/sys/class/dmi/id/product_name"):
        if os.path.exists(path):
            with open(path) as f:
                model = f.read().strip("\0\n ")
            break
    with open("/proc/cpuinfo") as f:
        cpu = next((line.split(":")[1].strip() for line in f if line.startswith("model name")), "")
    pages = os.sysconf("SC_PHYS_PAGES") * os.sysconf("SC_PAGE_SIZE")
    parts = [model, cpu, f"{os.cpu_count()} cores", f"{pages / 2**30:.0f} GiB", f"{platform.machine()}, Linux {platform.release()}",
             f"{os.sysconf('SC_PAGE_SIZE') // 1024} KiB pages"]
    parts.append(graphics())
    return "; ".join(filter(None, parts))


def main():
    browser_test.TWB = TWB
    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = f"http://127.0.0.1:{server.server_port}"
    measure_start(f"{url}/small")
    measure_memory(url)
    measure_scrolling(url)
    # Not in /tmp: that is often in memory, where writes do not count.
    with tempfile.TemporaryDirectory(dir=os.path.dirname(TWB)) as directory:
        measure_disk(url, directory)
    commit = "unknown"
    if shutil.which("git"):
        commit = subprocess.run(["git", "-C", ROOT, "describe", "--always", "--dirty"], capture_output=True, text=True).stdout.strip()
    print(f"\n{machine()}\n\nCommit {commit}, {time.strftime('%Y-%m-%d')}\n\n| | Measured | Budget | |\n|---|---|---|---|")
    for row in rows:
        print("| " + " | ".join(row) + " |")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

"""Runs a part of the Web Platform Tests in the real browser.

Usage: run.py [--shard=N/COUNT] [--step=N] [--limit=SECONDS] [--jobs=N] [--update] [--verbose] TWB [PATH...]

Everything has to pass, except for what expected.txt lists. With --update, that
file is written again. With paths, only tests that contain one of them run.
"""

import argparse
import collections
import concurrent.futures
import json
import os
import re
import select
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
WPT = os.path.join(HERE, "../../.deps/wpt")
EXPECTED = os.path.join(HERE, "expected.txt")
DIRECTORIES = ["dom", "domparsing", "webstorage", "html/webappapis", "html/semantics/forms", "html/browsers/history",
               "url", "fetch/api/headers", "FileAPI"]
# Tests that need a special server, a remote control, other hosts, or a person;
# and suggestions that are not in a standard.
LEFT_OUT = re.compile(r"\.(py|sub|https|tentative|serviceworker|sharedworker|worker)\.|-manual\.|/(resources|support|tools|crashtests)/|"
                      r"/tentative/|/(stream-html|all-stream-methods|idlharness|customizable-select|customizable-combobox|parts|moveBefore)|\.tentative/|trusted-types")
NEEDS = re.compile(r"testdriver\.js|importScripts|META: global=(?!.*window)")
TYPES = {".html": "text/html", ".htm": "text/html", ".js": "text/javascript", ".css": "text/css", ".json": "application/json",
         ".png": "image/png", ".txt": "text/plain", ".xml": "text/xml", ".xhtml": "application/xhtml+xml",
         ".svg": "image/svg+xml"}
REPORT = """
const here = location.pathname + location.search  // tests may change it
setup({ output: false, explicit_timeout: true })
setTimeout(() => timeout(), LIMIT)
add_completion_callback((tests, harness) => {
  const send = (...a) => console.log('WPT', JSON.stringify([here, ...a]))
  for (const t of tests) send(t.status, t.name.slice(0, 500), String(t.message).slice(0, 300))
  send('done', harness.status, String(harness.message).slice(0, 300))
})
"""


def wrapper(source, script):
    """The page around a test that is only a script."""
    meta = re.findall(r"^// META: (\w+)=(.*)$", source, re.M)
    head = "".join(f"<title>{v}</title>" for k, v in meta if k == "title")
    scripts = "".join(f'<script src="{v}"></script>' for k, v in meta if k == "script")
    self = "<script>self.GLOBAL = { isWindow: () => true, isWorker: () => false, isShadowRealm: () => false }</script>"
    return (f'<!doctype html><meta charset=utf-8>{head}{self}<script src=/resources/testharness.js></script>'
            f'<script src=/resources/testharnessreport.js></script>{scripts}<div id=log></div>'
            f'<script src="{script}"></script>')


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        path = self.path.split("?")[0]
        kind, body = TYPES.get(os.path.splitext(path)[1], "text/plain"), None
        file = os.path.join(WPT, path.lstrip("/"))
        if path == "/resources/testharnessreport.js":
            body = REPORT.replace("LIMIT", str(self.server.limit * 1000)).encode()
        elif match := re.fullmatch(r"(.*\.(any|window))\.html", file):
            if os.path.exists(match[1] + ".js"):
                with open(match[1] + ".js", encoding="utf-8") as f:
                    body = wrapper(f.read(), os.path.basename(match[1]) + ".js").encode()
        if body is None and ".." not in path and os.path.isfile(file):
            with open(file, "rb") as f:
                body = f.read()
        self.send_response(200 if body is not None else 404)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(body or b"")))
        self.end_headers()
        self.wfile.write(body or b"")

    def log_message(self, *_):
        pass


class Server(ThreadingHTTPServer):
    daemon_threads = True

    def handle_error(self, *_):
        pass  # browsers may go away at any time


def find_tests():
    out = []
    for directory in DIRECTORIES:
        for root, _, files in os.walk(os.path.join(WPT, directory)):
            for name in files:
                path = "/" + os.path.relpath(os.path.join(root, name), WPT)
                script = re.search(r"\.(any|window)\.js$", name)
                if LEFT_OUT.search(path) or not (script or name.endswith((".html", ".htm"))):
                    continue
                with open(os.path.join(root, name), encoding="utf-8", errors="replace") as f:
                    source = f.read()
                if NEEDS.search(source) or not (script or "testharness.js" in source):
                    continue
                variants = re.findall(r"""<meta name=["']?variant["']? content=["']([^"']*)["']""", source) or [""]
                out += [(path[:-3] + ".html" if script else path) + v for v in variants]
    return sorted(out)


class Browser:
    def __init__(self, twb, limit):
        self.twb, self.limit, self.process = twb, limit, None

    def start(self):
        env = os.environ | {"ASAN_OPTIONS": "detect_leaks=0"}
        self.process = subprocess.Popen([self.twb, "--headless", "--javascript", "--allow-partial-sandbox"],
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        self.pending, self.errors = b"", collections.deque(maxlen=30)
        threading.Thread(target=self.errors.extend, args=(self.process.stderr,), daemon=True).start()

    def stop(self):
        if self.process:
            self.process.kill()
            self.process.wait()
        self.process = None

    def run(self, base, test):
        """Returns ({name: message or None if it passed}, what became of the page)."""
        if not self.process:
            self.start()
        self.process.stdin.write(f"go {base}{test}\n".encode())
        self.process.stdin.flush()
        results, end = {}, time.monotonic() + 3 * self.limit + 10
        while True:
            while b"\n" in self.pending:
                line, self.pending = self.pending.split(b"\n", 1)
                if line == b"crashed":
                    return results, "crash"
                if not line.startswith(b"console log WPT "):
                    continue
                try:
                    of, status, *more = json.loads(line[16:])
                except ValueError:
                    continue
                if of != test:
                    continue
                if status == "done":
                    return results, "ok" if more[0] == 0 else "timeout" if more[0] == 2 else "error: " + more[1]
                if status != 0 or more[0] not in results:
                    results[more[0]] = more[1] if status else None
            left = end - time.monotonic()
            if left <= 0 or not select.select([self.process.stdout], [], [], left)[0]:
                self.stop()
                return results, "hang"
            data = os.read(self.process.stdout.fileno(), 65536)
            if not data:
                self.stop()
                return results, "crash"
            self.pending += data


def read_expected():
    """{test: None if it is not to be run, or the names of what fails}"""
    out = {}
    if os.path.exists(EXPECTED):
        with open(EXPECTED, encoding="utf-8") as f:
            for line in f.read().splitlines():
                if line.startswith("  "):
                    out[test].add(json.loads(line))
                elif line.startswith("timeout "):
                    out[line[8:]] = None
                elif line and line[0] != "#":
                    test = line
                    out[test] = set()
    return out


def main():
    p = argparse.ArgumentParser()
    p.add_argument("twb")
    p.add_argument("paths", nargs="*")
    p.add_argument("--shard", default="0/1")
    p.add_argument("--step", type=int, default=1, help="run only one in so many")
    p.add_argument("--limit", type=int, default=5, help="seconds for a page")
    p.add_argument("--jobs", type=int, default=1)
    p.add_argument("--update", action="store_true")
    p.add_argument("--verbose", action="store_true")
    args = p.parse_args()
    if not os.path.isdir(WPT):
        print("the Web Platform Tests are missing; run scripts/deps.sh")
        return 77
    shard, shards = map(int, args.shard.split("/"))
    tests = [t for t in find_tests() if not args.paths or any(path in t for path in args.paths)][::args.step][shard::shards]
    expected = read_expected()
    if not args.update and not args.paths:
        tests = [t for t in tests if expected.get(t, ()) is not None]

    server = Server(("127.0.0.1", 0), Handler)
    server.limit = args.limit
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = f"http://127.0.0.1:{server.server_port}"
    local = threading.local()
    browsers = []

    def run(test):
        if not hasattr(local, "browser"):
            local.browser = Browser(args.twb, args.limit)
            browsers.append(local.browser)
        result = local.browser.run(base, test)
        return *result, list(local.browser.errors) if result[1] in ("crash", "hang") else []

    passed, bad, again, new = 0, 0, [], {t: e for t, e in expected.items() if t not in tests}

    def judge(test, results, status, errors):
        nonlocal passed, bad
        failed = {n for n, message in results.items() if message is not None}
        if status.startswith("error") or status == "ok" and not results:
            failed.add("")  # the page as a whole
        was = expected.get(test, set())
        gone = status in ("crash", "hang")
        problems = [f"{status} {b''.join(errors).decode(errors='replace')}"] if gone else []
        if status == "timeout" and was is not None:
            problems.append("it took too long")
        if was is not None:
            problems += [f"failed: {n!r}: {results.get(n) or status}" for n in sorted(failed - was)]
            if not gone and status != "timeout":
                problems += [f"passed, but is in expected.txt: {n!r}" for n in sorted(was - failed)]
        # Some tests measure time, and do not expect to share the computer.
        if problems and not (gone or args.verbose or args.update or test in again):
            again.append(test)
            return
        passed += sum(m is None for m in results.values())
        if status in ("timeout", "hang"):
            new[test] = None
        elif failed:
            new[test] = failed
        if args.verbose:
            problems = [f"{status}: {sum(m is None for m in results.values())} of {len(results)} passed"] + \
                       [f"failed: {n!r}: {results.get(n)}" for n in sorted(failed)]
        if problems and (args.verbose or not args.update or gone):
            bad += 1
            print(test, *problems, sep="\n    ")
        elif test in again:
            print(test, "as expected, but only the second time", sep="\n    ")

    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for test, result in zip(tests, pool.map(run, tests)):
            judge(test, *result)
    for test in list(again):
        judge(test, *run(test))
    for b in browsers:
        b.stop()
    if args.update:
        with open(EXPECTED, "w", encoding="utf-8") as f:
            f.write("# What fails in the Web Platform Tests, written by run.py --update. An empty name\n"
                    "# stands for the page as a whole. Pages that never end are not run.\n")
            for test, names in sorted(new.items()):
                f.write(f"timeout {test}\n" if names is None else test + "\n")
                f.writelines(f"  {json.dumps(n)}\n" for n in sorted(names or ()))
    print(f"{len(tests)} pages, {passed} tests passed" + (f", {bad} pages with surprises" if bad and not args.verbose else ""))
    return 1 if bad and not args.update and not args.verbose else 0


sys.exit(main())

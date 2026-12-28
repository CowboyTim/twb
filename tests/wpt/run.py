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

HERE = os.path.dirname(os.path.abspath(__file__))
WPT = os.path.join(HERE, "../../.deps/wpt")
EXPECTED = os.path.join(HERE, "expected.txt")
DIRECTORIES = ["dom", "domparsing", "webstorage", "html/webappapis", "html/semantics/forms", "html/browsers/history",
               "url", "fetch/api", "FileAPI", "trusted-types", "sanitizer-api", "content-security-policy", "subresource-integrity", "cors",
               "referrer-policy", "x-frame-options", "html/semantics/embedded-content/the-iframe-element", "css/css-flexbox", "css/css-grid",
               "css/css-align", "css/css-font-loading", "css/css-fonts", "css/css-conditional", "css/css-sizing", "css/css-display", "css/css-tables",
               "css/css-backgrounds", "css/css-masking", "css/filter-effects", "css/compositing", "css/css-images", "css/css-transforms",
               "css/geometry", "html/canvas/element", "html/canvas/offscreen",
               "css/css-text-decor", "css/css-ui", "css/css-overflow", "css/css-position", "css/css-properties-values-api", "css/css-values", "css/css-color", "css/css-easing",
               "css/css-variables", "css/css-cascade", "css/selectors", "css/mediaqueries", "css/cssom-view", "css/geometry",
               "css/css-transitions", "css/css-animations", "css/cssom", "css/css-nesting", "css/css-syntax", "svg", "intersection-observer", "resize-observer",
               "shadow-dom", "custom-elements", "css/css-shadow", "import-maps", "webmessaging",
               "html/infrastructure/safe-passing-of-structured-data", "streams", "compression", "encoding", "selection", "editing", "websockets", "workers"]
# The tests of old encodings in forms and links are by the ten thousand, and TWB sends UTF-8 always.
# Tests that need service workers, certificates, a remote control, or a person; and
# suggestions that are not in a standard. Registries for one shadow tree are not there yet.
LEFT_OUT = re.compile(r"/intersection-observer/v2/|/encoding/legacy-mb-|/resize-observer/fragments|/custom-elements/registries/|/editing/edit-context/|\.(https|tentative|serviceworker|sharedworker)\.|-manual\.|/(resources|support|tools|crashtests)/|"
                      r"/tentative/|/(grid-lanes|stream-html|all-stream-methods|idlharness|customizable-select|customizable-combobox|parts|moveBefore)|\.tentative/|"
                      r"ServiceWorker|/gen/.*(shared|service)-?worker|worklet|/README\.html")
# Made by a program, by the thousand and all alike: one in so many is enough.
GENERATED, ONE_IN = re.compile(r"/gen/|/html/canvas/offscreen/"), 4
# Lines of text that run from top to bottom are not supported, which would fail all of these.
VERTICAL = re.compile(r"writing-mode|vertical-(lr|rl)|sideways-|vertWM|-vert\b|wmvert|orthogonal")
NEEDS = re.compile(r"testdriver\.js|serviceWorker\.")
# With --service-workers, the tests of these directories run too. Their names may say https and service
# worker, which is what they are for; the others of LEFT_OUT still do not run. They run over http, as
# names below localhost are secure, too.
SERVICE_WORKERS = ["service-workers/service-worker", "service-workers/cache-storage"]
SERVICE_WORKERS_LEFT_OUT = re.compile(r"/(resources|support|tools|crashtests)/|-manual\.|/tentative/")
GLOBAL = re.compile(r"^//\s*META:\s*global=(.*)$", re.M)
REPORT = """
const here = location.pathname + location.search  // tests may change it
setup({ output: false, explicit_timeout: true })
const stop = timeout  // which tests may call something else
setTimeout(() => stop(), LIMIT)
// A frame repeats what it has said when it is asked to, for those that come late. The harness then counts
// some tests twice and waits forever, if the frame was faster than the question.
const heard = new Map()
addEventListener('message', e => {
  if (e.data?.type !== 'result' || !e.source) return
  if (!heard.has(e.source)) heard.set(e.source, new Set())
  const of = heard.get(e.source), index = e.data.test?.index
  if (of.has(index)) e.stopImmediatePropagation()
  of.add(index)
}, true)
add_completion_callback((tests, harness) => {
  const send = (...a) => console.log('WPT', JSON.stringify([here, ...a]))
  for (const t of tests) send(t.status, t.name.slice(0, 500), String(t.message).slice(0, 300))
  send('done', harness.status, String(harness.message).slice(0, 300))
})
"""


def find_tests(service_workers=False):
    out = []
    for directory in DIRECTORIES + (SERVICE_WORKERS if service_workers else []):
        isServiceWorker = directory in SERVICE_WORKERS
        for root, _, files in os.walk(os.path.join(WPT, directory)):
            for name in files:
                path = "/" + os.path.relpath(os.path.join(root, name), WPT)
                script = re.search(r"\.(any|window|worker)\.js$", name)
                left_out = SERVICE_WORKERS_LEFT_OUT if isServiceWorker else LEFT_OUT
                if left_out.search(path) or not (script or name.endswith((".html", ".htm"))):
                    continue
                with open(os.path.join(root, name), encoding="utf-8", errors="replace") as f:
                    source = f.read()
                if directory.startswith("css/") and VERTICAL.search(path + source):
                    continue
                if (NEEDS.search(source) and not isServiceWorker) or not (script or "testharness.js" in source):
                    continue
                variants = re.findall(r"""<meta name=["']?variant["']? content=["']([^"']*)["']""", source) or [""]
                if directory == "websockets":  # with certificates, and over HTTP/2 and 3
                    variants = [v for v in variants if not re.search("wss|h2|h3", v)]
                pages = [path]
                if script:
                    pages = [path[:-3] + ".html"]
                    if name.endswith(".any.js"):
                        where = GLOBAL.search(source)
                        kinds = re.split(r"[,\s]+", where[1].strip()) if where else ["window", "dedicatedworker"]
                        pages = pages if "window" in kinds else []
                        if "worker" in kinds or "dedicatedworker" in kinds:
                            pages.append(path[:-3] + ".worker.html")
                out += [p + v for p in pages for v in variants]
    out.sort()
    generated = [t for t in out if GENERATED.search(t)]
    left_out = set(generated) - set(generated[::ONE_IN])
    return [t for t in out if t not in left_out]


class Browser:
    def __init__(self, twb, limit):
        self.twb, self.limit, self.process = twb, limit, None

    def start(self):
        env = os.environ | {"ASAN_OPTIONS": "detect_leaks=0"}
        self.process = subprocess.Popen([self.twb, "--headless", "--allow-partial-sandbox"],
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
                more[0] = re.sub(r"(?i)(localhost:)\d{4,5}", r"\1PORT", more[0])  # it is another one every time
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
    p.add_argument("--all", action="store_true", help="show all that fails, whatever expected.txt says")
    p.add_argument("--service-workers", action="store_true",
                   help="also the tests of service workers, which need the feature (not switched on yet)")
    args = p.parse_args()
    if not os.path.isdir(WPT):
        print("the Web Platform Tests are missing; run scripts/deps.sh")
        return 77
    shard, shards = map(int, args.shard.split("/"))
    tests = [t for t in find_tests(args.service_workers) if not args.paths or any(path in t for path in args.paths)][::args.step][shard::shards]
    expected = {} if args.all else read_expected()
    if not args.update and not args.paths:
        tests = [t for t in tests if expected.get(t, ()) is not None]

    from server import Servers  # needs the tests
    servers = Servers(REPORT.replace("LIMIT", str(args.limit * 1000)), args.service_workers)
    local = threading.local()
    browsers = []

    def run(test):
        if not hasattr(local, "browser"):
            local.browser = Browser(args.twb, args.limit)
            browsers.append(local.browser)
        result = local.browser.run(servers.base, test)
        return *result, list(local.browser.errors) if result[1] in ("crash", "hang") else []

    is_whole = not args.paths and shards == args.step == 1
    first = {}
    passed, bad, again, new = 0, 0, [], {} if is_whole else {t: e for t, e in expected.items() if t not in tests}

    def judge(test, results, status, errors):
        nonlocal passed, bad
        failed = {n for n, message in results.items() if message is not None}
        if status.startswith("error") or status == "ok" and not results:
            failed.add("")  # the page as a whole
        if status == "ok" and first.get(test) is not None:
            failed &= first[test]  # what failed only once is not recorded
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
        if problems and not (gone or args.verbose or test in again):
            again.append(test)
            if args.update and status == "ok":
                first[test] = failed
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
    # After an update there may be many.
    with concurrent.futures.ThreadPoolExecutor(1 if len(again) < 50 else max(1, args.jobs // 2)) as pool:
        for test, result in zip(list(again), pool.map(run, list(again))):
            judge(test, *result)
    for b in browsers:
        b.stop()
    servers.stop()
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

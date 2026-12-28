"""The server that the Web Platform Tests expect: their own, with hosts that need
no setting up, as all names below localhost are this computer."""

import logging
import os
import socket
import re
import sys
import threading

HERE = os.path.dirname(os.path.abspath(__file__))
WPT = os.path.realpath(os.path.join(HERE, "../../.deps/wpt"))
for package in ("tools", "tools/wptserve", "tools/third_party/h2/src", "tools/third_party/hpack/src", "tools/third_party/hyperframe/src",
                "tools/third_party/pywebsocket3", "tools/third_party/six"):
    sys.path.insert(0, os.path.join(WPT, package))

from pywebsocket3 import standalone  # noqa: E402
from wptserve import config, handlers, server, stash  # noqa: E402

HOST, OTHER_HOST = "wpt.localhost", "not-wpt.localhost"
# Addresses of this server in the files of the tests of service workers, and where they are put together.
OWN_HTTPS = re.compile(rb"https://(?=(foo:bar@)?(['\"`]|[a-z0-9.-]*wpt\.localhost\b))")
OWN_HTTPS_IN = re.compile(r"^/(common/get-host-info\.sub\.js$|service-workers/)")


def wrapper(source, script):
    """The page around a test that is only a script."""
    meta = re.findall(r"^//\s*META: (\w+)=(.*)$", source, re.M)
    head = "".join(f"<title>{v}</title>" for k, v in meta if k == "title")
    scripts = "".join(f'<script src="{v}"></script>' for k, v in meta if k == "script")
    self = "<script>self.GLOBAL = { isWindow: () => true, isWorker: () => false, isShadowRealm: () => false }</script>"
    return (f'<!doctype html><meta charset=utf-8>{head}{self}<script src=/resources/testharness.js></script>'
            f'<script src=/resources/testharnessreport.js></script>{scripts}<div id=log></div>'
            f'<script src="{script}"></script>')


def worker_page(script):
    """The page for a test that runs in a worker, and tells the page how it went."""
    return (f'<!doctype html><meta charset=utf-8><script src=/resources/testharness.js></script>'
            f'<script src=/resources/testharnessreport.js></script><div id=log></div>'
            f'<script>fetch_tests_from_worker(new Worker("{script}" + location.search))</script>')


def worker_wrapper(source, script):
    """What the worker for a test begins with that can run anywhere."""
    scripts = "".join(f'importScripts("{v}");\n' for v in re.findall(r"^//\s*META: script=(.*)$", source, re.M))
    return ("self.GLOBAL = { isWindow: () => false, isWorker: () => true, isShadowRealm: () => false };\n"
            f'importScripts("/resources/testharness.js");\n{scripts}importScripts("{script}");\ndone();\n')


def on_free_port(make):
    """Calls make(port). Another program can take a port between finding and using it."""
    for _ in range(20):
        try:
            return make(config.get_port(""))
        except OSError:
            pass
    raise OSError("no port is free")


class Servers:
    def __init__(self, report, http_for_https=False):
        """`report` is what testharnessreport.js has to be.

        The tests of service workers want https, which is not spoken here. As names below localhost are secure
        over http, too, the addresses of this server are made http ones with `http_for_https`."""
        logging.getLogger("wptserve").setLevel(logging.CRITICAL)  # tests ask for much that is missing
        self.stash = stash.StashServer(None, authkey=os.urandom(16).hex())
        self.stash.__enter__()

        def send_report(request, response):
            return [("Content-Type", "text/javascript")], report

        def send_wrapper(request, response):
            file = os.path.join(WPT, request.url_parts.path.lstrip("/"))[:-len("html")] + "js"
            if not os.path.isfile(file):
                return 404, [], "there is no such test"
            with open(file, encoding="utf-8") as f:
                return [("Content-Type", "text/html"), *handlers.load_headers(request, file)], wrapper(f.read(), os.path.basename(file))

        def send_worker(request, response):
            """x.any.worker.html and .js are made from x.any.js, and x.worker.html is for x.worker.js."""
            path, kind = os.path.splitext(os.path.join(WPT, request.url_parts.path.lstrip("/")))
            file = (path[:-len(".worker")] if path.endswith(".any.worker") else path) + ".js"
            if not os.path.isfile(file):
                return 404, [], "there is no such test"
            headers = handlers.load_headers(request, file)
            if kind == ".html":
                return [("Content-Type", "text/html"), *headers], worker_page(os.path.basename(path) + ".js")
            with open(file, encoding="utf-8") as f:
                return [("Content-Type", "text/javascript"), *headers], worker_wrapper(f.read(), os.path.basename(file))

        def send_file(request, response):
            result = handlers.file_handler(request, response)
            if http_for_https and OWN_HTTPS_IN.match(request.url_parts.path) and request.url_parts.path.endswith((".js", ".html")):
                response.content = OWN_HTTPS.sub(b"http://", b"".join(response.iter_content(read_file=True)))
                for name, value in list(response.headers):
                    if OWN_HTTPS.search(value):
                        response.headers.set(name, OWN_HTTPS.sub(b"http://", value))
            return result

        routes = [("GET", "/resources/testharnessreport.js", handlers.handler(send_report)),
                  ("GET", "*.any.html", handlers.handler(send_wrapper)),
                  ("GET", "*.window.html", handlers.handler(send_wrapper)),
                  ("GET", "*.any.worker.js", handlers.handler(send_worker)),
                  ("GET", "*.worker.html", handlers.handler(send_worker)),
                  ("*", "/tools/*", handlers.ErrorHandler(404)),
                  ("*", "*.py", handlers.python_script_handler),
                  ("GET", "*.asis", handlers.as_is_handler),
                  ("GET", "*", send_file)]
        ports = {"http": [0, 0], "ws": [0]}  # until the servers have theirs
        self.config = config.ConfigBuilder(logging.getLogger("wptserve"), subdomains={"www", "www1", "www2"}, not_subdomains={"nonexistent"},
                                           browser_host=HOST, alternate_hosts={"alt": OTHER_HOST}, doc_root=WPT, ports=ports,
                                           server_host="127.0.0.1", ssl={"type": "none", "none": {}, "encrypt_after_connect": False}).__enter__()
        # Nothing answers there, but scripts want to know the numbers. They are held, or
        # another server might get one of them.
        self.held = [socket.socket() for _ in range(14)]
        for s in self.held:
            s.bind(("127.0.0.1", 0))
        numbers = iter([s.getsockname()[1] for s in self.held])
        for scheme in ("https", "https-public", "http-public", "wss", "h2", "websocket-h3", "websocket-h3-https"):
            self.config["ports"][scheme] = [next(numbers), next(numbers)]
        self.servers = [on_free_port(lambda port: server.WebTestHttpd(host="127.0.0.1", port=port, doc_root=WPT, routes=routes, config=self.config,
                                                                      bind_address=False)) for _ in range(2)]
        self.config["ports"]["http"] = [s.port for s in self.servers]
        if http_for_https:
            self.config["ports"]["https"] = self.config["ports"]["http"]
        for s in self.servers:
            s.start()

        def web_sockets(port):
            options, _ = standalone._parse_args_and_config(["-H", "127.0.0.1", "-p", str(port), "-d", WPT, "-w", os.path.join(WPT, "websockets/handlers"),
                                                            "--log-level", "critical"])
            options.cgi_directories, options.is_executable_method = [], None
            made = standalone.WebSocketServer(options)
            if not made._sockets:  # it does not mind if the port is taken
                raise OSError("the port for WebSockets is taken")
            self.config["ports"]["ws"] = [port]
            return made

        self.sockets = on_free_port(web_sockets)
        threading.Thread(target=self.sockets.serve_forever, daemon=True).start()
        self.base = f"http://{HOST}:{self.servers[0].port}"

    def stop(self):
        for s in self.held:
            s.close()
        for s in self.servers:
            s.stop()
        self.sockets.shutdown()
        self.sockets.server_close()
        self.stash.__exit__(None, None, None)

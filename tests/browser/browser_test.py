"""Runs the real browser with all its processes.

Usage: browser_test.py TWB [TEST]
"""

import json
import os
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import urllib.parse
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

TWB = None
TIMEOUT = float(os.environ.get("TWB_TEST_TIMEOUT", 20))
HEADER = (0x1F, 0x3A, 0x5F)
BACKGROUND = (0xF4, 0xF1, 0xEA)
PICTURE = (0xC0, 0x20, 0x20)
CHROME = 76  # height of the tab strip and the toolbar
BOOKMARKS_BAR = 30  # below them if there are bookmarks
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
FORM_STYLE = """<style>body, form { margin: 0 } input, textarea, button { display: block; box-sizing: border-box; margin: 0;
width: 300px; height: 40px }</style>"""
LOGIN = f"""<title>Log in</title>{FORM_STYLE}<form method=post action=/login>
<input name=user><input name=password type=password><button>Log in</button></form>"""
# A list that is kept in localStorage, with an address for each view.
APP = FORM_STYLE + """<title>0 things</title><form id=form><input id=text autofocus><button>Add</button></form>
<a id=done href=/app/done style='display:block; height:40px'>Done</a><ul id=list></ul><script type=module>
import { render } from '/render.js'
const load = () => JSON.parse(localStorage.getItem('things') ?? '[]')
const show = () => { render(list, load()); document.title = `${load().length} things ${location.pathname}` }
form.addEventListener('submit', e => {
  e.preventDefault()
  localStorage.setItem('things', JSON.stringify([...load(), text.value]))
  console.log('added', text.value)
  text.value = ''
  show()
})
done.addEventListener('click', e => {
  e.preventDefault()
  history.pushState({ view: 'done' }, '', done.href)
  console.log('length', history.length)
  show()
})
addEventListener('popstate', e => { console.log('state', JSON.stringify(e.state)); show() })
addEventListener('storage', e => { console.log('storage', e.key, e.oldValue, e.newValue, new URL(e.url).pathname); show() })
show()
const answer = await (await fetch('/echo', { method: 'POST', body: JSON.stringify({ a: 1 }) })).json()
console.log('ready', answer.body, answer.method, document.referrer)
</script>"""
FILES = {
    "/login": ("text/html", LOGIN.encode()),
    "/app": ("text/html", APP.encode()),
    "/app/done": ("text/html", APP.encode()),
    "/render.js": ("text/javascript", b"export function render(list, things) { list.replaceChildren(...things.map(t => {"
                   b" const li = document.createElement('li'); li.textContent = t; return li })) }"),
    "/keys": ("text/html", (FORM_STYLE + """<input id=a><textarea id=b></textarea><script>
for (const t of ['keydown', 'keyup', 'paste', 'change'])
  document.addEventListener(t, e => console.log(t, e.key ?? '', e.target.id))
for (const i of [a, b]) i.addEventListener('input', () => console.log(i.id, JSON.stringify(i.value)))
</script>""").encode()),
    "/leave": ("text/html", b"<title>Leaving</title><script>location.replace('/second')</script>"),
    "/early": ("text/html", b"""<title>Early</title><script>
onpopstate = e => console.log('state', JSON.stringify(e.state), location.pathname)
history.replaceState('first', '', '/early/1'); history.pushState('second', '', '/early/2')
history.pushState('dropped', '', '/early/x'); history.replaceState('third', '', '/early/3'); history.back()</script>"""),
    "/storage": ("text/html", b"""<script>
console.log('has', localStorage.length, localStorage.getItem('k'), sessionStorage.getItem('k'), document.cookie)
addEventListener('storage', e => console.log('changed', e.key, localStorage.length))
localStorage.k = 'v'; sessionStorage.k = 's'; document.cookie = 'c=d; max-age=1000'</script>"""),
    "/channel": ("text/html", b"""<script>
const c = new BroadcastChannel('all'), big = 'x'.repeat(100000)
c.onmessage = e => console.log('heard', e.data.n, e.data.big === big, e.origin === origin)
if (location.search) c.postMessage({ n: 1, big })</script>"""),
    "/hostile": ("text/html", b"""<title>Hostile</title><a href=/second>x</a><script>
open('/second'); console.log('opened')
let n = 0; setInterval(() => { location.href = '/hostile?' + ++n }, 50)</script>"""),
    "/busy": ("text/html", b"""<script>let n = 0; addEventListener('storage', () => ++n)
onclick = () => { console.log('busy'); const end = Date.now() + 2500; while (Date.now() < end); const look = () =>
  localStorage.last ? console.log('awake', n < 9000, localStorage.length, localStorage.last) : setTimeout(look, 100); look() }</script>"""),
    "/storm": ("text/html", b"""<script>for (let i = 0; i < 9000; ++i) localStorage['k' + i % 100] = i
localStorage.last = 'yes'; console.log('done')</script>"""),
    "/zone": ("text/html", b"<script>console.log(new Date().getTimezoneOffset())</script>"),
    "/alert": ("text/html", b"<title>Alert</title><script>alert('Hello\\nthere'); console.log('after alert')</script>"),
    "/confirm": ("text/html", b"<script>console.log('answer', confirm('Sure?'))</script>"),
    "/prompt": ("text/html", b"<script>console.log('name', prompt('Name?', 'Bob'))</script>"),
    "/alerts": ("text/html", b"<script>alert('one'); alert('two'); alert('three'); console.log('done')</script>"),
    "/later": ("text/html", b"<title>Later</title><script>setTimeout(() => alert('later'), 1000)</script>"),
    "/prompt-later": ("text/html", b"<script>setTimeout(() => console.log(location.search, prompt('Name?', 'Bob')), 1500)</script>"),
    "/hidden": ("text/html", b"""<title>Hidden</title><script>
console.log('start', document.visibilityState, document.hidden)
addEventListener('visibilitychange', () => console.log('visibility', document.visibilityState, document.hidden))</script>"""),
    "/unsaved": ("text/html", b"""<title>Unsaved</title><a href=/second style='display:block; height:40px'>next</a><script>
onbeforeunload = e => { e.preventDefault(); e.returnValue = '' }</script>"""),
    "/navigating": ("text/html", b"""<title>Navigating</title><script>
onbeforeunload = e => { e.preventDefault(); e.returnValue = ''; location = '/second' }</script>"""),
    "/tight": ("text/html", b"<title>Tight</title><script>let n = 0; setInterval(() => location.href = '/tight?' + ++n, 50)</script>"),
    "/spin": ("text/html", b"<title>Spin</title><script>addEventListener('click', () => { for (;;); })</script>"),
    "/beacon": ("text/html", b"<title>Beacon</title><script>addEventListener('pagehide', () => navigator.sendBeacon('/beacon-report', 'bye'))</script>"),
    "/storage-hide": ("text/html", b"""<title>Hide</title><script>
console.log('saved', localStorage.saved ?? 'none')
addEventListener('pagehide', () => localStorage.saved = location.search || 'x')</script>"""),
    "/cors": ("text/html", b"""<title>CORS</title><meta name=referrer content=no-referrer><script type=module>
const other = `http://localhost:${location.port}`
const tell = p => p.then(async r => `${r.type} ${r.status} ${r.headers.get('x-secret')} ${await r.text()}`, e => e.name)
console.log('allowed', await tell(fetch(other + '/shared')))
console.log('put', await tell(fetch(other + '/shared', { method: 'PUT', headers: { 'X-Mine': '1' } })))
console.log('refused', await tell(fetch(other + '/second')))
console.log('opaque', await tell(fetch(other + '/second', { mode: 'no-cors' })))
console.log('own', await tell(fetch('/shared')))
const x = new XMLHttpRequest; x.open('GET', other + '/shared'); x.onload = () => {
  console.log('xhr', x.status, x.getResponseHeader('x-secret'), x.responseText)
  for (const [name, cors] of [['plain'], ['cors', '']]) {
    const i = new Image; if (cors !== undefined) i.crossOrigin = cors
    i.onload = () => console.log(name, 'loaded'); i.onerror = () => console.log(name, 'failed'); i.src = other + '/picture.png'
  }
}; x.send()</script>"""),
    "/policy": ("text/html", b"""<!DOCTYPE html><title>Policy</title><script nonce=abc>
addEventListener('securitypolicyviolation', e => console.log('violation', e.effectiveDirective, e.blockedURI, e.lineNumber))
console.log('nonce')</script>
<script>console.log('injected')</script><img src=/picture.png onload="console.log('handler')">
<script src=/moved.js></script><script nonce=abc src=/moved.js></script>
<script nonce=abc>fetch('/shared').catch(e => console.log('fetch', e.name))
try { eval('1') } catch (e) { console.log(e.name) }</script>""",
        {"Content-Security-Policy": "default-src 'self'; script-src 'nonce-abc' http://127.0.0.1:*/moved.js; connect-src 'none'; report-uri /report"}),
    "/full": ("text/html", b"""<script>const big = 'x'.repeat(3 << 20)
for (const k of ['a', 'b']) try { localStorage[k] = big; console.log(k) } catch (e) { console.log(k, e.name) }</script>"""),
    "/downloads": ("text/html", b"""<title>Downloads</title><style>body{margin:0}a{display:block;height:50px}</style>
<a href=/report.zip>zip</a><a href=/attached target=_blank>attached</a><a download=mine.html href=/second>named</a>
<a id=b download=made.txt>blob</a><a href=/slow.bin>slow</a><a href=/gone download>gone</a><a href=/short.bin>short</a>
<script>b.href = URL.createObjectURL(new Blob(['made here']))</script>"""),
    "/report.zip": ("application/zip", b"PK" + bytes(range(256)) * 1000),
    "/attached": ("text/html", b"<script>alert(1)</script>", {"Content-Disposition": "attachment; filename=\"../../evil.html\""}),
    "/pushy": ("text/html", b"""<title>Pushy</title><body><script>
for (let i = 0; i < 5; ++i) document.body.append(Object.assign(document.createElement('iframe'), { src: '/attached?' + i }))
console.log('asked')</script>"""),
    "/upload": ("text/html", b"""<title>Upload</title><style>body{margin:0}input,button{display:block;height:50px}</style>
<form action=/uploaded method=post enctype=multipart/form-data><input type=file name=one onchange='chosen(this)' oncancel='console.log("cancelled")'>
<input type=file name=many multiple accept=.txt onchange='chosen(this)'><button>Send</button></form>
<script>async function chosen(i) {
  console.log('chosen', i.value, ...await Promise.all(Array.from(i.files, async f => f.name + '=' + (await f.slice(0, 9).text()))))
}</script>"""),
    "/clip-write": ("text/html", b"<title>Write</title><style>body{margin:0}button{display:block;height:50px;width:300px}</style>"
                    b"<button id=w>write</button><script>w.onclick = async () => { try { await navigator.clipboard.writeText('from the page');"
                    b" console.log('wrote') } catch (e) { console.log('write', e.name) } }</script>"),
    "/clip-read": ("text/html", b"<title>Read</title><style>body{margin:0}button{display:block;height:50px;width:300px}</style>"
                   b"<button id=r>read</button><script>r.onclick = () => navigator.clipboard.readText().then(t => console.log('read', t),"
                   b" e => console.log('read', e.name))</script>"),
    "/clip-read-now": ("text/html", b"<script>navigator.clipboard.readText().then(t => console.log('early', t),"
                       b" e => console.log('early', e.name))</script>"),
    "/clip-leave": ("text/html", b"<title>Leave</title><style>body{margin:0}button,a{display:block;height:40px;width:300px}</style>"
                    b"<button id=r>read</button><a href=/second>next</a><script>onbeforeunload = e => { e.preventDefault(); e.returnValue = '' }"
                    b"; r.onclick = () => navigator.clipboard.readText().then(t => console.log('read', t), e => console.log('read', e.name))"
                    b"</script>"),
    "/clip-alert": ("text/html", b"<title>Alert</title><style>body{margin:0}button{display:block;height:40px;width:300px}</style>"
                    b"<button id=r>read</button><script>r.onclick = () => { navigator.clipboard.readText().then(t => console.log('read', t),"
                    b" e => console.log('read', e.name)); setTimeout(() => alert('there'), 300) }</script>"),
    "/": ("text/html", ARTICLE.encode()),
    "/style.css": ("text/css", STYLE.encode()),
    "/picture.png": ("image/png", png(200, 100, PICTURE)),
    "/parts": ("text/html", b"<title>Parts</title><style>body{margin:0}a,div{display:block;height:100px}"
               b".tall{height:3000px}</style><a href='#end'>Down</a><a href=/second target=_blank>New tab</a>"
               b"<div class=tall></div><div id=end style='background:#20c020'></div><div class=tall></div>"),
    "/second": ("text/html; charset=utf-8", SECOND.encode()),
}


FRAMED = """<!DOCTYPE html><title>Frames</title><style>body { margin: 0 } iframe { border: 0; display: block; width: 200px; height: 100px }</style>
<iframe src=/inner></iframe><iframe sandbox=allow-scripts src=/inner></iframe><iframe src='%s'></iframe>
<iframe srcdoc='<body style="background:#0000ff">'></iframe>
<script>
onmessage = e => console.log('message', e.origin === origin, e.data)
onload = () => console.log('frames', Array.from(frames, f => { try { return f.document.title } catch (e) { return e.name } }).join())
</script>"""
INNER = """<!DOCTYPE html><title>Inner</title><style>body { margin: 0; background: #00ff00 }</style>
<a href=/second target=_top style="display: block; height: 50px">x</a><script>
let cookie; try { cookie = document.cookie } catch (e) { cookie = e.name }
parent.postMessage(`${origin === 'null'} ${cookie}`, '*')
</script>"""


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    seen = {}
    reports = []

    def answer(self, status, headers, body=b""):
        self.send_response(status)
        for name, value in headers.items():
            self.send_header(name, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def shared(self):
        """For everybody, and says who asked."""
        says = f"{self.command} {self.headers.get('Origin')} {self.headers.get('Referer')}"
        self.answer(200, {"Content-Type": "text/plain", "X-Secret": "1", "Access-Control-Allow-Origin": "*",
                          "Access-Control-Allow-Methods": "PUT", "Access-Control-Allow-Headers": "x-mine"}, says.encode())
    do_OPTIONS = do_PUT = shared

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        if self.path == "/beacon-report":
            type(self).seen["beacon"] = body.decode()
            return self.answer(204, {}, b"")
        if self.path == "/uploaded":
            boundary = self.headers["Content-Type"].split("boundary=")[1].encode()
            parts = [p.split(b"\r\n\r\n", 1) for p in body.split(b"--" + boundary)[1:-1]]
            says = [re.search(b'filename="(.*?)"', head)[1] + b":%d" % (len(content) - 2) for head, content in parts]
            return self.answer(200, {"Content-Type": "text/html"}, b"<title>Got %s</title>" % b" ".join(says))
        body = body.decode()
        if self.path == "/report":
            self.reports.append((self.headers["Content-Type"], json.loads(body)["csp-report"]))
            return self.answer(204, {}, b"")
        if self.path == "/echo":
            answer = {"body": body, "method": self.command}
            return self.answer(200, {"Content-Type": "application/json"}, json.dumps(answer).encode())
        fields = dict(urllib.parse.parse_qsl(body))
        assert self.headers["Content-Type"] == "application/x-www-form-urlencoded"
        if fields.get("password") != "p&=\u00e4":
            return self.answer(200, {"Content-Type": "text/html"}, b"<title>Wrong password</title>" + LOGIN.encode())
        self.answer(303, {"Location": "/account", "Set-Cookie": f"user={fields['user']}; HttpOnly"})

    def do_GET(self):
        if self.path == "/shared":
            return self.shared()
        if self.path.startswith("/sw-import/imported.js"):
            type(self).seen["imports"] = type(self).seen.get("imports", 0) + 1
        if self.path == "/sw-update/worker.js":
            # Its text changes with /sw-update/flip, so that an update of it is a new script.
            version = type(self).seen.get("sw-update", 1)
            return self.answer(200, {"Content-Type": "text/javascript"}, f"// version {version}\n".encode() + SW_UPDATE_WORKER)
        if self.path == "/sw-update/flip":
            type(self).seen["sw-update"] = 2
            return self.answer(204, {}, b"")
        if self.path == "/sw-restart/worker.js" and type(self).seen.get("sw-restart-down"):
            # The server is down for this script: a worker that starts must come from the store.
            return self.answer(503, {}, b"")
        if self.path == "/sw-frames/worker.js":
            # Only a frame of the same site may ask for it: the test checks that nobody did.
            type(self).seen["sw-frames-worker"] = True
        if self.path == "/sw-frames/":
            other = f"http://localhost:{self.server.server_port}/sw-frames/cross"
            return self.answer(200, {"Content-Type": "text/html"}, SW_FRAMES.replace("@OTHER@", other).encode())
        if self.path.startswith("/cors-cookie"):
            # Allows the null origin with credentials, and says which cookies came along.
            return self.answer(200, {"Content-Type": "text/plain", "Access-Control-Allow-Origin": "null",
                                     "Access-Control-Allow-Credentials": "true"},
                               f"[{self.headers.get('Cookie', '')}]".encode())
        if self.path == "/moved.js":
            return self.answer(302, {"Location": f"http://localhost:{self.server.server_port}/there.js"})
        if self.path == "/there.js":
            return self.answer(200, {"Content-Type": "text/javascript"}, b"console.log('there')")
        if self.path == "/account":
            cookies = self.headers.get("Cookie", "")
            if "user=" not in cookies:
                return self.answer(303, {"Location": "/login"})
            name = cookies.split("user=")[1]
            return self.answer(200, {"Content-Type": "text/html"}, f"<title>Hello {name}</title>"
                               "<script>console.log('cookies', `[${document.cookie}]`)</script>".encode())
        if self.path.startswith("/cookie"):
            # Says which cookies came along, and sets one.
            type(self).seen[self.path] = self.headers.get("Cookie", "")
            image = self.path.startswith("/cookie.png")
            body = png(10, 10, PICTURE) if image else (
                f"<title>[{self.headers.get('Cookie', '')}]</title><img src='http://localhost:"
                f"{self.server.server_port}/cookie.png?{self.path}'>").encode()
            self.send_response(200)
            self.send_header("Content-Type", "image/png" if image else "text/html")
            self.send_header("Set-Cookie", "secret=crumb; Max-Age=3600" + ("; SameSite=None; Secure" if image else ""))
            self.send_header("Cache-Control", "no-store" if image else "max-age=600")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            return self.wfile.write(body)
        if self.path == "/framed":  # and what else, on the other site
            other = f"http://localhost:{self.server.server_port}/inner"
            return self.answer(200, {"Content-Type": "text/html"}, (FRAMED % other).encode())
        if self.path == "/inner":
            return self.answer(200, {"Content-Type": "text/html", "Set-Cookie": "a=1"}, INNER.encode())
        if self.path == "/redirect":
            self.send_response(302)
            self.send_header("Location", "/second")
            self.send_header("Content-Length", "0")
            return self.end_headers()
        if self.path in ("/slow.bin", "/short.bin"):  # begins, and then waits or breaks off
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", "1000000")
            self.end_headers()
            self.wfile.write(b"x" * 1000)
            self.wfile.flush()
            self.close_connection = True
            return time.sleep(0 if self.path == "/short.bin" else 30)
        path = self.path.split("?")[0]
        found = path in FILES
        kind, body, *more = FILES.get(path, ("text/html", b"<title>Not found</title>"))
        self.send_response(200 if found else 404)
        self.send_header("Content-Type", kind)
        for name, value in more[0].items() if more else ():
            self.send_header(name, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


def environment():
    # Leaks within graphics drivers and libraries are not ours to fix.
    return os.environ | {"TWB_VULKAN_VALIDATION": "1", "ASAN_OPTIONS": "detect_leaks=0"}


class Desktop:
    """A D-Bus with nothing on it but a file chooser, which answers with `answer`: (response, urls), or an error if it is None."""

    def __init__(self, directory):
        self.path, self.answer, self.asked = os.path.join(directory, "bus"), None, []
        self.listener = socket.socket(socket.AF_UNIX)
        self.listener.bind(self.path)
        self.listener.listen()
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        while True:
            try:
                s = self.listener.accept()[0]
            except OSError:
                return
            threading.Thread(target=self.talk, args=(s,), daemon=True).start()

    @staticmethod
    def message(kind, serial, fields, signature="", body=b""):
        out = b"l" + bytes([kind, 0, 1]) + struct.pack("<II", len(body), serial)
        array = b""
        for code, sign, value in fields + ([(8, "g", signature)] if signature else []):
            array += b"\0" * (-len(array) % 8) + bytes([code, 1]) + sign.encode() + b"\0"
            if sign == "u":
                array += struct.pack("<I", value)
            elif sign == "g":
                array += bytes([len(value)]) + value.encode() + b"\0"
            else:
                array += struct.pack("<I", len(value)) + value.encode() + b"\0"
        out += struct.pack("<I", len(array)) + array
        return out + b"\0" * (-len(out) % 8) + body

    def talk(self, s):
        f = s.makefile("rwb")
        def say(data):
            f.write(data)
            f.flush()
        f.read(1)
        while (line := f.readline()) and not line.startswith(b"BEGIN"):
            say({b"AUTH": b"OK " + b"0" * 32, b"NEGO": b"AGREE_UNIX_FD"}.get(line[:4], b"ERROR") + b"\r\n")
        serial = 0
        while head := f.read(16):
            size, asked, fields = struct.unpack("<III", head[4:])
            f_ = f.read(fields + -fields % 8)
            body = f.read(size)
            serial += 2
            reply = [(5, "u", asked), (7, "s", "org.freedesktop.DBus"), (6, "s", ":1.7")]
            if b"\0OpenFile\0" not in f_:
                text = struct.pack("<I", 4) + b":1.7\0"
                say(self.message(2, serial, reply, "s", text) if b"\0Hello\0" in f_ else self.message(2, serial, reply))
                continue
            self.asked.append(body)
            if not self.answer:
                say(self.message(3, serial, [(4, "s", "org.freedesktop.DBus.Error.ServiceUnknown")] + reply))
                continue
            path = "/org/freedesktop/portal/desktop/request/1_7/" + re.search(rb"twb\d+", body)[0].decode()
            say(self.message(2, serial, reply, "o", struct.pack("<I", len(path)) + path.encode() + b"\0"))
            response, urls = self.answer
            strings = b""
            for u in urls:
                strings += b"\0" * (-len(strings) % 4) + struct.pack("<I", len(u)) + u.encode() + b"\0"
            entry = struct.pack("<I", 4) + b"uris\0" + b"\2as\0"
            entry += b"\0" * (-len(entry) % 4) + struct.pack("<I", len(strings)) + strings
            result = struct.pack("<III", response, len(entry), 0)[:8] + entry
            say(self.message(4, serial + 1, [(1, "o", path), (2, "s", "org.freedesktop.portal.Request"), (3, "s", "Response"),
                                              (7, "s", ":1.8")], "ua{sv}", result))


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
        self.lines = getattr(self, "lines", [])  # all so far
        while True:
            while b"\n" in self.pending:
                line, self.pending = self.pending.split(b"\n", 1)
                self.lines.append(line.decode())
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

    def expect_all(self, *patterns):
        """The same for events that may come in any order."""
        left = list(patterns)
        while left:
            line = self.expect("|".join(f"(?:{p})" for p in left))[0]
            left.remove(next(p for p in left if re.fullmatch(p, line)))

    def screenshot(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "shot.png")
            self.send(f"screenshot {path}")
            self.expect("saved .*")
            return read_png(path)

    def page(self):
        """The pixels of the page alone: pixel(x, y)."""
        pixel = self.screenshot()[2]
        return lambda x, y: pixel(x, y + CHROME)

    def click(self, x, y, button=""):
        """Clicks in the page."""
        self.send(f"click {x} {y + CHROME} {button}")

    def state(self, window=-1):
        self.send("state")
        return json.loads(self.expect("state (.*)")[1])[window]

    def tab(self):
        state = self.state()
        return state["tabs"][state["active"]]

    def go(self, address):
        self.send(f"go {address}")
        self.expect("loaded .*")

    def quit(self):
        self.send("quit")
        assert self.process.wait(TIMEOUT) == 0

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

    def open(self, path="/", *options):
        b = Browser("--headless", *options, self.url + path)
        b.expect(f"loaded {re.escape(self.url)}.*")
        return b

    def assertArticle(self, browser, size=(1024, 768)):
        width, height, pixel = browser.screenshot()
        self.assertEqual((width, height), size)
        self.assertEqual(pixel(5, 5 + CHROME), HEADER)
        self.assertEqual(pixel(50, 150 + CHROME), PICTURE)
        self.assertEqual(pixel(width // 2, height - 5), BACKGROUND)

    def assertNotice(self, browser):
        width, height, pixel = browser.screenshot()
        self.assertEqual(pixel(5, 5 + CHROME), NOTICE_BACKGROUND)
        message = {pixel(x, y + CHROME // 2) for x in range(width // 2 - 100, width // 2 + 100)
                   for y in range(height // 2 - 40, height // 2)}
        self.assertIn((255, 255, 255), message)

    def assertSecondPage(self, browser):
        self.assertEqual(browser.page()(5, 5), (0x20, 0xC0, 0x20))

    def test_shows_an_article(self):
        with Browser("--headless", self.url) as b:
            b.expect("title An article")
            b.expect("loaded .*")
            self.assertArticle(b)
            b.send("quit")
            self.assertEqual(b.process.wait(TIMEOUT), 0)

    def test_downloads(self):
        with tempfile.TemporaryDirectory() as directory:
            def content(name):
                with open(os.path.join(directory, name), "rb") as f:
                    return f.read()

            with self.open("/downloads", "--downloads", directory) as b:
                b.click(10, 10)
                b.expect("downloaded report.zip")
                self.assertEqual(content("report.zip"), FILES["/report.zip"][1])
                b.click(10, 10)
                b.expect(r"downloaded report \(1\).zip")
                # The tab that this would open has nothing to show.
                b.click(10, 60)
                b.expect("downloaded evil.html")
                self.assertEqual(content("evil.html"), FILES["/attached"][1])
                b.click(10, 110)
                b.expect("downloaded mine.html")
                self.assertEqual(content("mine.html"), SECOND.encode())
                b.click(10, 160)
                b.expect("downloaded made.txt")
                self.assertEqual(content("made.txt"), b"made here")
                b.click(10, 260)
                b.expect("download-failed gone: the server answers 404")
                b.click(10, 310)
                b.expect("download-failed short.bin: response truncated")

                b.click(10, 210)
                b.expect("download slow.bin")
                self.assertIn("slow.bin.part", os.listdir(directory))
                wait_until(lambda: b.state()["downloads"][0]["received"] == 1000, "progress")
                state = b.state()
                self.assertEqual(state["downloads"][0]["state"], "running")
                self.assertEqual(state["downloads"][0]["length"], 1000000)
                self.assertEqual(len(state["tabs"]), 1)
                self.assertEqual(state["tabs"][0]["title"], "Downloads")
                # Through the list, with the keyboard shortcut and the pointer.
                b.send("key ctrl+j")
                b.screenshot()
                shown = b.state()["downloads"][0]
                b.send(f"click {shown['stopX']} {shown['stopY']}")
                b.expect("download-cancelled slow.bin")
                b.send(f"click {shown['stopX']} {shown['stopY']}")
                self.assertEqual(b.state()["downloads"][0]["name"], "short.bin")

                b.click(10, 700)  # closes the list
                b.click(10, 210)
                b.expect("download slow.bin")
                b.quit()
            wait_until(lambda: not any(n.endswith(".part") for n in os.listdir(directory)), "the end of what is not complete")
            self.assertEqual(sorted(os.listdir(directory)), ["evil.html", "made.txt", "mine.html", "report (1).zip", "report.zip"])

    def test_downloads_nobody_asked_for(self):
        with tempfile.TemporaryDirectory() as directory, Browser("--headless", "--downloads", directory, self.url + "/pushy") as b:
            b.expect_all("downloaded evil.html", "loaded .*", "console log asked")
            b.go(self.url + "/second")
            self.assertEqual(os.listdir(directory), ["evil.html"])

    def test_downloads_that_are_typed(self):
        with tempfile.TemporaryDirectory() as directory:
            with Browser("--headless", "--downloads", directory, self.url + "/report.zip") as b:
                b.expect("downloaded report.zip")
                b.expect("loaded twb:newtab")
        # Without a place for it, there is an error.
        with Browser("--headless", self.url + "/report.zip") as b:
            b.expect("download-failed report.zip: there is no folder for downloads")

    def test_uploads(self):
        with tempfile.TemporaryDirectory() as directory:
            for name, text in {"b.txt": "second", "a.txt": "first one", "big.bin": "x" * 3000000, ".hidden": ""}.items():
                with open(os.path.join(directory, name), "w") as f:
                    f.write(text)
            os.mkdir(os.path.join(directory, "more"))
            with self.open("/upload") as b:
                def choose(path):
                    b.send("key ctrl+a")
                    b.send("text " + path)
                    b.send("key enter")

                b.click(20, 20)
                b.expect("chooser")
                choose(directory)
                files = wait_until(lambda: [f for f in b.state()["files"] if f["name"] == "big.bin"] and b.state()["files"], "the list")
                self.assertEqual([f["name"] for f in files if f["name"] != ".."], ["more", "a.txt", "b.txt", "big.bin"])
                b.send("key escape")
                b.expect("console log cancelled")

                b.click(20, 20)
                b.expect("chooser")
                choose(os.path.join(directory, "big.bin"))
                b.expect(r"console log chosen C:\\fakepath\\big.bin big.bin=xxxxxxxxx")
                b.click(20, 70)
                b.expect("chooser")
                choose(directory)
                files = wait_until(lambda: [f for f in b.state()["files"] if f["name"] == "b.txt"], "the list")
                b.send(f"click {files[0]['x']} {files[0]['y']} double")
                b.expect(r"console log chosen C:\\fakepath\\b.txt b.txt=second")
                b.click(20, 120)
                b.expect("loaded .*/uploaded")
                self.assertEqual(b.tab()["title"], "Got big.bin:3000000 b.txt:6")

    def test_uploads_through_the_desktop(self):
        with tempfile.TemporaryDirectory() as directory:
            desktop = Desktop(directory)
            for name in ("a b.txt", "c.txt"):
                with open(os.path.join(directory, name), "w") as f:
                    f.write(name)
            url = "file://" + urllib.parse.quote(directory)
            env = environment() | {"DBUS_SESSION_BUS_ADDRESS": "unix:path=" + desktop.path}
            with Browser("--headless", "--desktop", self.url + "/upload", env=env) as b:
                b.expect("loaded .*")
                desktop.answer = (0, [url + "/a%20b.txt", url + "/c.txt"])
                b.click(20, 70)
                b.expect("console log chosen .* a b.txt=a b.txt c.txt=c.txt")
                self.assertIn(b"*.[tT][xX][tT]\0", desktop.asked[0])
                desktop.answer = (1, [])
                b.click(20, 20)
                b.expect("console log cancelled")
                self.assertNotIn(b"filters", desktop.asked[1])
                desktop.answer = None
                b.click(20, 20)
                b.expect("chooser")

    def test_incognito_downloads(self):
        with tempfile.TemporaryDirectory() as directory, self.open("/", "--downloads", directory) as b:
            b.send("key ctrl+shift+n")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/report.zip")
            b.expect("downloaded report.zip")
            self.assertEqual(len(b.state()["downloads"]), 1)
            self.assertEqual(b.state(0)["downloads"], [])

    def test_starts_without_an_address(self):
        with Browser("--headless") as b:
            b.expect("ready")
            b.expect("loaded twb:newtab")
            self.assertEqual(b.state()["address"], "")
            b.go(self.url)
            self.assertArticle(b)

    def test_follows_a_link_in_a_new_process(self):
        with self.open() as b:
            old = b.renderer()
            b.click(20, 215)
            b.expect("title Second")
            b.expect(f"loaded {self.url}/second")
            self.assertSecondPage(b)
            self.assertNotEqual(b.renderer(), old)
            wait_until(lambda: not os.path.exists(f"/proc/{old}"), "the old process to end")
            self.assertEqual(set(children(b.process.pid)),
                             {"twb-files", "twb-gpu", "twb-network", "twb-renderer", "twb-decoder"})

    def log_in(self, b):
        """Fills in the form with the keyboard."""
        b.click(50, 20)
        b.send("text ada")
        b.send("key tab")
        b.send("text p&=\u00e4")
        b.send("key enter")

    def test_logs_in_with_a_form(self):
        for options in ((), ("--no-javascript",)):
            with self.open("/login", *options) as b:
                b.click(50, 20)
                b.send("text ada")
                b.click(50, 100)
                b.expect("title Wrong password")
                b.expect("loaded .*")
                self.log_in(b)
                if not options:
                    b.expect(r"console log cookies \[\]")  # as the cookie is not for scripts
                b.expect("title Hello ada")
                b.expect("loaded .*/account")
                b.go(self.url + "/login")
                b.go(self.url + "/account")
                self.assertEqual(b.tab()["title"], "Hello ada")
                b.send("key alt+left")
                b.expect("loaded .*/login")
                b.send("reload")  # of what was the answer to a form
                b.expect("loaded .*/login")

    def test_runs_scripts_unless_told_not_to(self):
        with Browser("--headless", self.url + "/leave") as b:
            b.expect("loaded .*/second")
            self.assertFalse(b.tab()["back"])
            b.send("resize 1024 1100")
            b.go("twb:settings")
            b.click(290, 788)  # do not run
            b.expect("loaded twb:settings")
            b.go(self.url + "/leave")
            self.assertEqual(b.tab()["title"], "Leaving")
        with self.open("/leave", "--no-javascript") as b:
            self.assertEqual(b.tab()["title"], "Leaving")

    def test_runs_an_app_in_two_tabs(self):
        with Browser("--headless", self.url + "/app") as b:
            b.expect_all(r'console log ready \{"a":1\} POST ', "loaded .*")
            b.send("text milk")
            b.send("key enter")
            b.expect("console log added milk")
            b.expect("title 1 things /app")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/app")
            b.expect_all("console log ready .*", "loaded .*")
            wait_until(lambda: b.tab()["title"] == "1 things /app", "the same list")
            b.click(50, 20)
            b.send("text tea")
            b.click(50, 60)
            # From two processes, so in any order.
            b.expect_all("console log added tea", r'console log storage things \["milk"\] \["milk","tea"\] /app')
            wait_until(lambda: [t["title"] for t in b.state()["tabs"]] == ["2 things /app"] * 2, "both titles")

    def test_other_origins_decide_who_reads(self):
        with Browser("--headless", self.url + "/cors") as b:
            for line in (f"allowed cors 200 null GET {self.url} None", f"put cors 200 null PUT {self.url} None", "refused TypeError",
                         "opaque opaque 0 null ", "own basic 200 1 GET None None", f"xhr 200 null GET {self.url} None"):
                b.expect(re.escape("console log " + line))
            b.expect_all("console log plain loaded", "console log cors failed")

    def test_frames(self):
        with Browser("--headless", self.url + "/framed") as b:
            b.expect_all("console log message true false a=1", "console log message false true SecurityError",
                         "console log frames Inner,SecurityError,SecurityError,", "loaded .*")
            pixel = b.page()
            self.assertEqual([pixel(150, y) for y in (80, 180, 380)], [(0, 255, 0), (0, 255, 0), (0, 0, 255)])
            self.assertNotEqual(pixel(150, 280), (0, 255, 0))  # of another site
            b.click(10, 110)  # the sandbox keeps it from leading elsewhere
            b.expect("console error The sandbox .*")
            b.click(10, 10)
            b.expect("loaded .*/second")

    def test_policies_are_enforced(self):
        with Browser("--headless", self.url + "/policy") as b:
            b.expect_all("console log nonce", "console log there", "console log fetch TypeError", "console log EvalError",
                                 "console log violation script-src-elem inline 0", "console log violation script-src-attr inline 0",
                                 rf"console log violation script-src-elem {self.url}/moved.js 0",
                                 rf"console log violation connect-src {self.url}/shared 1", "console log violation script-src eval 2")
            self.assertEqual([l for l in b.lines if "injected" in l or "handler" in l], [])
            wait_until(lambda: len(Handler.reports) == 5, "the reports")
        self.assertEqual({t for t, _ in Handler.reports}, {"application/csp-report"})
        self.assertEqual({r["document-uri"] for _, r in Handler.reports}, {self.url + "/policy"})

    def test_apps_have_a_history(self):
        with Browser("--headless", self.url + "/app") as b:
            b.expect_all("console log ready .*", "loaded .*")
            old = b.renderer()
            b.click(20, 100)
            b.expect("console log length 2")
            b.expect("title 0 things /app/done")
            self.assertEqual(b.tab()["url"], self.url + "/app/done")
            b.send("key alt+left")
            b.expect("console log state null")
            b.expect("title 0 things /app")
            self.assertEqual(b.tab()["url"], self.url + "/app")
            b.send("key alt+right")
            b.expect(r'console log state \{"view":"done"\}')
            self.assertEqual(b.renderer(), old)
            b.send("reload")
            b.expect("console log ready .*")
            self.assertEqual(b.tab()["title"], "0 things /app/done")
            self.assertTrue(b.tab()["back"])

    def test_history_changes_before_the_page_is_shown(self):
        with self.open("/second") as b:
            b.send(f"go {self.url}/early")
            b.expect('console log state "second" /early/2')
            b.send("key alt+left")
            b.expect('console log state "first" /early/1')
            b.send("key alt+left")
            b.expect("loaded .*/second")

    def test_keys_and_clipboard_reach_the_page(self):
        with self.open("/keys") as b:
            b.click(50, 20)
            b.send("key x")
            b.expect("console log keydown x a")
            b.expect("console log keyup x a")
            b.send("text some words")
            b.expect('console log a "some words"')
            b.send("key ctrl+a")
            b.send("key ctrl+c")
            b.click(50, 60)
            b.expect("console log change  a")
            b.send("key ctrl+v")
            b.expect('console log b "some words"')
            b.send("key enter")
            b.expect(r'console log b "some words\\n"')
            # What is typed into the address bar does not concern the page.
            b.send("key ctrl+l")
            b.send("text secret")
            b.send("key ctrl+a")
            b.send("key ctrl+c")
            self.assertEqual(b.state()["address"], "secret")
            b.click(50, 60)
            b.send("key ctrl+v")
            b.expect(r'console log b "some words\\nsecret"')

    def test_keeps_what_sites_store(self):
        with tempfile.TemporaryDirectory() as profile:
            options = ("--profile", profile)
            nothing, all_kept = "console log has 0 null null ", "console log has 1 v null c=d"
            with Browser("--headless", *options, self.url + "/storage") as b:
                b.expect(nothing)
                b.expect("loaded .*")
                b.go("http://localhost:" + self.url.split(":")[-1] + "/storage")  # another origin
                b.send("reload")
                b.expect("console log has 1 v s c=d")
                b.quit()
            files = os.listdir(os.path.join(profile, "storage"))
            self.assertEqual(len(files), 2)
            with Browser("--headless", *options, self.url + "/storage") as b:
                b.expect(all_kept)
                b.expect("loaded .*")
                b.send("key ctrl+shift+n")
                b.expect("loaded twb:newtab")
                b.send(f"go {self.url}/storage")
                b.expect(nothing)
                b.expect("loaded .*")
                b.send("window 0")
                b.send("key ctrl+t")
                b.expect("loaded twb:newtab")
                b.quit()
            self.assertEqual(sorted(files), sorted(os.listdir(os.path.join(profile, "storage"))))

    def test_scripts_know_the_time_zone(self):
        with Browser("--headless", self.url + "/zone", env=environment() | {"TZ": "Asia/Tokyo"}) as b:
            b.expect("console log -540")

    def test_busy_pages_survive_a_storm_of_changes(self):
        with self.open("/busy") as b:
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send("key ctrl+tab")
            b.click(50, 50)
            b.expect("console log busy")
            for i in range(5000):
                b.send(f"move {i % 500} 300")
            b.send("key ctrl+tab")
            b.send(f"go {self.url}/storm")
            b.expect("console log done")
            b.expect("console log awake true 101 yes")

    def test_tabs_can_talk_to_each_other(self):
        with self.open("/channel") as b:
            other = "http://localhost:" + self.url.split(":")[-1]  # must not hear it
            heard = "console log heard 1 true true"
            for url, results in ((other + "/channel", []), (other + "/channel?send", [heard]), (self.url + "/channel?send", [heard])):
                b.send("key ctrl+t")
                b.expect("loaded twb:newtab")
                b.send(f"go {url}")
                b.expect_all("loaded .*", *results)
            b.send("reload")
            b.expect_all("loaded .*", heard)
            b.quit()
            self.assertEqual(sum("heard" in line for line in b.lines), 3)

    def test_storage_is_limited(self):
        with Browser("--headless", self.url + "/full") as b:
            b.expect("console log a")
            b.expect("console log b QuotaExceededError")

    def test_pages_cannot_hold_the_user(self):
        with Browser("--headless", self.url + "/hostile") as b:
            b.expect("console log opened")
            b.expect("title Hostile")
            wait_until(lambda: "hostile?" in b.tab()["url"], "it to go on")
            b.send(f"go {self.url}/second")
            b.expect("loaded .*/second")
            time.sleep(0.3)
            self.assertEqual([t["title"] for t in b.state()["tabs"]], ["Second"])

    def test_scrolls(self):
        with self.open() as b:
            b.send("wheel 100 100 0 100")
            b.expect("painted .*")
            self.assertEqual(b.page()(50, 50), PICTURE)
            b.send("key end")
            b.expect("painted .*")
            self.assertEqual(b.page()(50, 50), BACKGROUND)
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
            # Other signals from outside do nothing to the first process of a PID namespace.
            for _ in range(2):
                old = b.renderer()
                os.kill(old, signal.SIGKILL)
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
            b.expect(f"painted 595x{487 - CHROME}")
            self.assertArticle(b, (595, 487))

    def test_processes_are_sandboxed(self):
        with self.open() as b:
            found = children(b.process.pid)
            self.assertEqual(set(found), {"twb-files", "twb-gpu", "twb-network", "twb-renderer", "twb-decoder"})
            for pid in found.values():
                with open(f"/proc/{pid}/status") as f:
                    status = f.read()
                self.assertIn("NoNewPrivs:\t1", status)
                self.assertIn("Seccomp:\t2", status)

    def test_children_end_with_the_browser(self):
        with self.open() as b:
            pids = children(b.process.pid).values()
            self.assertEqual(len(pids), 5)
            b.process.kill()
            wait_until(lambda: not any(os.path.exists(f"/proc/{p}") and "Z" not in
                       open(f"/proc/{p}/stat").read().split()[2] for p in pids),
                       "the child processes to end")

    def test_restarts_the_gpu_process(self):
        with self.open() as b:
            b.click(20, 215, "middle")
            b.expect("loaded .*/second")
            renderer = b.renderer()
            for _ in range(3):
                old = children(b.process.pid)["twb-gpu"]
                os.kill(old, signal.SIGKILL)
                wait_until(lambda: children(b.process.pid).get("twb-gpu", old) != old, "a new GPU process")
                wait_until(lambda: b.page()(5, 5) == HEADER, "the page in the new one")
                self.assertArticle(b)
            self.assertEqual(b.renderer(), renderer)
            b.send("key ctrl+tab")
            self.assertSecondPage(b)
            # If it keeps happening, trying again makes no sense.
            os.kill(children(b.process.pid)["twb-gpu"], signal.SIGKILL)
            self.assertEqual(b.process.wait(TIMEOUT), 1)

    def test_tabs_crash_independently(self):
        with self.open() as b:
            b.click(20, 215, "middle")
            b.expect("loaded .*/second")
            first, second = (t["renderer"] for t in b.state()["tabs"])
            self.assertNotEqual(first, second)
            os.kill(second, signal.SIGKILL)  # in the background
            b.expect("crashed")
            self.assertArticle(b)
            self.assertEqual(b.renderer(), first)
            b.send("key ctrl+2")
            self.assertNotice(b)
            b.send("key f5")
            b.expect("loaded .*/second")
            self.assertSecondPage(b)
            os.kill(first, signal.SIGKILL)
            b.expect("crashed")
            self.assertSecondPage(b)
            self.assertEqual([t["notice"] for t in b.state()["tabs"]], ["This page has crashed", ""])

    def test_opens_and_closes_tabs(self):
        with self.open() as b:
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            self.assertTrue(b.state()["typing"])
            b.send(f"text {self.url}/second")
            b.send("key enter")
            b.expect("loaded .*/second")
            self.assertEqual([t["title"] for t in b.state()["tabs"]], ["An article", "Second"])
            b.send("click 50 20")  # the first tab
            self.assertArticle(b)
            b.send("click 50 20 middle")
            self.assertSecondPage(b)
            self.assertEqual(len(b.state()["tabs"]), 1)
            b.send("key ctrl+shift+t")
            b.expect("loaded .*")
            self.assertArticle(b)
            b.send("click 431 20")  # its close button
            self.assertEqual([t["title"] for t in b.state()["tabs"]], ["Second"])
            b.send("key ctrl+w")
            self.assertEqual(b.process.wait(TIMEOUT), 0)

    def test_links_open_tabs(self):
        with self.open("/parts") as b:
            b.click(20, 110)  # target=_blank
            b.expect("loaded .*/second")
            self.assertEqual((b.state()["active"], len(b.state()["tabs"])), (1, 2))
            self.assertSecondPage(b)

    def test_goes_back_and_forward(self):
        with self.open() as b:
            b.send("wheel 100 100 0 50")
            b.expect("painted .*")
            b.click(20, 165)
            b.expect("loaded .*/second")
            self.assertFalse(b.tab()["forward"])
            b.send("key alt+left")
            b.expect("loaded .*")
            page = b.page()
            self.assertEqual((page(5, 45), page(5, 55)), (HEADER, PICTURE))  # still scrolled
            self.assertTrue(b.tab()["forward"])
            b.send("click 56 56")  # the forward button
            b.expect("loaded .*/second")
            self.assertSecondPage(b)
            # Something new replaces what was ahead.
            b.send("click 22 56")
            b.expect("loaded .*")
            b.go(self.url + "/parts")
            self.assertFalse(b.tab()["forward"])

    def test_goes_back_within_a_page(self):
        green = (0x20, 0xC0, 0x20)
        with self.open("/parts") as b:
            renderer = b.renderer()
            b.click(20, 20)
            wait_until(lambda: b.page()(20, 20) == green, "the end")
            self.assertEqual(b.state()["address"], self.url + "/parts#end")
            b.send("key alt+left")
            wait_until(lambda: b.page()(20, 20) != green, "the start")
            self.assertEqual(b.state()["address"], self.url + "/parts")
            b.send("key alt+right")
            wait_until(lambda: b.page()(20, 20) == green, "the end again")
            self.assertEqual(b.renderer(), renderer)

    def test_address_bar(self):
        with self.open() as b:
            b.go(self.url + "/second")
            b.send("key ctrl+l")
            b.send("text article")
            state = b.state()
            self.assertEqual(state["address"], "article")
            self.assertEqual(state["suggestions"], [self.url + "/"])
            b.send("key escape")
            self.assertEqual(b.state()["address"], self.url + "/second")
            b.send("text article")
            b.send("key down")
            self.assertEqual(b.state()["address"], self.url + "/")
            b.send("key enter")
            b.expect("loaded .*")
            self.assertArticle(b)
            b.send("key ctrl+l")
            # Without choosing one, only what is typed counts. Words go nowhere.
            b.send("text an article")
            self.assertEqual(b.state()["suggestions"], [self.url + "/"])
            b.send("key enter")
            b.expect("failed an article: unsupported address")
            b.send("key ctrl+l")
            b.send(f"text {self.url[len('http://'):]}")
            b.send("key enter")
            b.expect("loaded .*")
            self.assertArticle(b)
            # Copies, and pastes over what is selected.
            b.send("click 400 56")
            b.send("key ctrl+c")
            b.send("text x")
            self.assertEqual(b.state()["address"], "x")
            b.send("key ctrl+v")
            wait_until(lambda: b.state()["address"] == f"x{self.url}/", "the pasted text")
            b.click(500, 300)
            self.assertFalse(b.state()["typing"])
            self.assertEqual(b.state()["address"], self.url + "/")

    def test_offers_plain_http_only_when_https_was_a_guess(self):
        port = self.server.server_port
        with Browser("--headless") as b:
            b.expect("loaded .*")
            for address, button in ((f"twb.test:{port}", "Try without encryption"),
                                    (f"https://twb.test:{port}", "")):
                b.send(f"go {address}")
                b.expect("failed .*")
                self.assertEqual(b.tab()["button"], button)
            b.send(f"go twb.test:{port}")
            b.expect("failed .*")
            height, middle = 768, 512
            b.send(f"click {middle} {(height + CHROME) // 2 + 60}")
            b.expect(f"failed http://twb.test:{port}/.*")

    def test_bookmarks(self):
        with tempfile.TemporaryDirectory() as profile:
            with Browser("--headless", "--profile", profile, self.url) as b:
                b.expect("loaded http.*")
                b.send("click 968 56")  # the star
                b.send("key ctrl+shift+o")
                b.expect("loaded twb:bookmarks")
                self.assertEqual(b.state()["address"], "twb:bookmarks")
                b.click(172, 93 + BOOKMARKS_BAR)  # new folder
                wait_until(lambda: b.state()["prompt"], "the prompt")
                b.send("text My <b>folder</b>")
                b.send("key enter")
                b.expect("loaded twb:bookmarks")
                b.quit()
            with open(os.path.join(profile, "bookmarks.json")) as f:
                items = json.load(f)["items"]
            self.assertEqual([i["title"] for i in items], ["An article", "My <b>folder</b>"])
            with Browser("--headless", "--profile", profile, self.url) as b:
                b.expect("loaded http.*")
                b.send("key ctrl+d")  # takes it away again
                b.quit()
            with open(os.path.join(profile, "bookmarks.json")) as f:
                self.assertEqual(len(json.load(f)["items"]), 1)

    def test_bookmarks_bar(self):
        def bookmark(path, title=None):
            return {"title": title or path, "url": self.url + path}
        folder = {"title": "Folder", "items": [bookmark("/parts"), {"title": "Inner", "items": [bookmark("/second")]}]}
        many = [bookmark("/none", f"A page with a long title {i}") for i in range(20)]
        with tempfile.TemporaryDirectory() as profile:
            with open(os.path.join(profile, "bookmarks.json"), "w") as f:
                json.dump({"version": 1, "items": [bookmark("/second", "Second"), folder, *many]}, f)
            with Browser("--headless", "--profile", profile, self.url) as b:
                b.expect("loaded http.*")

                def titles(in_folder):
                    b.screenshot()  # draws first
                    return [i["title"] for i in b.state()["bookmarks"] if i["inFolder"] == in_folder]

                def click(title, button=""):
                    b.screenshot()
                    i = next(i for i in b.state()["bookmarks"] if i["title"] == title)
                    b.send(f"click {i['x']} {i['y']} {button}")

                shown = titles(False)
                self.assertEqual(shown[:2], ["Second", "Folder"])
                self.assertEqual(shown[-1], "")  # what leads to the rest
                self.assertLess(len(shown), 12)
                click("")
                self.assertEqual(titles(True)[0], many[len(shown) - 3]["title"])
                self.assertEqual(titles(True)[-1], "")  # all bookmarks
                click("Folder")
                self.assertEqual(titles(True), ["/parts", "Inner", ""])
                click("Folder")
                self.assertEqual(titles(True), [])
                click("Folder")
                click("Inner")
                self.assertEqual(titles(True), ["/second", ""])
                click("/second", "middle")
                b.expect("loaded .*/second")
                state = b.state()
                self.assertEqual((len(state["tabs"]), state["active"]), (2, 0))
                click("Folder")
                b.send("key escape")
                self.assertEqual(titles(True), [])
                click("Second")
                b.expect("loaded .*/second")
                self.assertEqual(b.state()["address"], self.url + "/second")
                # The page gets the room when the bar goes.
                green = (0x20, 0xC0, 0x20)
                self.assertNotEqual(b.page()(500, 10), green)
                b.send("key ctrl+shift+b")
                wait_until(lambda: b.page()(500, 10) == green and b.page()(500, 767 - CHROME) == green, "the page")
                self.assertEqual(titles(False), [])
                with open(os.path.join(profile, "settings.json")) as f:
                    self.assertEqual(json.load(f)["showBookmarksBar"], "no")

    def test_web_pages_cannot_reach_internal_pages(self):
        for link in ("twb:settings", "twb:do?what=set&name=allowThirdPartyCookies&value=yes"):
            FILES["/internal"] = ("text/html", f"<title>x</title><style>a{{display:block;height:200px}}</style>"
                                  f"<a href='{link}'>x</a>".encode())
            with self.open("/internal") as b:
                b.click(50, 100)
                b.click(50, 100, "middle")
                b.screenshot()
                state = b.state()
                self.assertEqual([t["url"] for t in state["tabs"]], [self.url + "/internal"])

    def test_third_party_cookies_are_blocked_until_allowed(self):
        with tempfile.TemporaryDirectory() as profile, \
                Browser("--headless", "--profile", profile) as b:
            b.expect("loaded .*")

            def third_party(n):
                # The picture is from another site: localhost instead of 127.0.0.1.
                for i in range(2):
                    b.go(f"{self.url}/cookie{n}{i}")
                return Handler.seen[f"/cookie.png?/cookie{n}1"]
            self.assertEqual(third_party(1), "")
            self.assertEqual(Handler.seen["/cookie11"], "secret=crumb")
            b.go("twb:settings")
            b.click(230, 437)  # allow
            b.expect("loaded twb:settings")
            with open(os.path.join(profile, "settings.json")) as f:
                self.assertEqual(json.load(f)["allowThirdPartyCookies"], "yes")
            self.assertEqual(third_party(2), "secret=crumb")
            # The process that replaces a crashed one has to know too.
            os.kill(children(b.process.pid)["twb-network"], signal.SIGKILL)
            wait_until(lambda: "twb-network" not in children(b.process.pid), "its end")
            self.assertEqual(third_party(3), "secret=crumb")
            b.go("twb:settings")
            b.click(170, 437)  # block
            b.expect("loaded twb:settings")
            self.assertEqual(third_party(4), "")

    def test_keeps_cookies_and_history(self):
        with tempfile.TemporaryDirectory() as profile:
            for expected in ("[]", "[secret=crumb]"):
                with Browser("--headless", "--profile", profile, f"{self.url}/cookie{len(expected)}") as b:
                    b.expect("title " + re.escape(expected))
                    b.expect("loaded .*")
                    b.quit()
            with Browser("--headless", "--profile", profile) as b:
                b.expect("loaded .*")
                b.send("key ctrl+h")
                b.expect("loaded twb:history")
                b.click(180, 195)  # the last one visited
                b.expect(f"loaded {self.url}/cookie14")

    def test_deletes_cookies_after_asking(self):
        with self.open("/cookie-delete1") as b:
            b.send("resize 1024 1100")
            b.go("twb:settings")
            b.click(249, 892)
            b.expect("loaded twb:settings.ask=cookies")
            b.go(self.url + "/cookie-delete2")
            self.assertEqual(Handler.seen["/cookie-delete2"], "secret=crumb")
            b.send("key alt+left")
            b.expect("loaded twb:settings.ask=cookies")
            b.click(165, 154)
            b.expect("loaded twb:settings")
            b.go(self.url + "/cookie-delete3")
            self.assertEqual(Handler.seen["/cookie-delete3"], "")

    def test_the_browser_process_has_few_files(self):
        with tempfile.TemporaryDirectory(dir="/var/tmp") as outside:
            path = os.path.join(outside, "shot.png")
            with self.open("/storage") as b:
                b.send(f"screenshot {path}")
                b.expect("cannot write .*")
            self.assertEqual(os.listdir(outside), [])
            # The rest works from there, if it is where the profile is.
            with Browser("--headless", "--profile", outside, self.url + "/storage") as b:
                b.expect("loaded http.*")
                b.send(f"screenshot {path}")
                b.expect("saved .*")

    def test_deletes_storage_with_the_cookies(self):
        with self.open("/storage") as b:
            b.send("reload")
            b.expect("console log has 1 v s c=d")
            b.expect("loaded .*")
            b.send("resize 1024 1100")
            b.go("twb:settings")
            b.click(249, 892)
            b.expect("loaded twb:settings.ask=cookies")
            b.click(165, 154)
            b.expect("loaded twb:settings")
            b.send(f"go {self.url}/storage")
            b.expect("console log has 0 null null ")

    def test_incognito_leaves_no_trace(self):
        def contents(directory):
            out = {}
            for root, dirs, files in os.walk(directory):
                for name in files + dirs:
                    path = os.path.join(root, name)
                    data = None
                    if os.path.isfile(path):
                        with open(path, "rb") as f:
                            data = f.read()
                    out[path] = (data, os.stat(path).st_mtime_ns if data is not None else 0)
            return out

        with tempfile.TemporaryDirectory() as profile:
            with Browser("--headless", "--profile", profile, self.url + "/cookie") as b:
                b.expect("loaded http.*")
                b.quit()
            before = contents(profile)
            self.assertTrue(any(b"crumb" in (d or b"") for d, _ in before.values()))
            with Browser("--headless", "--profile", profile, "--incognito", self.url + "/cookie-incognito") as b:
                # Knows nothing of the normal cookies.
                b.expect(r"title \[\]")
                b.expect("loaded http.*")
                b.go(self.url + "/cookie-again")
                self.assertEqual(Handler.seen["/cookie-again"], "secret=crumb")
                b.go(self.url)
                b.send("key ctrl+l")
                b.send("text incognito")
                self.assertEqual(b.state()["suggestions"], [])
                b.send("key ctrl+w")
                self.assertEqual(b.process.wait(TIMEOUT), 0)
            self.assertEqual(contents(profile), before)

    def test_incognito_forgets_with_its_last_window(self):
        with self.open("/cookie-normal") as b:
            for i in (1, 2):
                b.send("key ctrl+shift+n")
                b.expect("loaded twb:newtab")
                b.go(f"{self.url}/cookie-window{i}")
                self.assertTrue(b.state()["incognito"])
                self.assertEqual(Handler.seen[f"/cookie-window{i}"], "")
                b.send("key ctrl+w")
                self.assertFalse(b.state()["incognito"])
            b.go(f"{self.url}/cookie-after")
            self.assertEqual(Handler.seen["/cookie-after"], "secret=crumb")

    def test_one_browser_for_each_profile(self):
        with tempfile.TemporaryDirectory() as profile, \
                Browser("--headless", "--profile", profile) as b:
            b.expect("loaded .*")
            second = subprocess.run([TWB, "--allow-partial-sandbox", "--headless", "--profile", profile],
                                    env=environment(), stdin=subprocess.DEVNULL, capture_output=True,
                                    text=True, timeout=TIMEOUT)
            self.assertEqual(second.returncode, 1)
            self.assertIn("already running", second.stderr)
            self.assertEqual(os.stat(os.path.join(profile, "history")).st_mode & 0o077, 0)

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

    def test_window_on_wayland(self):
        if not all(map(shutil.which, ("labwc", "grim", "wtype"))):
            self.skipTest("needs labwc, grim and wtype")
        with tempfile.TemporaryDirectory() as runtime, tempfile.TemporaryDirectory() as profile:
            env = environment() | {"XDG_RUNTIME_DIR": runtime, "WLR_BACKENDS": "headless", "WLR_RENDERER": "pixman",
                                   "WLR_LIBINPUT_NO_DEVICES": "1"}
            for name in ("DISPLAY", "WAYLAND_DISPLAY", "SDL_VIDEO_DRIVER"):
                env.pop(name, None)
            server = subprocess.Popen(["labwc"], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                # Nobody listens at this X11 display, so that using it would fail.
                env |= {"DISPLAY": ":987", "WAYLAND_DISPLAY": wait_until(
                    lambda: [f for f in os.listdir(runtime) if re.fullmatch(r"wayland-\d+", f)], "labwc")[0]}

                # Each wtype is a keyboard of its own. This one only stays, as real ones do:
                # keys of the first to appear would be gone before a program knows of it.
                keyboard = subprocess.Popen(["wtype", "-s", "600000"], env=env)
                self.addCleanup(keyboard.wait)
                self.addCleanup(keyboard.kill)

                def shows(color):
                    picture = subprocess.run(["grim", "-t", "ppm", "-"], env=env, capture_output=True).stdout
                    pixels = picture.split(b"\n", 3)[-1]
                    at = pixels.find(bytes(color))
                    while at >= 0 and at % 3:
                        at = pixels.find(bytes(color), at + 1)
                    return at >= 0

                with Browser("--profile", profile, self.url, env=env) as b:
                    wait_until(lambda: shows(PICTURE), "the page")
                    subprocess.run(["wtype", "-M", "ctrl", "t", "-m", "ctrl"], env=env, check=True)
                    wait_until(lambda: not shows(PICTURE), "a new tab")
                    subprocess.run(["wtype", self.url + "/"], env=env, check=True)
                    subprocess.run(["wtype", "-k", "Return"], env=env, check=True)
                    wait_until(lambda: shows(PICTURE), "the typed address")
                    old = children(b.process.pid)["twb-gpu"]
                    os.kill(old, signal.SIGKILL)
                    wait_until(lambda: children(b.process.pid).get("twb-gpu", old) != old and shows(PICTURE),
                               "a new window")
                    self.assertIsNone(b.process.poll())
            finally:
                server.terminate()
                server.wait()

    def test_window_on_x11(self):
        if not all(map(shutil.which, ("Xvfb", "xdotool", "xwd"))):
            self.skipTest("needs Xvfb, xdotool and xwd")
        read_end, write_end = os.pipe()
        server = subprocess.Popen(
            ["Xvfb", "-displayfd", str(write_end), "-screen", "0", "1280x900x24", "-nolisten", "tcp", "-noreset"],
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

            # Whoever can connect to D-Bus can start programs outside the sandbox.
            runtime = tempfile.TemporaryDirectory()
            self.addCleanup(runtime.cleanup)
            bus = socket.socket(socket.AF_UNIX)
            self.addCleanup(bus.close)
            bus.bind(os.path.join(runtime.name, "bus"))
            bus.listen()
            bus.setblocking(False)
            self.addCleanup(lambda: self.assertRaises(BlockingIOError, bus.accept))
            env["XDG_RUNTIME_DIR"] = runtime.name

            with tempfile.TemporaryDirectory() as profile, Browser("--profile", profile, self.url, env=env) as b:
                window = wait_until(lambda: tool("search", "--name", "^An article - TWB$").split(),
                                    "a window with the page's title")[0]
                wait_until(lambda: shown(window, 50, 226) == PICTURE, "the page")

                def filters(pid):
                    with open(f"/proc/{pid}/status") as f:
                        return int(re.search(r"^Seccomp_filters:\s*(\d+)", f.read(), re.M)[1])

                # Its sandbox, and the one that ends new connections. This may run under others.
                self.assertEqual(filters(children(b.process.pid)["twb-gpu"]), filters(b.process.pid) + 2)

                tool("windowsize", window, "640", "480")
                wait_until(lambda: "640x480" in tool("getwindowgeometry", window), "the new size")
                wait_until(lambda: shown(window, 630, 470) == BACKGROUND, "the resized page")

                tool("mousemove", "--window", window, "50", "226")
                tool("click", "5")  # the wheel, downwards
                wait_until(lambda: shown(window, 50, 126) == PICTURE, "the page to scroll")

                os.kill(children(b.process.pid)["twb-renderer"], signal.SIGKILL)
                wait_until(lambda: shown(window, 5, 81) == NOTICE_BACKGROUND, "the crash notice")
                tool("windowfocus", "--sync", window)
                tool("key", "F5")
                wait_until(lambda: shown(window, 50, 126) == PICTURE, "the page after F5")  # reloading keeps the place

                tool("key", "Home")
                wait_until(lambda: shown(window, 5, 81) == HEADER, "the start of the page")
                tool("mousemove", "--window", window, "20", "291")
                tool("click", "1")
                wait_until(lambda: shown(window, 5, 81) == (0x20, 0xC0, 0x20), "the linked page")

                # Typing goes through the window system.
                tool("key", "ctrl+t")
                wait_until(lambda: tool("search", "--name", "^New tab - TWB$"), "a new tab")
                tool("type", self.url + "/")
                tool("key", "Return")
                wait_until(lambda: shown(window, 5, 81) == HEADER, "the typed address")

                old = children(b.process.pid)["twb-gpu"]
                os.kill(old, signal.SIGKILL)
                window = wait_until(lambda: children(b.process.pid).get("twb-gpu", old) != old and
                                    tool("search", "--name", "^An article - TWB$").split(), "a new window")[0]
                wait_until(lambda: shown(window, 50, 226) == PICTURE, "the page in it")
                self.assertIsNone(b.process.poll())
        finally:
            server.terminate()
            server.wait()


    # ---- Questions and leaving pages ----

    def click_button(self, b, name, window=-1):
        if window >= 0:
            b.send(f"window {window}")  # the window that the commands and clicks go to
        button = b.state(window)["question"]["buttons"][name]
        b.send(f"click {button['x']} {button['y']}")

    def wait_shown(self, b):
        """Until the page is painted in its tab: before that, input does not reach it."""
        wait_until(lambda: not b.tab()["loading"], "the page to be shown")

    def window_count(self, b):
        b.send("state")
        return len(json.loads(b.expect("state (.*)")[1]))

    def test_alert_shows_its_lines_and_is_answered(self):
        with Browser("--headless", self.url + "/alert") as b:
            b.expect("question alert Hello there")
            question = b.state()["question"]
            self.assertEqual(question["kind"], "alert")
            self.assertEqual(question["text"], "Hello\nthere")
            self.assertEqual(question["host"], f"127.0.0.1:{self.server.server_port}")
            self.assertEqual(set(question["buttons"]), {"accept"})
            b.send("key enter")
            b.expect("console log after alert")
            self.assertIsNone(b.state()["question"])

    def test_confirm_is_answered_both_ways(self):
        for button, answer in (("cancel", "false"), ("accept", "true")):
            with Browser("--headless", self.url + "/confirm") as b:
                b.expect("question confirm Sure\\?")
                self.assertEqual(set(b.state()["question"]["buttons"]), {"accept", "cancel"})
                self.click_button(b, button)
                b.expect(f"console log answer {answer}")

    def test_prompt_takes_the_typed_text(self):
        with Browser("--headless", self.url + "/prompt") as b:
            b.expect("question prompt Name\\?")
            b.send("text Alice")
            b.send("key enter")
            b.expect("console log name Alice")

    def test_a_prompt_keeps_what_was_typed_when_its_tab_comes_back(self):
        with Browser("--headless", self.url + "/prompt-later?one") as b:
            b.expect("loaded .*")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            time.sleep(2)  # the first tab asks, but it is not shown
            self.assertIsNone(b.state()["question"])
            b.send("click 50 20")
            b.expect(r"question prompt Name\?")
            b.send("text Carol")
            b.send("click 300 20")  # the second tab
            b.send("click 50 20")
            b.expect(r"question prompt Name\?")
            b.send("key enter")
            b.expect(r"console log \?one Carol")

    def test_what_a_page_writes_can_be_pasted(self):
        with self.open("/clip-write") as b:
            self.wait_shown(b)
            b.click(50, 25)
            b.expect("console log wrote")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/prompt")
            b.expect(r"question prompt Name\?")
            b.send("key ctrl+v")
            time.sleep(0.5)  # the text comes from the GPU process
            b.send("key enter")
            b.expect("console log name from the page")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/keys")
            b.expect("loaded .*")
            b.click(50, 60)
            b.send("key ctrl+v")
            b.expect(r'console log b "from the page"')

    def test_reading_is_allowed_when_the_user_says_so(self):
        with self.open("/clip-write") as b:
            self.wait_shown(b)
            b.click(50, 25)
            b.expect("console log wrote")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/clip-read")
            b.expect("loaded .*")
            b.click(50, 25)
            b.expect("question clipboard .*")
            self.assertEqual(b.state()["question"]["kind"], "clipboard")
            self.assertEqual(set(b.state()["question"]["buttons"]), {"accept", "cancel"})
            self.click_button(b, "accept")  # Paste
            b.expect("console log read from the page")

    def test_reading_is_refused_when_the_user_says_no(self):
        with self.open("/clip-write") as b:
            self.wait_shown(b)
            b.click(50, 25)
            b.expect("console log wrote")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/clip-read")
            b.expect("loaded .*")
            b.click(50, 25)
            b.expect("question clipboard .*")
            self.click_button(b, "cancel")  # Don't allow
            b.expect("console log read NotAllowedError")
            self.assertIsNone(b.state()["question"])

    def test_reading_without_a_click_asks_nothing(self):
        with Browser("--headless", self.url + "/clip-read-now") as b:  # open() would skip what the page logs first
            b.expect("console log early NotAllowedError")
            time.sleep(0.5)
            self.assertIsNone(b.state()["question"])

    def test_closing_a_tab_with_a_clipboard_question_asks_nothing_more(self):
        with Browser("--headless", self.url + "/second") as b:
            b.expect("loaded .*")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/clip-read")
            b.expect("loaded .*")
            b.click(50, 25)
            b.expect("question clipboard .*")
            b.send("click 300 20 middle")  # closes the second tab, which has the question open
            wait_until(lambda: len(b.state()["tabs"]) == 1, "the tab to close")
            time.sleep(0.5)
            self.assertIsNone(b.state()["question"])
            self.assertIsNone(b.process.poll())

    def test_an_alert_of_the_page_takes_the_place_of_a_clipboard_question(self):
        with self.open("/clip-alert") as b:
            self.wait_shown(b)
            b.click(50, 20)
            b.expect("question clipboard .*")
            # The page's own question comes: the clipboard one is answered no, and the alert is shown.
            b.expect("question alert there")
            self.assertEqual(b.state()["question"]["kind"], "alert")
            b.send("key enter")
            b.expect("console log read NotAllowedError")

    def test_leaving_the_page_takes_the_place_of_a_clipboard_question(self):
        with Browser("--headless", self.url + "/clip-leave") as b:
            b.expect("loaded .*")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send("click 50 20")  # the first tab, which is used
            self.wait_shown(b)
            b.click(50, 20)
            b.expect("question clipboard .*")
            # Closing the tab asks the page whether it may be left: the question of the clipboard gives way.
            b.send("click 50 20 middle")
            wait_until(lambda: (b.state()["question"] or {}).get("kind") == "leave", "the question to leave")
            self.click_button(b, "accept")  # Leave
            wait_until(lambda: len(b.state()["tabs"]) == 1, "the tab to close")

    def test_block_more_refuses_the_rest(self):
        with Browser("--headless", self.url + "/alerts") as b:
            b.expect("question alert one")
            self.assertNotIn("block", b.state()["question"]["buttons"])
            b.send("key enter")
            b.expect("question alert two")
            self.click_button(b, "block")
            b.expect("console log done")
            self.assertIsNone(b.state()["question"])

    def test_dialog_of_a_background_tab_waits_for_its_tab(self):
        with Browser("--headless", self.url + "/later") as b:
            b.expect("loaded .*")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            time.sleep(1.5)
            self.assertIsNone(b.state()["question"])
            b.send("click 50 20")  # the first tab
            b.expect("question alert later")

    def test_typing_an_address_keeps_the_dialog(self):
        with Browser("--headless", self.url + "/alert") as b:
            b.expect("question alert Hello there")
            b.send("key ctrl+l")
            b.send("text second")
            self.assertTrue(b.state()["typing"])
            self.assertIsNotNone(b.state()["question"])
            b.send("key escape")  # clears what was typed
            b.send("key escape")  # leaves the address bar
            self.assertFalse(b.state()["typing"])
            self.assertIsNotNone(b.state()["question"])
            b.send("key enter")
            b.expect("console log after alert")

    def test_a_used_page_is_asked_before_a_link_leaves_it(self):
        with self.open("/unsaved") as b:
            self.wait_shown(b)
            b.click(10, 10)
            b.expect("question leave Changes that you made may not be saved.")
            question = b.state()["question"]
            self.assertEqual(question["kind"], "leave")
            self.assertEqual(question["text"], "Changes that you made may not be saved.")
            self.click_button(b, "cancel")  # Stay
            self.assertIsNone(b.state()["question"])
            self.assertEqual(b.tab()["url"], self.url + "/unsaved")
            b.click(10, 10)
            b.expect("question leave .*")
            self.click_button(b, "accept")  # Leave
            b.expect("loaded .*second")

    def test_a_used_tab_is_asked_on_close_and_quit(self):
        with self.open("/unsaved") as b:
            self.wait_shown(b)
            b.click(10, 300)  # uses it, without following the link
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send("click 50 20")
            b.send("key ctrl+w")
            b.expect("question leave .*")
            self.click_button(b, "cancel")
            self.assertEqual(len(b.state()["tabs"]), 2)
            b.send("key ctrl+w")
            b.expect("question leave .*")
            self.click_button(b, "accept")
            wait_until(lambda: len(b.state()["tabs"]) == 1, "the tab to close")
        with Browser("--headless", self.url + "/unsaved") as b:
            b.expect("loaded .*")
            self.wait_shown(b)
            b.click(10, 300)
            b.send("quit")
            b.expect("question leave .*")
            self.click_button(b, "cancel")
            self.assertIsNone(b.state()["question"])
            b.send("quit")
            b.expect("question leave .*")
            self.click_button(b, "accept")
            self.assertEqual(b.process.wait(TIMEOUT), 0)

    def test_a_page_that_was_never_used_is_not_asked(self):
        with self.open("/unsaved") as b:
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send("click 50 20")
            b.send("key ctrl+w")
            wait_until(lambda: len(b.state()["tabs"]) == 1, "the tab to close")
            self.assertIsNone(b.state()["question"])

    def test_a_page_used_long_ago_is_still_asked(self):
        with self.open("/unsaved") as b:
            self.wait_shown(b)
            b.click(10, 300)
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            time.sleep(5.2)
            b.send("click 50 20")
            b.send("key ctrl+w")
            b.expect("question leave .*")
            self.click_button(b, "accept")

    def test_a_page_that_navigates_when_asked_cannot_keep_its_tab(self):
        with self.open("/navigating") as b:
            self.wait_shown(b)
            b.click(10, 300)
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send("click 50 20")
            b.send("key ctrl+w")
            b.expect("question leave .*")
            time.sleep(0.5)
            self.assertEqual(b.state()["question"]["kind"], "leave")
            self.assertEqual(len(b.state()["tabs"]), 2)
            self.click_button(b, "accept")
            wait_until(lambda: len(b.state()["tabs"]) == 1, "the tab to close")

    def test_a_page_that_navigates_on_a_timer_cannot_keep_its_tab(self):
        with self.open("/tight") as b:
            self.wait_shown(b)
            b.click(10, 300)
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send("click 50 20")
            b.send("key ctrl+w")
            wait_until(lambda: len(b.state()["tabs"]) == 1, "the tab to close")

    def test_a_page_that_loops_forever_can_be_closed(self):
        with self.open("/spin") as b:
            self.wait_shown(b)
            b.click(10, 300)  # starts the loop
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send("click 50 20")
            started = time.monotonic()
            b.send("key ctrl+w")
            wait_until(lambda: len(b.state()["tabs"]) == 1, "the tab to close")
            self.assertLess(time.monotonic() - started, 2.5)

    def test_pagehide_storage_is_there_after_a_navigation(self):
        with Browser("--headless", self.url + "/storage-hide") as b:
            b.expect("console log saved none")
            b.expect("loaded .*")
            b.send(f"go {self.url}/storage-hide?2")
            b.expect("console log saved x")
            b.expect("loaded .*")

    def test_pagehide_runs_when_a_tab_closes(self):
        Handler.seen.pop("beacon", None)
        with self.open("/beacon") as b:
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send("click 50 20")
            b.send("key ctrl+w")
            wait_until(lambda: Handler.seen.get("beacon") == "bye", "the beacon of the closed tab")

    def test_pagehide_runs_when_a_window_closes(self):
        Handler.seen.pop("beacon", None)
        with self.open("/second") as b:
            b.send("key ctrl+n")
            b.expect("loaded twb:newtab")
            b.go(self.url + "/beacon")
            self.assertEqual(self.window_count(b), 2)
            b.send("key ctrl+w")
            wait_until(lambda: Handler.seen.get("beacon") == "bye", "the beacon of the closed window")
            wait_until(lambda: self.window_count(b) == 1, "the window to close")

    def test_a_background_tab_is_hidden(self):
        with Browser("--headless", self.url + "/hidden") as b:
            b.expect("console log start visible false")
            b.expect("loaded .*")
            b.send("key ctrl+t")
            b.expect("console log visibility hidden true")  # before the new tab has loaded
            b.expect("loaded twb:newtab")
            b.send("click 50 20")
            b.expect("console log visibility visible false")


    def test_a_renderer_killed_while_its_leave_is_asked_counts_as_yes(self):
        with self.open("/unsaved") as b:
            self.wait_shown(b)
            b.click(10, 300)  # uses it
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send("click 100 20")  # the first tab
            pid = b.renderer()
            b.send("key ctrl+w")
            b.expect("question leave .*")
            os.kill(pid, signal.SIGKILL)
            # The page is gone, so nothing is left to ask it: its tab closes.
            wait_until(lambda: len(b.state()["tabs"]) == 1 and b.state()["question"] is None, "the tab to close")
            self.assertIsNone(b.process.poll())
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")

    def test_prompts_of_two_tabs_get_their_own_answers(self):
        with Browser("--headless", self.url + "/prompt-later?one") as b:
            b.expect("loaded .*")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/prompt-later?two")
            b.expect("loaded .*")
            # Both prompts are asked; only the one of the shown tab is.
            wait_until(lambda: b.state()["question"] is not None, "the prompt of the second tab")
            self.assertEqual(b.state()["question"]["text"], "Name?")
            b.send("text Alice")
            b.send("key enter")
            b.expect(r"console log \?two Alice")
            b.send("click 100 20")  # the first tab: its own prompt, which did not get the text
            b.expect(r"question prompt Name\?")
            b.send("key enter")
            b.expect(r"console log \?one Bob")

    def test_closing_a_tab_with_an_alert_open_asks_nothing_more(self):
        with Browser("--headless", self.url + "/second") as b:
            b.expect("loaded .*")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/alert")
            b.expect("question alert Hello there")
            self.assertEqual(len(b.state()["tabs"]), 2)
            b.send("click 300 20 middle")  # closes the second tab, which has the alert open
            wait_until(lambda: len(b.state()["tabs"]) == 1, "the tab to close")
            time.sleep(0.5)
            self.assertIsNone(b.state()["question"])
            self.assertIsNone(b.process.poll())

    def test_quit_asks_each_window_and_stay_keeps_both(self):
        with self.open("/unsaved") as b:
            self.wait_shown(b)
            b.click(10, 300)  # uses it
            b.send("key ctrl+n")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/unsaved")
            b.expect("loaded .*")
            self.wait_shown(b)
            b.click(10, 300)  # uses the one in the second window
            b.send("quit")
            b.expect("question leave .*")
            self.click_button(b, "accept", window=0)  # Leave the first
            b.expect("question leave .*")
            self.click_button(b, "cancel", window=1)  # Stay in the second
            time.sleep(0.5)
            self.assertIsNone(b.state(0)["question"])
            self.assertEqual(self.window_count(b), 2)
            self.assertEqual(b.state(0)["tabs"][0]["url"], self.url + "/unsaved")
            self.assertEqual(b.state(1)["tabs"][0]["url"], self.url + "/unsaved")
            b.send("quit")
            b.expect("question leave .*")
            self.click_button(b, "accept", window=0)
            b.expect("question leave .*")
            self.click_button(b, "accept", window=1)
            self.assertEqual(b.process.wait(TIMEOUT), 0)

    def test_copy_and_paste_within_a_prompt(self):
        with Browser("--headless", self.url + "/prompt") as b:
            b.expect(r"question prompt Name\?")
            b.send("key ctrl+a")
            b.send("key ctrl+c")  # Bob
            b.send("text Zed")
            self.assertEqual(b.state()["question"]["kind"], "prompt")
            b.send("key ctrl+a")
            b.send("key ctrl+v")
            time.sleep(0.5)  # the clipboard answers later
            b.send("key enter")
            b.expect("console log name Bob")


# ---- Shared workers ----

FILES.update({
    "/shared": ("text/html", b"""<title>Shared</title><script>
const name = new URLSearchParams(location.search).get('name') ?? ''
const w = new SharedWorker('/counter.js', name)
w.onerror = () => console.log('error')
w.port.onmessage = e => console.log('count', e.data)
w.port.postMessage('count')</script>"""),
    "/counter.js": ("text/javascript", b"let count = 0\nonconnect = e => { const port = e.ports[0]; port.onmessage = () => port.postMessage(++count) }"),
    "/missing-worker": ("text/html", b"""<title>Missing</title><script>
const w = new SharedWorker('/no-such-script.js')
w.onerror = () => console.log('error')</script>"""),
    "/plain": ("text/html", b"<title>Plain</title>"),
    "/pipe-a": ("text/html", b"""<title>A</title><script>
const w = new SharedWorker('/pipe.js', 'pipe')
const channel = new MessageChannel()
channel.port1.onmessage = e => console.log('a heard', e.data)
w.port.postMessage('give', [channel.port2])
channel.port1.postMessage('hello from a')</script>"""),
    "/pipe-b": ("text/html", b"""<title>B</title><script>
const w = new SharedWorker('/pipe.js', 'pipe')
w.port.onmessage = e => {
  const p = e.ports[0]
  p.onmessage = m => { console.log('b heard', m.data); p.postMessage('from b') }
}</script>"""),
    # Hands a port that one page sends to the next page that connects, and forwards any later ones.
    "/pipe.js": ("text/javascript", b"""const ports = [], held = []
onconnect = e => {
  const port = e.ports[0]
  ports.push(port)
  port.onmessage = m => {
    const others = ports.filter(p => p !== port)
    if (others.length) for (const p of others) p.postMessage(m.data, m.ports)
    else held.push(...m.ports)
  }
  for (const p of held.splice(0)) port.postMessage('port', [p])
}"""),
})


def renderers(pid, name="twb-renderer"):
    """The pids of the children of this process that have this name, which may still be ending."""
    out = []
    for entry in filter(str.isdigit, os.listdir("/proc")):
        try:
            with open(f"/proc/{entry}/status") as f:
                status = dict(line.split(":\t", 1) for line in f if ":\t" in line)
        except OSError:
            continue
        if int(status["PPid"]) == pid and status["Name"].strip() == name and not status["State"].startswith("Z"):
            out.append(int(entry))
    return out


def alive(pid):
    try:
        with open(f"/proc/{pid}/stat") as f:
            return f.read().split()[2] != "Z"
    except OSError:
        return False


FILES.update({
    # Its first connection is closed at once, so that the second one can ask for the count.
    "/closer.js": ("text/javascript", b"""let count = 0
onconnect = e => { const port = e.ports[0]; if (++count === 1) return port.close(); port.onmessage = () => port.postMessage(count) }"""),
    "/private-start": ("text/html", b"""<title>Private</title><script>
document.cookie = 'first=crumb; max-age=3600'
localStorage.first = 'stored'
const w = new SharedWorker('/counter.js', 'private')
w.port.onmessage = e => console.log('count', e.data)
w.port.postMessage('count')
// Keeps the page, and its window's session, alive for a while after the window has closed.
addEventListener('unload', () => { const end = Date.now() + 300; while (Date.now() < end); })</script>"""),
    "/private-set": ("text/html", b"<title>Set</title><script>document.cookie = 'kept=yes; max-age=3600'; console.log('set')</script>"),
    "/private-check": ("text/html", b"""<title>Check</title><script>
console.log('cookies', `[${document.cookie}]`)
console.log('storage', localStorage.length)
const w = new SharedWorker('/counter.js', 'private')
w.port.onmessage = e => console.log('count', e.data)
w.port.postMessage('count')</script>"""),
    "/closer-page": ("text/html", b"""<title>Closer</title><script>
const w = new SharedWorker('/closer.js', 'closer')
if (location.search) { w.port.onmessage = e => console.log('count', e.data); w.port.postMessage('count') }</script>"""),
})


FILES.update({
    "/long-name": ("text/html", b"""<title>Long</title><script>
const w = new SharedWorker('/counter.js', 'x'.repeat(5000))
w.onerror = () => { console.log('error'); setTimeout(() => console.log('after'), 50) }</script>"""),
})


FILES.update({
    "/blob-shared": ("text/html", b"""<title>Blob</title><script>
const url = URL.createObjectURL(new Blob(["let count = 0\\nonconnect = e => { const port = e.ports[0]; port.onmessage = () => port.postMessage(++count) }"], {type: 'text/javascript'}))
const w = new SharedWorker(url)
w.port.onmessage = e => console.log('count', e.data)
w.port.postMessage('count')</script>"""),
    "/data-shared": ("text/html", b"""<title>Data</title><script>
const w = new SharedWorker("data:text/javascript,onconnect=e=>{const p=e.ports[0];p.onmessage=()=>p.postMessage('data ok')}")
w.port.onmessage = e => console.log(e.data)
w.port.postMessage('go')</script>"""),
})




FILES.update({
    # A data: script of 200 KB: the address is larger than a message, so it goes as a shared blob.
    "/data-200k": ("text/html", b"""<title>Data</title><script>
const w = new SharedWorker("data:text/javascript,/*" + 'x'.repeat(200 * 1024) + "*/onconnect=e=>{const p=e.ports[0];p.onmessage=()=>p.postMessage('data ok')}")
w.port.onmessage = e => console.log(e.data)
w.port.postMessage('go')</script>"""),
    # A name of 100 KB is an error at the constructor, and the page goes on.
    "/long-name-100k": ("text/html", b"""<title>Long</title><script>
const w = new SharedWorker('/counter.js', 'x'.repeat(100 * 1024))
w.onerror = () => { console.log('error'); setTimeout(() => console.log('after'), 50) }</script>"""),
})

FILES.update({
    # A blob: worker inherits the referrer policy of its page, as it inherits the policies: it sends no Referer.
    "/shared-referrer": ("text/html", b"""<title>Referrer</title><meta name=referrer content=no-referrer><script>
const other = `http://localhost:${location.port}`
const script = `onconnect = e => { const p = e.ports[0]; p.onmessage = async () => { try { const r = await fetch('${other}/shared'); p.postMessage('worker ' + await r.text()) } catch (x) { p.postMessage('failed ' + x.name) } } }`
const w = new SharedWorker(URL.createObjectURL(new Blob([script], {type: 'text/javascript'})))
w.port.onmessage = e => console.log(e.data)
w.port.postMessage('go')</script>"""),
    # A data: worker has the origin null: a server that allows all answers it, and it has no referrer.
    "/data-fetch": ("text/html", b"""<title>Fetch</title><script>
const other = location.origin.replace('127.0.0.1', 'localhost')
const worker = (name, url) => new SharedWorker("data:text/javascript,onconnect=e=>{const p=e.ports[0];p.onmessage=async()=>{try{const r=await fetch('" + url + "');p.postMessage('" + name + " ' + await r.text())}catch(x){p.postMessage('" + name + " failed ' + x.name)}}}", name)
for (const [name, url] of [['allowed', other + '/shared'], ['refused', other + '/counter.js']]) {
  const w = worker(name, url)
  w.port.onmessage = e => console.log(e.data)
  w.port.postMessage('go')
}</script>"""),
    # A data: worker has no cookies of the server of its page, not even with credentials, unless they are allowed.
    "/data-cookie": ("text/html", b"""<title>Cookie</title><script>
const data = "data:text/javascript,onconnect=e=>{const p=e.ports[0];p.onmessage=async()=>{try{const r=await fetch('" + location.origin + "/cors-cookie',{credentials:'include'});p.postMessage('cookies ' + await r.text())}catch(x){p.postMessage('failed ' + x.name)}}}"
const w = new SharedWorker(data)
w.port.onmessage = e => {
  console.log(e.data)
  if (e.data.startsWith('cookies')) fetch(location.origin + '/cors-cookie', {credentials: 'include'}).then(r => r.text()).then(t => console.log('page ' + t))
}
w.port.postMessage('go')</script>"""),
    # A data: worker starts a dedicated worker of its own, which it has.
    "/data-nested": ("text/html", b"""<title>Nested</title><script>
const w = new SharedWorker("data:text/javascript,onconnect=e=>{const p=e.ports[0];p.onmessage=()=>{const n=new Worker('data:text/javascript,postMessage(7)');n.onmessage=m=>p.postMessage('nested ' + m.data)}}")
w.port.onmessage = e => console.log(e.data)
w.port.postMessage('go')</script>"""),
})


class WorkerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        cls.url = f"http://127.0.0.1:{cls.server.server_port}"
        # The same server, under a name of another origin.
        cls.other = f"http://localhost:{cls.server.server_port}"

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()

    def test_tabs_of_one_origin_share_a_worker(self):
        with Browser("--headless", self.url + "/shared?name=share") as b:
            b.expect_all("loaded .*", "console log count 1")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/shared?name=share")
            b.expect_all("loaded .*", "console log count 2")

    def test_another_name_or_origin_gets_another_worker(self):
        with Browser("--headless", self.url + "/shared?name=one") as b:
            b.expect_all("loaded .*", "console log count 1")
            for address in (self.url + "/shared?name=two", self.other + "/shared?name=one"):
                b.send("key ctrl+t")
                b.expect("loaded twb:newtab")
                b.send(f"go {address}")
                b.expect_all("loaded .*", "console log count 1")

    def test_a_worker_survives_a_reload_of_one_of_two_pages(self):
        with Browser("--headless", self.url + "/shared?name=reload") as b:
            b.expect_all("loaded .*", "console log count 1")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/shared?name=reload")
            b.expect_all("loaded .*", "console log count 2")
            b.send("reload")
            b.expect_all("loaded .*", "console log count 3")

    def test_a_worker_ends_when_its_last_page_has_gone(self):
        with Browser("--headless", self.url + "/shared?name=ends") as b:
            b.expect_all("loaded .*", "console log count 1")
            # The page and the worker's host.
            wait_until(lambda: len(renderers(b.process.pid)) == 2, "the worker's host to start")
            b.go(self.url + "/plain")
            wait_until(lambda: len(renderers(b.process.pid)) == 1, "the worker's host to end")

    def test_a_missing_worker_script_fires_an_error(self):
        with Browser("--headless", self.url + "/missing-worker") as b:
            b.expect_all("loaded .*", "console log error")

    def test_a_port_sent_through_a_worker_reaches_the_other_page_both_ways(self):
        with Browser("--headless", self.url + "/pipe-a") as b:
            b.expect("loaded .*")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/pipe-b")
            b.expect_all("loaded .*", "console log b heard hello from a", "console log a heard from b")

    def test_incognito_windows_have_workers_of_their_own(self):
        with Browser("--headless", self.url + "/shared?name=private") as b:
            b.expect_all("loaded .*", "console log count 1")
            b.send("key ctrl+shift+n")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/shared?name=private")
            b.expect_all("loaded .*", "console log count 1")
            b.send("window 0")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/shared?name=private")
            b.expect_all("loaded .*", "console log count 2")

    def test_a_new_incognito_window_right_after_a_slow_close_gets_a_new_session(self):
        with Browser("--headless", self.url + "/plain") as b:
            b.expect("loaded .*")
            b.send("key ctrl+shift+n")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/private-start")
            b.expect_all("loaded .*", "console log count 1")
            # The old page is still unloading, so its session is still alive.
            b.send("key ctrl+w")
            b.send("key ctrl+shift+n")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/private-check")
            b.expect_all("loaded .*", r"console log cookies \[\]", "console log storage 0", "console log count 1")
            self.assertTrue(b.state()["incognito"])

    def test_closing_one_of_two_incognito_windows_keeps_the_session_of_the_other(self):
        with Browser("--headless", self.url + "/plain") as b:
            b.expect("loaded .*")
            b.send("key ctrl+shift+n")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/private-set")
            b.expect_all("loaded .*", "console log set")
            b.send("key ctrl+shift+n")
            b.expect("loaded twb:newtab")
            b.send("window 1")
            b.send("key ctrl+w")
            b.send(f"go {self.url}/private-check")
            b.expect_all("loaded .*", r"console log cookies \[kept=yes\]")
            self.assertTrue(b.state()["incognito"])

    def test_a_killed_worker_host_fails_its_pages_and_leaves_the_browser_running(self):
        with Browser("--headless", self.url + "/shared?name=killed") as b:
            b.expect_all("loaded .*", "console log count 1")
            page = b.renderer()
            host = wait_until(lambda: [p for p in renderers(b.process.pid) if p != page] or None, "the worker's host")
            os.kill(host[0], signal.SIGKILL)
            b.expect("console log error")
            self.assertIsNone(b.process.poll())
            b.send("state")
            b.expect("state .*")

    def test_a_worker_that_closes_its_port_lives_while_its_page_does(self):
        with Browser("--headless", self.url + "/closer-page") as b:
            b.expect("loaded .*")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            # The first page's port is closed, but the page stays and so does the worker.
            time.sleep(1.5)
            b.send(f"go {self.url}/closer-page?second")
            b.expect_all("loaded .*", "console log count 2")

    def test_a_worker_with_a_long_name_fails_and_the_page_stays(self):
        with Browser("--headless", self.url + "/long-name") as b:
            b.expect_all("loaded .*", "console log error", "console log after")
            self.assertIsNone(b.process.poll())

    def test_a_killed_network_process_fails_the_workers_and_a_reload_gets_a_working_one(self):
        with Browser("--headless", self.url + "/shared?name=netkill") as b:
            b.expect_all("loaded .*", "console log count 1")
            os.kill(children(b.process.pid)["twb-network"], signal.SIGKILL)
            b.expect("console log error")
            self.assertIsNone(b.process.poll())
            b.send("reload")
            b.expect_all("loaded .*", "console log count 1")

    def test_a_blob_script_shares_a_worker_of_its_page(self):
        with Browser("--headless", self.url + "/blob-shared") as b:
            b.expect_all("loaded .*", "console log count 1")

    def test_a_blob_worker_sends_the_referrer_policy_of_its_page(self):
        with Browser("--headless", self.url + "/shared-referrer") as b:
            b.expect_all("loaded .*", "console log worker GET .* None")

    def test_a_data_script_answers_its_page(self):
        with Browser("--headless", self.url + "/data-shared") as b:
            b.expect_all("loaded .*", "console log data ok")

    def test_a_data_script_of_200_kb_runs(self):
        with Browser("--headless", self.url + "/data-200k") as b:
            b.expect_all("loaded .*", "console log data ok")
            self.assertIsNone(b.process.poll())

    def test_a_name_of_100_kb_is_an_error_and_the_page_lives(self):
        with Browser("--headless", self.url + "/long-name-100k") as b:
            b.expect_all("loaded .*", "console log error", "console log after")
            self.assertIsNone(b.process.poll())

    def test_a_data_worker_is_of_the_null_origin_for_cross_origin_fetches(self):
        with Browser("--headless", self.url + "/data-fetch") as b:
            b.expect_all("loaded .*", "console log allowed GET null None", "console log refused failed TypeError")

    def test_a_data_worker_sends_no_cookies_of_the_server_of_its_page(self):
        with Browser("--headless", self.url + "/cookie1") as b:
            b.expect("loaded .*")
            # Not go(), which skips what comes before "loaded": the worker may be faster than that.
            b.send(f"go {self.url}/data-cookie")
            b.expect_all("loaded .*", "console log page \\[secret=crumb\\]", "console log cookies \\[\\]")

    def test_a_data_worker_starts_a_dedicated_worker(self):
        with Browser("--headless", self.url + "/data-nested") as b:
            b.expect_all("loaded .*", "console log nested 7")

    def test_closing_the_browser_leaves_no_worker_process(self):
        with Browser("--headless", self.url + "/shared?name=quit") as b:
            b.expect_all("loaded .*", "console log count 1")
            pids = wait_until(lambda: renderers(b.process.pid) if len(renderers(b.process.pid)) == 2 else None,
                              "the worker's host")
            b.quit()
            wait_until(lambda: not any(alive(p) for p in pids), "the worker's host to end with the browser")


# ---- Service workers: the pages and scripts of ServiceWorkerTest, one scope or one profile per test ----

SW_UPDATE_WORKER = b"""addEventListener('install', e => e.waitUntil(Promise.resolve()))
addEventListener('activate', e => e.waitUntil(clients.claim()))
addEventListener('message', e => { if (e.data === 'skip') skipWaiting() })"""
SW_CLAIM_WORKER = b"""addEventListener('install', e => e.waitUntil(Promise.resolve()))
addEventListener('activate', e => e.waitUntil(clients.claim()))"""
DATA_FRAME = urllib.parse.quote("<script>console.log('data', typeof navigator.serviceWorker)</script>")
SW_FRAMES = f"""<!DOCTYPE html><title>Frames</title><iframe src="@OTHER@"></iframe><iframe src="data:text/html,{DATA_FRAME}"></iframe>"""

FILES.update({
    "/sw-life/": ("text/html", b"""<title>Life</title><script>
navigator.serviceWorker.addEventListener('message', e => console.log('worker', e.data));
(async () => {
  const reg = await navigator.serviceWorker.register('/sw-life/worker.js')
  console.log('registered', reg.scope.replace(location.origin, ''))
  const w = reg.installing
  if (w) w.onstatechange = () => console.log('state', w.state)
  const ready = await navigator.serviceWorker.ready
  console.log('ready', ready.scope.replace(location.origin, ''))
  console.log('registrations', (await navigator.serviceWorker.getRegistrations()).length)
  const found = await navigator.serviceWorker.getRegistration('/sw-life/')
  console.log('found', found ? found.scope.replace(location.origin, '') : 'none')
})()</script>"""),
    # Reports its install and activate to the pages: a page only sees the states that come after its register().
    "/sw-life/worker.js": ("text/javascript", b"""addEventListener('install', e => e.waitUntil(notify('install')))
addEventListener('activate', e => e.waitUntil(notify('activate')))
async function notify(what) { for (const c of await clients.matchAll({includeUncontrolled: true})) c.postMessage(what) }"""),
    "/sw-msg/": ("text/html", b"""<title>Messages</title><script>
navigator.serviceWorker.addEventListener('message', e => console.log('page heard', e.data));
(async () => {
  const reg = await navigator.serviceWorker.register('/sw-msg/worker.js')
  await navigator.serviceWorker.ready
  reg.active.postMessage('hello')
  reg.active.postMessage('list')
})()</script>"""),
    "/sw-msg/worker.js": ("text/javascript", SW_CLAIM_WORKER + b"""
addEventListener('message', async e => {
  if (e.data === 'hello') return e.source.postMessage('worker heard ' + e.data)
  const list = await clients.matchAll({includeUncontrolled: true})
  for (const c of list) c.postMessage('to client ' + list.length)
})"""),
    "/sw-port/": ("text/html", b"""<title>Port</title><script>
(async () => {
  const reg = await navigator.serviceWorker.register('/sw-port/worker.js')
  const channel = new MessageChannel()
  // What comes back is logged, and after the answer to b the page sends c, which is answered too.
  channel.port1.onmessage = e => {
    console.log('answer', e.data)
    if (e.data === 're b') channel.port1.postMessage('c')
  }
  // The worker is still starting: the port and the messages on it go along, in order.
  const worker = reg.installing || reg.waiting || reg.active
  worker.postMessage('first', [channel.port2])
  channel.port1.postMessage('a')
  channel.port1.postMessage('b')
})()</script>"""),
    "/sw-port/worker.js": ("text/javascript", SW_CLAIM_WORKER + b"""
addEventListener('message', e => {
  const port = e.ports[0]
  port.onmessage = m => port.postMessage('re ' + m.data)
})"""),
    "/sw-claim/": ("text/html", b"""<title>Claim</title><script>
navigator.serviceWorker.addEventListener('controllerchange', () => console.log('changed'))
console.log('controller', navigator.serviceWorker.controller ? 'yes' : 'no')
navigator.serviceWorker.register('/sw-claim/worker.js')</script>"""),
    "/sw-claim/worker.js": ("text/javascript", SW_CLAIM_WORKER),
    "/sw-update/": ("text/html", b"""<title>Update</title><script>
(async () => {
  const reg = await navigator.serviceWorker.register('/sw-update/worker.js')
  await navigator.serviceWorker.ready
  if (!navigator.serviceWorker.controller) {
    await new Promise(r => navigator.serviceWorker.addEventListener('controllerchange', r, {once: true}))
  }
  console.log('controlled')
  reg.addEventListener('updatefound', () => {
    console.log('updatefound')
    const w = reg.installing
    w.addEventListener('statechange', () => {
      if (w.state === 'installed') { console.log('waiting'); w.postMessage('skip') }
    })
  })
  navigator.serviceWorker.addEventListener('controllerchange', () => console.log('takeover'))
  await reg.update()  // the same script: no update
  console.log('unchanged done')
  await fetch('/sw-update/flip')
  await reg.update()  // a new script
})()</script>"""),
    "/sw-import/": ("text/html", b"""<title>Import</title><script>
navigator.serviceWorker.addEventListener('message', e => console.log('greeting', e.data));
(async () => {
  await navigator.serviceWorker.register('/sw-import/worker.js')
  const ready = await navigator.serviceWorker.ready
  ready.active.postMessage('hi')
})()</script>"""),
    "/sw-import/worker.js": ("text/javascript", b"""importScripts('/sw-import/imported.js')
addEventListener('message', e => e.source.postMessage(self.greeting))"""),
    "/sw-import/imported.js": ("text/javascript", b"self.greeting = 'imported hello'"),
    "/sw-unreg/": ("text/html", b"""<title>Unregister</title><script>
(async () => {
  const reg = await navigator.serviceWorker.register('/sw-unreg/worker.js')
  await navigator.serviceWorker.ready
  console.log('unregistered', await reg.unregister())
  console.log('registrations', (await navigator.serviceWorker.getRegistrations()).length)
})()</script>"""),
    "/sw-unreg/worker.js": ("text/javascript", SW_CLAIM_WORKER),
    "/sw-clear/": ("text/html", b"""<title>Clear</title><script>
(async () => {
  await navigator.serviceWorker.register('/sw-clear/worker.js')
  await navigator.serviceWorker.ready
  console.log('registered')
})()</script>"""),
    "/sw-clear/check": ("text/html", b"""<title>Check</title><script>
(async () => {
  console.log('registrations', (await navigator.serviceWorker.getRegistrations()).length)
})()</script>"""),
    "/sw-clear/worker.js": ("text/javascript", SW_CLAIM_WORKER),
    "/sw-frame/": ("text/html", b"""<title>Frame</title><script>
const frame = document.createElement('iframe')
frame.src = '/sw-frame/inner'
let stage = 0
navigator.serviceWorker.onmessage = e => {
  console.log('clients', e.data)
  if (stage === 1) { stage = 2; frame.remove(); ask() }
}
function ask() { navigator.serviceWorker.ready.then(ready => ready.active.postMessage('count')) }
frame.onload = () => { if (stage === 0) { stage = 1; ask() } }
navigator.serviceWorker.register('/sw-frame/worker.js').then(() => document.body.append(frame))</script>"""),
    "/sw-frame/inner": ("text/html", b"<title>Inner</title><p>inside"),
    "/sw-frame/worker.js": ("text/javascript", SW_CLAIM_WORKER + b"""
addEventListener('message', async e => {
  const list = await clients.matchAll({includeUncontrolled: true, type: 'window'})
  e.source.postMessage(list.length)
})"""),
    "/sw-private/": ("text/html", b"""<title>Private</title><script>
(async () => {
  console.log('before', (await navigator.serviceWorker.getRegistrations()).length)
  if (location.search === '?register') {
    await navigator.serviceWorker.register('/sw-private/worker.js')
    await navigator.serviceWorker.ready
    console.log('registered')
  }
  if (location.search === '?inner') {
    await navigator.serviceWorker.register('/sw-private/worker.js', {scope: '/sw-private/inner/'})
    console.log('inner registered')
  }
  console.log('registrations', (await navigator.serviceWorker.getRegistrations()).length)
})()</script>"""),
    "/sw-private/worker.js": ("text/javascript", SW_CLAIM_WORKER),
    "/sw-restart/": ("text/html", b"""<title>Restart</title><script>
navigator.serviceWorker.onmessage = e => console.log(e.data);
(async () => {
  const existing = await navigator.serviceWorker.getRegistration('/sw-restart/')
  if (!existing) await navigator.serviceWorker.register('/sw-restart/worker.js')
  console.log('kept', existing ? 'yes' : 'no')
  const ready = await navigator.serviceWorker.ready
  console.log('ready')
  ready.active.postMessage('hi')
})()</script>"""),
    "/sw-restart/worker.js": ("text/javascript", SW_CLAIM_WORKER + b"""
addEventListener('message', e => e.source.postMessage('worker answers ' + e.data))"""),
    # Sends a message every 100 ms: each one that comes after a kill of the worker's host starts it again.
    "/sw-kill/": ("text/html", b"""<title>Kill</title><script>
navigator.serviceWorker.addEventListener('message', e => console.log('page heard', e.data));
(async () => {
  await navigator.serviceWorker.register('/sw-kill/worker.js');
  const ready = await navigator.serviceWorker.ready;
  let n = 0;
  setInterval(() => ready.active.postMessage('n' + n++), 100);
})()</script>"""),
    "/sw-kill/worker.js": ("text/javascript", SW_CLAIM_WORKER + b"""
addEventListener('message', e => e.source.postMessage('worker heard ' + e.data))"""),
    "/sw-insecure/": ("text/html", b"""<title>Insecure</title><script>
console.log('insecure', typeof navigator.serviceWorker)
try {
  navigator.serviceWorker.register('/sw-insecure/worker.js')
  console.log('insecure register accepted')
} catch (e) {
  console.log('insecure register refused')
}</script>"""),
    "/sw-frames/cross": ("text/html", b"""<title>Cross</title><script>
navigator.serviceWorker.register('/sw-frames/worker.js')
  .then(() => console.log('cross registered'), () => console.log('cross refused'))</script>"""),
    "/sw-bad/": ("text/html", b"""<title>Bad</title><script>
(async () => {
  try {
    const reg = await navigator.serviceWorker.register('/sw-bad/throws.js')
    // A failed install can be over before register() resolves: then there is no installing worker to watch.
    const w = reg.installing
    if (!w) console.log('no installing worker')
    else {
      console.log('installing', w.state)
      w.onstatechange = () => { if (w.state === 'redundant') console.log('redundant') }
    }
  } catch (e) {
    console.log('register failed')
  }
  console.log('after')
})()</script>"""),
    "/sw-bad/throws.js": ("text/javascript", b"throw new Error('the script throws')"),
    "/sw-loop/": ("text/html", b"""<title>Loop</title><script>
navigator.serviceWorker.register('/sw-loop/loops.js').then(() => console.log('registered'), () => console.log('refused'))
console.log('after')</script>"""),
    "/sw-loop/loops.js": ("text/javascript", b"addEventListener('install', () => { for (;;); })"),
})


def ordered(b, *patterns):
    """Each pattern comes, all of them, and each one's first line comes after the one before it. The page's 'loaded'
    comes last whatever the page does, so it is not in the order."""
    b.expect_all(*patterns)
    ordering = [p for p in patterns if not p.startswith("loaded")]
    found = [next(i for i, line in enumerate(b.lines) if re.fullmatch(p, line)) for p in ordering]
    assert found == sorted(found), f"out of order: {b.lines}"


class ServiceWorkerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        cls.url = f"http://127.0.0.1:{cls.server.server_port}"

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()

    def setUp(self):
        self.profile = tempfile.TemporaryDirectory()
        self.addCleanup(self.profile.cleanup)

    def browser(self, *args):
        return Browser("--headless", "--profile", self.profile.name, *args)

    def test_register_installs_activates_and_is_ready(self):
        with self.browser(self.url + "/sw-life/") as b:
            b.expect_all("loaded .*", "console log registered /sw-life/", "console log worker install",
                         "console log worker activate", "console log state activated", "console log ready /sw-life/",
                         "console log registrations 1", "console log found /sw-life/")

    def test_messages_go_both_ways_and_clients_are_listed(self):
        with self.browser(self.url + "/sw-msg/") as b:
            b.expect_all("loaded .*", "console log page heard worker heard hello", "console log page heard to client 1")

    def test_a_port_sent_at_once_while_the_worker_starts_carries_all_messages(self):
        with self.browser(self.url + "/sw-port/") as b:
            ordered(b, "loaded .*", "console log answer re a", "console log answer re b", "console log answer re c")

    def test_claim_gives_a_controller_that_a_reload_keeps(self):
        with self.browser(self.url + "/sw-claim/") as b:
            b.expect_all("loaded .*", "console log controller no", "console log changed")
            b.send("reload")
            b.expect_all("loaded .*", "console log controller yes")

    def test_update_with_a_changed_script_waits_until_skip_waiting(self):
        with self.browser(self.url + "/sw-update/") as b:
            # The same script does not start an update: the update of the changed one comes after 'unchanged done'.
            ordered(b, "loaded .*", "console log controlled", "console log unchanged done", "console log updatefound",
                    "console log waiting", "console log takeover")

    def test_import_scripts_comes_from_the_store_when_the_worker_starts_again(self):
        Handler.seen["imports"] = 0
        with self.browser(self.url + "/sw-import/") as b:
            b.expect_all("loaded .*", "console log greeting imported hello")
            b.quit()
        self.assertEqual(Handler.seen["imports"], 1)
        with self.browser(self.url + "/sw-import/") as b:
            b.expect_all("loaded .*", "console log greeting imported hello")
        self.assertEqual(Handler.seen["imports"], 1)  # the store gave it, not the server

    def test_unregister_removes_the_registration(self):
        with self.browser(self.url + "/sw-unreg/") as b:
            b.expect_all("loaded .*", "console log unregistered true", "console log registrations 0")

    def test_clearing_site_data_removes_the_registrations(self):
        with self.browser(self.url + "/sw-clear/") as b:
            b.expect_all("loaded .*", "console log registered")
            # The settings page asks before it deletes the cookies, which are the site data.
            b.send("resize 1024 1100")
            b.go("twb:settings")
            b.click(249, 892)
            b.expect("loaded twb:settings.ask=cookies")
            b.click(165, 154)
            b.expect("loaded twb:settings")
            b.send("go " + self.url + "/sw-clear/check")
            b.expect_all("loaded .*", "console log registrations 0")

    def test_a_frame_of_the_same_origin_is_a_client_of_its_own(self):
        with self.browser(self.url + "/sw-frame/") as b:
            b.expect_all("loaded .*", "console log clients 2", "console log clients 1")

    def test_incognito_windows_do_not_share_registrations(self):
        with self.browser(self.url + "/sw-private/?register") as b:
            b.expect_all("loaded .*", "console log before 0", "console log registered", "console log registrations 1")
            b.send("key ctrl+shift+n")
            b.expect("loaded twb:newtab")
            b.send("go " + self.url + "/sw-private/")
            b.expect_all("loaded .*", "console log before 0", "console log registrations 0")
            # Its own registration, in a scope of its own, is made in incognito as well.
            b.send("go " + self.url + "/sw-private/?inner")
            b.expect_all("loaded .*", "console log before 0", "console log inner registered", "console log registrations 1")
            # The normal window sees its own registration only, not the two made in incognito.
            b.send("window 0")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send("go " + self.url + "/sw-private/")
            b.expect_all("loaded .*", "console log before 1", "console log registrations 1")

    def test_a_registration_survives_a_restart_with_the_server_down_for_the_script(self):
        with self.browser(self.url + "/sw-restart/") as b:
            b.expect_all("loaded .*", "console log kept no", "console log ready")
            b.quit()
        Handler.seen["sw-restart-down"] = True
        try:
            with self.browser(self.url + "/sw-restart/") as b:
                b.expect_all("loaded .*", "console log kept yes", "console log ready", "console log worker answers hi")
        finally:
            Handler.seen["sw-restart-down"] = False

    def test_a_killed_service_worker_host_is_started_again_by_the_next_message(self):
        with self.browser(self.url + "/sw-kill/") as b:
            b.expect_all("loaded .*", "console log page heard worker heard n.*")  # the worker runs
            page = b.renderer()
            host = wait_until(lambda: [p for p in renderers(b.process.pid) if p != page] or None, "the worker's host")
            os.kill(host[0], signal.SIGKILL)
            # The page goes on, and a later message starts the worker in a new host.
            b.expect("console log page heard worker heard n.*")
            wait_until(lambda: [p for p in renderers(b.process.pid) if p not in (page, host[0])] or None, "a new host")
            self.assertIsNone(b.process.poll())

    def test_a_service_worker_host_killed_at_the_load_is_started_again(self):
        # The page's first messages start the worker's host, which is killed as soon as the page has loaded: there is
        # no way to hold it in its start from here, as the install and the first messages are already done by then.
        with self.browser(self.url + "/sw-kill/") as b:
            b.expect("loaded .*")
            page = b.renderer()
            host = wait_until(lambda: [p for p in renderers(b.process.pid) if p != page] or None, "the worker's host")
            os.kill(host[0], signal.SIGKILL)
            b.expect("console log page heard worker heard n.*")
            wait_until(lambda: [p for p in renderers(b.process.pid) if p not in (page, host[0])] or None, "a new host")
            self.assertIsNone(b.process.poll())

    def snapshot(self, directory):
        """What is in a directory, with the sizes and the times of the files."""
        out = {}
        for root, dirs, files in os.walk(directory):
            for name in dirs + files:
                path = os.path.join(root, name)
                st = os.stat(path, follow_symlinks=False)
                out[os.path.relpath(path, directory)] = (st.st_size, st.st_mtime_ns)
        return out

    def test_the_store_is_not_written_by_pages_without_service_workers(self):
        store = os.path.join(self.profile.name, "serviceworkers")
        with Browser("--headless", "--profile", self.profile.name, self.url + "/plain") as b:
            b.expect("loaded .*")
            for address in ("/second", "/", "/sw-frame/inner", "/parts"):
                b.send("go " + self.url + address)
                b.expect("loaded .*")
            b.quit()
        self.assertEqual(os.listdir(store), [])

    def test_a_visit_to_a_page_with_a_service_worker_writes_nothing_new(self):
        store = os.path.join(self.profile.name, "serviceworkers")
        with self.browser(self.url + "/sw-life/") as b:
            b.expect_all("loaded .*", "console log ready /sw-life/")
            b.quit()
        before = self.snapshot(store)
        self.assertTrue(before)  # the registration is there
        with Browser("--headless", "--profile", self.profile.name, self.url + "/sw-life/") as b:
            b.expect_all("loaded .*", "console log ready /sw-life/")
            b.quit()
        self.assertEqual(self.snapshot(store), before)

    def test_no_service_workers_on_an_insecure_address(self):
        address = socket.gethostbyname(socket.gethostname())
        if address.startswith("127."):
            self.skipTest("no address of this machine that is not loopback")
        # A server on that one address, which the one of the class does not listen on.
        server = ThreadingHTTPServer((address, 0), Handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(lambda: (server.shutdown(), server.server_close()))
        with self.browser(f"http://{address}:{server.server_port}/sw-insecure/") as b:
            b.expect_all("loaded .*", "console log insecure undefined", "console log insecure register refused")

    def test_a_frame_of_another_site_is_not_run(self):
        # TWB shows a note in place of a frame of another site, so its script never runs and never asks for a worker.
        with self.browser(self.url + "/sw-frames/") as b:
            b.expect_all("loaded .*", "console log data undefined")
        self.assertNotIn("sw-frames-worker", Handler.seen)

    def test_a_worker_whose_script_throws_leaves_the_page_going(self):
        with self.browser(self.url + "/sw-bad/") as b:
            b.expect_all("loaded .*", "console log after", "console log (register failed|no installing worker|redundant)")
            self.assertTrue(b.state())

    def test_an_install_that_never_ends_leaves_the_page_going(self):
        with self.browser(self.url + "/sw-loop/") as b:
            b.expect_all("loaded .*", "console log after")
            b.go(self.url + "/plain")
            self.assertTrue(b.state())


# The Cache API: pages that use caches of their origin, and the browser restarted, in incognito, cleared, and with
# workers and frames of their own.

def cache_page(title, script):
    return f"<title>{title}</title><script>{script}</script>".encode()


def tree(directory):
    """What is in a directory, with the sizes and the times of the files."""
    out = {}
    for root, dirs, files in os.walk(directory):
        for name in dirs + files:
            path = os.path.join(root, name)
            st = os.stat(path, follow_symlinks=False)
            out[os.path.relpath(path, directory)] = (st.st_size, st.st_mtime_ns)
    return out


CACHE_FILES = {
    "/cache/basic": ("text/html", cache_page("Cache", """
(async () => {
  const cache = await caches.open('v1')
  await cache.put('/item', new Response('hello', {headers: {'Content-Type': 'text/plain', 'X-Mine': 'yes'}}))
  const hit = await cache.match('/item')
  console.log('match', hit.status, await hit.text(), hit.headers.get('x-mine'))
  console.log('has', await caches.has('v1'), await caches.has('v2'))
  console.log('keys', (await cache.keys()).map(r => new URL(r.url).pathname).join(','))
  console.log('delete', await cache.delete('/item'), await cache.delete('/item'))
  console.log('after', await cache.match('/item'))
  console.log('done')
})()""")),
    "/cache/binary": ("text/html", cache_page("Binary", """
(async () => {
  const bytes = new Uint8Array(1 << 20)
  for (let i = 0; i < bytes.length; i++) bytes[i] = (i * 31 + (i >> 8)) & 255
  const cache = await caches.open('bin')
  await cache.put('/bin', new Response(bytes, {headers: {'Content-Type': 'application/octet-stream'}}))
  const back = new Uint8Array(await (await cache.match('/bin')).arrayBuffer())
  console.log('binary', back.length, back.every((v, i) => v === bytes[i]))
})()""")),
    # Writes with ?write, and otherwise only reads.
    "/cache/keep": ("text/html", cache_page("Keep", """
(async () => {
  const cache = await caches.open('keep')
  if (location.search === '?write') {
    await cache.put('/kept', new Response('stored before the restart'))
    console.log('written')
  } else {
    const hit = await cache.match('/kept')
    console.log('kept', hit ? await hit.text() : 'nothing')
  }
})()""")),
    "/cache/other": ("text/html", cache_page("Other", """
(async () => {
  console.log('other', await caches.has('keep'), (await caches.keys()).length)
})()""")),
    "/cache/inc": ("text/html", cache_page("Incognito", """
(async () => {
  const cache = await caches.open('inc')
  if (location.search === '?write') {
    await cache.put('/item', new Response('incognito text'))
    console.log('written')
  } else {
    const hit = await cache.match('/item')
    console.log('read', hit ? await hit.text() : 'nothing')
  }
})()""")),
    "/cache/hold": ("text/html", cache_page("Hold", """
(async () => {
  window.old = await caches.open('old')
  await old.put('/x', new Response('before the clear'))
  console.log('held')
  let reported = false
  setInterval(async () => {
    if (reported) return
    try { await old.keys() } catch (e) { reported = true; console.log('old', e.name) }
  }, 200)
})()""")),
    "/cache/after": ("text/html", cache_page("After", """
(async () => {
  console.log('after keys', (await caches.keys()).length)
  const cache = await caches.open('old')
  console.log('reopened', (await cache.keys()).length)
})()""")),
    "/cache/probe": ("text/html", cache_page("Probe", """
(async () => {
  console.log('probe', await caches.has('nothing'), (await caches.keys()).length, await caches.match('/nothing'))
})()""")),
    "/cache/forty": ("text/html", cache_page("Forty", """
(async () => {
  const cache = await caches.open('forty')
  for (let i = 0; i < 40; i++) await cache.put('/n/' + i, new Response('body ' + i))
  const keys = await cache.keys()
  console.log('keys', keys.length, keys.every((r, i) => new URL(r.url).pathname === '/n/' + i))
  const all = await cache.matchAll()
  const texts = await Promise.all(all.map(r => r.text()))
  console.log('all', all.length, texts.every((t, i) => t === 'body ' + i))
})()""")),
    "/cache/workers": ("text/html", cache_page("Workers", """
(async () => {
  const dedicated = new Worker('/cache/dedicated.js')
  const shared = new SharedWorker('/cache/shared.js')
  const dedicatedDone = new Promise(r => { dedicated.onmessage = e => r(e.data) })
  const sharedDone = new Promise(r => { shared.port.onmessage = e => r(e.data) })
  await navigator.serviceWorker.register('/cache/sw.js')
  await navigator.serviceWorker.ready
  console.log(await dedicatedDone)
  console.log(await sharedDone)
  console.log('names', (await caches.keys()).sort().join(' '))
  const hit = await (await caches.open('sw')).match('/from-sw')
  console.log('service', await hit.text())
})()""")),
    "/cache/dedicated.js": ("text/javascript",
        b"caches.open('dedicated').then(c => c.put('/d', new Response('d'))).then(() => postMessage('dedicated stored'))"),
    "/cache/shared.js": ("text/javascript", b"""const stored = caches.open('shared').then(c => c.put('/s', new Response('s')))
onconnect = e => stored.then(() => e.ports[0].postMessage('shared stored'))"""),
    "/cache/sw.js": ("text/javascript",
        b"addEventListener('install', e => e.waitUntil(caches.open('sw').then(c => c.addAll(['/from-sw']))))"),
    "/from-sw": ("text/plain", b"sw body"),
    "/cache/blob": ("text/html", cache_page("Blob", """
const code = "caches.open('blob').then(c => c.put(origin + '/b', new Response('from blob'))).then(() => postMessage('blob stored'))"
const worker = new Worker(URL.createObjectURL(new Blob([code], {type: 'text/javascript'})))
worker.onmessage = async e => {
  console.log(e.data)
  const hit = await (await caches.open('blob')).match('/b')
  console.log('blob page', await hit.text())
}
addEventListener('message', e => console.log('frame said', e.data))""") + b"""<iframe sandbox="allow-scripts" srcdoc="<script>caches.open('x').then(() => parent.postMessage('opened', '*'), e => parent.postMessage(e.name, '*'))</script>"></iframe>"""),
    "/cache/insecure": ("text/html", cache_page("Insecure", "console.log('caches', typeof caches)")),
    "/cache/add": ("text/html", cache_page("Add", """
(async () => {
  const cache = await caches.open('add')
  try { await cache.add('/nothing-here'); console.log('added') } catch (e) { console.log('add rejected', e.name) }
  console.log('after add', (await cache.keys()).length)
  const stream = new ReadableStream({start(c) {
    c.enqueue(new TextEncoder().encode('streamed ')); c.enqueue(new TextEncoder().encode('body')); c.close()
  }})
  await cache.put('/stream', new Response(stream))
  console.log('stream', await (await cache.match('/stream')).text())
})()""")),
    "/cache/large": ("text/html", cache_page("Large", """
(async () => {
  const cache = await caches.open('large')
  if (location.search === '?read') {
    const hit = await cache.match('/large')
    console.log('read', hit ? (await hit.arrayBuffer()).byteLength : 'absent')
    return
  }
  console.log('started')
  cache.put('/large', new Response(new Uint8Array(4 << 20)))  // not waited for: the page may go first
})()""")),
}
FILES.update(CACHE_FILES)


class CacheTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        cls.url = f"http://127.0.0.1:{cls.server.server_port}"

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()

    def setUp(self):
        self.profile = tempfile.TemporaryDirectory()
        self.addCleanup(self.profile.cleanup)

    def browser(self, *args):
        return Browser("--headless", "--profile", self.profile.name, *args)

    def caches_dir(self):
        return os.path.join(self.profile.name, "caches")

    def test_put_match_keys_has_and_delete_from_a_page(self):
        with self.browser(self.url + "/cache/basic") as b:
            ordered(b, "loaded .*", "console log match 200 hello yes", "console log has true false",
                    "console log keys /item", "console log delete true false", "console log after undefined",
                    "console log done")
            b.quit()

    def test_a_one_megabyte_binary_body_comes_back_the_same(self):
        with self.browser(self.url + "/cache/binary") as b:
            b.expect_all("loaded .*", "console log binary 1048576 true")
            b.quit()

    def test_the_caches_are_there_after_a_restart_with_the_same_profile(self):
        with self.browser(self.url + "/cache/keep?write") as b:
            b.expect_all("loaded .*", "console log written")
            b.quit()
        with self.browser(self.url + "/cache/keep") as b:
            b.expect_all("loaded .*", "console log kept stored before the restart")
            b.quit()

    def test_two_origins_on_two_ports_do_not_see_each_other(self):
        other = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=other.serve_forever, daemon=True).start()
        self.addCleanup(lambda: (other.shutdown(), other.server_close()))
        with self.browser(self.url + "/cache/keep?write") as b:
            b.expect_all("loaded .*", "console log written")
            b.quit()
        with self.browser(f"http://127.0.0.1:{other.server_port}/cache/other") as b:
            b.expect_all("loaded .*", "console log other false 0")
            b.quit()

    def test_incognito_is_shared_by_the_session_and_leaves_no_trace(self):
        with self.browser(self.url + "/plain") as b:
            b.expect("loaded .*")
            b.quit()
        before = tree(self.profile.name)
        with Browser("--headless", "--profile", self.profile.name, "--incognito", self.url + "/cache/inc?write") as b:
            b.expect_all("loaded .*", "console log written")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send(f"go {self.url}/cache/inc")
            b.expect_all("loaded .*", "console log read incognito text")
            b.go(self.url + "/plain")
            b.send(f"go {self.url}/cache/inc")
            b.expect_all("loaded .*", "console log read incognito text")
            b.quit()
        self.assertEqual(tree(self.profile.name), before)

    def test_clearing_the_site_data_empties_the_caches_and_rejects_old_ones(self):
        with self.browser(self.url + "/cache/hold") as b:
            b.expect_all("loaded .*", "console log held")
            b.send("key ctrl+t")
            b.expect("loaded twb:newtab")
            b.send("resize 1024 1100")
            b.go("twb:settings")
            b.click(249, 892)
            b.expect("loaded twb:settings.ask=cookies")
            b.click(165, 154)
            # The page in the first tab may report the refused old cache before the settings page
            # is loaded on a slow build, so both lines are awaited in any order.
            b.expect_all("loaded twb:settings", "console log old .+")
            b.send(f"go {self.url}/cache/after")
            # The old cache is refused, by whatever error name the browser gives; its line may come in any order.
            b.expect_all("loaded .*", "console log after keys 0", "console log reopened 0")
            b.quit()

    def test_probing_makes_no_file_and_reading_an_existing_cache_changes_none(self):
        with self.browser(self.url + "/cache/probe") as b:
            b.expect_all("loaded .*", "console log probe false 0 undefined")
            b.quit()
        self.assertEqual(os.listdir(self.caches_dir()), [])
        with self.browser(self.url + "/cache/keep?write") as b:
            b.expect_all("loaded .*", "console log written")
            b.quit()
        before = tree(self.caches_dir())
        self.assertTrue(before)
        with self.browser(self.url + "/cache/keep") as b:
            b.expect_all("loaded .*", "console log kept stored before the restart")
            b.quit()
        self.assertEqual(tree(self.caches_dir()), before)

    def test_forty_entries_come_back_in_order_from_keys_and_match_all(self):
        with self.browser(self.url + "/cache/forty") as b:
            b.expect_all("loaded .*", "console log keys 40 true", "console log all 40 true")
            b.quit()

    def test_dedicated_shared_and_service_workers_share_the_caches_of_their_page(self):
        with self.browser(self.url + "/cache/workers") as b:
            ordered(b, "loaded .*", "console log dedicated stored", "console log shared stored",
                    "console log names dedicated shared sw", "console log service sw body")
            b.quit()

    def test_a_blob_worker_has_caches_and_a_sandboxed_frame_is_refused(self):
        with self.browser(self.url + "/cache/blob") as b:
            b.expect_all("loaded .*", "console log blob stored", "console log blob page from blob",
                         "console log frame said SecurityError")
            b.quit()

    def test_caches_are_undefined_on_an_insecure_address(self):
        address = socket.gethostbyname(socket.gethostname())
        if address.startswith("127."):
            self.skipTest("no address of this machine that is not loopback")
        server = ThreadingHTTPServer((address, 0), Handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(lambda: (server.shutdown(), server.server_close()))
        with self.browser(f"http://{address}:{server.server_port}/cache/insecure") as b:
            b.expect_all("loaded .*", "console log caches undefined")

    def test_add_of_a_404_stores_nothing_and_a_stream_put_works(self):
        with self.browser(self.url + "/cache/add") as b:
            ordered(b, "loaded .*", "console log add rejected TypeError", "console log after add 0",
                    "console log stream streamed body")
            b.quit()

    def test_reloading_during_a_large_put_leaves_the_entry_whole_or_absent(self):
        with self.browser(self.url + "/cache/large") as b:
            b.expect_all("loaded .*", "console log started")
            b.send("reload")
            b.expect("console log started")
            b.go(self.url + "/cache/large?read")
            b.expect("console log read (absent|4194304)")
            self.assertTrue(b.state())
            b.quit()


FETCH_WORKER = b"""
const html = text => new Response(text, {headers: {'Content-Type': 'text/html'}})
addEventListener('install', e => e.waitUntil((async () => {
  const cache = await caches.open('site')
  await cache.put('/fetch/offline', html("<title>Offline</title><link rel=stylesheet href=/fetch/kept.css><script src=/fetch/kept.js></script>"))
  await cache.put('/fetch/kept.css', new Response('body { color: rgb(1, 2, 3) }', {headers: {'Content-Type': 'text/css'}}))
  await cache.put('/fetch/kept.js', new Response("addEventListener('load', () => console.log('kept', getComputedStyle(document.body).color))",
                                                 {headers: {'Content-Type': 'text/javascript'}}))
  await skipWaiting()
})()))
addEventListener('activate', e => e.waitUntil(clients.claim()))
addEventListener('fetch', e => {
  const url = new URL(e.request.url), path = url.pathname
  const say = text => new Response(text)
  if (path == '/fetch/made') e.respondWith(html(`<title>Made</title><script>console.log('made', location.pathname, ${JSON.stringify(e.request.mode)}, ` +
    `${JSON.stringify(e.request.destination)}, ${e.resultingClientId != ''}, ${e.clientId == ''}); parent != self && parent.postMessage('framed', '*')</script>`))
  else if (path == '/fetch/id') e.respondWith(clients.get(e.clientId).then(c => say(c ? new URL(c.url).pathname : 'nobody')))
  else if (path == '/fetch/post') e.respondWith(e.request.text().then(t => say(e.request.method + ' ' + t)))
  else if (path == '/fetch/form') e.respondWith(e.request.text().then(t => html(`<title>Form</title><script>console.log('form ${t}')</script>`)))
  else if (path == '/fetch/moved') e.respondWith(Response.redirect('/second'))
  else if (path == '/fetch/broken') e.respondWith(Promise.reject(new Error('no')))
  else if (path == '/fetch/hang') e.respondWith(new Promise(() => {}))
  else if (path == '/fetch/other.png') e.respondWith(fetch(url.searchParams.get('at'), {mode: 'no-cors'}))
  else if (path == '/fetch/wrong.js') e.respondWith(new Response('alert(1)', {headers: {'Content-Type': 'image/png'}}))
  else if (path == '/fetch/big') {
    let left = 128
    e.respondWith(new Response(new ReadableStream({pull(c) {
      if (left-- == 0) return c.close()
      c.enqueue(new Uint8Array(65536).fill(left))
    }})))
  } else if (path == '/fetch/crash') e.respondWith(new Promise(() => {}))
  else e.respondWith(caches.match(e.request).then(hit => hit || fetch(e.request)))
})
"""

FETCH_FILES = {
    "/fetch/sw.js": ("text/javascript", FETCH_WORKER),
    # Registers the worker, and says so once it is in charge.
    "/fetch/start": ("text/html", cache_page("Start", """
(async () => {
  const inCharge = new Promise(done => navigator.serviceWorker.oncontrollerchange = done)
  await navigator.serviceWorker.register('/fetch/sw.js')
  if (!navigator.serviceWorker.controller) await inCharge
  console.log('in charge')
})()""")),
    "/fetch/network": ("text/plain", b"from the server"),
    "/fetch/parts": ("text/html", cache_page("Parts", """
(async () => {
  const text = async (...a) => (await fetch(...a)).text()
  console.log('id', await text('/fetch/id'))
  console.log('server', await text('/fetch/network'))
  console.log('post', await text('/fetch/post', {method: 'POST', body: 'some text'}))
  console.log('broken', await fetch('/fetch/broken').catch(e => e.name))
  const big = new Uint8Array(await (await fetch('/fetch/big')).arrayBuffer())
  console.log('big', big.length, big[0], big[65536 * 127])
  const type = (await fetch('/fetch/post', {method: 'POST', body: ''})).type
  console.log('type', type)
  const load = (tag, src) => new Promise(done => {
    const e = document.createElement(tag)
    e.onload = () => done('load ' + (e.naturalWidth ?? ''))
    e.onerror = () => done('error')
    e.src = src
    document.documentElement.append(e)
  })
  console.log('wrong script', await load('script', '/fetch/wrong.js'))
  console.log('opaque image', await load('img', '/fetch/other.png?at=' + encodeURIComponent(new URLSearchParams(location.search).get('other') + '/picture.png')))
  onmessage = e => console.log('message', e.data)
  document.body.append(Object.assign(document.createElement('iframe'), {src: '/fetch/made'}))
})()""")),
    "/fetch/formed": ("text/html", b"<title>Formed</title><form method=post action=/fetch/form><input name=a value=b></form>"
                      b"<script>onload = () => document.forms[0].submit()</script>"),
    "/fetch/waits": ("text/html", cache_page("Waits", """
fetch('/fetch/crash').then(() => console.log('answered'), e => console.log('crash', e.name))
console.log('asked')""")),
}
FILES.update(FETCH_FILES)


class FetchEventTest(unittest.TestCase):
    def setUp(self):
        self.server = self.start_server()
        self.url = f"http://127.0.0.1:{self.server.server_port}"
        self.profile = tempfile.TemporaryDirectory()
        self.addCleanup(self.profile.cleanup)

    def start_server(self):
        server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        return server

    def browser(self):
        """With a worker that is in charge of everything below /fetch/."""
        b = Browser("--headless", "--profile", self.profile.name, self.url + "/fetch/start")
        self.addCleanup(b.process.wait)
        self.addCleanup(b.process.kill)
        b.expect_all("loaded .*", "console log in charge")
        return b

    def test_a_page_that_a_service_worker_has_made(self):
        b = self.browser()
        b.send(f"go {self.url}/fetch/made")
        b.expect_all("loaded .*", "console log made /fetch/made navigate document true true")
        self.assertEqual(b.tab()["title"], "Made")
        b.quit()

    def test_what_a_page_loads_goes_through_its_service_worker(self):
        other = self.start_server()
        b = self.browser()
        b.send(f"go {self.url}/fetch/parts?other=http://127.0.0.1:{other.server_port}")
        ordered(b, "loaded .*", "console log id /fetch/parts", "console log server from the server", "console log post POST some text",
                "console log broken TypeError", "console log big 8388608 127 0", "console log type default",
                "console log wrong script error", "console log opaque image load 200",
                "console log made /fetch/made navigate iframe true true", "console log message framed")
        b.quit()

    def test_a_site_works_without_its_server(self):
        self.browser().quit()
        self.server.shutdown()
        self.server.server_close()
        # A new browser, whose worker comes from the profile.
        with Browser("--headless", "--profile", self.profile.name, self.url + "/fetch/offline") as b:
            b.expect_all("loaded .*", r"console log kept rgb\(1, 2, 3\)")
            self.assertEqual(b.tab()["title"], "Offline")
            b.quit()

    def test_a_redirect_and_a_form_through_a_service_worker(self):
        b = self.browser()
        b.go(self.url + "/fetch/moved")
        self.assertEqual(b.tab()["url"], self.url + "/second")
        b.send(f"go {self.url}/fetch/formed")
        b.expect("console log form a=b")
        b.quit()

    def test_a_page_whose_service_worker_fails_or_never_answers(self):
        b = self.browser()
        b.send(f"go {self.url}/fetch/broken")
        b.expect("failed .*/fetch/broken.*")
        b.send(f"go {self.url}/fetch/hang")
        time.sleep(0.5)
        # Going elsewhere does not wait for it.
        b.go(self.url + "/second")
        self.assertEqual(b.tab()["url"], self.url + "/second")
        b.quit()

    def test_a_service_worker_that_dies_during_a_fetch(self):
        b = self.browser()
        b.send(f"go {self.url}/fetch/waits")
        b.expect_all("loaded .*", "console log asked")
        time.sleep(0.5)
        page = b.renderer()
        for p in renderers(b.process.pid):
            if p != page:
                os.kill(p, signal.SIGKILL)
        b.expect("console log crash TypeError")
        # It is started again for the next one.
        b.send(f"go {self.url}/fetch/made")
        b.expect_all("loaded .*", "console log made .*")
        b.quit()


if __name__ == "__main__":
    TWB = sys.argv[1]
    # The test may be in any of the classes below.
    classes = [BrowserTest, WorkerTest, ServiceWorkerTest, CacheTest, FetchEventTest]
    names = [next(f"{c.__name__}.test_{n}" for c in classes if hasattr(c, f"test_{n}")) for n in sys.argv[2:]] or None
    program = unittest.main(argv=sys.argv[:1], defaultTest=names, exit=False)
    result = program.result
    sys.exit(1 if not result.wasSuccessful() else 77 if result.skipped else 0)

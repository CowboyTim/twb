"""Test server: HTTP/1.1, HTTP/2 and HTTP/3, including misbehaving responses.

Usage: server.py COMMAND [ARGS...]

Starts the servers on free loopback ports, runs COMMAND with their addresses
in the environment, and exits with its status:

  TWB_TEST_HTTP       http://  HTTP/1.1 only
  TWB_TEST_HTTPS      https:// HTTP/1.1 and 2 over TCP, HTTP/3 over UDP
  TWB_TEST_TCP_ONLY   https:// same, but nothing listens on UDP
  TWB_TEST_UNTRUSTED  https:// certificate from an unknown authority
  TWB_TEST_CA         file with the trusted test authority
"""

import asyncio
import base64
import collections
import datetime
import gzip
import hashlib
import ipaddress
import json
import os
import ssl
import sys
import tempfile
import urllib.parse

import h2.config
import h2.connection
import h2.events
import h2.exceptions
from aioquic.asyncio import QuicConnectionProtocol, serve
from aioquic.h3.connection import H3_ALPN, H3Connection
from aioquic.h3.events import DataReceived, HeadersReceived
from aioquic.h3.exceptions import InvalidStreamStateError
from aioquic.quic.configuration import QuicConfiguration
from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import NameOID


class Request:
    def __init__(self, version, method, path, headers, body, port):
        url = urllib.parse.urlsplit(path)
        self.version, self.method, self.headers, self.target = version, method, headers, path
        self.path, self.body, self.port = url.path, body, port
        self.query = dict(urllib.parse.parse_qsl(url.query, keep_blank_values=True))


# Requests for /counted by their key.
COUNTS = collections.Counter()
# Running /endless responses by their key, for /active to report.
ACTIVE = collections.Counter()


async def handle(req, out):
    """`out` has info(), head(), send(), end() and abort(), for any version."""
    # Any route can be told its type; most have none of their own.
    typed = [("content-type", req.query["type"])] if req.query.get("type") else []
    if req.path == "/hello":
        await out.head(200, [("content-type", "text/plain"), ("x-dup", "1"), ("x-dup", "2")])
        await out.send(b"hello\n")
    elif req.path.endswith("/echo"):
        await out.head(200, typed or [("content-type", "application/json")])
        await out.send(json.dumps({
            "method": req.method, "version": req.version, "target": req.target,
            "headers": req.headers, "body": req.body.decode("latin-1"),
        }).encode())
    elif req.path == "/cors":  # like /echo, for other origins as the query says; counts preflights
        q, isAsked = req.query, req.method == "OPTIONS"
        origin = q.get("origin", dict(req.headers).get("origin", ""))
        headers = [("access-control-allow-origin", origin)] if origin and (isAsked or "only-preflight" not in q) else []
        if "credentials" in q:
            headers.append(("access-control-allow-credentials", "true"))
        for name in ("allow-methods", "allow-headers", "max-age") if isAsked else ("expose-headers",):
            if name in q:
                headers.append(("access-control-" + name, q[name]))
        if isAsked:
            COUNTS[q.get("key", "")] += 1
            await out.head(int(q.get("preflight", 204)), headers)
        elif "url" in q:
            await out.head(302, headers + [("location", q["url"])])
        else:
            await out.head(200, headers + [("content-type", q.get("type", "application/json")), ("x-secret", "1")])
            await out.send(json.dumps({"method": req.method, "headers": req.headers, "preflights": COUNTS[q.get("key", "")]}).encode())
    elif req.path == "/bytes":
        left = int(req.query["n"])
        await out.head(200, [("content-length", str(left))] + typed)
        while left:
            n = min(left, 16384)
            await out.send(b"x" * n)
            left -= n
    elif req.path == "/slow":
        await out.head(200, [])
        for _ in range(5):
            await out.send(b"tick\n")
            await asyncio.sleep(0.05)
    elif req.path == "/silent":
        await asyncio.sleep(3600)
    elif req.path == "/stall":
        await out.head(200, [])
        await out.send(b"start\n")
        await asyncio.sleep(3600)
    elif req.path == "/truncate":
        await out.head(200, [("content-length", "100")])
        await out.send(b"only this")
        return await out.abort()
    elif req.path == "/redirect":
        await out.head(302, [("location", "/hello")])
    elif req.path == "/redirect-to":
        await out.head(int(req.query.get("status", 302)), [("location", req.query["url"])])
    elif req.path == "/redirects":  # n more, then /hello
        n = int(req.query["n"])
        await out.head(302, [("location", f"redirects?n={n - 1}" if n > 1 else "hello")])
    elif req.path == "/loop":
        await out.head(302, [("location", "/loop")])
    elif req.path == "/content":  # any type and status, with a body in hex
        nosniff = [("x-content-type-options", "nosniff")] if "nosniff" in req.query else []
        more = [tuple(h.split(": ", 1)) for h in req.query.get("headers", "").split("|") if h]
        await out.head(int(req.query.get("status", 200)), typed + nosniff + more)
        if "hex" in req.query:
            await out.send(bytes.fromhex(req.query["hex"]))
        if "stall" in req.query:
            await asyncio.sleep(3600)
    elif req.path == "/counted":  # how often it was asked for, and with an ETag, how it was confirmed
        COUNTS[req.query["key"]] += 1
        control = [("cache-control", req.query["control"])] if "control" in req.query else []
        tag = [("etag", '"1"')] if "etag" in req.query else []
        if tag and dict(req.headers).get("if-none-match") == '"1"':
            await out.head(304, control + tag + [("set-cookie", "confirmed=1")])
        else:
            await out.head(200, typed + control + tag)
            await out.send(str(COUNTS[req.query["key"]]).encode())
    elif req.path == "/count":
        await out.head(200, [("content-type", "text/plain")])
        await out.send(str(COUNTS[req.query["key"]]).encode())
    elif req.path == "/endless":
        await out.head(200, typed)
        ACTIVE[req.query["key"]] += 1
        try:
            while True:
                await out.send(b"x" * 100)
                await asyncio.sleep(0.01)
        finally:
            ACTIVE[req.query["key"]] -= 1
    elif req.path == "/active":
        await out.head(200, [("content-type", "text/plain")])
        await out.send(str(ACTIVE[req.query["key"]]).encode())
    elif req.path == "/gzip":
        await out.head(200, [("content-encoding", "gzip")])
        await out.send(gzip.compress(b"unpacked\n"))
    elif req.path == "/badgzip":
        await out.head(200, [("content-encoding", "gzip")])
        await out.send(b"this is not gzip data")
    elif req.path == "/hints":
        await out.info(103, [("link", "</style.css>")])
        await out.head(200, [("x-final", "yes")])
        await out.send(b"final\n")
    elif req.path == "/altsvc":
        await out.head(200, [("alt-svc", f'h3=":{req.port}"; ma=600'), ("connection", "close")]
                       if req.version == "1.1" else [("alt-svc", f'h3=":{req.port}"; ma=600')])
        await out.send(b"advertised\n")
        if "last" in req.query and req.version == "2":
            out.last = True
    else:
        await out.head(404, [])
    await out.end()


class Http1Out:
    def __init__(self, writer, head_only):
        self.w, self.head_only, self.chunked, self.close = writer, head_only, False, False

    async def _block(self, status, headers):
        lines = [f"HTTP/1.1 {status} Reason"] + [f"{k}: {v}" for k, v in headers]
        self.w.write(("\r\n".join(lines) + "\r\n\r\n").encode())
        await self.w.drain()

    info = _block

    async def head(self, status, headers):
        names = {k for k, _ in headers}
        self.close = ("connection", "close") in headers
        if "content-length" not in names:
            self.chunked = True
            headers = headers + [("transfer-encoding", "chunked")]
        await self._block(status, headers)

    async def send(self, data):
        if self.w.is_closing():
            raise ConnectionResetError
        if self.head_only:
            return
        self.w.write(b"%x\r\n%s\r\n" % (len(data), data) if self.chunked else data)
        await self.w.drain()

    async def end(self):
        if self.chunked and not self.head_only:
            self.w.write(b"0\r\n\r\n")
            await self.w.drain()

    async def abort(self):
        self.close = True


# Raw bytes sent instead of an HTTP/1.1 response, followed by a close.
RAW = {
    "/raw/garbage": b"\x00\x01\x02 not http at all\r\n\r\n",
    "/raw/empty": b"",
    "/raw/cut-head": b"HTTP/1.1 200 OK\r\nContent-Le",
    "/raw/bad-chunk": b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nZZZ\r\nhello\r\n",
}


async def serve_websocket(reader, writer, path, headers):
    """What comes after the handshake is up to the path, and frames are written as they are meant to be, also wrong ones."""
    url = urllib.parse.urlsplit(path)
    query, headers = dict(urllib.parse.parse_qsl(url.query)), dict(headers)
    accept = base64.b64encode(hashlib.sha1((headers["sec-websocket-key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
    lines = ["HTTP/1.1 101 Switching Protocols", "Upgrade: websocket", "Connection: Upgrade",
             "Sec-WebSocket-Accept: " + query.get("accept", accept)]
    if "protocol" in query:
        lines.append("Sec-WebSocket-Protocol: " + query["protocol"])
    lines += [h for h in query.get("headers", "").split("|") if h]

    def frame(opcode, data, last=True):
        size = bytes([len(data)]) if len(data) < 126 else b"\x7e" + len(data).to_bytes(2, "big") if len(data) < 65536 else b"\x7f" + len(data).to_bytes(8, "big")
        return bytes([(128 if last else 0) | opcode]) + size + data

    first = bytes.fromhex(query.get("send", ""))  # comes along with the head
    if "told" in query:
        first += frame(1, json.dumps(headers).encode())
    writer.write(("\r\n".join(lines) + "\r\n\r\n").encode() + first)
    while True:
        await writer.drain()
        opcode, size = await reader.readexactly(2)
        assert size & 128, "clients mask"
        size &= 127
        if size > 125:
            size = int.from_bytes(await reader.readexactly(2 if size == 126 else 8), "big")
        mask = await reader.readexactly(4)
        data = await reader.readexactly(size)
        data = (int.from_bytes(data, "big") ^ int.from_bytes((mask * (size // 4 + 1))[:size], "big")).to_bytes(size, "big")
        opcode &= 15
        if opcode in (1, 2):
            if data == b"ping":
                writer.write(frame(9, b"are you there"))
            elif data == b"ping, then wait":
                # The page's next message reaches the browser before the ping is answered; then nothing is read for a while, so
                # what the page sends meanwhile waits to be sent.
                await asyncio.sleep(0.2)
                writer.write(frame(9, b"are you there"))
                await writer.drain()
                await asyncio.sleep(0.5)
            elif data == b"parts":
                writer.write(frame(1, b"one ", False) + frame(9, b"") + frame(0, b"two ", False) + frame(0, b"three"))
            elif data == b"close":
                writer.write(frame(8, (4001).to_bytes(2, "big") + b"enough"))
            elif data == b"hang up":
                return
            else:
                writer.write(frame(opcode, data))
        elif opcode == 10:
            writer.write(frame(1, b"pong: " + data))
        elif opcode == 8:
            if "ignores" not in query:
                writer.write(frame(8, data))
                await writer.drain()
                return


async def serve_http1(reader, writer, port):
    while True:
        head = (await reader.readuntil(b"\r\n\r\n")).decode("latin-1")
        first, *lines = head.rstrip("\r\n").split("\r\n")
        method, path, _ = first.split(" ")
        headers = [[k.lower(), v.strip()] for k, v in (l.split(":", 1) for l in lines)]
        body = await reader.readexactly(int(dict(headers).get("content-length", 0)))
        if path in RAW:
            writer.write(RAW[path])
            await writer.drain()
            return
        if dict(headers).get("upgrade") == "websocket" and path.startswith("/ws"):
            return await serve_websocket(reader, writer, path, headers)
        out = Http1Out(writer, method == "HEAD")
        await handle(Request("1.1", method, path, headers, body, port), out)
        if out.close:
            return


class Http2Out:
    def __init__(self, server, stream, head_only):
        self.s, self.id, self.head_only, self.last = server, stream, head_only, False

    async def info(self, status, headers):
        self.s.h2.send_headers(self.id, [(":status", str(status))] + headers)
        await self.s.flush()

    head = info

    async def send(self, data):
        if self.head_only:
            return
        while data:
            n = min(len(data), self.s.h2.local_flow_control_window(self.id),
                    self.s.h2.max_outbound_frame_size)
            if n <= 0:
                self.s.window.clear()
                await self.s.window.wait()
                continue
            self.s.h2.send_data(self.id, data[:n])
            await self.s.flush()
            data = data[n:]

    async def end(self):
        self.s.h2.end_stream(self.id)
        if self.last:  # of this connection
            self.s.h2.close_connection(last_stream_id=self.id)
            self.s.closing = True
        await self.s.flush()

    async def abort(self):
        self.s.h2.reset_stream(self.id, error_code=2)
        await self.s.flush()


class Http2Server:
    def __init__(self, reader, writer, port):
        self.r, self.w, self.port = reader, writer, port
        self.h2 = h2.connection.H2Connection(
            h2.config.H2Configuration(client_side=False, header_encoding="utf-8"))
        self.window = asyncio.Event()
        self.streams, self.tasks, self.closing = {}, {}, False

    async def flush(self):
        self.w.write(self.h2.data_to_send())
        await self.w.drain()

    async def respond(self, stream, headers, body):
        h = dict(headers)
        plain = [[k, v] for k, v in headers if not k.startswith(":")]
        try:
            await handle(Request("2", h[":method"], h[":path"], plain, body, self.port),
                         Http2Out(self, stream, h[":method"] == "HEAD"))
        except (h2.exceptions.ProtocolError, OSError):
            pass  # the client went away

    async def run(self):
        self.h2.initiate_connection()
        await self.flush()
        try:
            while data := await self.r.read(65536):
                if self.closing:
                    return
                for e in self.h2.receive_data(data):
                    if isinstance(e, h2.events.RequestReceived):
                        self.streams[e.stream_id] = (e.headers, bytearray())
                    elif isinstance(e, h2.events.DataReceived):
                        self.streams[e.stream_id][1].extend(e.data)
                        self.h2.acknowledge_received_data(e.flow_controlled_length, e.stream_id)
                    elif isinstance(e, h2.events.StreamEnded):
                        headers, body = self.streams.pop(e.stream_id)
                        self.tasks[e.stream_id] = asyncio.create_task(
                            self.respond(e.stream_id, headers, bytes(body)))
                    elif isinstance(e, h2.events.StreamReset):
                        if task := self.tasks.pop(e.stream_id, None):
                            task.cancel()
                    elif isinstance(e, (h2.events.WindowUpdated,
                                        h2.events.RemoteSettingsChanged)):
                        self.window.set()
                await self.flush()
        finally:
            for task in self.tasks.values():
                task.cancel()


class Http3Out:
    def __init__(self, server, stream, head_only):
        self.s, self.id, self.head_only = server, stream, head_only

    async def info(self, status, headers):
        self.s.h3.send_headers(self.id, [(b":status", str(status).encode())] +
                               [(k.encode(), v.encode()) for k, v in headers])
        self.s.transmit()

    head = info

    async def send(self, data):
        if self.head_only:
            return
        self.s.h3.send_data(self.id, data, end_stream=False)
        self.s.transmit()
        await asyncio.sleep(0)

    async def end(self):
        self.s.h3.send_data(self.id, b"", end_stream=True)
        self.s.transmit()

    async def abort(self):
        self.s._quic.reset_stream(self.id, 0x102)
        self.s.transmit()


class Http3Server(QuicConnectionProtocol):
    def __init__(self, *args, port, **kwargs):
        super().__init__(*args, **kwargs)
        self.h3, self.port, self.streams, self.tasks = None, port, {}, set()

    async def respond(self, req, stream):
        try:
            await handle(req, Http3Out(self, stream, req.method == "HEAD"))
        except InvalidStreamStateError:
            pass  # the client went away

    def quic_event_received(self, event):
        if self.h3 is None:
            self.h3 = H3Connection(self._quic)
        for e in self.h3.handle_event(event):
            if isinstance(e, HeadersReceived):
                self.streams[e.stream_id] = (e.headers, bytearray())
            elif isinstance(e, DataReceived):
                self.streams[e.stream_id][1].extend(e.data)
            if getattr(e, "stream_ended", False):
                headers, body = self.streams.pop(e.stream_id)
                headers = [[k.decode(), v.decode()] for k, v in headers]
                h = dict(headers)
                req = Request("3", h[":method"], h[":path"],
                              [x for x in headers if x[0][0] != ":"], bytes(body), self.port)
                task = asyncio.create_task(self.respond(req, e.stream_id))
                self.tasks.add(task)
                task.add_done_callback(self.tasks.discard)


def make_certificates(directory, name):
    """Writes NAME-ca.pem, NAME.pem and NAME.key; returns their paths."""
    now = datetime.datetime.now(datetime.timezone.utc)

    def cert(subject, issuer, key, signer, ca):
        def dn(s):
            return x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, s)])
        b = (x509.CertificateBuilder().subject_name(dn(subject)).issuer_name(dn(issuer))
             .public_key(key.public_key()).serial_number(x509.random_serial_number())
             .not_valid_before(now - datetime.timedelta(days=1))
             .not_valid_after(now + datetime.timedelta(days=2))
             .add_extension(x509.BasicConstraints(ca=ca, path_length=None), critical=True))
        if not ca:
            b = b.add_extension(x509.SubjectAlternativeName(
                [x509.DNSName("localhost"),
                 x509.IPAddress(ipaddress.ip_address("127.0.0.1"))]), critical=False)
        return b.sign(signer, hashes.SHA256()).public_bytes(serialization.Encoding.PEM)

    ca_key, key = (ec.generate_private_key(ec.SECP256R1()) for _ in range(2))
    ca_name = f"TWB test CA {name}"
    paths = [os.path.join(directory, name + s) for s in ("-ca.pem", ".pem", ".key")]
    contents = (
        cert(ca_name, ca_name, ca_key, ca_key, True),
        cert("127.0.0.1", ca_name, key, ca_key, False),
        key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                          serialization.NoEncryption()))
    for path, data in zip(paths, contents):
        with open(path, "wb") as f:
            f.write(data)
    return paths


async def start_tcp(tls):
    async def connected(reader, writer):
        port = writer.get_extra_info("sockname")[1]
        obj = writer.get_extra_info("ssl_object")
        try:
            if obj and obj.selected_alpn_protocol() == "h2":
                await Http2Server(reader, writer, port).run()
            else:
                await serve_http1(reader, writer, port)
        except (asyncio.IncompleteReadError, OSError, asyncio.CancelledError):
            pass  # the client went away
        finally:
            writer.close()

    server = await asyncio.start_server(connected, "127.0.0.1", 0, ssl=tls)
    return server, server.sockets[0].getsockname()[1]


def tls_context(cert, key):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, key)
    ctx.set_alpn_protocols(["h2", "http/1.1"])
    return ctx


async def main(command):
    with tempfile.TemporaryDirectory(prefix="twb-test-") as tmp:
        ca, cert, key = make_certificates(tmp, "trusted")
        _, bad_cert, bad_key = make_certificates(tmp, "untrusted")
        keep = [plain := await start_tcp(None),
                tcp_only := await start_tcp(tls_context(cert, key)),
                untrusted := await start_tcp(tls_context(bad_cert, bad_key))]

        quic = QuicConfiguration(is_client=False, alpn_protocols=H3_ALPN)
        quic.load_cert_chain(cert, key)
        for attempt in range(20):  # the TCP port may be taken on UDP
            both = await start_tcp(tls_context(cert, key))
            try:
                port = both[1]
                keep += [both, await serve(
                    "127.0.0.1", port, configuration=quic,
                    create_protocol=lambda *a, **k: Http3Server(*a, port=port, **k))]
                break
            except OSError:
                both[0].close()
        else:
            raise RuntimeError("no port is free on both TCP and UDP")

        env = {k: v for k, v in os.environ.items() if not k.lower().endswith("_proxy")}
        env |= {
            "TWB_TEST_HTTP": f"http://127.0.0.1:{plain[1]}",
            "TWB_TEST_HTTPS": f"https://127.0.0.1:{both[1]}",
            "TWB_TEST_TCP_ONLY": f"https://127.0.0.1:{tcp_only[1]}",
            "TWB_TEST_UNTRUSTED": f"https://127.0.0.1:{untrusted[1]}",
            "TWB_TEST_CA": ca,
        }
        process = await asyncio.create_subprocess_exec(*command, env=env)
        return await process.wait()


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    status = asyncio.run(main(sys.argv[1:]))
    sys.exit(status if status >= 0 else 128 - status)

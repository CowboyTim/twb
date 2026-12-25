"""Packs variable.ttf as WOFF and WOFF2. Needs node for Brotli; run it only when that font changes."""

import pathlib
import struct
import subprocess
import zlib

HERE = pathlib.Path(__file__).parent
KNOWN = ("cmap head hhea hmtx maxp name OS/2 post cvt  fpgm glyf loca prep CFF  VORG EBDT EBLC gasp hdmx kern LTSH PCLT "
         "VDMX vhea vmtx BASE GDEF GPOS GSUB EBSC JSTF MATH CBDT CBLC COLR CPAL SVG  sbix acnt avar bdat bloc bsln cvar "
         "fdsc feat fmtx fvar gvar")


def base128(n):
    out = [n & 0x7F]
    while n := n >> 7:
        out.insert(0, n & 0x7F | 0x80)
    return bytes(out)


def pad(b):
    return b + bytes(-len(b) % 4)


font = (HERE / "variable.ttf").read_bytes()
flavor, count = struct.unpack(">IH", font[:6])
tables = []
for i in range(count):
    tag, checksum, offset, size = struct.unpack(">4sIII", font[12 + 16 * i:][:16])
    tables.append((tag, checksum, font[offset:offset + size]))
unpacked = 12 + 16 * count + sum(len(pad(t[2])) for t in tables)

directory, body, at = b"", b"", 44 + 20 * count
for tag, checksum, data in tables:
    packed = min(zlib.compress(data, 9), data, key=len)
    directory += struct.pack(">4sIIII", tag, at + len(body), len(packed), len(data), checksum)
    body += pad(packed)
header = struct.pack(">4sIIHHIHHIIIII", b"wOFF", flavor, at + len(body), count, 0, unpacked, 1, 0, 0, 0, 0, 0, 0)
(HERE / "variable.woff").write_bytes(header + directory + body)

known = [KNOWN[i:i + 4].encode() for i in range(0, len(KNOWN), 5)]
directory = b""
for tag, _, data in tables:
    keep = 3 << 6 if tag in (b"glyf", b"loca") else 0  # no transformation
    directory += bytes([known.index(tag) | keep]) if tag in known else bytes([63]) + tag
    directory += base128(len(data))
script = "process.stdout.write(require('zlib').brotliCompressSync(require('fs').readFileSync(0)))"
packed = subprocess.run(["node", "-e", script], input=b"".join(t[2] for t in tables), capture_output=True, check=True).stdout
total = 48 + len(directory) + len(packed)
header = struct.pack(">4sIIHHIIHHIIIII", b"wOF2", flavor, total + -total % 4, count, 0, unpacked, len(packed), 1, 0, 0, 0, 0, 0, 0)
(HERE / "variable.woff2").write_bytes(pad(header + directory + packed))

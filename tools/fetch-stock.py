#!/usr/bin/env python3
"""Fetch the stock partitions the port needs straight out of Xiaomi's full OTA.

Reads only the needed parts over HTTP ranges (about 2 GB instead of 10), checks
every partition against the SHA-256 in the OTA's manifest and writes them the
way tools/extract-stock.sh takes them:

    python3 -I tools/fetch-stock.py URL|file.zip work/rom
    ./build.sh all work/rom
"""
import bz2
import hashlib
import lzma
import os
import struct
import sys
import time
import urllib.request
from concurrent.futures import ThreadPoolExecutor

WANT = {"boot": "boot", "init_boot": "init_boot", "vendor_boot": "vendor_boot", "dtbo": "dtbo",
        "vbmeta": "vbmeta", "vbmeta_system": "vbmeta_system", "recovery": "recovery",
        "vendor_dlkm": "vendor_dlkm_a", "vendor": "vendor_a", "odm": "odm_a"}
NEED = {"boot", "init_boot", "vendor_boot", "dtbo", "vbmeta", "vendor_dlkm", "vendor", "odm"}


class Source:
    def __init__(self, where):
        self.where = where
        self.http = where.startswith(("http://", "https://"))

    def read(self, off, n):
        if n <= 0:
            return b""
        if not self.http:
            with open(self.where, "rb") as f:
                f.seek(off)
                return f.read(n)
        for k in range(6):
            try:
                q = urllib.request.Request(self.where, headers={"Range": f"bytes={off}-{off + n - 1}"})
                with urllib.request.urlopen(q, timeout=60) as r:
                    if r.status != 206:
                        raise OSError(f"server ignores ranges (status {r.status})")
                    d = r.read()
                if len(d) == n:
                    return d
            except OSError as e:
                err = e
            time.sleep(2 ** k)
        raise SystemExit(f"could not read {n} bytes at {off}: {err}")

    def size(self):
        if not self.http:
            return os.path.getsize(self.where)
        q = urllib.request.Request(self.where, headers={"Range": "bytes=0-0"})
        with urllib.request.urlopen(q, timeout=60) as r:
            return int(r.headers["Content-Range"].rsplit("/", 1)[1])


def payload_offset(src):
    """Where payload.bin (stored, not compressed) begins in the zip."""
    size = src.size()
    base = max(0, size - 65558)
    tail = src.read(base, size - base)
    i = tail.rfind(b"PK\5\6")
    if i < 0:
        raise SystemExit("not a zip file")
    n, cs, co = struct.unpack("<HII", tail[i + 10:i + 20])
    j = tail.rfind(b"PK\6\6")
    if j >= 0:                                   # zip64
        n, cs, co = struct.unpack("<QQQ", tail[j + 32:j + 56])
    cd, p = src.read(co, cs), 0
    while p < len(cd):
        method, = struct.unpack("<H", cd[p + 10:p + 12])
        csize, usize, nl, xl, cl = struct.unpack("<IIHHH", cd[p + 20:p + 34])
        off, = struct.unpack("<I", cd[p + 42:p + 46])
        name = cd[p + 46:p + 46 + nl]
        x, end = p + 46 + nl, p + 46 + nl + xl
        while x < end:
            t, l = struct.unpack("<HH", cd[x:x + 4])
            if t == 1:
                v = list(struct.unpack(f"<{l // 8}Q", cd[x + 4:x + 4 + l // 8 * 8]))
                if usize == 0xFFFFFFFF:
                    usize = v.pop(0)
                if csize == 0xFFFFFFFF:
                    csize = v.pop(0)
                if off == 0xFFFFFFFF:
                    off = v.pop(0)
            x += 4 + l
        if name == b"payload.bin":
            if method:
                raise SystemExit("payload.bin is compressed")
            a, b = struct.unpack("<HH", src.read(off + 26, 4))
            return off + 30 + a + b
        p = end + cl
    raise SystemExit("no payload.bin: this is not a full A/B OTA")


def proto(b):
    """The fields of a protobuf message: {number: [value, ...]}."""
    out, p = {}, 0

    def varint():
        nonlocal p
        v = s = 0
        while True:
            c = b[p]
            p += 1
            v |= (c & 127) << s
            s += 7
            if c < 128:
                return v
    while p < len(b):
        k = varint()
        if k & 7 == 0:
            v = varint()
        elif k & 7 == 2:
            n = varint()
            v = b[p:p + n]
            p += n
        elif k & 7 == 1:
            v = b[p:p + 8]
            p += 8
        elif k & 7 == 5:
            v = b[p:p + 4]
            p += 4
        else:
            raise SystemExit("broken manifest")
        out.setdefault(k >> 3, []).append(v)
    return out


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    src, dest = Source(sys.argv[1]), sys.argv[2]
    os.makedirs(dest, exist_ok=True)
    at = payload_offset(src)
    magic, ver, ml, sl = struct.unpack(">4sQQI", src.read(at, 24))
    if magic != b"CrAU" or ver != 2:
        raise SystemExit("unknown payload")
    man = proto(src.read(at + 24, ml))
    data, bs = at + 24 + ml + sl, man.get(3, [4096])[0]
    done = set()
    for part in man[13]:
        m = proto(part)
        name = m[1][0].decode()
        if name not in WANT:
            continue
        size, want = proto(m[7][0])[1][0], proto(m[7][0])[2][0]
        path = os.path.join(dest, WANT[name] + ".img")
        fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o644)
        os.ftruncate(fd, size)

        def run(raw):
            o = proto(raw)
            kind = o[1][0]
            d = src.read(data + o.get(2, [0])[0], o.get(3, [0])[0])
            if 8 in o and hashlib.sha256(d).digest() != o[8][0]:
                raise SystemExit(f"{name}: damaged download")
            if kind == 1:
                d = bz2.decompress(d)
            elif kind == 8:
                d = lzma.decompress(d)
            elif kind in (6, 7):                 # ZERO, DISCARD: the file is sparse
                return
            elif kind != 0:
                raise SystemExit(f"{name}: operation {kind} is not known (an incremental OTA?)")
            p = 0
            for e in o[6]:
                x = proto(e)
                n = x[2][0] * bs
                os.pwrite(fd, d[p:p + n], x.get(1, [0])[0] * bs)
                p += n
        with ThreadPoolExecutor(8) as ex:
            list(ex.map(run, m[8]))
        h = hashlib.sha256()
        os.lseek(fd, 0, 0)
        left = size
        while left:
            b = os.read(fd, min(left, 1 << 22))
            h.update(b)
            left -= len(b)
        os.close(fd)
        if h.digest() != want:
            raise SystemExit(f"{name}: wrong checksum")
        print(f"{name}: {size >> 20} MB, checksum good", flush=True)
        done.add(name)
    if NEED - done:
        raise SystemExit("not in this OTA: " + ", ".join(sorted(NEED - done)))


main()

#!/usr/bin/env python3
"""Fetch macOS Lion (mac107) and Mountain Lion (mac108) compact voices from
Apple's installers using byte-range slices in scripts/MacCompacts.json."""
import bz2
import codecs
import hashlib
import io
import json
import os
import shutil
import sys
import tarfile
import threading
import time
import urllib.request
import zlib

RAW, ZERO, IGNORE, ZLIB = 0x00000001, 0x00000000, 0x00000002, 0x80000005
BZ_END = 0x177245385090
ILLEGAL = set('<>:"/\\|?*\0')


def _get(url, a, b):
    req = urllib.request.Request(url, headers={
        "Range": f"bytes={a}-{b}",
        "User-Agent": "Appletizer/1.0",
    })
    return urllib.request.urlopen(req, timeout=120)


class _Fetched:
    def __init__(self, url, spans, path):
        self.spans, self.f = [], None
        at = 0
        for o, n in spans:
            self.spans.append((o, n, at))
            at += n
        with open(path, "wb") as f:
            f.truncate(at)
        lock = threading.Lock()
        errors = []
        work = list(self.spans)

        def worker():
            while True:
                with lock:
                    if not work or errors:
                        return
                    o, n, local = work.pop(0)
                try:
                    got = 0
                    for attempt in range(4):
                        try:
                            with _get(url, o + got, o + n - 1) as r, open(path, "r+b") as out:
                                out.seek(local + got)
                                while got < n:
                                    c = r.read(min(1 << 20, n - got))
                                    if not c:
                                        break
                                    out.write(c)
                                    got += len(c)
                            if got == n:
                                break
                        except OSError:
                            if attempt == 3:
                                raise
                            time.sleep(2 ** attempt)
                    if got != n:
                        raise RuntimeError("download cut short")
                except BaseException as e:
                    with lock:
                        errors.append(e)
                    return

        threads = [threading.Thread(target=worker, daemon=True) for _ in range(min(6, len(work)))]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        if errors:
            raise errors[0]
        self.f = open(path, "rb")

    def read(self, off, n):
        out = bytearray()
        for o, ln, local in self.spans:
            a, b = max(off, o), min(off + n, o + ln)
            if a < b:
                self.f.seek(local + a - o)
                out += self.f.read(b - a)
        if len(out) != n:
            raise RuntimeError("recipe read outside downloaded spans")
        return bytes(out)

    def close(self):
        if self.f:
            self.f.close()


class _Stream:
    def __init__(self, spec, parent):
        self.parent = parent
        self.map = spec.get("map")
        self.udif = spec.get("udif")
        self._cache = (-1, b"")

    def _chunk(self, i):
        if self._cache[0] != i:
            kind, _o, ln, src, slen = self.udif[i]
            if kind in (ZERO, IGNORE):
                data = b"\0" * ln
            elif kind == RAW:
                data = self.parent.read(src, slen)
            elif kind == ZLIB:
                data = zlib.decompress(self.parent.read(src, slen))
            else:
                raise RuntimeError(f"disk image chunk type {kind:#x}")
            self._cache = (i, data.ljust(ln, b"\0"))
        return self._cache[1]

    def read(self, off, n):
        out = bytearray()
        if self.map is not None:
            for v, ln, p in self.map:
                a, b = max(off, v), min(off + n, v + ln)
                if a < b:
                    out += self.parent.read(p + a - v, b - a)
        else:
            for i, (_k, o, ln, _s, _sl) in enumerate(self.udif):
                a, b = max(off, o), min(off + n, o + ln)
                if a < b:
                    out += self._chunk(i)[a - o:b - o]
        if len(out) != n:
            raise RuntimeError("recipe does not cover read")
        return bytes(out)


def _bits(data, a, b):
    big = int.from_bytes(data, "big")
    n = len(data) * 8
    return (big >> (n - b)) & ((1 << (b - a)) - 1)


def _payload(e, raw):
    if e["codec"] == "gzip":
        s = e["shift"]
        shifted = (int.from_bytes(raw, "little") >> s).to_bytes(len(raw), "little") if s else raw
        z = zlib.decompressobj(-15, zdict=b"\0" * 32768)
        return z.decompress(shifted)
    a, b = e["bits"]
    body = (_bits(raw, a, b) << 80) | (BZ_END << 32) | e["crc"]
    n = (b - a) + 80
    pad = (-n) % 8
    stream = b"BZh" + bytes([0x30 + e["level"]]) + (body << pad).to_bytes((n + pad) // 8, "big")
    return bz2.decompress(stream)


def _cpio_pcmwaves(data, at):
    out = {}
    while at + 76 <= len(data) and data[at:at + 6] == b"070707":
        nl, fs = int(data[at + 59:at + 65], 8), int(data[at + 65:at + 76], 8)
        if at + 76 + nl + fs > len(data):
            break
        name = data[at + 76:at + 75 + nl].decode("utf-8", "replace")
        parts = name.split("/")
        if len(parts) < 6 or not parts[5].endswith("Compact.SpeechVoice"):
            break
        if name.endswith("/Contents/Resources/PCMWave"):
            out[parts[5][:-len(".SpeechVoice")]] = data[at + 76 + nl:at + 76 + nl + fs]
        at += 76 + nl + fs
    return out


def _unpack(pcmwave, dest, locale):
    tmp = dest + ".part"
    shutil.rmtree(tmp, ignore_errors=True)
    os.makedirs(tmp)
    with tarfile.open(fileobj=io.BytesIO(pcmwave)) as t:
        for m in t.getmembers():
            if not m.isfile():
                continue
            name = codecs.decode(os.path.basename(m.name), "rot13")
            if not name or set(name) & ILLEGAL or ".." in name:
                continue
            with t.extractfile(m) as f, open(os.path.join(tmp, name), "wb") as o:
                shutil.copyfileobj(f, o, 1 << 20)
    with open(os.path.join(tmp, "locale"), "w", encoding="utf-8") as f:
        f.write(locale + "\n")
    shutil.rmtree(dest, ignore_errors=True)
    os.replace(tmp, dest)


def fetch(era, root, recipe):
    r = recipe["releases"][era]
    era_dir = os.path.join(root, era)
    os.makedirs(era_dir, exist_ok=True)
    tmp = os.path.join(era_dir, ".compacts.download")
    fetched = None
    try:
        print(f"fetch-mac-compacts: downloading {r['name']} compacts")
        fetched = _Fetched(r["url"], r["fetch"], tmp)
        streams = []
        for spec in r["streams"]:
            streams.append(_Stream(spec, fetched if spec["of"] < 0 else streams[spec["of"]]))
        e = r["essentials"]
        raw = streams[e["stream"]].read(e["from"], e["to"] - e["from"])
        found = _cpio_pcmwaves(_payload(e, raw), e["skip"])
        for f in r["files"]:
            found[f["voice"]] = streams[f["stream"]].read(0, f["size"])
        want = dict(r["voices"])
        want.update({f["voice"]: {"sha256": f["sha256"], "locale": f["locale"]} for f in r["files"]})
        for v, info in want.items():
            if v not in found or hashlib.sha256(found[v]).hexdigest() != info["sha256"]:
                raise RuntimeError(f"{v} from {r['name']} failed sha256 check")
        for v in sorted(want):
            if set(v) & ILLEGAL or ".." in v:
                continue
            _unpack(found[v], os.path.join(era_dir, v), want[v]["locale"])
    finally:
        if fetched:
            fetched.close()
        try:
            os.remove(tmp)
        except OSError:
            pass
    with open(os.path.join(era_dir, ".compacts"), "w", encoding="utf-8") as f:
        f.write("\n".join(sorted(want)) + "\n")
    print(f"fetch-mac-compacts: {era}: {len(want)} compact voices")


if __name__ == "__main__":
    fw = sys.argv[1]
    eras = sys.argv[2:] or ["mac107", "mac108", "mac109"]
    recipe = json.load(open(os.path.join(os.path.dirname(__file__), "MacCompacts.json")))
    for era in eras:
        fetch(era, fw, recipe)

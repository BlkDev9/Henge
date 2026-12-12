#!/usr/bin/env python3
# Debug tool, not part of the app: fetch one member of Apple's macOS restore
# IPSW over HTTPS with range requests, so only the wanted member comes down
# (the kernelcache, for decoding a guest driver with kcdec.c and llvm-objdump).
#   python3 tools/kcfetch.py [substring of the member name]
import os
import struct
import sys
import urllib.request
import zlib

# The IPSW this fetches is the one the guest installs from; set IPSW_URL to
# decode a different macOS version's kernelcache.
URL = os.environ.get("IPSW_URL") or \
    "https://updates.cdn-apple.com/2026FallFCS/c9671975-52db-4fb5-9af2-00217169ba8d/UniversalMac_27.2_26B123_Restore.ipsw"
WANT = sys.argv[1] if len(sys.argv) > 1 else "kernelcache.release.vma2"


def fetch(start, length):
    req = urllib.request.Request(URL, headers={"Range": "bytes=%d-%d" % (start, start + length - 1)})
    with urllib.request.urlopen(req, timeout=180) as r:
        data = r.read()
    if len(data) != length:
        raise SystemExit("short read: %d of %d at %d" % (len(data), length, start))
    return data


def ipsw_size():
    try:
        req = urllib.request.Request(URL, method="HEAD")
        with urllib.request.urlopen(req, timeout=60) as r:
            return int(r.headers["Content-Length"])
    except Exception:
        req = urllib.request.Request(URL, headers={"Range": "bytes=0-0"})
        with urllib.request.urlopen(req, timeout=60) as r:
            cr = r.headers["Content-Range"]  # bytes 0-0/TOTAL
        return int(cr.split("/")[1])


size = ipsw_size()
print("ipsw size", size)

# Zip64: the EOCD64 record sits before the central directory, at the file's end.
tail_at = max(0, size - 4 << 20) if False else max(0, size - (4 << 20))
tail = fetch(tail_at, size - tail_at)
i = tail.rfind(b"PK\x06\x06")
if i < 0:
    raise SystemExit("no zip64 EOCD")
cd_size = struct.unpack_from("<Q", tail, i + 40)[0]
cd_ofs = struct.unpack_from("<Q", tail, i + 48)[0]
entries = struct.unpack_from("<Q", tail, i + 32)[0]
print("central directory at %d, %d bytes, %d entries" % (cd_ofs, cd_size, entries))
cd = fetch(cd_ofs, cd_size)

found = []
pos = 0
while True:
    j = cd.find(b"PK\x01\x02", pos)
    if j < 0 or j + 46 > len(cd):
        break
    method = struct.unpack_from("<H", cd, j + 10)[0]
    csize, usize = struct.unpack_from("<II", cd, j + 20)
    fnlen, eflen, clen = struct.unpack_from("<HHH", cd, j + 28)
    lho = struct.unpack_from("<I", cd, j + 42)[0]
    name = cd[j + 46:j + 46 + fnlen].decode()
    pos = j + 46 + fnlen + eflen + clen
    if WANT in name:
        found.append((name, method, csize, usize, lho))
for name, method, csize, usize, lho in found:
    print("member %s method %d csize %d usize %d" % (name, method, csize, usize))
if not found:
    raise SystemExit("no member matching %r" % WANT)

name, method, csize, usize, lho = found[0]
hdr = fetch(lho, 512)
fnlen, eflen = struct.unpack_from("<HH", hdr, 26)
data_at = lho + 30 + fnlen + eflen
cdata = fetch(data_at, csize)
print("fetched %d compressed bytes" % len(cdata))
if method == 0:
    data = cdata
else:
    d = zlib.decompressobj(-15)
    data = d.decompress(cdata)
    data += d.flush()
out = name
open(out, "wb").write(data)
print("wrote %s: %d bytes (uncompressed size %d)" % (out, len(data), usize))

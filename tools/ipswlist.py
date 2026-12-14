#!/usr/bin/env python3
# Debug tool, not part of the app: list the members of Apple's macOS restore
# IPSW whose names match a substring (tools/kcfetch.py's central-directory
# walk, printing only).   python3 tools/ipswlist.py [substring] [--url URL]
import os
import struct
import sys
import urllib.request

URL = (os.environ.get("IPSW_URL") or
       "https://updates.cdn-apple.com/2024SummerFCS/fullrestores/062-52859/932E0A8F-6644-4759-82DA-F8FA8DEA806A/UniversalMac_14.6.1_23G93_Restore.ipsw")
WANT = sys.argv[1] if len(sys.argv) > 1 else ""


def fetch(start, length):
    req = urllib.request.Request(URL, headers={"Range": "bytes=%d-%d" % (start, start + length - 1)})
    with urllib.request.urlopen(req, timeout=180) as r:
        data = r.read()
    if len(data) != length:
        raise SystemExit("short read: %d of %d at %d" % (len(data), length, start))
    return data


size = int(urllib.request.urlopen(urllib.request.Request(URL, method="HEAD"), timeout=60).headers["Content-Length"])
tail_at = max(0, size - (4 << 20))
tail = fetch(tail_at, size - tail_at)
i = tail.rfind(b"PK\x06\x06")
if i < 0:
    raise SystemExit("no zip64 EOCD")
cd_size = struct.unpack_from("<Q", tail, i + 40)[0]
cd_ofs = struct.unpack_from("<Q", tail, i + 48)[0]
cd = fetch(cd_ofs, cd_size)
pos, n = 0, 0
while True:
    j = cd.find(b"PK\x01\x02", pos)
    if j < 0 or j + 46 > len(cd):
        break
    csize, usize = struct.unpack_from("<II", cd, j + 20)
    fnlen, eflen, clen = struct.unpack_from("<HHH", cd, j + 28)
    lho = struct.unpack_from("<I", cd, j + 42)[0]
    extra = cd[j + 46 + fnlen:j + 46 + fnlen + eflen]
    p = 0
    while 0xFFFFFFFF in (usize, csize, lho) and p + 4 <= len(extra):
        eid, esz = struct.unpack_from("<HH", extra, p)
        body = extra[p + 4:p + 4 + esz]
        if eid == 1:
            at = 0
            if usize == 0xFFFFFFFF:
                usize = struct.unpack_from("<Q", body, at)[0]; at += 8
            if csize == 0xFFFFFFFF:
                csize = struct.unpack_from("<Q", body, at)[0]; at += 8
            if lho == 0xFFFFFFFF:
                lho = struct.unpack_from("<Q", body, at)[0]
        p += 4 + esz
    name = cd[j + 46:j + 46 + fnlen].decode()
    pos = j + 46 + fnlen + eflen + clen
    n += 1
    if WANT.lower() in name.lower():
        print("%-60s method ? csize %10d usize %10d" % (name, csize, usize))
print("(%d members)" % n)

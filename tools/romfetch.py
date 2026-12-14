#!/usr/bin/env python3
# Debug tool, not part of the app: fetch the virtual Mac's boot ROM
# (AVPBooter.vmapple2.bin) from Apple's macOS 14.6.1 restore IPSW with one
# range request, the way ios/Henge/BootROM.swift does, so its iBootStage1 can
# be disassembled on a Mac (the panic `1e87eca99c7dc29:8117` lives in it).
#   python3 tools/romfetch.py [out.bin]   # the LZFSE block only
# The block is one LZFSE-compressed 1 MiB block; the fork inside it is the
# APFS-compressed ROM (a table of 64 KB pieces, LZVN). romdec.c finishes it.
import os
import sys
import urllib.request

URL = os.environ.get("ROM_URL") or \
    "https://updates.cdn-apple.com/2024SummerFCS/fullrestores/062-52859/932E0A8F-6644-4759-82DA-F8FA8DEA806A/UniversalMac_14.6.1_23G93_Restore.ipsw"
BLOCK_OFFSET = 5_349_700_747
BLOCK_LENGTH = 859_848
SHA256 = "fd4973e42e609751830df6f3dd2d2b2ad2309fe38f0ca0f5aba02dcbefe45f91"

out = sys.argv[1] if len(sys.argv) > 1 else "rom-block.bin"
req = urllib.request.Request(URL, headers={"Range": "bytes=%d-%d" % (BLOCK_OFFSET, BLOCK_OFFSET + BLOCK_LENGTH - 1)})
with urllib.request.urlopen(req, timeout=300) as r:
    data = r.read()
if len(data) != BLOCK_LENGTH:
    raise SystemExit("short read: %d of %d" % (len(data), BLOCK_LENGTH))
open(out, "wb").write(data)
print("wrote %s: %d bytes (the LZFSE block; run romdec.c next, then shasum the ROM against %s)" % (out, len(data), SHA256))

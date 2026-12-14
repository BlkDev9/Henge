#!/usr/bin/env python3
# Debug tool, not part of the app: print what Apple's own device trees name a
# Mac. Input: DeviceTree.<board>.im4p files fetched from a macOS restore IPSW
# (tools/kcfetch.py "DeviceTree.<board>"), decompressed by tools/dtdec (argv[2]
# saves the raw tree). The ADT layout is m1n1's adt.py's: a node is
# {u32 nprops, u32 nchild}, then nprops properties ({32-byte name, u32 size,
# value[size & 0x7fffffff]}, 4-aligned), then nchild child nodes, nameless --
# a node's name is its own "name" property.
#   python3 tools/dtnames.py DeviceTree.*.im4p
import struct
import sys

for path in sys.argv[1:]:
    t = open(path, 'rb').read()
    N = len(t)
    seen = set()
    hits = []

    def node(at):
        if at < 0 or at + 8 > N:
            return None
        np, nc = struct.unpack_from('<II', t, at)
        if np > 4096 or nc > 4096:
            return None
        off = at + 8
        props = {}
        for i in range(np):
            if off + 36 > N:
                return None
            name = t[off:off + 32].split(b'\0')[0].decode('ascii', 'replace')
            size = struct.unpack_from('<I', t, off + 32)[0] & 0x7fffffff
            off += 36
            if off + size > N:
                return None
            props[name] = t[off:off + size]
            off = (off + size + 3) & ~3
        kids = []
        for i in range(nc):
            if off + 8 > N:
                return None
            kids.append(off)
            r2 = node(off) # siblings follow one another: the next starts where this ends
            if r2 is None:
                return None
            off = r2[2]
        return np, nc, off, props, kids

    def walk(at, depth, path):
        if at in seen or depth > 6:
            return
        seen.add(at)
        r = node(at)
        if r is None:
            return
        _, _, _, props, kids = r
        name = props.get('name', b'?').split(b'\0')[0].decode('ascii', 'replace')
        if 'product-name' in props:
            hits.append((path + name, props))
        for k in kids:
            walk(k, depth + 1, path + name + '/')

    root = node(0)
    if root:
        _, _, _, props, kids = root
        print('== %s  root model=%r target-type=%r' %
              (path, props.get('model', b'').rstrip(b'\0').decode('ascii', 'replace'),
               props.get('target-type', b'').rstrip(b'\0').decode('ascii', 'replace')))
        for k in kids:
            walk(k, 1, '/')
    else:
        print('== %s  UNPARSABLE' % path)
    for p, props in hits:
        g = lambda k: props.get(k, b'').rstrip(b'\0').decode('ascii', 'replace')
        print('   /%s' % p)
        for k in ('product-name', 'product-description', 'product-soc-name'):
            if k in props:
                v = g(k)
                print('      %-20s = "%s" (%d chars)' % (k, v, len(v)))
        if 'partially-occluded-display' in props:
            print('      %-20s = %d' % ('partially-occluded-display',
                                        props['partially-occluded-display'][-1]))

#!/usr/bin/env python3
# Debug tool, not part of the app: disassemble a range of a kernelcache on the
# build Mac with capstone, symbolicated against nm's symbol table.
#   nm vma2.bin > vma2.nm
#   python3 ../tools/kdis.py vma2.bin vma2.nm 0xfffffe00086a82a0 0x200
import re
import struct
import sys

from capstone import CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN, Cs, CS_GRP_JUMP, CS_GRP_CALL, CS_GRP_RET

K = None


def load_segments(path):
    with open(path, 'rb') as f:
        data = f.read()
    magic = data[:4]
    ncmds = struct.unpack_from('<I', data, 16)[0]
    off = 32
    segs = []
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', data, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<QQQQ', data, off + 24)
            segs.append((vmaddr, fileoff, filesize, data[off:off + size].hex()))
        off += size
    return data, segs


def to_off(data, segs, vmaddr):
    for a, o, n, _ in segs:
        if a <= vmaddr < a + n:
            return o + (vmaddr - a)
    return None


def load_symbols(path):
    syms = {}
    for line in open(path):
        parts = line.split()
        if len(parts) >= 3 and re.fullmatch(r'[0-9a-f]+', parts[0]):
            syms[int(parts[0], 16)] = parts[2]
    return syms


def sym_for(syms, addr):
    if addr in syms:
        return syms[addr]
    return None


def main():
    binary, segpath, start_s, length_s = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
    start = int(start_s, 16)
    length = int(length_s, 0)
    data, segs = load_segments(binary)
    syms = load_symbols(segpath)
    off = to_off(data, segs, start)
    if off is None:
        print('vmaddr not in any segment')
        return
    md = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
    md.detail = True
    code = data[off:off + length]
    for ins in md.disasm(code, start):
        label = syms.get(ins.address)
        if label:
            print('%s:' % label)
        target = None
        note = ''
        if ins.mnemonic in ('bl', 'b') or ins.op_str.startswith('#0x') and ins.mnemonic in ('cbz', 'cbnz', 'tbz', 'tbnz'):
            m = re.search(r'0x([0-9a-f]+)', ins.op_str)
            if m:
                target = int(m.group(1), 16)
        elif ins.mnemonic in ('adrp',):
            pass
        if ins.mnemonic == 'bl' and target is not None and target in syms:
            note = '   ; -> ' + syms[target]
        elif target is not None and target in syms:
            note = '   ; ' + syms[target]
        print('%08x  %-8s %s%s' % (ins.address, ins.mnemonic, ins.op_str, note))
        if ins.mnemonic in ('ret', 'braa') and not label:
            pass


if __name__ == '__main__':
    main()

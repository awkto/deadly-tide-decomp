#!/usr/bin/env python3
"""repack_motion.py IN.M60 OUT.M60 [--raw]: rewrite a motion pack with its records packed (or unpacked)."""
import struct, sys, zlib, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from build_motion_pack import pack, GW, GH

def unpack(b):
    if len(b) == 5 * GW * GH: return b
    r = bytearray(zlib.decompress(b, -15))
    for c in range(5):
        o = c * GW * GH
        for y in range(GH):
            q = o + y * GW
            if y: r[q] = (r[q] + r[q - GW]) & 255
            for x in range(1, GW): r[q + x] = (r[q + x] + r[q + x - 1]) & 255
    return bytes(r)

def main():
    src, dst = sys.argv[1], sys.argv[2]; raw = '--raw' in sys.argv
    d = open(src, 'rb').read()
    magic, ver, nseg, sub, w, h = struct.unpack_from('<8sIIIII', d, 0)
    assert magic == b'DTM60\0\0\0'
    head = bytearray(d[:28 + 16 * nseg]); tabs = []; blobs = []
    for s in range(nseg):
        off, nf, ng = struct.unpack_from('<QII', d, 28 + 16 * s)
        if not off: continue
        first = d[off:off + 4 * ng]; ents = []
        for i in range(nf):
            hs, ln, bo = struct.unpack_from('<IIQ', d, off + 4 * ng + 16 * i)
            blob = b''
            if ln:
                p = bo; parts = []
                while p < bo + ln:
                    n, = struct.unpack_from('<I', d, p); parts.append(d[p + 4:p + 4 + n]); p += 4 + n
                parts = [unpack(x) if raw else pack(unpack(x)) for x in parts]
                blob = b''.join(struct.pack('<I', len(x)) + x for x in parts)
            ents.append((hs, blob))
        tabs.append((s, off, ng, nf, first, ents))
    # same table positions (tables precede blobs and keep their sizes); blobs re-laid out after them
    pos = max(off + 4 * ng + 16 * nf for s, off, ng, nf, first, ents in tabs)
    out = bytearray(head); out += b'\0' * (pos - len(out)); bl = bytearray()
    for s, off, ng, nf, first, ents in tabs:
        out[off:off + 4 * ng] = first
        for i, (hs, blob) in enumerate(ents):
            struct.pack_into('<IIQ', out, off + 4 * ng + 16 * i, hs, len(blob), pos + len(bl) if blob else 0)
            bl += blob
    open(dst, 'wb').write(out + bl)
    print(dst, len(d) >> 10, 'KB ->', (len(out) + len(bl)) >> 10, 'KB')

if __name__ == '__main__':
    main()

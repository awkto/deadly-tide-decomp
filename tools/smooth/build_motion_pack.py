#!/usr/bin/env python3
"""Build a DTM60 motion pack (format: engine/src/smooth.h, MOTION_*) from video_dump output and the compact
motion records (NNNNNNNN.m60b, compact.py) of a FLOW_DUMP rife-ncnn-vulkan run (rife-flow-dump.patch).

  build_motion_pack.py DUMPDIR MOTIONDIR OUT.M60 [--n-segments N] [--cut 28] [--raw]

DUMPDIR: video_dump output (index.tsv, sNNN/FFFFF.ppm). MOTIONDIR/sNNN/: records for that segment, run with
-n 4*n_frames (record 4*i+j+1 is frame i at t = j/4). Pairs whose mean absolute difference exceeds --cut
(0..255 scale) are camera cuts and get no in-betweens; so do identical pairs. Records are packed (pack())
unless --raw.
"""
import argparse, io, os, struct, sys, zlib
from PIL import Image, ImageChops, ImageStat

SUB = 3
GW, GH = 40, 25

def pack(rec):
    """Delta code each plane (byte minus its left neighbour, first column minus the byte above), then raw
    deflate. Stored as is when that is not smaller (the engine tells them apart by length)."""
    b = bytearray(rec)
    for c in range(5):
        o = c * GW * GH
        for y in range(GH - 1, -1, -1):
            r = o + y * GW
            for x in range(GW - 1, 0, -1): b[r + x] = (rec[r + x] - rec[r + x - 1]) & 255
            if y: b[r] = (rec[r] - rec[r - GW]) & 255
    z = zlib.compressobj(9, zlib.DEFLATED, -15)
    out = z.compress(bytes(b)) + z.flush()
    return out if len(out) < len(rec) else bytes(rec)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dump'); ap.add_argument('rife'); ap.add_argument('out')
    ap.add_argument('--n-segments', type=int, default=0, help='L96 segment count (default: max index + 1)')
    ap.add_argument('--cut', type=float, default=28.0)
    ap.add_argument('--raw', dest='pack', action='store_false', help='store records unpacked')
    a = ap.parse_args()

    segs = {}
    for line in open(os.path.join(a.dump, 'index.tsv')):
        s, typ, ng, nf, firsts, hashes = line.rstrip('\n').split('\t')
        segs[int(s)] = (int(ng), int(nf), [int(x) for x in firsts.split(',')], [int(x, 16) for x in hashes.split(',')])
    nseg = max(a.n_segments, max(segs) + 1)

    blobs = {}   # (seg, i) -> bytes
    stats = dict(pairs=0, cut=0, same=0, missing=0, bytes=0)
    for s, (ng, nf, firsts, hashes) in sorted(segs.items()):
        rdir = os.path.join(a.rife, 's%03d' % s)
        prev = None
        for i in range(nf - 1):
            stats['pairs'] += 1
            f0 = prev or Image.open(os.path.join(a.dump, 's%03d' % s, '%05d.ppm' % i)).convert('RGB')
            f1 = Image.open(os.path.join(a.dump, 's%03d' % s, '%05d.ppm' % (i + 1))).convert('RGB')
            prev = f1
            diff = sum(ImageStat.Stat(ImageChops.difference(f0, f1)).mean) / 3
            if diff == 0: stats['same'] += 1; continue
            if diff > a.cut: stats['cut'] += 1; continue
            parts = []
            for j in range(1, SUB + 1):
                p = os.path.join(rdir, '%08d.m60b' % (4 * i + j + 1))
                if not os.path.exists(p): break
                rec = open(p, 'rb').read()
                parts.append(pack(rec) if a.pack else rec)
            if len(parts) != SUB: stats['missing'] += 1; continue
            blob = b''.join(struct.pack('<I', len(x)) + x for x in parts)
            blobs[(s, i)] = blob; stats['bytes'] += len(blob)
        print('seg %d: %d frames' % (s, nf), file=sys.stderr)

    # layout: header, seg dir, then per segment: group table + frame table, then blobs
    hdr = struct.pack('<8sIIIII', b'DTM60\0\0\0', 1, nseg, SUB, 320, 200)
    pos = len(hdr) + nseg * 16
    seg_off, tables = {}, {}
    for s, (ng, nf, firsts, hashes) in sorted(segs.items()):
        seg_off[s] = pos
        pos += 4 * ng + 16 * nf
    out = bytearray()
    blob_pos = pos
    blob_off = {}
    for key in sorted(blobs):
        blob_off[key] = blob_pos; blob_pos += len(blobs[key])
    out += hdr
    for s in range(nseg):
        if s in segs: out += struct.pack('<QII', seg_off[s], segs[s][1], segs[s][0])
        else: out += struct.pack('<QII', 0, 0, 0)
    for s, (ng, nf, firsts, hashes) in sorted(segs.items()):
        assert len(out) == seg_off[s]
        out += struct.pack('<%dI' % ng, *firsts)
        for i in range(nf):
            b = blobs.get((s, i))
            out += struct.pack('<IIQ', hashes[i], len(b) if b else 0, blob_off[(s, i)] if b else 0)
    assert len(out) == pos
    with open(a.out, 'wb') as fo:
        fo.write(out)
        for key in sorted(blobs): fo.write(blobs[key])
    stats['file'] = blob_pos
    print(a.out, stats, file=sys.stderr)

if __name__ == '__main__':
    main()

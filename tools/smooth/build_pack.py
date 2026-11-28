#!/usr/bin/env python3
"""Build a DTS60 smooth pack (format: engine/src/smooth.h) from video_dump output and RIFE in-betweens.

  build_pack.py DUMPDIR RIFEDIR OUT.S60 [--n-segments N] [--quality 92] [--cut 28]

DUMPDIR: video_dump output (index.tsv, sNNN/FFFFF.ppm). RIFEDIR/sNNN/: rife-ncnn-vulkan output for that
segment run with -n 4*n_frames (files 00000001.png..; file 4*i+j+1 is frame i at t = j/4).
Pairs whose mean absolute difference exceeds --cut (0..255 scale) are treated as camera cuts and get no
in-betweens; so do identical pairs (nothing to show). Needs Pillow with WebP.
"""
import argparse, io, os, struct, sys
from PIL import Image, ImageChops, ImageStat

SUB = 3

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dump'); ap.add_argument('rife'); ap.add_argument('out')
    ap.add_argument('--n-segments', type=int, default=0, help='L96 segment count (default: max index + 1)')
    ap.add_argument('--quality', type=int, default=92)
    ap.add_argument('--cut', type=float, default=28.0)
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
                p = os.path.join(rdir, '%08d.png' % (4 * i + j + 1))
                if not os.path.exists(p): break
                b = io.BytesIO()
                Image.open(p).convert('RGB').save(b, 'WEBP', quality=a.quality, method=4, use_sharp_yuv=True)
                parts.append(b.getvalue())
            if len(parts) != SUB: stats['missing'] += 1; continue
            blob = b''.join(struct.pack('<I', len(x)) + x for x in parts)
            blobs[(s, i)] = blob; stats['bytes'] += len(blob)
        print('seg %d: %d frames' % (s, nf), file=sys.stderr)

    # layout: header, seg dir, then per segment: group table + frame table, then blobs
    hdr = struct.pack('<8sIIIII', b'DTS60\0\0\0', 1, nseg, SUB, 320, 200)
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

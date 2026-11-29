#!/usr/bin/env python3
"""compact.py OUTDIR: turn the rife .flow dumps (flow 4ch + mask, 320x224 float) into the M60 in-between
record: flow and mask averaged over 8x8 blocks (40x25), flow in 1/4 px (int8, clamped), mask 0..255 (uint8).
5000 bytes: 4 x 1000 int8 (flow ch 0..3), then 1000 uint8 (mask). Writes NNNNNNNN.m60b, deletes .flow/.png."""
import sys, os, glob, numpy as np
d = sys.argv[1]
for f in sorted(glob.glob(os.path.join(d, '*.flow'))):
    a = open(f, 'rb').read()
    w, h, c, mc = np.frombuffer(a[:16], np.int32)
    v = np.frombuffer(a[16:], np.float32)
    fl = v[:w * h * c].reshape(c, h, w)[:, :200, :320]
    mk = v[w * h * c:w * h * (c + mc)].reshape(h, w)[:200, :320]
    F = fl.reshape(4, 25, 8, 40, 8).mean(axis=(2, 4))
    M = mk.reshape(25, 8, 40, 8).mean(axis=(1, 3))
    q = np.clip(np.round(F * 4), -127, 127).astype(np.int8).tobytes() + np.clip(np.round(M * 255), 0, 255).astype(np.uint8).tobytes()
    open(f[:-len('.png.flow')] + '.m60b', 'wb').write(q)
    os.remove(f)
for p in glob.glob(os.path.join(d, '*.png')): os.remove(p)

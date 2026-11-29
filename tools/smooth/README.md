# Smooth packs (experimental 60 fps video)

The game's video runs at 15 fps. A smooth pack holds precomputed in-between frames (3 per frame, made with
RIFE frame interpolation) that the engine shows between its 15 Hz ticks. Game logic, hit tests and audio
are unchanged; enemies and explosions still move in 15 fps steps on top. Format: `engine/src/smooth.h`.

A pack is derived from the game's own video, so it is **never** committed or published here: build it
from your own copy.

1. `build/<native>/video_dump CD1/LEVEL01.L96 vd_LEVEL01`: every decoded frame per segment, plus
   `index.tsv` with frame checksums.
2. Interpolate each `vd_<STEM>/sNNN/` with [rife-ncnn-vulkan](https://github.com/nihui/rife-ncnn-vulkan)
   (`-m rife-v4.6 -n 4*frames`). `run_rife.sh` does this per segment on a CPU-only Linux box.
   It took about 1 s per source frame per process on 8 vCPUs.
3. `build_pack.py vd_LEVEL01 rife_LEVEL01 LEVEL01.S60`: WebP in-betweens (about 13 KB each), camera cuts
   and identical frames skipped.

Put `LEVEL01.S60` next to the `.L96` files. The browser build picks it up (pick or drop it with the other
files, or list it in a server's `data/manifest.json`) and shows a "Smooth video" checkbox. Each entry
carries the checksum of its source frame, so a frame the engine decoded differently is never smoothed.
The native build does not decode WebP yet.

## Motion packs (STEM.M60)

What the engine uses by default now. Instead of finished pictures, a motion pack stores what RIFE v4.6 computes
for each in-between: two flow fields and a blend mask (`out = warp(f0, flow0) * mask + warp(f1, flow1) * (1 - mask)`),
averaged to a 40x25 grid, flow in 1/4 px. The engine rebuilds the in-between from the player's own frames.
Records are delta coded and deflated (about 2 KB per in-between, 25 MB for LEVEL01). No image data inside.

1. `video_dump` as above.
2. Build rife-ncnn-vulkan with `rife-flow-dump.patch` and run it per segment with `FLOW_DUMP=1 -g -1 -j 2:1:2`
   (CPU path; one proc thread). Each output gets a `.flow` dump; `compact.py OUTDIR` turns them into
   5000-byte `.m60b` records. Expect about 1 s per frame per process on CPU.
3. `build_motion_pack.py vd_LEVEL01 out_LEVEL01 LEVEL01.M60`.

`repack_motion.py IN.M60 OUT.M60 [--raw]` converts between the packed and the raw record forms.

### The engine's generator

`deadlytide --make-packs LIST` (and the launcher's F8 page) does all of the above in one go: it decodes
each segment, runs the patched RIFE per segment (GPU through Vulkan when a real device answers, else
`-g -1` CPU processes in parallel), compacts the dumps into records (as `compact.py`), and writes the
packed `.M60` (as `build_motion_pack.py`). Code: `engine/src/packgen.c`. The patch dumps from both the
CPU and the GPU (Vulkan) v4 paths; GPU records match the CPU ones to fp16 precision.
`make_motion_packs.sh` builds everything from a source checkout and runs it.

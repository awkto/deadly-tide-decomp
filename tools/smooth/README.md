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

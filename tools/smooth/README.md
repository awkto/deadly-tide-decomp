# Motion packs (60 fps video)

The game's video runs at 15 fps. A motion pack (`STEM.M60`, one per `.L96` file) lets the engine show three
in-between frames for every pair of video frames. It stores what the RIFE v4.6 frame interpolator computes
for each in-between, two flow fields and a blend mask, not the picture:

    out = warp(f0, flow0) * mask + warp(f1, flow1) * (1 - mask)

The engine rebuilds `out` from the player's own decoded frames. Flow and mask are averaged to a 40x25 grid
(8x8 pixels per cell), flow in 1/4 px as int8, the mask as uint8: 5000 bytes per in-between, delta coded and
deflated to about 2 KB. Each frame entry carries a checksum of the decoded frame it belongs to, so a pack
never applies to a picture the engine decoded differently. Camera cuts and identical frames get no entry.
Format details: `engine/src/smooth.h`.

Ready-made packs for every file are published as the `motion-packs-v1` release. This folder has what
you need to make them yourself.

## The easy way
- **Release zips (Linux, Windows):** press F8 in the launcher, or run `deadlytide --make-packs all`. The zips
  carry the patched RIFE in `rife/`.
- **Source checkout (Linux, macOS):** `make_motion_packs.sh /path/to/game [all|missing|LEVEL01,...] [auto|gpu|cpu]`
  builds the engine and the patched RIFE, then runs the same generator.

The generator (`engine/src/packgen.c`):
1. decodes each segment from its first group, as the game enters it;
2. runs RIFE per segment, on a Vulkan GPU when a real one answers, otherwise as several CPU processes;
3. turns the flow dumps into records and writes the packed `.M60` to `GAME/smooth/`.

GPU records match the CPU ones to fp16 precision. `DT_RIFE=/path/to/rife` points it at another RIFE folder.
On Linux the RIFE binary needs the Vulkan loader (`libvulkan1`) even when it runs on the CPU.

## The pieces
- `rife-flow-dump.patch`: a patch for [rife-ncnn-vulkan](https://github.com/nihui/rife-ncnn-vulkan) (pinned
  commit in `make_motion_packs.sh` and the CI workflow). With `FLOW_DUMP=1` set, every output image also gets a
  `.flow` file: the flow (4 channels) and the mask (1 channel) of flownet blobs 327 and 332, fp32, 320x224
  (the padded frame). It covers the CPU path (`-g -1`; use one proc thread, e.g. `-j 2:1:2`) and the
  Vulkan v4 path.
- `compact.py OUTDIR`: `.flow` dumps -> 5000-byte `.m60b` records (the Python version of what packgen does).
- `build_motion_pack.py DUMPDIR MOTIONDIR OUT.M60`: records + `video_dump` output -> pack.
  `engine/tools/video_dump FILE.L96 OUTDIR` writes the frames and `index.tsv` with the checksums.
- `repack_motion.py IN.M60 OUT.M60 [--raw]`: convert between packed and raw records.
- `motion_recon.py`: the reconstruction in numpy, used to check the engine against RIFE's own output.
- `build_pack.py`, `run_rife.sh`: the older prototype. It made `.S60` packs of finished WebP in-betweens
  (about 13 KB each, browser only). The engine still reads them (F7 "pre-rendered"), but motion packs
  replace them.

Expect about 1 s per frame per CPU process; a level has 3,000 to 9,000 frames.

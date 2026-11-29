# deadly-tide-decomp

Reverse engineering and clean reimplementation of **Deadly Tide** (Microsoft / Rainbow Studios, 1996),
a rail shooter that plays pre-rendered Cinepak video with enemies, aiming and a small real-time
3D "free-look" renderer layered on top.

The original engine (`DTPLAYER.EXE`) was decompiled for understanding; this repo contains the
documented formats and mechanics, plus a new engine written from those docs in C11 + SDL3 that
runs natively and in the browser (WebAssembly).

**No game data is included or hosted.** You need your own copy of the original 4 CDs.

## Status
- File formats, scene graph, gameplay data, combat and free-look renderer: documented in `docs/`.
- Engine: plays the whole game — video + audio, branching scene graph, enemies, weapons with heat,
  health/death, HUD, SFX, free-look 3D scenes, the mission-select globe, save points.
  Verified headless (a bot completes the game) and with scripted mouse/keyboard input in a window and the browser.
- Browser build: play it at **https://awkto.github.io/deadly-tide-decomp/** with your own game files (pick the CD folders and DT.EXE). Files are read lazily from your disk, never uploaded or copied into memory.

See [PLAN.md](PLAN.md) for details and next steps.

## Game files
Copy the `.L96` files from each CD into one folder (or keep them as `cd1/ … cd4/` subfolders):
`LOGOS`, `INTRO`, `INTROB`, `LEVEL00`–`LEVEL15`, `EPILOG`, `CDn_NEXT`, plus `DT.EXE` (for the launcher
screen). File and folder names are matched case-insensitively on every platform (`logos.l96` is fine).
The easiest layout is to put the executable next to the `cd1/ … cd4/` folders, or next to the loose `.L96` files.

### First run
Double-click the executable; no flags are needed. Without `--data` it looks for the game files in the
folder remembered from last time, then in the executable's folder, then in the current directory. If none
has `LOGOS.L96` or `LEVEL01.L96` (also inside `cd1`–`cd4`), it explains what is needed and opens a folder
picker; the folder you choose is remembered (`datadir.txt` in the per-user data folder). `--choose-data`
shows the picker again to change it; `--data DIR` always wins.

## Build (native)
```sh
cmake -S engine -B build/native -DCMAKE_BUILD_TYPE=Release   # fetches and builds SDL3 statically
cmake --build build/native -j
build/native/deadlytide --data /path/to/game --level LOGOS   # full game from the start
build/native/deadlytide --data /path/to/game --level LEVEL00 # mission select globe
```
With the original `DT.EXE` in the data folder (or its `cd1/`), the game opens with the original
launcher screen (pilots, controls, difficulty, volume), drawn from your own `DT.EXE`; `--no-menu` skips it.
Mouse aims and fires, Space fires the ACT secondary weapon, Enter skips a cinematic (pad Y; the web page
also shows a Skip button), Esc keeps the original's per-scene skip (which can return to the hub), F2 = hub,
F5 = restart level, F6 = HUD look (Classic HD, Alt, original pixel art; saved per pilot, `--hud`),
F7 = smooth video source (motion pack on the CPU or the GPU), F9 = record gameplay (see below),
Pause or F3 pauses (also automatic when the window loses focus; any key or click resumes), F1 = help overlay
while paused, F4 = mute / unmute, F12 = screenshot (`dumpNNNN.bmp` in the user data folder, next to the save INI),
F11 or Alt+Enter toggles borderless fullscreen (`--fullscreen` starts in it). A gamepad works too (hot-plug,
first one used; any stick motion or button takes over from the mouse until it moves): left stick aims
(absolute, like the original joystick), A or right trigger fires, B/X/left trigger = ACT, Start = Esc, Back = F2;
in the launcher the stick moves the cursor and A clicks, D-pad up/down selects.
Q quits. Options: `--difficulty 0|1|2`, `--pilot NAME`, `--scale N`, `--filter nearest|linear|smooth`; `--help` lists everything.

The picture is two layers: the scene (video, enemies, explosions, tracers) and the HUD/crosshair overlay,
which is drawn on top and redrawn at the display rate (the Classic HD and Alt HUDs are vector shapes and
text drawn at the window's own resolution, with the SIL OFL fonts Chakra Petch and IBM Plex Mono), so the crosshair follows the mouse
smoothly even though the 320x200 video runs at 15 fps. `--filter` picks how the scene is scaled:
`nearest` (hard pixels), `linear` (bilinear), or `smooth` (the default: a Catmull-Rom 2x upscale, then
bilinear to the window size). Started from the launcher, GRAPHIC QUALITY I / II / III selects nearest /
linear / smooth unless `--filter` is given. The browser build has the same choice on the setup panel.

## 60 fps
The game runs its logic at the original 15 Hz, but by default the engine draws frames in between:
the free-look camera, enemies, your shots, enemy fire, explosions, hit flashes and screen shake move at the
display's rate (`--no-smooth` turns this off). The video itself plays at 60 fps where a **motion pack**
(`STEM.M60`) is found next to the `.L96` files or in a `smooth/` folder beside them. A motion pack holds no
pictures: it carries the motion and blend data of the RIFE frame interpolator (an 8x8-pixel grid per
in-between), and the engine rebuilds each in-between from your own video frames, on the CPU or as two warped
meshes on the GPU (F7). Ready-made packs for all files are attached to the `motion-packs-v1` release
(unzip `deadlytide-motion-packs.zip` into your game folder); the GitHub Pages build loads them by itself.

You can also build them yourself from your own files. The Linux and Windows zips carry a `rife/` folder
(rife-ncnn-vulkan with a small patch that saves the interpolator's motion data, MIT licence): press **F8**
in the launcher for the video packs page (pick single files or all of them, Enter builds; G picks GPU or
CPU), or run `deadlytide --make-packs all` (`missing`, or a list such as `LEVEL01,LEVEL02`;
`--packs-on gpu|cpu`). A Vulkan GPU is used when there is one (a few minutes per level); without one
it runs several CPU processes (30 to 90 minutes per level). From a source checkout on Linux or macOS,
`tools/smooth/make_motion_packs.sh GAME_DIR all` builds the engine and the patched RIFE and runs it.

## Recording gameplay
F9 starts and stops a recording, for trailers and clips. The native build reads back every frame at the
window's resolution (sharp HUD included) and pipes it to `ffmpeg` (which must be on `PATH`) at a constant
60 fps with the game's final audio mix, and saves `deadlytide-YYYYMMDD-HHMMSS.mp4` in the user data folder
(next to the screenshots); the window title shows `[REC]`. The browser build records the canvas and the
game's audio with MediaRecorder (the Record button or F9) and downloads a `.webm`. The on-screen
"ENTER SKIP" hint is left out while recording.

Headless build without SDL (for testing): `cmake -S engine -B build/headless -DDT_HEADLESS=ON`, then e.g.
`build/headless/deadlytide --data DIR --level LEVEL01 --headless --no-pace --bot` (prints the path taken
and combat stats) or `--dump-frames OUT --every 15`.

## Build (browser)
Playable build: https://awkto.github.io/deadly-tide-decomp/ (bring your own CD files; nothing is uploaded).
With emsdk: `emcmake cmake -S engine -B build/wasm && cmake --build build/wasm`, serve `build/wasm/`
over HTTP, open `index.html`, pick (or drag in a whole folder of) your `.L96` files and `DT.EXE`, choose a start
mode (the original launcher screen, full game, a single level, or the demo) and difficulty, press Play.
Files are read lazily from your disk and never uploaded; pilots are kept in the browser's localStorage.

## Prebuilt binaries / CI
GitHub Actions (`.github/workflows/build.yml`) builds Linux, Windows (MSVC), macOS and the browser (WebAssembly)
version on every push to `main` and every pull request; each run uploads one zip per platform as a workflow artifact.
Pushing a `v*` tag publishes those zips as a GitHub release. The binaries contain the engine only: you still need
your own game files (see "Game files").

## Docs
| File | Contents |
|---|---|
| `docs/L96_FORMAT.md` | `.L96` container: header, index, groups, carry sectors |
| `docs/ENGINE_MAP.md` | original engine architecture, threads, subsystems |
| `docs/SCENE_GRAPH.md` | segment records, branch/hotspot table, death/save/hub logic |
| `docs/GAMEPLAY_DATA.md` | per-frame camera header, enemy/sprite blocks, RLE sprites |
| `docs/COMBAT_SPEC.md` | crosshair, weapons + heat, hit-scan, health, HUD, SFX |
| `docs/FREELOOK_SPEC.md` | skybox renderer, tile textures, camera modes |
| `docs/graphs/` | rendered scene graphs |

## Tools
`tools/l96.py` (reader: `info`, `check`, `graph`), `tools/sprites.py` (sprite decode + overlays),
`tools/freelook.py` (renderer prototype), `tools/dump_assets.py` (bulk export), `tools/ghidra/`
(headless decompile export), `tools/wine/` (running the original under Wine for reference).

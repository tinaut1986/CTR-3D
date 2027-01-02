# PS Vita (prototype)

The same game as the 3DS port, built for the PS Vita from this repository, so that a Vita and a 3DS can play the
multiplayer of [MULTIPLAYER.md](MULTIPLAYER.md) together. Branch `feat/vita`. Not released.

## Where things are

- `platform/vita/vita_backend.c`: entry point, clocks, vitaGL's start and swap, network start, user name. Its own
  translation unit, like the 3DS backend: the SDK's headers never meet the decompilation's.
- `platform/native_renderer.c`: the PC's OpenGL renderer, with `__vita__` branches for vitaGL. The 3DS renderer
  (`platform/n3ds/`) is not used here.
- `platform/native_menu.c`: the port's menu (SELECT), drawn with the game's own menu boxes. It stops a race as START does
  and has the multiplayer room, 60 FPS on or off, the frame rate and, in internal builds, a DEBUG page. Its settings are in `menu.cfg`, next
  to the saves. Also in the PC build, which is where it is easiest to test. The 3DS keeps its bottom screen.
- Sound, pad and window events: SDL3 (`externals/SDL`), as on PC.
- `platform/vita/package.cmake`: libraries and the VPK. Title ID `CTRT00001`.

The renderer's `__vita__` branches come from Rinnegatamante's
[CTR: High Octane](https://github.com/Rinnegatamante/Crash-Team-Racing-High-Octane) (GPL-3.0), commit `442f4553`.

## Build

```sh
./build-vita.sh             # build-vita/ctr3d-debug.vpk
./build-vita.sh --release   # build-vita/ctr3d-release.vpk
```

VitaSDK in `~/vitasdk` with vitaGL, vitashark, taiHEN and mathneon (`vdpm`). On Windows the script runs itself in WSL.
`main.c` includes the whole game, so it takes a few minutes. `VITA_OPT=-O1` is quicker for trying things.

## On the console

- `ur0:data/libshacccg.suprx`: vitaGL compiles its shaders with it.
- The disc image: `ux0:data/ctr3d/assets/ctr-u.bin`. If it is not there, High Octane's `ux0:data/ctr/assets/ctr-u.bin`
  is read instead. Saves, settings and the log always go to `ux0:data/ctr3d/`.

## 60 fps

Races run at 60, as on the 3DS and with its frame pacer (`platform/n3ds/n3ds_framepace.c`, "Frame pacing" in
[3DS_PORT.md](3DS_PORT.md)); so does the PC build. The game's logic runs 60 times a second, and a frame that is late is not
drawn, so the game never slows down. Menus, loads and replays stay at 30. `60 FPS: OFF` in the menu puts races at 30 too.

What stopped a race, and what is done now:

- A sample was decoded again each time it was played: it is kept until its place in the sound memory is written.
- A racer's line (XA): the music's thread counts its sectors and decodes the first ones (`NativeAudio_XAThreadOpen`). The
  game only finds the track.
- Effects that read the screen (the heat of the exhausts, the clock's blur) read a texture with the VRAM's layout that the
  GPU copies (`NativeRenderer_FeedbackTexture`, `NativeRenderer_FinishedFrameTexture`), not the VRAM.
- The GPU, more than anything with the smoke: eight karts leave more than a screen of blended pixels, and each went through
  a shader with the PS1's dither and tests that were not its own (18 ms of 24). `s_colourShaders` has one shader for each
  kind of face, with nothing else in it.
- Writes to the memory card can take a tenth of a second: the log has a thread, and the times of `--perf-dir` are written at
  the end.

To measure: `--perf-dir FOLDER`, and the log's `[PACE]` lines (internal builds, every 5 seconds; `frames` were drawn,
`skip` were not). `gpu=1` in `--mp-test` waits for the GPU after each frame, and `framebuffer_flush_ms` is then its time.
A frame that copies the screen in the middle (a turbo's heat) still loses a few pictures.

## Playing with a 3DS

All the consoles need the same commit: the room compares version and commit. `build-vita.sh` passes the commit from
Windows' git, because git inside WSL sees the checkout as modified. Build both from a clean checkout.

## Testing without hands

Internal builds read `pad-script.txt` from the folder the game runs from (PC and Vita). One step per line, frames in
order: `FRAME BITS` presses those buttons (hexadecimal, as in `native_menu.c`) for 4 frames; `FRAME shot` saves
`pad-FRAME.bmp`.

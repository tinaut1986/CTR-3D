# PS Vita (prototype)

The same game as the 3DS port, built for the PS Vita from this repository, so that a Vita and a 3DS can play the
multiplayer of [MULTIPLAYER.md](MULTIPLAYER.md) together. Branch `feat/vita`. Not released.

## Where things are

- `platform/vita/vita_backend.c`: entry point, clocks, vitaGL's start and swap, network start, user name. Its own
  translation unit, like the 3DS backend: the SDK's headers never meet the decompilation's.
- `platform/native_renderer.c`: the PC's OpenGL renderer, with `__vita__` branches for vitaGL. The 3DS renderer
  (`platform/n3ds/`) is not used here.
- `platform/native_menu.c`: the port's menu (SELECT), drawn with the game's own menu boxes. It stops a race as START does
  and has the multiplayer room, the frame rate and, in internal builds, a DEBUG page. Its setting is in `menu.cfg`, next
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

## Playing with a 3DS

All the consoles need the same commit: the room compares version and commit. `build-vita.sh` passes the commit from
Windows' git, because git inside WSL sees the checkout as modified. Build both from a clean checkout.

## Testing without hands

Internal builds read `pad-script.txt` from the folder the game runs from (PC and Vita). One step per line, frames in
order: `FRAME BITS` presses those buttons (hexadecimal, as in `native_menu.c`) for 4 frames; `FRAME shot` saves
`pad-FRAME.bmp`.

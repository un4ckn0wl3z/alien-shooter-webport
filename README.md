# Alien Shooter — native (SDL2) and web (WebAssembly) port

> **For research and educational purposes only.** This project studies static recompilation of legacy x86
> Windows games and their preservation on modern platforms. It is not affiliated with or endorsed by the
> game's developer or publisher, contains no game data or game code, and requires your own legitimately
> purchased copy of the game. Do not use it to distribute, host or share the game.

## Summary

This project ports the 2004 Windows game *Alien Shooter* (MSVC6, Direct3D 8, DirectSound) to run natively on
SDL2 and in a web browser via WebAssembly, without the original source code:

- **Static recompilation:** IDA Pro analyses the original `AlienShooter.exe`, and a Python recompiler translates
  every x86 function (about 166,000 instructions in 1,768 functions) into portable C, with register and flag
  emulation, an x87 FPU model and indirect-call dispatch.
- **Platform layer:** a shim layer reimplements the Windows APIs the game uses on top of SDL2: files and heap
  (KERNEL32), window and input (USER32), registry, Direct3D 8 (on OpenGL ES 2 / WebGL) and DirectSound (a
  software mixer).
- **Web build:** Emscripten compiles the same C to WebAssembly. The game's main loop is hooked so the browser
  drives one frame per animation frame, and saves persist in IndexedDB.
- **Result:** menus, the shop and gameplay run natively and in the browser, using the game's original data files
  unchanged from the user's own install.

> **For research and educational purposes only.** This is a non-commercial study of static binary
> recompilation and API emulation. It is not affiliated with or endorsed by Sigma Team or GOG. It contains no
> game data or game code, and using it requires your own legitimately purchased copy of the game.

## Summary

A research port of the 2004 PC game *Alien Shooter* that runs natively on SDL2 and in a web browser via
WebAssembly, without the original source code.

- **Static recompilation.** A Python recompiler translates the game's 32-bit x86 machine code (MSVC6, about
  166,000 instructions in 1,768 functions) into portable C. Registers become C locals, CPU flags are computed
  only where they're read, and the x87 FPU is emulated. Guest memory is one flat array.
- **API emulation layer.** The Win32, Direct3D 8 and DirectSound calls the game makes are reimplemented on
  SDL2: Direct3D 8 runs on OpenGL ES 2 / WebGL (fixed-function stages become generated shaders), DirectSound
  becomes a software mixer, and files, registry and input are emulated.
- **Two targets from one codebase.** A native Windows build (MinGW + SDL2) and an Emscripten build that runs in
  the browser, with saves kept in IndexedDB. The game's main loop is hooked so the browser drives frames
  without Asyncify.
- **Bring your own game.** The code is generated from, and the assets are loaded from, the user's own install.
  None of it is stored in this repository.

Status: logos, menus, shop and the first level play correctly natively and in Chromium. Later levels, the
expansions and save/load round trips are not yet fully tested.

This folder ports the GOG release (`../AlienShooter.exe`, MSVC6, 2004, Direct3D 8 / DirectSound). It needs
your own installed copy of the game: the code is generated from your `AlienShooter.exe`, and the game data is
read from your install, unchanged.

## You need your own copy of the game

This repository contains **no game data and no game code**: no executable, assets, music, maps, IDA databases,
decompiled listings or generated C. It holds only the porting tools and the SDL2/WebAssembly runtime written for
this project.

To build or play, bring your own legitimately purchased copy of *Alien Shooter* (for example the GOG release).
The recompiler reads the code from your `AlienShooter.exe`, and the native and web builds load the data from
your install. Builds you produce contain your copy's game data, so keep them for personal use and don't
redistribute or host them publicly.

The `.gitignore` excludes `analysis/`, `gen/`, `*.exe`, `*.data` and the build folders, so derived material
stays out of commits. Keep it that way when contributing.

## How it works

1. **Analysis** (`tools/ida_export.py`): IDA Pro, run headless, exports functions, instructions, switch tables and imports
   to `analysis/ida_export.json`. `tools/ida_decompile.py` writes a Hex-Rays reference listing (`analysis/decomp.c`)
   that is used only for reading, not for building.
2. **Static recompilation** (`tools/recomp.py`): every x86 function becomes a C function in `gen/rec_*.c`.
   - Registers live in C locals, flags are computed only where they are read (liveness analysis), and the x87 stack
     is emulated with `double`s.
   - Guest memory is one flat 384 MB array, `G[]`. The PE image is loaded at 0x400000 when the program starts.
   - `call`/`ret` push and pop real return addresses on the guest stack. Indirect calls go through a dispatch table.
   - A few C runtime routines (`memcpy`, `__ftol`, `pow`, …) are replaced by host versions (HLE).
   - The game's per-frame loop in WinMain is hooked (`HOOKS` in `recomp.py`), so the browser can drive one frame per
     animation frame.
3. **Win32/DirectX shim layer** (`src/`), all on SDL2:
   - `kernel32.c`: files, heap, INI, time, locale. Writes go to a save overlay; the install is never modified.
   - `user32.c`: window, message queue, SDL input translated into Win32 messages.
   - `d3d8.c`: Direct3D 8 on OpenGL ES 2 / WebGL. Fixed-function texture stages become generated GLSL. Formats are
     converted to RGBA (16-bit and DXT included). It also covers state blocks, gamma ramps and the offscreen back buffer.
   - `dsound.c`: DirectSound buffers mixed in software on SDL audio. The game decodes its Ogg music itself.
   - `misc.c`: GDI stubs, WINMM timers, a registry persisted to `registry.dat`, COM helpers.
   - `runtime.c`: PE loader, dispatch, guest heap allocator, x87 helpers.

## Fresh clone setup

The repository holds only the port's own code. Game files, the IDA analysis and the generated C are not
committed. Recreate them from your own installed copy of the game:

1. Clone this repo into a folder inside the game directory (the build expects the game files in `..`).
2. SDL2: put the SDL2 2.32 MSVC development package's `include/` and `lib/x64/` into `thirdparty/sdl2/`.
3. Analyse the exe with IDA Pro (headless):

```bash
mkdir -p analysis && cp ../AlienShooter.exe analysis/
cd analysis && idat -A -Lida.log -S"../tools/ida_export.py ida_export.json" AlienShooter.exe
```

4. Generate the C code, then build as described below:

```bash
python tools/recomp.py analysis/AlienShooter.exe analysis/ida_export.json gen
```

## Building

Regenerate the C code (only needed if `recomp.py` changes):

```bash
python tools/recomp.py analysis/AlienShooter.exe analysis/ida_export.json gen
```

Native Windows build (TDM-GCC 64-bit + SDL2 2.32 in `thirdparty/sdl2`):

```bash
make -j8
```

Run `build/as_port.exe`. It finds the game in `..`/`../..`; or pass the game directory as the first argument
(and optionally a save directory as the second). Alt+Enter toggles fullscreen. Saves go to `build/save/`.

Web build (Emscripten 6.0.13 in `D:/AI/emsdk`):

```bash
make -f Makefile.web -j8
```

The output is in `build_web/out/` (`index.html`, `.js`, `.wasm`, plus the ~100 MB `index.data` asset package). Serve it
over HTTP; `file://` will not work:

```bash
python -m http.server 8080 --directory build_web/out
```

Then open http://localhost:8080 and click to play. Saves, settings and high scores persist in the browser's IndexedDB.

## Debugging aids

- `port.log` (or the browser console) shows the shim log, unimplemented calls and the `perf:` frame-time and heap lines.
- `ASPORT_SHOT=100,500` saves the back buffer as `shot_00100.bmp` etc. at those frame numbers.
- `ASPORT_INPUT="900:click:320,240;960:key:13;2700:down:0x57;2760:up:0x57"` scripts input by frame. Actions:
  `key`, `down`, `up`, `char`, `move`, `click`, `rclick`, `ldown`, `lup`, `sclick` (real SDL events, window coords).
- Build with `-DMEMCHECK` to range-check every guest memory access.

## Known limitations

- Structured or C++ exceptions are not emulated. The game doesn't throw, but a crash that the original would have
  logged and survived stops the port with a `FATAL` log line and a guest backtrace.
- Fog, fixed-function lighting, vertex/pixel shaders and DirectShow are not emulated. The game doesn't use them on the
  paths tested.
- The start-up options dialog is auto-confirmed (defaults from `AlienShooter.cfg`). MCI commands are accepted but do
  nothing; music plays through the game's own Ogg/DirectSound path.
- Tested: logos, menus, the shop and the first level (moving and shooting, two-minute runs), natively and in Chromium.
  Not yet tested: later levels, the expansions, save/load round trips, and audio quality by ear.

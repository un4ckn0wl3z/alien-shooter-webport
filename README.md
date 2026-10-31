# Alien Shooter — native (SDL2) and web (WebAssembly) port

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

## Languages (Thai / English)

The port can show the game in Thai. Choose the language on the web start page (เล่นภาษาไทย / Play in English;
the choice is remembered), or natively from the picker shown on first start; `--lang th` / `--lang en` override it.

- Thai text is stored as single-byte TIS-620, which the engine passes through unchanged. `src/thai.c` hooks the
  text renderer's glyph call (`0x448f4d`) and draws Thai characters from `fonts/Kanit-Bold.ttf` (SIL Open Font
  License, see `fonts/OFL.txt`) with `third_src/stb_truetype.h`. Each glyph is coloured with the game font's own
  gradient, and vowel and tone marks stack over the previous letter.
- Translated files form an overlay (`lang/th/`) read before the game's own `strings.ini` and `Text/*.txt`.
  The translations are derived from the game's text, so they are not in this repository. Write them in
  `lang/th_texts.py` (UTF-8 tables `STRINGS_INI` and `TEXTS`) and run `python lang/make_th.py` to build `lang/th/`.

## Blood colour

The game shows green blood unless its registry value `Blood` is `1`; it has no menu option for it. The web start
page has a green/red choice (remembered in the browser), and the native build takes `--blood red` (or
`PORT_BLOOD=red`). In an online game every player uses the host's choice, which travels in the boot package:
blood effects are game units, so every client must spawn the same ones.

## Online co-op (up to 4 players)

The original game is single-player. This port adds online co-op for the web build. Every player runs the whole
game in their own browser at full quality; only the players' input travels between them (lockstep).

- **In the engine** (`src/coop.c`). The engine already keeps four player objects, each with a hero ("flagman")
  and a `Control(input*)` method that it calls every frame. Guests get their own hero, spawned next to the host's,
  and their own input state fed into that call. Each hero gets a coloured label and a health bar. Guest heroes
  respawn about 3 s after dying. Enemy health scales with the number of players: ×1.75, ×2.5 and ×3.25 for 2, 3
  and 4 players.
- **Aliens hunt every player.** The engine's target search only ever looks at player 1's hero for the aliens.
  With guests present the port runs it once per player and keeps the nearest target, so aliens attack whoever
  is closest, guests included.
- **Sounds from your own camera.** Every client plays every sound the game makes, at the same moment. The
  engine sets a world sound's volume and stereo pan from its offset to the camera, which while the game updates
  is the host's on every client. The engine's sound handling feeds back into the game (the queue slot a sound
  request gets is kept by units, and the channel a sound gets depends on its volume and pan), so on a guest's
  client it runs unchanged: the port works each request out again from the guest's camera
  (`host_play_sound_at`), and when the engine plays it (`host_play_channel`) the DirectSound shim mixes that
  buffer at the guest's volume and pan; the game still reads its own values. A sound the engine left out because
  the host was too far away is played by the shim on its own (`dsound_play_own`), where the game never sees it.
  The shim's sound buffer objects come from a fixed pool rather than the game's heap, so how many sounds a
  client plays never changes the game's memory.
- **Doors, switches and pickups work for every player.** The level scripts give each world object type a
  function (`F<type>_<event>`: a door, a switch, a medkit, an ammo box, a weapon...) that the engine calls for
  the object, and those functions only check the host's hero, `Flagman(0)`: on its own a guest could not open a
  door, flip a switch or pick anything up. The port wraps the engine's script call (0x40F430) and `GetFlagman`
  (0x40E620): while the function for an object runs, `Flagman(0)` is the living player hero nearest to that
  object, so doors open for anyone near them and items go to whoever reaches them. The players' own heroes, the
  drone (it follows the host) and the gun turret (it moves the host's armour into the team's inventory) are left
  to the host. Money, lives, dynamite and implants are the team's, as in the game (money is saved to the host's
  account); weapons, ammo, health and armour go to the player who picks them up. The level's own main script,
  including reaching the exit, still follows the host.
- **Lockstep** (`src/netplay.c`). The engine is deterministic given its input; it even ships a demo recorder
  that stores only the game time and the input. So the host plays normally and, after each frame's message pump,
  packs that frame's input into a small bundle: the host's own input block, each guest's latest input (cursor in
  world coordinates, key presses) and any join/leave events. Bundles go to the server, which relays them to the
  guests and keeps a log. A guest simulates frame N only once it has bundle N, overwriting its own input with the
  host's, so every client computes the same game. A guest who joins later boots from the host's starting save
  files and replays the log at full speed, without drawing, until it catches up.
- **What keeps the clients identical.**
  - `timeGetTime()` and the calendar time follow the frame number. The engine seeds `rand()` from the clock at
    each map load.
  - Sound buffer positions and status, as the game sees them, advance with the game clock instead of the audio
    device.
  - The game no longer pauses on focus loss.
  - Drawing feeds back into the game: the engine's software depth buffer and effects updated while drawn. So
    every client runs the host's view through the engine (a guest without showing it). A guest then draws its own
    camera in a pass whose guest memory writes are undone afterwards (page-level copy-on-write).
  - Every 60th frame the host puts a checksum of the game state into the bundle; a guest that computes a
    different value reports a desync.
  - The account inventory overlay (`src/profile.c`) on a guest holds the host's inventory read-only, but it still
    takes the game's own writes (money and ammo at a level's end, the host's shop purchases): the next level equips
    the host's hero from those values on every client. (Ignoring them made every online game go out of sync at the
    start of the second level.)
- **Resync.** A guest that goes out of sync rejoins on its own: it reloads, gets the boot package again and
    replays the host's game from its start, fast and muted, which brings it back to the same state. If it goes out
    of sync again at the same frame, replaying can't help, so it stops trying and says so. The server saves each
    desync (`server/data/desync/`: the boot package and every input bundle, the 20 newest), and
    `python tools/replay_desync.py server/data/desync/<name>.boot.json` replays it in the native build as that
    player, so a desync found online can be debugged here. `PORT_PROFILE_RO=1` (with `PORT_PROFILE`) runs a native
    test with a guest's read-only inventory.
- **Own camera and HUD.** Each client draws its own player's camera. A guest sees the game's own status bar with
  their own values: inside the guest's render pass, whose writes are undone afterwards, the port sets the bar's
  sprites the way the level script's `DrawStateBar` (`Maps/common_statebar.lgc`) would for the guest's hero
  (health and ammo text through the game's own text action, ammo bars, which weapons show, the selected weapon
  pushed out, the armour picture and its hit points). While dead, health reads 0, the weapon column is hidden
  and a small respawn countdown is drawn. The top bar (score, lives, items) is shared by the team. The script only
  makes the armour picture while the host wears armour, so a guest whose host has none sees no armour icon.
  The earlier design, the bar's personal parts hidden and the guest's health, weapon and ammo drawn by the port
  (weapon names from `strings.ini` in the chosen language), is still there: add `&hud=port` to the guest's game
  URL, or `PORT_GUEST_HUD=port` natively.
  The engine stores the "current weapon" in the hero type, which all four heroes share, so on its own only one
  player could switch weapons and ammo pickups could land in the wrong slot. The port points it at each hero's
  own weapon whenever the engine acts for that hero (its `Control` call and its `Action` method), then restores
  the host's.
- **Server** (`server/server.js`, Node 22.13 or later, SQLite via `node:sqlite`).
  - Accounts: scrypt-hashed passwords, session tokens, match history.
  - Lobby: online players and a server browser of running games (max 4 players).
- **Start at a level.** The lobby's "Host a game" form can start the game straight in a level of the original
  campaign, either expansion ("Fight for Life", "Experiment") or survival, at a chosen difficulty, skipping the logo
  and the menus; "Play solo" does the same alone. The list and the mission names (English or Thai) come from the
  install (`server/levels.js`; the expansions' ending scenes are left out). The game takes it as
  `--start <mode>:<level>:<difficulty>` (also `PORT_START`): `src/main.c` sets the registry values the main menu
  would (game type, level, difficulty) and `src/kernel32.c` hands the game that level's map and script when it asks
  for its first map, `maps\logo.map`. The room keeps the choice, so every player's game starts the same way. After
  that level the game goes on as usual (shop, next level).
- **Leaving.** The game page's Exit button (bottom right) asks first, then: solo, it writes the saves and the
  account's inventory and goes back to the lobby; a host's "Close server" ends the game for every player at
  once; a guest's "Leave game" goes back to the lobby while the host's game drops that hero and goes on.
  Progress inside the current level is not kept, as when quitting the original game.
  - Inventory: each account's money, weapons, ammo and items, and the web shop (see below).
  - Relay: each room's boot package and input log, relayed to guests over WebSocket. All traffic goes through
    the server, so NAT and firewalls don't matter. Bandwidth is about 5 KB/s per player.
  - Hosting: it also serves a page to pick the game (`/`), the lobby (`/lobby`) and the web build (`/play/`), which
    every player runs. With `--as2 <folder>` it also serves an Alien Shooter 2 web build's output folder at `/as2/`.

```bash
cd server && npm install
node server.js --port 8080
```

Open http://localhost:8080/lobby, register, then either **Create and play** (you host) or **Join** a game in the
browser. **Play solo** opens the normal single-player game. The database is `server/data/lobby.sqlite`.

Limits:
- Everyone plays the host's language, from the host's save files (a guest's own saves are untouched).
- A guest sees its own actions after one round trip to the host (the host is authoritative for input order).
- A late joiner replays the whole session so far; that takes longer the longer the session has run.
- Background tabs get no animation frames, so an online game runs from a worker timer while its tab is in the
  background. Browsers may still slow such a tab down.
- The script logic still treats the host as the main player. Game over, the shop and saves follow the host.
  Each guest hero starts every life with the pistol only; the shop and the inventory carried between levels
  are the host's. Score and lives in the top bar are shared.
- When the host dies, the game's own "nuke" death effect can also kill guests standing nearby.

Tested:
- natively, the same session run several ways produces identical game states at every checkpoint (unit
  positions and flags, RNG, game clock, heap use): twice in a row, drawing another player's camera, and
  skipping drawing on every third frame;
- natively, a recorded host session with three bot guests replayed as a guest (players 2-4, each drawing its
  own view): zero desyncs over 3,100 frames;
- in the browser (two tabs, host and guest on different origins): hosting, joining mid-level, catching up,
  the guest's hero and input round trip, the guest's own camera and HUD, the host running in a background tab,
  no desync reported;
- natively with bot guests: level transitions, host death and rebirth, guest death and respawn, game over,
  a 10-minute session (from before the lockstep change).

Native test switches:
- `PORT_COOP_TEST=<frame>,<n>` adds `n` bot players after that frame.
- `PORT_COOP_SPLIT=1` shows all players' views in a 2×2 grid in the native window.
- `PORT_NET_TEST=1` runs with the online clock and logs a state checksum every 60 frames;
  `PORT_NET_RECORD=file` also writes the input bundles, `PORT_NET_VIEW=<slot>` draws that player's view,
  `PORT_NET_SKIP=<n>` skips drawing every n-th frame.
- `PORT_NET_REPLAY=file PORT_NET_VIEW=<slot>` runs as that guest from recorded bundles and reports desyncs.
- `PORT_TEST_SCRIPT="frame:cmd:args;…"` scripts events (`tp:P:x,y`, `kill:P`, `join:S`, `leave:S`,
  `give:P:slot` gives a weapon with ammo, `gkey:S:char` presses a key for guest S, `spawn:P:nvid` creates a
  monster next to player P, `weapons`, `enemies`, `units` and `time` log state).
- `PORT_TEST_WATCH=a,b` logs the input state for frames a–b.
- `PORT_PROFILE='{"money":..,"weapons":[..],"ammo":[..],"items":[..]}'` plays with that account inventory;
  `PORT_TEST_LOADOUT="weapon bits,armour,ammo0,...,ammo9"` gives online test bots that loadout.

## Account inventory and web shop

Signed in through the lobby, a player's money, weapons, ammo and items belong to their account:

- **In the game** (`src/profile.c`). The game keeps its inventory in registry keys (`PlayerMoney`,
  `PlayerWeapon0-9`, `PlayerAmmo0-9`, `PlayerItem0-11`) that every level start reads and every level end and the
  shop write. While signed in, those keys come from the account instead, and the page syncs them with the server
  whenever the game saves them. The main menu's New Game and Load reset or copy these keys; those writes are
  ignored, because the inventory belongs to the account, not to a save slot. Progress (level, score) still
  follows the save slots.
- **Web shop** (`/inventory`, `server/inventory.js`). Buy weapons, ammo packs, armour, equipment and implants by
  the game's own shop rules: one armour at a time with the old one traded in, up to 5 lives and 3 of each
  implant, ammo up to what each weapon holds. As in the game's shop, only what was bought since you last played
  can be sold back. Prices, names (English or Thai) and ammo pack sizes are read from your game install when the
  server starts (`--data`, default `../..`). How much ammo each weapon holds is reported by the game. When the
  game syncs, the server applies the game's changes on top of the stored inventory, so web purchases made in the
  meantime are kept. Purchases reach a running game at its next level or shop.
  Each card shows the game's own picture of the weapon, ammo or item. `server/vidicons.js` decodes them from your
  install's `Vid/*.vid` sprites at server start (the shop's weapon icons in `weapon00.vid`, the pickups' sprites for
  ammo and items) and serves them as PNG at `/icons/<name>.png`; nothing is stored in the repo.
- **Online.** Your solo games and the games you host use and save to your inventory. In someone else's game you
  bring your weapons, ammo and armour: they travel in your join event, so every player's game equips your hero
  the same way, on every respawn, and nothing is taken from your account. Guests play with the host's inventory
  values for the host's hero, as they were when the host's game started.
- The server trusts what the player's own game reports; this is a hobby project, not an anti-cheat design.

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

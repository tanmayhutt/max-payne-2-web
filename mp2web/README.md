# Max Payne 2 in the browser (personal port)

Static x86-to-C translation of the original game's programs, to be compiled to WebAssembly, with replacements
for the Windows services the game uses (Direct3D 8 to WebGL 2, DirectSound, input, files).

## Rules for this project

- **The game stays exactly as it is.** The original files are only read. `game/` holds untouched copies of the
  programs taken from the zip; nothing here patches, edits or rewrites them. All behaviour comes from running the
  game's own code, translated.
- **Saves work the way maxpayne.cc does them.** The game's own save/load code runs unchanged. Its file calls go
  to our file layer, which keeps the save folder in the browser's private storage (OPFS, a `save/` folder), with
  writes done by a worker behind the game. Game data is read from a `game/` folder in the same storage.
- Local and personal: the game files are not to be hosted publicly.

## Layout

Translator and tools (`tools/`):

- `pe.py`: loads the game's EXE and DLLs into one fixed address space.
- `survey.py`: census of the machine code (`.venv/bin/python tools/survey.py game`).
- `lift.py`: the translator. `--modules a.dll,b.dll` limits it to some modules.
- `build_native.py`, `build_web.py`: compile the translated C with the host layer, for this machine or for the browser.
- `serve.py`: local server for the browser build.
- `img.py`: find, dump or disassemble parts of the loaded game image. `compose.py`: turn a dumped frame into a PNG.
- `stub.py`: add a placeholder for a Windows function.

Host layer (`host/`), the replacements for what the game expects from Windows:

- `rt.h`, `rt.c`, `mmx.h`: runtime the translated code runs on (memory, x87 and MMX helpers, call dispatch).
- `win32.c`, `win32.h`: the Windows functions. `files.c`: files and registry. `threads.c`: threads, locks, events.
- `window.c`, `dinput.c`: window messages and DirectInput.
- `d3d8.c`, `d3d8dev.c`, `d3d8res.c`, `d3d8.h`: Direct3D 8 objects, device state and resources.
- `d3d8gl.c`: drawing through SDL3 and OpenGL, kept to the WebGL 2 subset.
- `dsound.c`: DirectSound and the mixer.
- `main.c`: native launcher. `web.c`: browser launcher.

Other:

- `web/index.html`: the page of the browser build.
- `tests/t_crt.c`, `tests/t_mmx.c`: check translated functions against this machine's C library.
- `build.sh`, `run.sh`, `newgame.env`: native build, build and run, scripted start of a new game.
- `requirements.txt`: Python packages the tools need.

Not in the repository (ignored): `game/` (the game's programs), `gamedata/` (the game folder, read-only by design),
`userdata/` (everything the game writes), `out/` (generated C and builds, can be deleted and regenerated).

## Commands

The Python environment does not survive being moved to another folder. Recreate it with:

    uv venv .venv && uv pip install --python .venv/bin/python -r requirements.txt

Translate and test the C runtime (about 10 seconds):

    .venv/bin/python tools/lift.py game out/crt --modules msvcr71.dll
    .venv/bin/python tools/build_native.py out/crt tests/t_crt.c out/t_crt && ./out/t_crt

Translate the whole game (about a minute; 240 C files):

    .venv/bin/python tools/lift.py game out/full

Rebuild what changed and run the native build of the game (first build takes about a minute):

    ./run.sh
    MP2_TRACE=1 ./out/mp2      # log every Windows call

## Status

- Translator covers the integer instruction set, x87 floating point, string operations and jump tables.
- C runtime test: 1045 of 1045 checks pass (strings, memory, 64-bit integers, qsort with callbacks, x87 maths).
- Whole game: 98.6% of 2.1 million instructions translate. The rest is MMX/SSE/3DNow (mostly the Bink video
  library and optional fast paths) and bytes that are data, not code.
- Whole game compiles and links natively. All 22 DLLs the EXE imports start. The EXE creates its window, loads
  the Direct3D driver plug-in and creates the Direct3D device (1024x768, hardware T&L).
- The intro video (`movies/startup.bik`) plays at real speed, decoded by the game's own Bink library on its own
  thread. A dumped frame shows the right picture. After it the game sets up input and loads its menu data.
- Threads, locks, events and waits are real (`host/threads.c`). One game thread runs at a time.
- Files and registry work: reads come from `gamedata/` (untouched), writes go to `userdata/`. The registry is
  kept in `userdata/registry.txt`.
- The game starts with its own `-nodialog` switch. The video settings its launcher would save are seeded.
- MMX is translated and tested (`tests/t_mmx.c`). Only the Bink library is told the CPU has it.
- Drawing works in the native build (`host/d3d8gl.c`, SDL3 and OpenGL kept to the WebGL 2 subset): intro, menu,
  New Game and the first level show correctly. Mouse and keyboard reach the game through DirectInput.
- Sound works (`host/dsound.c`): DirectSound buffers, 3D positions and a mixer that plays through SDL audio.
  `MP2_SNDLOG=1` logs every sound call and the output level, `MP2_SNDDUMP=<file>` records the mixed output.
  `MP2_GLERR=1` reports draws that GL refuses, `MP2_PROBE=x,y,secs` lists each draw that changes one pixel in the first frame after `secs` seconds.
  With a save present, `MP2_INPUT=950:106:280320` picks "Resume Game" on the main menu.
- Sound in videos works (the Bink library finds DirectSound by name). Clip plane 0 works.
- Not done yet: EAX effects, keyboard in menus, clip planes beyond the first, vertex blending, C++ exceptions.

Commands: `./build.sh` compiles, `./run.sh` compiles and runs (the game runs until stopped).

## Browser build

Needs Emscripten (`brew install emscripten`).

    python3 tools/build_web.py     # compile to out/web/ (about two minutes the first time)
    python3 tools/serve.py         # then open http://127.0.0.1:8642/

The page copies the game folder once into the browser's private storage (OPFS `game/`), either from a folder you
pick or from the local server. The copy from a server can be repeated after a failure: files that are already complete are skipped.

When the server's `gamedata/files.json` lists sizes, a hosted page does not wait for the whole copy: it loads the small
files (13 MB), starts the game, and the game reads the large files from the server piece by piece while the page saves
them in the background. Locally `?stream=1` does the same and `?nosave=1` skips the saving. The first click on the game
goes fullscreen (`?window=1` keeps it in the page); F2 shows the log. Saves and settings go to OPFS `save/`. The server listens on this computer only.
`?autostart=1` starts at once, `?nolock=1` leaves the mouse free, and any `MP2_*` debugging variable can be given
as a URL parameter. Checked in a Chromium browser: intro video, menu, New Game, comic panels and the first level
run, the keyboard moves Max, quick save writes the game's own save file to OPFS, and sound plays (intro video, menu music
and in-game sound). "Resume Game" loads the save after a page reload.

How it fits a browser: guest addresses are the page's own memory addresses (the host's data sits above
0xC0000000). The game runs on its own thread. Drawing and input run on the page's main thread, and `host/web.c`
hands the game's drawing calls over one at a time.

Debugging aids: `MP2_TRACE=1` logs every Windows and Direct3D call. `MP2_WATCH=<return address>` and
`MP2_WATCH_TARGET=<function address>` report one call site or callee with the text its arguments point at.
`MP2_DUMP=<frame>` writes that frame's textured quads to `out/dump/`, and `tools/compose.py` turns them into a
PNG. `MP2_SHOT_SECS=<seconds>,...` saves screenshots to `out/`. `. ./newgame.env; ./out/mp2` starts a new game by
scripted mouse clicks. `MP2_ARGS` replaces the game's command-line switches. `tools/stub.py name:args:result` adds a placeholder.

The repository holds only the translator and host code. Game files, and everything generated from them
(`game/`, `gamedata/`, `out/`, `userdata/`), are ignored and must never be committed.

# Max Payne 2 Web

A personal port of Max Payne 2 to the browser. The game's own programs are translated from x86 to C and compiled
to WebAssembly. Small replacements stand in for the Windows services the game uses: Direct3D 8 on WebGL 2,
DirectSound, DirectInput, files and the registry. It is a port of the original game, not a rewrite.

## What is here

- `mp2web/tools/`: the translator and build scripts.
- `mp2web/host/`: the host layer the translated game runs on.
- `mp2web/web/`: the page of the browser build.
- `mp2web/tests/`: tests of translated code.

Details, commands and current status are in [mp2web/README.md](mp2web/README.md).

## What is not here

The game is not in this repository and must never be added: no game files, no translated game code, no builds.
You need your own copy of the game to build or run anything. The ignore rules keep `game/`, `gamedata/`,
`userdata/` and `out/` out of Git.

## Quick start

    cd mp2web
    uv venv .venv && uv pip install --python .venv/bin/python -r requirements.txt
    .venv/bin/python tools/lift.py game out/full    # translate the game (about a minute)
    ./run.sh                                         # native build and run
    python3 tools/build_web.py && python3 tools/serve.py   # browser build at http://127.0.0.1:8642/

Needs macOS with SDL3 (`brew install sdl3 pkg-config`) and, for the browser build, Emscripten (`brew install emscripten`).

## Working rules

- The original game files are only read, never changed.
- Saves use the game's own save and load code. In the browser they live in the page's private storage.
- A built copy contains the game's code. Keep any hosted copy private.

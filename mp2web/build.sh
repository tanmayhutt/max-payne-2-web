#!/bin/sh
# Compile the translated game and the host layer into out/mp2.
cd "$(dirname "$0")" && .venv/bin/python tools/build_native.py out/full host/main.c out/mp2 host/win32.c host/files.c host/d3d8.c host/d3d8dev.c host/d3d8res.c host/window.c host/threads.c host/dinput.c host/dsound.c host/d3d8gl.c $(pkg-config --cflags --libs sdl3) -framework OpenGL

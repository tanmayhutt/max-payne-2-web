#!/bin/sh
# Build, then run the game natively. It runs until stopped (Ctrl-C).
cd "$(dirname "$0")" && ./build.sh && ./out/mp2 "$@"

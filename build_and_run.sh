#!/bin/bash
cd "$(dirname "$0")"
mkdir -p build
cd build
cmake ..
make -j$(nproc)
./raylib-game-template/raylib-game-template
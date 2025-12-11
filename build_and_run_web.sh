#!/bin/bash
cd "$(dirname "$0")"
mkdir -p build-web
cd build-web
emcmake cmake .. -DPLATFORM=Web
emmake make -j$(nproc)
echo "Starting server at http://localhost:8080"
cd raylib-game-template
python3 -m http.server 8080

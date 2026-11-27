#!/bin/sh
# Build a static binary. Ubuntu/Debian needs: apt install -y g++ libssl-dev
set -e
cd "$(dirname "$0")"
g++ -std=c++17 -O3 -Wall -Wextra -pthread node/vrelay.cpp -o vrelay \
    -static -lssl -lcrypto -lpthread -ldl
strip vrelay
echo "built: $(pwd)/vrelay"

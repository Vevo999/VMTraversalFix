#!/bin/sh
# Builds VMTraversalFix.asi with MinGW-w64 (Linux, WSL or MSYS2).
# Debian/Ubuntu: sudo apt install g++-mingw-w64-x86-64
set -e
mkdir -p build
x86_64-w64-mingw32-g++ -O2 -std=c++17 -shared -static -s \
  -o build/VMTraversalFix.asi src/VMTraversalFix.cpp
cp config/VMTraversalFix.ini build/
echo "OK: build/VMTraversalFix.asi"

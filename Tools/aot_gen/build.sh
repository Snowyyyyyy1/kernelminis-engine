#!/bin/sh
# Build the aot_gen tool from the macOS slice of the VMM library.
# [PROTOCOL]: Update this header on change, then check CLAUDE.md
set -eu
cd "$(dirname "$0")/../.."
OUT=${1:-build/aot_gen}
clang -O1 -target arm64-apple-macos14.0 -IVMM/include/CSwiptermKit -o "$OUT" Tools/aot_gen/aot_gen.c \
    build/macosx/libvmm.a -larchive -lz -framework CoreFoundation
echo "$OUT"

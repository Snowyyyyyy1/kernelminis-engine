#!/bin/sh
# Generate build/generated/aot_*.inc from recordings, then force the next library build to reassemble
# cpu_fast_arm64.S (the Go builder does not see generated includes that did not exist at the last build).
#
#   Tools/aot_gen/apply.sh <record>...
#
# After this run: PATH=<go>/bin:$PATH go run ./internal/cmd/build_libswipterm
# [PROTOCOL]: Update this header on change, then check CLAUDE.md
set -eu
cd "$(dirname "$0")/../.."
[ "$#" -ge 1 ] || { echo "usage: $0 <record>..." >&2; exit 2; }
Tools/aot_gen/build.sh build/aot_gen >/dev/null
mkdir -p build/generated
build/aot_gen build/generated "$@"
for platform in macosx iphoneos iphonesimulator; do
    rm -f "build/$platform/VMM/cpu/cpu_fast_arm64.S.o" "build/$platform/VMM/cpu/cpu_fast_arm64.S.sha256"
done

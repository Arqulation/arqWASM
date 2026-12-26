#!/bin/sh
# w4ref.sh <wasm4 checkout> <output>: builds tests/w4ref.c with the native runtime of github.com/aduros/wasm4
# and its wasm3 submodule. Integers wrap round and floats aren't joined, as in this core.
set -e
here=$(cd "$(dirname "$0")" && pwd)
native=$1/runtimes/native
${CC:-gcc} -O2 -std=gnu11 -w -fwrapv -ffp-contract=off -I"$here" -I"$native/src" -I"$native/vendor/wasm3/source" "$here/w4ref.c" \
	"$native/src/apu.c" "$native/src/framebuffer.c" "$native/src/runtime.c" "$native/src/util.c" "$native/src/backend/wasm_wasm3.c" \
	"$native"/vendor/wasm3/source/*.c -lm -o "$2"

#!/bin/sh
# w4ref.sh <wasm4 checkout> <folder>: builds w4ref and w4calls there, with the native runtime of
# github.com/aduros/wasm4 and its wasm3 submodule. Integers wrap round and floats aren't joined, as in this core.
set -e
here=$(cd "$(dirname "$0")" && pwd)
native=$1/runtimes/native
flags="-O2 -std=gnu11 -w -fwrapv -ffp-contract=off -I$here -I$native/src -DEXACT_POWF -include w4input.h"
${CC:-gcc} $flags -I"$native/vendor/wasm3/source" "$here/w4ref.c" "$native/src/apu.c" "$native/src/framebuffer.c" "$native/src/runtime.c" \
	"$native/src/util.c" "$native/src/backend/wasm_wasm3.c" "$native"/vendor/wasm3/source/*.c -lm -o "$2/w4ref"
${CC:-gcc} $flags -I"$here/../src" "$here/w4calls.c" "$native/src/apu.c" "$native/src/framebuffer.c" "$native/src/util.c" "$here"/../src/w4/*.c \
	"$here"/../src/wasm/*.c -lm -o "$2/w4calls"

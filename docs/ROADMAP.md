# arqWASM roadmap

Where the core stands, what comes next, and what was decided and why.

## Where it stands (2026-12-26)

The skeleton: the libretro core, the app, the build for x86-64, AArch64 and ARMv7, and the console's
memory, picture, pads, mouse, save memory and save states. A game loads (.wasm, or in a .zip or .7z,
with patches) but none of it runs: there is no WebAssembly engine, no drawing calls and no sound.

The addresses, power-on values and bits in `src/w4/w4.h` are from general knowledge. **None has been
checked against the documentation yet.**

## Milestones

1. **The engine** (`src/wasm/`, knowing nothing of WASM-4).
   - Decoder and validator first; nothing runs that hasn't validated. Every size, count and index is
     checked, and the memory a module can ask for is limited.
   - A trap (bad access, division by zero, full stack, too many instructions in a frame) stops the
     game with a message and never the frontend.
   - The specification's tests for the features used, and a fuzzer over damaged modules under the
     sanitizers.
2. **The console**: drawing calls, tone, diskr and diskw, trace, start and update. All 67 games start
   and play.
3. **Against the reference runtime**: the same inputs to both, every picture and sample compared.
4. **States exact**: memory, globals, tables, dropped segments and sound. Run-ahead, rewind and netplay.
   NaNs get one fixed bit pattern, so x86-64 and ARM agree; x86-64, AArch64 and ARMv7 give the same
   hashes over all games.
5. **RetroAchievements**: console 72; its map is the 64 KB as they are (rcheevos' consoleinfo.c), which
   the core gives as its system RAM. To check: the hash, in the app and in RetroArch.
6. **Speed** on the RK3566: measure the interpreter first. A recompiler only if games need it, laid out
   like arqGBA's.

Before a GitHub repository: the nightly and release workflows and an icon.

## What the games use

Read from the 67 files, without running them:

- One imported memory of one page in every game (2 give no maximum), and none of their own.
- All have update, 50 start, 22 _initialize, 8 _start, and 8 a start section. The order these run in is
  to be taken from the reference.
- Beyond WebAssembly 1.0: the saturating conversions, memory.copy and memory.fill. No vectors, no threads.
- 50 use floating-point arithmetic. 25 call through a table.
- 54 import tone, 28 diskw, 27 diskr, 4 textUtf16, and 7 tracef, whose arguments are in memory.

## Decisions

- No fused multiply-add anywhere in the build (`-ffp-contract=off`): ARM would use it and x86-64 can't.
- Options begin with `arq_wasm_`. The right stick moves the mouse, R and L click.
- The core's states begin with a version, and one that doesn't fit is refused with nothing changed.

## Open

- The engine: our own or an existing one. Whether the reference runtime may be read or ported, its
  font included. What may be downloaded. (Asked 2026-12-26.)
- The save file: 1024 bytes now. A game is also told how many bytes it saved, so the length has to be
  kept somewhere: to be settled with the reference's own format.

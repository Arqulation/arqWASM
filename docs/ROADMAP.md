# arqWASM roadmap

Where the core stands, what comes next, and what was decided and why.

## Where it stands (2026-12-27)

- **Engine** (`src/wasm/`): written from the W3C's specification, WebAssembly 2.0 without vectors. Of the
  specification's tests as they were for 2.0, 24205 pass. The 22 that don't need two modules sharing a
  memory or table, or are constants that 3.0 allows and 2.0 didn't, which are taken on purpose.
  7 million damaged modules under the sanitizers found nothing after the first fault was mended.
- **Console** (`src/w4/`): everything the documentation has, but netplay's byte.
- **Against the native runtime**: random calls (tests/w4calls.c) give the same dots and samples, 8.6 million
  drawing calls and 518,000 tones. The library's 67 games give the same picture and sound in every frame
  compared, on two sets of made-up input: a minute each, and 5 to 20 seconds for the slowest.
- **ARM**: the 67 games give the same on AArch64 and ARMv7, with a state saved and loaded at every frame or not.
  Without states, checked again on 2026-12-27 with the present engine (900 frames each).
- **Recompiler** (`src/wasm/jit.c`, `inline.c`, `better.c`, and a `backend.c` in each of `a64`, `x64` and `a32`):
  AArch64, x86-64 with SSE4.1, and 32-bit ARM with NEON. On all three the specification's tests end as they do
  interpreted, and damaged modules gave the same results, traps, fuel, memory and states both ways (600,000 on
  AArch64, a million on x86-64). The 67 games have the same memory, globals, fuel and sound after every frame,
  compiled and interpreted.
- **Speed** on a Cortex-A55 (RK3566), 900 frames: 66 of the 67 games average under 14 ms compiled; interpreted, 57
  average under 16.7. What still takes longer than 16.7 ms there:
  - One game averages 26 ms: 5 for most frames and about 235 for every tenth, where it does all its work. The
    same code made by wasm2c and GCC -O3 takes 41 on average and 413 at most. Chrome's engine takes 18 to 27 ms for
    that frame on a Ryzen 7 8745H.
  - One averages 8 ms, but its first 30 frames take 26 to 28: sines by long division. By GCC -O3 they take 22.
  - One averages 13 to 14 ms, and some of its frames go over by a few ms; how many differs from run to run.
  - Three have a few such frames, or one as play starts (61 ms in the longest).
- **Speed elsewhere**, 900 frames: on a Core i7-10510U the 67 games' averages add up to 26 ms compiled and 156
  interpreted, and in 32 bits on a Retroid Pocket Classic to 37 and 209. Only the first game above has frames
  over 16.7 ms compiled on both, and one other has a single one in 32 bits.
- **Compiling** happens at load, before the first frame: on the RK3566 half the games take under 31 ms and the
  largest 162. No one part of it stands out.
- **Rewind, run-ahead and netplay** (`tests/rolltest.c`): through the libretro core, all 67 games on made-up
  input, 600 frames each (150 for the six heaviest). Going back and on again, frames run ahead in one core
  and in two, and two cores that guess each other's input wrong and go back: every frame that counts has
  the picture, sound and state of a plain run. One of the two cores was compiled and the other interpreted
  on AArch64, and AArch64 and x86-64 give the same hashes, states included. A core that forgets the mouse
  when it loads a state fails in every game.
- **RetroArch and the app** with the present recompiler, on a Pi 5 without a display or sound: four games ran in
  both. RetroArch's run-ahead (one core and two) and rewind buffer were on without trouble; nothing was rewound.
  Its netplay between two copies on one computer joined and ran 3000 frames in three games, without input;
  RetroArch's log had no fault, but may not tell of one.
- **Frontends**: the 67 games replay the same from a state through the libretro core (AArch64). Three were
  run in RetroArch and in the app, without a display.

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

- 2026-12-26: our own engine, from the specification. The reference runtime may be read closely and
  ported with its ISC notice (`src/w4/LICENSE.wasm4`): its drawing, its sound, and its font as it is.
  Downloads: WASM-4, the WebAssembly specification, its test suite, and WABT, kept outside the repository.
- The native runtime is what this is compared with, since its sound is in whole samples and it runs without
  a browser.
- No fused multiply-add anywhere in the build (`-ffp-contract=off`): ARM would use it and x86-64 can't.
- A NaN that arithmetic makes is always 0x7fc00000 (or its double), as computers differ in its sign.
- A game may make 100 million loops round and calls a frame. Past that it is stopped, with a message.
- Options begin with `arq_wasm_`. The right stick moves the mouse, R and L click. Until the mouse is first
  used, games are told it is off the screen (0x7fff), as on the console.
- The save file is the reference core's: two bytes of length, then the 1024.
- States begin with a version. One that doesn't fit the game, or has numbers the console can't have, is
  refused with nothing changed.
- 2026-12-26: sprites that reach past the memory's end draw as blank there, as in browsers. A recompiler
  is next, for AArch64 first and laid out like arqGBA's; the interpreter stays for other computers and as
  the check on it.

## Where this differs from the native runtime, on purpose

- A sprite or text that reaches past the memory's end draws colour 0 there, as in browsers. The native
  runtime ends the program.
- Sprites of no width don't crash it. Lines and ovals of absurd sizes count against the frame's limit.
- Noise at notes so high that the runtime would never come back from them.

## Where the two official runtimes differ

The native one is followed (2026-12-26).

- The first frame: native keeps what start() drew, browsers clear it before the first update().
- Noise: native's generator has 16 bits. In browsers it has 32, by accident of JavaScript, so the
  noise is another sequence.
- Lines: browsers halve the starting error without rounding, which can move dots of some lines by one.
- Browsers mix in floating point, so their samples have more than 16 bits.

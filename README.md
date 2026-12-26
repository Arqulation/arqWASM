# arqWASM

An emulator of WASM-4, a fantasy console whose games are small WebAssembly programs, for ARM and x86
handhelds: a libretro core and a standalone app. **It is in development and doesn't run games yet.**
What is planned, and where it stands, is in [docs/ROADMAP.md](docs/ROADMAP.md).

## Building

    git submodule update --init
    cmake -B build && cmake --build build
    build/w4test

This makes `build/arq_wasm_libretro.so`. `-DARQ_WASM_APP=ON` builds the app too, with SDL2. For ARM,
see Arqulators' docs/BUILDING.md.

## License

GPL-2.0-or-later (LICENSE). Arqulators' README lists the third-party parts and their licenses.

cmake_minimum_required(VERSION 3.13)
project(arqWASM C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# (No fused multiply-add: ARM compilers would use it and x86-64 can't, and games' floats must come out the same)
add_compile_options(-Wall -Wextra -Wno-unused-parameter -ffp-contract=off)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^arm" AND NOT CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
	include(CheckCSourceCompiles)
	check_c_source_compiles("#if !defined(__ARM_ARCH) || __ARM_ARCH < 7 || __ARM_ARCH_PROFILE == 'M'
#error not ARMv7-A or later
#endif
int main(void) { return 0; }" ARQ_WASM_THUMB2)
	# Thumb-2's smaller machine code improves i-cache locality and cuts the binary's size
	if(ARQ_WASM_THUMB2)
		add_compile_options(-mthumb)
		add_link_options(-mthumb)
	endif()
endif()

# Arqulators, from the arqulators submodule (git submodule update --init): libretro.h and the libretro
# core's options, RetroArch's archive reading, and the app.
if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/CMakeLists.txt)
	message(FATAL_ERROR "arqWASM builds with the arqulators submodule: git submodule update --init")
endif()
add_subdirectory(arqulators)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64" AND CMAKE_SIZEOF_VOID_P EQUAL 8)
	set(JIT_SOURCES src/wasm/jit.c src/wasm/inline.c src/wasm/better.c src/wasm/a64/backend.c)
	add_compile_definitions(W4_RECOMPILER)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64" AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND UNIX)
	set(JIT_SOURCES src/wasm/jit.c src/wasm/inline.c src/wasm/better.c src/wasm/x64/backend.c)
	add_compile_definitions(W4_RECOMPILER)
elseif(ARQ_WASM_THUMB2 AND UNIX)
	set(JIT_SOURCES src/wasm/jit.c src/wasm/inline.c src/wasm/better.c src/wasm/a32/backend.c)
	add_compile_definitions(W4_RECOMPILER)
else()
	set(JIT_SOURCES src/wasm/nojit.c)
endif()
add_library(arq_wasm STATIC src/w4/w4.c src/w4/draw.c src/w4/tone.c src/wasm/module.c src/wasm/code.c src/wasm/run.c ${JIT_SOURCES})
target_include_directories(arq_wasm PUBLIC src PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/emit)
target_link_libraries(arq_wasm PUBLIC m)
target_compile_options(arq_wasm PRIVATE -O3 -falign-functions=64)
# (integers that wrap round, for the drawing calls' arithmetic on whatever numbers a game gives)
set_source_files_properties(src/w4/draw.c PROPERTIES COMPILE_OPTIONS -fwrapv)
include(CheckIPOSupported)
check_ipo_supported(RESULT ipo)
if(ipo)
	set_property(TARGET arq_wasm PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()

# The libretro core, with Arqulators' libretro pieces (core options, files) and RetroArch's archive reading
# for games in a .zip or .7z
add_library(arq_wasm_libretro SHARED libretro/libretro.c)
if(ANDROID)
	set_target_properties(arq_wasm_libretro PROPERTIES OUTPUT_NAME arq_wasm_libretro_android)
endif()
target_link_libraries(arq_wasm_libretro arq_wasm arqulators-libretro arqulators-archive ZLIB::ZLIB m)
set_target_properties(arq_wasm_libretro PROPERTIES PREFIX "")
if(APPLE)
	# Apple's linker has no version script; it exports by name and refuses undefined names by itself
	target_link_options(arq_wasm_libretro PRIVATE -Wl,-exported_symbol,_retro_*)
else()
	target_link_options(arq_wasm_libretro PRIVATE -Wl,--version-script=${ARQULATORS_LINK_SCRIPT} -Wl,--no-undefined)
endif()

# arq_wasm, the standalone app: Arqulators' (arqulators/app) with the core linked in, named by app.cmake
option(ARQ_WASM_APP "Build arq_wasm, the standalone SDL2 app" OFF)
if(ARQ_WASM_APP)
	arqulators_app(arq_wasm-app DESCRIPTOR ${CMAKE_CURRENT_SOURCE_DIR}/app.cmake
		SOURCES libretro/libretro.c app/hooks.c INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/libretro
		LIBS arq_wasm arqulators-libretro)
endif()

# Drives the libretro core like a frontend and checks save states replay exactly
add_executable(coretest tests/coretest.c)
target_include_directories(coretest PRIVATE arqulators/libretro)
target_link_libraries(coretest ZLIB::ZLIB dl)

# Rewind, run-ahead and netplay as frontends do them, through the libretro core
add_executable(rolltest tests/rolltest.c)
target_include_directories(rolltest PRIVATE arqulators/libretro)
target_link_libraries(rolltest dl m)

# Runs a game without a frontend, on made-up input: a line of hashes a frame, pictures, and how long it took
add_executable(w4run tests/w4run.c)
target_link_libraries(w4run arq_wasm)

# The engine against the specification's tests (tests/wasmspec.py says how)
add_executable(wasmspec tests/wasmspec.c)
target_link_libraries(wasmspec arq_wasm m)

# The console's memory, picture and states; needs no game
enable_testing()
add_executable(w4test tests/w4test.c)
target_link_libraries(w4test arq_wasm)
add_test(NAME w4 COMMAND w4test)
add_executable(enginetest tests/enginetest.c)
target_link_libraries(enginetest arq_wasm)
add_test(NAME engine COMMAND enginetest)

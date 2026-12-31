/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "libretro.h"
#include "files.h"
#include "options.h"
#include "patch.h"
#include "w4/w4.h"

#include <file/archive_file.h>
#include <lists/string_list.h>

#include <stdlib.h>
#include <string.h>

static retro_environment_t environ_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_input_poll_t input_poll_cb;
static retro_input_state_t input_state_cb;
static retro_log_printf_t logger;

static struct W4 w4;
static bool loaded, stoppedTold;

// --- The options

static struct retro_core_option_v2_definition optionDefinitions[] = {
#ifdef W4_RECOMPILER
	{ "arq_wasm_cpu_core", "CPU Emulation", NULL,
		"Recompiler: fastest. Interpreter: runs the game one instruction at a time, with the same results and "
		"no generated code; slower, for systems that don't allow generated code.",
		NULL, "system", { { "recompiler", "Recompiler" }, { "interpreter", "Interpreter" }, { NULL, NULL } }, "recompiler" },
#endif
	{ "arq_wasm_stick_speed", "Mouse Speed", NULL,
		"How fast the right stick moves the mouse, in the games that use one. R and L are its left and right buttons.",
		NULL, "input", { { "50", "50%" }, { "75", "75%" }, { "100", "100%" }, { "150", "150%" }, { "200", "200%" }, { NULL, NULL } }, "100" },
	{ NULL, NULL, NULL, NULL, NULL, NULL, { { NULL, NULL } }, NULL },
};

static struct retro_core_option_v2_category categories[] = {
#ifdef W4_RECOMPILER
	{ "system", "System", "How the console is emulated." },
#endif
	{ "input", "Input", "The pads and the mouse." },
	{ NULL, NULL, NULL },
};
static struct retro_core_options_v2 options = { categories, optionDefinitions };

static int mouseSpeed = 100;

static void readOptions(void) {
	optionsRefresh(environ_cb);
	const char* const speed = optionValue(environ_cb, "arq_wasm_stick_speed");
	mouseSpeed = speed && atoi(speed) > 0 ? atoi(speed) : 100;
	const char* const core = optionValue(environ_cb, "arq_wasm_cpu_core");
	w4Interpret(&w4, core && !strcmp(core, "interpreter"));
}

// --- Input

static const struct {
	unsigned id;
	uint8_t button;
	const char* name;
} buttons[] = {
	{ RETRO_DEVICE_ID_JOYPAD_UP, W4_UP, "Up" }, { RETRO_DEVICE_ID_JOYPAD_DOWN, W4_DOWN, "Down" },
	{ RETRO_DEVICE_ID_JOYPAD_LEFT, W4_LEFT, "Left" }, { RETRO_DEVICE_ID_JOYPAD_RIGHT, W4_RIGHT, "Right" },
	{ RETRO_DEVICE_ID_JOYPAD_A, W4_BUTTON_1, "Button 1" }, { RETRO_DEVICE_ID_JOYPAD_B, W4_BUTTON_2, "Button 2" },
};
enum { BUTTONS = sizeof(buttons) / sizeof(*buttons) };

// The mouse as the stick and a mouse move it, in 1/256 dots: in the save states, so a frame run again goes the same way
static struct Mouse {
	int32_t x, y;
	int32_t there;       // there has been one: until then games are told it is off the screen, as on the console
} mouse;

static void giveDescriptors(void) {
	static struct retro_input_descriptor d[W4_PLAYERS * BUTTONS + 5];
	unsigned n = 0;
	for (unsigned port = 0; port < W4_PLAYERS; port++) {
		for (int i = 0; i < BUTTONS; i++) {
			d[n++] = (struct retro_input_descriptor) { port, RETRO_DEVICE_JOYPAD, 0, buttons[i].id, buttons[i].name };
		}
	}
	d[n++] = (struct retro_input_descriptor) { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "Mouse Left Button" };
	d[n++] = (struct retro_input_descriptor) { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "Mouse Right Button" };
	d[n++] = (struct retro_input_descriptor) { 0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X, "Mouse X" };
	d[n++] = (struct retro_input_descriptor) { 0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y, "Mouse Y" };
	d[n] = (struct retro_input_descriptor) { 0 };
	environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, d);
}

// The stick's move for a frame, up to 3 dots: finer near the middle
static int stickMove(unsigned axis) {
	int const v = input_state_cb(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, axis) / 328;   // to 100
	int const past = v > 15 ? v - 15 : v < -15 ? v + 15 : 0;
	return past * abs(past) * 768 / (85 * 85) * mouseSpeed / 100;
}

static int32_t within(int32_t v, int32_t end) { return v < 0 ? 0 : v >= end ? end - 1 : v; }

static bool pressed(unsigned device, unsigned id) { return input_state_cb(0, device, 0, id) != 0; }

static void readInput(void) {
	for (unsigned port = 0; port < W4_PLAYERS; port++) {
		w4.input.pads[port] = 0;
		for (int i = 0; i < BUTTONS; i++) {
			w4.input.pads[port] |= input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, buttons[i].id) ? buttons[i].button : 0;
		}
	}
	int32_t const beforeX = mouse.x, beforeY = mouse.y;
	bool const touched = pressed(RETRO_DEVICE_POINTER, RETRO_DEVICE_ID_POINTER_PRESSED);
	if (touched) {
		mouse.x = (input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X) + 0x8000) * W4_WIDTH >> 8;
		mouse.y = (input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y) + 0x8000) * W4_HEIGHT >> 8;
	} else {
		mouse.x += input_state_cb(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X) * 256 + stickMove(RETRO_DEVICE_ID_ANALOG_X);
		mouse.y += input_state_cb(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_Y) * 256 + stickMove(RETRO_DEVICE_ID_ANALOG_Y);
	}
	mouse.x = within(mouse.x, W4_WIDTH * 256);
	mouse.y = within(mouse.y, W4_HEIGHT * 256);
	bool const left = touched || pressed(RETRO_DEVICE_MOUSE, RETRO_DEVICE_ID_MOUSE_LEFT) || pressed(RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_R);
	bool const right = pressed(RETRO_DEVICE_MOUSE, RETRO_DEVICE_ID_MOUSE_RIGHT) || pressed(RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_L);
	bool const middle = pressed(RETRO_DEVICE_MOUSE, RETRO_DEVICE_ID_MOUSE_MIDDLE);
	mouse.there |= touched || left || right || middle || mouse.x != beforeX || mouse.y != beforeY;
	w4.input.mouseX = (int16_t) (mouse.there ? mouse.x >> 8 : W4_NO_MOUSE);
	w4.input.mouseY = (int16_t) (mouse.there ? mouse.y >> 8 : W4_NO_MOUSE);
	w4.input.mouseButtons = (uint8_t) ((left ? W4_MOUSE_LEFT : 0) | (right ? W4_MOUSE_RIGHT : 0) | (middle ? W4_MOUSE_MIDDLE : 0));
}

// --- The frontend

void retro_set_environment(retro_environment_t cb) {
	environ_cb = cb;
	arqVfsSetup(cb);
	optionsGive(cb, &options);
	struct retro_log_callback log;
	logger = cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log) ? log.log : NULL;
}

void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb) { (void) cb; }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }
void retro_init(void) {}
void retro_deinit(void) {}
unsigned retro_api_version(void) { return RETRO_API_VERSION; }
void retro_set_controller_port_device(unsigned port, unsigned device) { (void) port, (void) device; }

void retro_get_system_info(struct retro_system_info* info) {
	memset(info, 0, sizeof(*info));
	info->library_name = "arqWASM";
	info->library_version = "1.0";
	// (RetroArch unpacks archives itself; a frontend that hands over a whole one has it opened here)
	info->valid_extensions = "wasm";
	info->need_fullpath = false;
	info->block_extract = false;
}

void retro_get_system_av_info(struct retro_system_av_info* info) {
	memset(info, 0, sizeof(*info));
	info->geometry.base_width = info->geometry.max_width = W4_WIDTH;
	info->geometry.base_height = info->geometry.max_height = W4_HEIGHT;
	info->geometry.aspect_ratio = (float) W4_WIDTH / W4_HEIGHT;
	info->timing.fps = 60;
	info->timing.sample_rate = W4_RATE;
}

unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }

// Once, when the game breaks off
static void tellStopped(void) {
	if (w4.stopped && !stoppedTold) {
		arqLoadError(environ_cb, logger, "arqWASM", "the game stopped (%s). Restart begins it again.", w4.why);
	}
	stoppedTold = w4.stopped;
}

static void trace(const char* text) {
	if (logger) {
		logger(RETRO_LOG_INFO, "arqWASM: the game: %s\n", text);
	}
}

void retro_run(void) {
	input_poll_cb();
	bool updated = false;
	if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated) {
		readOptions();
	}
	readInput();
	w4RunFrame(&w4);
	tellStopped();
	audio_batch_cb(w4.samples, W4_FRAME_SAMPLES);
	video_cb(w4.picture, W4_WIDTH, W4_HEIGHT, W4_WIDTH * sizeof(uint32_t));
}

// The first .wasm in the archive at path, in memory the caller frees; NULL without one
static uint8_t* fromArchive(const char* path, size_t* size) {
	struct string_list* const files = file_archive_get_file_list(path, "wasm");
	uint8_t* game = NULL;
	for (size_t i = 0; files && i < files->size && !game; i++) {
		char inner[4096];
		void* data = NULL;
		int64_t length = 0;
		if (!arqHasExtension(files->elems[i].data, "wasm") ||
			snprintf(inner, sizeof(inner), "%s#%s", path, files->elems[i].data) >= (int) sizeof(inner)) {
			continue;
		}
		if (file_archive_compressed_read(inner, &data, NULL, &length) && length > 0) {
			game = data;
			*size = (size_t) length;
		} else {
			free(data);
		}
	}
	string_list_free(files);
	return game;
}

bool retro_load_game(const struct retro_game_info* game) {
	enum retro_pixel_format format = RETRO_PIXEL_FORMAT_XRGB8888;
	if (!game || !game->data || !environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format)) {
		return false;
	}
	const uint8_t* const given = game->data;
	bool const archive = game->path && game->size > 4 && (!memcmp(given, "PK\3\4", 4) || !memcmp(given, "7z\xbc\xaf", 4));
	size_t size = game->size;
	void* module = archive ? fromArchive(game->path, &size) : malloc(size ? size : 1);
	if (!module) {
		arqLoadError(environ_cb, logger, "arqWASM", archive ? "there is no .wasm game in the archive" : "out of memory");
		return false;
	}
	if (!archive) {
		memcpy(module, given, size);
	}
	char patch[256];
	if (game->path && patchGame(game->path, &module, &size, patch, sizeof(patch)) < 0) {
		arqLoadError(environ_cb, logger, "arqWASM", "%s isn't a patch for this game: it starts without it", patch);
	}
	memset(&w4, 0, sizeof(w4));
	bool const good = w4Load(&w4, module, size);
	free(module);
	if (!good) {
		arqLoadError(environ_cb, logger, "arqWASM", "it can't be played: %s", w4.why);
		return false;
	}
	readOptions();
	w4.trace = trace;
	stoppedTold = false;
	w4Power(&w4);
	mouse = (struct Mouse) { W4_WIDTH * 128, W4_HEIGHT * 128, 0 };
	loaded = true;
	giveDescriptors();
	return true;
}

bool retro_load_game_special(unsigned type, const struct retro_game_info* info, size_t num) {
	(void) type, (void) info, (void) num;
	return false;
}

void retro_unload_game(void) {
	w4Unload(&w4);
	loaded = false;
}

void retro_reset(void) { w4Power(&w4); }

size_t retro_serialize_size(void) { return loaded ? w4StateSize(&w4) + sizeof(mouse) : 0; }

bool retro_serialize(void* data, size_t size) {
	if (!loaded || size < retro_serialize_size()) {
		return false;
	}
	w4SaveState(&w4, data);
	memcpy((uint8_t*) data + w4StateSize(&w4), &mouse, sizeof(mouse));
	return true;
}

bool retro_unserialize(const void* data, size_t size) {
	if (!loaded || size < retro_serialize_size() || !w4LoadState(&w4, data, w4StateSize(&w4))) {
		return false;
	}
	memcpy(&mouse, (const uint8_t*) data + w4StateSize(&w4), sizeof(mouse));
	mouse.x = within(mouse.x, W4_WIDTH * 256);
	mouse.y = within(mouse.y, W4_HEIGHT * 256);
	mouse.there = mouse.there != 0;
	return true;
}

void retro_cheat_reset(void) {}
void retro_cheat_set(unsigned index, bool enabled, const char* code) {
	(void) index, (void) enabled, (void) code;
}

// (RetroAchievements reads the 64 KB as they are)
void* retro_get_memory_data(unsigned id) {
	return !loaded ? NULL : id == RETRO_MEMORY_SYSTEM_RAM ? w4.memory : id == RETRO_MEMORY_SAVE_RAM ? (void*) &w4.disk : NULL;
}

size_t retro_get_memory_size(unsigned id) {
	return !loaded ? 0 : id == RETRO_MEMORY_SYSTEM_RAM ? W4_MEMORY : id == RETRO_MEMORY_SAVE_RAM ? sizeof(w4.disk) : 0;
}

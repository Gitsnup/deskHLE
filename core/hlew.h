/* DeskHLE core - High Level Emulation of 16-bit Windows programs.
 *
 * The core is portable C99 with no dependencies. It runs one NE (New
 * Executable) module, interprets its 16-bit x86 code, and implements the
 * Windows 3.x API (KERNEL/USER/GDI) at a high level: instead of emulating
 * real Windows internals, each API function is a host function that acts on
 * a virtual screen and a virtual window.
 *
 * The host (Android app, or the desktop test runner) only has to:
 *   1. hlew_open() with the EXE bytes
 *   2. call hlew_run() in a loop
 *   3. read the screen with hlew_screen()
 *   4. send input with hlew_mouse()/hlew_key()/hlew_char()
 */
#ifndef HLEW_H
#define HLEW_H

#include <stdint.h>
#include <stddef.h>

/* Largest screen the framebuffer can hold. The desktop starts at 640x480 and
 * grows when a program asks for a bigger window (Solitaire II needs 800x600). */
#define HLEW_SCREEN_W 800
#define HLEW_SCREEN_H 600
#define HLEW_DESKTOP_W 640
#define HLEW_DESKTOP_H 480

typedef struct Hlew Hlew;

/* Create an emulator and load an NE executable image.
 * Returns NULL when the image is not a valid 16-bit Windows module. */
Hlew *hlew_open(const uint8_t *image, size_t size);

void hlew_close(Hlew *h);

/* Folder that holds the program's data files (BMP, DAT, WAV). The guest
 * opens files by name; a relative name is looked up in this folder. */
void hlew_set_file_root(Hlew *h, const char *dir);

/* Run guest code. Stops when the guest is idle (waiting for input), when
 * max_steps instructions have run, or when the program ends.
 * Return: 0 = idle/waiting for input, 1 = still runnable, 2 = program ended. */
int hlew_run(Hlew *h, int max_steps);

/* 32-bit 0xAARRGGBB pixels, HLEW_SCREEN_W * HLEW_SCREEN_H, top-down. */
const uint32_t *hlew_screen(Hlew *h);
int hlew_screen_w(Hlew *h);
int hlew_screen_h(Hlew *h);

/* Input. Coordinates are in screen pixels. buttons: bit0 left, bit1 right. */
void hlew_mouse(Hlew *h, int x, int y, int buttons);
void hlew_key(Hlew *h, int vk, int down);
/* Software keyboard text, sent as WM_CHAR. */
void hlew_char(Hlew *h, int ch);

/* Diagnostics: last guest API calls, for the debug console. */
const char *hlew_log(Hlew *h);
/* Name of the module and its window title, for the app's UI. */
const char *hlew_title(Hlew *h);
/* True when the guest changed the screen since the last call. */
int hlew_take_dirty(Hlew *h);

#endif

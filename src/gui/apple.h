/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The menu's side of the iOS and macOS apps (docs/hosts/apple.md): apple.m, which calls the Swift in dist/apple */
#ifndef SNX_GUI_APPLE_H
#define SNX_GUI_APPLE_H
#include <stddef.h>
#include <SDL3/SDL_dialog.h>
#include <SDL3/SDL_video.h>

/* iOS: from here on stdout and stderr go to the day's launcher log, logs/scarletnx-console-YYYY-MM-DD.log in the app's
   Documents (gui/log.h), which the Files app shows, after a banner naming the device, the system and the limits it puts
   on the app (a phone shows no console) */
void gui_apple_log_start(void);
/* iOS and macOS: a line in the launcher log now and at each change of the thermal state and of the low power mode,
   and on iOS at each step of the app's lifecycle, from then until the process ends, the game's run too on iOS */
void gui_apple_state_watch(void);
/* iOS: one line of what the app uses now (memory it is charged for and may still take, CPU time, thermal state, power
   mode), for the log every few seconds of a run */
void gui_apple_stats(char* out, size_t size);
/* iOS: whether a debugger is attached now, which is what gives the app JIT; true elsewhere */
bool gui_apple_jit_on(void);
/* iOS: StikDebug's link that turns JIT on for this app, into url; "" elsewhere */
void gui_apple_jit_url(char* url, size_t size);
/* iOS: the working folder is the app's Documents (the data folder, which the Files app shows), with its games/ */
void gui_apple_start(void);
/* iOS: the system's document picker, as SDL has none there: a file, or a folder when folder is set. done gets its path
   or an empty list when none was picked, as an SDL dialog calls back (from the app's main thread); 0 with message when
   it cannot open. With log set, each of its steps goes to the launcher log: its open, its answer and the item picked */
int gui_apple_pick(SDL_Window* window, int folder, SDL_DialogFileCallback done, void* data, int log, char* message,
                   size_t size);
/* iOS: the system's share sheet for the file at path (AirDrop, Messages, Mail, Save to Files), over the window. 0 when
   it cannot open, and on macOS, where Finder shares the file from its folder */
int gui_apple_share(SDL_Window* window, const char* path);
/* iOS: the runtime's arguments (argv[0] the first, NULL-terminated) for the game the menu plays once it has closed,
   in this process, which is the only one an iOS app has */
void gui_apple_play(const char* const* argv);
/* What gui_apple_play kept, NULL when no game was picked; argc gets the count. Owned by apple.m, which keeps it until
   the process ends, as the runtime does with its argv */
char** gui_apple_played(int* argc);
/* iOS: the SDL window's view controller no longer watches the keyboard, before SDL_DestroyWindow frees the window that
   it points to */
void gui_apple_window_closing(SDL_Window* window);
#endif

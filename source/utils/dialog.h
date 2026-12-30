/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2021      fgsfds
 * Copyright (C) 2022-2023 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

/**
 * @file  dialog.h
 * @brief Common dialog for error messages and cheats input.
 */

#ifndef SOLOADER_DIALOG_H
#define SOLOADER_DIALOG_H

#ifdef __cplusplus
extern "C" {
#endif

int init_ime_dialog(const char *title, const char *initial_text);

char *get_ime_dialog_result(void);

/* Save-rename keyboard: non-blocking IME driven from gl_swap (see dialog.c). */
void mcsm_ime_begin(const char *initial);
void mcsm_ime_begin_titled(const char *title, const char *initial);
int mcsm_ime_is_active(void);
/* Includes pending opens and compositor teardown; read by the input thread. */
int mcsm_ime_blocks_input(void);
int mcsm_ime_needs_compositing(void);
int mcsm_ime_poll(char **out);
/* Yes/no question over the running game; on_yes runs on the presenter thread. */
void mcsm_ask(const char *text, void (*on_yes)(void));

/* Engine virtual-keyboard bridge (drives the SAME Vita IME, but captures the result
 * for TTPlatform::GetVirtualKeyboardResult instead of injecting keys). */
void mcsm_ime_begin_vkbd(const char *title, const char *initial);
/* The same, for a sign-in address or code: no capitals or suggestions added. */
void mcsm_ime_begin_account(const char *title);
int mcsm_vkbd_finished(void);
const char *mcsm_vkbd_result(int *cancelled);
void mcsm_vkbd_reset(void);

int init_msg_dialog(const char *msg);

int get_msg_dialog_result(void);

/* Synchronous loader/graphics-init owner only, before game presentation starts.
 * The themed CPU setup renderer is not a cross-thread runtime error takeover. */
void fatal_loader_error(const char *fmt, ...) __attribute__((noreturn));

void fatal_error(const char *fmt, ...) __attribute__((noreturn));

#ifdef __cplusplus
};
#endif

#endif // SOLOADER_DIALOG_H

#pragma once
/* Closing a game file on a helper thread (see late_close.c). */
void mcsm_late_close_start(void);
int mcsm_close_later(int fd);
void mcsm_late_close_drain(void);

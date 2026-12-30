/*
 * Copyright (C) 2026 Ellie J Turner
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef SOLOADER_HEALTH_H
#define SOLOADER_HEALTH_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ONE PERIODIC REPORT COVERING EVERY SUBSYSTEM THAT FAILS QUIETLY.
 *
 * The recurring shape of this project's bug reports is "X is sometimes wrong" followed
 * by a session of guessing, because the failing subsystems are exactly the ones with no
 * running telemetry: audio glitches are audible but uncounted, descriptor exhaustion is
 * invisible until a load hangs, preference reads either happen or do not with nothing
 * saying which, and save writes are only visible one line at a time in a log that is
 * truncated every boot.
 *
 * mcsm_health_tick() is called once per presented frame and does nothing at all except
 * every HEALTH_REPORT_FRAMES-th call, when it emits a consolidated block. The point is
 * that ONE device session now answers several questions at once instead of one, so a
 * test round is not spent confirming which subsystem to instrument next.
 *
 * Everything it prints is a DELTA since the previous report, so a rate is readable
 * directly. Totals hide a fault that started ten minutes in.
 */
void mcsm_health_tick(void);

/* Emit a report immediately, regardless of the frame counter. Used at shutdown and by
 * anything that wants the state captured at a specific moment. */
void mcsm_health_report_now(const char *why);

#ifdef __cplusplus
};
#endif

#endif // SOLOADER_HEALTH_H

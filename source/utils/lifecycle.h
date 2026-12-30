#ifndef MCSM_LIFECYCLE_H
#define MCSM_LIFECYCLE_H

/* Callback publishes scalar state only. Owners park at their own boundaries;
 * no Android teardown, GL calls, joins or file operations run in a callback. */
int mcsm_lifecycle_background(void);
void mcsm_lifecycle_wait_foreground(void);
void mcsm_lifecycle_snapshot(unsigned values[4]);

#endif

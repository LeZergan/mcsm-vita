#ifndef MCSM_OBB_VERIFY_H
#define MCSM_OBB_VERIFY_H
/* Boot/setup thread only. 1: verified; 0: mismatch/read/close error;
 * -1: verifier infrastructure unavailable, use whole-file SHA256 fallback.
 * Returns only after all started workers exited and owned resources were freed.
 * An unconfirmed worker join or failed kernel-object release enters the themed
 * noreturn loader error, retaining the queue instead of risking a live worker. */
int mcsm_verify_main_obb(const char *path);
#endif

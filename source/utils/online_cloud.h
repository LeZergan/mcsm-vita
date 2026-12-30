/* Telltale's cloud saves for "Save 1", through The Interactive Archive. Off
 * until the player turns them on, and only while signed in. */
#ifndef MCSM_ONLINE_CLOUD_H
#define MCSM_ONLINE_CLOUD_H
/* Before the engine starts: puts an accepted save in place. */
void mcsm_cloud_prepare(void);
/* 1 once this start has a copy to compare. */
int mcsm_cloud_ready(void);
/* Tell it about the files that go and come. No file may be stored after a 0. */
void mcsm_cloud_sent(const char *name);
int mcsm_cloud_receiving(void);
/* One word from the menu script; the answer is a constant string. */
const char *mcsm_cloud_command(const char *word);
/* Cloud saves switched on by the player. */
int mcsm_cloud_enabled(void);
#endif

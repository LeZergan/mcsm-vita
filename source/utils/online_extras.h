/* Player percentages and menu news from The Interactive Archive, for people who
 * install the "Online Extras" mod. Nothing here runs without it. */
#ifndef MCSM_ONLINE_EXTRAS_H
#define MCSM_ONLINE_EXTRAS_H
/* Written after each successful check; its date is shown on the Mods page. */
#define MCSM_ONLINE_STAMP DATA_PATH "assets/runtime/online/checked"
/* Once per start, after the save files are in order and before the engine runs. */
void mcsm_online_start(void);
#endif

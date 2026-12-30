#ifndef MCSM_KEPT_READS_H
#define MCSM_KEPT_READS_H
/* Pictures of the menus and the fonts, kept in memory in a packed form. */
int mcsm_kept_read(unsigned pack, void *buffer, unsigned count, unsigned offset);
void mcsm_kept_add(unsigned pack, const void *buffer, unsigned count, unsigned offset);
/* After a failed allocation: gives all of it back, and says how much that was. */
unsigned mcsm_kept_release(void);
#endif

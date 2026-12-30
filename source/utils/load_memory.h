#ifndef MCSM_LOAD_MEMORY_H
#define MCSM_LOAD_MEMORY_H
/* Reads a scene's data ahead when it loads the same way as before. */
void mcsm_load_memory_start(const unsigned *pack_sizes, unsigned count);
/* Called for every read that would reach the card. Returns 1 when the bytes
 * were already here; 0 leaves the read to the caller. */
int mcsm_load_memory_read(unsigned pack, void *buffer, unsigned count, unsigned offset);
#endif

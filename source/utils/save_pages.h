#ifndef MCSM_SAVE_PAGES_H
#define MCSM_SAVE_PAGES_H
#include <stdint.h>
/* Which pages of the event log (*.epage) are on the card as the game has them
 * (see save_pages.c). Any call with another file does nothing. */

/* From the file layer: before a file is written, renamed or removed; after it
 * was opened; around its close. `whole`: written, synced and closed without error. */
void mcsm_page_change(const char *path);
void mcsm_page_stdio(const char *path);
void mcsm_page_opened(const char *path, int fd, int writing);
unsigned mcsm_page_closing(const char *path, int fd);
void mcsm_page_closed(unsigned ticket, const char *path, int whole);

/* The game asked for a log (*.estore): its pages are read ahead on a helper
 * thread. `take`: 1 and the whole file if it was; it is the caller's until `drop`. */
void mcsm_pages_ahead(const char *path);
int mcsm_page_take(const char *path, const uint8_t **data, int *size);
void mcsm_page_drop(const uint8_t *data);

/* From the engine's side; `print` stands for the contents, 0: not known. */
void mcsm_page_loaded(const void *page, uint64_t print);
void mcsm_page_saving(uint64_t print);  /* this thread's next page file gets these contents */
void mcsm_page_saving_done(void);
void mcsm_pages_look(void);             /* what is in the save folder now */
int mcsm_page_on_card(const void *page, const char *name, uint64_t print);
#endif

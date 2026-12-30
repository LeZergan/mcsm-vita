/* The game's record of everything the player did is a log in pages: a small file
 * (*.estore) and one more (*.epage) for every 1500 events or so. A page is never
 * added to again. Still, every save writes all of them anew, one after the other
 * in the game thread: 40 to 60 ms each for opening, packing and handing over.
 * In 13 recorded saves with nine pages that was 0.38 to 0.6 seconds, and it gets
 * more the longer a game has been played. The same happens whenever a page is full.
 *
 * So a page is left out when its file already holds it. That is only so if
 *  - its contents are the ones that were written to that file, and that write
 *    was synced and closed without an error and is whole; or the ones that were
 *    read from it, and nothing has been written to it since;
 *  - the file is still there with the size and the date it had then.
 * In every other case, and whenever anything here is not known, the page is
 * written as before. The contents are compared by a 64-bit print over all that
 * goes into the file (crowd_perf.c), so it does not matter who changed a page.
 *
 * Reading them back, when a save is chosen or loaded, took about 20 ms for each
 * page, three quarters of that waiting for the card: look up, open, look at, read,
 * close. The game always reads the log itself first and then all of its pages, so
 * a helper thread reads those meanwhile. A page that is changed, removed or
 * written after that is not taken from memory, and what is not asked for soon is
 * thrown away. Without the helper, or when it fails, a page is opened as before. */
#include "utils/save_pages.h"
#include "utils/logger.h"
#include "utils/lifecycle.h"
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define FOLDER DATA_PATH "Temp/"   /* where the game keeps its saves; the archive's copies are elsewhere */
enum { PAGES = 96, LOADED = 128, NAME = 96 };
enum { UNKNOWN, WRITING, WRITTEN, READ };
typedef struct {
    char name[NAME];
    unsigned ticket;       /* of the write that is under way */
    int fd;
    uint8_t state, seen, stdio;   /* seen: in the folder now, as it was left */
    uint64_t print;        /* of what was written; 0: read, or not known */
    SceOff size;
    SceDateTime date;
} Page;
static Page pages[PAGES];
static unsigned page_count, tickets;
static struct { const void *page; uint64_t print; } loaded[LOADED];
static unsigned loaded_turn;
static struct { int thread; uint64_t print; } saving;
static atomic_flag busy = ATOMIC_FLAG_INIT;

static void lock(void) { while (atomic_flag_test_and_set_explicit(&busy, memory_order_acquire)) sceKernelDelayThread(50); }
static void unlock(void) { atomic_flag_clear_explicit(&busy, memory_order_release); }

/* The name behind the folder if this is a page of a save, else NULL. */
static const char *page_name(const char *path) {
    const size_t in = sizeof(FOLDER) - 1, n = path ? strlen(path) : 0;
    if (n < in + 7 || n - in >= NAME || strcasecmp(path + n - 6, ".epage")) return NULL;
    return strncasecmp(path, FOLDER, in) || strchr(path + in, '/') ? NULL : path + in;
}
static Page *find(const char *name) {
    for (unsigned i = 0; i < page_count; ++i) if (!strcasecmp(pages[i].name, name)) return &pages[i];
    return NULL;
}
/* A new one if there is room. */
static Page *page_of(const char *name, int *known) {
    Page *p = find(name);
    if (known) *known = p != NULL;
    if (!p && page_count < PAGES) {
        p = &pages[page_count++];
        memset(p, 0, sizeof(*p));
        strcpy(p->name, name);
        p->fd = -1;
    }
    return p;
}
static int same_date(const SceDateTime *a, const SceDateTime *b) {
    return a->year == b->year && a->month == b->month && a->day == b->day && a->hour == b->hour &&
           a->minute == b->minute && a->second == b->second && a->microsecond == b->microsecond;
}
/* Is every byte there that the file says it has? (See save_size in init.c.) */
static int is_whole(const char *path, SceOff size) {
    uint32_t head[5];
    const SceUID f = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (f < 0) return 0;
    const int got = sceIoRead(f, head, sizeof(head));
    const int closed = sceIoClose(f);
    if (closed < 0 || got != (int)sizeof(head) || memcmp(head, "5VSM", 4)) return 0;
    const SceOff whole = 20 + 12 * (SceOff)head[4] + (head[1] & 0x7fffffffu) + (head[2] & 0x7fffffffu) + (head[3] & 0x7fffffffu);
    return whole > 20 && size == whole;
}

/* ---- reading ahead */
enum { AHEAD = 48, ONE = 128 * 1024, ALL = 1536 * 1024, WAIT = 400000, KEEP = 5000000, STILL = 1000000, STEP = 500 };
enum { GONE, LISTED, READY, TAKEN };
enum { IDLE, LISTING, READING };
static struct {
    char name[NAME];
    atomic_int state;
    const uint8_t *data;   /* inside one block that holds all */
    unsigned number;       /* ..._Page<number>.epage */
    SceOff size;
    SceDateTime date;
} ahead[AHEAD];
static unsigned ahead_count;
static atomic_int ahead_state;
static char ahead_log[NAME]; /* "<log>_Page" */
static atomic_int ahead_wake = -1;
static SceUInt64 last_change;
static int changed;           /* since the round began */
static int open_page = -1;    /* the helper has this one's file open */

/* Locked: what was read ahead of this file does not count any more. */
static void forget(const char *name) {
    last_change = sceKernelGetSystemTimeWide();
    changed = 1;
    for (unsigned i = 0; i < ahead_count; ++i)
        if (!strcasecmp(ahead[i].name, name) && atomic_load(&ahead[i].state) != TAKEN) atomic_store(&ahead[i].state, GONE);
}
/* Locked: before a file is removed, replaced or written, the helper has to let go of it.
 * One page takes about 20 ms; after WAIT the change goes on as it did without a helper. */
static void wait_closed(const char *name) {
    for (unsigned waited = 0; open_page >= 0 && !strcasecmp(ahead[open_page].name, name) && waited < WAIT; waited += STEP) {
        unlock();
        sceKernelDelayThread(STEP);
        lock();
    }
}
static unsigned page_number(const char *name) { /* 0: not a page of this log */
    const size_t n = strlen(ahead_log);
    if (strncasecmp(name, ahead_log, n) || name[n] < '1' || name[n] > '9') return 0;
    char *end;
    const unsigned long number = strtoul(name + n, &end, 10);
    return strcasecmp(end, ".epage") || number > 0x7fffffffu ? 0 : (unsigned)number;
}
/* All pages of the log there are, in the order the game reads them. */
static unsigned list_pages(void) {
    unsigned count = 0, bytes = 0;
    const SceUID dir = sceIoDopen(FOLDER);
    if (dir < 0) return 0;
    SceIoDirent entry;
    for (memset(&entry, 0, sizeof(entry)); sceIoDread(dir, &entry) > 0; memset(&entry, 0, sizeof(entry))) {
        entry.d_name[sizeof(entry.d_name) - 1] = 0;
        const unsigned number = strlen(entry.d_name) < NAME ? page_number(entry.d_name) : 0;
        if (!number || !SCE_S_ISREG(entry.d_stat.st_mode) || entry.d_stat.st_size <= 0 || entry.d_stat.st_size > ONE) continue;
        if (count == AHEAD || (bytes += (unsigned)entry.d_stat.st_size) > ALL) { count = 0; break; } /* no such save */
        unsigned at = count++;
        for (; at && ahead[at - 1].number > number; --at) {
            strcpy(ahead[at].name, ahead[at - 1].name);
            ahead[at].number = ahead[at - 1].number; ahead[at].size = ahead[at - 1].size; ahead[at].date = ahead[at - 1].date;
        }
        strcpy(ahead[at].name, entry.d_name);
        ahead[at].number = number; ahead[at].size = entry.d_stat.st_size; ahead[at].date = entry.d_stat.st_mtime;
    }
    sceIoDclose(dir);
    return count;
}
static int read_page(const char *name, uint8_t *to, int size) {
    char path[sizeof(FOLDER) + NAME];
    uint8_t more;
    snprintf(path, sizeof(path), FOLDER "%.*s", NAME - 1, name);
    const SceUID f = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (f < 0) return 0;
    const int whole = sceIoRead(f, to, (SceSize)size) == size && sceIoRead(f, &more, 1) == 0;
    return sceIoClose(f) >= 0 && whole;
}
static int in_state(int state) {
    for (unsigned i = 0; i < ahead_count; ++i)
        if (atomic_load(&ahead[i].state) == state) return 1;
    return 0;
}
static void read_ahead(void) {
    const unsigned count = list_pages();
    size_t bytes = 0;
    for (unsigned i = 0; i < count; ++i) bytes += (size_t)ahead[i].size;
    uint8_t *const block = bytes ? malloc(bytes) : NULL;
    lock();
    /* A file that was changed meanwhile may be in the list as it was before. */
    ahead_count = block && !changed ? count : 0;
    size_t at = 0;
    for (unsigned i = 0; i < ahead_count; at += (size_t)ahead[i++].size) {
        const Page *const p = find(ahead[i].name);
        ahead[i].data = block + at;
        atomic_store(&ahead[i].state, (p ? p->stdio || p->state == WRITING : page_count == PAGES) ? GONE : LISTED);
    }
    atomic_store(&ahead_state, READING);
    unlock();
    for (unsigned i = 0; i < ahead_count; ++i) {
        if (atomic_load(&ahead[i].state) != LISTED) continue;
        mcsm_lifecycle_wait_foreground();
        lock();
        const int wanted = atomic_load(&ahead[i].state) == LISTED;
        if (wanted) open_page = (int)i;
        unlock();
        if (!wanted) continue;
        const int whole = read_page(ahead[i].name, (uint8_t *)ahead[i].data, (int)ahead[i].size);
        lock();
        open_page = -1;
        if (atomic_load(&ahead[i].state) == LISTED) atomic_store(&ahead[i].state, whole ? READY : GONE);
        unlock();
    }
    for (unsigned waited = 0; waited < KEEP && in_state(READY); waited += 20000) sceKernelDelayThread(20000);
    lock();
    for (unsigned i = 0; i < ahead_count; ++i) if (atomic_load(&ahead[i].state) != TAKEN) atomic_store(&ahead[i].state, GONE);
    unlock();
    while (in_state(TAKEN)) sceKernelDelayThread(20000);
    lock();
    ahead_count = 0;
    unlock();
    free(block);
    atomic_store(&ahead_state, IDLE);
}
static int ahead_thread(SceSize size, void *arg) {
    (void)size; (void)arg;
    for (;;) {
        if (sceKernelWaitSema(ahead_wake, 1, NULL) < 0) sceKernelDelayThread(100000);
        else if (atomic_load(&ahead_state) == LISTING) read_ahead();
    }
    return 0;
}

void mcsm_pages_ahead(const char *path) {
    const size_t in = sizeof(FOLDER) - 1, n = path ? strlen(path) : 0;
    if (n < in + 8 || strcasecmp(path + n - 7, ".estore") || strncasecmp(path, FOLDER, in) || strchr(path + in, '/') ||
        n - in - 7 + sizeof("_Page") > sizeof(ahead_log)) return;
#ifdef DEBUG_SOLOADER
    SceIoStat st;
    if (sceIoGetstat("ux0:data/mcsm/tune/ahead_0", &st) >= 0) return; /* as before */
#endif
    lock();
    /* Not while the folder is being changed: a list could be older than that. */
    const int start = atomic_load(&ahead_state) == IDLE && sceKernelGetSystemTimeWide() - last_change > STILL;
    if (start) {
        snprintf(ahead_log, sizeof(ahead_log), "%.*s_Page", (int)(n - in - 7), path + in);
        changed = 0;
        atomic_store(&ahead_state, LISTING);
    }
    unlock();
    if (!start) return;
    if (ahead_wake < 0) {
        const SceUID wake = sceKernelCreateSema("mcsm_ahead", 0, 0, 1, NULL);
        const SceUID thread = wake < 0 ? -1 : sceKernelCreateThread("mcsm_ahead", ahead_thread, 0x10000100, 0x4000, 0, 0, NULL);
        if (thread >= 0) ahead_wake = wake;
        if (thread < 0 || sceKernelStartThread(thread, 0, NULL) < 0) {
            ahead_wake = -1;
            if (thread >= 0) sceKernelDeleteThread(thread);
            if (wake >= 0) sceKernelDeleteSema(wake);
            return; /* disabled for this session */
        }
    }
    if (sceKernelSignalSema(ahead_wake, 1) < 0) {
        /* No wakeup: readers must not poll a listing that cannot start. */
        int listing = LISTING;
        atomic_compare_exchange_strong(&ahead_state, &listing, IDLE);
    }
}

/* A file that is being read, and was not known before. */
static void note_read(const char *name, int ok, SceOff size, const SceDateTime *date) {
    int known;
    Page *const p = page_of(name, &known);
    if (p && !known) {
        p->state = ok ? READ : UNKNOWN; p->size = size; p->date = *date;
    } else if (p && p->state == READ && (!ok || p->size != size || !same_date(&p->date, date))) {
        p->state = UNKNOWN; /* not the file it was */
    }
}

int mcsm_page_take(const char *path, const uint8_t **data, int *size) {
    const char *const name = page_name(path);
    if (!name || ahead_wake < 0) return 0;
    /* One stalled helper must not add another timeout for every page. */
    const SceUInt64 start = sceKernelGetSystemTimeWide();
    unsigned index = AHEAD;
    for (;;) {
        int wait = 0, taken = 0;
        lock();
        const int state = atomic_load(&ahead_state);
        if (state == LISTING) wait = !changed && page_number(name) != 0;
        else if (state == READING) {
            /* The helper can switch batches while this thread sleeps. Recheck
             * the name under lock before reusing a previous search result. */
            if (index >= ahead_count || strcasecmp(ahead[index].name, name)) {
                index = 0;
                while (index < ahead_count && strcasecmp(ahead[index].name, name)) ++index;
            }
            if (index < ahead_count) {
                const int page = atomic_load(&ahead[index].state);
                wait = page == LISTED;
                if (page == READY) {
                    atomic_store(&ahead[index].state, TAKEN);
                    note_read(name, 1, ahead[index].size, &ahead[index].date);
                    *data = ahead[index].data; *size = (int)ahead[index].size;
                    taken = 1;
                }
            }
        }
        if (wait && sceKernelGetSystemTimeWide() - start >= WAIT) {
            changed = 1;
            for (unsigned i = 0; i < ahead_count; ++i)
                if (atomic_load(&ahead[i].state) == LISTED) atomic_store(&ahead[i].state, GONE);
            wait = 0;
        }
        unlock();
        if (taken || !wait) return taken;
        sceKernelDelayThread(STEP);
    }
}
/* Without the lock: the file layer calls this under its own. */
void mcsm_page_drop(const uint8_t *data) {
    for (unsigned i = 0; i < AHEAD; ++i)
        if (ahead[i].data == data && atomic_load(&ahead[i].state) == TAKEN) { atomic_store(&ahead[i].state, GONE); return; }
}

/* ---- what is on the card */
static void invalidate(const char *path, int stdio) {
    const char *const name = page_name(path);
    if (!name) return;
    lock();
    forget(name);
    Page *const p = page_of(name, NULL);
    /* It stays in the list: contents read from it before no longer count. */
    if (p) { p->stdio |= stdio; p->state = UNKNOWN; p->ticket = ++tickets; p->fd = -1; p->print = 0; p->seen = 0; }
    wait_closed(name);
    unlock();
}

void mcsm_page_change(const char *path) { invalidate(path, 0); }
/* Buffered writes can reach the file long after fopen, without an fd close
 * callback here. Always use normal file IO for such pages this session. */
void mcsm_page_stdio(const char *path) { invalidate(path, 1); }

void mcsm_page_opened(const char *path, int fd, int writing) {
    const char *const name = page_name(path);
    if (!name || fd < 0) return;
    if (writing) {
        const int self = sceKernelGetThreadId();
        lock();
        forget(name);
        Page *const p = page_of(name, NULL);
        if (p) {
            p->state = WRITING; p->ticket = ++tickets; p->fd = fd; p->seen = 0;
            p->print = saving.print && saving.thread == self ? saving.print : 0;
            if (saving.thread == self) saving.print = 0; /* one file for each page */
        }
        unlock();
        return;
    }
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    const int ok = sceIoGetstat(path, &st) >= 0;
    lock();
    note_read(name, ok, st.st_size, &st.st_mtime);
    unlock();
}

unsigned mcsm_page_closing(const char *path, int fd) {
    const char *const name = page_name(path);
    if (!name) return 0;
    lock();
    const Page *const p = find(name);
    const unsigned ticket = p && p->state == WRITING && p->fd == fd ? p->ticket : 0;
    unlock();
    return ticket;
}

void mcsm_page_closed(unsigned ticket, const char *path, int whole) {
    const char *const name = ticket ? page_name(path) : NULL;
    if (!name) return;
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    /* Copies have no print. Avoid reopening them just to discard the result. */
    lock();
    const Page *pending = find(name);
    whole = whole && pending && !pending->stdio && pending->ticket == ticket && pending->print;
    unlock();
    whole = whole && sceIoGetstat(path, &st) >= 0 && is_whole(path, st.st_size);
    lock();
    forget(name);
    Page *const p = find(name);
    if (p && p->state == WRITING && p->ticket == ticket) {
        p->fd = -1;
        p->state = whole && p->print ? WRITTEN : UNKNOWN; /* without a print: not from a save of the game */
        p->size = st.st_size; p->date = st.st_mtime;
    }
    unlock();
}

void mcsm_page_loaded(const void *page, uint64_t print) {
    lock();
    unsigned at = loaded_turn % LOADED;
    for (unsigned i = 0; i < LOADED; ++i) if (loaded[i].page == page) { at = i; break; }
    if (at == loaded_turn % LOADED) ++loaded_turn;
    loaded[at].page = page; loaded[at].print = print;
    unlock();
}

void mcsm_page_saving(uint64_t print) {
    const int self = sceKernelGetThreadId();
    lock(); saving.thread = self; saving.print = print; unlock();
}
void mcsm_page_saving_done(void) { lock(); saving.thread = 0; saving.print = 0; unlock(); }

void mcsm_pages_look(void) {
    lock();
    unsigned good = 0;
    for (unsigned i = 0; i < page_count; ++i) { pages[i].seen = 0; good += pages[i].state >= WRITTEN; }
    unlock();
    if (!good) return;
    const SceUID dir = sceIoDopen(FOLDER);
    if (dir < 0) return;
    SceIoDirent entry;
    for (memset(&entry, 0, sizeof(entry)); sceIoDread(dir, &entry) > 0; memset(&entry, 0, sizeof(entry))) {
        entry.d_name[sizeof(entry.d_name) - 1] = 0;
        /* Most entries are checkpoints or preferences. They cannot be in
         * pages[], so skip them before locking out readers and the helper. */
        const size_t n = strlen(entry.d_name);
        if (n < 7 || n >= NAME || strcasecmp(entry.d_name + n - 6, ".epage")) continue;
        char path[sizeof(FOLDER) + NAME] = "";
        lock();
        Page *const p = find(entry.d_name);
        if (p && p->state >= WRITTEN && SCE_S_ISREG(entry.d_stat.st_mode) && p->size == entry.d_stat.st_size) {
            p->seen = same_date(&p->date, &entry.d_stat.st_mtime);
            if (!p->seen) snprintf(path, sizeof(path), FOLDER "%s", p->name);
        }
        const unsigned ticket = p ? p->ticket : 0;
        unlock();
        /* Its date was asked for by name; if a list gives another one, ask that way again. */
        SceIoStat st;
        memset(&st, 0, sizeof(st));
        if (path[0] && sceIoGetstat(path, &st) >= 0) {
            lock();
            if (p->state >= WRITTEN && p->ticket == ticket) p->seen = p->size == st.st_size && same_date(&p->date, &st.st_mtime);
            unlock();
        }
    }
    sceIoDclose(dir);
}

int mcsm_page_on_card(const void *page, const char *name, uint64_t print) {
    int answer = 0;
    if (!print) return 0;
    lock();
    const Page *const p = find(name);
    if (p && !p->stdio && p->seen) {
        if (p->state == WRITTEN) answer = p->print == print;
        else if (p->state == READ)
            for (unsigned i = 0; i < LOADED; ++i) if (loaded[i].page == page) { answer = loaded[i].print == print; break; }
    }
    unlock();
    return answer;
}

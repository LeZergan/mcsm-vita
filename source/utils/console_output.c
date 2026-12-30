/* Console text is dropped; loader.log is the record of a session.
 *
 * The loader, the engine and the prebuilt libraries print more than 400 lines
 * during one start. On a Vita with a USB debugging plugin those lines go
 * through a kernel buffer that a PC is expected to read.
 *
 * This is a precaution, not a proven fix: a start that took about 3 minutes
 * was suspected of waiting on this buffer, but a start with the PC side
 * switched off reached the title normally and delivered all 423 lines on
 * reconnect. */
#include <stddef.h>
#include <reent.h>
#include <sys/types.h>

_ssize_t __real__write_r(struct _reent *state, int fd, const void *text, size_t size);

int __wrap_sceClibPrintf(const char *format, ...) {
    (void)format;
    return 0;
}

/* printf, puts, stderr: descriptors 1 and 2 belong to the console for the whole
 * life of the process. Files keep the normal path. */
_ssize_t __wrap__write_r(struct _reent *state, int fd, const void *text, size_t size) {
    if (fd == 1 || fd == 2) return (_ssize_t)size;
    return __real__write_r(state, fd, text, size);
}

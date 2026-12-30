/* HTTPS to The Interactive Archive, and to nowhere else. */
#ifndef MCSM_ONLINE_HTTP_H
#define MCSM_ONLINE_HTTP_H
#include <stddef.h>
typedef struct {
    int status;                /* HTTP status, 0 when there was no answer */
    char *body;size_t size;    /* free() both; body ends in a zero byte */
    char *headers;             /* "Name: value\r\n" lines, may be NULL */
    char error[96];
} McsmReply;
/* `path` is the part after https://services.theinteractivearchive.com/.
 * `headers` are "Name: value" lines ending in NULL. A NULL body sends a GET.
 * Waits for the answer. Needs 64 KB of stack. Returns 1 for a 2xx answer. */
int mcsm_https(const char *path,const char *const *headers,const void *body,size_t size,int seconds,McsmReply *reply);
/* The same, storing `body` at `path`. */
int mcsm_https_put(const char *path,const char *const *headers,const void *body,size_t size,int seconds,McsmReply *reply);
void mcsm_reply_free(McsmReply *reply);
#endif

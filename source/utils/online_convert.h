/* Turns The Interactive Archive's JSON into the property files the game reads.
 * No Vita calls in here, so the host tests run the same code. */
#ifndef MCSM_ONLINE_CONVERT_H
#define MCSM_ONLINE_CONVERT_H
#include <stddef.h>
#include <stdint.h>
enum { MCSM_ONLINE_FEED, MCSM_ONLINE_CHOICES };
/* Changes `json` in place. On success *out is malloc'ed. Returns 0 for anything
 * incomplete, malformed or unexpected: the caller then keeps what it has. */
int mcsm_online_convert(char *json,size_t size,int what,uint8_t **out,size_t *out_size);
#endif

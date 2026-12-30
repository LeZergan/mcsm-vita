#ifndef MCSM_CPU_SAMPLER_H
#define MCSM_CPU_SAMPLER_H
#include <stdint.h>
#ifdef DEBUG_SOLOADER
void mcsm_sampler_start(void);
void mcsm_read_note(unsigned source, unsigned offset, unsigned count, uint64_t start);
void mcsm_sampler_thread_started(void);
void mcsm_frame_shown(void);
#else
static inline void mcsm_sampler_start(void) {}
static inline void mcsm_read_note(unsigned source, unsigned offset, unsigned count, uint64_t start) { (void)source; (void)offset; (void)count; (void)start; }
static inline void mcsm_sampler_thread_started(void) {}
static inline void mcsm_frame_shown(void) {}
#endif
#endif

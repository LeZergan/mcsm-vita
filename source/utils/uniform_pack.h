#ifndef MCSM_UNIFORM_PACK_H
#define MCSM_UNIFORM_PACK_H

/* Called by the serialized GL owner once per presentation. */
#ifdef DEBUG_SOLOADER
void mcsm_uniform_pack_publish(void);
void mcsm_uniform_pack_detail_snapshot(unsigned values[4]);
void mcsm_uniform_baseline_snapshot(unsigned values[2]);
void mcsm_uniform_capture_snapshot(unsigned values[2]);
#endif

#endif

#ifndef MCSM_GXM_STATE_H
#define MCSM_GXM_STATE_H

/* Serialized GL owner only. An external GXM state owner must invalidate first. */
void mcsm_gxm_state_invalidate(void);
#ifdef DEBUG_SOLOADER
void mcsm_gxm_state_publish(void);
void mcsm_gxm_state_snapshot(unsigned values[3]);
#endif
#endif

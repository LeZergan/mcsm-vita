#pragma once
#include <stdint.h>

/* Call under the renderer's existing GL serialization. No GPU wait. */
int mcsm_gpu_completed_before(uint32_t frame, uint32_t *exclusive_frame);
void mcsm_gpu_completion_snapshot(unsigned values[2]);
uint32_t mcsm_gpu_notification_epoch(void);

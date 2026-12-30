#ifndef MCSM_DISPLAY_LAYOUT_H
#define MCSM_DISPLAY_LAYOUT_H

/* One presentation contract for renderer, JNI and touch input. */
#define MCSM_RENDER_WIDTH 720
#define MCSM_RENDER_HEIGHT 408
#define MCSM_DISPLAY_WIDTH 960
#define MCSM_DISPLAY_HEIGHT 544

#if MCSM_RENDER_WIDTH * MCSM_DISPLAY_HEIGHT != MCSM_RENDER_HEIGHT * MCSM_DISPLAY_WIDTH
#error Render and display aspect ratios must match for full-screen presentation
#endif

#endif

#ifndef MCSM_TEXTURE_PRESSURE_H
#define MCSM_TEXTURE_PRESSURE_H
/* Either mapped pool can hold an art texture. A low VRAM pool alone is not
 * exhaustion: vitaGL spills into RAM. Only reduce art when BOTH are low. */
static inline unsigned mcsm_texture_pressure_min(unsigned vram_kb, unsigned ram_kb) {
    unsigned available = vram_kb > ram_kb ? vram_kb : ram_kb;
    if (available < 4096u) return 256u;
    if (available < 16384u) return 512u;
    return 0u;
}
#endif

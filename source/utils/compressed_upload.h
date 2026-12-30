#ifndef MCSM_COMPRESSED_UPLOAD_H
#define MCSM_COMPRESSED_UPLOAD_H
#include <stdint.h>

/* The speedhack driver trusts imageSize while allocating from dimensions. A
 * mismatched PVRTC payload can overwrite mapped-heap metadata. Reject it before
 * any GL object/storage change. IMG_texture_compression_pvrtc specifies POT
 * dimensions and a minimum 2x2 block footprint, even for tiny mip images.
 * https://registry.khronos.org/OpenGL/extensions/IMG/IMG_texture_compression_pvrtc.txt
 * Unknown formats retain native format validation. */
static inline int mcsm_compressed_upload_valid(unsigned format, int width,
                                               int height, int border, int bytes) {
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096 ||
        border || bytes < 0) return 0;
    if (format >= 0x8c00u && format <= 0x8c03u) {
        unsigned w = (unsigned)width, h = (unsigned)height;
        if ((w & (w-1)) || (h & (h-1))) return 0;
        unsigned two_bit = format & 1u;
        if (w < (two_bit ? 16u : 8u)) w = two_bit ? 16u : 8u;
        if (h < 8u) h = 8u;
        unsigned expected = w*h / (two_bit ? 4u : 2u);
        return (unsigned)bytes == expected;
    }
    return 1;
}
#endif

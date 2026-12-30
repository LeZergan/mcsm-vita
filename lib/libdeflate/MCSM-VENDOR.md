# libdeflate 1.26

Unmodified `lib/`, `libdeflate.h`, `common_defs.h`, and `COPYING` from the upstream v1.26 tag:
https://github.com/ebiggers/libdeflate/tree/v1.26

Downloaded tag ZIP SHA256:
CC64B9177E8C7EED2D3960A3DD9B0AA061DDC4C43C9067AF1209E208E4A8144F

MCSM compiles only raw DEFLATE decompression, CRC-32 and allocator helpers. There is no
compressor, gzip utility, runtime CPU probe, test executable, or benchmark in the
VPK. The Vita target is fixed Cortex-A9 softfp. Bounds checks remain enabled.
The integration has four preallocated, exclusively claimed scratch contexts and
falls back to the engine decoder without waiting when they are occupied.

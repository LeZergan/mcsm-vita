# r171 deeper performance review

This is a source and shipped-binary review, not a benchmark. No tests or Vita session were run. The only device evidence available is the older r168 log; it does not cover the reported five-hour failure or establish which scene was the Wither Storm.

## Concrete work removed

The native unweighted-mesh paths at `DoSkinning0` (0xAC481C) and `DoSoftwareSkinning` (copy loop 0xAC86D0) called memcpy separately for every vertex. Both now perform one copy when input/output strides match and the full ranges are disjoint. Other cases preserve the original forward copy sequence. There is no extra persistent mesh storage. The full zero-skin function and the software-skin copy block/continuation are checked against the supported engine instructions before patching; a mismatch retains native behavior. Compiled ARM/Thumb call sequence, stack argument placement and continuation were inspected.

Uniform-name lookups reuse linked metadata; replacement uses recency rather than aligned-pointer modulo. Metadata eviction recovers the native name instead of silently changing upload behavior. Depth-renderbuffer storage is reused at the same size and released when the texture is deleted or redefined as color. These changes address both repeated allocation work and incorrect renderer state.

Production audio no longer scans every sample for diagnostic waveform statistics. The optional packed-cache index no longer occupies 128 KiB on installations using only the original loose cache. Semaphore waits immediately consume available tokens instead of waiting up to 1 ms first. The initialization registry replaces fixed linear scans with a growing hash table; the normal already-initialized mutex path is preserved.

## Expensive paths examined and retained

| Path | Finding and decision |
|---|---|
| Weighted software skinning | Native scalar and NEON variants have different vertex layouts, including normal offsets. NEON is already advertised through CPU information; blindly replacing one function with the other is unsafe. Weights, matrix arithmetic and dispatch are unchanged. |
| Particle sorting | Native `_SortParticles` computes depth/fade keys and sorts translucent particles. Skipping/reordering it changes blending. Retained. |
| Particle rendering | `_InternalRender`, `_DoRenderParticlesJob` and `_FinalizeRenderParticles` were traced through vertex generation, resource use, job completion and draw setup. Their work affects particle appearance and lifetime; no reduced particle count, skipped update or transparent-pass deletion. |
| Index staging | A suspected per-lock allocation was ruled out: its CPU pointer is retained after unlock. No redundant staging cache was added. |
| GPU waits | The pinned vitaGL archive's SubData path copies directly into GPU-visible memory without checking the last draw. Existing fences protect queued geometry. No fence deletion or unbounded buffer orphaning. |
| CPU features | NEON/VFPv3 remain available. The auxiliary query's unsupported VFPv4/divide claims were removed. This query is not a direct import of the shipped engine/FMOD and is not evidence of their reported failure cause. |

## What the old device evidence can establish

Late heavy sections of r168 show roughly 500 vertex locks per frame, about 220–234 KiB of requested upload payload per frame and 8–10 CPU staging allocations per frame. Reported rendering was around 28–29 ms and presentation around 24–25 FPS. These values describe that older build and session. r170 already changed buffer reuse and exact unchanged-write handling, so they cannot quantify remaining r171 overhead.

The log's estimated memcpy time is not a skinning measurement. Disabled chore/scene probes reporting zero also do not demonstrate that those systems cost nothing. Neither observation justifies frame skipping or quality cuts.

Storm stutters may still include first-use program compilation, particle CPU work, GPU fill cost and waiting for resources. The review cannot assign their shares without runtime evidence. The existing depth-texture shim also cannot supply sampled scene depth to effects that require it. Renderer bookkeeping repairs do not establish that every broken fire/effect is fixed.

## Boundaries of this delivery

The compiled changes remove identified work; their FPS benefit and long-session stability remain unmeasured. Existing GLSL transformations, compiler settings, cache keys, render resolution, animation rate, draw visibility and the pinned vitaGL archive are unchanged. The current data/progcache layout is held for comparison. Setup simplification remains a proposal in `SETUP_IDEAS_2026-09-06.md`.

# Simpler setup — original proposal

**Update: r172 implements automatic APK preparation, direct mounting of the two base OBBs and a single program-cache file. See [current setup](README.md#setup-three-steps) and [r172 notes](CHANGES_2026-09-06_r172.md). The text below records the earlier proposal; extra episode OBB import remains future work.**

The target experience should be: install the VPK, copy your original supported PowerVR APK and OBB files into `ux0:data/mcsm`, launch the game. The loader identifies the files by their contents, reports precisely what is missing, and prepares only what it needs. No PC builder, downloaded prepared data folder or manual library renaming.

Renaming `libGameEngine.so` to `game.pak` is possible only after updating the loader's expected path. It remains the same ELF library with the same size, and the other libraries and game assets are still needed. The rename changes presentation, not storage or setup complexity. Keeping the original APK is more useful: it already groups the libraries and Android assets in one archive.

## A practical first step

Add an importer inside the Vita loader that accepts the original APK, main OBB and patch OBB. It should identify the supported package/version/PowerVR asset set, show byte-based progress, resume an interrupted import, and keep saves separate from all import output. The current Windows builder already documents the exact compatible archive fingerprints and required libraries; the Vita importer would need native equivalents for ZIP and Telltale NCTT handling.

This would simplify the user's actions immediately, but could temporarily require space for both original archives and prepared data. It should state that requirement before starting and never automatically delete the user's source files or saves.

## Fewer files and less duplication

The stronger follow-up is direct mounting: keep the APK and the original Telltale expansion containers, index their entries once, and map reads to offsets inside the archives. The known base OBBs have NCTT headers; their nested archives and resource precedence must be handled correctly, rather than assuming an OBB is an ordinary ZIP. Patch content must override main content, and all engine read/stat/seek paths must agree on the same virtual files.

Compressed APK libraries may need automatic extraction into one internal cache directory, or a segment-aware archive reader for the ELF loader. Those are implementation choices the user should never have to manage. Optional episode files could be copied into the same visible folder and discovered on launch.

A custom `game.pak` containing everything could also work, but creating it manually would reintroduce the builder step. If such a container is useful, the loader should create it itself from the original files, with resumable progress. Prefer the existing original containers when they can supply efficient random reads.

Fewer files does not automatically mean smaller data: textures and audio are already compressed, and the existing builder already removes its staged source OBBs after extraction. Avoid adding whole-file compression that forces large decompressions or seeks during gameplay. The useful storage win is avoiding duplicated content and generated copies, while preserving fast random access.

## Shader cache

After the comparison build is evaluated, the cache could live under the main data folder with one index/data container. It should retain the exact compiled shader bytes and cache keys, accept old loose files as fallback, and perform no bulk migration during scene loading. Cache write failures must never affect saves or prevent gameplay.

r171 intentionally does not implement these layout changes. Its existing data and progcache locations remain usable without moving anything.

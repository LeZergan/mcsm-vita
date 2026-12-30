# MCSM Vita Port AI Start Here

## Minimal chapter 1 test kit (2026-09-13)

User requested latest VPK plus main OBB data/mods, chapter1 only, NO README.
Built _AI_OUTPUTS/Codex/tester-kit/r236/MCSM-1.5-r236-Chapter-1-Test-Kit.zip:
801107095bytes, SHA256 D9366B8AEDAF70AC8F8C4E7AA02CFAE9B4173962E50580B0297C1B832BDB53EC.
Contains68 files: VPK/r236 VPK; data/mcsm APK; chapters/chapter01 main and
required patch OBB;62 existing embedded controller/UI mod assets under
mods/Controller-UI-Fix (enabled by default); choice.prop at root and Temp.
No README, logs, saves, extra chapters, duplicated loose archives/libraries,
or new settings. Runtime/cache prepared by current loader on first launch.
All three original inputs match supported SHA256s; choice matches builder hash;
every ZIP entry streamed and hash-verified. Unpacked864201185bytes.
Latest VPK is the clean-rebuilt/audited frozen r236, no new runtime edits.
Packaging script _AI_OUTPUTS/Codex/reviews/r236-release/build_testkit.py.
Evidence manifest outside kit: _AI_OUTPUTS/Codex/tester-kit/r236/verification.json.
Direct connector rejected >512MiB file before upload; used Drive desktop copy to
D:\Мой диск\MCSM VITA\VPK instead. Mounted file hash verified. Cloud sync pending
at time of this note; verify connector listing/metadata before claiming upload done.

## r236 release audit / hardware approval pending (2026-09-13)

User requested release preparation, crash review and extremely stable performance.
No additional runtime edits during this pass. Freeze r236 pending device evidence;
newest Drive root logs STILL r234. Asked asynchronously whether r236 rendering and
mid-chapter exits were tested; no reply yet. Do not infer success from 'ok'.

Clean canonical rebuild produced identical ELF SHA256
0245EECC28A3B2011DDDD47CB9D47C58CD0E40698222235473FE00207BC09868 and every
VPK entry matches existing uploaded r236. Only ZIP timestamps differ, so release
kit retains already uploaded VPK hash. Current source equals342-file r236 archive.

Expanded local checks passed: linked uniform lifecycle35 checks, GPU completion
tracking/fallback, texture layout44 checks plus mip/storage ABI; current ELF
texture growth/subimage bounds under Unicorn;614 buffer range cases;12 collector
rotations;16 current-C save fault cases;383 exact shader starter lookups plus bad
input and precedence cases;7 current-C audio teardown cases including stuck/join
failure and retry. GPU, scheduler, allocator and filesystem endpoints are mocked;
these are not game/hardware tests. Production build has no warnings. Host harness
unused-variable warnings come from logging macros mocked away. Scripts/evidence:
_AI_OUTPUTS/Codex/reviews/r236-release. Earlier layout audit failed only because
build log was not yet copied; reran successfully after clean build.

No measured performance improvement claimed. Latest r234 maxima:GPU7.440517sec,
simulation/loading20.735265sec, audio late7.053843sec. Zero shader compilations;
155restores,89starter hits,66user RAM hits. Current release gate is hardware test
of rendering, costume/effects, repeated chapter exits/restarts, save/reload and
heavy-area dialogue with suspend/resume. Prior crash/slowdowns remain unverified.

Release ZIP _AI_OUTPUTS/Codex/vpk/MCSM-1.5-r236-Release-Candidate.zip uploaded
MCSM VITA/VPK id1ahQstzCA0_vqDtMtiW1-dXvAALQfqm2I,3794459bytes;
SHA25633E350987F0AEDE84CDA222493DB13BAC756CDEAFC961AF1606D5091E04824B3.
Contains existing r236 VPK, review, checks and instructions. Cloud size/parent and
mounted hash verified. Existing VPK download remains id1LM8WBprCZmdK2o3XLafEZV2hA4o-wGmG.
START HERE updated; no install or device contact. Candidate is NOT public-release approved.

## Current candidate / r236 - r235 black-screen recovery (2026-09-13)

User reports r235 black video with audio. r235 is superseded. Reverted entire
uniform_pack.c byte-for-byte to archived r234, removing managed GXM reserves and
forced dirty flags. Kept independent duplicate framebuffer-delete guard unchanged.
Primary suspect is the new uniform path, not proven exact hardware root cause.
Earlier mocked GXM tests did not establish rendering correctness. Native pool
wrap alone also did not establish in-flight overwrite without GPU completion data.
Do not repeat r235's stronger causal claims as confirmed facts.

Canonical build passed. Exact source rollback, final ELF native reservation path,
retained ARM framebuffer delete/reuse/batch tests and VPK integrity passed. Only
eboot changes inside VPK. Original engine/SDK unchanged. No new root logs since
r234; no Vita contacted or installed. Next check: visible menu/chapter picture.
Old costume/stutter/exit/save issues still need hardware verification.

Artifacts/source342 files: _AI_OUTPUTS/Codex/vpk/r236; review evidence:
_AI_OUTPUTS/Codex/reviews/r236-black-screen. Latest shared VPK refreshed.
VPK SHA256 9CEDD8B6FF371D027870CE1F276B32C147F276389DB7E265095CE0237D34CA60.
Uploaded MCSM VITA/VPK VPK id1LM8WBprCZmdK2o3XLafEZV2hA4o-wGmG,
update ZIP id17Kf9yjBgQeUP9eQBuAi5PDc_hIWUP_6u. Cloud metadata verified;
mounted VPK and release tree hashes match. START HERE now points to r236.
Keep saves/data/programs.bin. Settings header 1.5 / R236.

## Current candidate / r235 - GPU resource lifetime (2026-09-13)

Latest root Drive logs confirm r234 and report costume clipping, disappearing
effects, severe stutter/audio crackle and a crash exiting a playing chapter.
User's G: path is mounted locally at D:\Мой диск\MCSM VITA. Evidence copied to
_AI_OUTPUTS/Codex/reviews/r235-crash. Final session has zero shader compilations;
GXM begin-scene stalls up to 7.44 sec coincide with a 7.05 sec audio deadline miss.
Other simulation/loading stalls reach 20.735 sec. No measured r235 FPS yet.

Core relocation shows crash freeing deferred GPU resources in gl_swap through
__wrap_sceKernelSignalSema; heap data resembles pixels. Exact allocation/cause
is not proven because queue pages and kernel code are absent from the dump.

Two pinned-driver hazards reproduced with actual ARM instructions and fixed:
unchecked custom-uniform 2MiB pool wraps while pending draws can retain pointers;
duplicate framebuffer deletion queues the same allocations again. Custom draws
now reserve vertex/fragment constants through GXM, refreshing both dirty flags.
Reserve failure retains native fallback and records a failure counter. Framebuffer
wrapper checks live permanent-slot metadata and clears freed resource pointers;
slot reuse and duplicate batch IDs tested. No visual assets, shader math, clocks,
audio policy, resolution, save frequency or engine binary changed from r234.

Build passed; actual-ELF four-callsite stage routing audit, ARM lifetime tests,
framebuffer reuse tests and texture allocation-bound emulation passed. GPU APIs
were mocked: this is not hardware confirmation. r233 matrix rewrite stays off.
New GPU_LIFETIME_SESSION reports reservations/failures/peak uniform bytes and
duplicate framebuffer deletions. Need Vita retest of costume/effects, crowded
scenes with audio, repeated mid-chapter exits and choice persistence.

Artifacts: _AI_OUTPUTS/Codex/vpk/r235 (source341 files and review evidence),
MCSM-1.5-r235-GPU-Lifetime-Update.zip; latest shared VPK refreshed.
VPK SHA256 70AEFAD521A9FD14BC2AA393D726E6F8D063508AA01F64D86774D6DB75761718.
Uploaded VPK id1lZ_rZ-XFNYqGKjjB_SsjLGj0DKVUcI-F and update ZIP
id1bNIrEg5n5zcuz5jyDCsOack2ztJEsK1S into MCSM VITA/VPK. Cloud sizes/parents
verified; both mounted root hashes and all20 r235 release files match. START HERE
updated. No device contacted or installed. Keep saves/data/programs.bin.

## Current candidate / r234 - stutter and save integrity (2026-09-13)

Latest user report: Reuben costume clips/body escapes costume, hardcore stutters,
tighten choice saving. Read fresh loader/performance logs from Drive VPK ROOT;
loader confirms r233. performance.log accumulates 15 sessions; only final r233
session is new (131 windows, 656.6 sec). 78 timer hitches, 15 new shader programs,
link max906509us; 73 cache records; no GPU fence, audio mixer/output or decode
errors. Native simulation/loading has separate stalls up to11.044 sec without
shader links. Do not claim every stall is shader compilation or fixed.

r234 changes: disable ONLY startup mcsm_animation_matrix_patch call (r233).
Native original matrix bodies execute; earlier skin/transform/scene patches
remain. No proven costume root cause; user has not answered whether older builds
also clipped. Retest exact costume scene. No assets, animation cadence or clocks
changed. Bundled383 shader programs kept immutable in RAM (~0.7MiB) with sorted
key lookup; existing packed/legacy cache wins, missing keys fallback; no merge
or writes from fallback. Only a newly missing user cache gets seeded as before.

Save IO now reports failed fflush/fsync/close correctly; failed source sync
blocks rename before replacing previous save. Post-rename sync failure reports
error though rename already happened. Closes exactly once; no new sync frequency,
slot/serialization/mirror changes. Optional SAVE_IO_SESSION failure/max-sync-us
and CACHE_STARTER_SESSION record/hit counters. Verify choice persistence on Vita.

Canonical build passed without warnings; actual-source mocked tests16 save cases,
383 byte-exact cache lookups, precedence and malformed seed checks passed.
Final ELF confirms matrix rewrite not called and fsync uses sceIoSyncByFd.
VPK only eboot differs fromr233; original engine/vitaGL hashes unchanged.
Evidence: _AI_OUTPUTS/Codex/reviews/r234-stability (logs, tests, source diff,
ELF inspection, package and upload verification). Source340 files archived.
Artifacts: _AI_OUTPUTS/Codex/vpk/r234; LATEST_SHARED/vpk/mcsm_latest.vpk refreshed.
VPK SHA256 E6201BC8E3F7FCDDE67D52CFD4F6661EDA84FD0913F70887B7F7F1BFEC6ADD00.
Uploaded root VPK id1sm3Y8pOLSJoL4SzJYEwKk7_dP-TzXLVK;
update ZIP id1jgqvWbNw3TWgZlyyK-V8QTFs4aSGFZap;
r234 source/evidence folder id1c7aLWel93pGQ96amvFw-t8BHNHYu99T4.
Cloud metadata and mounted file hashes verified. START HERE updated.
No device contacted/installed. User authorizes Drive uploads, not installation.

## Current candidate / r233 - native matrix performance (2026-09-13)

User requested older-code/engine review and further large/crowded-area speed
without changing visuals. Active MCSM_VITA_RELEASE now builds r233 / 1.5.
Native Matrix4 product 0xa7c034 remaps scratch d8-d15 to caller-saved d24-d31;
removes vpush/vpop (128 bytes stack traffic/call), 24 to22 instructions. Exact
native VMUL/VMLA/lane/load order retained. In-place *= 0xa7c094 tail-calls product
with original this as output, replacing20 instructions with3 and eliminating
the intermediate64-byte write/read. All input loads precede sole output store.
r0 result, callee-saved registers, SP and input/output alias behavior preserved.
Complete96-byte product and80-byte assign fingerprints/addresses before writes.
No target file edits; only startup-loaded code. Shared original product guard
used by skin/transform patches; new matrix patch MUST run AFTER both guards.
Source patch.c adds only that startup call. No clock/pose/visual/audio/worker,
streaming, input, cache, GPU lifetime or asset changes beyond revision labels.

Reviewed prior r171-r232 findings and r230 supplied logs, uniform capture/replay,
scattered uniform uploads, palette/transform paths, mesh buffer safety, pthread
bridge, streaming, native PrepareLinearBoneArray and Transform operators.
Do not hoist parent transform loads across CalcGlobalPosAndQuat without proving
invalidation/alias contracts; no such speculative change was made. Existing
buffer safety and complete animation updates retained. No new runtime evidence.

Validation: warning-free production build; independently assembled code matches
patch bytes; Capstone instruction equivalence modulo scratch renaming; native
fingerprints, no relocations or direct interior branches, tail branch/return,
ABI/alias proof and compiled patch ordering.51 native direct callsites, NOT a
runtime call count.10 existing files changed vsr232,328 retained;339-file sourceZIP.
VPKCRC/SFO01.50/MCSM00001 checked; ONLYeboot changed vsr232; all assets/cache same.
Evidence _AI_OUTPUTS/Codex/reviews/r233-matrix; no target/game/emulator/Vita run,
no hardware contact or cloud upload. Hardware FPS and visual regression unknown.
Next meaningful check: same crowded cutscene/large area, same settings and warm
cache, character/parent transforms and cameras, suspend/resume. Previous r232
artifacts retained. No measured speedup or comprehensive stall-fix claim.

Artifact _AI_OUTPUTS/Codex/vpk/r233/MCSM-1.50-r233-MATRIX.vpk
SHA256 7A00D6C2B2834325AB50B49F3390192D2F014C1F5289CF78508C437500EBDABC
Update _AI_OUTPUTS/Codex/vpk/MCSM-1.5-r233-Matrix-Update.zip
LATEST_SHARED/vpk/mcsm_latest.vpk matches. SourceZIP/ELF/eboot/audit/SHA256SUMS
alongside VPK. Public version remains1.5. Logging remains folder-opt-in.


r233 cloud handoff verified: VPK and update ZIP uploaded to MCSM VITA/VPK.
VPK id 1gEnZNgrSLmJJeM6iD4eLYcXGq4N--O45 size3782635; ZIP id
1PmP5dhBySmWE4YNycoSK5ktzwzX-Sx5K size3783590. r233 folder id
1HZo9DtfnUBxmZ5VgrvjX3YigBjuAkYU5;20 release files hash-verified on mounted Drive.
START HERE updated. Cloud metadata confirms VPK/ZIP parent and sizes.
Latest root logs still Sep13 01:57 Moscow, loader r230; performance SHA256
E64594AA021680A51431CDD7A2B5A6FEB7BF60BA4DD6D86F432C30C81C3F87F6,
byte-identical to r231-stability input.10 sessions (4r227,6r230). Final960x544 cap24,
program link max838540us, watchdog paused10, output/mixer failures0. No r233 run.
VPK/logs and shit contains older r219 loader/Sep10 logs. No newer logs discovered.

## Current candidate / r232 — community-writable cache (2026-09-13)

User explicitly wants Vita to append to ONE shader cache file and to replace it
with newer community files easily. r231 already appended to data/cache/programs.bin,
but merged bundled missing records every boot. r232 makes existing file authoritative:
cache_init first tries RDWR|CREAT|EXCL, captures created_cache on success; otherwise
opens existing RDWR (noCREAT), thenRO fallback. import_starter_cache returns unless
created_cache. No stat race; existing zero-length file becomes empty writable MPC1
header without bundled seed. Missing file gets validated383-program starter once.
Compatible community programs.bin replaces exact path ux0:data/mcsm/cache/programs.bin
WHILE GAME CLOSED, relaunch reindexes. Existing appends/flush/checksum/recovery unchanged.
Unknown fileformats still preserved. No overlay or runtime hot replacement support.
Existing legacy per-key fallbacks remain. No engine/input/pacing/streaming changes.

Publicversion1.5/SFO01.50; r232markers. docs/SHADER-CACHE.txt added and packaged as
SHADER CACHE.txt. Optional community-cache/programs.bin in updateZIP is the SAME
383-program starter, NOT new community data. Kept outside auto data-install tree
so extracting update won't overwrite a newer cache. README and r232changelog updated.

Build clean, static source/binary/ZIP checks passed.8 existingfiles changed vsr231,
328 unchanged,2added docs.338-file sourceZIP. Native engine/VitaGL unchanged.
VPKonlyebootchanges fromr231,seedbyteidentical. No game/tests/emulator/Vita run/contact/install.
Evidence _AI_OUTPUTS/Codex/reviews/r232-cache; cache_init/owner ARM disassembly retained.
Source inspector initially expected debug-only l_info string in production, corrected
inspection (string compiled out); no code workaround. Optional logging remainsfolder-only.

Artifact _AI_OUTPUTS/Codex/vpk/r232/MCSM-1.50-r232-CACHE.vpk 3782253bytes
SHA8E4E677A5DDB8DF371D904A0A0ED025BBED11C9755991FDDAB16AAFE78F16FD3
ELF09BF87FFE23BC84E06EDCCA64F0FA740DD811352881E9B28171817407042E662
Update _AI_OUTPUTS/Codex/vpk/MCSM-1.5-r232-Cache-Update.zip3929505bytes
SHA271B63523693C8312417AC204AFF636D729D0C13049F9083C5FABCFBAF079DB3
LATEST_SHARED updated.16 mounted Drivefiles SHAverified underMCSM VITA/VPK, including
r232folder/directVPK/updateZIP/START HERE. Priorreleasesretained. Cloud readback confirmed
VPK1DVuq-ANvwdAKCAMPGnQ6ykSKGPpLMos6 size3782253,update
1Ni3KaZH2gb_Pu0LwjqQtaMPt5mRaENrt size3929505,folder1wWdp3mkUnP2CfaSgciDQw_EEwHzWqiRG.


## Current candidate / r231 — touch, pacing and stutter pass (2026-09-13)

Latest user reported frequent audio silence/repetition with stutters, touchscreen
misalignment after resolution changes, asked to check FPS/settings and release
readiness. Implemented, built, statically inspected and cloud-uploaded r231/1.5.
No device run or perfection claim. Keep remaining hardware checks explicit.

NEW LOGS: actual D:/Мой диск/MCSM VITA/{loader,performance}.log, Sep13 01:57.
loader confirms r230; performance contains10 accumulated sessions:4 r227,6 r230.
Last r230 session960x544 cap24; earlier r230 cap60 and30 correctly loaded.
Last sample: program link sessionmax838540us; audio watchdog paused heartbeats10;
heartbeat maxdispatch3159278us (frame-stamp age, NOT measured handler duration);
hardware audio late/mixer_failed/output_failed0. STREAM_AHEAD filled431 used262.
Several 1-10sec simulation/loading stalls also exist with no shader compilation.
AUDIO_IO short79 recovered0 corrected158 eof79 errors0: not proof79 audio bugs.
Evidence copied at _AI_OUTPUTS/Codex/reviews/r231-stability, sessions.json parsed.

INPUT: native OnFingering0x57de08 converts normalized coordinates to1280x720;
TouchScreenState::UpdateTouch0xd0b31c then maps using screen bounds. DO NOT simply
scale normalized finger input: native input range is intentional. Startup caches
screen bounds before later RenderDevice dimension corrections. r231 invokes native
SetScreenBoundaries when output bounds differ from selected render resolution.
GetSystemPointerPos0x57f210 derives state address+0xabfce0; literal instructions
at+0x18,+0x1c,+0x68 are now guarded. OnMouseEvent0x57ded8 ignores event x/y and
reads pointer synchronously. r231 updates it via native SetLegacyPointerPosition
before dispatch, for compact contact0 only. Other contacts keep native finger.
PlayMode::OnMouseMove/Down/Up use button/cursor/unused, NOT xy; old code passed
pixel x as cursor and used wrong fallback leftbutton. Fixed to native left0,
cursor0/unused0. Edge pixel mappings truncate/clamp width-1,height-1.

PACING: all menu caps20/24/30/60 use vblank cadence;24 alternates2/3 via remainder
60%fps. Integer caps retain3/2/1. No early-wake fudge; late frame no catch-up debt.
Lifecycle reset clears remainder on render owner. Native engine clocks/time/scale,
audio watchdog, FMOD output, dialogue I/O wrappers and animation policy unchanged.
Boot option persistence/indices reviewed; settings remain chord-only/relaunch.

STREAMING: removed r228 optional background read-ahead worker and its queue.
169/431 prefetched windows not consumed by final logsample; extra IO can contend
with required audio/scene reads. Net device effect unverified. Retain demand
sequential64KiB windows,1MiB cache,header/overlap reuse,r228 recency fix,all IO
lifecycle/reopen contracts. Existing async telemetry format now reports zeros.

CACHE: VPK now includes shadercache/programs.bin copied byte-identically from
existing mcsm/cache/programs.bin. 726616bytes,383 distinct validated records,
SHA180A56C8CE5107C0AE7CF600785C2901FB52E56D33D2BE673D0602CD2EBC8EA4.
Startup validates entire seed headers/bounds/checksums/footers before writes,
merges only missing exact source/optimization keys through existing append code;
never replaces existing user records. Startup-only RAM grow,4MiB prefix ceiling.
No per-frame allocation policy changes. Unknown/unseen shaders still compile;
seed cache coverage/performance benefit on user's scenes not yet verified.

Static review:12 existing files changed vs r230,322 retained; add seed+changelog.
Original libGameEngine SHA49FB717EB6336A532B511EAF1D93477C751E2CEFA5C1E42F14A1B41A0441FF3D
and VitaGL SHA EA9110D0941EB961E09DA90F4BE034F0AAFEAAE83D8ACE03B69A889FE0F5C913 unchanged.
Production build no warnings; VPKCRC/SFO01.50/MCSM00001 verified. VPK only eboot
changes plus seed addition. Input helper/importer inlined into their owners;
compiled disassembly saved. No testsuite/game/emulator/Vita execution/contact/install.

Artifact _AI_OUTPUTS/Codex/vpk/r231/MCSM-1.50-r231-STABILITY.vpk 3782273bytes
SHA71FFB072F4BE515C3AF8160EEAC9DC79744D48C2F4EFC387307EACB1C6A11A5D
ELF D0740C6CAACEF7DAEB6735FA6A037013FBBDD24B640741D71CAB693BE47B19B6
Update _AI_OUTPUTS/Codex/vpk/MCSM-1.5-r231-Stability-Update.zip 3783360bytes
SHA C4C9DB71BB8CA239E6C76EB45E621D413A74559357B2E41A6D463A134B23510D.
336-file sourceZIP,ELF/eboot,README,START HERE,changes/staticreview/SHA256SUMS inr231.
LATEST_SHARED/vpk/mcsm_latest.vpk matches. 14 mounted-Drive files verifiedSHA.
Cloud readback confirmed VPK11zvxXjQUR01AkvIRDYb2Ii8WjRt8x8T4,
update1F8aEV8TdBJPyHhHi2HBCzULEBajXIxfa, releasefolder r231
1Ddmdw7JN3gmBbo8gOA4UPCVHFThRTXlt in MCSM VITA/VPK. RootSTART HERE updated.
Prior VPKs retained. No resolution/visual reduction. Logging still folder-opt-in.
Remaining: device touches allresolutions,cap24cadence/20/30/60persistence,affected
dialogue/heavy scenes,suspend/resume. Do not claim all audio interruptions fixed.


## Current candidate / r230 — discovery, cleanup and chord-only settings (2026-09-13)

User reported whole com.telltalegames.minecraft100 and standalone files folders
inside ux0:data/mcsm were left untouched (confirmed via clarification). Also
requested cleanup, no next-chapter/starting banner, settings ONLY through the
L+R+Cross+Down boot chord. Implemented, built and cloud-uploaded r230 / 1.5.

Confirmed r229 weaknesses: directory-entry type fields used without stat fallback;
root Net/assets skipped wholesale; depth>=8 silently skipped. r230 uses actual
stat type metadata for descent/files, scans recognized chapter payloads in root
Net/assets, allows24 levels and reports a depth error. Actual cause on the user's
card is still unproven: available root Drive loader.log is r227, no fresh r229
log was supplied. Do NOT claim a reproduced r229 hardware failure. Whole supplied
Chapter2 com.../files/Net inventory has43 supported archives/descriptors plus
Temp metadata. Original local game data was inspected only, not moved/modified.

Importer destination groups are preflighted globally. Identical duplicates are
compared byte-for-byte through EOF using128KiB temporary memory, with source and
reference size/mtime/ctime verified before/after. Different copies stop BEFORE
moves. All primary moves must finish before any redundant input deletion. Source
and retained target identities rechecked at removal; retained target never
overwritten. Nonexisting-target groups retain their first source as leader,
capture its post-rename identity, then remove only matching redundant sources.
Plan stays2048 max moves. All boot-only, before native workers.

Cleanup removes empty wrappers within mcsm, keeps canonical chapters and root
Net/assets. Known com.telltalegames.*, minecraft100 and files wrappers with only
leftover metadata are renamed (no bulk copy) to unique numbered directories in
assets/runtime/import-leftovers. Full recursive inspection refuses to archive
any remaining .ttarch2/.lua/.obb/.pack/.apk/.zip/.rar/.7z/.new/.part/.tmp file.
Unknown metadata and downloaded save bundles are preserved there, not imported
into game saves. A bounded256 wrapper list also cleans leftovers from earlier
or interrupted imports when no new files need moves. Protected directory names
remain mods/runtime/User/Temp/saves/savedata/cache/shadercache/logging/settings.
Exact loader-owned AUTO-SORT.txt instructions updated; custom files preserved.
Optional telemetry_stamp IMPORT r230 reports checked/recognized/planned/moved/
duplicates/ok only when the existing logging folder opts in.

Native-menu settings bridge removed: patch.c loses ONLY the settings include,
bootstrap dispatch and init call. ingame_settings.c now retires our exact old
descriptor by byte match. A custom same-path descriptor is preserved. Packaged
runtime/vita_settings.lua is inert, with no Menu_Create/Insert/require wrappers.
Boot menu persistence/mod toggles/scroller and four-button chord unchanged.
Setup chrome shows 1.5 / R230 so installed build can be identified explicitly.
Short progress stages under400ms do not flash a setup screen; actual long work
and errors still provide feedback. No starting-game/next-chapter function exists;
ELF checked for the old text; pic0/startup/bg images inspected, no such text.

Production build clean (initial misleading-indentation warning corrected).
Static source/binary/VPK inspection passed:12 existing files changed vs r229,
321 unchanged; patch.c diff limited to settings bridge removal. Original native
engine SHA unchanged. VPK list/CRC checked, only eboot and inert settings Lua
change; SFO remains01.50/MCSM00001. Directory scanner disassembly calls stat;
compiled sorter retains fread/memcmp/fgetc/rename/remove. same_bytes was inlined
(not a missing implementation). No testsuite/game/emulator/Vita execution,
contact or install. On-card scan/cleanup and quiet-boot behavior remain unverified.
No graphics/resolution, streaming, clock/audio/animation policy changes this pass.

Artifact _AI_OUTPUTS/Codex/vpk/r230/MCSM-1.50-r230-IMPORTFIX.vpk (3,639,067 bytes)
SHA256 D2D4FF8428564A8B4E7A8606C7E7D5919B8B7544DD41AC47E877B901B41B916D
ELF 47B6E0756491EC4D9BA695B771A05FEEFD2DFDA2C88F178E0FB343B1A8B9F9DC
Update _AI_OUTPUTS/Codex/vpk/MCSM-1.5-r230-Import-Fix-Update.zip (3,640,189 bytes)
SHA256 71005E08CA2990D0D6051C83471D835062B8D131F096BA1140A85DC93D2E9B94
334-file source ZIP, ELF/eboot, instructions and STATIC-REVIEW in r230/. Evidence
scripts/diffs/assembly at _AI_OUTPUTS/Codex/reviews/r230-importfix/. LATEST_SHARED
mcsm_latest.vpk matches. All12 release files hash-verified on mounted Drive.
Cloud readback confirmed direct VPK1Wcf2iq-Xmh_TsRPrs1cEy00xkriHFvzd,
update1e1cwUaNTxz0ojvIYoEiXgEoYft1Y_cse, folder1vzCnGfm7wzsshaomPF6SckloRGTHKIZK
(MCSM 1.5 r230 Import Fix), START HERE1354bytes in MCSM VITA/VPK. No large data
kit redownload needed. Old VPKs preserved; earlier deletion was approval-blocked.

## Current candidate / r229 — mixed chapter autosort (2026-09-13)

Latest user asks to drop chapter data anywhere in the mcsm root or chapter
folders and sort it automatically. Implemented and packaged r229; public1.5.

New startup organizer replaces r228 per-folder flattening. Scan mcsm root and
unknown download wrappers, chapters root, and all chapter subfolders (up to8
levels from mcsm,6 below canonical chapter folders). Name recognizer only uses
MCSM_android[_/-pvr_] and _resdesc_/_rescdesc_ archive/Lua families with a unique
101..108 ID, with digit/delimiter boundaries. PowerVR filtering retained.
APK/base OBB candidates routechapter01 by pinned size+extension; original exact
SHA256 validation still follows. Single-episode complete-core NCTT/ZIP-form OBBs
and packs use bounded directory-only classification, no bulk data read/extract.
Bounds:4096 container records,1MiB name table, all offsets range checked. Mixed
or unknown/unreadable containers returnunknown; original importer/mount decides
acceptance later. Existing importer/converter/core-completeness code unchanged.

One global plan of at most2048 moves, case-insensitive destination preflight
before any renames, recheck each source type/size/mtime/ctime and destination
absence before same-card rename. No overwrite; interrupted sequence resumes
remaining files. Remove only empty wrapper directories inside mcsm; retain all
canonical chapters. Already sorted loose files skip extra per-file stat and
plan allocation. Sorting is boot-only and completes before native workers.

Protected directories: mods,runtime,User,Temp,saves,savedata,cache,shadercache,
logging,settings at any depth; assets and Net at mcsm root (existing installed
content). A downloaded wrapper's Net/assets is scanned. Hidden folders ignored.
Unknown files remain; outer RAR/ZIP/7z need extraction. No blanket compatibility
claim. Folder label never determines an episode. Original local chapter inputs
were inspected only, not moved/modified. All supplied ep2-8 loose names matched
their episode except Chapter7 folder contains JesseMale105_dlog (routes5).

Build clean; static source/archive/binary inspection passed. Nine existingfiles
changed vs r228,323 unchanged; original gameplay timing, renderer, animation,
streaming/OBB r228 changes untouched. VPK entry list/CRC and SFO01.50 checked;
ONLY eboot.bin changed vs r228 VPK. No testsuite/target execution, game/emulator,
Vita contact or installation. Speedup and on-card restart/rename need device
verification. No new runtime/performance logs were generated by r229.

VPK _AI_OUTPUTS/Codex/vpk/r229/MCSM-1.50-r229-AUTOSORT.vpk (3,640,048bytes)
SHA256 9D1F775C3075C01CF6E7DB5B31C50C868FC4EF4E24A474C7B4F5F529893B3457
ELF 1998054DD9BD816BE5465E7184076C472C96D95B9B2FCC8B471DBBE55A8CBE1A
Update _AI_OUTPUTS/Codex/vpk/MCSM-1.5-r229-Autosort-Update.zip (3,640,717bytes)
SHA256 2C5B2D074867EC148D87979F0D0D53C4FC5606F05FD1B404F192BEE6FC88959C
333-filesource ZIP,ELF,eboot,README,changelog,START HERE,SHA256SUMS,staticreview
are in r229/. Evidence scripts/diff in _AI_OUTPUTS/Codex/reviews/r229-autosort.
LATEST_SHARED/vpk/mcsm_latest.vpk matches. MountedDrive copies all12 release
files hash-checked; directVPK/update in D:/Мой диск/MCSM VITA/VPK. Newrelease
folder MCSM1.5r229AutosortUpdate (spaces in actual name) cloudID
1V6DZ3ERS0w1FREGfgBRmSAXZyvKTgMon. Cloud readback confirmed direct VPK
1Gn8t9fkN2_MX1GcVLiut0yJkCkrHmCDa (3,640,048 bytes), update ZIP
1n65gpgk0XKdpt0sKT3D45sVMPpH3vozE (3,640,717 bytes), START HERE 1246 bytes.
Retain existing base/chapter2kit; no redownload. Earlier old-VPK deletion was
blocked by automatic review; oldfiles remain, do not bypass by deleting.


## Current candidate / r228 — streaming and content management (2026-09-12)

Latest user asks: remove routine startup splash, speed OBB verification, require
L+R+Cross+Down for boot settings, scroll mods, flatten nested chapter downloads,
remove next-chapter text, prioritize stutters without resolution/visual changes.
Public version remains 1.5 / SFO 01.50.

Read NEW r227 logs from D:/Мой диск/MCSM VITA/performance.log and loader.log
(parent of VPK, not the old r222 logs folder). Copies and parsed 5-second windows
are in _AI_OUTPUTS/Codex/reviews/r228-stutter/. Two sessions; main findings:
asset reads up to 84.508ms, big loading stalls, final scene ~41.566ms/frame,
render-inclusive29.960ms (includes pacing), native skeletal7.101ms. Shader cache
restores29, compile-event0; buffer GPU fences0. Native step=actual scale1.0.
Do not call render-inclusive a GPU utilization measurement.

Implemented: removed starting-game/next-chapter splash and unused LiveArea
configurator launch; only four-button boot chord (manual in-game Options entry
retained). Release setup's4MiB display memory before graphics init. Boot mods
scroll with scrollbar; native menu uses its own JumpScrollList, inspected from
original menu bytecode (six visible entries). Mod folder titles/toggles unchanged.
Chapter import plans case-insensitive duplicate checks before same-card renames
of APK/OBB/pack/ttarch2/Lua files to immediate chapter root. Six wrapper levels,
bounded2048fileplan, no overwrite, remove ONLY empty wrappers, interrupted
moves resumable. Flat folders skip move-plan allocation and per-file metadata.

OBB: same r227 exact776 SHA256 digests and receipts, but first tries user-mode
sceSblDmac5Sha256Digest on 4KiB-aligned buffers; any rejection/mismatch rehashes
same bytes in libsodium and disables hardware path this boot. Every chunk and
EOF still authenticated. Existing receipts skip all hashing. Speed unmeasured.

Streaming: keep16x64KiB cache (1MiB), accept demands through64KiB instead32KiB.
After consuming half a full window, optional one worker can prefetch next range;
at most2 queued/inflight, clamped at physical EOF, duplicate-coalesced. Demand
never waits for worker; busy/hot cache entries skipped, original read/error path
retained, physical owner's suspend/reference/reopen used. Failure to create
worker leaves old sync behavior. New STREAM_AHEAD_SESSION counters
queued/filled/used/skipped permit A/B evaluation. Extra card traffic remains a
real unmeasured tradeoff. Fixed old cache timestamp bug: hit/fill recency uses
CURRENT clock, not request-start timestamp; candidate age likewise current,
avoiding unsigned underflow/fresh data appearing stale across concurrent reads.
Removed redundant GameRender::RenderFrame dimension-only hook; kept remaining
dimension repairs, GPU ownership/guards, shader/uniform caches and native timing.

Production build and Lua5.2 syntax passed. Static source/compiled-binding/VPK
checks passed:17existingfileschanged,314 retained vs r227 source ZIP, only eboot
and runtime/vita_settings.lua differ in VPK. No testsuite, target/game execution,
emulator, Vita contact or install. No claimed10x/fps/perfect-stutter proof.

Artifact _AI_OUTPUTS/Codex/vpk/r228/MCSM-1.50-r228-STUTTER.vpk (3,638,419bytes)
SHA256 781D6B77A461C18BF5F06A68E6A087761E4B246F0E50C6F2E686825A1DC2DF4F
ELF EF53880C1DDBA5AC35C75C95BC6A24153B0A9A92F0707EAEFAEEC7E2406C4800
Update _AI_OUTPUTS/Codex/vpk/MCSM-1.5-r228-Streaming-Update.zip (3,640,285bytes)
SHA256 01A6A11270174A530C1B44A70B874B7707A79FC95EEC6C6C312A5BA49B82BD48
332-file source ZIP, native ELF, eboot, changelog, instructions and static review
are in r228/. _AI_OUTPUTS/LATEST_SHARED/vpk/mcsm_latest.vpk matches. Mount copies
in D:/Мой диск/MCSM VITA/VPK plus MCSM 1.5 r228 Streaming Update subfolder.
Direct VPK/update mounted hashes match. Cloud confirmed: VPK
1ttJnVC2lqaNwT3CU0jPm0Sf8gkrWxDn-, update1qjXK9otewtGvqrhvCM1Li9XBQQmsUwz_,
release folder15cf5TY2MNwEuwADpTOvfjs3hPVuHqf0u.
Keep existing data kit; no1.6GB redownload. Old VPKs retained; earlier deletion
blocked by automatic review, do not retry deletion to bypass it.


## Current candidate / r227 — setup fix, version locked at 1.5 (2026-09-12)

User reported "could not read a chapter folder / check memory card" and asked
for much faster main OBB checking, keeping version 1.5. No new game logs read.
Confirmed linked newlib bug: opendir -> _open_r(O_DIRECTORY) maps a failing
__is_dir (including missing directory) to ENOTDIR. Missing optional legacy
assets/chapters therefore failed fresh folder-layout installs. The new mod
catalogue had the same absent-legacy-root bug. Both now use a content-only
stat-before-opendir helper; real errors retain path/error-code reporting.

First main OBB verification: 776 pinned SHA256 chunks, 1 MiB except final
1,022,932 bytes. Two boot-only native hash workers, three 1 MiB buffers and
sequential sceIoRead overlap CPU hashing and card IO. Manifest derived/verified
against original full SHA256 C4EFFC61...0449FD. Every byte and EOF checked.
Workers drain/join before any buffer/semaphore release; init failure returns to
old serial whole-file SHA256; read/hash failure rejects input. Current global
semaphore wrapper is a native pass-through for these non-GC semaphore IDs.
Existing receipts stay ABI-compatible; compare fields instead of padding, validate
whole records and .new/.old recovery receipts, re-stat before publishing receipt.
Unchanged old verified OBBs can skip hashing after upgrade. Speedup unmeasured.

New sources: obb_verify.c/h, generated main_obb_hashes.h. Changed content_layout.c/h,
game_data.c, mods.c, stamps/CMake/docs. Source comparison against r226 confirms
319 packaged files unchanged; gameplay/audio/renderer/timing/worker policy intact.
Public SFO still 01.50, app/trophy ID MCSM00001. No version increase beyond 1.5.
Production build clean; static source/manifest/native-error-path/compiled-binding/
VPK checks passed. No test suite, game/native execution, emulator or Vita contact.
Device chapter boot and actual verification timing still need confirmation.

Release: `_AI_OUTPUTS/Codex/vpk/r227/`.
VPK `MCSM-1.50-r227-SETUP.vpk`, 3,636,087 bytes, SHA256
`FA8315A3822625EE7D0352FB8439602CD4267CC06EBA2EE05D299689F00C7242`.
Small update `_AI_OUTPUTS/Codex/vpk/MCSM-1.5-r227-Setup-Update.zip`, SHA256
`332C0C01ED6E13F3DC2A6F237355A6AC36C780E4B31AD06C699BCE135F62A8FB`.
Install VPK over existing tester kit; keep base/Chapter 2 data, saves and cache.
No need to re-download the 1.6 GB data ZIP (which still contains its r226 VPK).
Source and static evidence included in r227 release folder; local latest shared
VPK updated. Mounted Drive MCSM VITA/VPK has direct VPK/update ZIP plus
`MCSM 1.5 r227 Setup Fix` folder and updated START HERE.txt. Old files retained.
Evidence/scripts: `_AI_OUTPUTS/Codex/reviews/r227-setup/`.
Cloud filenames/sizes verified; mounted SHA256 match local artifacts.
VPK: https://drive.google.com/file/d/1-lj5_yUer82AeqfOzkccs_D7DhV9Yv0d/view
Update ZIP: https://drive.google.com/file/d/1zvr1yEcRY6O1ivb6Wwr9apcqvq_c2v9r/view
Source/review folder: https://drive.google.com/drive/folders/1Cev05RlXc6fZMqAFZZoHs-UQuvt4Z4TF

## Current candidate / r226 — individual mod folders (2026-09-12)

Follow-up packaging request: user explicitly requested a full tester kit with
their game data and Chapter 2 only, plus very short instructions. Built
`_AI_OUTPUTS/Codex/vpk/MCSM-r226-Tester-Kit-Base-and-Chapter-2.zip`:
1,599,410,887 bytes, SHA256
`CADCE105CC65F7F3E21DF73E1B43CDF0518A9922200903AEFB8C95C2346CF78B`.
Includes supported APK/main/patch under mcsm/chapters/chapter01, all 43 Chapter 2
files (804,038,370 bytes) under chapter02, both supplied mods and r226 VPK.
No Chapter 3–8 data, saves, existing preferences or old runtime logs bundled.
Source APK/OBB fingerprints match the loader. Chapter 2 hashes match original
user data under chapters/chapter 2/.../Net; archive index ranges and descriptor
references checked. Every packaged payload was read back and hash-verified.
Evidence: reviews/r226-folder-mods/package_data_kit.py, data-kit-result.json and
data-kit-packaging.log. No new executable build or device run for this packaging.
Copied to mounted Google Drive MCSM VITA/VPK alongside
`SETUP - Base and Chapter 2.txt`. Cloud sync completed; connector listing confirms
the archive's name and exact 1,599,410,887-byte size. Local/mounted SHA256 match.
Download: https://drive.google.com/file/d/1pe7bTFrKgYl8QpdWn0KAaKuRwjsHN1tk/view
See `reviews/r226-folder-mods/data-kit-delivery.json` for cloud readback evidence.

User requested one toggle per mod folder, default on, titles from folder names
only. Implemented in startup Settings > Mods and native Vita settings > Mods.
Each toggle saves immediately; restart applies it. Enabled folders alone are
scanned/registered, including nested loose files and archives. All-off clears the
old generated descriptor. A hidden `.mcsm-disabled` directory stores an off
selection inside that folder; rename preserves it. No title/manifest parsing.
Old global Mods field remains for preferences ABI, but no longer gates loading.
Top-level loose files must be inside a named mod folder. Maximum 128 mod folders.
Legacy matching folder names share a toggle; the current root's marker wins.

Changed source: mods.c/h, boot_settings.c, setup_screen.c/h,
ingame_settings.c, vita_settings.lua, two build stamps, CMake version comment/docs.
Source comparison against r225 confirms gameplay/audio/timing/rendering/streaming
code retained. Production build had no warnings. Lua 5.2 parsed without executing
it; native lua_pushstring export, final linked APIs and package CRC/content checks
passed. No test suite, game/native execution, emulator, Vita contact or new logs.
Native menu interaction/mod appearance still require hardware validation. Startup
font is basic Latin; native menu receives full UTF-8 folder names.

Evidence: `_AI_OUTPUTS/Codex/reviews/r226-folder-mods/inspection.json`,
`lua-syntax.json`, `build-production.log`, `source-from-r225.diff`.
Release: `_AI_OUTPUTS/Codex/vpk/r226/`.
VPK: `MCSM-1.50-r226-FOLDER-MODS.vpk` (3,608,688 bytes).
SHA256: `E78328C63540E10307D13F126DC9C30E999E521AD8D436E1293DD47FC3035029`.
Complete kit: `_AI_OUTPUTS/Codex/vpk/MCSM-1.50-r226-Complete-Test-Kit.zip`.
SHA256: `2FA66AC98C85174DE0FC39E79D0B6122BC99B75828BC3887E7C923A28024EB01`.
Both supplied mods remain in separate folders (58 textures + four meshes), on.
Local latest shared VPK and mounted `D:/Мой диск/MCSM VITA/VPK` copies hash-match.
Cloud VPK metadata confirms r226 filename/size:
https://drive.google.com/file/d/1PjFxJkG6VyOBvY_gib8ZfDNpDNpxRvME/view
Kit folder: https://drive.google.com/drive/folders/12KuXWAaz8qF8CbEgbkA0ZBpZa0_xyQjH
No deletion of old VPKs attempted. Inherited dirty repo remains; no reset/commit.

Latest read-only follow-up: built-in cache/data review is recorded at
`_AI_OUTPUTS/Codex/reviews/native-cache/REVIEW.md`. Inspected 90 archive indexes,
169 preload entries (137 distinct names), Android disk-cache vtable stubs, and
the existing 383-record Vita program cache. No runtime logs or native execution;
no source/cache changes or new VPK. Native persistent disk caching needs a real
Vita platform backend and invalidation; do not simply force its return values.

## Current source-review candidate / r225 (2026-09-12)

Latest explicit request: review old source and engine overrides without new logs.
This supersedes the previous logs-blocked posture for this completed source pass.
No game, test-suite, emulator, Vita install or device contact was executed.

r225 removes Metrics clamps and repeated animation-policy forcing, restores the
native audio timeline query, omits optional diagnostic veneers when logging is
off, fixes clock_getres null/invalid queries, improves uniform-cache eviction and
program invalidation, and avoids unrelated stream-cache locks with atomic hints.
Native timing units, suspend anchors, GC functional slices, actual shader data,
GPU ownership, display settings, mods, chapters and saves remain as in r224.

Read `MCSM_VITA_RELEASE/CHANGES_2026-09-12_r225.md` for exact override decisions.
Review evidence: `_AI_OUTPUTS/Codex/reviews/r225-source-review/`.
Production build has no warnings. Source/ELF/native/VPK static audits pass.
Release: `_AI_OUTPUTS/Codex/vpk/r225/`.
Full kit: `_AI_OUTPUTS/Codex/vpk/MCSM-1.50-r225-Complete-Test-Kit.zip`.
Copies in `D:/Мой диск/MCSM VITA/VPK` and shared `mcsm_latest.vpk`.
Cloud folder: https://drive.google.com/drive/folders/1QPK2uq0LP602wMoTZqXFWskXdyJCKRqG
Cloud VPK: https://drive.google.com/file/d/1V8im3KDBVMZooBu18ENc4JkB7GnX8ODZ/view
Cloud complete kit: https://drive.google.com/file/d/1CnxhZnjfghPcNobBqPlWz1P9SxTPVwr0/view
Cloud filenames/sizes verified through connector; hashes verified locally and on
mounted Drive. See `drive-delivery.json` in the r225 review evidence.

- VPK SHA256 `40650A28A48A9F9B0C68630EF734D38F364D0BE28470F06F5D8D508E5D0EB6E9`
- ELF SHA256 `E52E5BFCA14C5B08F81D1D520A01C9C571CA8A6D928A0C914753D62E9B4772CF`
- Full kit SHA256 `CF5687EF568C2A6A779743E179035C80D1EFF0EFBA88A4EF3AEBEFD1519C554E`

No measured FPS or complete gameplay-fix claim. Broad hardware outcomes remain
unverified; do not mark that broad goal complete from this source review.
Repository stays inherited dirty. Historical r224 handoff follows.

## Current 1.5 prerelease candidate / r224 (2026-09-12)

Broad prerelease goal is BLOCKED on r224 device feedback after three goal turns. Implementation/kit progress is delivered,
but actual FPS/loading gains, native Options behavior and gameplay reliability
have not been demonstrated on Vita. Do not mark the goal complete from build/static
checks. No agents or test-suite/game/native/emulator/Vita execution or device
contact. Latest supplied runtime evidence remains r222. Do not redo old fixes
or add speculative GPU/clock overrides merely to fill an automatic goal turn.

New controls share the existing FPS/resolution preference record and startup
screen; a native Lua Options extension accesses the same choices during play.
Includes both supplied mods (58 textures + four meshes), root chapter01–08 folders,
legacy folder migration, internal checked preferences, minimal setup UI, and
**logging/ folder presence at boot** as the diagnostics switch/destination.
Cache flushing is independent of logging. Whole-block compressed assets use
libdeflate 1.26 with four exclusive preallocated contexts and native miniz fallback.
Native animation/audio/suspend, renderer ownership and trophy sources are retained.

Release: `_AI_OUTPUTS/Codex/vpk/r224/`.
Full kit: `_AI_OUTPUTS/Codex/vpk/MCSM-1.50-r224-Complete-Test-Kit.zip`.
Shared `mcsm_latest.vpk` and mounted `D:/Мой диск/MCSM VITA/VPK` now contain r224.
Cloud VPK: https://drive.google.com/file/d/1uH7eF5g_MzLBmMrtw5jAjLotjrtCje8O/view
Kit folder: https://drive.google.com/drive/folders/1BMTlxVHscpFfTjuWYdp8BjiqXTatFh5q
Old r222 remains: prior automatic review rejected its deletion; do not bypass it.

Final (includes old-runtime migration even when preferences created destination):
- VPK SHA256 `19D739EF7A491A1F04A1D04FD985B64B6B76D98161DB8A1F948EC6F1B332313F`
- ELF SHA256 `D2EB15CBDC3CB077876B60989C1FC3D1724851FDDC6431D8BBE5E6AC442D3338`
- Complete kit SHA256 `075931E00E276ECA0A0E6F9EC7FFA59A448028140998AAAB84310AB6DBE954DE`

Evidence: `_AI_OUTPUTS/Codex/logs/r224-prerelease/`. `current-audit.json` and
retained renderer/texture/job/static reports bind to the final ELF. Some inherited
audit filenames still say r223 internally but live under r224 and record the actual
final SHA. `logging-review.md` describes an EARLIER checkpoint, not the delivered
binary. Source archive has 326 files. All 62 supplied mod files are hash checked.
Google Drive connector now works (metadata uses `fileId`, not `file_id`).

## Current r223 handoff (2026-09-12; supersedes r222)

User requested stutter/streaming improvements, per-chapter removable folders,
mods including Downloads/Test 2 Textures.rar (58 loose d3dtx), and further CPU/GPU
loading improvements. No game/native/emulator/test-suite/device execution or
contact. No agents. Resolution, rendering settings, timing/audio/animation,
CPU affinity and GPU ownership unchanged. Worktree still inherited dirty.

New logs are Drive ROOT MCSM VITA/loader.log and performance.log, frozen in
_AI_OUTPUTS/Codex/logs/r223-runtime. Loader SHA7F7C27EB51154B478B09B909E6DBA05D29A5B311DB5712AD1D7903C8452DED77,
perf7492491D59BE04EBC9B49C88A8F2DA4A64E84C026C142333B6DA9E1FDD3AFB7F.
Two r222 sessions (319 and27 windows) plus older appended sessions. Long loading
hitches correlate with asset reads; no inspected GPUbufferfence waits, no GPU
surplus borrowing, no audio late/fail. Existing30fps cap creates intentional
pacing. Do not sum overlapping simulation/render scopes into utilization.

r223/1.74 CONTENTSTREAM implemented:
- pack_read_cache: preserve cached prefix across boundary, read only missing tail;
  forward<=64byte header gap permits continuation read-ahead; header-page misses
  first probe stream windows without moving payload marker. Same16x64KiB memory,
  try-lock/native fallback. Short prefix-tail errors retry exact original demand.
  STREAM_REUSE_SESSION overlap_reads/overlap_bytes/header_gap_reads telemetry.
- game_data: create chapter01..08, recursively index OBB/pack/ttarch2/Lua, depth6,
  original names exposed at virtualassetsroot without copying out of folder.
  Nested minecraft100/files/Net/assets accepted. Baseinputs discovered chapter01.
  Prepared chapterOBB.pack staysbesideinput. Loose index handles fopen/stat/VFD/
  dirlisting. Duplicate exactnames rejected;Mali/Adreno names filtered likeimporter.
- mods: boot recursive scan128contentdirs/256archives +native loose files. Distinct
  logical/gameData names, IncludeBase=true needed for archive physicaldirectory.
  Lateralphabeticaldirhigherpriority. GeneratedLuaatomic/nochange-no-write/remove
  onempty. RAR/ZIP/7z prompts extraction; folder %,[],() rejected because vanilla
  ProcessDir uses raw Lua pattern. Native-format assets only; not universal PCmod
  conversion. Nativeembeddedassembler extracted atfile0xf75188,8965bytes; AddSet
  b6bec0/LocateResource b6dea8 confirm priority. No override of nativeassembler.

Final artifacts _AI_OUTPUTS/Codex/vpk/r223, sourcezip274files; all nonEBOOT/SFO
VPKpayloadidenticalr222. VPK3713616bytes SHA7B36D26706A13FEDD1DB9DF04A36D76B38B6857DC51563D35F72843E55B22267.
ELF763B403B67F5ED2F8CF9F9BF8B31D31C4A4D6F5F9265BDCE795D456EBD218820.
Productionzero warnings; retained132+44mip26storage44layout41GPU33balance56job35uniform,
continuation/link/archive audits passed. Finalreview static-review.md; no measured
FPS/stutter result. Glyph sectiontotals/textureversion5 checked;58filesunchanged.

Delivered mounted D:/Мой диск/MCSM VITA/VPK:
MCSM-1.74-r223-CONTENTSTREAM.vpk, MCSM-r223-Chapters-and-Vita-Glyphs.zip,
START HERE.txt (rewritten correctsetup/chapter/mod instructions), r223changes.
Copiedhashesverified, inputlogsunchanged. CanonicalLATEST_SHAREDVPKupdated.
Driveconnector list_folder returned Unknown tool and catalogskillpathmissing;
filesystemmountedcopyused, remotecloudsync NOT independentlyverified.
IMPORTANT: Oldr222VPK remains. Exact removal retry was rejected by automatic
approvalreview with 'blocked by policy'. User told separately incommentary;
do not claim oldremoved orsoleVPK. No permissionrequested/no bypass attempted.
Oldr222notes removed onlyaftermatchinglocalarchive. Handoff/manifest recordsblocked.

## Current r222 handoff (2026-09-10; supersedes r221 delivery)

User asks further CPU/GPU job distribution optimization. No new device logs:
mounted inputs still r219, hashes match frozen r220-runtime. No agents,
game/native/emulator/test-suite/Vita execution or device contact. No resolution,
visual, animation/math, audio, input or lifecycle changes in this pass.

Implemented r222 /1.73 JOBBALANCE:
- pthr: confirmed usable core count (default3,4 only after accepted affinity),
  fallback mask3 overrides concurrent success. sysconf ONLINE97 uses this count;
  CONF96 still4. init.c confirms affinity BEFORE Android constructors can cache
  online count. Existing game/audio/worker affinity and priorities unchanged.
- new utils/job_dispatch.c/h: complete 48-byte native PlatformSemaphore::Post(int)
  fingerprint at58544c checked before one-time hook_addr replacement. Native
  constructor verified self owns4byte sem_t/UID pointer. For count>1 use counted
  sceKernelSignalSema, same n credits; successfulcountedcall returns, failure
  fallsback nativeindividualattempts. count1tailcallsoldwrapper,count<=0noop.
  Native ThreadPool_Default::SubmitBatch c7df04 unlocks queue BEFORE posting
  count. JobScheduler queues/dependencies/transitions/threadcountpolicy retained.
  New JOB_DISPATCH_SESSION installed,batches,kernel_calls_avoided,bulk_failures,
  available_cores. Single-post workload gets no batching benefit.
- patch.c GPU surplus donation BEFORE existing coldreclaim on4MiBbudgetpressure.
  Exact size owner+native,validptr,existing vb_storage_idle predicate. Requires
  TWOidle spares,detachesone,leavesoneidlewithdonor; recipientmusthaveemptyslot.
  No live/in-flightcandidate,poolbyteschange,allocation/free/wait. Bound32slots/
  request,256slots+8transfers/frame (examined countedonsuccess); shared rotating
  cursor. New BUFFER_SESSION surplus_shared,surplus_scans. Old coldreclaim and
  realGPUfencefallback retained. No gain if no compatible surplus.

Native review artifacts r222-runtime job-groups.asm,job-dispatch.asm,
thread-pool.asm,system-information.asm. Native systeminformation sysconf97 feeds
JobScheduler groupcount (five native threads/group). No blind worker increase.

FinalVPK3709273bytes SHA10647FDADE801CD32C9EE78EF150449D8FF77A8220652A16B8B149B5208EF1B1.
ELF SHA BF0390122B4C0B102F145A730B03DB72551E047F4050CDD9117FF64A94BFE3A8.
Production zero warnings.132retained+56newABI/ownership/link+41GPUcompletion+
33balance checks,retained44mip44layout26storage35uniform,93eligiblecontinuations,
linkcoverage and29objectarchiveidentity pass. Audit failures fixed only stale
stamps/symbol-path expectations and compiler256bound encodedcmp255/bhi; no
runtime failure observed/executed. All final-ELF reports same current hash.
VPKCRC/SFO01.73/EBOOT/allotherpayloadparityr221 verified;273sourcefiles archived.
Artifacts _AI_OUTPUTS/Codex/vpk/r222;one-shotpackage_release.py alreadyran.
Canonical LATEST_SHARED/vpk/mcsm_latest.vpk matches.

Drive3files updatedinplace,soleVPK sameID1XedesWjdng4cq0YEA-wpLSr44bTbLrmC,
upload2026-09-10T19:55:30.858Z;START33.763Z,notes38.008Z. Cloudreadback/mounted
3hashes/soleVPK/inputlogsunchanged verified;delivery+mounted-delivery JSON saved,
manifestcloudtrue/checksumsupdated. No FPS/stutter/sync/crash result measured.
Next compare same-scene r222 device logs, batch/borrow counts, GPUbufferfence
and frame times. Preserve native timing and safety when considering further work.

## Current r221 handoff (2026-09-10; supersedes r220 delivery)

User requested a SMALL improvement to CPU/GPU resource distribution. No new
logs; mounted logs still match r220-runtime frozen r219 input. No agents or
native/game/emulator/test-suite/Vita execution. Resolution/visuals/timing unchanged.

Implemented r221 /1.72 BALANCE: extracted existing engine thread affinity setup
into mcsm_apply_thread_core_mask(role), now also called once at loader run_game
and native FMOD drain_thread entry. Honors gc_core3, all allowed cores, existing
3-user-core fallback on denial. No priority/stack or per-frame scheduling change.
Atomic once-log gate fixes startup race; loader-role logs include actual rc/mask.
GPU cold reclaim can transfer exact-sized >60frame-old spare directly to requesting
mesh under existing4MiB pressure. Donor detached, recipient owns object then swaps
prefix before upload; no alloc/free or byte-total change on donation. Same scan
limits, existing reclaim/fence/completion paths retained. spares_shared appended
counter. No engine math, animation, audio policy or gpu_completion source change.

Final VPK 3707603bytes SHA392E27590229EAD17257EB75664E9158558FFB5AC7E1097D83CAC7C9B5207758.
ELF SHACB0DCEB3B2AD75CBFD6202FFF4ECFAB6FAB9D3CBBD848E8D3CEBD4BD3AB7FE6C.
Production zero warnings;132retained checks+41GPUcompletion+33balance checks pass;
retained44mip/44layout/26storage/35uniform, continuations, link and29objectarchive
identity pass on finalELF. VPKCRC/SFO01.72/EBOOT/allother payload parityr220 verified.
Archive270sourcefiles in _AI_OUTPUTS/Codex/vpk/r221. One-shotpackage script has run.
Canonical latest matches. Drive3files updated in place, VPK ID unchanged,
upload2026-09-10T19:38:50.462Z; cloudreadback/mounted3hash equality/soleVPK/logs
unchanged verified. Manifestcloudtrue/checksums current; evidence r221-runtime.
Hardware distribution/FPS remains unmeasured. Existing gameplay/sync limits remain.

## Current r220 handoff (2026-09-10; supersedes r219 delivery)

User requests deeper loader CPU/GPU optimization, crowded-scene/stutter fixes and
remaining dialogue/animation/lip-sync issues. Clarified speech interruption is
BRIEF SILENCE THEN CONTINUES, not permanent stop. No resolution/visual changes.
No agents used. No native/game/emulator/test suite/Vita execution or device contact.

New logs frozen in _AI_OUTPUTS/Codex/logs/r220-runtime. Loader confirms r219.
SHA loader acb61098a4c337d6510346898aed64c858dd6635511c56b373d365c8422ffc59;
performance f658de5f95dd8de4ddcb34a2b903fc8c7020057200f84a062307bf5b0f92ae47.
Two r219 sessions (46,330 windows), analyze final330, endpoint1654.377s.
Final window19.8fps, 92buffer fences averaging4.982ms/peak27.614ms, skeleton
13.121ms/frame. Sparepool4194224bytes,263170budget-denied session rotations;
120framehitches>100ms. No mixer/output/late-grain errors. AudioIO EOF tails,
no errors. No coredump; no lifecycle transitions in final session. Writable cache.

Implemented r220 /1.71 GPUCOMPLETE:
1. New gpu_completion.c/h wraps existing sceGxmEndScene and notification-region
reset. Pinned swap increments vgl_framecount BEFORE EndScene at+0x86/return+0x8a.
Only that exact successful call with &query_fence/current region records an
exclusive frame boundary/token in8markers. GPU volatile notification read with
wrap-aware token comparison and4frame horizon, DMB SY before return. No new
GPU query, notification, callback or wait. Offscreen sceneReset cannot mark frame
complete; resetQueries invalidates old epoch before its native region zero.
2. patch.c storage-idle predicate uses confirmed exclusive completion, prior
completed fence watermark, or native>4frame fallback. Same-frame buffers remain
protected. Calls completion once after unchanged-byte rejection; vertex rotation
and index fallback use it. Existing actualGPUfence stays when unsafe. Budget4MiB.
3. Bounded coldspare recovery on budget pressure: once/frame,scan<=256slots,
free<=16objects until256KiB threshold(max128KiB final overshoot); lastuse>60frames,
exclude requester/live/recent/UINTMAX. Detach ownership/subtractsize then native
cold glDeleteBuffers immediatefree. GPUcompleted/coldreclaimed events appended.
4. Remove r216 constructor100ms override; native1s retained. Heartbeat helper
returns wall dispatch sample now, not frame anchor; same native store/return ABI.
Frame latency remains read-only telemetry, field renamed frame_observed.
Native msGlobalPause(10679a8) sampled on audio heartbeat to report actual native
watchdog holds (paused_heartbeats count, not number of unique pauses). No new
pause/seek/controller/rate or delta writes. Policy initializer validates/readsonly.

Reviewed deeper native skeleton _UpdateAnimation/_UpdateRoot/PrepareLinearBoneArray,
_GetCurrentAnimation and quaternion/vector transform code, native scheduler and
audio channel update, FMOD callbacks/output, streamcache, pinned GPU disassembly.
Kept attachment/pose update order and native math. Skeleton CPU cost remains;
no safe new pose-skipping/math replacement established. Long-hitch native100ms
delta loss remains, restoring audio policy alone does NOT solve remaining drift.
No actual r220FPS/audio/crash/animation outcome measured yet.

Final VPK3707535bytes SHA DBC0690CBAE6D3D35700D9C46B732651439E89E69C654C1DA95840CF65C69528.
ELF SHA635A4CCCA8FFE79017BAE229C1E629908F1C94CC40A9BD7B7A6771044FC61A2C.
Production zero warnings. Targeted/native timing checks and41GPUcompletion checks
pass; retained44mip/44layout/26storage/35uniform, binarylink,continuations and
29objectarchiveidentity audits pass on finalELF. VPKCRC/SFO01.71/EBOOT/allother
payloads byteidenticalr219. Archive269sourcefiles. package_release.py alreadyran;
do not rerun one-shot mkdir. canonicalLATEST_SHARED/vpk/mcsm_latest.vpk matches.

Drive VPK ID1XedesWjdng4cq0YEA-wpLSr44bTbLrmC updated2026-09-10T19:27:43.440Z,
folder1CYDmhtZ_5fihhw-5xenXikBFxDTYgpqL. START andchanges IDs unchanged, all3
cloudreadback/mountedSHA equality verified, soleVPK, inputlogs unchanged. Manifest
cloudtrue,delivery.json/mounted-delivery.json retained, checksums refreshed.
Next useful evidence: same crowded cutscene r220 logs, GPU_COMPLETION_SESSION
submitted/epochs and BUFFER_SESSION gpu_completed/fences/pool pressure; audio
AUDIO_WATCHDOG_SESSION paused_heartbeats, effective1s policy and remaining drift.

## Current r219 handoff (2026-09-10; supersedes r218 delivery)

User steered after r218 upload: inspect older CPU/GPU code for further real
optimizations. Reviewed patch.c buffer upload/rotation/staging, mesh copies,
per-frame hooks and continuations; glutil.c uniforms/binds; pinned vitaGL draw
disassembly versus newer local source; pthr.c and stream cache. No new device
logs: latest evidence remains r217 frozen in r218-runtime. Resolution, visuals,
GPU lifetime, native animation/audio timing unchanged. No agents used.

Implemented r219 in uniform_pack.c/h and perf_trace.c plus version stamps:
old capture copied every setter input before checking cache. New capture checks
each complete PackCall layout and exact value against owned baseline immediately.
Matching prefix is kept in entry-owned bytes; all changed suffix values captured
immediately, no caller pointers retained. Finish reuses packed prefix only if
whole layout/count/size matches; otherwise replays all calls. pending_values(i)
selects old entry's own metadata length for prefix, pending.data for suffix.
Unknown/overflow replay uses same helper. Materialize prefix before reserve_entry
can free/resize cached storage. Failures/lifecycle/ring-wrap ordering unchanged.
UNIFORM_CAPTURE_SESSION copies_avoided/bytes_avoided excludes materialized prefix;
published once/presentation, no per-setter clocks/atomics/allocations/waits. Final
compiled capture uses inline NEON and no out-of-line equality call. Native draws,
buffers, shaders and math unchanged. CPU traffic reduced; net FPS unmeasured.

Important old-code findings: buffer rotation already avoids most fences (last
r217 window zero); removing fallback fence risks GPU-read overwrite. Bind dedup
previously measured ineffective. RenderFrame generic continuation "unsupported"
is handled by separate validated trampoline; do not mistake it for per-frame
unpatching. Native unweighted mesh/identity/transform copy optimizations already
installed. Thread lock registry cold, published pointer hot. No new GPU shader
optimization safely established from broad overlapping frame timings. See
CHANGES_2026-09-10_r219.md for reviewed paths. Device scopes from r218 retained.

Final r219 / 1.70 CAPTURELESS uploaded, BUILD=2026-09-10-r219-CAPTURELESS.
VPK3706592bytes SHA966398A2D80A359C15574A479552C194E306F7BB75E01E57C23DF0A2CD6E7705.
ELF SHA960FED0C684B91A8047A46BF8558BEB4EBF1C089C448E9024DD0F3BA7FC48F3C.
Archive _AI_OUTPUTS/Codex/vpk/r219 has VPK/ELF/EBOOT/266sourcefiles/manifest/checksums.
Production build zero warnings.132 targeted static checks; retained mips44,
storage26/layout44/uniform35/binary/continuations/archive identity all passed on
final ELF. VPKCRC/SFO01.70/EBOOT and non-EBOOT/SFO byte parity r218 verified.
Scripts/evidence in r219-runtime; audit_r218.py is adapted r219 audit (filename
retained). package_release.py already ran; do not rerun one-shot mkdir.

Drive in-place IDs unchanged: folder1CYDmhtZ_5fihhw-5xenXikBFxDTYgpqL,
VPK1XedesWjdng4cq0YEA-wpLSr44bTbLrmC uploaded2026-09-10T18:17:02.177Z,
START1DS_y57fQ1epzyPVTFvHxHiy9vKNpIHbL,changes1UvA1TMgZUhv68iasKaaimUjXoJmtmOGr.
Cloud readback/mounted all3 SHA equality/soleVPK/canonical latest/logs untouched
verified; delivery.json and mounted-delivery.json saved, manifest cloudtrue.
No game/native/emulator/test suite/Vita execution; no measured FPS or red-ground
resolution or complete crash/sync stability claim. r218 fixes included. Next
useful input: same-run r219 loader/perf, busy scene, rear top L2/R2, zombie ground.

## Current r218 handoff (2026-09-10; supersedes r217 delivery)

User requests CPU/GPU/stutter improvements, rear L2/R2 repair, and persistent red
ground after first zombie hit. User clarified ground STAYED RED afterward.
Resolution and visual quality unchanged. Performance work authorized. Preserve
native engine timing; no new animation/audio policy changes this pass. No target,
game, native, emulator, test suite or Vita execution; hardware remains unverified.

Frozen inputs: _AI_OUTPUTS/Codex/logs/r218-runtime/{loader,performance}.log.
Loader confirms r217. SHA loader084A12F51884661DBC4E45772738C2B42D3A6A09CB444FB20FAD45218F4DA36D;
perfF84FA9855D05F2CA664ECE26ACC3A884C3C3CF6C5538B7F8E86966D80A809231.
Isolated final205 r217 windows/1138.362s. Audio policy installed1/overridden0;
heartbeat frame_anchored27378/invalid0; mixer/output errors0. One52s late output
matches lifecycle interruption. Writable shader cache96 restores/hits, zero
compiles/errors; no coredump. Slow sections21-24fps, frame45-47ms, render26-28ms,
cap wait nearzero. Broad overlapping scopes are NOT utilization percentages.

r218 changes (source-r218.diff and static evidence in runtime directory):
1. Rear L2/R2 raw release -1 instead of0. Pinned Android bridge multiplies32767,
controller getter raw/2+16384: previous0 meant half-pressed. Current levels now
resent each input poll (SDL deduplicates unchanged), recovering events dropped
before joystick opens/reopens. Lower rear L3/R3 remain edge-based; physical L/R
remain L1/R1. Existing dialog/touch-loss gates retained. Once-only loader marker
INPUT_TRIGGER confirms SDL route; native fallback edge state retained.
2. glActiveTexture now updates functional s_texlru_bound from selected unit's
remembered binding; previously only glBindTexture updated it. Texture deletion
clears all matching remembered bindings as pinned driver does. Prevents size/POT,
wrap/depth/upload bookkeeping being applied to another unit's texture. Confirmed
code bug, NOT confirmed root of persistent red ground. No mip/filter changes.
3. Uniform partial hit now retains validated cache baseline after replaying ALL
changed suffix setters in order, avoiding whole-entry recopy. Exact comparisons,
fresh native buffer, failure/lifecycle invalidation remain. r217 had390352partial
stages. UNIFORM_BASELINE_SESSION counts reuse/copy bytes avoided, not FPS benefit.
4. gpu_begin_scene times existing sceGxmBeginScene with same8args/return/no extra
GPU sync. native_skeletal reads previous completed two-float native millisecond
ring at1084ad8/index1084bac once/frame; offsets/units/bounds guarded. Native clock,
controllers, pose order, r217 audio heartbeat fix unchanged. Neither is utilization.

Delivered MCSM1.69 r218 INPUTREUSE, BUILD=2026-09-10-r218-INPUTREUSE.
VPK3706920bytes SHA A9E36B93BDD4F7CAFF80F4CA92129713349EFBFF9C9919E275420DD2C1BE6E0B.
ELF SHA1FD5EB239DEB65B609E36C63FB484302187C862BFFD3C0CAAE9E523A231AFEC3.
Archive _AI_OUTPUTS/Codex/vpk/r218: VPK/ELF/EBOOT/265sourcefiles/manifest/checksums.
Production build zero warnings;120 targeted static checks, retained mip44/storage26/
layout44/uniform35, binary link/continuation/library identity audits passed. VPK
CRC/SFO01.69/EBOOT and all non-EBOOT/SFO payload parity against r217 verified.
No actual FPS gain, on-device trigger behavior or red-ground correction established.

Updated existing Drive files in place, VPK upload2026-09-10T18:07:28.369Z:
folder1CYDmhtZ_5fihhw-5xenXikBFxDTYgpqL, VPK1XedesWjdng4cq0YEA-wpLSr44bTbLrmC,
START1DS_y57fQ1epzyPVTFvHxHiy9vKNpIHbL, changes1UvA1TMgZUhv68iasKaaimUjXoJmtmOGr.
Cloud readback, mounted all3 SHA equality, soleVPK, canonical latest equality,
and logs untouched verified. delivery.json/mounted-delivery.json saved. Manifest
cloud_uploaded true. Keep data/saves/cache. Next device checks: upper rear repeated
press/release including resume, first zombie ground, then same-run loader/perf logs.
If ground remains red, a screenshot/clip is useful; no speculative global shader,
texture eviction, mipmap or timing changes. Do not promise drastic measured gains.

## Current r217 handoff (2026-09-10; supersedes r216 delivery)

User says r216 lip-sync slightly better; dialogue sometimes cuts off and most
animations still lag, costume clipping example. Explicit steering: fix shared
paths game-wide, tighten FPS fluctuations, unchanged resolution. Performance work
is authorized again. Do not confine investigation to Reuben. No target/game/native/
emulator/test suite/Vita execution this pass. Hardware results remain unknown.

Input frozen in _AI_OUTPUTS/Codex/logs/r217-runtime. loader confirms r216.
Hashes loader 65307F4048B817F2D3883DB07CA14DE8F22411358FACC68092832391E6642A89,
perf 6499E857497A733EEEB65AD7AB9F87FE64B265DFC1F7A7E3922C5802198B4CD6.
Analyze only final394 r216 windows,2126.555s. 100ms timeout installed with zero
script overrides. Mixer/output errors0; one151s LiveArea interruption matches
single late output and resume1. No coredump. Busy scenes21-29fps with40-55ms work,
nearzero cap wait; cache writable/hits/no compilation errors. Positive short
reads are EOF tails; not evidence new read failure. See analysis.txt/summary/CSV.

r217 changes in animation_clock.c/patch.c/perf_trace.c/h and version stamps:
1. Stop forcing SetChoreAgentGroupFilterIncludesNonSkeleton. Native AddValueToChore
97eba8 getter and97e854 selection show this affects transform/property tracks,
not simply extra skeleton work as old comments claimed. Native/script policy now
owns it; required recursive compatibility setter/direct global write retained.
No per-character exception. Specific clipping correction UNVERIFIED.
2. Native HandleHeartbeat93ecec used wall time on dequeue, extending stall grace
by frame work/dispatch latency. Its BL at93ecf4 now goes through guarded8-byte
ARM LDR-PC island to Thumb helper returning native Metrics frame stamp r0/r1.
Native saves/stores/return retained. Helper uses one kernel counter and falls
back before frame1 or invalid/torn/future samples. Guarded symbols/fullhandler,
channel block, arena/range/alignment; install before threads. Existing100ms
native watchdog and all native pause logic retained. No frame/controller/seek/
rate override. Audio heartbeat anchor is shared engine frame start, not FMOD.
3. NOP only Channel::Update93a210 discarded virtual GetTimelinePosition call;
following MOV r0,r4/IsPaused overwrite return. Dialog getter recursively queries
FMOD groups/sounds; real position consumers unchanged. Actual FPS benefit unknown.
4. AUDIO_HEARTBEAT_SESSION installed/calls/frame_anchored/startup/invalid/last/max
frame-start-to-dispatch delay. This is NOT visible lip-sync error. Reporter only
reads atomic samples. Expected installed1, frame_anchored increasing, invalid0.

Evidence: source-r217.diff/native disassemblies/static audit scripts in same dir.
Native skeleton already updates parent skeleton dependencies before own pose;
do not skip/cache pose updates blindly. Native Metrics skeletal ring is two float
milliseconds at1084ad8/index1084bac; native producer uses1000.0; no new cost sampling
added. SoftwareSkinningTime native currently adds zero, not useful timing metric.

Delivered MCSM1.68 r217 NATIVEALIGN. BUILD=2026-09-10-r217-NATIVEALIGN.
VPK3705383 bytes SHA46285330F389346A83ABD97AEC0F5DDDCB94E2509D73245C5FFF81F6FFAEF16D.
ELF3016ECFEB9ABCF00414BFC308413EF84AD476996AACA05A97863778D2A2C6A43.
Archive _AI_OUTPUTS/Codex/vpk/r217 containsVPK/ELF/EBOOT/264sourcefiles/manifest.
Correct SDK production build zero warnings.85 targeted static checks; retained
mips44/storage26/layout44/uniform35/binary/continuation/library identity passed.
VPKCRC/SFO/EBOOT and non-EBOOT/SFO payload parity r216 verified. No target execution.

Uploaded existingDrive IDs in place: VPK1XedesWjdng4cq0YEA-wpLSr44bTbLrmC,
START1DS_y57fQ1epzyPVTFvHxHiy9vKNpIHbL,changes1UvA1TMgZUhv68iasKaaimUjXoJmtmOGr.
Folder1CYDmhtZ_5fihhw-5xenXikBFxDTYgpqL; modified16:48:48.591ZVPK.
Cloud listing and mounted all3 byte equality, soleVPK, canonical latest match and
logs untouched verified; delivery.json/mounted-delivery.json saved. Manifest cloudtrue.
Next useful evidence is replay shared animation-heavy scenes and dialogue through
hitches onr217. Do not claim complete sync, stableFPS, or crash elimination.


## Current r216 handoff (2026-09-10; supersedes r215 delivery)

User tested r215 and reports same sync problems. New logs frozen in
_AI_OUTPUTS/Codex/logs/r216-runtime; loader r215 confirmed. Performance appends
r196/r211/r213/r215; isolate last 56 windows, 280.665 seconds. New hashes:
loader DA20F312A57CA85783B3E348DD94A031C0E2CCA9BB074636BED2648BD3DA3132
perf 8068009C9214D7DAE9E09D9165D9F48602FCB3B28EC8830F9EF14A715BEEF4E8.
33 native hitches, zero output/mixer/late errors, no suspend or coredump. After
140.322s, eight additional hitches lose 531ms actual-vs-advanced time. Whole-run
34.544s loss mostly initialization/loading, NOT measured visible speech drift.

Confirmed native mismatch (also documented r188, do not claim newly discovered):
Metrics caps dt at 0.1f; audio heartbeat timeout ctor defaults double1.0; playing
EventDialog does not continuously seek audio back to animation time. r216 changes
ONLY native ctor default to double(promoted0.1f) via guarded three ARM immediate
words at 932a00/932a18/932a1c: e309b999/e3a0a20a/e343bfb9. Full contiguous20-word
initialization block, cap literal, native setter layout and watchdog threshold
load fingerprinted. Native pause mechanism handles channels; no new callback,
controller clock/seek/rate change. Script SetAudioThreadPauseThreshold remains
untouched. Startup patch in animation_clock.c, called in so_patch before constructors.

New AUDIO_POLICY_SESSION: installed, threshold_us, samples, overridden_samples,
invalid. Main-thread NewFrame observe reads singleton SoundSystem->impl+600;
reporter only reads atomics. Expected1/100000/growing/0/0. Does NOT count actual
pauses. If scripts change threshold, capture evidence; no every-frame override.
r215 removed timing hooks stay absent from ELF. Resume anchors and other code
unchanged. Resolution/rendering unchanged. No performance pass. Polling/buffering
latency means default alignment is not proof of complete gameplay synchronization.
Optional async symptom question (behind/ahead/camera/scene example) pending;
existing answer already says MOST animations; don't repeat the old question.

Delivered1.67 r216 NATIVESTALL, BUILD=2026-09-10-r216-NATIVESTALL.
VPK3704653bytes SHA F771A11F5DFD37BA86D495BC776893A55CA5A9DF737BC6CF2ADD1742EB09E7F3.
ELF E4F4CDA0334F98F5F569007C57141F8FA7B9CF43E833BB9453DF012747272B6B.
_AI_OUTPUTS/Codex/vpk/r216 archives VPK, ELF/EBOOT,263sourcefiles,manifest,notes.
Correct SDK, zero compiler warnings;58 targeted static checks + retained
mips44/storage26/layout44/uniform35/binary/continuation/archive checks passed.
ARM immediate decoding independently checked via objdump; no target executed.
VPK CRC/SFO/EBOOT and all non-EBOOT/SFO payload parity withr215 verified.

Drive same existing IDs as below; VPK modified15:10:38.331Z, START/changesupdated.
Cloud list + mounted all3 byte equality and soleVPK checked; logs left untouched.
Canonical latest VPK byteequal. Evidence/delivery.json. No game/native/emulator/
test suite/Vita execution. Hardware sync/crash status unknown; do not mark full
objective complete or claim FPS gains. This pass changed the native stall policy,
not proven every root cause. Next useful evidence: effective policy and same
scene behavior through hitch onr216. Retain user preference close-to-vanilla.


## Current r215 handoff (2026-09-10; supersedes all timing fixes below)

USER STEERING: most animations are out of sync; "check your code and engine
overrides try to keep to engine and its vanilla please". "ost" was clarified
as MOST animations, not soundtrack. Scope gameplay correctness, not FPS.

r215 NATIVEPLAY removes custom frame_step/pause ledger and ALL voice controller,
chore time, speech-source and audio resume-anchor patches. Native Metrics now
owns frame/actual time, scale, fixed step, pause, totals and its own hitch cap.
Legacy anim_rate skipping wrapper and ineffective SetController boolean patch
are removed. Required recursive skeletal compatibility remains; renderer/math/
storage/data/FMOD IO/input/save compatibility unchanged. No resolution change.

ONLY new timing integration: Vita callback atomic reset generation; main-thread
mcsm_animation_clock_begin_frame before native NewFrame rebases mFrameStamp and
mTimeGetTimeValue from the same sceKernel microsecond counter and /1000 used by
SDL imports. No normal-frame native clock stores. Metrics::mbReset resets only
averages, so do not use it as a resume clock reset. No native instruction patched
by animation_clock initializer now. Native anchor symbols/instructions guarded.

VOICE_CLOCK installed=0 and ANIM_CLOCK installed=0 are INTENTIONAL in r215.
Their custom route/pause/recovery counters stay zero. TIMER_WINDOW now observes
native actual/frame values; legacy hitch_dropped_us stays zero, not evidence
that native engine stops clamping. TIMER rebases counts Vita anchor resets.
Voice source code remains for history but installer and every custom timing
helper are absent from the production ELF (verified nm and disassembly).

Delivered MCSM1.66 r215 NATIVEPLAY, BUILD=2026-09-10-r215-NATIVEPLAY.
VPK _AI_OUTPUTS/Codex/vpk/r215/MCSM-1.66-r215-NATIVEPLAY.vpk, 3703414 bytes.
SHA256 4BDE10CA15FA31EF63645143ED1E3E0403CAF298274F96F86AA47A4C0EA256E2.
ELF F85B4A8F9885A5F8E1E644A5DAE7F7C102F67EFB9640F68190D08956B035AEE7.
262 source files frozen. Correct SDK; zero compiler warnings. 39 targeted native
rollback checks plus retained renderer/binary audits pass. Native clock audit
replaces obsolete cave checks. Continuation count drops copy90->89 (removed
rate wrapper), eligible93 now computed rather than old hardcoded94. Initial
unused-helper warnings cleaned; final build and all audits rerun successfully.
VPK CRC/SFO/EBOOT/ancillary payload equality verified. Canonical latest copied.

Same Drive VPK ID/folder as below, modified14:50:46.477Z. START/changesupdated;
cloud listing and mounted3filebytes verified. Sole VPK; runtime logs untouched.
No new device logs this pass (latest input r213, frozen under r214-runtime).
No native/game/emulator/test suite execution or Vita contact/install. No promise
of eliminated drift/crashes: this is the user's requested native timing baseline.
Evidence logs/r215-native-playback, native extracts post-r214-animation-review.
Do not reintroduce per-track timing overrides without specific new evidence.


## Current r214 handoff (2026-09-10; supersedes r213)

User: slightly improved, new logs. Scope remains gameplay correctness, no FPS
or visual changes. New mounted loader confirms r213. Performance contains r196,
r211 then 61 r213 windows through 305.744s. Frozen under logs/r214-runtime.
r213 route WORKS: locked4322/chore_calls4334, matched4339, published8479, held150,
authored1, maxcandidatecorrection356ms (NOT residual visual error). Native100ms
cap held; dropped16.183s/31hitches, mostly pre-speech loading. No suspend/coredump.
Async symptom question pending/unanswered when delivered.

Native review found EventDialogChannel GetTimelinePosition93ce5c returns tagged
speech or fallback EventChannel timeline93cea8. Existing publisher did not know
which. Speech helper93ca60 ignores getPosition result93cb9c. r214 wraps ONLY that
callsite via guarded8byte ARM tail veneer to speech_position, calls native PLT
5375dc exactly once, preserves args/output/return, records seen/result0. Scratch
reset before native_position; only successful tagged positive finite speech is
published for animation. Audio still receives native result (including fallback).
No extra FMOD queries, seeks, waits or timer reads. New VOICE_SOURCE_SESSION:
event_fallback/query_errors/zero_or_invalid. Chore/native timer guards unchanged.
The mixed-source code path is confirmed; its frequency/symptom contribution was
not logged by r213 and remains unverified. Do not claim all drift/crashes fixed.

Delivered MCSM1.65 r214 SPEECHSOURCE, BUILD=2026-09-10-r214-SPEECHSOURCE.
VPK _AI_OUTPUTS/Codex/vpk/r214/MCSM-1.65-r214-SPEECHSOURCE.vpk,3711980bytes.
SHA256 BAD9DAD43E81A0D307ACF461AFC09B6EE75BF5A7DE7D7FDD57185AA6E144B807.
ELF 5AC332BC4EA8A0B92F1EEBA901EB21B94274BC9BCBB0BC9FF1233D677E251E0D.
261 source files frozen with ELF/EBOOT/notes/manifest/hashes; canonicallatestcopied.
52 targeted static checks plus all retained audits pass; zero compilerwarnings.
VPK CRC/SFO/EBOOT verified, non-EBOOT/SFO payload identicalr213. CorrectSDKused.
Initial version replacement script asserted after updating CMake; remaining
stamps corrected and final canonical build/audits ran on r214. Retained storage/
layout audits initially raced binary symbol generation; rerun successfully once
producer finished. No outstanding failed checks; no code edits after finalbuild.
No engine/native/emulator/test suite/deviceexecution or Vitainstall performed.

Same Drive folder/fileIDs below. CloudVPK14:35:10.633Z, START/changesupdated.
Listing and mounted3filebytes verified, soleVPK, uploadedlogsuntouched. Latest
sharedlogs now newr213input. Evidence/delivery.json and audit inr214-runtime.
Next run must establish sourcefallbackfrequency and observedgameplaybehavior;
optional symptom question unresolved. Full priorgoal notmarkedcomplete.


## Current r213 handoff (2026-09-10; supersedes r212)

User narrowed scope: short gameplay cleanup only; forget performance tuning.
Reviewed r212 and fixed two source defects in voice_clock.c: revalidate the atomic
sample at correction instead of trusting the earlier target-table copy; retain
binding/authored-seek history across missing/zero position samples for the same
channel ID. Binding initialization now depends on an unused slot/different ID,
not transient sample availability. Native ownership, freshness and epoch gates
remain. All other gameplay/timer/render/audio/cache/lifecycle source identical
r212; four additional preexisting files only identify the new release.
No new runtime logs or device reproduction claimed in this pass.

Delivered MCSM 1.64 r213 VOICEGUARD. BUILD=2026-09-10-r213-VOICEGUARD.
VPK _AI_OUTPUTS/Codex/vpk/r213/MCSM-1.64-r213-VOICEGUARD.vpk, 3711186 bytes.
SHA256 4C860441D8E92A2FF55E43A59968248A3B0BC79AD9C7073CD05EEED44A60DDC5.
ELF 307024B53F76C9FA7366FCEC0DFD8148BFE78D342E29D5ABC89554A7DBA5696C.
260 source files frozen, canonical latest VPK updated. Zero compiler warnings;
41 targeted static checks plus all retained audits pass. Non-EBOOT/SFO payload
identical r212. No game/native/emulator/test suite execution or Vita contact.

Same MCSM VITA/VPK Drive folder and file IDs as below; replaced r212 in place.
Cloud VPK modified 14:16:05.414Z. Listing and mounted VPK/START/changes bytes
verified; exactly one VPK, logs untouched. Evidence in logs/r213-gameplay-review,
release notes/source/manifest/hashes in vpk/r213. Packaging script already ran.
Full hardware stability/lip-sync behavior remains unverified. Current narrowed
pass is complete; do not claim the prior full performance/crash goal achieved.


## Current r212 handoff (2026-09-10; supersedes prior missing-log block)

New r211 logs arrived in MCSM VITA/VPK/logs and shit. They were read and frozen
under _AI_OUTPUTS/Codex/logs/r212-runtime. Performance file includes r196 then
71 r211 windows; analyze only the latter (355.828 seconds). r211 published 9625
speech samples and matched 4905 controllers but locked zero. Native chore path
SetCurrentTime -> SetTimePercent at 0x97c244 bypassed automatic Advance correction.
The old target table was cleared before chores; r212 retains same-frame targets,
revalidates live ownership, corrects that single callsite and preserves native
SetTime child propagation. A no-target ARM veneer returns directly to the native
leaf. New VOICE_ROUTE_SESSION counters expose route coverage. Existing pause,
seek, scale, ambiguity and stale-sample gates remain. Exact native bytes guarded.

r211 delivered up to 3.434688 seconds to one simulation step. r212 restores the
native 100 ms hitch cap; excess is counted, not repaid as positive catch-up debt.
Normal frame deltas remain measured and pause-aware. Renderer/resolution/audio/
cache/lifecycle source unchanged from r211. Loading stalls are not eliminated.

Delivered MCSM 1.63 r212 CHORECLOCK, BUILD=2026-09-10-r212-CHORECLOCK.
VPK _AI_OUTPUTS/Codex/vpk/r212/MCSM-1.63-r212-CHORECLOCK.vpk, 3711139 bytes.
SHA256 8A637BF3FD14B5115FEF18845CDA4D43809298BF3E7DB367CA114B567F0683AD.
ELF E0AD8437F070DE24F812DA9D8F7E0925FD7FB79DD1089A6F00A221495B0E765E.
259 source files frozen with ELF/EBOOT/START/manifest/SHA; canonical latest copied.
Zero compiler warnings; 37 targeted static checks plus all retained audits pass.
All non-EBOOT/SFO VPK payload identical to r211; package CRC/SFO/EBOOT verified.
Built with <home>/Tools/vitasdk (NOT default <home>/vitasdk).
No test suite, engine/native/emulation execution or Vita contact performed.

Drive folder 1CYDmhtZ_5fihhw-5xenXikBFxDTYgpqL (MCSM VITA/VPK).
VPK ID 1XedesWjdng4cq0YEA-wpLSr44bTbLrmC updated in place at 12:43:37.581Z;
START and changes updated. Cloud listing AND mounted three-file bytes verified.
Only one VPK there, logs untouched. Latest shared logs now contain the new input;
prior shared logs preserved in r212-runtime/prior-latest-*.log.

Hardware effectiveness, measured FPS gains, full crash/suspend/lip-sync correctness
remain unverified. No suspend or matching crash dump in this upload. Next useful
input is r212 same-run loader/performance and matching crash dump if one occurs.
Optional symptom/location question was unanswered at delivery. Do not claim
perfection or mark the full goal complete. Preserve inherited dirty tree.
No proactive agents. Source is unchanged after the final verified build.
Package script is one-shot and already ran; do not rerun against existing r212.
Evidence: r212-runtime/r212-audit.json, runtime-summary.json, source-r212.diff,
delivery.json, build-production.log; release notes in frozen r212 folder.

## Historical handoffs below (superseded where conflicting)


## Post-r211 completion audit (2026-09-10)

Previous goal turn was concrete progress (r211 delivered). Current completion
review: full goal NOT achieved. Third consecutive blocked audit: current-build
runtime evidence is missing; available loader/performance logs still r193,
while source matches all258files of frozenr211. No target execution/Vita
contact allowed. No new implementation/package/upload in this audit turn.
Do not rebuild or add speculative fixes just to create another revision.
Remaining candidate issues (cue crossing, FMOD zero/error samples) lack current
symptom attribution; current performance changes need runtime coverage/FPS.
Next required input: r211 same-run loader/performance logs, matching coredump if
crashed, and scene/action (especially suspend or speech completion). Completion
requirements/evidence and exact log hashes in logs/goal-completion-audit/current.json.
Goal is now BLOCKED via update_goal after three consecutive revalidated turns.
Do not auto-resume speculative builds. Resume when current runtime evidence or
a materially new instruction permits meaningful progress. Full scope remains.


## Current r211 handoff (2026-09-10, supersedes r210)

Persistent full goal ACTIVE. This turn concrete PROGRESS, no blocked audit.
No tests/test suites/native/game/emulator execution or Vita contact/install.
Compilation/static inspection allowed. No proactive agents. Preserve inherited
large dirty tree. No resolution/visual reductions. Full crash/suspend/lip-sync
correctness and >=30FPS crowds still unverified. Do not mark goal complete.

Delivered MCSM1.62 r211 RECLAIM, BUILD=2026-09-10-r211-RECLAIM.
VPK _AI_OUTPUTS/Codex/vpk/r211/MCSM-1.62-r211-RECLAIM.vpk 3709810bytes,
SHA256 BC6C40F9BA812C7D61B4DBEC5D89CEDF20D035770ACB58890C89D02AA1A522D7.
ELF EB94E6F9430466216F1F97A0028EEE92B8CCAD889645CE66117395D1876565D8.
258sourcefiles frozen with ELF/EBOOT/START/manifest/SHA. Canonical latest same.
Same Drive VPK ID/folder; cloud VPK06:39:23.985Z START06:39:31.895Z.
Mounted sole VPK SHA and START bytes verified. Data/caches unchanged.
Package/finalize scripts already run once. Source unchanged after finalbuild.

New mcsm_reclaim_idle_staging in patch.c, declaration in reimpl/mem.h.
Native AndroidHeap::AllocAligned589428 retries5times, returnsNULL onfailure;
LinearHeap::_AllocatePagec7c3b0 callsalignednew[]c7c99c thenNULLderef atc7c3f0.
Vertexqueue publishes beforepayloadalloc; don'taddblindNULLreturns there.
Native memalign import dynlib.c497 -> memalign_soloader. r173actualarchivedELF
also had rawmemalign tailwrapper (hash/extract in audit), noidlecache recovery.

Only memalign_soloader changed: ordinary libc attempt first; failure only for
nonzero size and alignment>=4 power2 -> reclaimidleCPUstaging -> one retry if
anybytes freed. Successful path neverinspects cache. No recovery malloc/calloc/
realloc/free changes. Invalid/zero behavior and errno on noreclaim retained.
Reclaim scans<=4096slots in32slotbatches (128bytepointerstack). Atomicflagtry
acquire; busy breaks withoutwait, keepsownerlock. Skipslocked/nocpu. Detaches
and clearswholeentry, subtractscap frombudget; frees afterguardrelease. Active
acquire reservesgrowth andpins BEFOREallocation, so botholdptr andreservedbytes
protected. UnlockclearsengineCPU pointer BEFOREmarkingidle. Fullwindowfind
survivesclearedslots. r210liveVBOrefresh restores laterpartial/readlockcontents.
NoGL/nativecallback/allocation/log/kernelwait inreclaimer. free tailcalllibc.
Counters BUFFER_SESSION cpu_reclaimed (#buffers), heap_recovered (#retrywins).
This doesn'tfix heapcorruption or guaranteeOOMrecovery. Rarefailure cost and
cache rebuild only; noFPSclaim. Fullpreviouspatchsource identical afterremoving
oneaddedfunction. Othermemoryops unchanged. Clock/voice/main/audio/textures all
byteidenticalr210. 42newstaticchecks +allretainedaudits passedfinalELF,0warnings.
NonEBOOT/SFO VPKpayload identicalr210. Evidence logs/r211-staging-recovery.
Auditdependency binary->inherited->continuations. Initialsourceparityaudit
failed whitespace expectedextra newline only, fixedaudit, passed; no source
changed. Existing CPUmetadata/cachefunctions and GPUfences/upload preserved.

Deeper native scheduler review saved logs/post-r210-scheduler-review/FINDINGS.md
and extracts. Scheduler content+38 playback/lifetimecontroller, +3c interval
controller. Interval index->channel map suppressesrestart insidewindow even
if channelmissing; missingchannel cleanedoutsidewindow. Beforestart/rootstop
forcesstop; afterend requires authored+9 flag. PlaybackComplete9533f0 invokes
ChannelPlaybackComplete950d30 (clearcontents then950ce0), shutdown/unregister.
No blanket crossedcue replay: seek/loop/stop/ownership mustbe accounted for.
Current [start,end) positiveweight selection stillcanmissshortwindow. Notproven
causeofreportedcutoffs/restarts. Native SetCachedTime exactpropagation confirmed.
DialogGetTimelinePosition93ce5c callsrecursivehelper93ca60 tofind taggedactual
speechchannel insideFMODgroup, queryms*0.001, eventtimelinefallback ifnotfound.
Furtherlead: helper ignores FMODgetPosition return at93cb9c andalwaysreturns1
with initializedzero onfailure. Publisherrejectszero ->nativefallback. Potential
sampleloss route, no runtimeproof; don'tholdstalevoiceindefinitely.

Current hardwarelogs re-read: LATEST_SHARED/logs/loader.log1220bytes Sep9
01:32:49, stamp2026-09-08-r193-VOICECLOCK; performance1408607bytes Sep9
01:33:10. Latestmatchingfileslocalinventory onlycopiesr196input. No newer
runtimeevidence. Previousonlineprimarysource work alreadydone; no freshweb
needed for thissource/nativeanalysis. Allhardware objectivesremainopen.

Historical r210 handoff follows.


## Current r210 handoff (2026-09-10, supersedes r209)

Full persistent goal ACTIVE. Concrete progress; no blocked audit. Latest user
asks to check current animation implementation. No test suites, native/game/
emulator execution, Vita contact/install. Compilation/static inspection allowed.
No proactive agents. Preserve inherited dirty tree; no resolution reductions.
Hardware evidence remains r193. Full clock/lip-sync/crash/suspend correctness
and >=30FPS crowds unverified. Do not mark goal complete.

Delivered MCSM1.61 r210 DIRECTVERT / BUILD=2026-09-10-r210-DIRECTVERT.
VPK _AI_OUTPUTS/Codex/vpk/r210/MCSM-1.61-r210-DIRECTVERT.vpk 3709104bytes.
SHA256 E344134187AC8F5A8BE524320EC8C66E5386D932A0DAB6E53C47C64293BC848E.
ELF 7C7051A2C40E11FD769D1C056C17E712BE000D96029444E0315ABE042148EDE7.
Frozen257sourcefiles/VPK/EBOOT/ELF/START/manifest/SHA. Canonical latest same.
Replaced same Drive VPK ID; cloud modified06:28:44.504Z, START06:28:52.533Z.
Mounted one VPK and matching SHA/START bytes verified. Data/caches unchanged.
prepare/package/finalize one-shot scripts already run. No intermediate uploaded.

New source/patch.c hook_frame_vertex_entry at native frame vertex _ProcessEntry
adbc2c. Native DoSoftwareSkinning queues usage1 at ac86b4 (UpdateVertexBuffer
adc53c), writes output into frame-owned buffer. Eligible full queued updates
now call existing upload_cpu_buffer directly, skipping CPU lock/cache/copy/
unlock, then native _ReleaseBuffer only after successful synchronous upload.
No borrowed pointer publication. Exactcount/stride usage1, noasyncflag/dcbit0,
nolockcount/e0, nocpuptr/d0 required. Other modes/partial/create retain native.
Nonzero payload/GLname and64bitextent<=INT32_MAX guards. Failed upload returns0;
native BeginFrame adc28c branches to failure BEFOREunlink atadc29c. Recovery
itself not proven. Existing upload/rotation/fence/identicalcompare unchanged.

Every later new PlatformLock staging pointer calls vb_cpu_refresh: live VBO
prefix ptr/size read under GLguard; memcpy overlap min(size,bytes), noGPUfence.
Caller owns resource lifetime. Native buffer CPU pointer published aftercopy.
Compiler inlines refresh into PlatformLock. CPU cache functions/structs exactly
r209; no refresh flags, per-direct cachelookup/pin or invalidation. Earlier
interim version addedflags but neveruploaded; finalremoved to avoidaddressreuse.
Extra fallback/readlock copy means actual net benefit depends on workload.

Installer default !map_buffers only. Fingerprints fullentry244bytes, lock/
unlock200bytes, release48bytes, BeginFrame loop88bytes, plus both active staging
hook destinations. ARM16bytefallback copies push{r4,r5,r6,lr};subsp8 thenjumps
original+8. Publishesfunctions before8byteentryjump;2writes2cacheflushes.
Unconditional _log_print FRAMEVERTEX startup/mismatch/arena messages.
BUFFER_SESSION direct_vertices/cpu_refresh/entry_fallback/entry_failed counters.
No per-update timestamp/filelogging added. No source changes after finalbuild.

Clock/voice/main/textures byteidenticalr209; fullclock/controller/nativeNEON
review in CHANGESr209, r210extendsvertexroute. Native current-time cue-window
crossing issue remains unresolved; don't replayallcues blindly (seek/loop/stop
ownership). No assertion latestreported failures explained bythisbehavior.

Production0warnings;73targetedstaticchecks;44layout/44mips/26storage,clock,
inherited,94eligiblecontinuations,35renderer,29archiveobjects allpassedfinalELF.
NonEBOOT/SFOpackagepayload identicalr209. Evidence logs/r210-direct-vertices.
audit_binary BEFOREallELF readers; audit_inherited BEFOREaudit_continuations.
Initial finalaudit expected standalone vb_cpu_refresh butcompilerinlinedit;
reviewedboundedcopy/guard/publication in PlatformLock andupdatedauditaccordingly.
Allreports finalELF matched beforepackaging.

Remaining native allocation lead: _AllocateBuffer adbb3c, LinearHeap::_AllocatePage
c7c3b0 uncheckedallocation; entrypublishesbeforeallocation. Needfullownership
failuretrace beforechanging. Defaultmap_buffers0 retained (historicalbootcrash).
CurrentFPSgain/fastpathcoverage/hardwareequivalence unknown.

Historical r209 handoff follows.


## Current r209 handoff (2026-09-10, supersedes r208)

Full persistent goal ACTIVE. Current turn made concrete PROGRESS; no blocked
audit. User latest steering asks to check current animation implementation.
No test suites, native/game/emulator execution or Vita contact/install.
Compilation/static inspection allowed. No proactive agents. Preserve inherited
dirty repo. Resolution/visual reductions prohibited. Hardware evidence r193;
full animation/lip-sync/crash/suspend correctness and >=30FPS crowds unverified.

Delivered r209 / MCSM1.60 TRANSFORM BUILD=2026-09-10-r209-TRANSFORM.
VPK _AI_OUTPUTS/Codex/vpk/r209/MCSM-1.60-r209-TRANSFORM.vpk 3707478bytes,
SHA256 405D8DEDB5B35BA040F92389211218488DAD22FCBB8D37D21AA47BED08EA61FE.
ELF SHA256 99BCA67A1E1760CE73E159BF38E39361C326FFAC896E9E515A711A29003F70F5.
Frozen256sourcefiles/VPK/EBOOT/ELF/START/manifest/SHA. Canonical latestsharedsame.
Same Drive VPK ID/folder; cloudVPKmodified06:04:09.628Z, START06:04:19.433Z.
Cloud only oneVPK+START; mounted VPK SHA and START bytes verified. No data/cache
changes. All prepare/package/finalize scripts already run one-shot.

New mcsm_animation_transform_patch in source/utils/animation_clock.c plus header
declaration/startup call after skin patch. Both scaled MatrixTransformation
overloads produce64byte stack result then immediately copy to caller r5.
Original native Matrix4 multiply a7c034 loads both operands before output store
and permits the same word alignment as original STM. Direct output removes
copy while keeping ALL native float math including unit-scale multiplication.
Uniform functiona7c554 sizeb0: a7c59c movr0,r5(0xe1a00005), a7c5a4 branch
a7c5cc(0xea000008). Vector functiona7c604 sizec0: a7c65c sameMOV, a7c664 same
branchwordtoa7c68c. Translation continues after output write exactly as before,
samealiasorder; copiedinteger scratch r0-r3/ip/LRdead at continuation; epilogue
restores native callee registers. No new arena/hot hook/cache/allocation/waits.
Guard COMPLETE176byte+192byte functions and96byte multiply beforeANYwrites.
Four4bytewrites, two12byte cacheflushes. Mismatch retains originals.
PrepareLinearBoneArray8d65b8 calls uniformhelper at8d685c once/preparedbone.
Savings64bytesloads+64bytesextrastores+9executedARMinstructions/call. No FPS
estimate. Log ANIMTRANSFORM: native matrix products write directly to output.

Audited frame_step/voice_clock/Advance/SetTime/UpdatePlaybackControllers and
scheduler. All prior clock/scene/palette code byte-logically unchangedr208;
allaudio/voice/main/texture/cache code byteidenticalr208. Currentanimationaudit
and exact native details in CHANGES_2026-09-10_r209.md. Native weightedskinning
ALREADYNEON; scalar andNEONsrcnormal layouts differ, don'tswap blindly.
NativeSchedulerUpdate953d34 picks currenttime withinstart/end intervals at
953f38..953f74, noprevioustime crossingcheck. Outsidewindow stop-policy
954068..9540a0. Fullycrossedshortcue canmissstart; NOTprovenreportedfailurecause.
Do NOTreplayeverymissedcue withoutseek/loop/stop/activeownershipsemantics.

Production0warnings;38newstaticchecks;44layout/44mips/26storage;clock,inherited,
94eligiblecontinuations,35renderer,29archiveobjects passedfinalELF. Package
nonEBOOT/SFOpayloadidenticalr208. Evidence logs/r209-animation-transform.
audit_binary MUST precede all ELFexcerpt readers including audit_inherited.
audit_inherited MUST precede audit_continuations (writespatch.production.i).
One initial audit_inherited attempt ran before disassembly existed, then reran
successfully after dependency. No native execution or test suites occurred.

Other explored leads, nochange:
RenderFrameUpdateList::_AllocateBuffer adbb3c; UpdateVertexBuffer adc53c;
_ProcessEntry(VertexBuffer) adbc2c. Entry published BEFOREbufferallocation;
LinearHeap::_AllocatePage c7c3b0 dereferencesnew[] result. Blind NULLguards can
leavequeuedentry broken; trace wholefailureownership beforepatching.
ProcessEntry copies stageddata into vertexbuffer lock then loader uploads it;
possible extraCPUcopy, but borrowed framebuffer cannot outlive _ReleaseBuffer.
Defaultmap_buffers0 deliberately retained: enabling it caused historicalboot
crash. r199 CPUstagingcache ownership and GPUrotation/fence remain necessary.
Current clock fixes don't establish perfectscheduling; no hardware FPSclaim.

Historical r208 handoff follows.


## Current r208 handoff (2026-09-10, supersedes r207)

Full persistent goal ACTIVE; current/previous turns PROGRESS. No blocked audit.
No tests/test suites, native/game/emulator execution, Vita contact/install.
Compilation/static inspection allowed. No proactive agents. Preserve inherited
dirty repo. Resolution/visual reduction prohibited. Full crash/suspend/animation
correctness and >=30FPS crowds remain unverified. Device logs still onlyr193.

Delivered r208 / MCSM1.59 PALETTE BUILD=2026-09-10-r208-PALETTE.
VPK _AI_OUTPUTS/Codex/vpk/r208/MCSM-1.59-r208-PALETTE.vpk 3706484bytes,
SHA256 B819AEC5D486253425AA291CBFBA1D02B2DB255C587C471D611132845C65E397.
ELF SHA256 75E7846D900BA1AC533244F0AA7EE0F6F78195CD4E2788E7B083541C94692AAD.
Frozen255sourcefiles/VPK/EBOOT/ELF/START/manifest/SHA; canonical latestsharedsame.
SameDriveVPKID/folder, modified05:50:05.076Z; START05:50:08.068Z size4019.
CloudoneVPK+START; mountedVPKSHA/STARTbytesverified. No data/settings/cache/device
changes. prepare/prepare_package/package/finalize arealreadyrun one-shot.

Actual crowd-related CPU work removed from native software-skinning palette:
new mcsm_animation_skin_patch in source/utils/animation_clock.c, headerdecl and
startupcallinso_patch afterscene patch. Allpriorclock/scene code unchanged except
blankline; voice/audio/main/texture/layout/cache/math SDK byte-identicalr207.

Engine RenderObject_Mesh::DoSoftwareSkinning at0xac856c size0x1054. Atac8740
allocatesnewlinearheap palette ofN*64bytes (Nspfp-148). Atac87d0 loop calls
Matrix4Identity onceperentry. But subsequentassignmentloop overwritesALLEntries:
- ac88e8..ac8904 four16bytecopies frombone source tofinalpalette;
- ac883c..ac8884 MatrixScaling/Matrix4multiply tostacktemp then64bytecopy;
- ac890c movr0r5 / ac8910BLMatrixIdentity fallback.
Allconvergeac8888 affinecolumnfixup, r6++ andr5+=64; sameN termination.
Thusidentityconstructorpass redundant evenfallback branch.

ThreeARM4byte startupwrites (fullmatchedbeforeanywrite/cacheflushall3):
skin+264 ac87d0 ->ea000007 branchac87f4(skipconstructorlooponly).
skin+2e4 ac8850 ->e1a00005 movr0,r5(finalpaletteproductoutput).
skin+2f4 ac8860 ->ea000008 branchac8888(skipstacktemporarycopyonly).
NativeNEONmultiply0xa7c034..a7c094 loadsoperandsbeforeoutput64byteVSTM;
samefloatinstructions/rounding/inputs retained, directoutputchangesaddressonly.
Identity0xa7aaa0..a7ab20 pure64bytewrite constants+volatileFP noother effects.
Guardentire0xac8740..ac8918 (118words), completeIdentity32words inclconstants,
completeMultiply24words andexactexportaddresses. Mismatch retainsoriginal.
No arena/hotCcall/cache/allocation/wait/newFPmath. PreloopGPRoutputsdead:
ac8800..8810 resettempaddress,r7/r6zero,palettepointerr5; firstboneiteration
reloadsr0-r4,r1etc beforeuse. Skipcopyr0-r3/LR valuesdeadbeforetheirnextuse.
Prior r171 unweightedcopy patch touches+154 region anddoesnotconflict.

Savings perpaletteN bones,Sscaled: NIdentitycalls,64Nidentitystores/64Nconstant
loads,64Stemporaryloads/64Sextrastores. Staticinstruction/memoryworkreduction
ONLY, no measuredFPS. Native pose/bone/vertex/updatecounts preserved.
Log SKINPALETTE: redundant identity pass and scaled matrix copy removed.

Validation production0warnings;35newstaticchecks(nativebranches/fullstores,
helpers,args,compiledinstaller/nooutsidebranchintobypassedinteriors),44retained
layout,44retainedmip,26retainedstorage,clock/inherited,94eligiblecontinuations,
35renderer,29archiveobjects passed. Allhashbearingreports matchfinalELF. Package
nonEBOOT/SFOcontentsidenticalr207. No nativeexecution/testsuite/devicecontact.
Evidence _AI_OUTPUTS/Codex/logs/r208-bone-palette: audit_palette.py, fullnative
fingerprints, patched-skinning.bin/.asm (NOTexecuted), compiledinstaller/source
diff/reports. audit_inherited must precede audit_continuations because itwrites
patch.production.i. Allrequiredalreadyrunfinalbuild.

Deepernativeleads: SkeletonInstancePrepareLinearBoneArray0x8d65b8 size2e8 uses
3Vector3*Quaternion calls perbone andMatrixTransformation; nativealreadyvectorized
MatrixMultiply so do NOT replaceitblindlywithC. DoSoftwareSkinning hasframecache
atentry(mesh+178/currentframe), nativeSkeletonUpdate alreadyframecache/forced
overrides; don'taddblanketpose/skinningframe skips. Native softwarepalette may
still haveunchecked allocations elsewhere e.gLinearHeap page/tempbuffers; need
tracecompleteownership/failurecontinuations beforepatching. Group drawcost still
~950draws/21-26FPS inr193oldlogs; runtimequantitiesnotcurrentmeasurement.
Keep fullgoal; continue deeper CPU/render/audio/crash investigation. r207 mip
generation1Dtails/NPOTsampling/synchronization unresolved limits stillapply.

Historical r207 handoff follows.


## Current r207 handoff (2026-09-10, supersedes r206)

Persistent full goal ACTIVE; previous and current turn PROGRESS, no blocked
audit. No tests/test suites, native/game/emulator execution, Vita contact or
installation. Compilation/static inspection allowed. No proactive subagents.
Preserve inherited dirty files. No resolution/visual reduction. Runtime logs
still r193; full crash/suspend/animation stability and >=30FPS crowds unverified.

Delivered r207 / MCSM1.58 MIPLAYOUT BUILD=2026-09-10-r207-MIPLAYOUT.
VPK _AI_OUTPUTS/Codex/vpk/r207/MCSM-1.58-r207-MIPLAYOUT.vpk 3705331bytes,
SHA256 4BE918D96AAC5A9F2A205887ED1ED2FC2B138CD7E8911FC7331F2F5FAD08BCF6.
ELF SHA256 FCC180243CACE18C4D284A17F650B8223BCC56709A0417AC94A671457AAC87E3.
Frozen source254files/VPK/EBOOT/ELF/START/manifest/SHA. Same Drive IDs/folder.
VPK modified05:41:30.369Z; START05:41:33.670Z size4022. Cloud oneVPK+START;
mounted VPK SHA/START bytes and canonical latestshared verified. No user data,
settings/cache or device changes. prepare/package/finalize already run one-shot.

Concrete mip storage defects repaired in source/utils/texture_update.c:
1. Native builder reserves full chain only to short-axis1; e.g256x16RGBA
   reserves21824; level5 8x1 upload writes32bytes at21824. Complete chain21952.
2. Native SubImage busy relocation shrinks full reservation to published count;
   e.g32squareRGBA initially5600, mipcount2 relocation5120, laterlevel2 writes
   256bytes starting5120 while builder reuses pointer. Newclone retains5600.
3. Native upload prefix halves height to0; horizontal tail levels overlap.
   New offset keeps width/height>=1 and row pitch>=8pixels.

New integer leaf texture_chain_bytes(width,height,bpp,levels): dimensions1..4096,
bpp1..8, levels<=16; ceilPOT with guardedCLZ; sum (max(w,8)*h*bpp), clampaxes1.
levels0 =>fullmax-axis chain including1x1; >0 =>prefix for requested offset.
No allocations, driver calls, waits or VFP. Fullreservedcopy may cost more than
oldunsafe partialcopy. Native requested/generated mipcount unchanged.

Three coordinated startup patches after oldr203/r205 patches installed:
- texture_layout_allocate extends EXISTING gpu_alloc_mipmaps+7b0 jump; saves
  r0-r3/ip/LR24bytes, calls helper widthoriginalSP76 (new100),height52(new76),
  bppr10,levels0; resultnonzero->r6; restore andtailbranch texture_mip_realloc.
  That r205bridge thenreplaysargs/calls safealloc. r6also feeds nativefallback.
  No newreallocationofexistingchain. Oldretirement/OOMcopy retained.
- texture_layout_clone atglTexSubImage2D+dc (8bytes): mipcount<=1 ->native694;
  elsecorrectonlytarget2D3553 andGXMdescriptorword1&e0000000==60000000LINEAR.
  Save24; helper widthSP56(new80),height64(new88),bppr4,levels0; r10=result,
  restore,sp60=0,bypassnativejumptableto+6a8 allocationparams. Nativecopy uses
  r10fullsize. Cube/swizzled/invalidhelper fallback+e4. Bothnativefallbacks
  preserveIP(originalheight) by pushr0/LR,loadresume,overwriteSP4,popr0/PC;
  DO NOT useIPasjumpregisterhere. r3framecounterpointer preserved.
- texture_layout_offset atSubImage+4fc: thisislinear2Dlevel>0 arm,r7stillbase.
  save24,helperwidth56/height64/level52 (adjusted80/88/76),bppr4; r7+=result,
  restorethenresume+580 retainedr203stridepatch ->nativecopy+59c.
Nativegenerationloops/formatconversion/descriptors/retirementunchanged.

Guard11native regions plus exact existing r205 LDRPC jumpandliteral at7b0/7b4.
Allthreeinstalledtogetherandflushedbeforemoduleinit. Initiallyconsideredbuilder
+390 jump was REJECTED due incomingbranchto+394 inoverwritteninterior; shipped
codeextends7b0 instead. Do not reintroduce390hook. Source/file scope only
texture_update.c plus version/readme/change doc; allanimation/audio/glutil/
main/IO/cache/texture_storage code byte-identicalr206. SDKarchiveSHAunchanged.

Production0warnings.45targetedchecks,44retainedmip,26retainedstorage,20oldnative
regioncomparisons,94eligiblecontinuations,35renderer,29archiveobjectchecks and
clock/inheritedauditspassed. AllnonEBOOT/SFOpayloadsame r206. FinalELFhashmatches
allhashbearingreports. No target execution or tests. Evidence directory:
_AI_OUTPUTS/Codex/logs/r207-mip-layout incl source diff, native/bridge listings,
patchbytes, older-layout-review.json, reports. Audit_binary createsdisasm;
audit_inherited createspatch.production.i BEFORE audit_continuations (dependent).
Installer compiles4inlinedwrite/flush pairs +3calls tosharedjump helper.

Older r170/r173/r184/r193/r206 actualfrozenELFs have identical4mathregions:
builder+c6 length98 (shortaxisstop), +518 length60 (existingchain),
SubImage+dc length150 (published-countcopy),+896 length4c (unclampedoffset).
No claimthese caused originalr193heapcorruption. No measuredFPSbenefit.

OPEN: native automatic mipgeneration still stops atshortaxis anditsnegative
levelcountpolicy remains; thispass fixes STORAGE for explicitmipuploads, not
newfiltering. NPOT sampling/padding andGPUtransfer synchronization remainreview
areas; native4frame retirementhorizon inherited. Buildsupplied8bitPOTtexture
creation optimizationr206 retained. Animation timer/voice code already audited,
not newlychanged. User stillneeds real crowdperformance and fullstability;
do not substitute repeatedloading-only improvementclaims. Next useful work:
native animation/skinning/draw CPU cost in crowdedscene paths, with oldlogs
as limitedprofile context (~950draws,21-26FPS), avoiding blanketpose/frame skips
because nativeSkeletonUpdate alreadycachesframeupdates andforceoverrides.

Historical r206 handoff follows.


## Current r206 handoff (2026-09-10, supersedes r205)

Persistent goal ACTIVE; progress this turn. Do not mark complete. No tests/test
suites, native/game/emulator execution, Vita contact/install. Compilation and
static inspection allowed. No proactive agents; preserve inherited dirty files.
No resolution or visual changes. Latest device evidence remains r193.

Delivered r206 / MCSM 1.57 STORAGE, BUILD=2026-09-10-r206-STORAGE.
VPK _AI_OUTPUTS/Codex/vpk/r206/MCSM-1.57-r206-STORAGE.vpk, 3704024 bytes,
SHA256 0CF5AAE30D15DADBE3A469117F6ABF6122739240B8CE1F8769EB6E18067EEEC8.
ELF SHA256 47A92843EF3AC921C19FC677A96BBC4E1DB70B6C0D3FECEEAB34EFFC45EF7A54.
Frozen source253files, VPK/ELF/EBOOT/START/manifest/SHA. Same Drive file IDs and
tester folder as r205; cloud VPK modified 05:26:44.121Z, START05:26:46.727Z.
Cloud listing has one VPK plus START; mounted VPK SHA and START bytes verified.
Canonical latest_shared VPK matches. No user data/settings/cache changes.

New source/utils/texture_storage.c/.h, CMake inclusion and startup call before
module init. Exact native InternalCreateTexture at5854fc, creation loop585ef8,
GL image call585f2c (offseta30, originalBL ebfec3eb -> PLT536ee0). Fingerprints
prologue4words and entire22word loop with NULL pixels. Params r4; width/height/
levels uint16 at20/22/24. Skips ONLY intermediate allocation calls for square
POT4..4096, legal3..13levels, unsigned-byte RGBA/RGB/ALPHA/LUMINANCE/LA. Base and
final calls retained. Real pixel uploads later unchanged. Rectangular/NPOT and
packed types excluded. Native GPU builder repeats all prefix downscales on each
level; 1024 square11levels:11calls/55downscales ->2calls/10downscales on success.
Static workload reduction during texture creation, NOT measured FPS/crowd gain.

44byte ARM cave: push r0-r3/ip/lr24; helper(params,level,format,type at oldSP+12);
conditional popNE pc skips; otherwise restore and tailcall original GL PLT.
Helper compiled leaf integer-only. Range-checked BL, caches flushed. No waits or
allocations added; mismatch retains original. TEXTURE_STORAGE_SESSION reports
installed and image_calls_skipped. Existing r203/r205 patches intact.
Production zero warnings;37targeted+44retained-mip static checks; clock caves,
94eligible continuations,35renderer and29archive objects passed. All non-EBOOT/
SFO VPK payload identicalr205. Eight audit reports match final ELF where hashed.
Evidence _AI_OUTPUTS/Codex/logs/r206-storage; release change doc has full detail.
prepare/package/finalize scripts already run; do not rerun one-shot blindly.

User explicitly asked to check current animations: reread animation_clock.c,
voice_clock.c and main lifecycle reset call; retained final-ELF clock audit passed.
Ordinary active elapsed time no longer loses >100ms per hitch; observed audio
pauses excluded, >5s unexplained active gaps dropped, explicit native controls
preserved. Power callback resets clock epoch before publishing foreground;
next game frame rebases both step and actual time. Voice uses existing FMOD
position samples via live channel/time-parent mapping. Samples older than250ms,
ambiguous mappings, scripted seeks and native speed/pause controls fall back to
native timing. No extra FMOD queries or audio seeks. r202 redundant scene lookup
and r204 redundant volatile VFP saves removed. No new animation change inr206;
current source byte-identicalr205. Runtime correctness remains unproven.

OPEN: rectangular mip footprint/offset mismatch described in r205 and current
change doc. Must coordinate allocation, relocation size and mip offset; never
fix only one. Full crash/suspend/animation correctness and >=30FPS crowds remain
unresolved. Do not claim storage optimization fixes steady crowd costs or the
original r193 heap corruption. Native binary/SDK archive remain authoritative.

Historical r205 handoff follows.


## Current r205 handoff (2026-09-10, supersedes r204)

Full persistent goal ACTIVE: no crashes, deeper animation/native/older-version
review, online fixes, substantial crowd performance >=30FPS. This turn PROGRESS:
confirmed allocator hazards, repaired lifetime/OOM/DMAcopy paths, compiled and
delivered. No blocked/no-progress count. Do not mark full goal complete. No
proactive agents. Preserve inherited dirty files. No tests/test suites, native,
game or emulator execution, Vita contact/install. Compilation/static inspection
are permitted. User's no-resolution/visual-change preference remains.

Delivered r205 / MCSM1.56 MIPSAFE, BUILD=2026-09-10-r205-MIPSAFE.
VPK `_AI_OUTPUTS/Codex/vpk/r205/MCSM-1.56-r205-MIPSAFE.vpk`, 3703184 bytes,
SHA256 `84B2BD955D96451E664634B980E7682EECE5975A645A29EBCE54B9B85D3995BB`.
ELF SHA `F6C710ADC9ECD59EBB49865E20D37A7662DE695B9C6C817322959A619F7E47C5`.
Frozen source250files, VPK/EBOOT/ELF/START/manifest/SHA. Latestsharedhashmatches.
Same Drive VPK ID1-zD9LRvcqbGrTwMKtsYTpAfQs9AlqwJG, same testerfolder
1WiQxnH503ILD9Ln6Gwa_a-Jc1-Y_Dhs1. Cloudmodified05:09:23.680Z, START05:09:33.138Z
size4025. CloudoneVPK+START and mountedVPKSHA/STARTbyteparity verified. No
user settings/cache/data changes. Mipgeneration/filtering/animation/audio/lifecycle
unchanged. Latestdevice logs remain r193, no newhardwareevidence.

r205 extends source/utils/texture_update.c, header snapshot6/reportline. Native
pinned gpu_alloc_mipmaps in finalELF0x810775d8 (r2030x81077030), same offsets.
Native firstmip growth called vgl_realloc at+7b4 withno lastusecheck. vgl_realloc
directlydelegatesmspace/libcallocator, canmove/freeGPULiveoldstorage. Existing
manualfallback usesdeferredretirement but copieduncheckedallocresult at+7da.

New startupnativepatches independentfromretainedr203SubImagepatches:
1. +7b0 eightbyteThumbliteraljump ->texture_mip_realloc. Replaysptrtex+28 and
   size r6, passes current texr3 asarg2. Pushr3/lr8bytes, Ccheckedhelper, restore,
   resume+7b8|1. Helperlast_frame=tex[0]; if!=UINTMAX && unsigned(vgl_framecount-
   last_frame)<=4 returnsNULL toselectNATIVEmanualclonepath, countsdecision.
   Otherwisecallsnativevgl_realloc. Native r8=1 oncount<=0 selectsfallback;
   predicate/frameguards checked. NocalltoGPUFinish/Wait/Delay/newallocator.
2. +7e0 eightbytejump ->texture_mip_allocation_result. r0allocationresult,
   r3origheightloadedat+7de. NULL: addsp188,popr4-r11/lr, tailCtexture_mip_oom
   setsGL_OUT_OF_MEMORYonlyifnoerrorandcounter. Oldtexdata/count/descriptor/
   retirementrecordsunchanged. Successstoresnewptrsp108, computesexactoriginal
   ALIGN(width,8)*height*bpp fromsp76/r10/r3; source texsp92+28. Pushr4/lr8bytes,
   Ccopyhelper, restorethenresume+816|1 ORIGINALretirementblock. Helperretains
   nativeDMAeligibility size>=8192andbothaddresses<81000000. SyncsceDmacMemcpy
   negativeerrorfallsbackfullsceClibMemcpyoriginaldst/src/size. Noimagechange.
Native mipdownscale loops/descriptorpublishing/purgequeue unchanged. Recentuse
clonecanholdold+newmemorytemporarily; no blanketGPUwaitadded. Four-framehorizon
andrender-target/copy synchronization assumptions are inherited, not provenall.

Startupchecks9mipfingerprintregions+2allocatorBLdestinations andalignedsites;
oldSubImage7regions+2BLsretainchecks. CMakeSDKarchiveSHAunchanged. Patchstartup
beforeAndroidmoduleinit. NewreportTEXTURE_MIP_SESSION installed/realloc_skipped/
allocation_failed/dma_failed. Counterrealloc_skippedincludesfailedcloneattempts.
59targetedstaticchecks, production0warnings, nativeclockcaves/94eligible
continuations/35renderer/29archiveobjects passed. NonEBOOT/SFOpayloadsame r204.
Native/game/emulator/tests/deviceNOTexecuted. FullFPS/animation/suspend/crash
goal unresolved. No claimoriginalr193crashcausedbytheseorallfixed.

Evidence `_AI_OUTPUTS/Codex/logs/r205-mip-lifetime`: audit_mip_lifetime.py,
fullfinalasm/syms, helpers/nativegpu_alloc_mipmaps/vgl_realloc, originalpatchbytes,
literaljumpbytes, older-mip-review.json, fiveoldbinaryallocationexcerpts/hashes,
source-r205.diff/reports. prepare/package/finalize areone-shot.
Olderactualr170/r173/r184/r193/r204 allsameunsafe realloc/uncheckedfallback/
retirement. Onlineprimarysource inspected:
https://raw.githubusercontent.com/Rinnegatamante/vitaGL/master/source/utils/gpu_utils.c
lines754-850 has same realloc/manualcopy pattern and min-axis mipchain loop.
No safeupstreamreplacement established. Docs link githubblobsource.

Next high-prioritynativework remainsRECTANGULARmipallocation/layout: actual
gpu_alloc_mipmaps fullchain sum/generation stopswhen eitheraxis<=1, butexplicit
higherlevelrequestsetsnewmipcountandreusesoldstorage. glTexSubImage2D mipoffset/
relocationbytes useheight>>levelwithoutclamp1. r203fixeduninitializedstride, NOT
allocation/offsetchain. Needcoordinateallallocation/update/relocationpaths,
don'tonlyenlargeonebufferorclaimr205fixedrectangles. NativeengineInternalUnlock
clampsbothlogicaldimsto1, socasesbeyondshort-axis mip existinitsuploadsemantics.
Earliernativecallerextracts `_AI_OUTPUTS/Codex/logs/r204-mip-storage` (r203ELF):
glTexImage2Dlevel>0 calls gpu_alloc_mipmaps at81066230 andglGenerateMipmap(-1)
at8106a5d2. Bothignorevoidreturnthenupdateparamsusingtexfields; ourOOMretainsold
fields. Native InternalUnlockuncompressedSubImageatengine58721c. Do notlose
r205retirement/OOMrepairswhenfixingfootprints. NewerSDKsourceonlylead; actual
pinnedarchiveauthoritative. No repeatedsmallFPSclaimforcrashfixes.

Historical r204 handoff follows.


## Current r204 handoff (2026-09-10, supersedes r203)

User asked again to review current animations. Full persistent goal remains
ACTIVE (crashes, deeper animation review, substantial performance, >=30 FPS
crowds). This turn made PROGRESS: native/source animation review, concrete
speech-hook overhead removal, production build, verified package delivery.
No blocked/no-progress count. Do not mark full goal complete. No proactive agents.
Preserve inherited dirty files. No tests/test suites, native/game/emulator
execution, Vita contact or installation; compilation/static inspection allowed.

Delivered r204 / MCSM 1.55 ANIMCALL, BUILD=2026-09-10-r204-ANIMCALL.
VPK `_AI_OUTPUTS/Codex/vpk/r204/MCSM-1.55-r204-ANIMCALL.vpk`
3701746 bytes, SHA256
`239BE38BDBDBA2E0EA8466A610276CE20754C4A8D6DAC8CFBBE04EA960D3C2A7`.
ELF SHA256 `461638F588DDF272F23835FAABC7FA248222ECDC4F7F3C4E18DE0380DD724121`.
Frozen source249files/ELF/EBOOT/VPK/manifest/START/SHA. Latestshared matches.
Drive same VPK ID 1-zD9LRvcqbGrTwMKtsYTpAfQs9AlqwJG, same tester folder
1WiQxnH503ILD9Ln6Gwa_a-Jc1-Y_Dhs1. Cloud modified04:56:19.088Z; START04:56:21.959Z
size4035. Cloud and mounted directory exactlyoneVPK+START; mounted SHA and
START byte parity verified. Old VPK replaced in place, no settings/cache changes.

Only executable behavior change: source/utils/voice_clock.c advance_code removes
four volatile VFP push/pop instructions. Native Advance+0xc0 VMLA last uses
s14/s15; next nativecall ProcessFades+0xc8 consumes softfp r0/r1/r2, already can
clobber caller-saved VFP. Only s16/s17 (d8) need survive helper. Actual compiled
voice_candidate0x8102cb60 is a leaf, touches no d8-d15/s16-s31. Retain 24byte
GPRpush/pop (r0-r3,ip,lr) and8byteSPalignment; only s16 replaced by returnbits.
No-speech branch still skipshelper/frame. Removes192bytessave+192restore per
controllerhelperentry while target_count>0, including controllerswithnomatch.
Cave88->72bytes; newliteralindexes15resume,16helper,17target_count; literal
loads offsets0x38/0x14, no-target BEQ0a000007 targetsword13. All checked and
disassembled. Metrics/audio checkpoint caves STILL preserveallvolatileVFP.
All voice binding, authored-seek, gates, positions and freshness decisions
byte-identicalr203. animation_clock/main/patch/glutil/FMOD/IO/config/texturepatch
byte-identical. Other edits onlyREADME/buildlabels/perfreportheader/newchangeDoc.

38targetedstaticchecks, production0warnings, previousclockcaves/94eligible
continuations/35rendererchecks/29archiveobjects passed. NonEBOOT/SFO payload
identicalr203. Evidence `_AI_OUTPUTS/Codex/logs/r204-animation`, targetedscript
audit_animation_call.py, emittedcave/nativeexcerpts/fullasm/helper/source diff.
Package/prepare/finalize scripts one-shot, do not rerun blindly.

Animation review doc CHANGES_2026-09-10_r204.md covers native flow and limits:
defaultanim_rate1 fullrate, activedtfrommonotonicminusobservedaudiopauses;
nativeAdvance controller/scene scaling/fades/loop/end; FMODsample to owning
controller then native_SetCachedTime timeparent propagation. Suspend resets
clock epoch and actualdt. Stale samples >250ms fromframestamp fallbacknative;
simultaneous voices sharingownerambiguous; explicitseeks/scalesnative. Long
activehitches cancrossshortauthoredcues. No changedtimingrulethispass. Not
proofallanimationsfixed; no measuredFPS or allcrashes/suspendstability claim.
Latestmountedlogs unchangedr193: loader1220bytes Sep9 01:32:49,
performance1408607bytes Sep9 01:33:10. No newhardwareevidence.

Independent mip allocation review begun before this animation steering:
`_AI_OUTPUTS/Codex/logs/r204-mip-storage` holds extracted r203 pinned functions
gpu_alloc_mipmaps, glTexImage2D, glGenerateMipmap, vgl_realloc,
gpu_alloc_mapped_aligned. NO mip allocation fix made inr204. Continue separately.
r203gpu_alloc_mipmaps0x81077030: pushr4-r11/lr thenlocals188; texmipcount+5,
data+28. Fullchain allocation/generation stopswhen EITHER axis<=1; explicit
laterlevels reuseexistingstorage. Inspect0x81077364 onward, especially
810777deallocation/fallback, before editing. NewerSDKsource isonlylead; actual
archive pinned. glTexImage2Dlevel>0 callsat81066230; glGenerateMipmap(-1)at8106a5d2;
bothcallersignorevoidreturnandthenupdatetextureparams. vgl_reallocdelegatesmspace
realloc withnoGPUfence. Needconfirmactualinflight/storage/rectangular/OOM hazards
beforechoosingfix, not blindly swapdriver. r203subimage stride/OOMfix retained.

Historical r203 handoff follows.


## Current r203 handoff (2026-09-10, supersedes r202)

Full user goal remains ACTIVE: older-version crash review, deeper native
animation/crash work and online fix research, no crashes, >=30 FPS crowds.
This was a PROGRESS turn: confirmed native memory-write bugs, source fixes,
older-binary comparison, compilation and delivered r203. No blocked audit count.
No proactive agents. Preserve dirty/untracked repo files. User preference:
no tests/test suites, native/game execution, Vita contact or install; compilation
and static source/binary/package inspection are permitted. No new device logs.

Delivered r203 / MCSM 1.54 MIPWRITE, BUILD=2026-09-10-r203-MIPWRITE.
VPK `_AI_OUTPUTS/Codex/vpk/r203/MCSM-1.54-r203-MIPWRITE.vpk`
3701718 bytes; SHA256 `F7D5D9424DA571EC2A290089F9C39A3AA15A4582F7FC925B8F8AF76E72F9C7D8`.
ELF SHA256 `31ECDF68331197A5CA5562156701584237EDB3F3795D74474EC926F5C28D9801`.
Frozen VPK/EBOOT/ELF/source248files/manifest/SHA/START. Canonical latestshared
mcsm_latest.vpk matches. Replaced same Drive VPK ID
1-zD9LRvcqbGrTwMKtsYTpAfQs9AlqwJG in tester folder
1WiQxnH503ILD9Ln6Gwa_a-Jc1-Y_Dhs1. Cloud modified2026-09-10T04:42:17.842Z,
START modified2026-09-10T04:42:26.020Z size4033. Cloud and mounted one-VPK,
mountedVPKSHA and STARTbyteparity verified. No settings/cache/userdata changes.

Confirmed bugs in actual pinned glTexSubImage2D (not inferred from newer SDK):
1. Recent-use relocation with mip_count>1 precomputes jumps and po2_w, but never
initializes sp+84 (mip_stride). Level>0 later takes precomputed-jumps branch and
reads sp+84 at +58a. Only store to that slot is +8ec in the separate nonrelocation
recompute branch. Garbage stride can write outside texture across rows.
2. Relocation allocator call +6b8 returnsnewdata inr0; native code copies into it
at +6d6 with noNULLtest. Originaldata retirement and pointerchanges followcopy.
T3Texture_iPhone::InternalUnlock callsuncompressedSubImage atengine58721c,
level fromLockContext+c; dimensionshalvefloor1 in5870c4..ec. Actualenginepath.

New source utils/texture_update.c/.h linkedinCMake, so_patchcallsstartupfixbefore
otherpatches. Startupchecks nativeprologue5halfwords, mip pre/postdivision words,
resumeinstructions, allocationsuccess8bytes, failureepilogue, twoBLtargets
__udivsi3 andgpu_alloc_mapped_aligned. ArchiveSHAstillpinnedandunchanged. Both
sitesaligned4. Onlytwo8byteThumbLDRpc-literal jumps written thenflushed. No
liveunhook/re-hook; startup beforeAndroidmoduleinitializers. Mismatchlogsand
retainsoriginal. No generalGLlocking/heapwalking orGPUretirementchanges.

MIPpatch +580 ->texture_mip_stride nakedThumb:
- readslevel/basewidth fromsp52/56, logicalwidth=max(base>>level,1) storesp56;
- physicalstridepixels=max(nextpow2(base)>>level,8) inr8;
- nativebpp r4 givesbytestride r3/sp28; keepsnativemipoffsetr7;
- rejoins+59c|1. Preservesr4-r7,r9-r11,SP/allVFP; noBL/division/allocation/wait.
Corrects nativewrong bulkcopywidth base/(2*level) tobase>>level. All nativeformat
conversion/rowwrites and selectedmips preserved, no quality/resolution change.

OOMpatch +6bc ->texture_allocation_result nakedThumb:
- ifr0nonNULL replay9b07,4652,9905,9011 thenresume+6c4|1;
- ifNULL addsp156,popr4-r11/lr (nineoriginalsavedregs), tailbranchC errorleaf;
- errorleafsetsGL_OUT_OF_MEMORYonlyifnoglerror andincrementsatomicfailurecounter;
  nocopy/free/allocation/log/wait onfailure. Oldtexture/GXM/purgeentries unchanged.
- newreport TEXTURE_WRITE_SESSION installed=%u allocation_failed=%u; snapshot2.
No success-path counter/clockread. Existing glutilwrappermayconsumeglGetError;
oldnativeengineUnlockdoesnotcheckitafterSubImage, butoldtexture remainsvalid.

Finalnativefunction glTexSubImage2D0x81067128. Compiledthunks/registers/jump
literalvariables inspected.36targetedstaticchecks,0compilewarnings, retained
clockcaves/94eligiblecontinuationABIs/35rendererchecks/29archiveobjects pass.
No tests/nativeexecution/device. Evidencefolder
_AI_OUTPUTS/Codex/logs/r203-texture-write withaudit_texture_write.py (staticonly),
fullfinalasm/symbols, nativeengineunlock, oldercallsiteasm, copiedpatchbytes and
helperexcerpts, source-r203.diff/reports. Package scriptone-shot. Newsource
includedinarchive verifiedbyteparity; nonEBOOT/SFO VPKentriesidenticalr202.

Older frozen r170,r173,r184,r193,r202 glTexSubImage2D allsameframe/bugoffsets.
older-driver-review.json containsELFhashes; no claimolderbuildsnevercrashed.
Rollbackwouldnotremove theseparticularbugs. Thetwohazardsareconfirmed,
butoriginalr193GPUheapcrashattributionstillNOTPROVEN (sparsecorewriterunknown).
Latestmountedloader1220bytes/performance1408607bytes Sep9r193 andcore1100736bytes
Sep8 unchanged. No newanimation/suspend/FPSverification. Fullgoalunresolved.

Other codebyte-identicalr202: animation_clock(includingr202sceneoptimization),
voice_clock, FMODoutput, glutilconversion, buffer guards, IO, config, mainlifecycle.
CurrentlifecyclecallbackflagsmatchinstalledSDK: SUSPENDING00400000,
RESUMING00800000, RESUME_LIVEAREA00200000. No newlifecyclechanges thispass.

Useful next native work: rectangular mipchain allocation/offsets and OOM paths
outsideglTexSub relocation. Newer gpu_alloc_mipmaps source has fullchain loop
whilew>1&&h>1, manualreallocfallbackcopyunchecked, and latermipcount>1 doesnot
realloc. Do NOT assumenewer sourcematch; inspect pinned actualgpu_alloc_mipmaps
and_glTexImage2D callers. glTexSub relocation mipsize/jumps alsohalvesheightto0
ratherthanclamp1; currentpatch doesnotfixnativeoffset/chainallocation. Existing
r198spancheckvalidatesmipcount/rect butnotactualallocationfootprint. Confirm
actualsupportedranges/storage beforealtering. Also softwarecompresseddecoder
allocationchecksnotcoveredbydirectcompressedallocatorNULLhandling. Do not redo
r203stride/OOMrepair or advertiseitasmeasuredcrowdFPSgain.

Historical r202 handoff follows.


## Current r202 handoff (2026-09-10, supersedes r201)

User's latest steering: also check how animations currently work. Full goal is
still ACTIVE: older-build stability, deeper native animation/crash work, online
fix research and at least 30 FPS in crowds. This turn made concrete native/source
and delivered artifact progress. Do not mark the full goal complete or blocked.
No consecutive no-progress blocker. No proactive agents. Preserve dirty files.
User preference: no test suites, native/game execution, or Vita contact/install;
static source/binary/package inspection and compilation permitted.

Delivered r202 / MCSM 1.53 ANIMSCENE, BUILD=2026-09-10-r202-ANIMSCENE.
VPK `_AI_OUTPUTS/Codex/vpk/r202/MCSM-1.53-r202-ANIMSCENE.vpk`
3700605 bytes, SHA256 `F03255054145D84A222783E282E08B933147FB7A0625873A33CF46EB70A2D14C`.
ELF SHA256 `106A132383AA94C066B92F3CFAC3AD69E64C544BFE20E2C503DA987798F74B53`.
Frozen VPK/EBOOT/ELF/source245files/manifest/SHA/START HERE. Canonical
_AI_OUTPUTS/LATEST_SHARED/vpk/mcsm_latest.vpk matches. Replaced same cloud VPK ID
1-zD9LRvcqbGrTwMKtsYTpAfQs9AlqwJG in tester folder
1WiQxnH503ILD9Ln6Gwa_a-Jc1-Y_Dhs1. Cloud modified2026-09-10T04:27:31.847Z,
START modified2026-09-10T04:27:41.122Z size4003. One-VPK cloud listing plus mounted
VPK hash and START byte parity verified. User settings/data/cache untouched.

Change only: added mcsm_animation_scene_patch to animation_clock.c/header and
so_patch startup call, plus build/version/readme/change doc labels. All existing
clock calculations/caves, voice_clock, FMOD output, glutil, buffer guards, IO,
config and renderer/cache implementations retained byte-identical to r201.

Native finding: PlaybackController::Advance ced990 resolves GetScene twice on
its non-null scene arm. Each GetScene ced8bc calls recursive GetTopParent97b81c.
GetTopParent has 4 atomic reference updates per parent link, one final root
increment; GetScene releases that root with one decrement. Removing the second
GetScene avoids 4*depth+2 controller-reference atomic updates plus traversal.
IMPORTANT: PtrModifyRefCount(Scene*,int) ba35f0 is bx lr NO-OP in suppliedengine;
it is not a real strong Scene reference. Do not claim removed Scene atomics.

Patch exactly8bytes at ceda00: edd08a07 (vldr s17,[r0,#28]) and ea000008
(b ceda2c). Reads scale from first scene result; existing null path scale1;
rejoins native dt/scale/fades/SetTime. No timing change, skipped pose, per-frame
new helper, allocation, cached object pointer, or extra clock. First GetScene's
controller-reference operations remain native. Startup fingerprint verifies
three symbol offsets, Scene no-op leaf, entire80bytes ced9dc..ceda2b beforecopy;
flush8bytes; before moduleinit; mismatch keepsoriginal. No livehookchanges.
First implementation retained no-op releasecall, but it was removed before first
build after nativeleafinspection; only final8byte version was built/delivered.

Production compile0warnings.22targeted staticchecks; retained clock caves,
94eligiblecontinuationABI,35rendererchecks,29archiveobjects allpassed. Original/
patched80byte selection blobs decoded withobjdump; no execution. FinalELF contains
code/fingerprint and invokespatchbeforeexistingclock/voicepatches. All VPK
payloadentries exceptEBOOT/SFO identicalr201, SFO01.53. Evidencefolder
_AI_OUTPUTS/Codex/logs/r202-textures; change doc
MCSM_VITA_RELEASE/CHANGES_2026-09-10_r202.md. Package script one-shot.

Current animation review: controllers once/frame, activeelapsed Metrics time,
observed dialogue→timeowner→LipSync2 child cachedtime. r199freshness/seeklogic and
r200target lookup retained. Native SkeletonUpdate has framecache+forceoverride;
do notblindlyskipupdates. Largeactivehitches maycrossshortauthored cues remains
unresolved. r202 optimizes scene lookup, DOES NOT add anotherlip-sync/timerfix.
No measured FPSgain; no claim perfectanimation/stability/30FPS.

Texture review (no changes): extracted pinneddriver _glCompressedTexImage2D,
gpu_alloc_compressed_texture, glTexSubImage2D, CopyTex2D funcs from actualr201ELF.
Direct compressedallocator at81075e8e checksallocationNULL, at81075e98 checks
sourceNULL, sourceNULL→8107605c zero-fill. Thus NULL is safe on directformatpath;
softwareformatdecode temporaries are separate unchecked allocations. Do not
inferallformats safe or removeallzerotemporaries blindly. Compressedwrapper
currently malloc+zeroesNULLsource and continuesonOOM; mips>0droppedinherited.
Raw CopyTexImage/SubImage allocatewidth*height*4 unchecked, readpixels thenraw
uploads bypassourguards. Engine has no direct2DCopyTex/glReadPixels imports
(nm-D), extensionlookupnotruledout; no proofused/originalcorruptionwriter.
Sparse r193heapwriterstillunknown, texture-lookingfreeblockdataisnotproof.

Latestmountedlogs unchanged: loader1220bytes/performance1408607bytesSep9r193,
latestcore1100736bytesSep8. No r194-r202 hardwarelog. r193 bufferpoolwasNOT
bottleneck (busy/denials/allocfail/fences0); alreadyremoved1sallocatorwaitr195.
Futureworkshould investigate actual remaining native writer/caller paths or
unresolved cue behavior, not duplicate implementedoptimizations or turnnormal
allocations into speculativefailures. More detail in historicalr201/r200notes.

Historical r201 handoff follows.


## Current r201 handoff (2026-09-10, supersedes r200)

Full goal remains older-build stability/deeper native animation and crash work,
online fixes research and at least 30 FPS crowds. This turn made concrete source,
binary-investigation and delivered-artifact progress. Goal remains ACTIVE. Do not
mark complete or blocked; no repeated no-progress blocker. No proactive agents.
User preference: no test suites/game/native execution; static inspection and
compilation allowed. No Vita contact/install. Preserve inherited dirty files.

Delivered r201 / MCSM 1.52 BUFCHECK; BUILD=2026-09-10-r201-BUFCHECK.
VPK `_AI_OUTPUTS/Codex/vpk/r201/MCSM-1.52-r201-BUFCHECK.vpk`
3,699,996 bytes; SHA256 `B80A49597393120B50AC2CC5AA1A7B918C0C87647B9B8DC8E264E58E7E0CDA94`.
ELF SHA256 `4B2BF6B1A954C59A8247A3ACF626ED103DE429B9E8C58C504216836CCFB60B60`. Frozen VPK/EBOOT/ELF/source244files/
manifest/SHA/START HERE. Canonical mcsm_latest.vpk matches. Replaced same VPK
cloud ID 1-zD9LRvcqbGrTwMKtsYTpAfQs9AlqwJG, tester folder
1WiQxnH503ILD9Ln6Gwa_a-Jc1-Y_Dhs1, timestamp 2026-09-10T04:13:50.776Z.
START timestamp 2026-09-10T04:14:02.455Z, 4102 bytes. Mounted one-VPK, SHA and
START byte parity verified. User data/settings/cache untouched.

Changes: buffer_guard.c/.h, CMake wrapper switches, perf_trace diagnostics/version,
init/build/version/README/change doc only. Animation/voice/audio/render/cache
source retained from r200; no resolution/visual/timing/quality changes.
- __wrap_glGenBuffers constructs pinned native 20-byte VBO using vglMalloc,
  checks NULL, initializes all metadata zero and last_frame=UINT32_MAX.
  Partial failure frees only newly generated objects, zeroes batch output,
  sets GL_OUT_OF_MEMORY. Native glGenBuffers dereferenced NULL unconditionally.
- allocate_storage validates VBO and negative signed byte count, calls original
  glNamedBufferData(name,size,NULL,usage), checks storage pointer/exactsize before
  copying, reports GL_OUT_OF_MEMORY on failed nonzero/storage-only allocations.
  Native allocation policy, collector/recovery and retirement untouched.
- Large fresh copies >=8192 with BOTH src/dst <0x81000000 use sceDmacMemcpy,
  exactly the pinned SubData eligibility; negative result fully falls back to
  sceClibMemcpy. Others use CPU. Adds no allocation/fence or early retirement.
  This targets eligible initial/resized uploads, not measured steady-state FPS.
- Bound glBufferData and glGenBuffers imports point to checked wrappers in final
  ELF's default_dynlib. allocate_storage inlined in __wrap_glBufferData. Unused
  __wrap_glNamedBufferData discarded by section GC; original named helper still
  linked and receives NULL source. Existing SubData/MapRange guard logic retained.
- Snapshot/caller/header expanded 2->4 values, adding rejected_storage and
  allocation_failed to BUFFER_GUARD_SESSION. Failure-only atomic increments.

Evidence `_AI_OUTPUTS/Codex/logs/r201-buffers`: source-r201.diff, final wrapper
excerpts, native-allocate/vertex-create/index-create/map.asm and 15 older driver
excerpts across r170,r173,r184,r193,r200 (with actual ELF hashes).
Native engine AllocateGLBuffer578f4c calls glBufferData at578f80 and checks error
578f84. Failure returnsfalse and recordsfailedVRAM. VertexPlatformCreateStream
57bca8 GL-storage branch calls578f4c at57bdb8 and onfalse deletesname/returnsfalse.
Older r170 glGenBuffers vglMalloc20 immediately writes through result. Older
r173/184/193 glBufferData stores allocatorresult then memcpy without NULL check.
Therefore rollback does not remove this particular OOM hazard; not proof older
releases were crashfree, nor proof this caused original GPU metadata corruption.

Production compile zero warnings. 33 targeted source/native/compiled/import
checks passed; retained clock caves,94continuationABIs,35rendererchecks,29pinned
archiveobjects passed. No execution/test suites or device use. Source check first
matched a sceClibMemcpy mention in a comment; corrected to actual call token,
then passed. No source implementation modified to satisfy a false audit result.
All VPK entries except EBOOT/SFO identical r200; SFO01.52. Scripts edit/prepare/
package/finalize are one-shot and must not be blindly rerun.

Performance evidence: latest r193 session BUFFER_SESSION pool521408 bytes,
rotated302732, allocated1869, budget_denied/size_denied/busy/allocfailed/backoff0;
buffer_gpu_fence0. Do not increase pools or change fences as an explanation for
observed r193 slowdown: logs contradict that bottleneck. Existing allocation
recovery 1s sleep was already removed at exactcallsite in r195; don'tredo.

Next substantive native work: original r193 GPU-heap writer still unknown.
Our metadata lock does not make all vitaGL thread safe. Native constructor's
non-GL branch ignores PlatformLock return before memcpy; ensure any future OOM
change accounts for caller error handling, not just local NULL checks. Supplied
assets usually take GL cap21 branch. Native RenderDevice MapGLBuffer failure
handling and unguarded whole-buffer map/parameter paths are additional suspects,
but do not blindly wrap everything or suppress errors.
Texture-looking data appeared near corrupt allocator node in r193 sparse core;
compressed texture update/copy paths may warrant a separate native capacity/
lifetime review after r198 covered uncompressed BGRA/upload bounds. That is a
possible next investigation, not an established fault cause.

Full goal still unresolved/unverified: source of original GPU overwrite, complete
animation/suspend correctness, short cues crossed by large active dt, possible
stuck native mixer hang, sustained30FPScrowds. No r194-r201 hardware logs; newest
mounted loader1220bytes andperformance1408607bytes still r193/Sep9. Do not stop
solely for old logs when useful source/native evidence can change the next step.

Historical r200 handoff follows.


## Current r200 handoff (2026-09-10, supersedes r199)

Active full goal: older-build stability, deeper native animation investigation,
online fix research, and 30 FPS with crowds. Latest user steering asks how
animations currently work. Concrete progress delivered r200; goal remains ACTIVE.
Do not mark complete: full synchronization, crash elimination and crowd FPS are
not verified. No repeated no-progress blocker. No proactive subagents. User
prefers no test suites/native/game execution; compilation and static inspection
are allowed. No Vita contact/install. Preserve inherited dirty/untracked files.

Delivered MCSM 1.51 r200 MIXSTOP, boot BUILD=2026-09-10-r200-MIXSTOP.
VPK `_AI_OUTPUTS/Codex/vpk/r200/MCSM-1.51-r200-MIXSTOP.vpk`
3,699,543 bytes; SHA256 `44BAD4A806F6822BF15B81BB36288EF21AEAADAF71BB5EB7BC9ED76D808B1E56`.
ELF SHA256 `E1FA4B50D811BE7C964EF48CAD8F14EB877DA53CC3AE73AC93401C01E2CA74FD`. Frozen ELF/EBOOT/VPK/source243files,
manifest/SHA256/START HERE in r200. Canonical mcsm_latest.vpk matches.
Replaced same cloud VPK ID 1-zD9LRvcqbGrTwMKtsYTpAfQs9AlqwJG in tester folder
1WiQxnH503ILD9Ln6Gwa_a-Jc1-Y_Dhs1. Cloud timestamp 2026-09-10T03:57:45.382Z;
START HERE timestamp 2026-09-10T03:58:01.362Z, 4066 bytes.
Cloud listing exactly one VPK plus START; mounted SHA and START byte parity
verified. No user data/settings/cache touched.

Changes only FMOD output, speech-table lookup and version/docs:
- output_quiesce closes admission under g_out.lock, increments generation,
  waits acquire on in_callback AFTER releasing lock. Closing also clears running
  and state. All native mixing/gain/port recovery/hardware submission belongs to
  an admitted callback. Five exit paths publish release before retries/sleeps.
  Running/started/thread_exited atomic; in_callback atomic. No forced thread kill.
- out_stop now really quiesces BEFORE FMOD frees its graph. Old flag-only stop
  plus delayed bounded close wait left a confirmed UAF race. FMOD ignores the
  error codes, so leaking our ring did not keep native state alive.
- Pending PCM carries generation and passes the admission gate even on retry.
  Stop/start invalidates it even if drain never observes started=0. Plain suspend
  does not change generation and preserves its pending grain without re-mixing,
  re-gaining, or re-rotating. No native/FM0D APIs added to stop.
- A permanently stuck admitted native callback now keeps stop waiting with a
  diagnostic; it cannot safely return to destruction. Possible hangs remain.
  Bounded OS join happens only AFTER quiescence, retains live UID/port/ring and
  refuses reinit on join failure. Do not describe this as all hangs/crashes fixed.
- target_slot ends its probe at first unused epoch: no deletions within epoch,
  so an empty slot proves absence. Removes up to seven unnecessary probes for
  unrelated controllers without changing target selection or seek/timing logic.
- voice_candidate/gather/update/ownership/native patch code byte-equivalent at
  source function level; r199 fallback recovery remains. All renderer/clock/cache
  source retained. No visual/resolution/audiorate/animationdetail changes.

Evidence `_AI_OUTPUTS/Codex/logs/r200-fmod-native`:
FMOD SHA f69cfc24132a860ceb2984a6e66a954dd48f6bdd1c081f2617a6635e4c9860da.
Full disassembly and targeted excerpts; exact native stop words checked.
Public close c0f6c releases SystemLockScope BEFORE c0f84 internalclose.
Internal36cd4 calls customstop36d8c, destroys mixer from36d98, close later.
Reconfiguration44a4c releases command locks, stop44ab4/close44ad8, thenfree.
Both ignore callbackerror. API scope mutex+1552c is distinct from mixer0/2/3.
Directread ba274->ba12c (PCM16 tempfloat conversion if resampler), directmix
ba008->b9b58 locks0/2/3; b9f34 unlocks3/0 (2 releasedearlier).
45684 commandflush releases1/3 before returning. mixerSuspend locks9 separately;
loader lifecycle does NOT call it. Don't blindly unlock native locks or terminate
threads. Official FMOD docs corroborate stop contract but newer ABI is not ours.

Potential next investigation: native resampler SystemI+14d58 has virtualmix at0;
PCM16 read ba12c allocates tempfloat c8550, virtualcall, converts81278, freesc88ec.
Its virtualerror path ba1cc ->ba1d0 appears to bypass free; do not patch without
ownership proof. Native constructor3a618..3a6a8 assigns vtable via PC relative
3adc4 and stores SystemI+14d58. This path isn't yet fully traced. Previous
incorrect comments said outputclose necessarily held mixerlock; shipped public
close specifically releases API scope and native stop contract needs quiescence.

Production build zero warnings. 38 targeted static source/native/compiled checks,
94 eligible continuation ABI checks, 35 renderer checks, native clock cave checks,
29 pinned archive-object identity checks passed. No execution or benchmark.
An audit orchestration first ran inherited before binary disassembly existed;
rerun sequentially passed. Targeted audit parser adjusted whitespace and whole
return keyword to avoid matching log string 'returns'; no runtime issue masked.
All non-EBOOT/SFO VPK entries identical r199, SFO01.51. One-time edit/prepare/
package/finalize scripts must NOT be blindly rerun.

Animation findings retained from r199: one active-elapsed world timeline, one
native controller update per frame; corrected owning dialogue controller feeds
native parent-propagated LipSync2/chore time. No separate facial timer needed.
Skeletonupdate already caches by frame with force override; skinning already
layout-dispatched and r171 batched unweighted copies. No blind repeated update,
fixed clamp, accelerated catchup or frame-only earlyout.

Full-goal outstanding: original r193 GPU-heap writer unknown; whole vitaGL not
made thread safe by r199 metadata guard; decoder/DSP hangs still possible; large
active dt can cross short scheduler cues; 30 FPS groups not established. Newest
mounted logs still r193 (loader1220 bytes, performance1408607 bytes, Sep9), no
r194-r200 device results. Do not stop only because logs are old when useful
source/native investigation remains. Detailed r200 changes in release/repo.

Historical r199 handoff follows.


## Current r199 handoff (2026-09-10, supersedes r198)

Active goal is the user's older-build stability/deeper animation and native
decompilation/online fix research/30 FPS crowds objective. Latest steering:
"also check how we do animations currently, they were an issue at one point".
This turn made concrete progress and delivered r199. Goal remains ACTIVE,
not complete or blocked. No no-progress blocker count. Do not stop at old logs
when useful source/native/history investigation exists. No proactive subagents.
User preference: no test suites/native execution; compilation/static inspection
allowed. No Vita connection or install. Preserve dirty/untracked source.

Candidate r199 / MCSM 1.50 ANIMLEASE, boot BUILD=2026-09-10-r199-ANIMLEASE.
VPK `_AI_OUTPUTS/Codex/vpk/r199/MCSM-1.50-r199-ANIMLEASE.vpk`
3,699,312 bytes; SHA256 `FAE694F71D93DC741966B411F4FCF6C5478C3D6A74636427881A8DEDA6AD6499`.
ELF SHA256 `A8F51ED31FFF999E2A65821CCCC802C58B95F52033B5A175C49B5E4E23726618`.
Frozen ELF/EBOOT/VPK/source242files/manifest/SHA256/START HERE in r199.
Canonical `_AI_OUTPUTS/LATEST_SHARED/vpk/mcsm_latest.vpk` matches.
Cloud replaced same ID1-zD9LRvcqbGrTwMKtsYTpAfQs9AlqwJG in specified tester
folder1WiQxnH503ILD9Ln6Gwa_a-Jc1-Y_Dhs1. Cloud listing exactlyoneVPK plus START,
mountedVPKhash andSTARTbyteparity verified. No userdata/cache/settings touched.

Changes: source/patch.c, voice_clock.c, init/perf/version/README/changes only.
- VoiceBinding corrected_epoch distinguishes consecutive corrected frames from
  gaps that took native Advance. Old mismatch check could permanently mark
  expected fallback advancement as authored seek. Compare only consecutive
  correction epochs; reset epoch history on wrap. Remember nonlooped length
  clamp as last_bits. Initial start request must NOT latch authored; only an
  active previously corrected binding relinquishes on explicit +8c seek.
  Seek detection before freshness gates and in still_owns_time. Existing native
  patch function/code caves byte-identical; no new hook/FM0Dquery/seek. Limit:
  unobserved script seeks entirely during fallback cannot be distinguished.
- CPU staging no thread owner/64-call transfer. atomic_flag metadata guard,
  pinned locked lease reserved before allocation outsideguard. Live matching
  key returnsNULL/private; locked entries never evicted. Unlock clearsborrowed
  objectpointer then releaseslease; privatefree outsideguard. Hotreuse hasno
  GetThreadId; metadata-only guard, noGL/allocatorwhileheld.
- CPUretained8MiB, perentry256KiB; full-sizeprivatefallback abovebudget/size.
  g_vb_cpu_bytes includes reservedgrowth; growfail returnscredits+lease;
  shrinkcommit returnsdifference. Boundsretainedonly, notalllive/peakmemory.
- GPUsize/sparemetadata recursiveatomicowner/depthguard coverswholeupload and
  deleteforget. Recursion needed glDeleteBuffers(spare)->forget. NoCPUguard
  acrossGL. Existing GPUrotation4MiB/fourframeexpiry/fences/bytecompares unchanged.
  DoesnotmakeallvitaGLgloballythreadsafe. QueuedGPUstorageABI unchanged.
- Timer/lifecycle/FM0Doutput/physicalcache/shadercache/uniform/texture/source
  byte-retained. Noresolution/animationdetail/audioratechanges.

Evidence `_AI_OUTPUTS/Codex/logs/r199-animation-review`:
118nativesymbolentries decompiled (duplicatesincludeC++ctors); native-index.json,
native-address.asm. history.json anddiffs24frozenreleases174-198excluding181.
r169-173 havebinariesbutnotreleaseZIPsnapshots. NativeLipSync2SetTimeParent
call8a8640, updatefades8a2460, SetTimeclampcec780; dialoguesample93ca60 search
markedFMODsound thengetPositionMS*0.001; skeletonupdatealreadyframecaches+484
withforceoverride. DoSoftwareSkinningalreadycomplexlayoutdispatch; don'tblindly
NEONsubstitute. No separatefacialtimerneeded. Noolderreleaseprovedcrashfree.
r192catchupregressionretiredpreviously; r193/194/195timelinehistoryindocs.
OnlinefoundFdFixprimaryactualsuspendFDrepair (notwithrePatch), TelltaleModding
Groupauthoringtools, unrelateddesktopaspectpatch; no compatible drop-in timing/
crowdfixfound. Publicmcsm-vitaisownorigin, notindependent evidence.

Productionbuildzero warnings;42targetedsource/compiledchecks, nativeclockcaves,
94eligiblecontinuationABIs,35rendererchecks,pinned29archiveobjects. No execution.
Compiler nowinlines upload_cpu_buffer_measured_body into upload_cpu_buffer;
audit_binary.py adjusted real symbol, not removed checks. Nativeclockaudit and
sourcecomparison unchanged. Packageallnon-EBOOT/SFOidenticalr198, SFO01.50.
One-timeprepare/edit/package/finalize scripts mustnotbe blindlyrerun.

Outstanding fullgoal: originalr193GPUheapwriter unknown; nativeFMODstuckteardown
stillpotentialUAF/lockinversion; r195fullactivesteps may skip shortscheduler
intervals; 30FPScrowdtargetunproven. Avoidanotherguessytimerclamp/catchup.
Latestmountedlogsunchangedr193: loader1220B,perf1408607B,Sep9timesbelow.
No r199 device run. Cachefix is sourceconcurrencyrepair, not claimed crashcause.
Detailedreport MCSM_VITA_RELEASE/CHANGES_2026-09-10_r199.md.

Historical r198 handoff follows.


## Current r198 handoff (2026-09-09, supersedes r197)

User asked to continue making the port as solid as possible. This ordinary turn
implemented r198 upload/cache improvements, built and delivered them. No new
goal created/completed. Old goal remains blocked historically; do not stop
investigating useful new user repros merely because matching logs are absent.

Current candidate **r198 / MCSM1.49 UPLOAD**. Active repo MCSM_VITA_RELEASE;
preserve inherited dirty/untracked files. No AGENTS.md, no subagents. Prior
no-tests preference honored: compilation and static inspection only, no native
execution/test suites/Vita connection/installation. No current device address.

VPK `_AI_OUTPUTS/Codex/vpk/r198/MCSM-1.49-r198-UPLOAD.vpk`
and `_AI_OUTPUTS/LATEST_SHARED/vpk/mcsm_latest.vpk`.
SHA256 `BD9FBAFCFA712133E14C1209575BD3A99586CE4B03CD81BF7A34C188A7B19CD6`, 3,698,454 bytes.
ELF SHA256 `5852C7A8C0DB48ED4210002342F5AB2606F3B40E99423E3591DF01F31CBF4C23`.
Frozen VPK/ELF/EBOOT/source241files/manifest/SHA256/START HERE in r198.
Evidence `_AI_OUTPUTS/Codex/logs/r198-texture`; changes
`MCSM_VITA_RELEASE/CHANGES_2026-09-09_r198.md`.

r198 changes glutil.c/h, program_cache.c/h, perf/init, version/docs only:
- Eligible initial BGRA uploads selected by EXISTING configured downsample_min
  combine byte order conversion with same four-texel integer average. Eliminates
  a4MiB temporary for1024x1024 /16MiB for2048x2048. Frequency/FPS gains unmeasured.
  Pressure-only candidates keep previous conversion/query path; no thresholds,
  resolution/filter/audio cap changes. Constant BGRA helper retains NEON.
- dsamp mark/unmark commits after successful glTexImage2D only. No stale mapping
  changes on failed redefinition. BGRA allocation failure reports OOM and returns
  instead of submitting swapped colors. Overflow check before multiplication.
- 2D subimage guard uses CURRENT native texture slot through vglGetGxmTexture;
  validate slot range, status2, data, mipcount, true mip dimensions and bounds.
  Pinned archive slot16384*56bytes, GXM+12, status+4,mipcount+5,data+28 proved by
  final getter, Gen/Delete, glGenerateMipmap/upload asm. Newer SDK source layout
  differs; do not replace from it. No allocation/wait in guard. Native upload/
  retirement unchanged. Unaligned/tiny/unsupported updates to reduced storage
  rejected; no impossible reconstruction from unavailable original texels.
- Writable shader cache recovers once from0x80010009/13/05 after init. Reopen
  checks header,size,committed last footer; payload reads still check checksum.
  Append retries same range before metadata commit, no recovery truncate/create/
  rename. GL owner descriptor replacement and reporter flush share nonblocking
  fd_gate, so close cannot race SyncByFd. RAM hits and format/budgets retained.
  Busy/unavailable/invalid recovery still returns real error/legacy fallback.
- TEXTURE_UPLOAD_SESSION/CACHE_REOPEN_SESSION; packet8KiB on existing64KiB stack.

r197 main/patch/clock/voice/audio/sys/physical asset recovery/cache-read source
byte-retained; no further native animation changes this turn. Understood limits:
native FMOD stuck-teardown, full active r195 deltas skipping short authored
intervals, original r193 heap writer unknown, arbitrary invalid pixel pointers,
other internal driver allocation failures. No all-crashes/perfect/FPS claim.

Build zero warnings.73new source/native/ELF checks,59retained r197 checks,
55r194native checks, renderer/continuation/ABI and pinned archive audits pass.
Final ELF optimization duplicates glTexImage2D call in disjoint reduced/full
branches; one call in source, each path joins after its call. Do not assert only
one static BL exists. glTexImage2D_soloader now has outlined .part.0 body.
Package CRC/SFO01.49/MCSM00001 verified. Only EBOOT/SFO differ from r197 VPK.
All241 frozen source files match current; source delta10files, preserved dirty
work. Package scripts are one-time helpers; do not rerun prepare blindly.

Drive delivery verified cloud+mounted hash and exactlyone VPK in specified
`D:/Мой диск/MCSM VITA/MCSM 1.24 r173 - PERFORMANCE TESTER KIT`.
Same VPK ID1-zD9LRvcqbGrTwMKtsYTpAfQs9AlqwJG replacedr197 in place; START HERE
ID1GLRg0vmh0a_CJXZF-aJoLs0hj010mPbA namesr198 and expectedbootstamp.
Other files unchanged. No measured FPS gain/current device run. Supplied logs
remain oldr193 files/same lengths/timestamps/dump noted below; this turn worked
on concrete source flaws without requiring another log upload first.
Next device: BUILD=2026-09-09-r198-UPLOAD; diorama/gameplay loading, dialogue,
sleep/wake transitions. Check texture rejection/fused counters, cache reopens,
timer holds, audio errors and current dump. No more identical no-evidence stops
when new actionable source/repro work exists. Native RXoffset=VA,RWoffset=VA-0x1000.

Historical r197 handoff follows.


## Current r197 handoff (2026-09-09, supersedes r196)

User reported a concrete hard crash when sleeping the Vita during play and
explicitly rejected another stop at old log evidence. This ordinary turn made
new code fixes and delivered r197; do not require matching logs merely to begin
investigating a new reproducible symptom. Old goal status was blocked; it was
not marked complete or replaced. Hardware validation remains pending.

Current candidate: **r197 / MCSM 1.48 RESUME**.
Active repository `MCSM_VITA_RELEASE`; preserve all inherited dirty/untracked
changes. No AGENTS.md, no subagents. User's prior no-tests preference retained:
compiled and statically inspected only, no test suites/native/device execution.
No Vita address/connection or install performed. Resolution/settings unchanged.

VPK `_AI_OUTPUTS/Codex/vpk/r197/MCSM-1.48-r197-RESUME.vpk`
and `_AI_OUTPUTS/LATEST_SHARED/vpk/mcsm_latest.vpk`.
SHA256 `69450EDFFFA65D0D19CE32BDC503A8F324D8CD404927C7B3A09722C36E62FAA2`; 3,696,084 bytes.
ELF SHA256 `F17DFBECF27F80D348EC2500835E7D374594723644962C7019624443C573D1E3`.
Frozen VPK/ELF/EBOOT/source (240 files)/manifest/SHA256/START HERE in r197.
Evidence `_AI_OUTPUTS/Codex/logs/r197-suspend`; changes
`MCSM_VITA_RELEASE/CHANGES_2026-09-09_r197.md`.

Implemented:
- Power callback is sole foreground writer; both RESUMING and RESUME_LIVEAREA
  handled. Atomics only; reset requests precede foreground publication. Input
  timeout removed; delayed OR-ed worker bits are diagnostic only. Worker idle
  callback-aware wake reduced from50ms to1s, callback dispatch still immediate.
- Simulation waits before native loop; present owner waits at entry/afterpace;
  audio gates before mix/output and preserves teardown cancellation; physical
  asset reads and reporter wait for foreground. No SDL pause/resume teardown.
- FMOD retains already mixed pending PCM on rejected output and retries at
  original grain duration. No mixer/gain/rotation in retry path. Cursor only
  advances on success. Fixes previous 2ms error loop discarding unheard audio.
- Animation clock reset is shared generation, not main-consumed boolean.
  Audio owner rebases pause ledger on generation change; main excludes stale
  generations. Both mFrameTime and direct-consumer mActualFrameTime reset at
  platform resume. Actual symbol pinned/guarded native0x109b898. Native cave
  instructions/ABI unchanged; ordinary r195 full active hitch timing retained.
- Mounted physical read recovery: EBADF/ENODEV/EIO one retry, reader count plus
  exclusive reopen bit; no close while old readers active. Validate type/size/
  originalmtime; release gate even failure. Only physical misses pay reader
  atomics. All cache hit payloads/sizes/read-ahead retained. Bounded waits100ms
  can return true error if IO remains busy/unavailable. No synthetic EOF.
- LIFECYCLE_SESSION / PACK_RECOVERY_SESSION production counters.

Build zero warnings. Final-ELF native/cave ABI, continuation bindings, renderer,
voice/buffer retention, pinned archive identity, 60 new source/ELF checks and
29 retained texture checks passed. VPK CRC/SFO01.48/MCSM00001/payload parity,
all240 current/frozen source files and delivered cloud+mounted hashes verified.
Only EBOOT/SFO differ in VPK from r196; source diff has14 intentional files.

Delivery complete in exact user tester folder
`D:/Мой диск/MCSM VITA/MCSM 1.24 r173 - PERFORMANCE TESTER KIT`.
Existing VPK ID1-zD9LRvcqbGrTwMKtsYTpAfQs9AlqwJG updated in place;
exactly oneVPK. START HERE ID1GLRg0vmh0a_CJXZF-aJoLs0hj010mPbA updated to r197.
No other Drive files changed. Delivery manifest records final metadata/hash.

Limits: no hardware sleep/wake result or measured FPS gain; original r193 GPU
heap overwrite writer still unknown; tiny/odd reduced texture updates, native
FMOD teardown while mixer stuck, shader-cache/loose-file handle recovery, and
large active deltas skipping short authored scheduler intervals remain open.
Do not call all crashes fixed or the port solid/perfect. Do not discard useful
new user repros because matching logs are absent. Existing input files still
r193 with same hashes/sizes/dump as historical note, last checked this turn.
Next hardware evidence is r197 sleep/wake during dialogue/loading and repeated
short suspend; check resume/background0, timer late_pause_holds, audio outfail,
PACK_RECOVERY results, and a matching new dump if crash persists.

Native ELF RX offsets==VA; RW offsets==VA-0x1000. Use actual LOAD headers.
Local scripts under r197 are one-time build/freeze helpers, not blindly rerun
preparation/finalization scripts. Original r196 handoff is preserved below.


This workspace is for AI-assisted development of the Minecraft Story Mode Android PowerVR to PS Vita loader port. Read this file first before scanning folders.

## Current release source (updated 2026-09-09)

Follow-up audit: first automatic goal continuation revalidated unchanged r193
log hashes, 238 current/frozen r196 source files and the delivered VPK hash.
Ten native instruction sequences additionally confirm resource-controller vs
interval-parent ownership and native audio cached-time routing. No runtime or
source change was made. Evidence: `r196-followup/review.json` plus focused asm.
Native ELF mapping reminder: RX file offset equals VA; RW offset equals
VA-0x1000. Always resolve LOAD headers rather than applying one offset globally.
The second automatic continuation again found identical r193 log hashes and no
new dump. The same blocker has now appeared in three consecutive goal turns.
Goal status is BLOCKED (tool-confirmed), not complete. Evidence:
`r196-followup/blocked-audit.json`. No current device handle or matching r196
logs; pending install answer absent. Resume with current-build runtime evidence
or installed-binary/log-origin evidence; a resumed goal starts a fresh audit.

Current candidate: **r196 / MCSM 1.47 TEXTURESAFE**.
Active source: `MCSM_VITA_RELEASE`; preserve inherited dirty/untracked changes.
VPK `_AI_OUTPUTS/LATEST_SHARED/vpk/mcsm_latest.vpk`.
SHA256 `14E6F1FDE5C433F1DE64BF6CEE34F8108B75DB7F58C09B8F51CD6EE74896D036`; 3,694,480 bytes.
ELF SHA256 `CF87A9D856EF289C0BDFFE203A16D56A99793E914C069759008850BDBA720574`.
Frozen VPK/EBOOT/ELF/source/manifest: `_AI_OUTPUTS/Codex/vpk/r196`.
Changes: `MCSM_VITA_RELEASE/CHANGES_2026-09-09_r196.md`.
Evidence, new log snapshots, analysis, static audits and source diff:
`_AI_OUTPUTS/Codex/logs/r196-investigation`.

BLOCKED USER GOAL: latest logs/performance unchanged; work until animation,
lip sync, clock, crash and performance problems are definitively fixed with
no remaining performance headroom. Goal is NOT complete. No token budget.
No measured performance improvement or hardware stability claim is justified.
New log/installed-build mismatch is the current device-verification blocker.
This goal turn made useful progress (analysis, texture fixes, built/uploaded
r196), so do not count it as three consecutive fully blocked goal turns.

NEW INPUT: mounted loader.log and performance.log were copied at approximately
01:32/01:33 local on September9. Frozen hashes are in summary.json. The loader
identifies r193. Performance has r192,r193,r193 headers; the last session is
75 windows/375.888s. No r194/r195 counters. The latest crash dump is unchanged
from the prior r193 diagnosis. The r195 cloud/mounted package was independently
correct by hash/SFO/EBOOT, so an installation/log-origin mismatch remains.
An async question asking whether r195 was installed was sent; no answer yet.
Do not treat this input as a failed r195/r196 hardware run.

Last r193 session: submit mean35.645ms; render mean25.716ms/max2274.558ms;
many windows30FPS, heavy stretch21-23FPS. GPU queue mean0.038ms; GC0.021ms;
asset reads49.691seconds, scriptGC0.007ms, objectmemory0.486ms. Scopes overlap.
Uniform metadata evictions243870, voicepublished10004/locked0, shadercache58
RAMrestores/0miss/compile. Retained r194 fixes address the first two defects.

r196 changes glutil.c/.h, perf telemetry, version and docs only:
- Already-reduced texture subimage conversion failure formerly passed the
  original dimensions to NO_DEBUG driver storage. Now leave storage intact,
  return GL_OUT_OF_MEMORY on vitaGL, and count/log the failure.
- Existing BGRA conversion+downsample now selects channels while averaging,
  avoiding one full-size RGBA temporary/pass. Same integer sums/rounding/alpha.
  Constant channel specializations retain NEON. This uses the EXISTING texture
  policy and sizes; it is not a new downsampling/resolution reduction.
- Successful compressed redefinition clears an obsolete uncompressed size mark.
- TEXTURE_CONVERT_SESSION counts actual combined updates/avoided bytes/failures.
  Usage and FPS benefit are unmeasured. No claim this caused the old crash.

Original graphics-heap writer remains unknown. Tiny/odd partial updates and
general driver bounds are outside this specific failure fix. The supplied dump
is sparse and omits the needed earlier writer/child heap page. r195 timer,
r194 voice/uniform/buffer/cache, patches, audio, cap and visual configuration
are byte-retained. r195 long-hitch scheduler/QTE/transition limits still apply.

Zero-warning build. 33 new texture/preservation checks,37 timer checks,56 r194
checks,35 renderer checks,94 eligible continuation bindings,29 driver objects
and package/source parity passed. All final-ELF audits bind to the above SHA.
No tests/native/game execution or Vita contact/installation. User's prior
no-tests preference persists; no current device IP/FTP target. No subagents.

Drive delivery COMPLETE: folder1WiQxnH503ILD9Ln6Gwa_a-Jc1-Y_Dhs1 (exact user
folder `D:/Мой диск/MCSM VITA/MCSM 1.24 r173 - PERFORMANCE TESTER KIT`).
VPK ID1-zD9LRvcqbGrTwMKtsYTpAfQs9AlqwJG replaced r195 with r196 in place.
Exactly one VPK; cloud name/size/parent and mounted SHA verified. START HERE.txt
ID1GLRg0vmh0a_CJXZF-aJoLs0hj010mPbA was updated this turn because it still named
r173 as the install target. Original archived as START HERE-before.txt. It now
names r196 and the expected boot stamp. No other Drive files changed.

Next device evidence: run current r196, loader stamp
`BUILD=2026-09-09-r196-TEXTURESAFE`, matching debug/performance.log and new
dump if any. If latest logs still r193, resolve installation/log origin before
claiming the current code failed. Await pending install answer. Review newest
headers/hashes first. Goal was marked blocked after the third revalidation of
missing device evidence.

## Historical r195 handoff (superseded by r196 above)

Current candidate: **r195 / MCSM 1.46 TIMER**.
Active source: `MCSM_VITA_RELEASE`; preserve inherited dirty/untracked work.
Latest VPK: `_AI_OUTPUTS/LATEST_SHARED/vpk/mcsm_latest.vpk`.
SHA256: `5C07AA56967ECF8CABD77276D8C38F8139C9DFB9ED9DAB1F5F67C3312D122CBE`. Size: 3,694,035 bytes.
ELF SHA256: `D6F620D489259BC5C132D0B6249A519EAF76C156F9ADF810BF87B4F014D5E3A1`.
Frozen VPK/ELF/EBOOT/source/manifest: `_AI_OUTPUTS/Codex/vpk/r195`.
Changes: `MCSM_VITA_RELEASE/CHANGES_2026-09-09_r195.md`.
Evidence/native decompilation/static audits/source diff: `_AI_OUTPUTS/Codex/logs/r195-timer`.

User explicitly asked to fix the in-game timer and asked whether FPS variation/
stutters cause slowdowns. Same r193 input as the preceding pass; no new r194
or r195 hardware run. 55 frames hit the old100ms ceiling. An unpaused window
at1263.264s has5.021s actual vs4.129s game time, with975.959ms render maximum.
Other unpaused windows lose655/504/405/250ms. Full actual-minus-game difference
54.431s includes25.813s audio pauses, startup/loading/controls; do not label
the entire difference recoverable drift or measured performance improvement.

r195 changes only animation_clock.c/.h, timer telemetry, build version and docs:
- NewFrame still owns the timer. The helper reuses the monotonic microsecond
  mFrameStamp sampled at native0xc71e0c/stored0xc71e28. Actual GOT targets and
  SDL counter/frequency engine imports verified. No new clock query.
- Subtract actual audio-pause intervals from successive frame stamps using
  integer microseconds. Convert the validated active interval once with VFP.
  No per-frame100ms truncation on ordinary normal-scale frames, no positive
  debt, no repeated input/script/audio/render passes. Original downstream
  pause/scale/frame/average/total-time/controller logic remains native.
- Negative late-pause overcount can carry forward; it never rewinds time.
- First/reset/fixed/explicit/delayed/scaled paths retain native timing and
  update their baseline. OS suspend/reversed clock consumes zero on rebase.
- Native5s discontinuity threshold now applies AFTER audio-pause subtraction.
  An unexplained active gap>5s rebases immediately, with no later catch-up.
- TIMER_WINDOW reports ordinary frames/wall_us/advanced_us/paused_us/
  pause_returned_us as unsigned window deltas. TIMER_SESSION reports hitches,
  rebases/discontinuities/late_pause_holds/max_step_us. Legacy bounded now
  counts >5s active discontinuities, pending_ms=0. TIMING remains native
  final frame/actual time, after scale/pause.

Clock correctness does not remove rendering/streaming stalls. The next pose,
fade, movement or timed-input step can jump farther after a hitch. Native
PlaybackScheduler samples the CURRENT active interval, so a sufficiently long
jump can cross short future cues. Retained r194 audio binding covers eligible
playing dialogue, not guaranteed future cues. No scheduler replay/rewrite.
Long-hitch event/QTE/transition/audio behavior needs hardware verification.
Do not claim perfect clock behavior, zero regressions or an FPS improvement.

All37 new timer static checks plus56 retained r194 checks,35 renderer checks,
94 eligible continuation bindings and29-object pinned driver identity pass.
Build has zero warnings. VPKCRC/SFO01.46/titleMCSM00001/payload parity pass.
Resolution, shaders/assets, visuals, frame cap, audio rate and cache unchanged.
No test suite, game/timer/native execution, Vita contact or installation.
The previous no-tests preference remains; no current FTP target. Original
r193 heap overwrite remains unidentified; r194 bounds guards are retained.

Authorized Drive tester folder:
`D:/Мой диск/MCSM VITA/MCSM 1.24 r173 - PERFORMANCE TESTER KIT`.
Folder ID1WiQxnH503ILD9Ln6Gwa_a-Jc1-Y_Dhs1.
VPK ID1-zD9LRvcqbGrTwMKtsYTpAfQs9AlqwJG now holds r195; replaced r194 in place.
Delivery completed; same VPK file ID, exact authorized folder.
Connector folder/name/parent/size and mounted SHA256 verified. Exactly one
r195 VPK remains, and START HERE.txt is byte-identical. Manifest cloud_uploaded=true.
Evidence: r195-timer/drive-upload.json. Latest user asks to make the build solid;
hardware verification and original heap-corruption diagnosis remain outstanding.

## Historical r194 handoff (superseded by r195 above)

Current candidate: **r194 / MCSM 1.45 CHANNELCLOCK**.
Active source: `MCSM_VITA_RELEASE`. Preserve inherited dirty/untracked work.
Latest VPK: `_AI_OUTPUTS/LATEST_SHARED/vpk/mcsm_latest.vpk`.
SHA256: `ABA602391CB90CD84F8204D3E1BBA129EA9B4467E43AB6477EB7BF23DBA74F0A`. Size: 3,693,045 bytes.
ELF SHA256: `A350046001E0E60E83387D43DE150D480FF4E2D0C3F4DC276D86510873BBF44D`.
Frozen VPK/ELF/EBOOT/source/manifest: `_AI_OUTPUTS/Codex/vpk/r194`.
Changes: `MCSM_VITA_RELEASE/CHANGES_2026-09-09_r194.md`.
Evidence, native decompilation, source diff, audits, logs and crash dump:
`_AI_OUTPUTS/Codex/logs/r194-crash-timing`.

The new input is r193, 284 windows / 1423.675 seconds. Runtime build stamp
and crash stack match r193; a complete installed EBOOT hash is unavailable.
The user says lip-sync starts synced and drifts later, and menu-diorama FPS
improves after remaining in place. Logs do not label scene identity.

Confirmed defects: VOICE_CLOCK_SESSION published=18196 but locked=0; native
scheduled dialogue never registers ChannelHolder metadata. r193's binding
was inert. Shader uniform metadata evictions=982288, payload evictions=0;
pinned glCreateProgram IDs are integers 1..1024, not aligned pointers.
The old right-shift put 16 adjacent IDs into each four-way set.
Render mean26.422ms, asset total107.048s, scriptGC mean0.009ms/max0.837ms.
Shader cache77RAMrestores with zero misses/compile/append/flush. Do not
blame shader compilation/flushes for this run or claim new appends proved.
Audio24000Hz/grain1024, zero recorded mix/output/late errors. No rate change.

r194 implementation:
- Rebuild a bounded registry before native UpdatePlaybackControllers from
  SoundSystem's LIVE main-thread channel RB tree. Node+24=channel;
  channel+A0=contents; contents+38=controller. Scalar dialog samples remain
  on the lock-free publication path. No extra audio query, seek or restart.
- Follow only TimeParent flag0x80 to the owner; native _SetCachedTime
  propagates exact time to children. Apply before Advance's fades/end/SetTime.
  Resolve live ownership again before correction to handle same-frame reuse.
  Fresh unambiguous normal-rate voices qualify. No rewind/extrapolation;
  stale, explicit seek, scaled/looping/authored paths retain native control.
  Fast-path when no targets avoids entering the C helper. Runtime coverage
  and physical lip-sync remain unknown. The original global clock already
  exists; r193 no-positive-debt behavior/native100ms ceiling remain unchanged.
- Every valid program/stage gets direct metadata; no hash probing/metadata
  evictions. +66KiB metadata, same256KiB payload. All native reservations,
  setter order, invalidation and prefix comparisons preserved.
- New buffer_guard.c validates current VBO storage/ranges before sub-data
  copies/maps. Actual engine imports and named animated uploads are wrapped.
  No normal-path allocations, heap scans or GPU waits. Logs first8 rejections
  per operation class, publishes BUFFER_GUARD_SESSION. Named-map wrapper is
  unused/dead stripped. Exact pinned buffer ABI statically verified.
- VOICE_BIND_SESSION reports channels/matched/parented/capacity_failed/gated/
  no_sample. Require actual VOICE_CLOCK_SESSION locked increments in next
  dialogue run; installed=1 alone is insufficient.
- Cache persistence code is byte-identical to r193. Appends dirty an epoch;
  reporter-only flush, format/checksums/torn-tail recovery unchanged.

Crash: stopped pthread0x40010469, PC0xe0011564 in SceLibKernel, while allocating
184128B static VBO via glBufferData. Runtime loaderRX0x81077000/RW0x81200000;
native engine0x9c000000. GPU heap0x62400000,92MiB. Free-tree node0x6604d4c8
references0x64c08548; float-like corrupted traversal pointers are in registers.
Sparse core omits the child page and full heap. Earlier overwrite is supported;
original writer UNKNOWN. Bounds guards are hardening, not proof of crash fix.
Do not claim every crash, cutoff/restart or animation issue resolved.

Zero-warning production build;56 new native/ELF checks;35 renderer checks;
94 eligible continuation bindings;29-object pinned driver identity;
VPKCRC/SFO01.45/titleMCSM00001/unchangednon-EBOOT-SFO payload checks pass.
No resolution, shader/asset, frame-cap, audio-rate or cache-format changes.
No test suite, native/game execution, Vita contact or installation. User's
previous no-tests preference remains. No current device FTP target.
Next evidence: comparable menu diorama, dialogue after loading, new logs/core.

Authorized Drive target:
`D:/Мой диск/MCSM VITA/MCSM 1.24 r173 - PERFORMANCE TESTER KIT`.
Folder ID1WiQxnH503ILD9Ln6Gwa_a-Jc1-Y_Dhs1.
Current VPK ID1-zD9LRvcqbGrTwMKtsYTpAfQs9AlqwJG was grounded present as r193.
Replace its bytes/name in place; retain unrelated START HERE.txt/sharing.
Delivery completed: replaced r193 bytes/name using the same VPK file ID.
Connector folder/name/parent/size readback and mounted SHA256 verified.
Exactly one r194 VPK remains; unrelated START HERE.txt SHA256 unchanged.
Evidence: r194-crash-timing/drive-upload.json. Manifest cloud_uploaded=true.

## Historical r193 handoff (superseded by r194 above)

Current candidate: **r193 / MCSM 1.44 VOICECLOCK**.
Active source: `MCSM_VITA_RELEASE`. Preserve the inherited dirty/untracked work.
Latest VPK: `_AI_OUTPUTS/LATEST_SHARED/vpk/mcsm_latest.vpk`.
SHA256: `CAB8C5E48157090D99FAA50F9A75427F1B72EE73DC2F5FCF6F1DDFC74815C543`. Size: 3,691,211 bytes.
ELF SHA256: `34F1D4D343772F540902308F9E6BF1F6E6DB49EAA89CA48BC6BF1AD772D7C83C`.
Frozen VPK/ELF/EBOOT/source/manifest: `_AI_OUTPUTS/Codex/vpk/r193`.
Changes: `MCSM_VITA_RELEASE/CHANGES_2026-09-08_r193.md`.
Evidence, source diff, read-only audits and log copies: `_AI_OUTPUTS/Codex/logs/r193-timing-perf`.

The latest input logs are r192 (93 windows, 466.117 seconds). User says FPS
improves while staying in the menu diorama; scene names are absent from logs.
Confirmed r192 regression: 6.254 simulation seconds per 5.005 actual seconds
for several consecutive windows, caused by 8.334 ms/frame debt recovery.
The busy tail submits around 23.5-24 FPS, about 900 draws per submission,
with 30-31 ms CPU render time and little pacing wait. Shader cache restores
59 programs from RAM with zero misses/compiles/append attempts. Script GC
is tiny (maximum 0.127 ms). Do not present average scoped time as hardware
scanout, or all warm-up as shader compilation. Input hashes are in summary.json.

r193 changes:
- Positive loading debt is discarded: no prolonged world acceleration.
  Negative late-pause corrections remain; native 100 ms ceiling and controls remain.
- New voice_clock.c observes the existing EventDialogChannel query, publishes
  atomic scalar positions by native channel ID, and finds the matching LIVE
  controller through native ChannelHolder metadata. Getter/state/Advance hooks
  are permanent, preflighted, and preserve ARM/softfp/VFP state. Audio objects
  never cross threads. No new FMOD query, seek, rate change or forced restart.
- Advance+0xc0 uses fresh dialog position before native fades/end/SetTime;
  inherited phonemes follow native propagation. No rewind; ahead time holds.
  Missing/stale/conflicted/ambiguous, loop/inherited/explicit/scaled/script-seek
  paths retain native control. Controllers without metadata bypass C entirely.
  Runtime ownership coverage and physical output latency are NOT proven.
- Uniform history grows 64->512 slots at four-way lookup, with the SAME 256 KiB
  payload budget. Payload eviction preserves cooldown. An identical-layout
  unchanged prefix >=4 setters is reused; every setter from first change onward
  replays natively in order, including possible overlap. No old GPU reservation.
- programs.bin format/keys remain unchanged. Identical resident records deduplicate.
  Successful appends mark an atomic dirty epoch. The existing reporter alone
  calls sceIoSyncByFd every five seconds when dirty; failed/racing writes remain
  pending. Open fd is permanent after publication. Torn-tail/loose fallback remains.
  Supplied cache was read-only validated: 383 records, 726,616 bytes, SHA256
  180A56C8CE5107C0AE7CF600785C2901FB52E56D33D2BE673D0602CD2EBC8EA4.

New records: VOICE_CLOCK_SESSION, UNIFORM_DETAIL_SESSION, CACHE_WRITE_SESSION.
Inspect these on the next run; do not infer successful clock binding/appending
only from installed=1/writable=1. Prior r192 read-ahead, GC and continuation
changes are preserved. No resolution, shader content, assets, settings, saves,
frame-cap or audio-rate changes.

Zero-warning production build; native/ELF audits, 35 renderer checks, 94 eligible
continuation bindings, 29-object driver identity and VPK/SFO/CRC/payload parity pass.
No tests, game/native execution or Vita contact/install. No measured r193 FPS gain,
perfect lip-sync guarantee or on-device append demonstration. User previously
requested no tests and provided no current FTP address.

User's authorized Drive target:
`D:/Мой диск/MCSM VITA/MCSM 1.24 r173 - PERFORMANCE TESTER KIT`.
Folder ID: 1WiQxnH503ILD9Ln6Gwa_a-Jc1-Y_Dhs1.
Current VPK file ID: 1-zD9LRvcqbGrTwMKtsYTpAfQs9AlqwJG.
Upload completed and verified by connector name/parent/size and mounted SHA256.
The folder now contains one r193 VPK plus the unchanged START HERE.txt.
The previous r192 VPK was already absent from the live/mounted folder; its old
ID still returned metadata. A new file was uploaded into the exact authorized
folder. Do not reuse the old ID as the current tester artifact.
Evidence: r193-timing-perf/drive-upload.json. Manifest cloud_uploaded=true.

## Historical r192 handoff (superseded by r193 above)

Current candidate: **r192 / MCSM 1.43 FRAMEWORK**.
Active source `MCSM_VITA_RELEASE`; inherited dirty work, never reset.
Newest VPK `_AI_OUTPUTS/LATEST_SHARED/vpk/mcsm_latest.vpk`.
SHA256 `CD7DFBBC9AB7E445D67F799FBE3C75A19EBEB1E858590F269E744869067571F1`; 3,688,100 bytes.
Frozen VPK/EBOOT/ELF/source/manifest `_AI_OUTPUTS/Codex/vpk/r192`.
Changes `MCSM_VITA_RELEASE/CHANGES_2026-09-08_r192.md`.
Evidence/source diff/audits/log copies `_AI_OUTPUTS/Codex/logs/r192-stutter`.

User reports r191 did not satisfactorily improve performance and introduced stutters.
Fresh loader is r191; performance.log contains short old r187 prefix then r191.
Analyze the LAST session only:71 windows/355.778s,720x408,cap30,clocks444/222/222/166.
Graphics GC is0.022ms/call; recovery_sleeps_avoided0. Cache61 restores/no misses.
Most steady windows approach30 submissions/s but there are recurring188-328ms
simulation stalls and10.793s loading stalls. Submissions include loading presenter.
Render scope INCLUDES pacing; neither that mean nor cap-reaching proves smoothness.
Asset reads65107/56.881s across threads; typical gameplay demands6-16KiB.
Audio short772/recovered_full0/EOF772/noerrors; output haszero late/errorgrains.
Clock repaired44, restored21.507s, excludedaudio23.364s; NOT measuredmouthoffsets.
Log hashes in summary.json/manifest. No installed EBOOT hash/devicecontact.

r192 modifies only17source/docs/buildfiles vs frozenr191 (source-r192.diff):
- Native ScriptManager::GarbageCollect(int) pressure-gated incremental literals:
  cadence333.333->20ms, work33.333->3.334ms (one slice/frame atrecorded30FPS).
  Forcedfull/stop/restart/Luasteps/pressurethresholds/native timestamps untouched.
  SingleLuaatomic/finalizers canexceedbudget. No all-stutters-fixed claim.
- Exact permanent BL-site veneers around incremental GC in ScriptManager::Update,
  two GameEngine::Loop stream-manager calls, object-memory call. No live rewriting.
  New scopes script_gc/stream_update/object_memory/present_pacing in5sreporter.
- pack_read_cache.c:16x64KiB trylocked immutable OBB windows, firstmiss exactdemand,
  read-ahead onlyobservedconsecutive demand, max32KiB demand/max64KiBfill.
  Busy bypass/no waits/allocations/newthreads; shortspecfill nativeexactretry.
  Existing<=1KiBheadercache kept. Extra1,049,088B CPU BSS; STREAM_READ_SESSIONcounts.
- Uniform64entries/256KiB now16setsx4ways; exactvaluechecks/reservations/nativefallback.
- r191 unboundedgamecatchup islimited100ms/unscaledstep, excess retained/repaid
  <=8.334ms per movingframe. Native resets/fixed/explicit rebase. Canlagwhilecatchingup;
  fullpervoicelipsyncnotproven. ExistingnativeFMODposition/pausedanchorfixretained.
  ANIM_RECOVERY_SESSION bounded/pending_ms measuresremainingbacklog.

Final ELF `59E79AC223E9A337359405D6BB1484EE47B006AAD27EA6AF1F395CD102706569`. Zero-warning productionbuild; nativeguards/branchliterals,
35rendererchecks/94eligiblebindings/29objectdriveridentity, VPKCRC/SFO01.43/MCSM00001/
EBOOT/payloadparitypassed. No testsuites, game/nativeexecution, Vita contact/install.
User's exact Drive target: D:/Мой диск/MCSM VITA/MCSM 1.24 r173 - PERFORMANCE TESTER KIT.
Folder1WiQxnH503ILD9Ln6Gwa_a-Jc1-Y_Dhs1; currentVPKfileID142EPV-TIk08q832O3APA2xTRQHHQsFI1.
Drive upload completed: r192 replaced r191 in the tester-kit folder with the same file ID. Connector name/size/parent and mounted SHA256 verified. START HERE.txt and sharing unchanged. Evidence: r192-stutter/drive-upload.json.
Do not change resolution/settings/assets/saves/shadercache. No freshFTP detailsprovided.

## Historical r191 handoff (superseded by r192 above)

Current candidate: **r191 / MCSM 1.42 ANIMCLOCK**.
Active source: `MCSM_VITA_RELEASE` (inherited dirty work; never reset).
Latest VPK: `_AI_OUTPUTS/LATEST_SHARED/vpk/mcsm_latest.vpk`.
SHA256 `B672CA2EEDDAA0308DA60D8873757092A1FD06D5DD020AF7200CFB212D6EAA74`; 3,685,772 bytes.
Frozen VPK/EBOOT/ELF/source/manifest: `_AI_OUTPUTS/Codex/vpk/r191`.
Notes: `MCSM_VITA_RELEASE/CHANGES_2026-09-08_r191.md`.
Evidence/diff/audits: `_AI_OUTPUTS/Codex/logs/r191-animation-clock`.

r191 implements shared game timing recovery BEFORE native explicit step, scale,
application pause, average and total calculations, at Metrics::NewFrame+0xdc.
Unscaled elapsed minus measured audio heartbeat pause duration feeds the ordinary
step used by scripts, chores, body/facial animation and dialogue controllers.
The old post-NewFrame 100–500ms repair is removed. Raw actual time stays native.
Audio checkpoint is Context::Update+0x7c after the native ResetPaused loop.
Atomic payload/sequence ledger; bounded reads; negative debt reconciles a stale
publication without moving time backward. No clock read/alloc/FMOD query on the
frame path. Power suspend/resume callbacks only publish a rebase request.
Startup without ledger, explicit steps/delay and resets retain native handling.

This corrects demonstrated clock loss using observed heartbeat pauses, rather
than blindly feeding the whole wall gap. It is NOT a per-voice sample lock or
proof that all symptoms are fixed. Async start latency, individual channel
pause and all game callback behavior after a >100ms catch-up need device
validation. User asked to fix all animations and inspect/decompile as needed.
Current symptom evidence remains r187: starts synced, drifts later; old fix failed.

Audio Channel::Update+0x314 now retains its ALREADY READ finite positive FMOD
timeline in +0x30, refreshes +0xa8 from existing +0xb0, and skips redundant wall
clock conversions/reads. Zero/nonfinite keeps native handling; patched paused
fallback at +0x31c refreshes the anchor, preventing paused time being added on
resume. No forced seeks/replays, new position query, pitch/rate/loop change.
All four ARM caves (204 bytes total) preflight exact native words and allocate
before any entry writes. C-calling caves preserve r0-r3/ip/lr, d0-d7 AND d16-d31;
callee d8-d15 remain ABI-preserved except intentional Metrics s16 result.

Performance: pinned gpu_alloc_mapped_aligned_unsafe calls DelayThread(1000000)
at +0x64 after GXM finish and synchronous GC. New delay wrapper omits only that
call (native return +0x68); every other sleep passes through. Existing GPU finish,
collector four phases, allocator alternatives and retry limit remain. Counter
GC_SESSION recovery_sleeps_avoided exposes actual reachability. No measured FPS
gain, and r187 has no recovery-attempt count to assign its 12s/7s hitches here.
Steady busy render remains 28–32ms in r187; no resolution/visual changes.

Final production ELF SHA256 `C4B1265848336588F8D0479C1B0D28771E19F2276AED316577B4D57868A84D64`.
Zero-warning build; exact native guards/cave templates/branches/register audit,
35 renderer checks,94 eligible continuation bindings,29-object archive identity,
VPK CRC/SFO/EBOOT and payload parity all passed. No native code executed, no test
suites, no Vita contact/installation. No new GPU wait or runtime code unhooking.
All r188/r189/r190 fixes retained. User's Drive folder is MCSM VITA,
14U3dNFKvA2SkFpEjBprZ7NHs3DpELYZU. Upload completed to that folder. Metadata verified parent/name/size; synced
Drive VPK SHA256 matches the frozen build. No sharing changes.
https://drive.google.com/file/d/1zhWR-bNB2ZFELMdOE-W7j6pVz4E9MJ_L/view?usp=drivesdk
Record: r191-animation-clock/drive-upload.json. Frozen manifest describes
packaging state before this upload.

ANIM_CLOCK_SESSION installed/edges/corrected/restored_ms/audio_paused_ms/
read_conflicts/invalid added to the existing five-second reporter. Edge count
includes initialization; restored/paused are cumulative bookkeeping, not mouth
offsets. TIMING step != actual is expected for heartbeat pause/native controls.
Runtime validation needed: same busy dialogue, long hitch/load, pause/resume,
complete speech, body/facial speed. Fresh FTP IP/port required before hardware.

## Prior r190 handoff and r187 review (historical; r191 changes above supersede timing status)

Previously delivered candidate: **r190 / MCSM 1.41 DIRECTCALL**.
Active source: `MCSM_VITA_RELEASE` (inherited uncommitted work; never reset).
Latest VPK: `_AI_OUTPUTS/LATEST_SHARED/vpk/mcsm_latest.vpk`.
SHA256: `D7633E21B640BE6AD7EF217E5C03CAF72E0626C79E6ACCE370027E5F8B21666F`. Size: 3,683,273 bytes.
Frozen VPK/EBOOT/ELF/source/manifest: `_AI_OUTPUTS/Codex/vpk/r190`.
Notes: `MCSM_VITA_RELEASE/CHANGES_2026-09-08_r190.md`.
Evidence and source delta: `_AI_OUTPUTS/Codex/logs/r190-continuations`.

r190 adds optional permanent original continuations to so_hook. Checked engine
hooks prepare these in the bounded RX arena before Android module initialization.
SO_CONTINUE/VOID call the prepared entry without two kernel code copies and two
cache flushes. Hooks remain installed while the original runs; supported calls
no longer temporarily expose unhooked entry points to other threads.

The builder is a narrow ARM encoding allowlist, not a generic relocator. It
rejects Thumb/unsupported PC use and falls back on unsupported prefixes or OOM.
Literal paths read original literal addresses live. GameEngine_Loop verifies its
exact BL against GetSuspendGameLoop and uses the native LR. BeginFrame verifies
the exact immutable unrelocated GOT displacement and reads the current GOT slot.
No per-call allocation, timing, lock or counter. CONTINUATION logs prepared,
unsupported, allocation_failed and code_bytes at startup, not runtime call counts.

Read-only production binding audit:94 eligible compiled bindings (90 copies,
2 literal loads, loop and BeginFrame), including optional/fallback-only paths
and2 previously direct callers.3 other bindings retain existing behavior;
GameRender::RenderFrame already has a separate direct trampoline. Do not enable
the disabled hot diagnostic hooks. Native code/caves were not executed here.

Canonical production build has zero warnings. Native-prefix/final dispatch audit,
35 renderer checks,29-object driver adapter audit and package CRC/SFO/EBOOT/parity
passed. Every non-EBOOT/SFO VPK payload matches r189.

r189 inline collector remains: same native four-list phase and APIs, request
worker left asleep, one completion credit returned. Preserve frame_purge_clean_idx
(initial1), list bounds/null termination/index rotation. No earlier retirement
or GPU fence removal. gc_queue_wait means inline retirement time; GC_SESSION
counts actual work. Original SDK archive remains pinned at
`EA9110D0941EB961E09DA90F4BE034F0AAFEAAE83D8ACE03B69A889FE0F5C913`.
CMake only globalizes its existing collector index in a build-local archive.
Object code/data/relocations are identical; archive metadata hashes can vary.

All r188 changes remain: exact bounded packed-uniform reuse in CPU storage with
fresh native GPU ring reservations, NEON comparisons/named upload, native FMOD
short-read completion/actual cursor, asset/directory/thread fixes. map_buffers0.
UNIFORM_PACK_SESSION/AUDIO_IO_SESSION retain existing production diagnostics.

Current investigation proved the native N1/N2/N3 skin dispatch tables already
select NEON routines and DoSoftwareSkinning already caches within a frame. The
ordinary pinned swap uses display-queue submission; its sceGxmFinish is the
pending-resize branch, not a universal wait. No caller of display resize found.
Do not claim improvements from enabling existing paths or blindly removing waits.

Resolution, visuals, shaders/cache keys, external cache, cap, animation/audio
timing and GPU fences are unchanged. Wrong animation/lip-sync speed is unresolved;
cutoff/restart correction is unverified. No arbitrary clock/pitch overrides.

r190 FPS/stability/visual parity remain unmeasured. On the user's next request,
r190 was uploaded to the root of their MCSM VITA Google Drive folder (Sept8):
https://drive.google.com/file/d/1Fc-r4hK0mTiHpVHpmOkCPoya4C2SBkCH/view?usp=drivesdk
Folder14U3dNFKvA2SkFpEjBprZ7NHs3DpELYZU. Connector metadata verified parent/name/
size; independently read synced Drive VPK SHA256 matches the frozen artifact.
No sharing changes or Vita contact. Frozen build manifest describes packaging
state before this later upload; upload evidence is in r187-device-review.

Newly supplied OLD r187 run has now been inspected. User says its lip-sync fix
DID NOT HELP and clarified: starts synced, drifts later. Treat symptom repair as
failed in that run. r190 retains the same limited timing repair; do not claim
it fixes this drift. Local inputs and review/parser/CSV/JSON are retained at
_AI_OUTPUTS/Codex/logs/r187-device-review. No runtime source edits this review.

r187 build stamp2026-09-08-r187-UNIFAST;84 windows/420.912s,720x408 cap30.
The short-hitch repair ran22 times, but15 frames still had unequal clocks.
At185.409s last actual2.292s versus ordinary0.100s. Totals419.393s actual versus
376.276s ordinary include loading;43.117s difference is NOT a per-voice lip lag.
Audio9735 grains/1024frames/24000Hz, zero reported mixer/output failures or
>1.5-grain late gaps. Cadence after startup23999.586 sample frames/s. This does
not expose voice stops/seeks/pauses or waveform correctness. Hitches plus user
report make controller clock loss a strong lead, not a complete per-voice trace.

New performance evidence: r187 display queue mean69.5us, collector2584.22us;
GC29.372s of31.969s swap (~91.9%). Steady21–25FPS slowdown has28–32ms render but
0.6–2.2ms swap. Do not carry the older r185 presentation-bottleneck inference
into this run.63 cache restores/1.431ms, zero misses or compiler fallback.
No direct r189/r190 performance comparison or installed EBOOT hash was supplied.

A safe lip repair needs actual voice timeline + owning controller time/state
around the hitch, preferably captured nonblocking on existing native updates.
The native heartbeat can pause audio after1s; blindly applying all lost elapsed
time globally can skip callbacks or run ahead of paused speech. Do not force
rewinds or lower resolution. No test suites/Vita contact/installation occurred.
Fresh FTP IP/port remains required before requested hardware access.

Latest inspected input: the requested r187 run in Drive, not the newest installed
build. loader.log585B (Sept8 17:59:52 local) and performance.log222829B (18:00:11).
SHA256 loader3FC16A884C180F8542A08A0D46E2191DE260C26DDD2BC9990A167A8A34DFB268;
performance0260E7DEE9CF07489EBD5560006071F13A401B0F08B438BD14BBBDB6D7681AA7.
LATEST_SHARED/logs now contains these files; previous contents preserved under
r187-device-review/superseded-shared. Existing Drive dumps predate this r187 run.

The following r185 evidence is historical, retained for comparison only.

Confirmed r185 cache behavior: 383 records / 726616 RAM bytes, 59 actual driver
restorations, 1226 us total, maximum49 us, ZERO misses/rejects/compiler fallback.
The cache works in this run. Keep it external and writable; never put it in VPK.

r185 has long near-29.9 presentations/s stretches, followed by roughly13.6-16.2
in the final busy section. 17350 presentation intervals, 16900 simulation calls.
Simulation stalls max13.13s; asset reads max98.5ms. 148 GPU fences /4158715us;
568592 buffer rotations, 3127 allocations, 444 size denials, no allocation or
budget failures. Heap queries zero. Late swap averages30-48ms versus GC handoff
averages0.1-9ms suggest a remaining GPU/display bottleneck, but scopes overlap
and r185 does not split swap internals. Do not sum scope times as exclusive CPU
cost or report a measured r186 FPS improvement.

r186 repairs confirmed code defects:
- Keyboard input used to reach the game underneath the IME. Controls now release
  and suppress game inputs through dialog/grace, then require held controls to
  be released. Sony dialog lifecycle now belongs to the presenter thread, with
  queued simulation requests and acquire/release result publication. Cancelled
  can safely be polled before Finished; early reset cannot retire an active
  request. JNI copies the result before reset. UTF-8 truncation is codepoint-safe.
- Shader banks containing real arrays/gaps previously discarded the entire
  split plan on any missing register, then uploaded only the first uniform's
  native capacity. New span plans skip gaps and cover later separate uniforms.
  Whole arrays retain bulk copies; >64 scattered banks have a bounded no-allocation
  fallback. Native-prefix checks remain; memo span storage adds64KiB static.
  Shaders, cache keys/GXP/format are unchanged. A real supplied shader demonstrates
  the array/gap layout. This does not prove every visual symptom has that cause.
- Preserve finite native mActualFrameTime after long stalls. The old loader
  replaced it with0/100ms even though FMOD drains independently. Retain the
  100-500ms safe-step repair only at normal scale, now excluding explicit
  next-frame/fixed steps and resets. Native long-stall safe step remains; no
  multi-second simulation catch-up. Dead governor/config removed; anim_rate1.
- Increase retired-buffer eligibility64->128KiB within the same4MiB budget,
  five spare slots and >4-frame age. Checked fallible allocations,30-frame
  backoff, fenced fallback and r185 collector synchronization remain intact.

Production logs now add display-queue and common-dialog scopes; TIMING step/
actual totals, repair counts and raw values; DRAW workload; AUDIO_SESSION late
delivery/failure counts. Draw counters publish once per frame; audio adds one
clock read per grain, no waveform scan. Reporter remains five-second/persistent
with a6144-byte packet on64KiB stack. Concurrent active-scope age underflow fixed.
No new GPU wait in instrumentation. Sparse keyboard/split-plan logs only.

User clarification: lipsync is "always different", not a fixed offset. No answer
yet clarifying whether the post-rename "chests" are texture corruption or actual
game icons. Exact cause of those symptoms, persistent sync, crash-free operation
and a30FPS floor remain unverified. Next device comparison: dialogue through
load/busy scene and repeated rename/confirm/cancel; retain the two logs and any
new dump. Do not label the old r184 dump as a crash from r185/r186.

r185's guard serializes producer/collector queue bookkeeping: wrap gc_mutex[0]
signals, wait for all four completion credits, then return them before producer
resumes. No GPU finish in the guard. The pinned driver has a confirmed race;
the earlier stale free is consistent with it, exact causality not captured.
Installed softfp archive is authoritative, SHA256:
`EA9110D0941EB961E09DA90F4BE034F0AAFEAAE83D8ACE03B69A889FE0F5C913`.
Do not copy layouts from the newer `<home>/Tools/vitaGL-src` tree.
The unpublished r181 display-memory/handoff changes were not imported.

r180 adds Use recommended (30 FPS / 720x408), preserving the selected language,
and marks recommended choices with (REC). New installs default to 720x408 at
30 FPS; saved selections are preserved. The user rejected 640x362 as too low.
This raises pixel count by about 27%; no measured 30 FPS floor is established.

r179 makes resolution selectable only in the boot menu, from 480x272, 640x362,
720x408 and 960x544. A 12-byte CRC-checked assets/runtime/display.bin owns the
selection; graphics.txt only reports it as a comment. Valid older binary and
known r178 text settings migrate once. FPS and language text remain editable.

r178 initializes the replaceable external cache before engine startup, generates
and synchronizes graphics/language text settings, and persists supported game
language changes after boot. SavePrefs retries failed language writes. Boot-menu
Done saves and exits for next launch. CPU setup/menu/splash frames are completed
off screen before presentation, with two buffers and guarded display-memory
release. This addresses partial redraws, but the actual first-menu flashing and
handoff still need Vita evidence. Temporary setup display memory is now 4 MiB.
The dead VPK shader-cache seed routine was removed: **cache stays outside VPK**.

r177 separates boot completion from the first rendered title scene. Both Lua
connectivity hooks and Java now remain offline through boot's DLC check, until
the existing ResetGame hook observes the menu/game script handoff. Supplied
patched bootTitle/ConnectedContentManager bytecode confirms that the offline
branch skips remote updates while local refresh and subsequent discovery remain.
Native LocalContentEnumerationReady already returns true; no fake-ready bypass
was added. The r168 device log corroborates ordering only, not r177 behavior.

r177 also batches NCTT archive-directory reads, passes resolved asset slices
directly to VFD open, reuses mounted-container metadata, adds a 256 KiB try-lock
cache for tiny immutable-pack reads, and retains shader-record metadata in the
existing index (+64 KiB maximum). Large reads and mutable loose/save files retain
their native paths. Directory growth and zero-read/remaining-length edge cases
are corrected. Diagnostic LOADIO counters report at script handoffs; production
omits the counters. No renderer/shader/cache-key changes. Loading-time savings
still need Vita evidence. Upgrading from r176 only requires the new VPK.

r176 consolidates prepared libraries/APK assets into assets/runtime/runtime.pack,
with direct uncompressed library slices and shared asset reads. Initial packing,
recovery and cleanup validate CRCs; normal boots read the small header/metadata.
Matching loose prepared copies are consumed after durable packing; changed files
and old game assets are kept. Five packaged VPK files replace generated Android
pseudo-files. Empty mods no longer create a descriptor. First setup requires 48
MiB free; existing runtime migration requires 24 MiB. Packed installations need
the new loader. Native-library reads, allocation cleanup, zeroing and code-cave
alignment are hardened; directory/file loading paths allocate and probe less.
No quantified speed or FPS claim. No renderer/shader/cache-key changes.

r175 keeps the boot chord active until the first game frame, rearms after Cancel,
invalidates stale menu pixels after setup progress, and permits chapter recovery
input/output pairs at the 29-container limit. Runtime evidence is still missing.

r174 implemented a persisted boot menu (hold physical L+R+Cross+Down), Unicode
IME/JNI fixes, original pic0 during engine loading, a fast completed-setup
manifest, assets/runtime and base OBB relocation, chapters/OBB imports, assets/mods
registration, single shoulder-event routing and selected-slot preservation.
It also adds bounded retired VBO storage reuse and aligns the engine's two
animation clocks on 100–500 ms hitches. See notes for limits and the remaining
lip-sync/crowd-performance uncertainty. APK and converted ZIP inputs are consumed
only after successful preparation/mounting; streamed OBBs/packs are kept, per the
user's correction. No shader transform/cache key changes.

The r187 canonical production build passed with zero compiler warnings and
pinned softfp/no-vitaGL-splash checks. VPK CRC/SFO/EBOOT checks passed. All
non-EBOOT/non-SFO payloads match r186, including artwork/runtime/trophies.
Cache and game files are excluded. The source ZIP excludes the proprietary
optional trophy pack, which must be supplied separately to reproduce it.
A 30 FPS floor, stutter elimination and full gameplay correctness are unverified.
Build from `MCSM_VITA_RELEASE` using `build_vpk.ps1`,
`VITASDK=<home>/Tools/vitasdk`, `ENABLE_TELEMETRY_LOGGING=OFF`.
Output: `build_local/MCSM-1.38.vpk`. Prior no-tests preference persists.
The source contains the user's earlier uncommitted work; do not reset it.

## Complete kit and starter cache update (2026-09-08)

Existing complete setup folder:
`D:/Мой диск/MCSM VITA/MCSM - COMPLETE SETUP - r173`.
Current VPK: **MCSM-1.38-r187-UNIFAST.vpk**. The folder name/link remain:
https://drive.google.com/drive/folders/13hXbfE2jf10_VdjbBBoMf_rbINx-i8zR.
VPK ID18NqfLOBJMfHVy8PkxtdiW3KR0QFRxAJC preserved by overwrite then rename.
Remote metadata confirms r187 title/size3,672,520 and modified
2026-09-08T06:42:10.203Z. Both guide identities/sizes were also checked.
Only VPK, START HERE and first-time README changed. Eleven other files retain
identical local size/mtime and remote IDs/titles/sizes/modified times, including
all six game/cache/settings files and the prerequisite binaries/licenses.
No APK/OBB/cache/settings/prerequisite reupload. Remote content hashes were not
exposed. Local source, frozen VPK and sync-copy hashes match.
Evidence/guides/manifests: `_AI_OUTPUTS/Codex/complete-setup-r187`.
Existing users install ONLY the VPK and keep growing cache/settings/saves.

The user's typed `mcsm\_progcache` was absent; the newly copied nearby
`mcsm_progcache` folder contained 383 compatible MCP4 files. An optional path
question received no answer, so this folder was used with a stated assumption.
`MCSM_VITA_RELEASE/tools/pack_program_cache.py` converts them to the existing
MPC1 format, verifies every key/format/payload/checksum, and preserves inputs.
All 383 original files remained SHA256-identical afterward. Local packed file:
`mcsm/cache/programs.bin`, 726,616 bytes, SHA256
`180A56C8CE5107C0AE7CF600785C2901FB52E56D33D2BE673D0602CD2EBC8EA4`.
r177 already reads and appends this format, so no runtime code/build change was
needed. Existing populated packed caches should be kept when upgrading; the
starter cache does not guarantee coverage of all shaders or eliminate all stutter.

Evidence, cache/tool copies, START HERE and delivery manifest:
`_AI_OUTPUTS/Codex/complete-setup-r177`.
Remote verification used metadata; remote content hashes were not exposed by
the connector. Local copied VPK/cache hashes match their sources. The frozen
r177 source ZIP predates this packaging-only converter and README addition;
the new tool is also provided separately as `MCSM-r177-cache-tools.zip`.

## Previous r173 delivery (2026-09-06)

Setup-from-zero delivery (2026-09-06): the user's Google Drive for desktop is mounted at `D:\Мой диск`. Use the existing sync drive for large uploads, rather than requesting browser authentication. The new personal kit is `D:\Мой диск\MCSM VITA\MCSM - COMPLETE SETUP - r173` (Drive folder https://drive.google.com/drive/folders/13hXbfE2jf10_VdjbBBoMf_rbINx-i8zR). It contains the unchanged normal r173 VPK, original PowerVR APK + both base OBBs in `mcsm`, START HERE, and first-time Vita utilities/instructions. No extra episodes, saves or prepared shader cache. Local copies and hashes are complete; see `_AI_OUTPUTS/Codex/complete-setup-r173/delivery-manifest.json` for the authoritative remote-sync status and inventory. The 814 MB main OBB must appear in Drive metadata before reporting cloud upload complete. This is a private consolidation of the user's supplied files, not a new build or a replacement public source-release download. No tests or Vita activity.

The current r173 / MCSM 1.24 source is `<workspace>\MCSM_VITA_RELEASE`.
Build there with `build_vpk.ps1` and `VITASDK=<home>/Tools/vitasdk`; it packages `build_local/MCSM-1.24.vpk` directly. The older navigation junction and source paths below are historical and do not contain the current release fixes.

Latest performance review: `MCSM_VITA_RELEASE/CHANGES_2026-09-06_r173.md`. r173 adds guarded, exact NEON byte compare/copy for small uniform updates and two shared process-owned read handles for original OBB slices. Native driver stage flags, parameter values, shader source, frame cap and GPU safety fences are retained. Existing installations need only the new VPK. Build/disassembly/package evidence: `_AI_OUTPUTS/Codex/logs/r173-performance`; frozen artifacts/manifest: `_AI_OUTPUTS/Codex/vpk/r173`. No tests, Vita activity or fresh logs; locked 30 FPS and runtime correctness remain unverified. Current minimal kit: https://drive.google.com/drive/folders/1WiQxnH503ILD9Ln6Gwa_a-Jc1-Y_Dhs1.

Latest work: `MCSM_VITA_RELEASE/CHANGES_2026-09-06_r172.md`; evidence/build logs: `_AI_OUTPUTS/Codex/logs/r172-setup`. The user explicitly requested actual setup simplification, superseding the r171 comparison-only layout constraint. r172 prepares the small APK runtime on the Vita, reads the two supported base OBBs directly, and stores new shader programs in `mcsm/cache/programs.bin`. Existing unpacked data, saves and loose caches remain compatible. Original archives and old assets are not deleted. Extra chapter OBB import remains future work.

No tests or Vita operations were performed; no new logs available. Canonical softfp compilation/package inspection succeeded. The shader-transform section matches r171 exactly. Automatic setup/direct-OBB gameplay still need Vita evidence. Use the normal telemetry-OFF VPK. Minimal kit: https://drive.google.com/drive/folders/1DO4b1McvIt3PivmQg0OzgE7YRN_kpz5k (VPK + START HERE only; no chapters/game payload). Frozen binaries, hashes and verified Drive metadata: `_AI_OUTPUTS/Codex/vpk/r172/delivery-manifest.json`.

## First Three Files

1. `<workspace>\_AI_OUTPUTS\AI_SESSION_RULES.md`
2. `<workspace>\_AI_NAVIGATION\README.md`
3. `<workspace>\_AI_VITA_SIMPLE\README.md`
4. `<workspace>\_AI_NAVIGATION\active\active_port_source\docs\AI_PORTING_GUIDE.md`
5. `<workspace>\_AI_VITA_SIMPLE\VITA_LOAD_SHORT.md`

## Active Work Area

Fast navigation folder:

`<workspace>\_AI_NAVIGATION`

Use this source tree for code changes:

`<workspace>\ai port efforts\claude_workspace\<workspace>PSVITADEEPSEEKPVRR\port`

Shortcut/junction to the same tree:

`<workspace>\_AI_NAVIGATION\active\active_port_source`

Current clean asset extraction:

`<workspace>\_AI_NAVIGATION\active\current_decomp`

Old DeepSeek decomp is hidden and is reference-only. Do not use it as current asset truth.

Important files inside that tree:

- `source/main.c`: app boot, lifecycle, input bridge, SDL event routing.
- `source/java.c`: JNI and Android Java method stubs, DLC/local-data stubs.
- `source/patch.c`: engine symbol hooks, render/input/boot/DLC diagnostics.
- `source/reimpl/asset_manager.cpp`: Android asset manager replacement and Vita file paths.
- `source/reimpl/sys.c`: network/socket/offline behavior.
- `source/utils/glutil.c`: OpenGL/PVR translation and texture handling.
- `build_vpk.ps1`: compile step. It produces `build_local\eboot.bin` but its CMake VPK target may fail because the path contains spaces.
- `pack_vpk.ps1`: final packaging step. This is required after `build_vpk.ps1`.
- `ai_build_vpk.ps1`: AI-safe wrapper added for future agents. Use this by default.
- `docs\AI_PORTING_GUIDE.md`: detailed current map, build instructions, runtime status, and rules for future agents.
- `docs\PROJECT_LAYOUT.md`: short map of the cleaned folder structure.

## Monitor And Logs Area

Use this hardware/log tool tree:

`<workspace>\ps vita ai dev autonomous`

Shortcut/junction:

`<workspace>\_AI_NAVIGATION\tools\vita_live_monitor`

Simple AI wrappers:

`<workspace>\_AI_VITA_SIMPLE`

The toolkit is in log-only mode for risky install/delete/promote commands. It can still:

- launch the installed MCSM bubble,
- turn the Vita screen on,
- inject limited input if the plugin is reachable,
- pull logs and crash dumps,
- attempt screen capture.

Current Vita config:

- FTP: `<vita-ip>:1337`
- VitaCompanion command port: `<vita-ip>:1338`
- MCSM title ID: `MCSMDIAG1`

The Vita IP can change. Ask the user to confirm the current IP and port before using FTP or VitaCompanion in a new session.

Useful commands from that folder:

```powershell
.\.venv\Scripts\python.exe -m orchestrator.main --screen on
.\.venv\Scripts\python.exe -m orchestrator.main --mcsm-open
.\.venv\Scripts\python.exe -m orchestrator.main --log-sync MCSMDIAG1
```

Prefer the simple BAT wrappers in `_AI_VITA_SIMPLE` for AI automation. They do not pause interactively.

Do not pull logs while the game is still loading or while the user is testing. Pull logs only after the user says something like "new logs", "logs ready", "test over", "done testing", or "pull logs".

## Output Area

Use this Codex output folder for final VPKs and summaries:

`<workspace>\ai port efforts\Codex`

Shortcut/junction:

`<workspace>\_AI_NAVIGATION\outputs\codex_vpk_outputs`

The latest VPK should live directly in that folder. Older VPKs should be moved under:

`<workspace>\ai port efforts\Codex\VPK output`

Current latest visible VPK:

`<workspace>\ai port efforts\Codex\mcsm_pvr_latest_ai_build.vpk`

Shared newest VPK:

`<workspace>\_AI_OUTPUTS\LATEST_SHARED\vpk\mcsm_latest.vpk`

## Shared AI Output Contract

All agents must also use:

`<workspace>\_AI_OUTPUTS`

Per-agent output folders:

- `<workspace>\_AI_OUTPUTS\Codex`
- `<workspace>\_AI_OUTPUTS\Cline`
- `<workspace>\_AI_OUTPUTS\Anthropic`

Newest-only shared folders:

- `<workspace>\_AI_OUTPUTS\LATEST_SHARED\vpk`
- `<workspace>\_AI_OUTPUTS\LATEST_SHARED\logs`
- `<workspace>\_AI_OUTPUTS\LATEST_SHARED\crash`

Use these helpers:

```powershell
cd "<workspace>\_AI_OUTPUTS"
.\publish_latest.ps1 -Agent Codex -Vpk "<path-to-vpk>" -Logs "<path-to-log-folder>" -Crash "<path-to-crash-file>" -Note "short note"
.\upload_latest_vpk_to_vita_ftp.ps1 -HostAddress <vita-ip> -Port 1337
.\pull_latest_vita_logs.ps1 -Agent Codex -TitleId MCSMDIAG1
```

FTP upload only copies the VPK to `ux0:/VPK/`. It does not install. Installs are not allowed.

Even simpler BAT wrappers:

```bat
<workspace>\_AI_VITA_SIMPLE\vita_upload_latest_vpk_only.bat
<workspace>\_AI_VITA_SIMPLE\vita_screenshot.bat
<workspace>\_AI_VITA_SIMPLE\vita_pull_logs_ONLY_AFTER_USER_SAYS_DONE.bat Codex MCSMDIAG1
```

## Current Clean Game Data

Canonical local Vita data payload:

`<workspace>\_AI_GAME_DATA_CURRENT\ux0_data_mcsm_clean_20260620`

Status on 2026-06-20:

- Fresh payload was rebuilt from original APK/OBBs and current decomp.
- Vita matched the clean payload by file name and size before overwrite.
- Full overwrite-only sync was attempted.
- `assets/` and top-level libs were overwritten.
- Vita dropped off network while sending `main.40129.com.telltalegames.minecraft100.obb`.
- User then connected Vita by USB, mounted `ux0:` as `J:\`, and the main/patch OBBs were copied and SHA1-verified.

If the OBB resend ever needs to be repeated over FTP, use:

```bat
<workspace>\_AI_VITA_SIMPLE\vita_resume_mcsm_data_from_main_obb.bat <vita-ip> 1337
```

Then dry-run verify:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File "<workspace>\_AI_VITA_SIMPLE\vita_rework_mcsm_data_OVERWRITE_ONLY.ps1" -DryRun
```

## Historical Folders

These are useful for reference only. Do not treat them as active source unless the user explicitly asks:

- `ai port efforts\ClaudeCodexOLD_workspace`
- `ai port efforts\Cline`
- `ai port efforts\ClineGLM`
- `ai port efforts\deepseek`
- `ai port efforts\Codex\VPK output`
- `_OLD_REFERENCE_ROOT\autonomous tools usage`
- `_OLD_REFERENCE_ROOT\dagnostics`
- `_OLD_REFERENCE_ROOT\port`
- `_OLD_REFERENCE_ROOT\ps`

The shortcut folder for historical/reference material is:

`<workspace>\_AI_NAVIGATION\reference`

## Current Runtime Truth

Confirmed:

- Loader VPK builds and installs as `MCSMDIAG1`.
- Android native libraries load from `ux0:data/mcsm`.
- PVR native modules package into the VPK.
- Asset manager reaches APK assets and user-supplied MCSM asset archives.
- Java DLC stubs are present.
- Lua DLC fast-path hooks are installed and firing in the newest VPK.
- The old infinite DLC connect loop is not proven to be the current primary blocker.
- The user-visible "Checking For DLC" text can remain on screen while the engine is actually doing large asset/archive work.
- Latest logs from `mcsm-logs-20260620-000214` showed progress past the earlier `scene=0, frames=0` state after about 205 seconds.
- Latest crash dump was a gzip-compressed `.psp2dmp`; after decompression it was a raw ELF core readable with VitaSDK tools.

Not confirmed:

- First reliable real game frame.
- Stable menu rendering.
- Stable gameplay.
- Final touch/input behavior in menu/gameplay.

Current blocker evidence from latest logs:

- The visible loading screen can sit on `Checking For DLC` for minutes.
- During that time logs show large `.ttarch2` archive opens, not only DLC/network work.
- The latest crash core pointed into the render-frame view path, around `RenderFrame::PushView+0x14`.
- The latest VPK disables the hot `RenderFrame::PushView` and `RenderFrameScene::AllocateView` diagnostic hooks and throttles `GameEngine_Loop returned` spam.
- Do not re-enable hot render/view diagnostic hooks unless there is a specific reason and the next test needs that exact evidence.
- If a crash happens, pull with `-IncludeCrash`, decompress `.psp2dmp` first, then inspect the raw ELF core before guessing.

## Rules For Future AI Agents

1. Start from `docs\AI_PORTING_GUIDE.md` in the active port folder.
2. Ask for the current Vita IP/FTP port before hardware work.
3. Pull fresh logs before changing code when the user says "new logs".
4. Do not scan every historical AI folder unless there is a specific reason.
5. Do not delete game assets, old VPKs, old logs, or crash dumps. Archive or document them instead.
6. Build with `ai_build_vpk.ps1` unless there is a specific reason not to.
7. Publish newest outputs through `_AI_OUTPUTS\publish_latest.ps1`.
8. Do not install VPKs. FTP upload to `ux0:/VPK/` is allowed.
9. Report exact VPK path, SHA256, and what was actually verified.
10. Do not claim "working" without log or screenshot evidence.


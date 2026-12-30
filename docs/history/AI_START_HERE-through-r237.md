# Current project handoff — r237 local audit, 2026-10-01

Canonical source: `MCSM_VITA_RELEASE`. The active_port_source junction now points there.
User scope: optimize and repair files in this workspace; **zero Vita validation for now**.
Do not install, upload, launch, poll a device, or change the SDK in this pass.

Build production in PowerShell:

```powershell
$env:VITASDK = '<home>\Tools\vitasdk'
$env:ENABLE_TELEMETRY_LOGGING = 'OFF'
Set-Location '<workspace>\MCSM_VITA_RELEASE'
.\build_vpk.ps1
```

Latest production package: `_AI_OUTPUTS/Codex/vpk/r237/MCSM-1.50-r237-LOCAL-AUDIT.vpk`.
Shared production copy: `_AI_OUTPUTS/LATEST_SHARED/vpk/mcsm_latest.vpk`.
Diagnostic package is separately labeled; production logging is off.
Local evidence: `_AI_OUTPUTS/Codex/reviews/r237-full-audit`.
Tests: `MCSM_VITA_RELEASE/tools/tests/offline_revision.py` and `arm_revision.py`.
Read `MCSM_VITA_RELEASE/docs/AUDIT_r237.txt` for fixes, exact tests, and unresolved risks.
Read `PROJECT_MAP.txt` for important paths. Archive moves are reversible and journaled.

Keep native rendering, animation and authored audio timing. Do not restore r235 managed
uniform/dirty-state experiments (black screen) or r233 matrix rewriting (clipping).
The pinned softfp no-splash vitaGL archive hash is enforced by the build.

r237 fixes: light-probe walk bounds, compressed allocation OOM paths, shader/program
slot exhaustion, shader metadata isolation, shared archive cursor races, explicit
pthread stack sizes, sentinel mutex unlock, dead-frame sigsetjmp, failed canary return,
ELF input validation. Performance changes: bounded small-read archive cache, indexed
loader overrides, hash-only export misses, direct shader slots, PVRTC null allocation
without CPU scratch, production-only elimination of health snapshot work.

This is a local candidate, not a hardware-proven 30 FPS release. One supplied core is
an invalid light-probe index; the other detects mapped-heap corruption at a valid
PVRTC upload. Its earlier corrupting writer remains unidentified. ARM emulation cannot
prove GPU fences, scheduler behavior, on-card timing, or visual correctness.

Complete prior handoff preserved in:
`MCSM_VITA_RELEASE/docs/history/AI_START_HERE-through-r236.md`.
Historical notes: `MCSM_VITA_RELEASE/docs/history/change-notes`.
Old root binaries/builds: `_AI_OUTPUTS/_ARCHIVE/project-cleanup-r237`.
Original game inputs, backups and legacy ports remain available; they are reference
material and must not silently become the active build source.

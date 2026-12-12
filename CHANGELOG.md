# Changelog

Each entry says what changed and why. Nothing in an entry marked *untested* has
been confirmed on a Vita yet. A report from the logging build is the fastest way
to confirm a fix or reopen it.

## 1.12 — unreleased, untested

Built from the 1.11 source plus a review pass over the whole loader. This version
has not been compiled or run on hardware yet. Treat it as a test build until a
release says otherwise.

### Saves and choices

- **Event-log repair keeps the right slot.** When the engine opened an event log
  with a missing name or path, the repair always rebuilt the name for slot 1. If you
  played in slot 2 or 3, those choices went into slot 1's log. The repair now takes
  the slot from the request, or from the newest save bundle on the card, and only
  fills in the parts that are missing.
- **The first Load() after boot keeps its arguments.** The 1.11 preference reload
  ran inside `luaLoad` and cleared the Lua stack it shared with the caller, so the
  load request lost its argument. The reload now runs on a separate Lua thread and
  leaves the caller's stack as it was.
- **Long save paths are not truncated.** A redirected save path that would not fit
  is left alone and logged, so the save does not go to a wrong path.
- **A slow or failed card sync no longer fails the save.** `fsync` failures
  (common on SD2Vita adapters) fall back to a card-wide sync, and the error is
  logged once. A save that was written and verified is kept.
- **A failed mirror copy no longer fails the save.** The extra copy of
  `prefs.prop` and friends is best effort. Before, a failed copy made the game's own
  close or rename report a failure on a save that had worked.
- **Stale rollback files no longer block saving.** A leftover `.mcsm-prev` file
  is only cleared when the live file next to it is complete. Leftover `.mcsm-copy`
  scratch files from an interrupted copy are removed at boot.
- From the review branch: saves are staged and read back in fixed-size chunks;
  an undersized replacement never overwrites an intact bundle or choice log;
  interrupted replacements are recovered before the boot seeding step; every save
  slot is migrated, not just the first one.

### Input

- **New `shoulders` setting in `game.txt` (issue #13).** The Vita has one pair of
  shoulder buttons. By default a press counts as both the bumper (L1/R1) and the
  trigger (L2/R2), which fight QTEs need. A screen that uses the two for
  different things, such as Episode 4's diamond-tool crafting, gets both at once.
  In that case "press R" can open the recipe list instead of crafting. Set
  `shoulders = bumpers` or `shoulders = triggers` to send only one of them.
- The virtual controller is registered once per session. Before, a failed
  registration was retried on every input event.
- From the review branch: shoulder levels are matched to the hardware once per
  poll, so a missed release cannot leave a button stuck. Slow touch drags are kept,
  and the first touch point is never replaced.

### Performance

- **Hooked engine functions no longer rewrite their own code on every call.**
  Calling the original function behind a hook used to cost four kernel calls: the
  saved instructions were copied back, the cache was flushed, and both steps were
  repeated after the call. Another thread entering the function during that window
  could run half-patched code. Hooks on a normal function prologue now call through
  a small relocated copy of the original instructions. This covers the per-frame
  loop and render hooks and the Lua save hooks. Any other hook keeps the old path.
- **Texture downsampling under memory pressure tracks the right texture unit**,
  and only checks free VRAM when the texture is big enough to need it. Halving now
  writes into the buffer the upload already owns instead of allocating a new one.
- **Fallback audio gain uses the NEON path** that the FMOD output already used.
- From the review branch: shader and uniform lookups are indexed; symbol and import
  lookups use one bounded index; asset opens and directory reads allocate less;
  JNI method lookups are cached by ID; and disabled JNI logging costs nothing.

### Audio

- **FMOD mixes at the real port rate.** If the audio port opened at a different
  sample rate than the one requested, FMOD was still told the requested rate, so
  sound played at the wrong pitch and speed. FMOD is now told the rate the port
  actually uses.

### Stability

- **The pthread object table grows when it fills up.** The fixed table of 1024
  mutexes and condition variables returned `EAGAIN` once full, so every later lock
  on a new object failed. A destroyed object is always removed from the table, so
  a new object at the same address is set up again. A busy object is not freed while
  something may still use it. A `NULL` deadline on a timed wait means wait forever,
  as on Android.
- **JNI array access returns the live array again.** The review branch made
  `Get<Type>ArrayElements` return a copy, so a write through the returned pointer
  was lost. `GetStringUTFRegion` now ends its output with a NUL.
- The `libshacccg.suprx` copy step logs whether it worked.

## 1.11 — 2026-08-12

- The engine's own preference load runs before the resource it needs exists on
  this port, so settings were saved but never read back. The load now retries once
  the resource exists.
- Guarded an engine bug in which `DeleteAllEventsAfterEvent` underflows and wipes
  the whole event log when its anchor event is missing. `SaveLoad_Load` reaches it
  on every load.
- The audio mixer no longer overwrites the buffer that `sceAudioOut` is still
  playing.
- The virtual controller is added again if SDL drops it around a system dialog.
- The 30 FPS cap is measured against the actual previous frame, so a fast frame
  after a slow one is held back.
- A scene load no longer forces a 0.25-second animation jump.
- The save-rename keyboard starts each dialog with an empty input buffer.
- New LiveArea icon and background.

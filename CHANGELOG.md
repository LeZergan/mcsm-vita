# Changelog

Each entry says what changed and why. Nothing in an entry marked *untested* has
been confirmed on a Vita yet. A report from the logging build is the fastest way
to confirm a fix or reopen it.

## 2.0 — unreleased

Installs over 1.x with the same title ID and keeps saves, settings, mods and
trophies. The items marked *untested* have not been checked on a Vita by themselves.

Tested on a Vita on 30 December 2026: starting, the menu, continuing an older
Episode 7 save, answering choices, rewinding to an earlier chapter, signing in to the
archive and uploading a save. About nine minutes of Episode 7 ran without a crash or
picture faults, at 30 fps where it was measured. All 215 PC tests pass.

Not tested on a Vita yet: continuing after an autosave, crafting, restarting an
episode, a first install, long sessions and the new LiveArea.

### Setup

- Setup rechecks the runtime pack if a damaged copy could have the same
  timestamp and size as the one it just verified. *Untested on hardware.*
- Drop the base files, episodes and mods in one ZIP or full-APK XAPK.
  Keep each mod in its own folder. Setup separates nested mods from game
  files and shows progress even during a single large file. *Untested on hardware.*
- Setup lists damaged base files together before installing the runtime,
  prioritizes required episode files and shows the report path for long lists.
  Split packages stay in place with a message about the full APK.
- A failed cleanup leaves the next ZIP available for retry. The sorter
  also leaves loose files in backup folders alone.
- Unsupported XAPKs no longer block the next episode ZIP. Setup leaves them
  visible in download folders and lists each problem once per run.
- If two ZIP entries would overwrite the same file, setup keeps the archive
  and asks you to unpack it on a PC. *Untested on hardware.*
- Copy a compatible ZIP-format XAPK with the full PowerVR APK directly into
  `ux0:data/mcsm`. Episode folders and ZIPs can go in with it. The startup
  guide fits on one screen when space allows. *Untested on hardware.*
- Setup lists missing files across incomplete loose episodes in one report.
  It also skips a second file size lookup when sorting downloads.

- **One folder.** Put the APK, OBBs, chapter files and ZIPs in `ux0:data/mcsm`, in
  any layout, and setup sorts them. It never searches or changes anything outside
  that folder, and leaves ZIPs named as a save or backup alone. *Untested.*
- **A first-start guide.** If game files are missing, the game makes the folder,
  lists what is found and what is missing, names files that are wrong or only half
  copied, and says how to copy them. *Untested.*
- **Zipped episodes install.** A chapter ZIP used to be taken for a mod and put in the
  mods folder, so its episode never appeared.
- **Episodes 5 and 7 can be copied in together.** Both downloads have a dialogue file
  with the same name but different contents, and setup stopped with "different copies".
  Each now stays with its own episode, whichever is added first.
- **Files damaged on the way are found.** Copying over FTP can cut a file short, change
  it (text mode) or leave it out. Setup now checks every episode file once and names the
  ones to copy again. Copy just those: the good copy replaces the bad one, also for the
  APK and the base OBBs. A changed file that may be a mod is never removed. *Untested.*
- **ZIPs are unpacked in any folder**, also a ZIP inside a ZIP, and only if the card has
  room for what is in them. *Untested.*
- **A folder that is a mod** goes to the mods, as a mod ZIP does, and its files are never
  mixed with an episode's. *Untested.*
- **Closing the game during setup is safe.** On a PC, setup was stopped at every one of
  its file operations, and each time the next start finished with the same game.
- **An episode without its archives is no longer offered.** After a copy that stopped halfway,
  the menu could list an episode that cannot start: Restart deleted its saves, and the game
  stayed on an empty screen. Setup now says which files are missing. *Untested.*
- **`chapterN = off` in `game.txt` hides an installed episode**, and `on` no longer shows one
  whose files are missing. *Untested.*
- **Files that cannot be used are named once**: an episode OBB that was cut short, or a
  RAR or 7z. The game still starts. *Untested.*
- **Setup says what went wrong, in the Vita's language.** Every setup problem has a
  clear next step, and skipped downloads are listed in `setup-report.txt`. A ZIP of
  2 GB or more is no longer called damaged: it says to unpack it on a PC.
- **A damaged shader compiler is caught at once** instead of starting a game that
  draws nothing.

### Saves

- A truncated preference write cannot replace the other copy during
  post-close synchronization. A failed comparison leaves the competing
  files untouched. *Untested on hardware.*
- Reuse verified file lengths during startup. The read-ahead worker
  skips repeated page searches and falls back to disk after a failed
  verification close. *Untested on hardware.*
- Recovery keeps a complete checkpoint ahead of a newer empty 40-byte bundle.
  If a save header cannot be read, recovery leaves the files in place to retry.
  It also checks for incomplete event-log headers. *Untested on hardware.*
- Deleting a slot sets aside its old copy from early builds so migration
  cannot bring it back. Startup checks the live file header once before backup.
  *Untested on hardware.*
- A full stream table leaves a pending replacement intact. A failed position
  check after writing reports a save error and avoids cutting the file to the
  previous offset. *Untested on hardware.*
- A stalled read-ahead worker now costs one timeout per batch. Copied pages
  skip a redundant disk check. Buffered writes bypass the page cache for the
  rest of the session. *Untested on hardware.*
- **A save that was cut off is found.** Closing the game while it saves could leave a
  checkpoint empty or half written, and it could later replace its own backup. At the next
  start such a file is now repaired from the backup. *Untested.*
- **A deleted game stays deleted.** After a restart from the beginning, a save cut off in
  the new game could bring back a checkpoint of the old one. *Untested.*
- **"Restart episode" keeps working after the game was closed while it saved.** A new
  checkpoint is made empty and filled about half a second later. Closed in between, the
  empty one stayed, and from then on restarting an episode of that save ended in a script
  error. The next start now moves it to the backups. *Untested.*
- **A warning when the memory card is almost full** (less than 8 MB), because saving can
  fail then. *Untested.*
- **A failed first write keeps the previous file** when the game opens a save for replacement and writes no bytes. *Untested.*

### Settings and look

- **Unsupported languages use English, supported ones always work.** A language the
  game does not have becomes English, in Settings and in the game, and your saved
  choice stays. Settings says so when it happens. Other names for a language the game
  has (such as "Simple Chinese") are recognised. *Untested on hardware.*
- **A Vita clock that was set back** no longer makes every start read the runtime
  pack again. *Untested on hardware.*
- **Automatic language.** The game follows the Vita's language unless one is picked. An
  earlier choice of English counts as Automatic once: pick English again to keep it.
- **Everything on the physical buttons.** The rear touch pad is no longer needed and is
  off by default. R crafts a finished recipe in Episodes 4 to 8, where the game asks for
  R2, and turns the recipe pages the rest of the time (issue #13). L and R change the
  episode in the statistics. SELECT calls Reuben in the woods of Episode 1. The layout
  "With rear touch" brings the pad back. Saved controls switch to this only if the
  shoulders and the pad's corners were never changed. *Untested on hardware.*
- **Button pictures match the Vita.** The recipe pages show L and R instead of L1 and R1,
  and the in-game controls page no longer shows the rear pad. *Untested on hardware.*
- Controls saved by the first version with a Controls page load again. They were always
  rejected as damaged.
- **Plugins page.** Shows which plugins this Vita has and how to add the others.
- **New LiveArea.** Tap the logo to play and the gear to open Settings. *Untested.*
- **Three built-in mods**, each with its own switch: MCSM Vita Essentials, MCSM Vita
  Optimisations and Evil PlayStation. If you changed your copy of one, it is kept as
  "(old)", switched off. *First install untested.*

### The Interactive Archive

- **Online Account pages** for cloud saves, choices and updates.
- **A cloud save that cannot be put in place leaves the old save whole.** The next
  comparison asks again, and progress made since then is never replaced. *Untested.*
- **Choices count as sent only when the archive has them.** A list that did not arrive is
  sent again at the next start, and *Send choices now* says when it failed. *Untested.*
- **Wi-Fi gets a moment after sleep**, and a request with no answer is sent once more.

### Speed, sound and picture

- **Audio threads get the priority the game asks for**, so voices and music no longer
  wait behind busy scenes.
- **Faster crowded and storm scenes** (own skinning threads) and shorter scene loads.
- **No more run of long frames when the camera cuts to another group.** The memory for vertices still
  in use by the graphics chip could run out, and each frame then waited for the chip, about 100 ms,
  ten frames in a row. Seen on a Vita with a mod that gives the crowd heavier models; the game's own
  models did not cause it there. The memory may now grow while enough is free. *Untested.*
- **Less processor work when scenes change.** Finding game files and connecting scene
  objects take far fewer steps, aimed at the long freezes in the Episode 4 storm.
  A second script clean-up is left out when nothing happened since the first. *Untested.*
- **Less repeated work in animated scenes.** Animation values that cannot have changed
  are no longer set again every frame. *Untested.*
- **Quicker engine basics.** Finding a file inside an archive, freeing small objects and
  reading an archive's list of names take less work. *Untested.*
- **Shorter scene changes and lighter character animation.** Archive name lists are read from
  the card once instead of at every change, game files are found again in one pass, and
  large models are shared out between processor cores. Closing many scenes at once cleans up
  script memory once instead of for every scene. Loaded objects are sorted by age with a
  third of the work. *Untested.*
- **A slow memory card no longer causes read errors** when several parts of an episode are
  loaded at once: they wait for it. *Untested.*
- **Shorter freezes when a scene loads.** Room for a new texture is set aside without
  shrinking an empty picture for each of its smaller sizes and waiting for the graphics
  chip each time. The game also gets the graphics chip back at once when a load ends,
  not up to 20 ms later. *Untested.*
- **Closing a file no longer stops the game.** The system's C library locked every file while the
  card closed one, 10 to 90 ms when it was busy, and the thread that draws often had to wait for
  it. A helper thread does that now for game files; saves are still closed at once. *Untested.*
- **Mods no longer use up the console's open files.** It allows about 60, and the game kept one
  open for every loose file of a mod in use. When they ran out, textures were missing and a
  save could fail. At most 16 are open now, however many files a mod has. *Untested.*
- **No more stutter at every autosave.** The game read the picture of the autosave sign, 1 MB,
  from the card each time it appeared, and stood still for about a tenth of a second. It is now
  read once and kept in memory. *Untested.*
- **Shorter loads when an episode starts or changes scenery.** Once in every session the game
  asked all archives for their sound lists, and read all their file names from the card to find
  out. The answers are now built in. In a recorded Episode 4 load that was 1.4 of 2.1 seconds.
  *Untested.*
- **Shorter freezes when characters appear or leave.** Taking a character out of a scene asked every
  part of the scene's bookkeeping about each of its textures, up to an eighth of a second in the
  recordings. Looking up a character's properties now reads less than half as much memory, which
  also helps a little in crowds. *Untested.*
- **Shorter clean-up at scene changes.** When a scene ends, the script engine goes through all of its
  objects, a pause of about 28 ms each time in a recording. Most of that was waiting for memory. The
  next objects are now fetched ahead; estimated 21 to 41% shorter, not proven. *Untested.*
- **Less work for the sound.** The equalizer and part of the music and voice decoding were worked
  out one number at a time; both now do several at once, a small saving in
  scenes with many voices. *Untested.*
- **Adding an episode no longer slows down the others.** What the game had learned about loading
  scenes was thrown away whenever a game file was added or removed. It is kept now. *Untested.*
- **Two short freezes with cloud saves are gone.** After the comparison with the archive, the save
  copy was read again during play even if nothing had changed. *Untested.*
- **Shorter waits while loading.** Finished objects are picked up sooner, and with them
  everything that waits for them. *Untested.*
- **Shorter stop at every save.** The game wrote its whole record of the playthrough again each
  time, about 0.4 seconds with a save from the middle of the game. Parts that are on the card
  already and have not changed are left alone now. *Untested.*
- **Shorter stop when a save is loaded.** The record of the playthrough is read from the card in
  the background while the game is still working on the part before, and searching it takes
  about a quarter of the work. *Untested.*
- **Less work per character on the main thread.** Bone tables are built by the skinning threads,
  shadow boxes only while something casts shadows, and buffers are marked as used once instead of
  thousands of times per frame. *Untested.*
- **Less work in crowds.** Characters and props too small to see are no longer prepared for
  drawing, and lights and texture detail take less work for the others. Shaders are looked
  up once a frame instead of for every part drawn, and a moving light costs less. *Untested.*
- **The Episode 5-8 logo has its black outline again.**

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
- **The first save loaded after boot loads again.** 1.11 reloaded the settings
  from inside the game's `Load()` call and cleared the Lua stack that call was
  using. Once a settings file existed, the first `Load()` after every boot lost
  the name of the save it was asked to load and failed without an error. This is
  the likely cause of issue #12: Episode 2 kept its choices for the whole
  session, but after a restart Episode 3 opened with Gabriel instead of Petra and
  with other default choices. The reload now runs on a separate Lua thread and
  leaves the caller's stack as it was. Not yet confirmed on a device.
- **Long save paths are not truncated.** A redirected save path that would not fit
  is left alone and logged, so the save does not go to a wrong path.
- **Save writes report storage errors.** The loader retries interrupted
  `fsync` calls and falls back to a card sync when file sync is unsupported.
  A hard I/O error or a failed fallback now returns an error. Adapters without
  either sync method may therefore report a failed save. First-time saves also
  get the minimum length and post-rename size checks used for replacements.
- **Preference mirrors skip identical writes.** For files up to 8 KiB, the
  loader compares bytes before rewriting a mirror. When copying, it checks
  the closed staging file against the source before publishing the copy.
- **A failed mirror copy no longer fails the save.** The extra copy of
  `prefs.prop` and friends is best effort. Before, a failed copy made the game's own
  close or rename report a failure on a save that had worked.
- **Stale rollback files no longer block saving.** A leftover `.mcsm-prev` file
  is only cleared when the live file next to it is complete. Leftover `.mcsm-copy`
  scratch files from an interrupted copy are removed at boot.
- **Old `.new` save files are cleared.** 1.11 and earlier wrote a `.new` copy
  next to a save while replacing it, and an interrupted save left it behind. Such
  a copy was kept forever and would have
  been restored the day both the save and its backup broke, bringing back choices
  from whenever it was written. It is now removed once the save and its backup
  are both known to be good.
- **A restore cut off at boot no longer loses the slot.** When the boot check
  restores a broken save from its backup, it first moves the broken file aside.
  If the game was closed between that step and the next, the next boot left the
  save missing, deleted the finished copy, and never used the good backup: the
  slot opened with no choices. Now the moved-aside file is put back whatever its
  size, so the next boot runs the restore again. A moved-aside file that is as
  broken as the live one is deleted, because it made every later save and restore
  of that file fail. A leftover from an earlier cut-off repair no longer blocks
  the next one.
- **A deleted save stays deleted.** The rollback copy kept while a save is
  replaced is normally removed straight away. If that failed and you later
  deleted the slot or started a new game in it, the next boot put the old save
  back. Deleting a save file now removes its rollback copy too.
- **Listing save slots is safe while another folder is being read.** Every
  directory listing in the game shared one entry buffer, so two listings at once
  could overwrite each other's file names and skip or rename a save in the list.
  Each open listing now has its own.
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
- **Switch the shoulders while playing.** Hold SELECT and press L for L1/R1
  only, or R for L2/R2 only. The same combo again goes back to the `game.txt`
  setting. A player stuck at a scene no longer has to quit and edit a file. The
  combo press is not passed to the game, and a shoulder held during the switch
  is released cleanly. The switch is not saved.
- The virtual controller is registered once per session. Before, a failed
  registration was retried on every input event.
- From the review branch: shoulder levels are matched to the hardware once per
  poll, so a missed release cannot leave a button stuck. Slow touch drags are kept,
  and the first touch point is never replaced.

### Animation

- **Lip sync after a stutter.** The engine keeps
  two frame clocks: a safe one, capped at 0.1 s, for body animation, and the real
  elapsed time, which facial and audio-synced animation uses to catch up after a
  slow frame. The 1.11 correction overwrote the real one with the capped value
  on every frame slower than 0.1 s, so each stutter left mouths a little further
  behind the dialogue. It also could not undo the cap, which was its purpose, and
  on an ordinary frame it replaced any delta the engine chose itself (a pause or
  a time scale) with raw elapsed time. A frame
  between 0.1 s and 0.5 s gets the body clock restored to the real time, up to
  0.25 s, as 1.10 did. After a load longer than 0.5 s, the facial and audio clock
  no longer jumps several seconds ahead. `anim_dt_repair = off` in `graphics.txt`
  still turns all of this off. Not yet confirmed on a device.
- **Automatic motion smoothing in the performance preset.** With
  `anim_dt_snap = auto`, full-rate animation, frame repair and vsync enabled,
  the loader aligns ordinary frame times close to a display refresh boundary.
  The cap must be 60, 30, 20 or 15 fps. It carries the rounding difference
  into the next ordinary frame. The goal is more even movement when the
  engine wakes up at slightly different times. It cannot make a missed frame
  appear. Explicit `on` and `off` settings still take precedence.
- **Leaving the game running for a day no longer resets its clock.** The loader's
  sanity check on the engine's total-time clock treated anything over 24 hours as
  garbage and set it to zero. The game keeps the Vita awake, so a game left on a
  menu overnight could reach that, and any timer counting on that clock would
  then stop working.

### Graphics

- **Crowded scenes reuse shader register lookups.** The loader indexes
  `U<bank>_<n>` registers by number and caches up to 192 program layouts
  and 768 array mappings. It recovers missing layouts from GL. A full mapping
  cache gives recently used entries a second chance instead of scanning for
  the oldest entry on each insertion. Animation still sends every pose.
- **Texture updates check the allocated size.** The loader tracks dimensions
  after successful 2D uploads, including textures reduced at load time. It
  checks base-level subimages and screen copies against those dimensions
  before passing them to the graphics library.
- **Meshes no longer lose their index buffer after an update.** After the loader
  uploaded new vertex or index data it bound buffer 0. On the Vita's graphics
  library the bound index buffer belongs to the vertex array object in use, so
  this cleared the index buffer of whatever object the game had bound. The
  game's next indexed draw on it then read its index data from a wrong address.
  The loader now puts back the binding it found.
- **Every compiled shader leaked a copy of its source.** The loader sent each
  shader's source to the graphics library a second time just before compiling
  it. The library keeps the text until the compile and never frees an older copy
  when it gets a new one, so one copy, several KB, leaked for each of the about
  thousand shaders a playthrough compiles. The source is now only sent again
  when the same shader is compiled a second time.
- **A partial update of a half-size texture can no longer write past it.** Large
  menu textures are stored at half size. Updates to one of them that could not
  be halved (another pixel format, or a strip one pixel wide) were written at
  full size and position into the half-size storage, past its end. They are now
  dropped and logged. Copies from the screen into such a texture are dropped the
  same way, and a texture filled by a screen copy is no longer treated as half
  size.
- **Depth textures keep their depth buffer for the whole session.** The table
  that gives each depth texture its depth buffer never freed an entry. A new
  texture that got a deleted one's number used the old buffer, and after 32 depth
  textures new ones got none, so their passes drew without depth testing.
- **Animated characters no longer show a pose from the wrong frame.** Each
  frame the game works out every character's new pose on the CPU and copies it
  into graphics memory. Since July that copy went straight over the old pose,
  but the Vita GPU draws a frame some time after the CPU has moved on. In a busy
  scene it could still be drawing the last frame when the next pose arrived, so
  a mesh it had not reached yet was drawn with the next pose, or a half-copied
  one, while the rest kept the old pose. A head drawn after its body could then
  sit off the neck for a frame. Each animated mesh now has up to six spare
  buffers. The new pose goes into one the GPU finished with at least five frames
  ago, and the mesh switches to it, as the loader did before July, but without
  allocating memory every frame. This uses up to 4 MB, normally about 1.5 MB. If no spare
  is free, the old in-place copy is used. `vb_ring = off` in `graphics.txt`
  turns this off. The loader now also notices when the game gives a mesh new
  storage itself, so a later copy cannot write past a smaller buffer.
- **The render-scale upscale is never cropped.** If a frame ended with the
  game's clipping rectangle on, the upscale to the screen was cut to that
  rectangle for the frame. Clipping is now turned off for the upscale and back on
  after it.

### Performance

- **New installations use the performance preset.** It targets 30 fps at
  640×362, limits draw distance to 2500 and disables outlines and shadows.
  Both skinning and animation run at full rate. Select `balanced` to restore
  720×408 and outlines. Existing settings files are not rewritten.
- **Scene filtering needs both limits.** A lone `scene_prio_min` or
  `scene_prio_max` could hide objects. Both values must parse correctly
  and the minimum must be lower than the maximum.
- **Rendering and scene changes.** The release loader binds twelve pass-through
  graphics calls directly to vitaGL. Successful EGL calls leave pending errors
  intact. New mutexes and condition variables use a hash table to avoid a scan
  under the registry lock. Asset directory entries share storage, and each
  asset and its path use one allocation.
- **Repeated Android errors.** The logger keeps the first four identical
  reports and a count every 256 occurrences. Fatal errors, save errors and
  explicit synchronous logging still flush immediately.
- **Reading crowd performance logs.** Every 240 eligible frames the logging
  build reports `MESHFRAME` for two groups, fewer than 128 spare-buffer
  attempts and 128 or more. The threshold measures upload activity.
  Compare time spent outside the swap with time in scaling, pacing, swapping
  and cleanup. The report includes frames over 40 ms and 100 ms, the worst
  frame, and fallback counts. It excludes gaps over 500 ms. With the buffer
  ring disabled the heavy group cannot be measured this way.
- The separate [crowd upload diff](review/crowd-mesh-uploads.patch)
  proposes direct buffer updates, protection for active staging buffers and
  deferred deletion in small batches. It is not compiled into the loader.
- **Hooked engine functions no longer rewrite their own code on every call.**
  Calling the original function behind a hook used to cost four kernel calls: the
  saved instructions were copied back, the cache was flushed, and both steps were
  repeated after the call. Another thread entering the function during that window
  could run half-patched code. Hooks on a normal function prologue now call through
  a small relocated copy of the original instructions. This covers the per-frame
  loop and render hooks and the Lua save hooks. A function that starts with a
  register save also qualifies when nothing inside it jumps back to its second
  instruction, which the loader checks when it installs the hook. That brings in
  most remaining hooks, including the Lua property hooks scripts call many times a
  frame. Any other hook keeps the old path.
- **Texture downsampling under memory pressure tracks the right texture unit**,
  and only checks free VRAM when the texture is big enough to need it. Halving now
  writes into the buffer the upload already owns instead of allocating a new one.
- **New experimental `gl_flush = skip` in `graphics.txt`.** On the Vita, each
  `glFlush` the game sends makes the GPU finish its current pass early and
  reload the frame from memory afterwards. GL only needs a flush to start queued
  work, which the frame's present already does. Off by default (`keep`) until a
  device log shows how often the game flushes; the logging build now counts them.
- **Faster archive decompression during loads.** The game's compressed archive
  blocks are unpacked by the loader's built-in zlib (miniz). Its fast paths, which
  copy 8 bytes at a time and read input a word at a time, were switched off on
  ARM, so the Vita ran the byte-by-byte loops. They are now on, using only access
  patterns the Vita's CPU handles in hardware. Not yet measured on a device.
- **Archive streaming reuses one idle decompression buffer** for the default
  allocator. Concurrent streams still have independent buffers. The loader
  uses NEON for Adler-32 checksums and the ARM bit-reversal instruction when
  building Huffman tables. It rejects invalid references to unwritten data
  and malformed codes that could decode without consuming input.
- **Opening a game archive costs less.** Every archive the engine opened was
  first opened as a buffered stream (a 32 KB buffer and three seeks) that was
  thrown away straight after, because the engine reads archives through a file
  descriptor instead. Opening an asset now only checks its size; a stream is made
  only if something reads the asset that way.
- **Repeated JNI warnings no longer write to the card each time.** Warnings and
  errors from the Java emulation are kept in release builds, and each one was
  written to the card at once. A warning the game triggers over and over now
  logs its first 8 occurrences and then 1 in 1024. Different warnings are
  counted separately, so a new problem still shows up in the log.
- **A thread yield no longer sleeps for a millisecond.** The Vita pthread library
  implements `sched_yield` as a 1 ms sleep. On Android a yield costs microseconds,
  so every engine, FMOD or SDL wait loop built on it lost a full millisecond per
  pass, on the game thread too. A yield now gives the core away for 0.1 ms.
- **Futex waits no longer spin.** A raw futex wait returned at once, so any
  engine code waiting on one spun at full speed and took the core from the
  thread it was waiting for. While the value is unchanged, a wait now gives the
  core away for 0.1 ms, like a yield. Futex waits are allowed to wake early, and
  the caller checks again.
- **Engine background threads can run below the game thread.** The game asks for
  lower priority on its worker threads with `setpriority`, which did nothing
  here, so every worker competed with the game thread as an equal. Requests to
  lower a thread are now applied, within a small range below normal. Requests to
  raise a thread are still ignored, as is any request for the game thread itself
  or a thread the loader gave its own priority (audio output, GPU workers).
- **Idle threads sleep instead of checking 2,000 times a second.** The Vita's
  thread library leaves thread cancellation on, and while it is on, a thread
  waiting on a condition variable cannot simply sleep: it wakes every 0.5 ms to
  check for a cancel request. The game keeps a dozen or more worker threads
  parked like that, which added up to tens of thousands of useless wake-ups a
  second on the same cores as the game. Android has no way to cancel a thread,
  so the loader turns cancellation off on every game thread and those waits
  now block until they are woken.
- **BGRA conversion and resizing share a pass.** When a 2048×2048 texture
  is already selected for reduction to 1024×1024, the conversion needs a
  4 MiB output buffer instead of a 16 MiB full-size copy. Small RGBA and
  BGRA subimage reductions reuse up to 2.5 MiB of scratch space.
- **Shader caches from 1.10 and 1.11 still load.** The cache key comes from the
  patched shader source and the shader optimisation level, and neither has
  changed, so progcache captures made with 1.10 stay valid.
- From the review branch: shader and uniform lookups are indexed; symbol and import
  lookups use one bounded index; asset opens and directory reads allocate less;
  JNI method lookups are cached by ID; and disabled JNI logging costs nothing.

### Audio

- **FMOD retries the same audio block after an output error.** Retries
  wait between 2 and 16 ms. Stopping playback discards the pending block
  so it cannot play after a restart.
- **Both audio paths use fixed-point NEON gain.** Unity gain uses a copy
  and a double-volume boost uses saturating addition.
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
- **The Java emulation's object lock can no longer starve a thread.** It only
  spun, and on the Vita a spinning higher-priority thread can keep the
  lower-priority thread holding the lock from ever running. It now sleeps
  briefly after a short spin.
- **Reused mutex memory is set up again.** If the game frees a mutex or
  condition variable without destroying it and creates a new one at the same
  address, the new one is now initialised instead of using the old pointer.
- **The free-space check never fails.** If the Vita's storage query fails,
  `statfs` reports the fixed 2 GB free that 1.11 always reported, rather than an
  error the game could take as "cannot save".
- The preference registration on its separate Lua thread now runs as a
  protected call. A Lua error there is logged instead of aborting the game.
- **Timed waits report a timeout the game understands.** The Vita's thread
  library returns its own error numbers, and "timed out" is 116 there but 110 on
  Android, where 110 means something else. Each wait that ran out of time looked
  like a failure to the game, or like no timeout at all to code that waits again
  until it sees one. Deadlock and "not supported" codes had the same problem.
  Waits longer than an hour no longer end early at a random point.
- **A possible permanent hang is gone.** Destroying a condition variable while
  another thread was still signalling it could leave a lock inside the thread
  library held for good. The next new mutex or condition variable then blocked
  for ever, and the whole game with it. The loader now releases that lock when
  the destroy fails. Destroying a mutex or condition variable that was never set
  up (its memory was reused) is no longer passed on, because that could crash.
- **Bigger thread stacks when the game asks for them.** Requests over 128 KB were
  cut to 128 KB. The loader's own notes record an engine thread found at the very
  end of its stack. Requests are now honoured up to 512 KB. If a thread cannot be
  created at that size, the loader tries again at 128 KB, then 64 KB.
- **Other engine threads can no longer be raised above the game thread.** Raising
  a thread's priority through `pthread_setschedparam` did nothing on Android but
  real changes on the Vita, which could put a thread above the game thread. It
  now does nothing, as on Android.
- **A broken semaphore no longer makes a thread spin.** Errors from a deleted or
  invalid semaphore were reported as "interrupted", which tells the caller to
  try again at once.
- **The graphics-context lock no longer spins without sleeping.** It is taken
  every frame. A higher-priority thread waiting for it could keep the thread
  holding it from ever running.
- **No freeze after waking the Vita.** Some firmware paths restart the display's
  refresh counter on resume. The 30 fps limiter already ignored its stale target
  in that case, but its minimum-gap check did not. It could then ask to wait for
  millions of refreshes, which froze the picture. That check now ignores a
  counter that went backwards by more than a couple of frames, the resume reset
  clears it, and no wait is ever longer than about two frames.

### Checking 1.12 on hardware

Use the logging build. After each check, `ux0:data/mcsm/loader.log` shows
whether the change did what it should.

1. **Boot to the menu.** At boot, each hook logs `Patch: hooked <name> at
   <address>`. Lines ending in `(trampoline)` use the fast path. A crash or
   freeze right after boot that 1.11 did not have points at the hook change first.
2. **Settings.** Change the volume or subtitles, close the game from the
   LiveArea, start it again. `PREFSCREATE: created` should appear once and no
   `raised Lua error` line should follow.
3. **Choices in slot 2 or 3.** Play past a choice in a slot other than 1, quit,
   reload. An `EVENTLOG: ★ EventLogCreate was given a name ...` line should name
   that slot, not slot 1.
4. **Episode 4 diamond-tool crafting (issue #13).** At the crafting prompt,
   hold SELECT and press R (L2/R2 only), then press R. If that does not craft,
   hold SELECT and press L (L1/R1 only) and press R again. Note which one
   crafts. Each switch logs `INPUT: SELECT+... -> shoulders = ...`. The
   `shoulders` lines in `game.txt` do the same from boot.
5. **A fight QTE with the default `shoulders = both`.** It should still respond
   to L and R.
6. **Performance data.** Every `PACING` line now ends with `engine glFlush=N
   glFinish=M` for the same window of frames. Each of those calls makes the Vita
   GPU finish the scene it is drawing (and `glFinish` also waits for it), so a
   count near the frame count means the engine does it every frame, which is
   worth removing. The line also ends with `sched_yield=K`, the number of engine
   yields in the window, and `usplit_miss=U`, the number of shader array uploads
   the loader had to look up again. Once a scene has loaded, `usplit_miss`
   should stay near 0; if it keeps climbing in a scene that loads nothing new,
   the split cache is too small. Include a few `PACING` lines from a busy scene
   in a report.
7. **Audio pitch.** Sound should play at normal speed. A `FMODOUT: requested ...
   Hz, hardware port opened at ... Hz` warning means the port opened at a
   different rate and FMOD was switched to it.
8. **Thread priorities.** The first 32 `THREADPRIO: setpriority(...)` lines show
   each thread the game lowered and its new priority. The thread is shown by the
   name the game gave it, or as `pthread` if it never named itself. If loading or streaming got
   slower than in 1.11, a background thread was lowered too far; say which
   thread names appear.
9. **Animation timing.** In a heavy dialogue scene, watch mouths against the
   voice through a few stutters; they should stay together. The log shows
   `ANIM: hitch[newframe]` for each slow frame that was corrected and
   `ANIM: load[newframe]` once after each load. Compare with
   `anim_dt_repair = off` if anything looks worse. Every 512 frames an `ANIMDT:`
   line shows how far the engine's frame times sit from the display refresh.
   If most frames are "off grid" or the mean offset is above about 1500us, try
   `anim_dt_snap = on` and say whether a slow camera pan looks smoother.
10. **Choices across a restart (issue #12).** Finish an episode, close the game
   from the LiveArea, start it again and continue into the next episode. Its
   opening should match your earlier choices (Petra, not Gabriel, at the start
   of Episode 3 if you saved Petra). The log should show `PREFSCREATE: created
   ... on a scratch coroutine (caller stack of N preserved)` once after boot.
11. **Character meshes.** Walk through a busy scene with several characters and
   turn the camera quickly. Heads, hands and props should stay attached. The log
   shows `VBRING: on` once and, every few seconds, `VBRING: hits=... busy=...
   nofit=... spares=...`. Hits should climb with every frame; busy and nofit
   should stay near 0 once the scene has loaded. If characters look broken, set
   `vb_ring = off` and say whether that fixes it.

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

# MCSM Vita 2.0 · local r322

Use `../releases/local-2.0/MCSM-2.0.vpk` for the physical Vita test. It retains title ID
`MCSM00001` and the existing `ux0:data/mcsm/` layout. For an existing PC 1.50 setup, install the VPK alone.
Keep all game files, chapters, saves, settings and preferences in their current locations.
See the handoff notes (no longer kept here) for provenance, rebuild steps and test limits.

Balanced keeps the PC 1.50 picture at 720×408 with full detail, outlines and
a synced 30 FPS cap. Ordinary profiles update animation every frame. This cap
is a target. Hardware performance and upgrade behavior still need testing.

## Earlier observations from r277

The native boot login attempted to upload credentials to an unavailable Telltale
service before checking DLC. A timing-only r276 baseline took 64.7 seconds. The known boot completion
now receives `false, Offline` immediately; local content discovery and the native
menu still run. Two diagnostic Vita3K runs reached the menu handoff in about
4.6–4.7 seconds after sign-in began, including debugger input overhead. This is
an emulator measurement, not a measured Vita boot time.

Use **Vulkan** in Vita3K. With the same r276 executable and copied assets, the
OpenGL backend produced severely stretched menu geometry and cyan text. Vulkan
rendered the menu backgrounds, episode characters and text correctly. This is a
PC emulator configuration correction; it does not establish physical Vita GPU
acceptance. See `docs/AUDIT_r277.txt` for the exact checks and remaining limits.

Regular startup draws no loader menu or "Starting your story" screen. The
loader UI appears for first-run data preparation, errors that require attention,
or settings opened with SELECT during startup. LiveArea art and the game's own
screens remain. New installations choose a supported language from the Vita's
system language once; saved choices stay unchanged on later boots. Change the
language in startup settings. Unsupported system languages default to English.

Fresh setup writes authenticated APK entries directly to a staged, checksummed
runtime pack. Original APK tests produce the exact same pack bytes with runtime
reads reduced from about84MB to21MB, writes42MB to21MB and19 syncs to1. Cached
base-file discovery also avoids searching chapter trees for the consumed APK.
Those are byte/operation counts; Vita setup and boot seconds remain unmeasured.

r274 could miss its DLC optimization: early offer callbacks ran before the Lua
helpers loaded, and the cache required a session function that is only available
in the menu. r275 retries at sign-in and removes that unrelated dependency. The
exact diagnostic build now logs cache activation after real PC controller input.
The user's confirmed target is the optional Telltale Join / Sign In popup; its
exact-key suppression remains active. The title's Press Start screen remains.

Boot DLC refreshes reuse successful local size and platform queries. Failed
queries retry, real installed/partial chapter results remain, and the cache ends
at the game handoff. Unsupported remote account/patch updates stay offline.
The optional Telltale Join / Sign In splash is declined automatically.

Android futex waits now block and wake real sleepers. Timed condition waits and
mutex/join deadlock results use the Android error numbers. The current build
passes fresh whole-loader PC component/ARM checks, analysis and sanitizers, plus
a bounded isolated emulator observation. Vita crashes and sustained gameplay
performance remain unverified; see the current audit for exact limits.
The game renders at **720×408 with a 30 FPS cap** on the native 960×544 display.

Settings use larger21px-cap primary controls and at least14px-cap supporting
text. Titles, language choices, buttons, status and help are centered in their
columns; list names and error details retain reading alignment. No7px text or
technical resolution footnote remains.

Normal boots continue automatically. Tap **Settings** on the game's LiveArea page
to start with the settings open; holding **SELECT** while the game starts still
works too. File preparation is shown during initial setup;
a separate durable completion marker suppresses later preparation meters.
Setup verification, recovery and error reporting still run.

General contains language, **Save & play**, and **Discard & play**. Mods has its
own tab, folder descriptions, immediate per-folder switches and a saved master
switch. Use D-pad/left stick and X, L/R to change tabs, START to save, or front
touch to select controls and swipe the mod list. A menu touch/button held during
handoff cannot become a gameplay action. Settings stay locked after boot.

The renderer now builds bounded FP32 register-write plans only after checking the
native packer's exact ranges and finite/IEEE edge-case bytes. Warm draws write
current values directly with NEON; a changed/unsupported layout returns to native
packing. Native allocations, ring reservations, fences, materials and resolution
are retained. Unwritten bytes belong to the current ring reservation rather than
an older cached stage. PC instruction comparisons show routine-level savings;
they do not establish Vita FPS or identify the reported visual glitches.

[Historical r276 audit](docs/AUDIT_r276.txt), [feature checklist](docs/FEATURE_INVENTORY_r276.txt),
and [project layout](docs/PROJECT_LAYOUT.txt). Fresh local regression and sanitizer
records accompany the frozen candidate. Full gameplay, visual correctness,
sustained FPS and physical Vita acceptance remain unverified. Prior revisions
remain available for rollback.

# Minecraft: Story Mode — PS Vita

**MCSM 2.0 / r322 local build.** Unofficial loader for the Android
PowerVR build. Production and diagnostic VPKs build locally. This candidate has
not completed a hardware chapter/visual/save regression and is not a final release.
Existing `ux0:data/mcsm/logging/` enables basic production logs; diagnostics also
record performance observers. Separate optimized-data mods are outside the VPK.

The Vita writes new shaders to `ux0:data/mcsm/cache/programs.bin`. Close the game
and replace that file to use a compatible community cache. The bundled starter
seeds missing files and supplies a read-only fallback for missing programs in existing
caches. Existing cache entries take priority; the bundled copy is never merged into them. See [cache guide](docs/SHADER-CACHE.txt).
No original Android game files are included. Supply your own compatible game and chapters.
[Historical baseline](docs/history/change-notes/CHANGES_2026-09-13_r236.md).

Touch and mouse dispatch use the internal rendering dimensions; the startup UI uses native resolution.
Speculative background prefetch is removed;
required reads and their caches remain. New shader variants can still compile.

## Quick start (2.0)

1. Install `MCSM-2.0.vpk`. It holds three built-in mods (MCSM Vita Essentials,
   MCSM Vita Optimisations and Evil PlayStation); Settings -> Mods turns each on or off.
2. Copy the PowerVR 1.37 APK, the main + patch OBBs and any chapter files into
   `ux0:data/mcsm`, in any folder layout. Start the game once and it makes that
   folder and shows what to copy and how, or make the folder yourself. ZIPs may
   stay zipped. Setup never looks for or changes files outside this folder.
3. Start the game. A system progress box shows the one-time setup; then it plays.
   Chapters added later are set up the same way at the next start.
4. Keep the OBBs. The game plays straight from them, so deleting them deletes the
   game. Setup only removes the APK and ZIPs it has finished with.

The game and the loader's screens use the Vita's language (Settings -> Game
language: Automatic). Pick a language there to keep that one instead.

Needs kubridge and `ur0:data/libshacccg.suprx` (ShaRKBR33D); the game says so at
once if either is missing. FdFix, NoTrpDrm and capUnlocker are recommended, not
required. Tap the amulet on the LiveArea (or hold SELECT while starting) and
open Settings -> Plugins to see which plugins this Vita has and how to add one.

## Update an existing 1.50 or 2.0 installation

Install only `MCSM-2.0.vpk` with VitaShell. Leave the existing `ux0:data/mcsm/`
folder intact. No data rebuild, kit merge or replacement settings are needed.

## Fresh installation reference

The PC 1.50 loader also accepts the following original game inputs in
`mcsm/chapters/chapter01` for a fresh installation.

| Required base input | Exact supported size |
| --- | ---: |
| PowerVR 1.37 APK, version code 40137 | 19,835,654 bytes |
| main.40129.com.telltalegames.minecraft100.obb | 813,669,332 bytes |
| patch.40135.com.telltalegames.minecraft100.obb | 3,868,418 bytes |

Names can differ; keep their APK/OBB extensions. Contents are verified. Extract
an outer download ZIP/RAR/7z first, but leave the original APK and OBB files intact.
The root `mcsm` and old `assets` locations are also accepted. Nested chapter
exports are searched up to 24 levels; keep their original filenames.

Leave at least 48 MiB free after copying the base inputs, plus room for saves and
growing shader caches. First launch prepares `assets/runtime/runtime.pack` and
can consume the verified APK. Both base OBBs remain streamed from chapter01.
Subsequent launches reuse the checked runtime. Converted chapter ZIP-form OBBs
need additional temporary space approximately equal to their uncompressed data;
the source is kept until preparation and mounting succeed.

Required: kubridge and `ur0:data/libshacccg.suprx` (the shader compiler).
Recommended, not required: FdFix (helps after the Vita sleeps; do not combine
with rePatch), NoTrpDrm (only for trophies) and capUnlocker (frees the fourth
CPU core). Settings -> Plugins shows which of these the Vita has.
The application and trophy identity remain MCSM00001. The package version is
02.00 (version 2.0); r322 is only an internal build revision.

If the previous tester kit reports a chapter-folder error, install this VPK over
it. Keep its base and Chapter 2 data; no data download or save reset is needed.
Absent legacy chapter/mod folders are now handled correctly. The first main OBB
check uses native SHA256 with software fallback and sequential reads; unchanged
verified files reuse their receipts. Normal boots no longer display a startup splash.
Recognized episode payloads are sorted into chapter01-08 at launch, even from
mixed downloads or the wrong chapter folder.
Conflicting names are reported without overwriting either file. Mod lists scroll.

## Manage your content

| Inside `ux0:data/mcsm` | Purpose |
| --- | --- |
| `chapters/chapter01` … `chapter08` | Each chapter's complete data, independently removable |
| `mods/01-Vita-Glyphs` | Supplied 58-file Vita glyph texture mod |
| `mods/02-Vita-Prompts` | Supplied four-file Vita prompt mesh mod |
| `mods/Your Mod` | Additional compatible loose assets or `.ttarch2` archives |
| `assets/runtime` | Managed runtime and internal preferences; keep this |
| `cache` and existing cache files | Reusable game/Vita shader data; keep these |
| `User`, `Net`, `Temp` and existing save files | Game-managed state; retain when updating |
| `logging` (optional) | Enables full diagnostics in the diagnostic build; logs go here |

Close the game before adding/removing content. To remove a chapter, delete its
folder. An empty chapter folder may be recreated next launch. Chapter01 supplies
the base game and is required. Saves and shared caches are retained separately.

Drop extracted chapter files or download folders directly into `ux0:data/mcsm`,
`ux0:data/mcsm/chapters`, or any `chapter01`-`chapter08` folder. Mixed episodes
are sorted at launch into the matching `chapters/chapter01`-`chapter08` folder.
The loader reads episode IDs from original archive/descriptor names, including
nested `minecraft100/files/Net` or `assets` exports. Single-episode chapter OBBs
are identified from their small file index; they stay intact during sorting.
Same-card moves do not require a second full copy. Byte-identical repeat copies
are removed after the primary moves finish; different copies are never overwritten.
Empty wrappers are removed. Leftover metadata in com.telltalegames.minecraft100
or files wrappers is preserved under assets/runtime/import-leftovers, including
wrappers left by an older import. No remaining archive/script is hidden there.
Close the game before adding or removing content.

Use complete Android PowerVR data: data, txmesh, anichore, ms, voice and the
accompanying resource-description Lua files. Keep original filenames. Extract
outer RAR/7z/ZIP downloads first; leave APKs and OBBs intact. The organizer scans
up to 24 directory levels from mcsm, using real file metadata to walk folders.
Unknown files, ambiguous/multi-episode containers and unsupported GPU variants
are left in place. Different copies with the same name stop sorting before
files move. Normal import validation still rejects incomplete/invalid data.

Root `assets` and `Net` are now scanned for recognized chapter files too. Saves,
mods, runtime, logging and cache directories remain excluded. Unknown files
are preserved. PC/Mali/Adreno files do not become compatible by changing a folder name.

Each folder inside `mods` is one mod. There are three ways to add one:

- copy the mod's folder into `mods`;
- copy the downloaded **ZIP** into `mods`. It is checked and unpacked into its
  own folder at the next start, and the ZIP is removed once every file is good;
- copy a loose `.ttarch2` file into `mods`. It is moved into a folder of its own.

RAR and 7z downloads must be extracted first. New mods are on by default.
Open **Settings → Mods** to switch them on or off, read their description, and
change their order with **Square / Triangle**: when two mods change the same file,
the later one wins, and the list says so. Changes apply at the next start.
**Load installed mods** switches everything off at once and keeps your choices.

A mod made for the PC mod launcher may contain a `modinfo_*.json`; its name,
version and author are shown. PC mods are often built for the PC version's
pictures and models, which the Android version used here cannot read.

Files in a folder called `Episode 4`, `Episode 3+4` or `Episodes 1-3` inside a mod
(or a mod folder with such a name) are used only in those episodes; everything
else applies to the whole game. Use this when episodes share a file name but not
the file.

A mod with a damaged or unreadable archive is skipped and the Mods page says why.
If the game fails to start twice in a row with mods on, the next start offers to
leave them off. An off mod has a hidden `.mcsm-disabled` folder inside it, so the
choice survives renaming.

### Online Extras

The optional mod `Online Extras.zip` connects the menu to
[The Interactive Archive](https://theinteractivearchive.com/), which keeps
Telltale's player percentages alive. Without the mod the game never goes online.

- **My Choices** shows current percentages; **Refresh** fetches them again.
  Without Wi-Fi the last list is used, then `choice.prop`, then the mod's own
  `choices-offline.prop`.
- The news box on the main menu shows the archive's entries.
- **Online Account** is optional. Make a *console code* on the archive site
  (Account → Consoles), then enter your sign-in address and that code. Never
  enter your archive password.

Signing in sends the address and code, a random number made for this console
(never the console's own ID), basic game details and the record of choices and
story events in each save. It is sent when the main menu opens. Nothing is asked
about episodes or purchases. Connections are encrypted, checked against built-in
certificates, and can reach only the archive. The sign-in is kept in
`assets/runtime/online`, apart from the saves.

**Cloud saves** are off until you turn them on under **Online Account → More...**.
They copy *Save 1* to your archive account, where other devices can use it:

- The save is compared once each time the game starts, after the main menu opens.
  The first copy takes about half a minute; stay in the menu until then.
- The archive only ever sees a copy of the save. If it holds a different one, the
  game asks which to keep. It never replaces your save without asking.
- A save you take from the archive is put in place when the game restarts. Your
  old one is first copied to `replaced-saves`, in a folder named after the date.
- Turning cloud saves off, or signing out, leaves the archive's copy there.

Legacy `assets/chapters` and `assets/mods` content moves to the simpler root folders
when possible. Conflicting files are preserved, never overwritten; both locations
remain readable. Resolve any reported duplicates while the game is closed.

## Settings

Tap **Settings** on the LiveArea page. If the game is already running it asks
before restarting into the settings; progress since the last checkpoint is lost,
as with any restart. Use D-pad or left stick to move, Cross to choose, Circle to
go back, L/R to change sections, or touch.

Press START or choose **Save & close** to save. The game then closes, because
settings are read while it starts; the next launch uses them. Circle discards
changes and continues into the game. If saving fails, settings stay open so you
can try again.

Choose Balanced, Quality, Performance, Battery or Custom in
`settings/graphics.txt`. Without that file Balanced is used. Change episodes or
audio gain in `settings/game.txt`. The settings folder is checked first, then the
data folder.

### Controls

Four rows at the top set several things at once: the layout, whether Cross or
Circle confirms, the rear touch pad, and swapped sticks. Below them is one row for
every button, the four D-pad directions and the four rear corners. Press Cross on
a row to choose from a list of actions, each with a line on what it does in the
game. **Triangle** finds the next button you press; **Square** puts one row back to default.

Two buttons may do the same thing. If nothing is left for an action the game
needs, the page says which one before you save. **Reset to default layout** puts
everything back. Nothing is written until you save.

By default the upper rear corners are L2 and R2 and the lower ones do nothing the
game needs. In game, SELECT+L turns the shoulders into L1/R1 and SELECT+R into
L2/R2 until you repeat it.

### Logs

Create `ux0:data/mcsm/logging/` to enable basic logs. Timing reports
require the diagnostic build. Copy logs before relaunching.

Settings use the OFL [Minecraft font by Idrees Hassan](https://github.com/IdreesInc/Minecraft-Font)
with stone/dirt/grass colors. Glyphs are pre-baked; the UI redraws only on changes.
The checked preference record requires no text/config editing. The loader keeps
editable text files in place and retains saved SELECT preferences.

## Sending logs

Use `build_diagnostics_r322/MCSM-2.0.vpk` when performance logs are needed.
Create the directory `ux0:data/mcsm/logging`, then launch the game. A text file
called logging does not enable it. This folder is absent from the normal folder
kit; an optional diagnostics folder is supplied separately. Send its `loader.log`
and `performance.log` after a run. The loader log starts fresh; performance.log
contains session headers. The diagnostic session header identifies the build revision. Production omits the performance
reporter and timers even if the logging directory exists. Scene/dialog wrappers
also preserve cache boundaries, with their timers compiled out in production.

To disable logging, close the game, move the logging folder out of `mcsm`, and
relaunch. No diagnostic reporter or log formatting runs by default. Shader-cache
updates have their own worker and continue with logging off.

For a useful comparison, keep the same scene, data, cache warmth and clocks. Check
crowded scenes, first/repeated loads, dialogue, suspend/resume and mod toggling.
Frame-time scopes overlap; they are not CPU/GPU utilization percentages. This
build does not establish a locked 30 FPS minimum or perfect animation/lip sync.

## Build

Use the softfp VitaSDK with the pinned no-splash vitaGL archive, vitaShaRK,
mathneon, libsodium and kubridge. CMake rejects the wrong vitaGL/float ABI.
The bundled libdeflate source needs no separate install.

```powershell
$env:VITASDK = 'C:/path/to/vitasdk-softfp'
./build_vpk.ps1
```

Output: `build_local/MCSM-2.0.vpk`. Default newlib IO is required.
The Windows data builder is a legacy alternative; the normal install does not
require it. [Earlier documentation](docs/history/README-before-1.5-prerelease.md)
is archived for development history and does not describe this kit's layout.

## Credits and licence

Andy “TheFloW” Nguyen; Rinnegatamante; Volodymyr Atamanenko; bythos14; Brad Conte;
the miniz, libdeflate and VitaSDK contributors. Full notices are in
[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).

The loader contains AI-generated code and has not been professionally audited.
No proprietary Android executable, library, OBB or chapter is included. This is
an unofficial project, unaffiliated with Telltale, Mojang or Microsoft.
Copyright © 2026 LeZergan. [GPL-3.0](LICENSE); inherited components retain their notices.

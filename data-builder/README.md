# MCSM Vita Data Builder

A simple offline Windows app that creates the exact `ux0:data/mcsm` folder required by the loader. It can also prepare a small chapter-only copy pack, so adding an episode never requires rebuilding the base data. It contains no game files: every APK, OBB, library, and episode archive comes from files the user selects locally.

The r247 builder accepts the separate optimized-data candidate ZIP through the
existing data add-on selection in Extras. Select your complete original game and
chapter inputs first. It applies matching archive replacements, skips chapters
you did not select, rejects altered or incomplete add-ons, and preserves the old
complete output folder as a backup. The candidate still needs Vita gameplay and
performance validation; it does not change resolution or settings.

## Using the app

1. Keep **Full setup**, press **Scan folder**, and choose the folder containing your game files. The app searches subfolders for the supported PowerVR APK, both base OBBs, Episode 2–8 folders, chapter OBBs, ZIPs, and full nested chapter bundles.
2. Review the compact verification labels. Missing files can still be selected individually with **Browse**. The APK manifest and exact supported PowerVR fingerprint are checked; Mali, Adreno, altered, and older APKs are rejected. Both OBBs must match too.
3. Leave **Automatic (Vita)** selected to follow the system language, or choose a fixed text language. Select a graphics profile. Start with Balanced for the 1.50 picture. The loader detects installed episodes automatically.
4. Optionally add Episode 2–8 sources. The app accepts either:
   - the episode folder (including the original `com.telltalegames.minecraft100/files/Net` layout), or
   - a chapter `.obb`, ZIP, or large full bundle containing one or more nested chapter packages.

The chapter importer copies generic and PowerVR/SGX assets, ignores Mali/Adreno variants in mixed bundles, and rejects packages with no PowerVR evidence.
5. Choose the output location and press **Build Data Folder**.
6. Copy the resulting `mcsm` folder to `ux0:data/` with VitaShell.

### Add episodes without rebuilding

1. Select **Add episodes only** at the top of the app.
2. Add one or more PowerVR Episode 2–8 folders, chapter OBBs, ZIPs, or nested full bundles. The APK and base OBB fields are disabled because this mode does not use them.
3. Choose an empty output location and press **Build Chapter Pack**.
4. Copy the resulting small `mcsm` folder into `ux0:data/` on the Vita and choose Merge/Replace when VitaShell asks.

The copy pack contains only validated chapter files under `mcsm/assets` plus `COPY_EPISODES.txt`. It contains no APK libraries, rebuilt base data, graphics settings, language settings, saves, or preferences. To prevent accidents, chapter-only mode refuses to replace an output folder that looks like a complete MCSM data folder.

The app uses both OBBs as temporary extraction inputs and keeps their NCTT contents in `mcsm/assets`, then adds the APK assets and optional episodes. The temporary OBB copies are deleted before the final `mcsm` folder is verified. A correct Episode 1 base contains 144 active archives/descriptors (about 817 MB) before APK assets or controller fixes are added. The build is rejected instead of finalized if that boot-critical set is incomplete. It also detects episode numbers from their real archive names, creates the same runtime seed structure as the working tester kit, writes the editable settings files, and moves an existing output to a timestamped backup instead of deleting it.

The main screen stays compact and uses one clear mode switch: **Full setup** for the first installation and **Add episodes only** for later chapter copy packs. Exact version/renderer results, both OBB states, episode sources, language, and final readiness remain visible without wizard pages.

### Language, graphics and episodes

Full setup writes `settings/graphics.txt`, `settings/game.txt` and the legacy
`settings/language.txt`. Choose Balanced, Quality, Performance, Battery or Custom.
Easy and Advanced are separate Custom panels. The active panel supplies overrides.
Edit the generated files on the Vita and restart to apply changes.

Existing players can install the new VPK directly. Keep saved games and existing
settings in place. To add episodes, use **Add episodes only**. Each episode needs
its data, texture, mesh, animation, choreography, music, sound and voice archives.

### Controller button fix

A distributed EXE can have a user-supplied controller button-fix pack built directly into it. When present, the app copies every included `.d3dtx` and `.d3dmesh` into `mcsm/assets` automatically. Open **Fix & mods** to supply a different complete fix folder/ZIP or to see whether the current EXE contains one.

### Offline choice statistics

A local EXE can also embed the supported `choice.prop` crowd-choice dataset. The builder installs it at the data root and under `Temp`, matching the loader's offline statistics path. CPU/memory stubs, preference seeds, diagnostics, and shader-cache directories are not bundled because the loader creates or maintains them at runtime.

### Data add-ons / mods

Open **Fix & mods** to add folders or ZIPs that should be merged into the finished `mcsm` directory. A selected folder named `mcsm`, a folder containing `mcsm`, and ZIP paths containing `mcsm/` are recognized automatically.

> **Experimental and untested on Vita.** Data add-ons are applied last and may replace assets or settings. The builder path-checks archive entries and blocks replacement of the canonical OBBs and native runtime libraries, but it cannot prove that a mod is compatible with this port.

## Build the EXE

Windows with the .NET 8 SDK:

```powershell
.\build.ps1
```

To embed your own local controller button-fix assets:

```powershell
.\build.ps1 -ButtonFixPath "C:\path\to\button fix"
```

To include both local support packs:

```powershell
.\build.ps1 `
  -ButtonFixPath "C:\path\to\button fix" `
  -ChoiceDataPath "C:\path\to\choice.prop"
```

The generated local `LocalAssets/button-fix.zip` is ignored by Git. The source repository never contains or publishes those game assets.

The self-contained executable is written to `dist/MCSM-Vita-Data-Builder.exe`. The `dist`, `bin`, and `obj` folders are intentionally ignored and should be distributed as release artifacts rather than committed to source control.

## Supported inputs

- APK: the exact supported PowerVR v1.37 (`versionCode 40137`) build of `com.telltalegames.minecraft100`, with all five required ARMv7 libraries.
- Base data: the exact supported PowerVR main `.obb` plus patch `.obb`; both are required and fingerprint-checked.
- Folder scan: recursively discovers the verified base set and recognizable Episode 2–8 folders, chapter OBBs, ZIPs, and nested full bundles; it never accepts a candidate that fails the normal checks.
- Performance and episode availability: automatic in loader 1.20 or newer.
- Extra episodes: folders, ZIPs, or ZIP-compatible chapter OBBs containing PowerVR `.ttarch2` and `.lua` files for Episodes 2–8. ZIPs and OBBs may be nested up to four levels deep.
- Controller fix: a folder/ZIP containing `.d3dtx` files and all four required face-button `.d3dmesh` files.
- Offline statistics: the supported non-empty `choice.prop` dataset when built into the local EXE.
- Experimental mods: data folders or ZIPs to merge into `mcsm`.

The builder does not download or bundle game data. Its GPL-compatible embedded `ttarchext` helper extracts only the exact user-selected, fingerprint-verified MCSM OBBs; source and attribution are under `ThirdParty/ttarchext`.

The base-game pickers expose only `.apk` and `.obb` formats. All hashes are calculated locally, and the Build button stays locked until the PowerVR APK, main OBB, and patch OBB have each passed validation.

# Minecraft: Story Mode — PS Vita

Unofficial PS Vita loader for the Android PowerVR version of *Minecraft: Story
Mode*. Version **2.0**. All eight episodes, in the Vita's own language.

No game files are included: you need your own copy of the Android game.

> [!CAUTION]
> The loader was written by AI (Claude and ChatGPT) and has not been
> professionally audited. Install and run it at your own risk.

[Report a problem](../../issues/new?template=bug-report.yml) ·
[Discord](https://discord.gg/spjFgQUGmE) · [Changelog](CHANGELOG.md)

## Status

The source here is **2.0**. The newest download under
[Releases](../../releases) is still 1.11; until 2.0 is there, [build it](#build) yourself.

| Checked on a Vita (30 December 2026) | Not checked on a Vita yet |
| :-- | :-- |
| Start and menu | Continuing after an autosave |
| Continuing an older Episode 7 save | Crafting |
| Choices and rewinding to a chapter | Restarting an episode |
| Archive sign-in and save upload | First install |
| About nine minutes of Episode 7, no crash | Long sessions, the new LiveArea |

## What you need

| On the Vita | Why |
| :-- | :-- |
| [VitaShell](https://github.com/TheOfficialFloW/VitaShell/releases) | Installs the VPK and copies files |
| [kubridge](https://github.com/TheOfficialFloW/kubridge/releases) (`*KERNEL`) | **Required** |
| `ur0:data/libshacccg.suprx` | **Required.** [ShaRKBR33D](https://github.com/Rinnegatamante/ShaRKBR33D/releases) installs it |
| [FdFix](https://github.com/TheOfficialFloW/FdFix/releases) (`*KERNEL`) | Recommended: helps after the Vita sleeps. Do not combine with rePatch |
| [NoTrpDrm](https://github.com/Rinnegatamante/NoTrpDrm/releases) (`*KERNEL`) | Only for trophies |
| capUnlocker | Recommended: frees the fourth CPU core |

The game says so at once if something required is missing. **Settings → Plugins**
shows which of these your Vita has and how to add the others.

| Game file (PowerVR v1.37) | Exact size |
| :-- | --: |
| APK, version code 40137 | 19,835,654 bytes |
| `main.40129.com.telltalegames.minecraft100.obb` | 813,669,332 bytes |
| `patch.40135.com.telltalegames.minecraft100.obb` | 3,868,418 bytes |

Episodes 2–8 are optional and can be added at any time. They must be the Android
**PowerVR** files too: PC, Mali and Adreno files do not work.

## Install

1. Install **MCSM-2.0.vpk** in VitaShell.
2. Copy your PowerVR APK, both OBBs and any optional episodes to **`ux0:data/mcsm`**
   in one transfer. Create the folder if needed, or open the game once to make it.
3. Start the game. Setup unpacks downloads, checks the files and organizes
   each episode automatically. You can leave the chapter folders to setup.

**Adding episodes 2–8** works the same way. Close the game, copy whole episode
folders, OBBs or ZIPs into `ux0:data/mcsm` and reopen it. You can add several
episodes at once. Leave the filenames and folder layout as they came.

One ZIP or ZIP-format XAPK can contain the full PowerVR APK, both OBBs,
episode folders, nested episode ZIPs and individual mod folders. Keep each
mod's `modinfo` file inside its own folder alongside the episodes. Avoid
a shared `mods` folder inside the ZIP. Put the download directly in
`ux0:data/mcsm`. Setup skips backup folders, saves and caches.

Use the full APK. Split APKs, APKS and APKM packages are unsupported.
Extract RAR, 7z and archives of 2 GB or more on a PC. Use USB or binary FTP
and let the transfer finish before starting.

**Keep the OBBs** in place after setup. The game reads them directly. Keep
originals on your PC too. Setup consumes unpacked downloads and the installed APK,
and may remove identical duplicates or replace damaged copies with good ones.

Setup stays inside `ux0:data/mcsm`. Leave at least 50 MB free after copying,
plus space for the uncompressed contents of each archive while it unpacks.

**Updating from 1.x:** install the VPK over the old version. Saves, settings, mods,
episodes and trophies stay; nothing needs to be copied or rebuilt.

**Removing one:** delete its folder in `ux0:data/mcsm/chapters` while the game is
closed. `chapter01` holds the base game and must stay.

### If setup stops

Read the on-screen message first. If the list is long, open
`ux0:data/mcsm/setup-report.txt` before restarting. You can copy just the
missing files or drop the whole episode folder back into `ux0:data/mcsm`.
Reopen the game when the transfer finishes.

- **A file is "incomplete", "cut short or damaged" or "missing":** it did not arrive
  whole, which happens often over FTP. Copy just that file again, in Binary mode or by
  USB. There is no need to delete the bad one first.
- **"Different copies of the same chapter file":** two versions of one episode are in
  the folder. Keep one.
- **An archive could not be unpacked** — extract ZIPs of 2 GB or more, RAR and
  7z on a PC. For a ZIP with duplicate filenames, extract each episode into
  a separate folder. Keep both versions if asked to overwrite. Copy the
  episode folders into `ux0:data/mcsm` together.

If some files cannot be used but the game is complete, it says so once and starts.

## Settings

The menu previews your language as you select it. English, French, German,
Spanish, Brazilian Portuguese, Russian and Simplified Chinese are built in.
Mod names and descriptions supplied by authors stay in their original language.
The language changes menus and subtitles; the game's voices are English only.

Tap the gear on the LiveArea, or hold **SELECT** while the game starts. Use the
D-pad and Cross, **L/R** to change pages, or touch. **START** saves; the game then
closes, and the new settings apply at the next start. Circle leaves without saving.

- **General** defaults to **Automatic**. On each launch, Settings and in-game
  text use the Vita system language. Both Portuguese variants use Brazilian
  Portuguese, both Chinese variants use Simplified Chinese, and unsupported
  languages use English. A manual selection stays in effect until you save
  **Automatic** again. If the game requests an unsupported language, it uses
  English for that request and keeps your saved selection.
- **Controls:** button layout, rear touch, swapped sticks, and an action for every button.
- **Mods:** switch mods on and off, and change their order.
- **Plugins:** what this Vita has and what is missing.

The whole game plays on the physical buttons:

| Button | Does |
| :-- | :-- |
| **L** | Shows what you can use. Dodges left in a fight, previous recipe page, previous episode in the statistics. |
| **R** | Runs. Dodges right in a fight, next episode in the statistics. While crafting it makes the finished recipe, or turns to the next page if there is none. |
| **SELECT** | Calls Reuben in the woods of Episode 1 (R3). |

The rear touch pad is off, so resting fingers do nothing. To use its corners as **L2**, **R2**,
**L3** and **R3**, pick the layout **With rear touch** in Settings → Controls. **SELECT+R** turns
L and R into L2/R2 and **SELECT+L** into L1/R1, until you press it again.

The picture is set in `ux0:data/mcsm/settings/graphics.txt` with a line such as
`profile = performance`:

| Profile | Picture | Detail |
| :-- | :-- | :-- |
| `balanced` (default) | 960×544 | Full, with outlines |
| `quality` | 960×544 | Full, with outlines |
| `performance` | 640×362 | Reduced, no outlines |
| `battery` | 576×326 | Reduced, no outlines, lower CPU clock |

All of them aim for 30 FPS. Busy scenes can run below that.

## Mods

Three mods are built in, each with its own switch on the Mods page:

- **MCSM Vita Essentials** — PlayStation buttons, bright quick-time prompts, and
  current player percentages (see below).
- **MCSM Vita Optimisations** — a lighter Wither Storm for Episodes 3 and 4.
- **Evil PlayStation**

To add one, put its folder or its **ZIP** into `ux0:data/mcsm/mods` and start the
game. A loose `.ttarch2` file works too. New mods are on by default.

- When two mods change the same file, the lower one in the list wins. **Square** and
  **Triangle** change the order. **Load installed mods** switches everything off at
  once and keeps your choices.
- Files in a folder called `Episode 4`, `Episode 3+4` or `Episodes 1-3` inside a mod
  are used only in those episodes.
- Mods for the PC version often hold pictures and models the Android version cannot
  read. A mod that cannot be read is skipped, and the Mods page says why.
- If the game fails to start twice in a row with mods on, it offers to leave them off.

## The Interactive Archive

With MCSM Vita Essentials on, the menu connects to
[The Interactive Archive](https://theinteractivearchive.com/), a fan project that
keeps Telltale's player percentages alive. With that mod off, the game never goes
online. Without Wi-Fi, a stored list is used.

**Signing in is optional.** Make a *console code* on the archive's site (Account →
Consoles), then enter your sign-in address and that code under **Online Account**.
Never enter your archive password. Signing in sends the address and code, a random
number made for this console (never the console's own ID), basic game details, and
the choices and story events in each save. Connections are encrypted and go only to
the archive.

**Cloud saves** are off until you turn them on under **Online Account → More...**.
They copy *Save 1* to your account. The game never replaces your save without asking,
and keeps a copy of the old one in `replaced-saves`.

## The data folder

| In `ux0:data/mcsm` | Contents |
| :-- | :-- |
| `chapters/chapter01` … `chapter08` | The game and its episodes |
| `mods` | One folder per mod |
| `settings` | `graphics.txt` and `game.txt`, both optional |
| `cache` | Compiled shaders. Keep it: a scene stutters the first time without it |
| `User`, `Net`, `Temp` and the save files | Your progress. Keep these |
| `assets/runtime` | Prepared by setup. Keep it |

`cache/programs.bin` can be shared between Vitas: see [the cache
guide](docs/SHADER-CACHE.txt).

## Reporting a problem

Use the [report form](../../issues/new?template=bug-report.yml) and say which episode
and scene, what happened, and which plugins are installed.

A log helps most. Make an empty folder `ux0:data/mcsm/logging`, play until the problem
happens, close the game, and copy `loader.log` out of that folder **before starting
the game again**: each start clears it. Delete the folder to stop logging.

Never upload the APK, OBBs, game assets or private saves.

## Build

You need PowerShell, CMake, Ninja and the softfp
[VitaSDK](https://github.com/vitasdk-softfp/vdpm) with vitaGL, vitaShaRK, mathneon,
libsodium, curl and OpenSSL. The build accepts only the tested vitaGL archive, built
without its splash screen, and stops if it finds another one.

```powershell
$env:VITASDK = 'C:/path/to/vitasdk-softfp'
./build_vpk.ps1
```

The result is `build_local/MCSM-2.0.vpk`. Set `$env:ENABLE_TELEMETRY_LOGGING = 'ON'`
first for a build with performance logs. The built-in mods and the trophy pack contain
edited game art, so they are not in the source; without them the build has no mods or
trophies.

Development notes are in [docs](docs) and are kept as history.

## Credits and licence

Andy “TheFloW” Nguyen; Rinnegatamante; Volodymyr Atamanenko; bythos14; Brad Conte;
Idrees Hassan (Minecraft font, OFL), TakWolf and contributors
([Fusion Pixel Font](https://github.com/TakWolf/fusion-pixel-font), OFL),
and the miniz, libdeflate and VitaSDK contributors.
Full notices are in [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).

This is an unofficial project, not affiliated with Telltale, Mojang or Microsoft.
Copyright © 2026 LeZergan. [GPL-3.0](LICENSE); inherited components keep their notices.

# Minecraft: Story Mode — PS Vita

Unofficial PS Vita loader for the Android PowerVR version of *Minecraft: Story
Mode*. Version **2.0**. All eight episodes, in the Vita's own language.
You need your own copy of the Android game; no game files are included.

> [!CAUTION]
> The loader was written by AI (Claude and ChatGPT) and has not been
> professionally audited. Install and run it at your own risk.

[Guide](docs/GUIDE.md) · [Changelog](CHANGELOG.md) ·
[Report a problem](../../issues/new?template=bug-report.yml) ·
[Discord](https://discord.gg/spjFgQUGmE)

**[Download 2.0](../../releases)** · only partly tested on a Vita so far, see the
[changelog](CHANGELOG.md).

## What you need

- [VitaShell](https://github.com/TheOfficialFloW/VitaShell/releases)
- [kubridge](https://github.com/TheOfficialFloW/kubridge/releases) under `*KERNEL`
- `ur0:data/libshacccg.suprx`, installed by [ShaRKBR33D](https://github.com/Rinnegatamante/ShaRKBR33D/releases)
- Optional: capUnlocker (speed), [FdFix](https://github.com/TheOfficialFloW/FdFix/releases)
  (sleep; not together with rePatch), [NoTrpDrm](https://github.com/Rinnegatamante/NoTrpDrm/releases) (trophies)

| Game file (PowerVR v1.37) | Exact size |
| :-- | --: |
| APK, version code 40137 | 19,835,654 bytes |
| `main.40129.com.telltalegames.minecraft100.obb` | 813,669,332 bytes |
| `patch.40135.com.telltalegames.minecraft100.obb` | 3,868,418 bytes |

Episodes 2–8 are optional. PC, Mali and Adreno files do not work.

## Install

1. Install the VPK in VitaShell.
2. Copy the APK, both OBBs and any episodes to `ux0:data/mcsm`. ZIPs are fine.
3. Start the game. Setup does the rest; keep the OBBs where they are.

Update by installing over the old version: saves, settings and mods stay. Add
episodes later the same way. If setup stops, see the [guide](docs/GUIDE.md#if-setup-stops).

## Settings

Tap the gear on the LiveArea, or hold **SELECT** while the game starts, to change the
language, buttons and mods. Picture quality is set in a text file. Buttons, graphics
profiles, mods and cloud saves are explained in the [guide](docs/GUIDE.md#settings).

Optional mod: download `Evil_PlayStation.zip` from the [release page](../../releases) and
copy it to `ux0:data/mcsm/mods`.

## Reporting a problem

Make an empty folder `ux0:data/mcsm/logging`, play until it happens, close the game and
attach `loader.log` to the [report form](../../issues/new?template=bug-report.yml)
**before starting the game again**. Never upload the APK, OBBs, game assets or saves.

## Build

You need PowerShell, CMake, Ninja and the softfp
[VitaSDK](https://github.com/vitasdk-softfp/vdpm) with vitaGL (the tested build without
its splash screen), vitaShaRK, mathneon, libsodium, curl and OpenSSL.

```powershell
$env:VITASDK = 'C:/path/to/vitasdk-softfp'
./build_vpk.ps1
```

The result is `build_local/MCSM-2.0.vpk`, without the built-in mods and trophies, which
are not in the source.

## Credits and licence

Andy “TheFloW” Nguyen; Rinnegatamante; Volodymyr Atamanenko; bythos14; Brad Conte;
Idrees Hassan (Minecraft font, OFL), TakWolf and contributors
([Fusion Pixel Font](https://github.com/TakWolf/fusion-pixel-font), OFL),
and the miniz, libdeflate and VitaSDK contributors.
Full notices are in [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).

This is an unofficial project, not affiliated with Telltale, Mojang or Microsoft.
Copyright © 2026 LeZergan. [GPL-3.0](LICENSE); inherited components keep their notices.

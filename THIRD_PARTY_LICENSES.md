# Third-Party Licenses

The project's original code and combined distribution are licensed under GPL-3.0
(see [LICENSE](LICENSE)). Inherited loader portions and third-party components keep
their original notices. The prior loader-level MIT notice is preserved at
`LICENSES/Loader-MIT.txt`; component texts also remain in their source trees and the
`LICENSES` directory.

## Bundled in this repo

| Component | Path | License | Copyright |
|---|---|---|---|
| Minecraft font / MCSM Boot Bitmap subset | `third_party/minecraft_font/`, `source/utils/boot_font.h` | SIL OFL-1.1 | Idrees Hassan, 2022; notice in VPK `licenses/minecraft-font-OFL.txt` |
| Fusion Pixel Font subset (Russian and Chinese menu letters) | `third_party/fusion_pixel/`, `source/utils/boot_font.h` | SIL OFL-1.1 | TakWolf, 2022; notice in VPK `licenses/fusion-pixel-font-OFL.txt`; fonts it is built from: `third_party/fusion_pixel/LICENSES/` |
| FalsoJNI | `lib/falso_jni/` | MIT (+ Apache-2.0 parts) | V. Atamanenko; A. Nguyen; Rinnegatamante |
| so_util | `lib/so_util/so_util.*` | MIT | Andy Nguyen |
| elf.h | `lib/so_util/elf.h` | LGPL-2.1-or-later | Free Software Foundation |
| fios | `lib/fios/` | MIT | Andy Nguyen |
| sha1 | `lib/sha1/` | Public domain | Brad Conte |
| miniz | `third_party/miniz/` | MIT | Rich Geldreich; RAD Game Tools; Valve |
| kubridge (stub + header) | `lib/kubridge/` | none stated | bythos14; Andy Nguyen |
| libc_bridge | `lib/libc_bridge/` | MIT | Andy Nguyen |
| ttarchext | `data-builder/ThirdParty/ttarchext/` | GPL-2.0-or-later | Luigi Auriemma |

Notes:
- **FalsoJNI** is mostly MIT; two bundled bits are Apache-2.0 (Android/Dalvik JNI
  parts; `converter.c` by Jonathan Bennett). See `lib/falso_jni/LICENSE` + its README;
  full Apache-2.0 text is shipped at `LICENSES/Apache-2.0.txt`.
- **elf.h** is glibc's, LGPL-2.1-or-later. Header kept intact; full license text is
  shipped at `LICENSES/LGPL-2.1.txt`.
- **kubridge** has no upstream license file. Vendored as the build stub + header on
  the de-facto terms used across the Vita homebrew scene; contact the author for terms.
- **miniz** ships its own `LICENSE` under `third_party/miniz/`.
- **ttarchext** is embedded in the Windows data builder to extract the exact
  fingerprint-verified NCTT OBBs selected by the user. Its source headers retain the
  GPL-2.0-or-later notice and the complete corresponding source is shipped beside the
  builder source.

## Linked at build time (not in this repo)
 
The raw-DEFLATE loader decoder is vendored libdeflate 1.26 (MIT), from
[the upstream v1.26 tag](https://github.com/ebiggers/libdeflate/tree/v1.26).
Its unmodified source subset and provenance are under `lib/libdeflate/`;
`LICENSES/libdeflate-MIT.txt` is also packaged in the VPK.

These are supplied by VitaSDK. Built VPKs statically include the components they
use; their corresponding-source obligations still apply. The VPK carries the
libsodium, libpng, zlib, curl and OpenSSL notices in `licenses/`.

| Component | License | Source |
|---|---|---|
| vitaGL | LGPL-3.0 | <https://github.com/Rinnegatamante/vitaGL> |
| vitaShaRK | LGPL-3.0 | <https://github.com/Rinnegatamante/vitaShaRK> |
| libsodium 1.0.18 (SHA-256) | ISC; notice in `LICENSES/libsodium-ISC.txt` | <https://github.com/jedisct1/libsodium/tree/1.0.18> |
| libpng 1.6.37 | PNG Reference Library License; `LICENSES/libpng.txt` | <https://github.com/pnggroup/libpng/tree/v1.6.37> |
| zlib 1.2.12 | zlib; `LICENSES/zlib.txt` | <https://github.com/madler/zlib/tree/v1.2.12> |
| curl 7.50.2 | curl (MIT-style); `LICENSES/curl.txt` | <https://github.com/curl/curl> |
| OpenSSL 1.0.2 | OpenSSL and SSLeay; `LICENSES/openssl.txt` | <https://github.com/openssl/openssl> |
| mathneon | zlib/MIT | <https://github.com/Rinnegatamante/math-neon> |
| VitaSDK / vita-toolchain / stubs | MIT (and others) | <https://github.com/vitasdk> |

Built VPKs also statically link vitaGL and vitaShaRK under LGPL-3.0. Keep their
source links, license notices and corresponding source available with a release.

## Original game

*Minecraft: Story Mode* © Telltale Games. *Minecraft* is a trademark of Mojang /
Microsoft. No Android game executable, native library, OBB, episode, or gameplay
archive is included in this repository.

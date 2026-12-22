# Credits & Third-Party Attributions

This firmware is not written from scratch. It is a derivative work built by grafting
several upstream projects together, and it bundles third-party libraries whose
licenses require attribution. Everything below is attributed to its actual upstream
source; if you reuse this tree, keep these notices.

The authoritative license text always lives in the upstream repository — follow the
links rather than relying on the summaries here.

---

## Project lineage (the foundation)

This repository is a **graft**: M5Stack Cardputer / Cardputer-ADV hardware support from
0xhalloween was merged onto the Sor3nt ESP32 port of the Flipper Zero firmware.

| Project | Author | Role | License |
|---|---|---|---|
| [Flipper Zero firmware](https://github.com/flipperdevices/flipperzero-firmware) | Flipper Devices Inc. | The original firmware, application framework, GUI, and every Flipper app in this tree | GPL-3.0 |
| [Flipper-Zero-ESP32-Port](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port) | [Sor3nt](https://github.com/Sor3nt) | **The foundation of this port** — Flipper Zero firmware ported to ESP32. The loader, `flipper_application`, HAL structure and ESP-IDF integration all originate here | see upstream |
| [Flipper-Zero-ESP32-ADV](https://github.com/0xhalloween/Flipper-Zero-ESP32-ADV) | [0xhalloween](https://github.com/0xhalloween) | **The Cardputer ADV bridge** — M5Stack Cardputer and Cardputer-ADV board support grafted onto the Sor3nt base | see upstream |
| [M5Stack](https://github.com/m5stack) | M5Stack Technology Co Ltd | Cardputer ADV hardware, pinouts, panel/keyboard/IMU documentation and reference drivers | MIT (per-component) |

Without Sor3nt's port there would be no ESP32 Flipper at all, and without
0xhalloween's bridge there would be no Cardputer ADV support to graft onto it.

---

## Ported into this tree

| Project | Author | License |
|---|---|---|
| [Dual Boot](https://github.com/ElicoftZ/Momuntum_Flipper_For_T_Embed/tree/main/applications/main/dualboot) | [ElicoftZ](https://github.com/ElicoftZ) | **GPL-3.0** — Dual Boot 2.0 manager and the T-Embed CC1101 online firmware catalogue (`api.launcherhub.net`) |
| [Streaming v2.0.0](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port/tree/v2.0.0/applications/main/streaming) | [Sor3nt](https://github.com/Sor3nt) | **GPL-3.0** — the Streaming app's file browser, playlist, local playback and network casts (AirPlay RAOP, Google Cast, DLNA) ported to Cardputer and T-Embed (`applications/main/streaming`), replacing the separate MP3 Player |
| [TinyH264](https://github.com/pschatzmann/TinyH264) | [pschatzmann](https://github.com/pschatzmann) | **GPL-3.0** — H.264 Baseline/CAVLC video decoder vendored under `applications/main/streaming/lib/tinyh264` (upstream LICENSE included) |
| [Hotspot Arcade](https://github.com/tarikbc/hotspot-arcade) | Tarik Caramanico ([@tarikbc](https://github.com/tarikbc)) | **MIT** — Copyright (c) 2026 Tarik Caramanico |
| [M5UnitUnified](https://github.com/m5stack/M5UnitUnified) | M5Stack Technology Co Ltd | **MIT** — Copyright (c) 2024 M5Stack Technology CO LTD |
| [Momuntum Flipper for T-Embed](https://github.com/ElicoftZ/Momuntum_Flipper_For_T_Embed) | [ElicoftZ](https://github.com/ElicoftZ) | **GPL-3.0** — the T-Embed Dual Boot core (`partitions_multiboot_16mb.csv`, `components/multiboot`, `bootloader_components/multiboot_recovery`, `components/fw_ota`), the Dual Boot manager app (`applications/main/dualboot`) and the Hotspot Arcade host port (`components/hotspot_arcade_service`, `components/hotspot_arcade_runtime`, `applications_user/hotspot_arcade`) |
| [Flipper-Zero-ESP32-Port v2.0.0 Smart Deauth](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port/blob/v2.0.0/applications/main/wlan_app/scenes/scene_smart_deauth.c) | [Sor3nt](https://github.com/Sor3nt) | **GPL-3.0** — the WiFi app's Smart Deauth (`wlan_smart_deauth.*`, `scenes/scene_smart_deauth*`, `views/wlan_smart_deauth_view.*`) |
| [Flipper-Zero-ESP32-Port v2.0.0 Android TV Remote](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port/blob/v2.0.0/applications/main/wlan_app/wlan_androidtv.c) | [Sor3nt](https://github.com/Sor3nt) | **GPL-3.0** — the WiFi app's Android TV Remote (`wlan_androidtv.*`, `scenes/scene_androidtv_*`, `views/wlan_androidtv_remote_view.*`) |
| [Flipper-Zero-ESP32-Port v2.0.0 SMB Browser](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port/blob/v2.0.0/applications/main/wlan_app/wlan_smb.c) | [Sor3nt](https://github.com/Sor3nt) | **GPL-3.0** — the WiFi app's SMB network browser (`wlan_smb.*`, `scenes/scene_smb_*`, `views/wlan_smb_download_view.*`), built on libsmb2 (LGPL-2.1) |
| [Flipper-Zero-ESP32-Port v2.0.0 Web-Filesystem](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port/blob/v2.0.0/applications/main/wlan_app/wlan_webfs.c) | [Sor3nt](https://github.com/Sor3nt) | **GPL-3.0** — the WiFi app's SD-card HTTP file server (`wlan_webfs.*`, `scenes/scene_webfs_*`, `views/wlan_webfs_view.*`, `sd_card_build/webfs/index.html`) |
| [Flipper-Zero-ESP32-Port v2.0.0 SubGHz RF Spectrum Analyzer](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port/blob/v2.0.0/applications/main/subghz/views/subghz_spectrum.c) | [Sor3nt](https://github.com/Sor3nt) | **GPL-3.0** — the Sub-GHz app's RF Spectrum view and sweep worker (`views/subghz_spectrum.*`, `helpers/subghz_spectrum_worker.*`, `scenes/subghz_scene_spectrum.c`), adapted to the 128x64 Flipper canvas and no-PSRAM boards |
| [Flipper-Zero-ESP32-Port v2.0.0 WiFi](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port/tree/v2.0.0/components/wifi) | [Sor3nt](https://github.com/Sor3nt) | **GPL-3.0** — the global WiFi service (`components/wifi`: `wifi_settings.*`, `wifi_service.c`, `wlan_hal.*`, `wlan_passwords.*`), the Control Centre WiFi toggle, the status-bar WiFi icon and the saved-network reconnect/password flow |
| [Flipper-Zero-ESP32-Port v2.0.0 Input & keyboard updates](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port/commit/c43322b6b723a6e0df30145e43387670df6ac91f) | [Sor3nt](https://github.com/Sor3nt), [RuxaXa](https://github.com/RuxaXa) | **GPL-3.0** — the T-Embed rotary encoder/OK-button handling, archive menu navigation and OK-held handling, the extra on-screen punctuation sheet, the BLE HID descriptor usage range and the Japanese (`ja-JP`) BadUSB keyboard layout |
| [Flipper-Zero-ESP32-Port v2.0.0 AirSnitch](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port/blob/v2.0.0/applications/main/wlan_app/wlan_airsnitch.c) | [Sor3nt](https://github.com/Sor3nt) | **GPL-3.0** — the WiFi app's AirSnitch client-isolation/reachability probe (`wlan_airsnitch.*`, `scenes/scene_airsnitch.c`), reworked here with a bounded client table, on-screen WiFi-off / no-clients / low-RAM reasons, rerun and socket/radio cleanup |
| [Flipper-Zero-ESP32-Port v2.0.0 Infrared fixes](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port/blob/v2.0.0/components/furi_hal/furi_hal_infrared.c) | [Sor3nt](https://github.com/Sor3nt) | **GPL-3.0** — the infrared end-pulse/trailing-gap transmit fix (`components/furi_hal/furi_hal_infrared.c`, `lib/infrared/worker/infrared_worker.c`) and the restored Infrared widget view (`applications/main/infrared`) |
| [Flipper-Zero-ESP32-Port v2.0.0 BLE mobile-app fixes](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port/commit/049f068b74b76d67e7cff7b30b31e7fac9e31247) | [Sor3nt](https://github.com/Sor3nt) | **GPL-3.0** — the BLE serial flow-control fix for phone app file uploads (`components/ble_serial/ble_serial.c`, carried over to the NimBLE serial service) and the SubGHz RPC transmit fixes (`applications/main/subghz/scenes/subghz_scene_rpc.c`) |
| [Flipper-Zero-ESP32-Port v2.0.0 FAP name/icon cache](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port/blob/v2.0.0/components/flipper_application/flipper_application/flipper_application.c) | [Sor3nt](https://github.com/Sor3nt) | **GPL-3.0** — the persistent FAP name/icon cache in `components/flipper_application/flipper_application/flipper_application.c`, reworked here with path/size/mtime keys, bounded RAM and cache-file size, and corruption recovery |

Smart Deauth, the Android TV Remote, the SMB Browser and the AirSnitch
reachability probe are ported from Sor3nt v2.0.0 and remain GPL-3.0; the
upstream repository holds the authoritative licence text.

The SubGHz RF Spectrum Analyzer is a port of Sor3nt v2.0.0's view and sweep
worker under GPL-3.0, adapted to the 128x64 Flipper canvas and no-PSRAM boards;
the upstream repository holds the authoritative licence text.

The FAP name/icon cache is adapted from the Sor3nt v2.0.0 cache under GPL-3.0;
the upstream repository holds the authoritative licence text.

The BLE mobile-app fixes are a port of Sor3nt v2.0.0's `ble_serial.c` upload
flow-control fix and its `subghz_scene_rpc.c` transmit fix under GPL-3.0; the
NimBLE adaptation of the flow-control window lives in
`components/ble_serial/ble_serial.c` and `components/btshim/btshim.c`.

The input and keyboard updates are a port of Sor3nt v2.0.0 under GPL-3.0: the
T-Embed rotary encoder and OK-button handling (`targets/lilygo_t_embed_cc1101/target_input.c`),
the archive menu navigation and OK-held handling (`components/archive/archive/views/archive_browser_view.*`),
the extra on-screen punctuation sheet (`components/gui/modules/text_input.c`), the BLE
HID keyboard descriptor usage range (`components/ble_hid/ble_hid.c`) and the Japanese
(`ja-JP`) BadUSB keyboard layout contributed to upstream by
[RuxaXa](https://github.com/RuxaXa) in
[this commit](https://github.com/Sor3nt/Flipper-Zero-ESP32-Port/commit/54780575145313de083aaf64c9bebee73da9ec86).

The Dual Boot core and recovery bootloader keep the upstream boot-choice and recovery wording and are built only for the LilyGo T-Embed CC1101. The Dual Boot app keeps the upstream boot-choice and recovery wording and is built only for the LilyGo T-Embed CC1101. The Hotspot Arcade host, service and runtime are ported from the same upstream T-Embed repository under GPL-3.0 and are built only for the LilyGo T-Embed CC1101; no Hotspot Arcade is built on the Cardputer boards.

Hotspot Arcade and M5UnitUnified are MIT, so their copyright notices must be
retained in any redistribution: the upstream Hotspot Arcade MIT licence stays at
`applications_user/hotspot_arcade/assets/LICENSE.hotspot-arcade` and
`components/hotspot_arcade_service/LICENSE.upstream`. The Dual Boot core and
recovery bootloader, the Dual Boot and Hotspot Arcade ports are GPL-3.0; the
upstream repository holds the authoritative licence text.

The Streaming app is a port of the Sor3nt v2.0.0 Streaming local playback under
GPL-3.0. Its H.264 video decoder is TinyH264 (GPL-3.0; the upstream licence text
is kept at `applications/main/streaming/lib/tinyh264/LICENSE`). The MP3 audio
decoder is the libhelix MP3 decoder reused from the old MP3 Player; its RealNetworks
licence files (`LICENSE.txt`, `RCSL.txt`, `RPSL.txt`) stay under
`applications/main/streaming/lib/helix/`.

The Web-Filesystem is a port of the Sor3nt v2.0.0 Web-Filesystem under GPL-3.0:
`applications/main/wlan_app/wlan_webfs.c` and `.h`, the WebFS scenes/view and the
browser UI at `sd_card_build/webfs/index.html`. Its raw lwIP HTTP server follows
this tree's own `applications/main/streaming/dlna_render.c` pattern.

The WiFi app's SMB Browser is a port of the Sor3nt v2.0.0 SMB network browser
under GPL-3.0. Its SMB2/3 client is libsmb2 by Ronnie Sahlberg and contributors
(LGPL-2.1; DCE/RPC portions BSD-2-Clause). The upstream licence notice and the
LGPL-2.1 text stay under `components/libsmb2/COPYING` and
`components/libsmb2/LICENCE-LGPL-2.1.txt`. libsmb2 is linked as a separate ESP-IDF
component, not relicensed.

---

## App authors

Credits as declared by each app's own manifest (`fap_author`), which is the project's
own record of authorship:

* **SkorP** — RFID detector (`nfc_rfid_detector`)
* **@gid9798 and @xMasterX** — SubGHz / related apps
* **@kala13x** — apps carrying that attribution
* **@MatthewKuKanich**, **@Willzvul**, **@Ka3u6y6a**, **@spheeere98**, **@Sil333033** — per their manifests
* **Alexander Kopachov (@akopachov)**, **Alex Stoyanov**, **Bob Matcuk**, **W0rthlessS0ul**, **cyanic**, **vh8t** — per their manifests

The desktop, lock menu, notification, momentum settings and animation systems derive
from the **Momentum** firmware lineage. Several apps are conventional ports of
community Flipper apps; where an app's manifest names an author, that author is the
credit.

---

## Bundled third-party libraries

| Library | Author | License |
|---|---|---|
| [ESP-IDF](https://github.com/espressif/esp-idf) | Espressif Systems | Apache-2.0 |
| [TinyUSB](https://github.com/hathach/tinyusb) | Ha Thach (tinyusb.org) | MIT — LICENSE vendored under `managed_components/espressif__tinyusb/` |
| [u8g2](https://github.com/olikraus/u8g2) | Oliver Kraus (olikraus@gmail.com) | BSD-2-Clause — Copyright (c) 2016 olikraus@gmail.com |
| [mbedTLS](https://github.com/Mbed-TLS/mbedtls) | The Mbed TLS Contributors | Apache-2.0 |
| [libsmb2](https://github.com/sahlberg/libsmb2) | Ronnie Sahlberg and contributors | **LGPL-2.1** (libsmb2; DCE/RPC portions BSD-2-Clause) — `COPYING` and `LICENCE-LGPL-2.1.txt` vendored under `components/libsmb2/` |
| [mJS](https://github.com/cesanta/mjs) | Cesanta Software | see upstream |
| [nanopb](https://github.com/nanopb/nanopb) | Petteri Aimonen | zlib-style — see upstream |
| [protobuf-c](https://github.com/protobuf-c/protobuf-c) | Dave Benson and contributors | BSD-2-Clause — see upstream |
| [heatshrink](https://github.com/atomicobject/heatshrink) | Atomic Object | ISC — see upstream |

Where a license file is not vendored into `components/`, the upstream repository is
the authoritative source and its copyright notice still applies.

---

## Note on this repository's license

The upstream Flipper Zero firmware is **GPL-3.0**, and this tree is a derivative of it,
so distributed binaries are subject to GPL-3.0: the corresponding source must be made
available.

**This repository currently has no top-level `LICENSE` file.** If you distribute builds,
add the GPL-3.0 text and keep the notices above intact — that is a requirement of the
upstream license, not a courtesy.

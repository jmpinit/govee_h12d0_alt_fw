# Third-party components

The project MIT license covers original project material. The components
below retain their upstream terms and notices. Build tools fetch or use
them locally.

| Component | Version or source | License and notices |
| --- | --- | --- |
| FreqChip FR30xx SDK, rev C Bluetooth patch, and `FR30xx.FLM` | [SDK mirror](https://gitee.com/qinyunti/fr3068-e-c-micropython), commit `abb73b6022a6583febdcbb0cc3f40d3728660950` | [MulanPSL-2.0](https://spdx.org/licenses/MulanPSL-2.0.html) at the SDK mirror root. This project treats the SDK’s bundled Bluetooth controller patches as covered by that license. The flash algorithm is a separate installation tool. Its redistribution terms have not been verified. |
| Arm CMSIS headers | Included in the FR30xx SDK | [Apache-2.0](https://github.com/ARM-software/CMSIS_5/blob/develop/LICENSE.txt) |
| Lua | [5.4.7](https://www.lua.org/ftp/) | [MIT](https://www.lua.org/license.html). Setup adjusts integer and float types in a local copy. The archive contains the versioned copyright notice. |
| Monocypher | [4.0.2](https://monocypher.org/download/) | BSD-2-Clause OR CC0-1.0, as specified in the archive's `LICENCE.md` |
| Arm GNU Toolchain and newlib | FR build toolchain, 13.3.Rel1 used during development | [GCC license](https://gcc.gnu.org/onlinedocs/gcc/Copying.html) with the [GCC Runtime Library Exception](https://www.gnu.org/licenses/gcc-exception-3.1.html) where applicable. [Newlib file-specific terms](https://sourceware.org/newlib/COPYING.NEWLIB). |
| PlatformIO Core | Build tool for netcop | [Apache-2.0](https://github.com/platformio/platformio-core/blob/develop/LICENSE) |
| LibreTiny | [1.14.0](https://github.com/libretiny-eu/libretiny/releases/tag/v1.14.0) | [MIT](https://github.com/libretiny-eu/libretiny#license) for LibreTiny itself. See its [package manifest](https://raw.githubusercontent.com/libretiny-eu/libretiny/v1.14.0/platform.json) for dependencies. |
| Realtek AmebaZ2 SDK, bootloader, and prebuilt libraries | [LibreTiny framework package](https://github.com/libretiny-eu/framework-realtek-ambz2), `v2022.11.17` | The package includes [Realtek’s 2019 disclaimer](https://github.com/libretiny-eu/framework-realtek-ambz2/blob/5f7b9378a7f226a46e3b13349844a3f5f07565aa/Realtek_Disclaimer-2019.pdf). Some HAL source files have Apache-2.0 headers. Redistribution rights for the prebuilt components have not been confirmed. |
| ArduinoCore-API | 2022.08.24, selected by LibreTiny | [LGPL-2.1 or later in the selected source headers](https://github.com/arduino/ArduinoCore-API#license-and-credits) |
| FreeRTOS and lwIP | 10.0.1 and 2.1.3-ambz2, selected by LibreTiny | [MIT for the upstream FreeRTOS kernel](https://github.com/FreeRTOS/FreeRTOS-Kernel) and [BSD-3-Clause for upstream lwIP](https://github.com/lwip-tcpip/lwip/blob/STABLE-2_1_3_RELEASE/COPYING). Check port and vendor file notices separately. |
| FlashDB and embedded printf | 1.2.0 and 6.1.0, selected by LibreTiny | [Apache-2.0 for upstream FlashDB](https://github.com/armink/FlashDB) and [MIT for upstream printf](https://github.com/eyalroz/printf#license) |
| LibreTiny FreeRTOS port and UF2 OTA library | [2026.02.04 port](https://github.com/libretiny-eu/library-freertos-port) and [5.0.0 UF2 OTA](https://github.com/libretiny-eu/library-uf2ota) | The Realtek FreeRTOS port includes MIT notices. The UF2 OTA package needs file-level review. |
| aiohttp | Python home app dependency | [Apache-2.0](https://github.com/aio-libs/aiohttp) |
| cryptography | Python CLI and home app dependency | [Apache-2.0 OR BSD-3-Clause](https://github.com/pyca/cryptography/blob/main/LICENSE) |
| Bleak | Python BLE transport dependency | [MIT](https://github.com/hbldh/bleak) |
| ltchiptool and pySerial | Wi-Fi image tooling and external programmer | [MIT](https://github.com/libretiny-eu/ltchiptool#license) (`ltchiptool` 4.15.0 in the verified build) and [BSD-3-Clause](https://github.com/pyserial/pyserial/blob/v3.5/LICENSE.txt) |
| Glasgow and Amaranth | Development tools referenced in the installation guide | [0BSD OR Apache-2.0](https://glasgow-embedded.org/en/) and [BSD-2-Clause](https://github.com/amaranth-lang/amaranth) |

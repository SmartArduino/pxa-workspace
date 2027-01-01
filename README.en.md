# PXA Workspace

[简体中文](README.md) · [Documentation](https://pxa.doit.am/docs/) · [Downloads](https://pxa.doit.am/docs/downloads/) · [ESPP4-A dev board](https://github.com/SmartArduino/ESPP4-A/blob/main/README_EN.md)

An ESP32 firmware workspace for PXA. Connect displays, touch, buttons, audio and storage to a common application system, then run PXA apps across board profiles and install or update them independently of firmware.

- **Board integration**: per-board drivers, configuration, partitions and dependencies behind a common build command.
- **App development**: a desktop simulator for UI and interaction, plus PXADB for device installation, logs and file transfer.
- **Product delivery**: board-specific system resources and factory presets, with app updates that do not require rebuilding firmware.

## Featured dev board: ESPP4-A

<p align="center"><a href="https://github.com/SmartArduino/ESPP4-A/blob/main/README_EN.md"><img src="docs/images/espp4-a-devkit.jpg" width="480" alt="ESPP4-A dev board with the ESP32-P4 module"></a></p>

**[ESPP4-A](https://github.com/SmartArduino/ESPP4-A/blob/main/README_EN.md)** is the dev board PXA focuses on. If you are new to PXA, start here: flash it from the browser, then use the desktop, the Store and its apps.

| Part | Details |
| --- | --- |
| Main chip | ESP32-P4, dual-core RISC-V, 16 MB flash, PSRAM |
| Wireless | 2.4 / 5 GHz Wi-Fi and BLE inside the module; Bluetooth gamepads supported |
| Display and touch | 4.96-inch 480×854 MIPI-DSI touch display |
| Camera and audio | GC4023 camera connector, on-board microphone, speaker connector |
| Storage and USB | TF card, two Type-C ports (debug UART and high-speed USB) |

- **Documentation and examples**: [SmartArduino/ESPP4-A](https://github.com/SmartArduino/ESPP4-A/blob/main/README_EN.md) has the schematic, pinout, peripheral examples and open-source projects for this board
- **Resource site**: [p4a.doit.am](https://p4a.doit.am/en/) has the wiring, tutorials, pin table, design files and other firmware for this board
- **Install PXA**: [web flasher](https://pxa.doit.am/en/flash/) · [firmware downloads](https://github.com/SmartArduino/pxa-workspace/releases/latest) · [board guide (Chinese)](firmware/boards/espp4-a/README.md)
- **Buy**: [Doiting store](https://www.doiting.com/product/esp32-p4-development-board-with-espp4-a-module-dual-core-risc-v-dual-band-wi-fi-6-bluetooth-5-4-mipi/) (international) · [Taobao](https://item.taobao.com/item.htm?id=1095988190697) (mainland China)

## On a real device

| Install an app | Switch games | Touch controls |
| :---: | :---: | :---: |
| <img src="docs/images/pxa-store-install-espp4-a.gif" width="240" alt="Installing Weather from the Store and granting network access"> | <img src="docs/images/pxa-app-switch-esp-mosaico.gif" width="240" alt="Leaving Jump Jump 3D, swiping through the desktop and launching Relic Run"> | <img src="docs/images/pxa-relic-run-esp-mosaico.gif" width="240" alt="Changing lanes and jumping over two logs in Relic Run"> |
| ESPP4-A · Sped up | ESP-Mosaico · Real time | ESP-Mosaico · Real time |

Weather asks for permission the first time it goes online. On [ESP-Mosaico](firmware/boards/esp-mosaico/README.md), you can return to the desktop from [Jump Jump 3D](https://app.doit.am/apps/jump-jump-3d) and launch [Relic Run](https://app.doit.am/apps/temple-runner) without reflashing the board. The demos show the Chinese UI. An English UI is also available.

Get started in three steps:

1. **Get a board**: we recommend the [ESPP4-A dev board](#featured-dev-board-espp4-a). Other [supported boards](#board-guides) work too.
2. **Flash from the browser**: connect the board over USB, open [pxa.doit.am/en/flash](https://pxa.doit.am/en/flash/), connect the device and choose an install mode.
3. **Install apps**: once the device is online, open the Store and install apps. To build your own, start with the [DevKit quick start](https://pxa.doit.am/docs/first-app/).

## Preview

| System desktop | System settings |
| :---: | :---: |
| <img src="docs/images/desktop.en.png" width="300" alt="PXA desktop showing installed applications"> | <img src="docs/images/settings.en.png" width="300" alt="PXA settings with network, appearance and language controls"> |

Captured from the real desktop simulator. Desktop apps are installed separately; device capabilities depend on the board implementation.

## Choose your starting point

| Your goal | Start here |
| --- | --- |
| Create an app | [DevKit quick start](https://pxa.doit.am/docs/first-app/); no firmware build required |
| Run or modify existing apps | [pxa-apps](https://github.com/SmartArduino/pxa-apps) |
| Add an app manager to an existing LVGL product | [Host SDK tutorial (Chinese)](docs/pxa-esp-host-sdk.zh-CN.md) · [Example project](host/esp-idf/examples/consumer/) |
| Port the PXA desktop to new hardware | [Board port guide](docs/adding-a-board.md) · [Step-by-step tutorial (Chinese)](docs/zh-CN/adding-a-board.md) |
| Build firmware for an existing board | [Build firmware](#build-firmware) |
| Change the runtime, system UI or SDK | [pxa-system](https://github.com/SmartArduino/pxa-system) |

## Build firmware

```sh
git clone --recurse-submodules https://github.com/SmartArduino/pxa-workspace.git
cd pxa-workspace
```

Prepare the ESP-IDF environment required by your board guide, then build from the repository root. For example:

```sh
tools/firmware.sh espp4-a build -DPXA_H264_DECODER=generic
```

ESP32-P4 and ESP32-S31 default to the separately installed `esp_openh264` decoder.
The option above selects the decoder built from source, so a fresh clone builds as is.
Run `tools/firmware.sh --help` for where to put the optional package.

The ESP-IDF build baselines are `v6.2-beta1` and `v6.3-dev` (`ec0340e8777`).
Both are prereleases. Pin the 6.2 tag for a new port.
Source the selected checkout’s `export.sh` in a fresh shell and use the same
build command. Configuration and build outputs are separate for each series
and board, for example `build/firmware/idf-6.2/espp4-a/`. The wrapper
serializes access to shared managed components. See [IDF selection and configuration](docs/adding-a-board.md#esp-idf-versions).

Follow its guide for first installation, system fonts, serial settings and subsequent firmware updates.

### Board guides

| Board ID | Device and display | Guide |
| --- | --- | --- |
| `espp4-a` | **Featured** · ESP32-P4, 480×854 DSI display, touch, camera, dual-band Wi-Fi and BLE | [ESPP4-A](firmware/boards/espp4-a/README.md) · [board repository](https://github.com/SmartArduino/ESPP4-A/blob/main/README_EN.md) |
| `doit-gamekit-2` | ESP32-S31, 320×240, touch and controller buttons | [GameKit V2.0](firmware/boards/doit-gamekit-2/README.md) |
| `esp-mosaico` | ESP32-S31, 480×480, touch and sensors | [ESP-Mosaico](firmware/boards/esp-mosaico/README.md) |
| `doit-esp32s31-devkit` | ESP32-S31, 480×854 RGB display | [DOIT S31 DevKit](firmware/boards/doit-esp32s31-devkit/README.md) |
| `sensecap-watcher` | ESP32-S3, 412×412 round display and rotary control | [SenseCAP Watcher](firmware/boards/sensecap-watcher/README.md) |
| `pai-touch` | ESP32-S3, 296×240, touch and audio | [Pai Touch](firmware/boards/pai-touch/README.md) |
| `epdiy-v7` | ESP32-S3, custom 40-pin e-paper wiring. The current driver is incompatible with the system license policy and required IDF version. | [EPDiy V7 limitations](firmware/boards/epdiy-v7/README.md) |
| `m5stack-tab5` | ESP32-P4, 720×1280 DSI display, ESP32-C6 Wi-Fi; not yet verified on hardware | [M5Stack Tab5](firmware/boards/m5stack-tab5/README.md) |
| `lilygo-t-deck` | ESP32-S3, 320×240, touch, keyboard and trackball; not yet verified on hardware | [LilyGo T-Deck](firmware/boards/lilygo-t-deck/README.md) |

See [firmware/boards](firmware/boards/) for additional integrations.

## Develop apps with the simulator and a device

Clone the app repository into the workspace's local directory and start in the simulator:

```sh
git clone https://github.com/SmartArduino/pxa-apps.git local/pxa-apps
tools/dev.sh sim pixel-dungeon --source-root local/pxa-apps
```

With PXA firmware already running on your device, install and launch an app directly:

```sh
tools/dev.sh device --board espp4-a pixel-dungeon --port /dev/ttyACM0
```

Use your actual serial port. Add `--watch` to rebuild and restart after changes. Run `tools/pxadb-gui.sh` for the desktop device manager; see [PXADB GUI](tools/pxadb-gui/README.md).

## Repository layout

```text
host/esp-idf/      Host, ports, manager, reference desktop entry and standalone example
host/simulator/    Product SDL simulator Host library and tests
firmware/          Official product entry, board configurations and hardware drivers
simulator/         Desktop display and input profiles
factory/           Board-specific factory presets
extensions/        Product extension services
tools/             Firmware, app, simulator and device tools
deps/pxa-system/   Pinned system submodule
local/             Local app checkout, overrides and generated output
```

## Further reading

- [ESP-IDF Host SDK guide (Chinese)](docs/pxa-esp-host-sdk.zh-CN.md) and [standalone example](host/esp-idf/examples/consumer/)

- [Workspace layout and workflow](docs/workspace-layout.md)
- [App packaging, installation and factory delivery](docs/pxa-app-delivery.md)
- [Simulator and display profiles](simulator/README.md)
- [Create a board](docs/adding-a-board.md) · [Existing LVGL product](host/esp-idf/examples/consumer/)
- [Cross-platform tools](tools/portable/README.en.md) · [Native Windows builds](tools/portable/windows/README.md)

For bugs or suggestions, use the [issue templates](https://github.com/SmartArduino/pxa-workspace/issues/new/choose) in Chinese or English. Include your board, firmware version and reproduction steps.

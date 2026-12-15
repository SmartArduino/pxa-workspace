# M5Stack Tab5

[简体中文](README.zh-CN.md)

Board ID `m5stack-tab5`: ESP32-P4 tablet with a 5-inch 720×1280 MIPI-DSI touch
display, an on-board ESP32-C6 for Wi-Fi, TF card, speaker, microphones and a
2S battery.

> **Not yet verified on hardware.** This port was written from M5Stack's
> published firmware sources and Espressif's `m5stack_tab5` board support
> package. It builds and passes the system licence checks, but it has not been
> run on a Tab5. If you try it, please open an issue at
> <https://github.com/SmartArduino/pxa-workspace/issues> with the serial log,
> whether it works or not.

## Which units

This build needs an ESP32-P4 of **chip revision v3.1 or later**, the units
M5Stack's sources call *Tab5X*. Earlier Tab5 units carry revision v1.x chips
and this image does not start on them. PXA's native app packages for the
ESP32-P4 are built for revision v3.2, so supporting the earlier units needs a
separate app target in the runtime and the Store, not only a board setting.
esptool prints the revision when it connects, and so does the boot log.

All three display populations are detected at start-up from the touch
controller that answers on I2C:

| Panel | Touch | Notes |
| --- | --- | --- |
| ILI9881C | GT911 at 0x14 or 0x5D | polled |
| ST7123 | in-cell, 0x55 | interrupt driven |
| ST7121 | in-cell, 0x55 | interrupt driven |

If no touch controller answers within about two seconds the port assumes
ST7123 and logs a warning.

## What the port covers

| Part | Support |
| --- | --- |
| Display | 720×1280 RGB565 over two DSI lanes, live rotation, the ESPP4-A display pipeline |
| Backlight | PWM on GPIO22 |
| Touch | Up to five independent contacts |
| Wi-Fi | ESP32-C6 through ESP-Hosted on SDIO slot 1 |
| TF card | SDMMC slot 0, four data lines, mounted at `/pxa/sdcard` |
| Speaker | ES8388 and the on-board amplifier, 16 kHz |
| Microphone | ES7210, first on-board microphone, 16 kHz |
| Battery | Percentage and charging state from the INA226 monitor; the charger is enabled at start-up |
| USB-C | Console, flashing and PXADB (USB Serial/JTAG) |

Not supported yet: Bluetooth, both cameras, the IMU, the RTC, the USB-A host
port, RS-485, switching the speaker off when headphones are plugged in, and
powering the tablet off from software.

### Wi-Fi and the ESP32-C6 firmware

The ESP32-C6 runs Espressif's ESP-Hosted co-processor firmware. This port
uses the ESP-Hosted 3.1 host. The firmware M5Stack ships on the ESP32-C6 is
older, so expect a version warning in the log. If Wi-Fi does not come up,
update the ESP32-C6 with the matching ESP-Hosted co-processor firmware as
described in the ESP-Hosted documentation. When the ESP32-C6 does not answer,
the tablet starts without Wi-Fi and logs
`ESP32-C6 not reachable over SDIO`.

## Build and install

Use ESP-IDF 6.1 or later with the RISC-V ESP32-P4 toolchain. The port was
built with ESP-IDF 6.3.

```sh
tools/firmware.sh m5stack-tab5 build
tools/firmware.sh m5stack-tab5 flash --port /dev/ttyACM0
tools/firmware.sh m5stack-tab5 monitor --port /dev/ttyACM0
```

If esptool cannot connect, put the tablet into download mode as described in
M5Stack's Tab5 documentation and flash again.

Flashing replaces the factory firmware. M5Stack provides that firmware for
restoring it.

The `factory` application partition is 7 MiB and `pxa_data` starts at
`0x710000`, using the remaining `0x8f0000` bytes. Flashing firmware leaves the
data partition untouched. A new unit needs the system fonts once:

```sh
tools/factory.sh image m5stack-tab5 --profile factory/profiles/generic.toml \
  --output local/artifacts/m5stack-tab5/factory/pxa_data.bin
```

Write the image at `0x710000`, then restart. Afterwards install `.pxa` apps
with PXADB or from the Store; the device target is `esp32-p4`.

## Options

`idf.py menuconfig` → *M5Stack Tab5*, or `-D` on the build command line.

| Option | Use |
| --- | --- |
| `PXA_TAB5_DENSITY_DPI` | UI scale, 320 by default; keep `simulator/profiles/m5stack-tab5.toml` at the same value |
| `PXA_TAB5_SD_CLOCK_KHZ` | TF card clock, 20 MHz by default; lower it if a card reports CRC errors |
| `PXA_TAB5_GT911_INT_DRIVE_LOW` | For ILI9881C units whose touch does not respond |
| `PXA_TAB5_EXT_5V`, `PXA_TAB5_USB_A_5V` | 5 V supply of the expansion headers and of the USB-A port at start-up |
| `PXA_TAB5_QUICK_CHARGE` | The charger's higher current step |

## Reporting a problem

Attach the serial log from power-on and say which panel your unit has, if you
know. The lines tagged `tab5_power`, `tab5_panel`, `m5stack_tab5` and
`tab5_audio` show the detected panel, the touch controller, the ESP32-C6 link
and the TF card.

## Sources

Pin assignments, the IO expander sequence and the power rails follow
M5Stack's Tab5 user demo and M5Unified/M5GFX. Display timings and the panel
initialisation tables in `src/vendor/esp-bsp/` come from Espressif's
`esp-bsp` (Apache-2.0); see the `NOTICE` there.

# LilyGo T-Deck

[简体中文](README.zh-CN.md)

Board ID `lilygo-t-deck`: ESP32-S3 (16 MB flash, 8 MB PSRAM) handheld with a
2.8-inch 320×240 display, QWERTY keyboard, trackball, speaker and TF card.
The same firmware covers the T-Deck and the T-Deck Plus.

> **Not yet verified on hardware.** This port was written from LilyGo's
> published pin map and the component datasheets. It builds and passes the
> system licence checks, but it has not been run on a T-Deck. If you try it,
> please open an issue at <https://github.com/SmartArduino/pxa-workspace/issues>
> with the serial log, whether it works or not.

## What the port covers

| Part | Support |
| --- | --- |
| Display | ST7789, 320×240, SPI at 40 MHz |
| Backlight | 16 brightness steps through the pulse-count dimmer |
| Touch | GT911, polled; both of its I2C addresses are probed |
| Keyboard | Text entry into the focused field; see the key map below |
| Trackball | Focus navigation; the click confirms |
| Speaker | I2S amplifier, 48 kHz |
| TF card | SPI mode on the display bus, mounted at `/pxa/sdcard` |
| Battery | Percentage from the ADC divider |
| Wi-Fi | ESP32-S3 radio |
| USB-C | Console, flashing and PXADB (USB Serial/JTAG) |

Not supported yet: the microphone, the LoRa radio (its chip select is held
inactive so that it stays off the shared SPI bus) and the T-Deck Plus GPS.

## Keys

The keyboard reports key presses only, without releases, so held keys do not
repeat.

| Input | Action |
| --- | --- |
| Any printable key, Enter, Backspace | Edits the focused text field |
| Backspace outside a text field | Back |
| Alt + C | Home |
| Trackball roll | Up / Down / Left / Right |
| Trackball click | A (confirm); it can be held |
| W A S D | Up / Left / Down / Right for games |
| K, J, I, U | A, B, X, Y |
| Q, E | L, R |
| Enter, Space | Start, Select in games; confirm in the system UI |

## Build and install

Use ESP-IDF 6.2 or later with the Xtensa ESP32-S3 toolchain.

```sh
tools/firmware.sh lilygo-t-deck build
tools/firmware.sh lilygo-t-deck flash --port /dev/ttyACM0
tools/firmware.sh lilygo-t-deck monitor --port /dev/ttyACM0
```

If the serial port does not respond, hold the trackball down while pressing
reset: the trackball click is the ESP32-S3 boot button.

The application partition is 0x6f0000 bytes and `pxa_data` (at 0x700000) uses the rest of
the 16 MB flash. Flashing firmware leaves the data partition untouched. A new
unit needs the system fonts once:

```sh
tools/factory.sh image lilygo-t-deck --profile factory/profiles/generic.toml \
  --output local/artifacts/lilygo-t-deck/factory/pxa_data.bin
```

Write the image at 0x700000, then
restart. Afterwards install `.pxa` apps with PXADB or from the Store; the
device target is `esp32-s3`.

## Options

`idf.py menuconfig` → *LilyGo T-Deck*, or `-D` on the build command line.

| Option | Use |
| --- | --- |
| `PXA_TDECK_TOUCH` | Disable for units sold without the touch panel |
| `PXA_TDECK_LCD_FLIP_180`, `PXA_TDECK_LCD_INVERT`, `PXA_TDECK_LCD_BGR` | Panel orientation and colour order, if the picture is upside down, inverted or has red and blue swapped |
| `PXA_TDECK_LCD_GAMMA_CURVE` | Alternative gamma curve for T-Deck Plus panels that look washed out |
| `PXA_TDECK_LCD_X_GAP`, `PXA_TDECK_LCD_Y_GAP` | Shift the picture if it is offset |
| `PXA_TDECK_LCD_CLOCK_HZ`, `PXA_TDECK_SD_CLOCK_KHZ` | Lower these if the picture or the card is unreliable |
| `PXA_TDECK_TRACKBALL_STEP_EDGES` | Trackball sensitivity |
| `PXA_TDECK_BATTERY_*` | Divider values and calibration for the battery reading |
| `PXA_TDECK_DENSITY_DPI` | UI scale; keep `simulator/profiles/lilygo-t-deck.toml` at the same value |

## Reporting a problem

Attach the serial log from power-on. The lines tagged `lilygo_t_deck` and `tdeck_*` say
which touch address answered, whether the keyboard and the TF card were found
and when the first frame was shown.

# ESP32-S31-Korvo-1

This ESP-IDF 6.2 board profile targets the RISC-V `esp32s31`. It configures
the Korvo-1 800x480 RGB565 triple framebuffer, GT1151 touch over I2C0 and
the ES8389 speaker codec over I2S0. It enables VSYNC-synchronized direct
triple-buffer scanout, LVGL software rendering, Wi-Fi and volume controls.
The measured active display area is 9.5 x 5.5 cm. Its diagonal pixel density
is approximately 216 DPI; both the board and simulator publish this density
to the system UI and PXA apps (1.35 pixels per 160-DPI reference unit).
Display setup holds the LVGL port lock until a dark, built-in-font
`PXA / Starting...` screen is installed. The first frame is presented before
touch, audio, Wi-Fi and storage initialization. System UI creation removes
the boot content and explicitly refreshes the display. Early console markers
`Boot frame visible` and `Startup ... ready` report milliseconds since boot.
This panel has no backlight control; software cannot hide panel behavior
before LCD initialization.
## System UI bitmap font

The reference system UI otherwise renders its fixed strings with FreeType from
the factory `noto_sans_cjk_common.ttf`. On this board each first-time glyph
load reads the font file through littlefs and takes about 19 ms, which made
CJK labels dominate scrolling even after the glyph was measured once.
`host/esp-idf/components/pxa_product/fonts/system_ui_glyphs_korvo.bin` therefore
embeds 4-bit bitmaps for the settings, input-method, theme and launcher strings
at the six reference typography sizes (13, 15, 17, 22, 26 and 30 px). Text at
those sizes no longer touches FreeType; glyphs outside the embedded set fall
back to the TTF face. The loader verifies the factory font size and checksum
before applying the bitmaps, so a different factory font keeps using FreeType.

Regenerate after changing system UI strings:

```sh
cc -O2 -o /tmp/raster_system_ui tools/fonts/raster_system_ui.c \
  $(pkg-config --cflags --libs freetype2)
python3 tools/fonts/build_system_ui_bitmap.py /tmp/raster_system_ui \
  --board esp32s31-korvo-1
```

The generator writes `system_ui_font_data_korvo.inc` and
`system_ui_glyphs_korvo.bin` into `host/esp-idf/components/pxa_product/fonts/`,
drops characters the factory face does not contain, and appends the OFL
notices to the bitmap payload.

The DAC uses three 320-frame I2S DMA blocks at 16 kHz, paced by the device;
microphone capture uses the ES8389 ADC and is opened on demand through the
standard Audio service (16 kHz mono Opus). The RX DMA and encoder are separate
from playback; PCM reads run on the capture worker. Audio diagnostics report actual
nonzero DMA completions and the first PCM-to-DMA-block completion interval.
That interval excludes Guest dispatch and is not an acoustic latency measurement.
Performance builds use O3 for the portable rasterizer. The measured 314-byte
depth/texture span kernel is placed in IRAM through an IDF linker fragment;
other boards default to mapped code. Set `-DPXA_RASTER_SPAN_IRAM=OFF` in
`idf.py` to compare placement.
GT1151 contacts are exposed as five independent LVGL pointer devices, so PXA
apps and games receive stable `pointer_id` values for simultaneous touches.
The poller checks the GT1x data-ready bit before using the GT1151 driver for
report reads, checksums and acknowledgements. An empty, unready mailbox keeps
the previous contacts and is never acknowledged; a ready zero-contact report
releases immediately. Only communication errors use the bounded 150 ms timeout,
measured from the last healthy read, including polls without a new report.
Touch I2C uses the official board profile's 400 kHz rate and a 20 ms transaction
timeout. Pointer callbacks share a snapshot; the next poll window starts after
the transfer finishes so a slow read does not immediately cause another read.
Controller report reordering keeps existing pointer IDs stable; duplicate IDs
are ignored. Out-of-bounds coordinates preserve a known contact's last valid
position instead of generating a false release. The state uses fixed storage.
Run `bash firmware/boards/esp32s31-korvo-1/tests/test_host.sh` for ASan/UBSan
checks covering touch state, camera buffers and RGB frame damage. To capture
physical touch edges, build with `-DPXA_KORVO_TOUCH_TRACE=ON`; it records report
counts, idle polls, errors, read
timing and physical pointer edges. It is off by default and excludes injected
input.
Build it with:

```sh
tools/firmware.sh esp32s31-korvo-1 build
```

Use `/dev/ttyUSB0` to flash or monitor the connected board.
The LVGL task runs on Core 1 at priority 4. With the pinned LVGL 9.6 and one
software renderer, it draws each task directly and retains the LVGL FreeRTOS
locks. Its stack uses internal DMA-capable DRAM so PIE can save its context.
Set `-DPXA_KORVO_INLINE_DRAW=OFF` to compare the upstream software draw worker.
A different renderer source revision or a multi-worker configuration also uses
the upstream workers. The PXA Guest runtime runs at priority 3 and physical
audio runs at priority 6.
LVGL uses the monotonic ESP timer clock for animation and input timestamps.
The three RGB scanout buffers track pending updates independently. Before a
refresh, LVGL repairs stale tiles in the buffer it will draw into and skips
tiles covered by the new redraw. The RGB driver queues that buffer directly and
writes back the modified rows. Guest Surface composition can also update pixels
outside LVGL's redraw and uses full-frame writeback.
The renderer uses PIE acceleration for RGB565 fills and straight ARGB8888
blending. Large opaque fills of contiguous, cache-aligned PSRAM rows can use PPA.
Set `-DPXA_KORVO_LVGL_PIE=OFF` to disable the board's ARGB8888 accelerator or
turn off `CONFIG_PXA_RENDER_ACCEL` for the shared fill acceleration. For an
existing board sdkconfig, set
`CONFIG_LV_DRAW_SW_DRAW_UNIT_CNT=1`, `CONFIG_LV_DRAW_THREAD_PRIO=4` and
`CONFIG_PXA_RUNTIME_TASK_PRIORITY=3`.

The board uses 80 MHz dual-I/O flash for firmware and the internal LittleFS
volume. A mount failure on a populated volume leaves its contents intact.
An erased factory partition can be initialized on first boot.

The OpenH264 configuration enables `CONFIG_PXA_KORVO_PSRAM_UI`. It puts
LVGL, the UI and guest presentation code on the PSRAM bus along with
read-only font data. Boot assets and most other firmware instructions
remain in flash. The linker checks the boundary between the read-only
mapping and the writable PSRAM heap. Review the board linker layout when
upgrading ESP-IDF.

The board profile uses dual-I/O flash reads. During startup the firmware
reads the factory image descriptor through the flash driver and compares
its ELF hash with the running image before initializing NVS. A mismatch
stops startup. A LittleFS mount error preserves an existing data partition.
Automatic initialization is limited to a fully erased partition.

## Video playback

The ES8389 supports the Host encoded AAC queue in addition to PCM output.
The S31 OpenH264 profile uses the balanced archive in MAX_SPEED mode. A
640×360 frame fits the 800×480 panel at 5/4 scale with 15 rows above and
below it. With a padded fullscreen Surface and no opaque controls, the
presenter can convert YUV420 to RGB565 and scale directly into the next
panel framebuffer with PPA. For an unpadded Surface or visible controls,
the decoder converts strips into the existing RGB buffer. A single retained
decoder picture leaves room for the stream's reference frames. Video controls blend
from their existing alpha data without allocating a panel-sized ARGB cache.
Opaque controls and system dialogs retain their clipping. HTTPS transfers use external
RAM for TLS. A media byte-range request can reuse a connection to the same
origin under the Host's existing header and ownership checks.

The board reports completed system UI frames to PXADB. Run
`tests/measure_lvgl.py` with `--frames-only` for a normal build. Omit this
flag on a `-DPXA_KORVO_LVGL_DIAGNOSTICS=ON` build to require CPU samples too.
PXADB uses 2000000 baud. Check the generated console configuration when
diagnosing early boot: ESP-IDF's default UART choice forces 115200 baud even
if the defaults request 2000000; PXADB switches the UART after initialization.
To update firmware while preserving installed
apps, fonts and data:

```sh
tools/firmware.sh esp32s31-korvo-1 app-flash --port /dev/ttyUSB0 --baud 2000000
```

Create the factory `pxa_data` image with the CJK system font included:

```sh
tools/pxa/build_partition_image.sh --include-system-font \
  --output out/pxa-partitions/esp32s31-korvo-1/pxa_data-fonts.bin \
  esp32s31-korvo-1
```

The image is flashed to the `pxa_data` partition at `0x700000`. SET and MODE share the calibrated ADC input on GPIO42 with the volume keys.

| Key | Short press | Hold for at least 0.7 seconds and release |
| --- | --- | --- |
| SET | Go back one step | No action |
| MODE | Return to the launcher | Open or close recent tasks |

SET and MODE act on release. Neither key changes the Wi-Fi connection.
VOL− and VOL+ control the active app if it captures volume keys. Otherwise,
they adjust the system volume.
The LCD subboard has no routed backlight PWM, so brightness is
intentionally reported as unsupported.

For on-device Wi-Fi setup, open **Settings → Wi-Fi**, select a scanned
network, and enter its password using the on-screen keyboard. Use **Scan again**
to refresh the list. Opening the picker or refreshing it puts the radio in station mode.
After Wi-Fi obtains an IP address, the board synchronizes its system clock
with `pool.ntp.org`. A later reconnection starts synchronization again; the
ESP-IDF SNTP service also refreshes the clock periodically while connected.

## SD card and firmware layout

The microSD slot uses SDMMC slot 0, 4-bit at 20 MHz: D0..D3=GPIO20..23,
CLK=GPIO24, CMD=GPIO25 and active-low SD enable=GPIO39. The mappings and power
polarity follow the [official BSP](https://github.com/espressif/esp-bsp/tree/67f41a169401d1f23e827188dd08fb351cb0febe/bsp/esp32_s31_korvo_1).
A FAT card present at boot mounts at `/pxa/sdcard`, exposed as `/sdcard` in
Files/PXADB and as a removable volume through the standard Storage/FS services.
UTF-8 long names are enabled. Missing or invalid media never triggers formatting
and does not prevent startup. Insert/remove cards with the device powered off;
automatic hotplug mount/unmount is not implemented.

The application partition now ends at `0x700000` (size `0x6F0000`); `pxa_data`
occupies the remaining 9 MiB. The former 4 MiB application partition cannot hold
the expanded system. App-only upgrades are valid only with the matching new
partition table. Existing PXA installations using `pxa_data=0x410000` need an
explicit backup/migration before full flashing; never flash the larger app over
that old data partition. For a non-PXA installation, initial full flashing
replaces its original partitions.

This board has no battery gauge or IMU. Camera and peripheral features use the
negotiated workspace pxa-ext service; do not claim them as standard Sensor data.

## Camera

The OV3660 uses the IDF CAM/DVP controller: D0..D7=GPIO46..53, PCLK=54,
XCLK=55, VSYNC=56 and HREF=57. SCCB shares board I²C0 (SDA0/SCL1).
The CAM peripheral supplies 20 MHz XCLK before detection; the sensor driver
does not configure a second LEDC clock. Initialization uses the Apache-2.0
`esp_cam_sensor` 2.6.0 / `esp_sccb_intf` 1.0.0 components directly.
After each JPEG format change, the board restores neutral brightness, contrast
and saturation, automatic white balance and the driver's AE target (-2).
The vendor QVGA/VGA tables otherwise apply brightness +2, saturation -2 and
contrast +3. JPEG uses sensor quality 34 (quantization scale 7). These are sensor
ISP settings applied once per session, without per-frame software color filters.

`org.doit.peripherals` 0.7 exposes the read-only `camera.jpeg` port. Request its
exact permission scope and select a Host profile in STREAM mode. Profile 1 is
320×240 JPEG (default), and profile 2 is 640×480 JPEG when
`CONFIG_CAMERA_OV3660_DVP_JPEG_640X480_25FPS` is enabled. Both use the sensor's
hardware JPEG encoder. A worker owns setup,
capture and teardown; aligned double DMA buffers preserve the first complete
image while stopping the controller. The driver waits at most three seconds
per capture. Shared budget allocation failures, sensor detection failures and
capture deadlines are reported to the application. Closing/backgrounding or
revoking permission releases the physical session after in-flight work ends.

Native preview decodes the captured JPEG into a bounded immutable RGB565 Core
image, up to 320×320 pixels. JPEG reads overlap preview preparation, and video
preview reuses the captured frame. The `local/pxa-apps/camera` application opens
preview automatically and provides profile switching, photos, MJPEG/Opus MKV
recording and a photo/video album. Fixed buffers stream into private storage,
and frame timestamps preserve capture timing. Recording length depends on
available storage. The audio capture queue absorbs bounded storage stalls.

See `extensions/peripherals/examples/camera` for permission, frame reading and
atomic private-file saving. Firmware does not assume every attached camera or
board revision is functional, and never programs eFuses to enable capture.

## RGB indicator

The Korvo-1 keeps the on-board WS2812B off. The second-stage bootloader
drives GPIO37 low at entry and sends a black GRB frame before loading the
application. Board startup repeats the clear before initializing the display,
then holds the GPIO low. No application RGB port is registered on this board.

Install the matching bootloader and application for early blanking. An
app-only update still clears the LED at board startup. The LED has a separate
5 V supply and pull-ups on its data path. Firmware cannot control the pin
during power ramp or before the bootloader runs.

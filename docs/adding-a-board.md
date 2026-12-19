# Adding A Board

[简体中文](zh-CN/adding-a-board.md)

Choose `existing-lvgl` for an existing BSP, `spi-lcd`, `rgb-lcd` or `mipi-dsi` for a managed panel, `minimal` for a board startup function, or `custom` for a dedicated display path. See the [board tutorials in Chinese](zh-CN/boards/README.md). Run these commands from the workspace root.

```sh
tools/board.sh list
tools/board.sh new my-board --target esp32s3 --template spi-lcd --reference pai-touch
tools/board.sh check my-board
```

The first check should fail. The reference is a link only. Complete `board-port.json`, `src/hardware.cc`, `sdkconfig.defaults` and `partitions.csv`. Verify pins, power, flash layout and the drivers before removing `PXA_BOARD_BRINGUP_REQUIRED`. Use `--layout blank-16m` only when creating a port for an empty 16 MiB device without OTA. Use `inspect` to see available resource profiles and host tests.

```sh
tools/board.sh check my-board
tools/firmware.sh my-board build
tools/board.sh check my-board --build-dir build/firmware/idf-6.2/my-board
```

Replace the IDF series in the path as needed. The agent's `board init` and `board check` commands use the same workspace tools and also track the board's change scope.

For manual setup, create the board directory with `CMakeLists.txt`,
`idf_component.yml`, `src/` and the board configuration. Add `include/` only
when the board exports headers.

Add `board.cmake` with `set(PXA_BOARD_TARGET "...")` and
`set(PXA_BOARD_COMPONENT "...")`. `PXA_BOARD_COMPONENT` is the ESP-IDF
component that defines `pxa_board_selected()`; it is usually the board directory name.
The top-level project reads this metadata before ESP-IDF component discovery,
so the selected board, toolchain and dependency solver always use the same
target.

Put packages common to every board in `host/esp-idf/components/pxa_product/idf_component.yml`. Put display,
touch, codec, cellular, power and other physical-board packages only in
`firmware/boards/<id>/idf_component.yml`. ESP-IDF processes manifests for the selected
component, so an unselected board does not enter the dependency graph. Keep
the generated `firmware/boards/<board>/idf-<major.minor>.lock` in version control; never edit it
manually.

Required callbacks are `initialize`, `display` and `display_profile`. The
system can start on a display-only board. Add `set_level`,
`set_network_enabled`, `system_ready` and diagnostics only when the hardware
supports them.

Keep high-rate rendering in the board. For example, a board-specific presenter
may acquire a PXA surface and submit it to SPI DMA directly. Do not copy frames
through `pxa_board_port_t` or route individual pixels, audio samples or DMA
chunks through generic callbacks.

Use `PRIV_REQUIRES pxa_product pxa_board_common` in the board component.
Include `<pxa_board_common/selected.h>` and return the static descriptor from
`extern "C" const pxa_board_port_t* pxa_board_selected(void)`. Set its
`struct_size` to `sizeof(pxa_board_port_t)`. The product calls
`pxa_product_start(&profile, pxa_board_selected())` once. A profile using
a shared BSP selects its component in `board.cmake`.

An existing LVGL product can use [the embedded manager](../host/esp-idf/examples/consumer/)
without creating a board profile.

Define a data/littlefs entry in the board's `partitions.csv`, then set its
matching `CONFIG_PXA_STORAGE_PARTITION_LABEL` and an absolute
`CONFIG_PXA_MOUNT_POINT` in the board `sdkconfig.defaults`. These are board
properties, not fixed `assets` names. Select a product-owned
`CONFIG_PXA_BUILTIN_PACKAGE_ROOT` for optional factory Packages. Firmware
builds never create or flash this partition; see
[PXA App Delivery](pxa-app-delivery.md) for pxadb development delivery and
factory image generation. Add a matching `simulator/profiles/<id>.toml` only
for display and input semantics; it must not copy board drivers.

The [system clock](../host/esp-idf/components/pxa_system_clock/README.md) keeps
time and restores it at boot. Call `pxa_system_clock_update_status()` for initial
and periodic status updates. Call `pxa_system_clock_save()` before removing
power, disabling RTC buses or entering deep sleep. Software restarts save
automatically. Register UTC callbacks with `pxa_system_clock_set_source()`
during initialization to use a hardware RTC or companion processor.

## ESP-IDF versions

The two build lines use `v6.2-beta1` and the 6.3 development revision
`ec0340e8777`. Use separate IDF checkouts. Review the I²C source and the
provenance, licenses and hashes of prebuilt libraries when changing revisions.
The build patches a local copy of the reviewed driver in the build directory.

Load one checkout in a fresh shell. For example, with 6.2 run the following.

```sh
source "$HOME/esp/esp-idf/esp-idf-v6.2-beta1/export.sh"
tools/firmware.sh pai-touch build
```

For 6.3, load its `export.sh` in another shell and run the same build command.
The wrapper uses `ESP_IDF_VERSION` to separate build trees by series and board.
CMake selects the board lock from the active IDF's major and minor versions.
Each tree has its own `sdkconfig`. Reapply custom settings from the previous
`firmware/sdkconfig.<board>` in board defaults or with
`tools/firmware.sh <board> menuconfig`. The old file is left untouched.
When overriding `PXA_FIRMWARE_BUILD_ROOT`, use a separate root for each series.

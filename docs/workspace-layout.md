# Workspace Layout

[简体中文](zh-CN/workspace-layout.md)

The workspace groups code by responsibility.

| Path | Owns | Does not own |
| --- | --- | --- |
| `host/esp-idf/` | ESP Host, ports, product services, PXADB, examples and tests | Physical device initialization |
| `deps/pxa-system/` | Portable system, runtimes, renderers, reference UI and their IDF registration | Board drivers and product storage policy |
| `firmware/` | Official product entry, board profiles and device drivers | PXA App source and factory image creation |
| `factory/` | Versioned per-board factory selection and static base content | Developer-specific source paths |
| `host/simulator/` | SDL Host target and integration tests | Product UI and fonts |
| `simulator/` | Desktop display and input profiles | ESP-IDF drivers, DMA and physical peripherals |
| `local/` | Private App catalog, temporary factory overlays and local artifacts | Any tracked product policy |

Keep validation reports, benchmarks, logs, screenshots and experimental data in
ignored `local/artifacts/<topic>/<YYYYMMDD-HHMMSS>/`, including Markdown summaries.
`docs/` holds maintained architecture, interface and usage documentation and
release notes. Reports enter version control only at the user's explicit request.

## Host Tests

Tests live beside the code they cover, in `tests/` directories or as `test_*` files in
`tools/`. Run everything that needs no board, simulator build or firmware build on Linux:

```sh
tools/run_host_tests.py                 # everything available
tools/run_host_tests.py pxadb tools/    # only paths containing either text
tools/run_host_tests.py --list          # show what would run, and why the rest is skipped
```

New `test_*.py`, `test_*.sh` and `*_test.py` files are found by name. Tests that lack an
optional tool or library are skipped with the reason; `--strict` turns that into a failure.
Some tests compile sources from `firmware/managed_components/`. A firmware build creates it;
without ESP-IDF, `tools/fetch_test_components.py` downloads the locked versions they need.
GitHub Actions runs the same command for pushes to `master` and for pull requests
([workflow](../.github/workflows/host-tests.yml), which also lists the packages to install).

## Shared Host

Use `pxa_embed` for an existing LVGL product and `pxa_product` for a board running the
reference desktop. Both use `host/esp-idf/components.json`. The ESP Host, storage, bridge,
optional services and product entry live in `host/esp-idf/components/`. Shared hardware
helpers and board-only backends live in `firmware/components/`. Register System components under
`deps/pxa-system/platforms/esp-idf/components/` and select the appropriate inventory group.
See the [consumer example](../host/esp-idf/examples/consumer/).

## Board Work

Use `tools/board.sh` to create, inspect, test or benchmark a port. The
[board templates](../firmware/templates/) share the
[reference UI defaults](../firmware/sdkconfig.reference-ui.defaults). Specialized
device measurements and verification commands live in [tools/device](../tools/device/).
Run each script with `--help` before using it on a device.

Place a board in `firmware/boards/<id>/`. Its component owns drivers,
`idf_component.yml`, `sdkconfig.defaults`, `partitions.csv` and the
`pxa_board_port_t` implementation. Use the wrapper so every board gets a
separate build directory:

```sh
tools/firmware.sh pai-touch build
tools/firmware.sh pai-touch flash --port /dev/ttyACM0 --baud 406800
tools/firmware.sh pai-touch monitor --port /dev/ttyACM0 --baud 115200
```

Do not put board-specific drivers in generic PXA components. Existing products
can keep their original structure and add a local adapter beside the board code.

Declare the chip target in `firmware/boards/<board>/board.cmake`, for example:

```cmake
set(PXA_BOARD_TARGET "esp32s31")
set(PXA_BOARD_COMPONENT "my-board")
```

Firmware, `tools/dev.sh device`, `tools/app.sh` and the package wrapper read this
metadata. New boards using a supported AOT architecture require no board-name
mapping in these tools. App builds accept an explicit `--target` override;
missing declarations or unsupported native package targets fail with an error.

## App Work

PXA App sources normally live outside this workspace, often in separate App
repositories. Map an App ID to the parent source root in ignored
`local/apps.toml`, then package it without involving ESP-IDF:

```sh
tools/app.sh build pai-touch-diagnostics --board pai-touch
```

The generated `.pxa` is the artifact for pxadb installation. It is not a
firmware dependency and is never included by a normal firmware build.

## Factory Work

`factory/profiles/<board>.toml` is the reproducible, tracked list of Apps and
base content for one board. Source locations remain local. Temporary or private
Apps belong in an ignored overlay passed to `tools/factory.sh image`. A factory
image replaces the full PXA storage partition; use pxadb for normal App cycles.

## Simulator Work

Use `tools/simulator.sh` for standard UI layout, mouse/touch input and
display-profile validation. It uses `generic` by default; select a workspace
profile with `--profile`. It runs the imported desktop simulator with an
optional external App manifest catalog:

```sh
tools/simulator.sh --profile pai-touch --app-root /work/pxa-apps
```

This is deliberately not a hardware emulator. Verify display-controller setup,
DMA, touch IC behavior, audio and power on firmware and the selected board.
For real Guest execution, build an independent desktop package with
`tools/app.sh build <app-id> --target simulator`. Run its unpacked signed
directory through `tools/simulator.sh product --package <directory>`, or use
the persistent local PXADB loop:

```sh
tools/simulator.sh service start --profile pai-touch
pxadb package install local/app-output/pai-touch/pxa-<app-id>.pxa --simulator pai-touch
tools/simulator.sh product --profile pai-touch --installed pxa-<app-id>
```

Installed state lives in ignored `local/simulator/<profile>/`; see
[Simulator](../simulator/README.md).

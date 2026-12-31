# PXADB

PXADB is the workspace-local host client for the firmware PXADB native USB
(Serial/JTAG or TinyUSB CDC) and UART service. It installs independently built PXA containers without
rebuilding or flashing firmware.

```sh
python3 -m pip install -e tools/pxadb

# Install one independently built PXA App.
pxadb package install local/app-output/pai-touch/pxa-example.pxa \
  --port /dev/ttyACM0

# Inspect the installed package catalog.
pxadb package list --port /dev/ttyACM0

# Launch or stop an installed App without navigating the launcher.
pxadb package run pxa-example --port /dev/ttyACM0
pxadb package stop pxa-example --port /dev/ttyACM0
```

The client stages a local `.pxa` into the firmware inbox, asks the firmware to
verify its signature and inventory, then commits it through the normal package
transaction. Passing `--yes` permits a non-interactive replacement. `--port`
is optional when exactly one PXADB USB device can be identified.
The deployment ID comes from the signed package manifest, so a renamed `.pxa`
file still installs under the correct App ID. An explicit `--identity` must
match that manifest ID; a mismatch is rejected before upload.

Python callers can borrow an existing `PxaDbClient` using
`command_package_install(arguments, connection=client, quiet=True)`. The caller
owns and closes that connection. `open_client(port, timeout, baudrate=2000000)`
selects a serial rate without changing process-wide environment variables.
On Linux, UART sessions deassert DTR and RTS together during opening, avoiding
the intermediate reset pulse on ESP automatic download circuits such as GameKit.
Use one connection for installation and subsequent activation/state queries on
UART bridges whose reset circuitry reacts to opening the port. A stale mount
epoch from a previous connection is not an installation selector; refresh the
volumes or select `internal`/`sd` on the current connection.
UART connections with request timeouts of at least one second allow an extra
ten seconds for the initial HELLO after an adapter-induced reset. Subsequent
request deadlines stay unchanged; sub-second discovery probes keep their short
budget. Use an explicit longer timeout for products with slower startup.

Boards can expose native USB and UART simultaneously with
`CONFIG_PXADB_UART_SECONDARY=y` while retaining a native USB primary transport.
Each endpoint has an independent connection, parser, upload state, log
subscription and system-write unlock. `HELLO` reports the current `transport`,
the UART rate when applicable, and `transport_sessions`. Select either physical
port with `--port`; two ports can belong to the same device, identified by the
same serial/MAC. Custom boards must reserve and configure the UART pins first.
ESPP4-A uses 2000000 on its CH340X UART; GameKit 2 uses 2000000 on its CH343 UART.
Pass `--baud 2000000` for these UART endpoints. Older ESPP4-A builds may use
115200; custom firmware can select another rate by configuring both PXADB
and the shared console to match.
Native USB line coding does not determine USB throughput.

Device operations use one control task. An unfinished command or upload frame
on one endpoint does not stop the other endpoint's parser; a long-running
command still delays both. Package staging holds a device-wide mutation lease
until install, publish, cancellation or timeout. Conflicting writes return
`transport_busy`; wait for the owner to finish or cancel through that owner's
connection. A second connection's `HELLO`, `BYE` or `FSABORT` cannot cancel the
owner's upload. Synthetic input likewise has one owner until released or
cancelled; a competing controller receives `input_session_busy`. Real device
input retains priority. See the [firmware session contract](../../docs/pxadb2.md#firmware-usb-and-uart-sessions).

New firmware advertises `package_receive=1` and `package_directory_adopt=1`
in `INFO`. CLI/GUI installation uploads into an invisible receiving candidate,
then verifies and deploys on the same connection. Directory packages are moved
into the recoverable installation transaction without copying every file again.
Successful and failed installs remove their staging source. Cancellation and
graceful disconnect remove partial uploads; abrupt disconnects are cleaned on
reconnection, the 30-second idle timeout, or reboot. Explicit `package stage`
retains a fully verified source until installed or removed. See
[receive lifetime and storage](../../docs/pxadb2.md#firmware-receive-lifetime-and-storage).

Streamable PXA 0.2 containers can be received and expanded directly on a selected
installation volume, then committed by renaming the verified directory:

```sh
pxadb volumes --port /dev/ttyACM0
pxadb package install app.pxa --volume sd --via auto --yes --port /dev/ttyACM0
```

`--volume` accepts `sd`, `internal`, or a listed mount epoch. With `--via auto`,
native USB devices use their existing USB connection and negotiated binary mode;
USB-to-UART devices attempt LAN, then fall back to the cable after cleanup.
Use `--via wifi` to require LAN, `--via usb` to require native USB, or
`--via serial` to use the selected cable. A USB-to-UART bridge cannot be changed
into native USB by software. These choices do not change USB descriptors or
expose the device filesystem as a USB disk. The host
serves only this file to the device's IP on a random, short-lived URL. All
signature and content checks remain mandatory. Runtime accesses ordinary files,
so this adds no decompression to app launch or resource reads. New application
and resource builds default to Container 0.2 with independent DEFLATE blocks
of 4096 decoded bytes. Older firmware needs an explicit compatibility build:
`PXA_CONTAINER_STREAM=0` with `package_app.sh`, or `--legacy` with either
Python container/resource builder. That profile defaults to Container 0.1/LZ4. Current firmware disables that legacy
installer by default and advertises `package_legacy=0`; PXADB rejects legacy files
before uploading. To explicitly retain it in a custom firmware, enable
`CONFIG_PXA_ENABLE_LEGACY_CONTAINER=y` (native Host CMake:
`-DPXA_ENABLE_LEGACY_CONTAINER=ON`). The C macro defaults to zero. Previously
installed directories and private data remain usable; the standard 0.7 catalog
lists only Container 0.2 releases even on a custom compatibility build.

`PXA_CONTAINER_CHUNK_SIZE=16384` or `32768` can improve compression at the cost
of more RAM. The default 4096-byte profile reuses the installer's existing
32 KiB I/O workspace for the authenticated-index cache, compressed input,
decoded output and DEFLATE state; it needs no additional block/state allocations
after prefix verification. Manifest/trust, filesystem and transport memory are
separate costs. Large-block spill buffers are reserved before receiving payload;
allocation failure aborts and cleans the candidate without replacing the installed
app. The receiver cannot shrink a signed package's block size during transfer.
Memory exhaustion is reported as `insufficient_memory`; the client cleans up
and suggests closing apps or rebuilding with 4096-byte blocks. An automatic
LAN transfer does not retry over serial when installation memory is exhausted.
`pxadb` checks advertised format/codec/block support before staging, including
on devices without storage telemetry. Transport frame negotiation is independent
of the package's decoded block size.

With `fs_fast=1`, a single `FSFAST` negotiation replaces per-batch admission.
Each checked binary frame gets one acknowledgement. The device chooses a
256–3840-byte chunk using current free/largest heap space; a one-frame window
keeps the complete frame within the hardware receive ring. Set
`PXADB_TRANSFER_CHUNK=512` to request a smaller cap, or `PXADB_FAST=0` to compare
the older bulk protocol. Buffers are released and command mode restored on
completion, validation failure, cancellation, reconnect, or 10 seconds of
inactivity. A truncated frame drains to a zero delimiter before text is parsed;
the client sends that delimiter automatically during cancellation and HELLO.
Storage writes, decompression and verification count as active work: the control
session's idle window starts again after the binary-frame acknowledgement.
After an isolated failure, an offset-capable peer can negotiate one smaller
binary retry per file (half the previous chunk, at least 256 bytes). The client
cancels data mode and confirms the receiver's position first, including a rewind
or an already-completed upload. A second failure or unavailable retry negotiation
falls back to bounded text chunks within the device's advertised limit. This
does not increase the device's transfer buffer or change checksum validation.

Without `fs_fast`, firmware advertising `fs_bulk_cobs=1` uses checked binary batches up to its
`max_bulk` limit (currently 2048 bytes), with an admission handshake before each
batch. Set `PXADB_BULK=0` to compare the legacy path. Legacy serial uploads select
a chunk size from the detected USB device: 256 bytes for
Espressif USB Serial/JTAG, or 512 bytes with paced writes for USB-to-UART
bridges. Unknown ports keep the conservative 64-byte default. Set
`PXADB_UART_UPLOAD_CHUNK` to override the chunk size if needed. UART boards
configured for a non-default baud rate also require `--baud`, for example
`--baud 2000000`.

Interrupted offset uploads resume at the device-confirmed position. A malformed
serial chunk restarts the digest-checked upload with smaller bursts, within the
same bounded retry limit; storage failures and package validation failures are
reported immediately. On a noisy high-speed UART, `PXADB_UART_UPLOAD_CHUNK=256`
can also select smaller bursts from the start.

Firmware advertising `fs_chunk_crc32=1` also accepts
`FSDATA2 OFFSET CRC32_HEX BASE64`. The client selects it automatically for
offset serial uploads. CRC32 uses the IEEE variant, encoded as eight hex
digits, and is checked before writing each decoded block. Rejected or
truncated blocks leave the confirmed prefix intact for a bounded retry.
The full-file SHA-256 still gates publication. Older firmware keeps `FSDATA`,
and the binary transport keeps its existing frame integrity checks.

Large-file verification has a separate deadline based on 128 KiB/s plus
30 seconds, capped at 15 minutes; ordinary data chunks still use a short ACK
deadline. Local package installs, explicit staging, and Wi-Fi streaming also
use the manifest's **decoded** file sizes, so highly compressed packages receive
enough time. Install/stage verification waits at least 60 seconds. An explicitly
longer `--timeout` is respected for these operations.

File downloads retry from the first missing or corrupt window. Duplicate-only
windows count toward the bounded retry limit, so a stalled peer cannot keep a
backup running indefinitely. A device advertising `fs_sha256` must return a
valid digest and byte count before download; query failures abort the operation
instead of silently disabling verification. Transfer or verification failures
leave an existing destination untouched.

UART HELLO reports `uart_rx_buffer` and `uart_rx_fifo_threshold`: the software ring and the
hardware FIFO interrupt watermark solve different receive-latency limits.

Firmware with the `memory` capability provides an on-demand diagnostic
snapshot: `pxadb memory --port /dev/ttyACM0` (add `--baud 2000000` for Korvo).
The JSON separates ESP heap-capability totals/free/minimum free from PXA's
shared resource budget and its current allocation kinds. Resource counters
cover only allocations routed through that budget; they must not be added to
ESP heap usage or treated as the full app memory total. The query does no
work in the frame or audio callback.

Retained UI diagnostics use `UI INSPECT` on firmware advertising `ui-inspect`
(with PXADB test control enabled), and the corresponding desktop control bridge:

```sh
pxadb ui inspect --port /dev/ttyACM0 --baud 2000000
pxadb ui tap --type button --text Start --simulator pai-touch@INSTANCE
pxadb ui wait-for --type text --text Done --timeout-ms 3000 --simulator pai-touch@INSTANCE
pxadb ui expect --type progress --value 0 --simulator pai-touch@INSTANCE
```

The JSON contains actual Guest node IDs/parents, widget types, text, values,
visibility/enabled/clickable state, resolved bounds and rectangular clipping in
Surface pixels. Display metadata separates physical safe margins, visible chrome
and gesture input. Password values are redacted; text is bounded to 4096 UTF-8
bytes with a truncation flag and is not then used for exact matching. Exports
fail explicitly above 4096 nodes or the transport's byte limit (desktop 1 MiB,
firmware 256 KiB); partial trees are never reported as complete. Transfer offsets,
length and SHA-256 are checked before parsing.

Selectors accept `--node`, `--surface`, `--type` and exact `--text`.
A typed button can match its descendant text; a text node tap resolves its nearest
clickable ancestor. Hidden, disabled, empty or ambiguous targets fail instead of
choosing an arbitrary match. The tap uses actual pointer input, so system overlays
can still intercept it; assert the resulting state. `expect` / `wait-for` support
`--visible true|false`, `--enabled true|false`, integer `--value`, `--count` (default
one) and `--within X Y W H` for full-bounds containment. Visible matches are the
default; `--count 0` asserts their absence. A failed assertion exits nonzero with
candidate diagnostics. Rectangular geometry does not verify occlusion, physical
masks, contrast, glyph rendering or Surface-only content; review real screenshots.
Old Hosts without this debugger return an error, not an inferred passing result.

The `surface` scope separately counts ESP heap blocks owned by the Surface
backend: frame buffers, raster scratch, DrawList mailboxes and the optional
performance probe. These allocations are outside the shared resource budget
but inside ESP heap usage, so do not add them to either heap total. `peak_total`
is the Surface-owned high watermark since firmware boot, including short
mailbox replacement overlap; it is not an app-local whole-device RAM peak.

Test-control firmware advertising `perf-raster` also accepts the raw PXADB
commands `PERF START`, `PERF STOP`, `PERF READ raster|present OFFSET`, and
`PERF CLEAR`. The bounded 256-frame probe allocates PSRAM only while enabled;
read samples after stopping it. Raster samples exclude panel transfer, while
`present` samples are intervals between completed new GameRender frames on
boards with a panel-completion hook. Use `PERF START display` to record the
board's display completions. On Hosts with full-window timing, `PERF STOP`
reports `completed` for the whole window and `max_gap_us` for the longest
interval between completions, even after the sample buffer fills. `first_us`
and `tail_us` cover the time from start to the first completion and from the
last completion to stop. With no completions, only `tail_us` covers the window.
Timing fields saturate at UINT32_MAX microseconds.
`tools/device/measure-voxel.py` runs the
warmup, capture, sample download, screenshot and cleanup for an already
installed signed Voxel package. The optional `--package` argument records a
local package file hash in the report; install that same file first when using
this option. Use `--menu-tap X Y` for interactive builds that start at a menu.
When the firmware also advertises `memory`, the report includes ESP heap and
shared-budget snapshots before launch, after warmup, after frame capture and
after stop. Heap differences between two reports are sampled steady-state
values, not independent per-app peak measurements.

Firmware advertising `perf-fps` supports `pxadb perf` (`PERF FPS` on the wire),
which reads completed presentation FPS without scanning storage or enabling a
per-frame probe. Use it for live sampling. `INFO` also reports filesystem
capacity and can traverse LittleFS under its lock; polling it changes the I/O
workload and is unsuitable for gameplay FPS measurements.

Restart a connected device with `pxadb reboot --port /dev/ttyACM0`. Boards that
register a controllable power latch also advertise `poweroff` and accept
`pxadb poweroff --port /dev/ttyACM0`; unsupported boards report that software
power-off is unavailable rather than restarting.

Scripts can wait for the device instead of sleeping. `reboot --wait` returns
once the restarted firmware answers and its PXA Host has finished starting, and
`wait-for-device` does the same after flashing, plugging in or powering on. Both
allow 60 seconds unless told otherwise, and fail at once when the device answers
but its Host could not start. With several devices connected, pass `--port`:

```sh
pxadb reboot --wait --port /dev/ttyACM0
pxadb wait-for-device --wait-seconds 120 --port /dev/ttyACM0
```

`fs push` and `fs pull` copy one file. `fs pull` accepts an existing local
directory and keeps the device's file name. Add `-r` to copy the **contents** of
a directory tree in either direction; missing target directories are created,
existing files with the same name are replaced, and nothing else is removed:

```sh
pxadb fs pull sdcard/photos/cat.jpg . --port /dev/ttyACM0
pxadb fs push -r media/ sdcard/media --port /dev/ttyACM0
pxadb fs pull -r sdcard/PXA/media backup/media --port /dev/ttyACM0
```

`fs push -r` refuses symbolic links and special files. `fs rmtree` reports a
path that does not exist or cannot be removed as an error.

If Host initialization fails (for example, storage is full), the firmware
shows a recovery screen and starts PXADB for that boot without changing the
saved diagnostics preference. Back up files with `fs pull` before cleanup.
After `fs unlock`, `fs rm` may remove individual `.part` files under
`pxa-state/data/` while the Host is unavailable. This exception does not permit
recursive deletion, uploads, completed private files or installed packages,
and is disabled once the Host initializes. Finish with `fs lock` and `reboot`;
recovery never automatically deletes files or formats storage.

Capture the final visible frame with `pxadb screenshot`. Firmware that
advertises the `screenshot-jpeg` capability also accepts `--jpeg`, which asks
the device to encode the frame on-board (about 10 KB instead of a 142 KB
RGB565 burst):

```sh
pxadb screenshot capture.png --port /dev/ttyACM0
pxadb screenshot --jpeg capture.jpg --port /dev/ttyACM0
pxadb screenshot --jpeg capture.jpg --after-present --port /dev/ttyACM0
```

E-paper boards advertising `screenshot-gray4-rle` accept `--gray4` for a
lossless full-resolution 16-level grayscale PNG. Wire bytes are `(run, value)`
pairs: run is 1–255 copies of a packed byte, whose low nibble is the first
pixel. `stride` counts packed bytes per row; runs may cross rows. The normal
offset, size and SHA-256 checks cover the compressed bytes before decoding.

```sh
pxadb screenshot --gray4 --after-present capture.png --port /dev/ttyUSB1 --baud 921600
```

For the product simulator, start its local service and select a profile instead
of a serial port:

```sh
tools/simulator.sh service start --profile pai-touch
pxadb package install local/app-output/pai-touch/pxa-example.pxa --simulator pai-touch
pxadb package list --simulator pai-touch
pxadb package run pxa-example --simulator pai-touch
```

`pxadb devices` automatically lists every running local simulator profile,
alongside discoverable USB devices.
When exactly one verified PXADB endpoint is available, all PXADB commands use
it automatically; otherwise use `--simulator PROFILE` or `--port PATH`.

`--simulator` uses PXADB2 binary frames over a per-user Unix socket. To connect
to an explicitly enabled trusted-LAN listener, pass its token file:

```sh
pxadb package list --connect 192.168.1.20:9222 \
  --token local/simulator/pai-touch/pxadb2.token
```

TCP token authentication does not encrypt traffic. The UI-only desktop
simulator has no PXADB endpoint. See [PXADB2 Binary Transport](../../docs/pxadb2.md)
for the binary framing contract.

Stop or inspect one service with `tools/simulator.sh service stop --profile
pai-touch` and `tools/simulator.sh service status --profile pai-touch`.
Use `--instance` to run isolated copies of one profile; PXADB addresses that
copy as `PROFILE@INSTANCE`. `--listen HOST:auto` asks the OS to choose a free
TCP port and records the actual listener in `local/simulator/PROFILE@INSTANCE/pxadb2.tcp`.

A desktop GUI built on this same client is available as `tools/pxadb-gui.sh`;
see [PXADB GUI](../pxadb-gui/README.md) for live preview, remote control, file
transfer and package management.

## 简体中文

多点触摸调试先查询 `input capabilities`，以连接目标返回的 `max_pointers` 为准。
当前实现中 pai-touch、esp-mosaico 提供两个独立调试接触点；
esp32s31-korvo-1、doit-gamekit-2、sensecap-watcher 和产品模拟器提供五个。
调试接触点数量不代表实体触摸屏的能力，旧固件仍可能只报告一个。协议为
`INPUT POINTER <DOWN|MOVE|UP|CANCEL> x y id`，`INPUT CANCEL` 取消全部接触点，
KEY 在切换界面前也取消所有注入手势。CANCEL 不应触发点击或射击。
连续手势应复用一个 `PxaDbClient` 连接；每指必须先 DOWN，独立 MOVE，最后 UP
或 CANCEL。设备编号不合法、重复 DOWN 或没有 DOWN 的 MOVE 会被拒绝。

GameKit 2 的 `input capabilities` 另外报告 `controller_mask=4095`。
`INPUT CONTROLLER 0 connected buttons` 注入完整12位手柄状态，connected 为0或1，
断开时 buttons 必须为0。按钮位与 PXA SDK 的 `PXA_CONTROLLER_*` 相同。
板卡在正常50ms上报路径中交付这些状态；实体按键优先，实体接管、CANCEL、KEY、
连接关闭或5秒无输入都会撤销注入。长按测试应复用连接并每200ms刷新状态。
未实现此回调的板卡报告 mask=0，不能据此假设支持蓝牙或USB手柄驱动。

```sh
# 按住 A 半秒，结束时自动释放；0x10 是 A。
PXADB_BAUD=2000000 pxadb input controller 0x10 --hold-ms 500 --port /dev/ttyACM0
```

模拟器控制 socket 的内部命令为 `TOUCH phase id x y` 和 `TOUCH CANCEL_ALL`，
每根手指对应独立 LVGL 输入设备。桥接器向运行中的模拟器查询触点上限；
旧版不返回能力字段的模拟器按两个处理。`POINTER phase x y` 保留单鼠标 SDL 测试路径。
pai-touch 的注入复用两个物理触点设备，调试期间暂停控制器采样，最后释放被 LVGL
读到后恢复；正在进行的实体手势不会被调试注入抢占。这里验证驱动后的游戏链路，
不包含实体触摸传感器采样延迟。

Korvo 复用已有五个物理 LVGL 触点通道；GameKit 2、Watcher 按需创建额外调试通道。
这三种适配器用固定容量的逐指队列保留 DOWN/UP 边沿，只合并连续 MOVE。
LVGL 任务消费队列，调试任务不直接调用应用触摸回调。单指 CANCEL 不影响其他
仍按住的手指；`INPUT CANCEL`、会话清理和五秒无输入超时负责释放全部注入状态。
同时按方向和 A 的测试应保持一个连接，使用不同 id，并在超时前发送 MOVE。

PXADB 是本工作区固件 PXADB USB Serial/JTAG 服务的主机客户端。它可安装独立构建的
PXA 容器，不会重新编译或烧录固件。

新固件可运行 `pxadb memory --port /dev/ttyACM0`，Korvo 另加
`--baud 2000000`。JSON 分列 ESP SRAM/PSRAM 的容量、空闲和历史最低空闲，
以及 PXA 共享资源预算的当前用量、峰值和分配类别。预算用量已经包含在堆占用中，
不能重复相加；未走共享预算的 LVGL、codec 和任务存储也不能据此称为零。

```sh
python3 -m pip install -e tools/pxadb

# 安装一个独立构建的 PXA App。
pxadb package install local/app-output/pai-touch/pxa-example.pxa \
  --port /dev/ttyACM0

# 查看已安装的 Package catalog。
pxadb package list --port /dev/ttyACM0

# 不经过启动器，直接启动或停止已安装的 App。
pxadb package run pxa-example --port /dev/ttyACM0
pxadb package stop pxa-example --port /dev/ttyACM0
```

客户端将本地 `.pxa` 暂存到固件 inbox，请求固件校验签名和文件清单，再通过常规
Package 事务提交。传入 `--yes` 可进行非交互式替换。只有一个可识别的 PXADB USB 设备时，
可以省略 `--port`。

可通过 `pxadb reboot --port /dev/ttyACM0` 重启设备。具有可控电源锁存的板子会声明
`poweroff` 能力，并支持 `pxadb poweroff --port /dev/ttyACM0`；不支持的软件关机板子
会明确提示不可用，不会被重启替代。

脚本不必再靠固定延时等待设备：`pxadb reboot --wait` 会等到重启后的固件应答且 PXA Host
启动完成才返回；烧录、插线或上电之后用 `pxadb wait-for-device`。默认最多等待 60 秒，
可用 `--wait 120` 或 `--wait-seconds 120` 调整；设备已应答但 Host 启动失败时立即报错。

`fs push`、`fs pull` 默认传一个文件，`fs pull` 的本地路径可以是已有目录，此时沿用设备上的
文件名。加 `-r` 复制整个目录的**内容**：自动创建缺少的目标目录，覆盖同名文件，不删除其他文件。

```sh
pxadb fs push -r media/ sdcard/media --port /dev/ttyACM0
pxadb fs pull -r sdcard/PXA/media backup/media --port /dev/ttyACM0
```

`pxadb screenshot` 抓取最终显示帧。声明 `screenshot-jpeg` 能力的固件还接受
`--jpeg`，由设备端直接编码 JPEG（约 10 KB，而 RGB565 突发是 142 KB）：

```sh
pxadb screenshot capture.png --port /dev/ttyACM0
pxadb screenshot --jpeg capture.jpg --port /dev/ttyACM0
pxadb screenshot --jpeg capture.jpg --after-present --port /dev/ttyACM0
```

声明 `screenshot-gray4-rle` 的墨水屏固件支持 `--gray4`，输出完整分辨率、16 级灰度
的无损 PNG。该格式直接读取已显示灰度帧，避免大型 RGB565/JPEG 临时分配。

```sh
pxadb screenshot --gray4 --after-present capture.png --port /dev/ttyUSB1 --baud 921600
```

产品模拟器可启动本地服务，并用 Profile 代替串口：

```sh
tools/simulator.sh service start --profile pai-touch
pxadb package install local/app-output/pai-touch/pxa-example.pxa --simulator pai-touch
pxadb package list --simulator pai-touch
pxadb package run pxa-example --simulator pai-touch
```

`pxadb devices` 会自动列出每个正在运行的本地 simulator Profile，以及可发现的 USB 设备。
只有一个已验证的 PXADB 端点时，所有 PXADB 命令会自动使用它；否则请传入
`--simulator PROFILE` 或 `--port PATH`。

`--simulator` 通过每用户 Unix socket 使用 PXADB2 二进制 frame。连接显式开启的受信任局域网
listener 时，传入 token 文件：

```sh
pxadb package list --connect 192.168.1.20:9222 \
  --token local/simulator/pai-touch/pxadb2.token
```

TCP token 认证不加密流量。仅 UI 的桌面模拟器仍没有 PXADB 端点。
二进制 frame 协议见 [PXADB2 Binary Transport](../../docs/pxadb2.md)。

可用 `tools/simulator.sh service stop --profile pai-touch` 停止一个服务，或用
`tools/simulator.sh service status --profile pai-touch` 查看状态。`--instance`
可启动同一 Profile 的隔离副本，PXADB 地址写为 `PROFILE@INSTANCE`。`--listen HOST:auto`
会让系统选择空闲 TCP 端口，并把实际 listener 写入
`local/simulator/PROFILE@INSTANCE/pxadb2.tcp`。

基于同一客户端的桌面 GUI 位于 `tools/pxadb-gui.sh`，支持实时预览、远程操纵、
文件传输和 Package 管理，详见 [PXADB GUI](../pxadb-gui/README.md)。

### 通过 Wi-Fi 调试真机

在同一 Wi-Fi 局域网内，进入设备的**设置 → 关于 → 开发者选项**，
开启 **PXADB 调试**和**局域网 PXADB**。用设备显示的 IPv4 地址和端口连接，
在终端提示时输入屏幕上的 **6 位数字**，保留开头的 `0`。
客户端需要支持 TLS-PSK 的 Python 3.13 或更新版本。

```sh
pxadb package list --connect-lan 192.168.1.20:47012
```

脚本可以用 `--token pairing.txt` 读取配对码。新版客户端也支持旧固件显示的
32 个十六进制字符。6 位码用于 SRP 双向认证，随后 TLS 加密调试流量。
每次开启都会生成新码，连续配对失败五次会关闭局域网调试，需要在设备上重新开启。
设备重启后默认关闭。关闭局域网开关、关闭 PXADB 或 Wi-Fi 断开会结束连接。

On internal Flash, protected system directories can be created only after explicit `fs unlock`; this includes missing `system/pxa` and `system/fonts` parents for initial factory provisioning. Upload/replacement/removal still use the stricter policy. Finish provisioning with `fs lock`. Ordinary SD card directories are writable through PXADB without unlocking: uploads, deletion, directory creation and same-card file moves are allowed. `sdcard/PXA/system` is read-only by default; `fs unlock` temporarily allows mutations below it, and `fs lock` or expiry restores read-only access. The system root, its parent `sdcard/PXA` and the card mount point stay in place. Other card directories, such as `sdcard/PXA/media`, need no unlock. Store Installer is available to the active, installed and enabled application; its App ID grants no extra authority. The Host verifies store signatures and package bindings, controls placement and requests native user confirmation before installation.

### Package storage migration

`VOLUMES` returns the registered storage volumes, refreshed capacity and the
current `epoch` of each mount. Use `PACKAGE install-volume <epoch> <base64-path>`
to install a signed container on a selected volume; the source path is relative
to the PXADB root. Epoch `0` uses the Host default placement: retain an existing
application volume, otherwise prefer a fitting nonremovable volume before SD.
Mount epochs change after reboot/remount and must be queried
again. Code, private data and authenticated install records stay on that volume.
The same command accepts a signed Manifest 0.8 resource container. It prepares
the immutable `PXA/media/<publisher>/<app>/<manifest-sha256>/package` generation
without adding an executable application or private image. Install the
referencing application after its resources are ready; the Host verifies the
exact signed generation and records its actual volume. Resource installation
does not adopt or remove legacy manually imported media directories.
With `package_legacy_update_volume=1`, the same command can update a legacy
installation on its original native volume, including a completed owned stream
or a built-in overlay. For `PACKAGES volume=0`, use `PACKAGE paths` and `VOLUMES`
to find that original volume. Existing private and media paths are retained;
selecting a different volume is rejected. Moving legacy data or adding separate
resource packages requires explicit migration through the device's move action.

Before releasing firmware, run the signed install regression on each supported
board, transport and install volume. Use two signed versions of a disposable
`pxa-transfer-probe-*` app with the same publisher and increasing release
sequences. Use an index smaller than 32 KiB for the first version and a larger
index for the second. Repeat `--volume` for each volume on the board.

```sh
python3 tools/device/verify-install.py --port /dev/ttyACM0 \
  --volume internal --volume sd --short short.pxa --large large.pxa \
  --output "local/artifacts/device-install/$(date +%Y%m%d-%H%M%S)"
```

The check verifies negotiation, installation and update, rejection of damaged
signatures and payloads, and cleanup of each failed candidate. It records the
tested firmware and volume and exits with a failure status if any check fails.
Older firmware continues to use the inbox/Store update path.

`PACKAGE move <qualified-identity>` queues the same native confirmation as
Settings. For a legacy application this explicitly upgrades its storage layout
on the current native volume, retaining the actual media volume and renaming
manual media into its fixed publisher/App directory. Code, private files, KV
and permissions are preserved; the app must be idle. After the upgrade, the
normal placement command can move it to another volume. A queued response is
not approval or a completed migration, and cancellation does not change storage.

`PACKAGE move-volume <target-epoch> <qualified-identity>` moves an idle,
application using the volume-local layout, including an archived one. Code, private files,
KV, InstallID and authenticated permissions move together; immutable media
keeps its existing volume. An archive moves its retained private state and
sealed records without requiring or restoring executable code; its archive flag
remains set until a verified reinstallation. `PACKAGES` reports `archived=1`
for these retained homes. Legacy installations require their own conversion
and return unsupported here. Both participating volumes must be available
when starting a move.
`PACKAGE move-resources <qualified-identity>` queues the same native resource
placement confirmation as Settings. Acceptance means queued, not committed.
Only idle volume-local apps with a signed resource binding support this flow.
After copying/validating the exact generation, the Host changes and mirrors
only the app's local resource binding; code, private data and permissions stay
put. Original resource copies remain until ownership-aware garbage collection
is available, so relocation does not yet guarantee space reclamation.
The command can emit nonterminal `PROGRESS` frames using its request sequence.
`transfer_phase=copying` means both endpoints' copying receipts are durable;
it does not mean the target installation is committed. Cooperative polls keep
bounded log batches flowing while the move runs, without a separate task.

At startup the runtime discovers and resumes transfers on ready volumes before
processing queued launches. To retry explicitly after an interrupted operation,
use `PACKAGE resume-volume <target-epoch> <qualified-identity>`.
The Host authenticates the target-local transfer receipt and resumes the
handoff. The target stays quarantined until commit; never delete its receipts
or manually restore a retired source. A durable surrender proof allows a
prepared target to finish with its source offline. Earlier interruption waits
for the source. These native developer commands are not Guest installer
capabilities or a substitute for a placement confirmation UI.
Connection cleanup defers while the package owner is busy, so HELLO and logcat
remain available during startup recovery. A write or PACKAGE command can return
`package_cleanup_pending`; retry it after the old session has been cleaned up.

`PERMISSIONS <qualified-identity>` lists the declared permission indices, scopes
and decisions. `PERMISSIONS <qualified-identity> <index> allow|deny` applies a
native Host decision using the installation's own private storage. An active
application processes changes on its runtime owner; read the list again after
that command has been processed. Archiving retains these decisions and saves;
reinstalling the same installation reuses them. Clearing data starts a new
private generation, including fresh permission decisions.

`PACKAGE cache-import <owner-identity> <base64-path>` registers a fully
transferred offline container in the installed owner's Store downloads. The
source must already be a canonical `/PXA/cache/store/.store-<8-hex>.pxa` file on
a registered volume. The Host verifies its publisher, hashes the complete
container and writes a volume-local authenticated completion descriptor. It
preserves the container and returns its 19-byte cache token; opening Downloads
rediscovers it. This developer operation assigns cache ownership, and subsequent
installation still requires the native placement confirmation and full installer
verification. Startup cleanup removes unfinished cache files, so import a
completed transfer before rebooting. No primary-Flash cache registry is used.

`PACKAGE paths <publisher-root>:<app-id>` is a read-only Host lookup. `PATH`
frames carry `private<TAB>path` and, when the selected registered media volume is
ready, `media<TAB>path`. Paths are relative to the normal PXADB storage root;
`OK media=unavailable` never grants permission to create a Flash substitute.
The binding may be a publisher/app directory or a retained legacy identity being
migrated. This raw-path interface supports retained legacy installations;
volume-local private filesystems require a leased session and are not exposed
as a fabricated Flash path. Guest FS roots remain controlled by the Host.

`PACKAGE move-data <qualified-source> <qualified-target>` moves the source's
private `data/` into the target identity. The target must be installed and verified;
both identities must have the same publisher root. The runtime owner rejects it
while an app, a pending launch, a graceful stop or an IME is active. It does not
copy capability grants, merge existing data, or archive packages. A durable
receipt allows retry after a lost reply; cross-filesystem rename fails without
copying. Back up saves before invoking it. See the game `migrate_sd.py` tool for
verified backup, conflict checks and resource migration.

The capabilities are `package-storage` and `package-move-data`. These are cold
Host administration commands, with no new Guest ABI, rendering buffers or
per-frame allocations.
## 安装前兼容性检查

先构建目标 CPU 的交付包，再比较二进制清单中的实际要求：

```sh
pxadb runtime-info --port /dev/ttyUSB1
pxadb compatibility dist/my-app.pxa --port /dev/ttyUSB1
pxadb package install dist/my-app.pxa --port /dev/ttyUSB1 --yes --strict-compatibility
```

结果为 `compatible`、`incompatible` 或 `unknown`。比较 Core 下限、组件服务版本范围与功能位、
执行模式、CPU/AOT 引擎 ABI、内存模型和容器格式/压缩；固件 release 与 SDK release 编号不同本身
不代表不兼容。`compatibility` 是只读命令，不上传文件；`--report-only` 便于读取不兼容报告并返回 0。
默认遇到已知不兼容时返回非零；加 `--strict-compatibility` 也将未知项视为失败。

安装和暂存本地包会在写入前执行同一检查。默认会阻止已知不兼容；旧固件未报告的项目保留为
未知并提示，由设备执行最终验证。需要完整预检时选严格模式。不要删 `pxa.lock`、伪造包下限或
根据设备发行号猜测兼容性；可改用兼容的应用 API/SDK，或明确升级已识别板型的固件。
签名、文件内容、权限、存储空间与最终激活仍由设备校验，预检成功不代表应用已运行。

新固件在 HELLO 广告 `runtime-info`，`RUNTIME INFO` 逐项返回 `DATA id=...;version=...;features=...`，
最终 `OK schema=1;core=...;target=...;engine=...;engine_abi=...;memory_model=...;artifact_kinds=...;artifact_features=...;execution_models=...;manifest_max=...;service_count=...`。
服务 ID 唯一，数量须匹配；未上报的服务与功能不会当成零。依赖应用权限/卷的 FS 功能位是 `unknown`。
模拟器使用实际激活配置；没有运行中的 Guest 或旧模拟器不能提供完整信息时返回 `schema=0;reason=...`，
客户端保留未知。连接失败、报文损坏与重复/缺失记录是错误，不会降为旧版未知结果。


## 安装拒绝与存储恢复

安装返回 `install_status=-4` 表示拒绝，不能单独证明签名验证失败。若签名包已通过检查，
而设备应用列表未显示 SD 卡已有的程序，应检查本机密钥与卡上作者/安装记录的绑定。
换设备或清空平台安全状态可能使旧记录无法认证；CRC 正确不等于本机认证有效。
保留原程序、记录及 `data` 目录，按[存储恢复边界](../../docs/pxa-storage-layout.zh-CN.md#权威记录与空间)
诊断并安排恢复，不要用清空存档或重签应用作为通用重试手段。

## 设备操作描述

`pxadb interaction-info --port PORT` 只读获取厂商固件注册的实体操作方式。
MZ79 使用 `--serial-profile mz79 --baud 2000000` 选择控制线策略；该选项也可用于
其他连接命令，或在当前命令环境设置 `PXADB_SERIAL_PROFILE=mz79`。
它不切换固件、不启动应用，不会从 INPUT 注入掩码推断实体能力。
未广告 `interaction-info` 的旧固件保留未知，不发送不支持的查询。

应用 `package.json.interaction` 的完整方案签入可选 manifest TLV `0x8015`；
`compatibility` 同时检查动作、触摸、长按/系统手势和组合键冲突。任一完整方案满足即可，
资料缺失则未知。默认阻止明确不兼容，严格模式也阻止未知；旧包没有声明会增加操作未知项。
`verified: false` 表示声明一致性，不能代替实机操作验收。
字段与厂商接入见系统仓库的 `docs/zh-CN/device-interaction.md`。

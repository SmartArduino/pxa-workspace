# PXADB2 Binary Transport

PXADB2 is the binary transport used by the desktop product simulator. PXADB1
remains the firmware protocol over USB Serial/JTAG, UART or board-initialized
TinyUSB CDC (ESP-Mosaico), so existing devices and
tools remain compatible.

## Firmware USB and UART sessions

Supported boards enable PXADB by default. Its switch is visible under
**Settings → About device → Developer options**. Use the independent build
settings below to change either default.

- `CONFIG_PXSYS_REFERENCE_UI_HIDE_DEVELOPER_OPTIONS=y` hides the section until
  the user taps **System version** seven times.
- `CONFIG_PXADB_AUTOSTART=n` starts with PXADB off when there is no saved
  preference. The switch in Settings is saved and takes precedence on normal
  boots.

The firmware retains the primary transport choice and can additionally enable
`CONFIG_PXADB_UART_SECONDARY` with a native USB primary. The UART port, pins and
baud rate must match the board's reserved debug interface; this does not add
native USB wiring to a board. UART-only and native-USB-only configurations
continue to work. HELLO advertises the responding endpoint as `transport=uart`,
`usb-jtag` or `usb-cdc`, reports the configured UART rate, and counts available
endpoints in `transport_sessions`. Device identity remains the same on both.

Each endpoint owns its line/binary parser, connection generation, upload,
system-write unlock and log subscription. Replies and asynchronous input
acknowledgements go back to their originating endpoint; acknowledgements from
an earlier connection generation are discarded. Log records fan out to each
subscriber's bounded queue, with independent drop counts. Closing one
connection does not unsubscribe the other.

On a transport shared with the console, Newlib firmware holds the `stdout`
and `stderr` stream locks across every chunk of a reply. Console logs and direct
standard-error diagnostics therefore remain outside the complete PXADB1 line.
The ESP_LOG tag-level mutex alone does not serialize `vprintf` output. Board
ports route their normal console through the same UART driver instead of
writing directly to its FIFO. Boards with a dedicated primary USB CDC
interface, such as ESPP4-A, can declare that interface independent of those
stream locks.

A single control task polls both endpoints to avoid allocating another large
internal-RAM stack. Partial lines and binary bodies do not block the other
parser; synchronous package, filesystem and capture commands still serialize.
Mutating commands require an active HELLO session and acquire a device-wide
lease; the session's idle timeout can recover an abandoned lease. An ordinary
file upload keeps
it through completion; a package upload keeps it through staging and commit
or cancellation. Competing writes return `ERR transport_busy`. Read-only
queries remain available between commands. A non-owning connection's HELLO,
BYE, FSABORT or timeout cannot discard the active owner's package staging.
Deferred cleanup of old receiving candidates completes before new writes are
admitted. Synthetic input has a separate single owner and rejects competing
injection with `input_session_busy`; physical input cancels synthetic activity.

The production parser/dispatcher, framing, transfer ownership, log fanout and
input response routing are exercised by
`host/esp-idf/components/pxadb/tests/test_host.sh`. Host prerequisites include
Python 3, a C++17 compiler, MbedTLS headers and its Base64 implementation
(`libmbedcrypto`), plus the managed JPEG headers used by the existing codec
tests. These are test dependencies, not an additional firmware dependency.

## Firmware binary upload batches

Firmware can advertise `fs_bulk_cobs=1;max_bulk=2048` during PXADB1 HELLO.
This is an optional binary upload extension; commands and replies retain their
existing text framing. After ordinary `FSPUT`, the client sends:

```text
FSBULK <confirmed-offset> <decoded-byte-count> <crc32-hex>
```

Only after `CONTINUE <decoded-byte-count>` may it send a COBS-encoded body and
one zero delimiter. The decoder accepts exactly the admitted size and checks
the IEEE CRC-32 before writing anything. `READY` reports the remaining file
bytes; final `OK` still follows the existing complete on-disk SHA-256 check
and publication. A batch acknowledgement is not a persistent resume checkpoint.

The whole encoded batch fits in the transport receive ring. The worker receives
it before entering filesystem writes, avoiding Flash write stalls during a
batch. Its temporary buffer is allocated in PSRAM and released on completion,
error, timeout or session cleanup. Invalid and oversized bodies are drained
through their zero delimiter without entering the command parser. After a
partial/disconnected transfer, the client sends zero and newline before HELLO;
old firmware ignores that line. HELLO retains the existing incomplete-upload
cleanup policy; resume within a session uses the confirmed FSPUT offset.

The client negotiates this path automatically. `PXADB_BULK=0` selects the old
Base64 path for comparison. A rejected or lost batch can fall back to checked
text chunks at the confirmed offset. Socket PXADB2 remains unchanged.

## Framing

### Negotiated firmware data mode (PXADB1 extension)

Firmware with `fs_fast=1` accepts `FSFAST <requested-chunk>` after `FSPUT` or
`FSINSTALL`. It replies `OK chunk=N;timeout_ms=10000;window=1`. N is 256–3840,
bounded by the request, current free heap (at most one quarter), largest free
allocation, and the receive ring. PSRAM is preferred; small internal buffers
are allowed. This allocation lasts only for that transfer. The old `FSBULK`
path remains available with `PXADB_FAST=0`.

For a volume-bound `FSINSTALL`, `VOLUMES` can advertise `stream_max_fast` in
bytes. Clients can use it when requesting `FSFAST`. The device applies the
selected volume's limit during negotiation and can return a smaller chunk
when memory is limited. Clients always use the size in the `FSFAST` reply.

Each data frame is COBS encoded and terminated by zero. Its decoded layout is
little-endian (independent of the socket PXADB2 framing below):

```text
"PXD1" | sequence:u32 | offset:u64 | data_size:u32 | data | crc32:u32
```

The IEEE CRC covers the header and data. `data_size` must be nonzero, at most
N, and within the remaining upload; offset must equal the confirmed position.
One `READY remaining` or final `OK` follows each complete verified frame, using
its sequence. There is no per-frame `CONTINUE`. Only one frame may be in flight.
The maximum encoded 3840-byte frame plus delimiter is 3881 bytes, below both
4096-byte receive rings. Final SHA-256 and streamed package signatures remain
mandatory. Firmware advertising `fs_fast_resume=1` retains the confirmed
offset after a rejected frame or data timeout. The client exits data mode
with two zero delimiters, confirms command mode with `PING`, then repeats
the same `FSPUT` or `FSINSTALL` to query the remaining bytes. A bounded
binary retry can use smaller frames before falling back to checked text chunks.

Completion, failure, explicit cancellation and ten seconds without bytes
release the data buffer. A partial invalid/expired frame drains to its zero
delimiter before any command can execute. At a frame boundary an empty frame
exits data mode. The client sends two zeros and `FSABORT` to discard the
candidate on explicit cancellation. On older firmware the same sequence
resynchronizes command mode by resetting the transfer. `HELLO` opens a new
session and discards any uncommitted candidate from that endpoint.
Progress callbacks may update the UI but must not send text commands during
this mode; the Python client rejects such calls before writing any bytes.
No USB PHY handoff, re-enumeration or filesystem unmount is involved. A cable
disconnect without an orderly close is recovered by the timeout or next HELLO.

### Socket framing

Every value is network byte order (big-endian). A frame has a fixed 10-byte
header followed by `payload_length` raw bytes:

```text
u32 payload_length
u8  frame_type
u8  flags             # reserved; must be zero
u32 sequence
bytes payload
```

The maximum payload is 1 MiB. Frame types are:

| Type | Name | Payload |
| --- | --- | --- |
| 1 | command | UTF-8 command line, without a trailing newline |
| 2 | response | UTF-8 `kind`, NUL byte, UTF-8 detail |
| 3 | upload-data | `u64 offset` followed by raw file bytes |

`upload-data` is limited to 64 KiB of file bytes. This avoids Base64 expansion
and allows a package upload to use much larger chunks than PXADB1 serial
frames.

## Session

Unix sockets rely on filesystem permissions. A TCP listener is disabled unless
explicitly requested and requires the first command to be:

```text
AUTH <token>
```

The service responds `OK` only after a constant-time token comparison. Then
the client sends `HELLO`; its response reports `protocol=2`, `binary=1`, and
the negotiated `max_chunk` value.

The current TCP mode authenticates but does not encrypt traffic. It is for a
trusted development LAN only; a future public-network transport must layer TLS
or another encrypted channel below these frames.

## Package Upload

The package workflow preserves the PXADB command contract:

```text
FSPUT <base64-path> <size> <sha256>
upload-data frames
PACKAGE deploy <app-id>
```

`FSPUT` returns `READY <remaining>`. Each binary data frame is acknowledged by
`READY` or `OK`; its offset supports retry and resume. `PACKAGE deploy` invokes
the same signed POSIX installation transaction used by the simulator's local
installer.

On serial USB CDC, the client sends separately sequenced PING keepalives while
waiting for PACKAGE deploy. This wakes pending IN responses after long flash/
filesystem operations; PING replies never count as the installation result.
Deploy still waits for its original OK/ERR sequence. If that result is lost,
the timeout reports that installation may already have completed and recommends
checking PACKAGES/logs. It does not diagnose an already-established session as
PXADB being disabled.

Before staging a local package, the client reads INFO storage metrics when the
firmware exposes them. Its LittleFS estimate includes the uploaded source, the
decoded installation files, file/directory metadata and commit headroom. An
upgrade must keep the current installed files until commit, so their space is
not counted as available. Insufficient space fails before any upload or inbox
mutation and reports the estimated deficit. Older peers without storage metrics
retain the existing behavior. This check is an estimate, not a reservation;
device signature verification and installation checks remain authoritative.

### Firmware receive lifetime and storage

Firmware `INFO` can additionally advertise `package_receive=1` and
`package_directory_adopt=1`. These are optional host capabilities; a simulator
or older firmware without them keeps its existing staging behavior.

On a capable host the CLI/GUI sends files into
`pxa-state/inbox/.receiving-<app-id>` (or `.receiving-<app-id>.pxa`). This reserved
candidate is invisible to the app catalog. Installation keeps one connection
and finishes with `PACKAGE deploy <app-id>`: the host authenticates the complete
candidate, checks its actual App ID, publishes it, and installs it in the same
command. An explicit `pxadb package stage` instead uses `PACKAGE publish
<app-id>` to retain a verified offline source for later installation.

Directory installation adopts the authenticated inbox tree into the existing
slot transaction by rename. It avoids a second copy of the decoded payload;
the transaction still verifies every incoming file before replacing current.
The admission estimate therefore reserves commit headroom rather than another
full directory payload. Container installation still needs the compressed
source alongside decoded incoming files: Container 0.1 authenticates the entire
encoded stream before decompression. This is not HTTP streaming decompression.

`FSABORT`, graceful `BYE`, a new `HELLO`, the firmware's 30-second inactive
control-session timeout, and cold startup discard unpublished receive sources.
The single in-flight file uses `/.pxadb-upload`, which is removed at those same
boundaries and after file checksum/write/commit errors. An abruptly disconnected
device can retain a partial file until timeout, reconnection, or reboot; it is
never visible as an installable app. CLI/GUI error and cancellation cleanup is
best-effort; host cleanup handles a lost connection.

Failed deployment removes its staging copy and recovers its slot transaction.
Cold startup recovers interrupted transactions before scanning apps, then
removes obsolete previous/session copies and legacy incomplete inbox uploads.
An unrecoverable transaction is retained and reported to preserve the last
recoverable application. Installed apps and private data are not temporary
files. Successfully published explicit staging sources survive disconnect and
reboot until consumed or explicitly removed.

## Simulator Debug Commands

Simulator application management uses `PACKAGE enable <app-id>`,
`PACKAGE disable <app-id>`, `PACKAGE clear-data <app-id>` and
`PACKAGE uninstall <app-id>`. A live full-system UI owns the operation and stops
the app before changing files. `OK accepted` acknowledges the request;
completion updates the app list and posts a system toast. Without a live control
socket, the offline installer helper returns `OK completed` after the change.
Errors from a live owner never trigger offline deletion. Uninstall removes the
user package and its private data; clear-data keeps the package. Disable state
persists across restarts and replacement installs. Built-in system apps cannot
be uninstalled. `PACKAGES` reflects the persistent enabled state.

The local simulator also supports `SCREENSHOT`, `INPUT CAPABILITIES`,
`INPUT POINTER <DOWN|MOVE|UP|CANCEL> X Y ID`, `INPUT CANCEL`, `INPUT TAP X Y`,
`INPUT SWIPE X1 Y1 X2 Y2 DURATION_MS STEPS`, `INPUT KEY <KEY>`, and
`INPUT SYNC`. Screenshot replies begin with PNG `META`, followed by offset
`DATA` response frames and `OK`. The client exposes these as `pxadb screenshot`
and `pxadb input`; raw PNG bytes remain inside the local control bridge and
are Base64 encoded only in the response records required by the existing PXADB
command contract.
Read `max_pointers` from `INPUT CAPABILITIES` before choosing an ID. The current
product simulator supports five independent contacts (IDs 0–4); the bridge
queries the running owner instead of assuming the limit from its screen profile.

## Firmware performance diagnostics

Firmware HELLO advertises `perf-raster,heap-local` when test control is enabled.
`PERF START` / `PERF STOP` record bounded raster and distinct FrameId LCD-complete
intervals. Check both overflow counters before deriving displayed FPS.
`PERF INPUT` drains the existing sampled-pointer latency counters, returning
`guest`, `present` and `visible` total microseconds, count, p95 and maximum in
three `DATA` frames followed by `OK`. Start an explicit `PERF START` window,
read `PERF INPUT` to clear startup/history, apply input, then read it at the end
and release the probe with `PERF CLEAR`. During this window the periodic display
consumer leaves the counters untouched; without it, a read may only cover the
remainder since the display's last drain. This reuses the optional raster probe
(2112 bytes on pai-touch), with no new permanent counters or persistent setting.
All stages start at the sampled input timestamp: `present` ends at submission
to the render pipeline; `visible` ends at completed LCD transfer. Captures must
also prove that the game surface is visible and that input changes pixels below
the FPS overlay. Counts can differ because delivery and presentation coalesce.
`tools/device/measure-game-input.py` performs that check; it does not measure
physical touch scanning delay before the timestamped synthetic sample.
`MEMORY START` resets ESP-IDF allocation minima for the current measurement;
`MEMORY STOP` returns the snapshot before restoring the boot-wide minima.
This includes allocations freed between snapshots, without a polling task or
sampling buffer. Do not treat boot-wide minima or Surface historical peaks as
the peak of the current app. Separate launch and warmed steady-state windows,
and always stop the local monitor when a measurement fails.

### 流式安装 PXA 0.2

设备的 HELLO / INFO 中 `package_stream=2` 表示支持流式安装。Host 用
`FSINSTALL <base64-path> <container-bytes> <sha256>` 打开
`pxa-state/inbox/.receiving-<app-id>`，随后沿用 FSBULK / FSDATA2 的已确认偏移。
输入是完整 0.2 `.pxa` 字节流，输出是接收目录；设备不保存完整压缩包。
接收器按固定大小暂存包头和签名索引，读回校验摘要后再验证清单和索引的签名。
随后逐块验证编码数据、解压写入并验证文件摘要。
完整容器的传输 SHA-256 也必须匹配，最后才返回 OK。

新版固件可分别返回 `stream_storage_failed`、`stream_prefix_readback_mismatch`、
`stream_manifest_signature_failed`、`stream_index_signature_failed` 和
`stream_payload_verification_failed`。客户端应保留原始错误，旧固件可能返回统一的
`stream_verification_failed`。这些失败都会阻止提交并触发候选清理。

DEFLATE 要求 `package_codecs` 包含 `2`，解压块大小不得超过
`package_max_block`；客户端在创建接收目录前检查这些能力，即使设备没有
存储余量遥测也执行检查。内存分配失败返回 `ERR insufficient_memory`，
清理本次接收状态并保留原安装；客户端提示关闭其他应用或重新打包为
4096 字节分块。`--via auto` 遇到此错误不再尝试串口重传。传输帧可以协商
缩小，包内已签名的解压块大小则需要重新打包才能改变。

`PACKAGE deploy <app-id>` 沿用目录认证和事务重命名。连接中断后的清理只删除
未提交的接收目录；设备重启后从头传输，不承诺跨重启断点续传。活动会话内
丢失批次确认可以查询同一个 FSINSTALL 的剩余字节并继续。

`pxadb install` 自动识别 0.2 包和设备能力，空间预检按展开文件、索引和事务
余量估算。旧设备使用 0.1 包。商城对 0.2 的“下载并安装”采用相同的接收器，
同卷缓存目录通过 rename 提交；离线下载仍保存完整安装包。运行时继续读取
普通文件，不引入资源访问时的解压。打包参数和索引格式见
`deps/pxa-system/spec/draft/container.md`。

支持 `package_stream_volume=1` 的固件允许直接在指定卷接收：

```sh
pxadb volumes --port /dev/ttyACM0
pxadb package install app.pxa --volume sd --via auto --yes --port /dev/ttyACM0
```

`--volume` 接受 `sd`、`internal` 或 `volumes` 列出的 mount epoch；同类卷存在
多个候选时必须指定 epoch。要求本地文件采用 PXA 0.2。设备验证流式索引后逐块
解压，将文件直接写入目标卷的候选目录。接收内存由文件索引缓存、解压块和校验
工作区决定。完整包通过校验后再提交安装，应用运行时读取已展开的文件。
`--via serial` 使用当前线缆；`--via usb` 要求已连接原生 USB；`--via wifi`
强制局域网传包。默认 `auto` 优先原生 USB 二进制模式，USB 转串口设备则
尝试网络，失败时清理候选后走线缆。未指定 `--volume` 时，新版固件通过
`package_location=1` 和 `PACKAGES` 的 `volume` 字段提供原安装卷；客户端按完整
发布者根与 App ID 匹配，直接传到原卷，保留安装身份、存档和权限。新装可流式接收
的包时，优先使用有足够已知空间的内置卷，内置卷空间不足时选择可用的 SD 卡。
旧布局或没有位置能力的固件继续使用 inbox。新版固件也会将旧客户端的 `PACKAGE deploy`
路由到既有卷；跨卷 inbox 目录需要复制并计入目标卷空间预留。

设备在调试安装中显示应用名称、版本、安装包大小、接收百分比、校验、写入和最终结果。
固件报告 `package_install_ui=1` 时，客户端在传统 inbox 安装前发送
`PACKAGE receive-progress <total-bytes>`。流式接收由 `FSINSTALL` 自动启动界面。
固件报告 `package_install_meta=1` 时，这两个命令可在末尾附加 Base64 编码的名称和版本
（UTF-8，解码后分别最多 128 和 64 字节）。缺失字段使用 `-`，带元数据的无卷
`FSINSTALL` 用 `-` 占据 epoch 位置。客户端从本地清单读取预览信息，事务仍以设备的
签名校验和安装结果为准。安装期间保持亮屏，调试输入和重启请求会收到
`install_in_progress`。设备短暂显示安装结果后自动回到原界面。显式中止或会话超时
会释放未提交的候选。

`package_legacy_update_volume=1` 表示 `PACKAGE install-volume` 也支持旧布局
应用的原位更新。客户端遇到 `PACKAGES volume=0` 时，通过 `PACKAGE paths`
取得原私有目录，并结合 `VOLUMES` 选择原来的卷；不能把 `0` 当作首个可用卷。
固件保留旧私有目录和媒体路径，校验新旧签名、发布序号及事务空间；指定其他卷
会拒绝更新。独立资源包需要先通过设备的移动功能升级存储布局。没有该能力的
旧固件仍使用 inbox/设备商城更新，不向任意空闲卷重装。

`PACKAGES` 的 `ambiguous=1` 表示同身份存在多份安装，默认更新会在传输前拒绝。
若旧客户端已把 SD 应用重复安装到内部旧布局，可明确指定原卷，例如
`pxadb package install app.pxa --volume sd --yes`。固件先验证并更新原卷的认证安装，
成功后将冲突的旧代码目录保留到 `pxa-state/retained-packages/`，不合并或删除两处
私有数据。目标卷缺少原认证安装、更新失败或仍有其他卷冲突时，不自动选择存档。
自动选择依据 HELLO 的 `transport=uart|usb-jtag|usb-cdc`，不会改变 USB
描述符、占用其他设备端口或将已挂载的文件系统暴露为 USB 磁盘。

网络传输需要设备已联网，且设备能够访问电脑的局域网地址和临时 TCP 端口。
电脑仅在通往设备的接口上临时提供该文件，用随机 URL 和设备 IPv4 限制访问，
退出或取消即关闭服务。控制命令仍通过串口发送；签名、每块及每文件摘要和
整个容器 SHA-256 的校验与串口路径相同。网络中断不提供跨会话续传。

协议扩展：

- `VOLUMES` 的 DATA 增加 `relative`、`state`、`unit`、`private_bytes`，用于
  目标选择和容量估算。`relative=.` 表示主挂载根；空值表示 PXADB 不可访问。
- `FSINSTALL <base64-path> <bytes> <sha256> <epoch>` 接收至该卷的
  `PXA/cache/store/.stream-<8位小写十六进制>`，持有此 mount epoch 至提交或取消。
- `NETINFO` 返回当前默认网络接口的 `ipv4`、`netmask`，未连接时返回错误。
- `FSFETCH <base64-http-url>` 仅用于尚未接收字节的 FSINSTALL，要求能力
  `stream_fetch=1`；禁止自动重定向，完成全部校验后返回 OK。
- `PACKAGE install-volume <epoch> <base64-path>` 提交已完成的候选目录。
  目标必须匹配当前接收器，提交后释放目录和卷租约。

`FSABORT`、会话结束和下次启动会清理尚未提交的私有接收目录，包含接收完成
但尚未安装的候选。提交前仍执行正常签名认证与安装事务。旧版本应用的回滚
副本、私有数据初始化和文件系统分配粒度仍占用空间，预检会计入这些开销。

# 板级性能测量

`tools/board.sh benchmark` 采集 PXADB 遥测，也可以离线重算已有采集。先在板上手动打开要测的应用和场景，再指定板型及连接端口。每次运行生成 `capture.json` 和 `report.json`，保存在本机忽略的板级测量产物目录。命令会打印产物目录。

## 采集

```sh
tools/board.sh benchmark espp4-a --port /dev/ttyACM0 \
  --workload '动画测试应用 v1，场景 A' --repeat 3 --seconds 2
```

默认的 `passive` 模式只查询板型、固件、活动应用、内存和固件提供的 FPS 快照。`--seconds` 是相邻查询组之间的等待时间。设备未声明 `perf-fps` 时，报告省略 FPS 快照。UART 波特率可用 `--baud` 指定，也可沿用 `PXADB_BAUD`。使用 `--warmup` 设置首次查询前的等待时间。

固件声明 `perf-raster` 能力时，可显式开启临时采样窗口。只在没有其他 PXADB 性能采样会话时使用，固件的 PERF 探针是全局的。

```sh
tools/board.sh benchmark espp4-a --port /dev/ttyACM0 --mode display \
  --workload '动画测试应用 v1，场景 A' --repeat 3 --seconds 2
```

- `display` 需要固件支持 `PERF START display`，它记录板级显示完成回调。指标覆盖已接入该回调的显示路径，包括相应的系统界面或应用内容。
- `game` 记录 GameRender 的 Host 栅格化耗时及不同 `FrameId` 的显示完成事件。普通界面刷新应使用 `display`。
- 两种模式都会暂时为 PERF 分配采样缓冲区，并在读取后释放。内存快照在释放该轮探针后查询。
- 探针缓冲区有容量限制。若报告有 `present_overflow` 或 `raster_overflow`，可缩短 `--seconds` 后重采。应用显示路径、完成回调与当前场景共同决定能取得哪些样本。

## 报告与比较

- `completed_frame_events` 是固件报告的完成事件数。`window_completed_fps` 以固件给出的 `window_us` 为分母。没有完成事件或固件未返回窗口时长时，省略该速率。`presentation_fps_snapshot` 来自固件自身 FPS 接口。
- `completion_interval_p95_us` 和 `completion_interval_p99_us` 来自相邻完成事件的间隔。它们描述完成节奏。`host_raster_p95_us` 和 `host_raster_p99_us` 来自 Host 栅格化时长。分位数采用最近秩，报告同时保留对应样本数。溢出的序列省略分布，发生应用绘制 Surface 切换的窗口省略时序统计。
- `sram_free_bytes`、`psram_free_bytes` 及对应的 `largest_bytes` 字段是采样时的剩余堆和最大空闲块。原始记录保留固件给出的内存域、历史最小剩余量和其他计数。监测启动瞬态或窗口内短时内存峰值需要专用 `MEMORY START` / `MEMORY STOP` 流程，见 [PXADB 固件性能诊断](../../pxadb2.md#firmware-performance-diagnostics)。

在相同应用版本、场景、显示方向与状态下重复采集，保持采样模式、窗口、预热、连接方式和电源条件一致。使用同一工作负载标签标识这组条件。跨板比较时按目标架构准备相同应用版本。采集在各轮之间核对活动应用身份及版本，在整组采样前后核对设备板型和固件标识，并保留固件的 ELF SHA-256。工作负载标签由执行者填写，应用版本相同也可能使用不同的构建。

```sh
tools/board.sh benchmark espp4-a --input "$candidate_capture" \
  --baseline "$baseline_capture"
```

`--input` 可读取本工具的 `capture.json`，也能导入 `tools/measure-device-display.py` 或 `tools/measure-device-gameplay.py` 已完成的 JSON 报告。导入时可用 `--workload` 标记旧数据。若旧报告缺少板型，导入使用命令行板型，报告的 `board_recorded` 会标示该板型来自命令行。比较参数可以来自同一块板的不同固件，也可以来自不同板型。

基准和候选需要相同的工作负载标签与探针模式。同一场景和方向内，先计算各轮指标的中位数，再给出候选中位数减基准中位数的差值。某个指标只在两组的所有重复中都有数据时才进入比较。原始采集保留每一轮样本及固件可提供的计数，报告标示溢出等影响指标的情况。

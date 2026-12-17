# Host 真机回归

本目录的探针针对支持 PXADB 测试控制、PSRAM 和送屏完成回调的官方整机。使用同一台设备、同一分区布局、相同配置与外部依赖，分别构建基线和候选版本。保存两份未插桩的 ELF、链接图、镜像、sdkconfig 和依赖锁。体积只比较未插桩的镜像。

在每份独立测试工程的最后（`project()` 之后）以绝对路径包含 `instrument.cmake`。测试构建为 `PERF START` 扩大两组 PSRAM 采样数组，限制为每组 24576 项。插桩同时记录首次可用目录刷新、PCM 渲染结果、音频任务栈余量与 DMA 堆余量。不要在发布固件中引入该 CMake 文件。启用测试控制前确认设备和数据备份，核对现有分区、芯片、操作端口和挂载策略。采样脚本不会刷机、格式化、安装应用或代替用户授权。

## 固定负载

下面使用 GameKit 2 和 S31。替换其他芯片时分别制作签名单架构 AOT 包。基线和候选使用同一个已验签文件。记录包的 SHA-256、发布者指纹和每份插桩 ELF 的 SHA-256。设备上的应用身份是完整的发布者指纹加 `:pxa-host-probe`。

```sh
out="$PWD/local/artifacts/host-regression/$(date +%Y%m%d-%H%M%S)"
mkdir -p "$out"
tools/app.sh build host-probe --board doit-gamekit-2 --target esp32s31 \
  --aot-only --source-root "$PWD/host/esp-idf/tests/guests" --output "$out/packages"
```

确认测试包身份没有占用已有安装或数据后，按设备的正常流程安装。运行 Host Probe，点击左上角灰色方块，在系统弹窗中决定是否授权播放。绿色表示已打开 24 kHz 单声道 PCM 通道，日志中的 `pcm_bytes` 还应持续增加。没有其他播放器或系统提示音时才将采样归因于本测试。

```sh
python3 host/esp-idf/tests/hardware/measure.py window \
  --port "$port" --serial "$serial" --publisher "$publisher" --elf "$elf_sha256" \
  --output "$out/windows"
```

默认三轮，每轮五分钟。每半秒在中心交替按下和抬起，核对中央色块响应。用 `--repeat 6` 可连续覆盖 30 分钟。每轮之间会从设备读取数据，期间保持 Guest 和播放会话不变。连续播放结束前再次确认 PCM 块数增加、`short` 无新增且设备没有重启。初始缓冲与主动关闭时的排空不计入播放窗口。安装共存测试另行记录，使用同一包、同一卷和同一传输方式，维持按下状态并检查输入样本、送屏间隔和欠载计数。

退出应用，确认没有其他前台任务后再运行稳定性测试。

```sh
python3 host/esp-idf/tests/hardware/measure.py cycles \
  --port "$port" --serial "$serial" --publisher "$publisher" --elf "$elf_sha256" \
  --output "$out/cycles"
```

先预热一次，再连续运行和停止 100 次。脚本等待应用进入目标状态，每次确认探针有画面后点击中央色块，让设备保持唤醒，保留原休眠设置。观察每次空闲后的 `memory`，逐类核对资源、内存预算、分配失败、片内最大连续块、DMA 和任务栈余量。发生异常时先检查当前前台身份和设备日志，再决定是否继续。测试结束后只清理本次安装的测试身份及文件。

## 读数与限制

- 输出目录必须尚不存在。`events.jsonl` 保存相对时间和设备日志，`result.json` 在每轮完成后原子更新。二者可能含设备信息，只存于本地。
- `frame` 的单位是微秒，按实际送屏完成间隔计算。首帧没有前一帧，完成数应比间隔数多一。任一环形数组溢出、显示面切换或输入未采到均使该轮无效。超过 80 Hz 的设备须先按采样时长调整测试容量。
- `input.visible_p95_us` 是设备直方图估计的输入采样到送屏完成延迟，包含长按期间的多次输入读取。现有协议另提供最大值，不提供输入 P99。帧间隔保留原值，可直接复算 P99。分别比较三轮 P95 的中位数。
- `request_to_first_us` 从开始采样起算，包括串口启动命令开销。桌面点击首帧须另测，经确认的启动器图标点击后检查实际 Guest 身份和送屏回调。冷启动按硬件复位、面板首帧可见日志、`catalog_ms` 与全部目标卷就绪分别记录。首次目录可用时 SD 扫描可能尚未完成。
- LVGL 测试、离线链接检查和模拟器只验证行为。以板级面板回调、实际堆与任务栈数据作硬件验收。

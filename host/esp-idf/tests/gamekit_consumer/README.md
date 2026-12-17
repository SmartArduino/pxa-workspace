# GameKit 2 独立 Host SDK 验收工程

组装器从锁定的离线 SDK 生成独立 EMBED 工程。工程使用产品自己的 LCD、UART 和 LVGL 事件循环，应用管理页来自 SDK。板侧只复制 ST7789V 面板驱动和所需纯头，保留源码及许可证。显示以 320×240 RGB565 绘制，按 GameKit 2 的方向转为 240×320 原生窗口后写屏。

## 构建

准备离线 SDK 的锁和归档、已缓存的 LVGL 9.6、FreeType、LittleFS、cJSON 和 ESP Audio Codec 组件，以及签名测试包。组装器只读取测试包，核对完整身份并计算 SHA-256。

```sh
python3 host/esp-idf/tests/gamekit_consumer/assemble.py \
  --lock /path/to/kit/pxa-host-sdk.lock.json \
  --managed-components /path/to/cached-managed-components \
  --output /path/to/new/artifacts/project \
  --identity "publisher-fingerprint:app-id" \
  --package /path/to/signed-test.pxa \
  --device-path /pxa/PXA/media/host-counter.pxa

source ~/esp/esp-idf/esp-idf-main/export.sh
export CCACHE_DIR=/path/to/new/artifacts/ccache
IDF_COMPONENT_MANAGER=0 idf.py -C /path/to/new/artifacts/project \
  -B /path/to/new/artifacts/build -DIDF_TARGET=esp32s31 reconfigure
IDF_COMPONENT_MANAGER=0 ninja -C /path/to/new/artifacts/build -j4
```

板上须已使用 GameKit 2 大应用分区表。验收固件只在实际检测到起点为 `0x10000`、大小为 `0x6f0000` 的 factory 应用分区，以及起点为 `0x700000`、大小为 `0x900000` 的 `pxa_data` LittleFS 时启用 Host。测试工程仅用于独立烧写 ABI 兼容的应用镜像，分区表、引导程序和数据由设备所有者管理。

本工程用 CPU0 上的 `app_main` 驱动 LVGL 和 UART，沿用官方板的 `CONFIG_PXA_RUNTIME_TASK_AFFINITY=1`。运行时和安装校验在 CPU1 执行。复用旧构建目录时检查生成的 `sdkconfig`，已有配置可能覆盖示例默认值。

## UART 验收

测试应用将 UART0 切换到 2000000 波特，早期启动日志仍使用原波特率。预置包路径和 SHA-256 必须与生成的固件匹配。固件开机只启动 LCD 和 UART。收到 `start` 后先以只读方式检查分区、预置包和测试目录，再使用该 LittleFS 内独占的 `/pxa/PXA/media/host-sdk-gamekit` 启动 Host。若测试目录已存在，本次启动即拒绝启用。该测试不启用分区格式化或扩容，也不清除 NVS 或挂载 SD。

| 命令 | 行为 |
| --- | --- |
| `start` | 启动 Host，并等待确认测试目录的应用目录为空 |
| `status` | 报告启动门禁、测试包状态、活动操作号和成功及失败的 LCD 传输数量 |
| `ui` | 列出当前屏幕与系统弹层中的可见标签和坐标 |
| `redraw` | 请求 LVGL 重绘整个屏幕 |
| `install` | 校验并复制专用包，模拟点击管理页的 Install |
| `approve` / `cancel` | 只响应当前测试包的原生安装确认 |
| `open` / `back` / `stop` | 打开测试包、送出 Guest Back 或请求正常停止 |
| `tap X Y` | 向当前可见的测试 Guest 注入一个 LVGL pointer 点击 |
| `uninstall` | 显式卸载本次启动安装的测试包 |
| `help` | 列出指令 |

安装结果通过 `completed kind=1 ... status=0` 确认，卸载结果使用 `kind=4`。卸载前应先验证 Guest Back，再确认应用已停止。如 SDK 在 Guest 活动时拒绝卸载，先发 `stop`，等待对应操作完成。测试只使用不含隐私数据的专用包。默认路径位于 PXADB 可写的内部公共媒体目录，便于恢复官方固件后清理。开始前确认预置包和测试子目录均不存在，结束时只清理本轮创建且已核对身份的文件和目录。不得清空整个媒体目录。

验收安装期间的响应时，在 `approve` 后间隔约 200 毫秒发送 `status`，收到上一条回复后再发下一条。目录被安装事务占用时，`catalog=-7` 表示 `PXA_STATUS_WOULD_BLOCK`。此时以 `pending` 跟踪同一操作，等匹配的 `completed` 和目录更新后再检查 `installed`。同时记录串口往返时间、`flushes` 和 `errors`。串口往返时间含命令处理和传输时间，不能代替触摸到送屏的测量。

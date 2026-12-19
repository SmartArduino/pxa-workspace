# PXA 板级适配

先确认谁拥有设备主界面。**保留产品首页和导航**时，走[已有固件接入](../../pxa-esp-host-sdk.zh-CN.md)，在已有页面里调用应用管理接口。**让 PXA 桌面接管设备**时，在工作区添加一块板，按下面的步骤操作。已有独立 IDF 工程也可以[直接使用 PRODUCT](../../pxa-esp-host-sdk.zh-CN.md#独立整机工程)。

## 从哪里开始

| 已有条件 | 选择 | 你需要提供 |
| --- | --- | --- |
| BSP 已启动 LVGL | [existing-lvgl](existing-lvgl.md) | 原显示对象、原锁和输入设备 |
| 有 SPI 屏，尚未启动 LVGL | [spi-lcd](displays.md#spi-屏) | 面板与 IO 句柄、背光和输入，附标准 ST7789 示例 |
| RGB 并口屏 | [rgb-lcd](displays.md#rgb-并口屏) | 面板时序、帧缓冲和扫描配置 |
| ESP32-P4 的 MIPI-DSI 屏 | [mipi-dsi](displays.md#mipi-dsi-屏) | DSI 总线、DPI 面板和供电时序 |
| 已有单独的硬件启动函数 | `minimal` | 在 `InitializeBoard()` 中返回可用的 RGB565 显示，默认使用 `esp_lvgl_port` 的锁 |
| 需要自己的任务、锁或直出 | [custom](tuning.md#专用显示路径) | LVGL 调度、锁、输入和刷新完成。自有合成器要替换默认合成器 |

若产品使用 SmartArduino ESPP4-A 模组，可直接参考[同模组载板适配](../../../firmware/boards/espp4-a/README.md#增加一块使用同款模组的载板)。
[RT-PXA](../../../firmware/boards/doit-rt-pxa/README.md) 展示了如何复用 DSI、PPA、音频和 SDIO 驱动，同时独立配置按键、供电、背光与 USB。

先在工作区根目录看一块现成的板。前三条命令无需 ESP-IDF，最后一条需要主机 C++ 编译器。

```sh
tools/board.sh list
tools/board.sh inspect lilygo-t-deck
tools/board.sh check doit-rt-pxa
tools/board.sh test lilygo-t-deck
```

`list` 中的 `locks` 列显示仓库中的 IDF 依赖锁，`profiles` 列显示可选调优档位。依赖锁只记录组件版本。请以板级说明确认硬件修订和真机验证情况。`inspect` 输出检查结果供排查，`check` 在有未完成项时返回非零。两者都支持 `--json`。

`test` 优先运行 `tests/test_host.sh`，也可用 `--suite test_rotation.sh` 选择该板列出的脚本。载板没有自己的测试脚本时，工具会使用共享组件的测试。例如 `tools/board.sh test doit-rt-pxa` 会先检查 RT-PXA 的配置，再运行 ESPP4-A 的共享测试。`inspect --json` 中的 `test_board` 标明脚本来源。

## 从新目录到第一帧

以 ESP32-S3、SPI LCD 为例。需要 Python 3.10 以上和 Bash。构建前按[工具链说明](../adding-a-board.md#esp-idf-版本)加载对应的 ESP-IDF。

```sh
tools/board.sh new my-board --target esp32s3 --template spi-lcd --reference pai-touch
tools/board.sh check my-board
```

第一次检查应失败。生成器不会覆盖已有目录。`--reference` 在 README 中链接参考板，原理图、引脚、分区和驱动由新板自己确认。**仅在全新、空白、16 MiB、无 OTA 的板子上**，创建时可以额外指定 `--layout blank-16m`，生成一份[示例分区表](../../../firmware/templates/blank-16m.csv)。已有硬件保留其实际布局。

1. 填好 `board-port.json`。下表说明哪些值会进入生成的头文件。
2. 检查 `sdkconfig.defaults`、`partitions.csv` 和板级 `idf_component.yml`。按[存储说明](../adding-a-board.md#flash-与存储)准备有效的 LittleFS、字体及发布者信任配置。
3. 实现 `src/hardware.cc`。按[显示教程](displays.md)或[已有 BSP 教程](existing-lvgl.md)接入。先验证色条、背光与输入，确认真实硬件函数已实现后再移除 `#error PXA_BOARD_BRINGUP_REQUIRED`。
4. 保留 `src/board.cc` 的单一入口。板端无需另写 `app_main` 或再调用一次 `pxa_product_start`。
5. 运行以下检查并完成构建。这里假设使用 IDF 6.2，其他版本按实际目录替换。

```sh
tools/board.sh check my-board
tools/firmware.sh my-board build
tools/board.sh check my-board --build-dir build/firmware/idf-6.2/my-board
```

最终检查还会对照构建目录中的板名、芯片、存储标签和挂载点，按默认分区表计算最小应用槽剩余空间。若启用了另一个 Flash 布局，工具会要求另行核实。静态检查无法确认接线、驱动实现或设备中的现有数据。烧录前继续阅读[首次启动与应用验收](../adding-a-board.md#第六步-首次启动与日常升级)。

## 硬件清单怎么填

| 字段 | 含义 |
| --- | --- |
| `schematic`、`power`、`storage` | 填写硬件版本、供电和复位步骤、内部卷与外部存储的用途 |
| `flash_mb`、`psram_mb` | 整数，单位 MiB。确认 Flash 大小选项和 PSRAM 总线、速度、内部 RAM 预留 |
| `display.controller`、`bus` | 记录实际驱动和总线。托管屏模板会检查 `Spi`、`Rgb` 或 `Dsi` |
| `display.width`、`height`、`dpi` | LVGL 逻辑视口和密度。生成 `board_config::width`、`height`、`dpi`，供显示与桌面共用 |
| `display.rotation`、`rgb565_byte_order` | 记录物理安装角度 0、90、180、270 和颜色数据字节序。角度生成 `board_config::rotation`，由 BSP 决定如何转换坐标和镜像。字节交换只做一次 |
| `pins` | 对象。键为小写信号名，例如 `mosi`，值为实际 GPIO 整数。生成 `board_config::gpio_mosi`。共用总线的同一根线只声明一次 |
| `bsp_pin_map` | `existing-lvgl`、`minimal`、`custom` 可填写 BSP 引脚表版本和位置。所有引脚都由 BSP 管理时，`pins` 可以为 `{}` |
| `input` | 输入设备数组，如 `["GT911", "home"]`。只验证显示时显式填 `[]`，不能据此判定交互已通过 |

构建阶段从清单生成私有 `pxa_board_config.h`，验证芯片能否使用所列 GPIO。管脚方向、启动绑带、Flash/PSRAM 占用和电压仍需按原理图核对。既有手写板型可以继续直接维护 C++ 配置，无需补一份 JSON。

## 更新已生成的板型

如果板型使用早期模板，在 `board.cmake` 中将 `PXA_BOARD_SDKCONFIG_BASE` 指向
`${CMAKE_CURRENT_LIST_DIR}/../../sdkconfig.reference-ui.defaults`。自定义的基础配置保持原样。
使用原版 ST7789 辅助函数的板型可以换成 `#include <pxa_board_common/st7789.h>`，
用 `pxa_board_common::St7789` 和 `pxa_board_common::StartSt7789`，编译通过后再移除本板的重复副本。
已有面板时序或命令序列的定制实现仍由本板维护。

## 后续维护

- [输入、音频、电源和存储](peripherals.md)讲解职责、启动顺序和实际参考板。
- [配置、性能和专用送屏](tuning.md)说明如何加资源档位，何时保留 BSP 专用路径。
- [真机测量](performance.md)说明如何对比相同场景和应用版本的采样。
- [完整适配与排查](../adding-a-board.md)覆盖工具链、分区、烧录、应用安装和重启验收。

使用 Agent 时，用下列命令**代替**同名板的 `tools/board.sh new`。两者使用同一套模板，Agent 还会检查修改范围。先看本板的 `AGENTS.md`，只改本板和对应的模拟器配置。新板检查和构建完成后再结束范围。

```sh
python3 deps/pxa-system/ai/agent.py board init my-board --target esp32s3 --template spi-lcd
# 完成硬件适配后执行
python3 deps/pxa-system/ai/agent.py board check my-board
python3 deps/pxa-system/ai/agent.py board build my-board --profile balanced
python3 deps/pxa-system/ai/agent.py scope check
python3 deps/pxa-system/ai/agent.py scope end
```

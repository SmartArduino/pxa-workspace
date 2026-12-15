# DOIT ESP32-S31 DevKit

Board ID：`doit-esp32s31-devkit`。使用 ESP-IDF 6.2、ESP32-S31、16 MiB Flash，
CPU 320 MHz、16 MiB Octal PSRAM 250 MHz。按 `docs/ESPS31-32_DevKit_v1.0.pdf`
接线，屏幕为 ST7102、480×854、4.96 英寸，界面密度设为 240 DPI。

应用从 Flash 执行，PSRAM 用于显示帧缓冲、系统和应用运行。16 MiB 工厂镜像使用
可按需读取的 `noto_sans_cjk_common.ttf`。从紧凑镜像升级时可传输同一工厂 TTF 到
`/pxa/system/fonts/`，重启后优先加载 TTF，省去 WOFF 解压后的常驻内存。

板级构建默认启用蓝牙，系统设置可扫描经典蓝牙和 BLE 设备。已有构建配置若覆盖了
板级默认值，使用新的 `PXA_FIRMWARE_BUILD_ROOT` 重新生成配置。ESP-IDF 的蓝牙控制器
子模块需使用 SDK 源码指定的版本。

## 接线与共享引脚

| 功能 | GPIO |
| --- | --- |
| 共用 I2C0 SDA / SCL | 0 / 1 |
| LCD SPI SDA / SCL / CS / SDO | 0 / 1 / 61 / 60 |
| LCD 与触摸共用 RESET | 9 |
| LCD RGB565 B3–B7 | 57 / 7 / 5 / 6 / 8 |
| LCD RGB565 G2–G7 | 51 / 52 / 53 / 54 / 55 / 56 |
| LCD RGB565 R3–R7 | 36 / 35 / 34 / 33 / 50 |
| LCD DE / PCLK / HSYNC / VSYNC | 44 / 43 / 42 / 40 |
| 背光 LP3321 EN，高有效 PWM | 37 |
| 触摸 INT | 38 |
| ES8311 MCLK / BCLK / LRCK | 49 / 48 / 46 |
| ES8311 MCU DOUT / DIN | 47 / 45 |
| NS4150 功放使能，高有效 | 39 |
| SDMMC CLK / CMD / D0 / D1 / D2 / D3 | 24 / 25 / 20 / 21 / 22 / 23 |
| SD 电源使能，低有效 | 14 |
| UART0 TX / RX，CH340X USB-Uart | 58 / 59 |

GPIO0/1 同时连接屏幕控制 SPI、触摸 I2C、音频 I2C 和摄像头 SCCB。
启动时先用开漏 GPIO 发送屏幕的 9 位 SPI 命令，结束后保持 CS 为高、恢复总线，
再创建 I2C0。运行中不再发送屏幕 SPI 命令，触摸初始化不重复复位共用的 GPIO9。
原理图的 `LCD_MOSI` 实际连接模组 SDO，GPIO60 保留为输入，不作为数据输出。

BOOT 与 LCD_CS 共用 GPIO61，固件以开漏方式释放片选，避免按键对推挽输出短路。
BOOT 只用于复位下载，运行中不要按住：它会选中屏幕，使其他 I2C 流量进入屏幕
SPI 接口。系统操作使用触摸导航和 PXADB，不将 BOOT 注册为返回或 Home 键。

## 显示、触摸与音频

屏幕命令表沿用仓库中经过 Apache-2.0 授权的 ST7102 寄存器配置，与所提供的
`r050hx_st7102_480x854.c` 表一致；通过 SPI 控制、RGB 并行送像素。
总线连接各通道的高位，面板使用 24 位输入格式。LCD 外设配置 24 个输出时隙，
8 个未接引脚设为 NC，由硬件将 RGB565 帧缓冲转换为 RGB888 后输出；不能将
24 位面板格式与 16 位外设时隙混用。
PCLK 下降沿输出。两套配置均使用垂直同步/后肩/前肩 5/9/156，854 条有效行和 1024 条总行。
随板时序图的前肩为 193 行、总计 1061 行，在 36 MHz 下提供约 3.03 ms 的垂直前消隐。
默认配置使用随板图的水平时序，并降低 PCLK，让 156 行前肩提供接近的消隐时间。

| 配置 | PCLK | 水平同步/后肩/前肩 | 理论刷新率 | VFP 时间 |
| --- | --- | --- | --- | --- |
| 默认 | 28.8 MHz | 5/40/40 | 49.779 Hz | 3.060 ms |
| `-DPXA_DOIT_S31_PANEL_LONG_VFP=OFF` | 36 MHz | 5/40/61 | 59.994 Hz | 2.539 ms |

启动日志打印时序设置，运行日志报告从 VSYNC 中断测得的刷新率。

原生竖屏下，LVGL FULL 模式直接绘制两个 PSRAM 帧缓冲，合成 PXA Surface 与系统覆盖层后提交。
应用可通过 PXA Window 请求横屏（854×480）或反向显示。旋转时，LVGL 在按需分配的
约 0.78 MiB PSRAM 缓冲中合成逻辑画面，再旋转到空闲的原生扫描缓冲。回到原生竖屏时释放该缓冲。
RGB DMA 直接扫描 PSRAM 中的整帧。提交后等待 S31 的 DMA 链表切换事件，再使用另一帧缓冲绘制。
VSYNC 独立计时，截图在缓冲交接后的两个 VSYNC 后读取并按逻辑方向输出。首帧完成前保持背光关闭。

触摸使用硬件 I2C0、7 位地址 `0x55`、400 kHz。初始化确认控制器已进入 Normal 状态。
高优先级采样任务使用内部 SRAM，固定在分配 GPIO、I2C 和 VSYNC 中断的 CPU 核心。
GPIO38 下降沿唤醒任务，任务按 VSYNC 定位前消隐期，由微秒定时器唤醒后直接读取坐标报告。
剩余时间不足时改到下一帧读取。设置 16 位寄存器地址后发送 STOP，等 5 µs 再独立读取。
LCD 与触摸共用 GPIO9，只在初始化时共同复位。报告头、固定触点槽位及尾部校验字节一次读取，
仅校验通过的新坐标报告更新触点。非坐标事件不视为抬手。坐标按报告范围映射到面板，再换算到当前逻辑方向。
界面暂时忙于渲染时合并连续移动样本，保留按下和抬起事件。
切换方向时取消进行中的触摸手势，等待抬手后再接收新手势。
独立的 6 针触摸排线必须接入 JP4；仅接 40 针 LCD
排线无法读取触摸，补接后需重启。读取固件报告的坐标范围和触点数，最多保留 10 个固定
触点槽位；抬起或交叉时不重新编号。连续读取失败 150 ms 后取消手势。
不链接资料 ZIP 内的 Linux 驱动，不新增 copyleft 系统依赖。

读到版本、分辨率和触点数仅表示报告接口可访问；还须确认扫描计数器持续递增，
并能产生真实触点。计数器停滞时检查模组状态、共享复位与厂商提供的配套 TP FW/CFG。
FW/CFG 必须匹配本模组，不能使用驱动包中其他分辨率模组的通用内嵌固件。

ES8311 使用地址 `0x18`、外部 MCLK、16 kHz/16 位双声道 I2S。
单声道播放复制到两个时隙，音量通过 codec 控制；麦克风在应用获得权限并打开资源后
才启用 RX。初始化失败时仍可使用显示和 PXADB。

SD 使用 slot 0、四线、20 MHz，启动时探测一次 FAT16/FAT32 卡，挂载到 `/pxa/sdcard`，
在文件管理器根目录显示为 SD 卡。
卡检测未连接，不支持热插拔；挂载失败不会格式化卡。没有电池检测和充电状态信号，
不发布电池百分比或软件断电能力。


## 面板现场比较

`-DPXA_DOIT_S31_PANEL_DIAGNOSTICS=ON` 仅用于板级排查，默认关闭。
启用后，PXADB 测试键 `volume-up` 切换 PCLK 输出极性，`volume-down`
在初始 PCLK 与 30/24/20 MHz 间循环，`home` 依次切换系统界面/纯黑/中灰/高对比图案，
`back` 依次切换 75/25/5% 背光；这些诊断键会替代通常的系统测试键行为。
诊断期间保持显示活动，不修改保存的暗屏设置。每次复位恢复基准参数。
电压、VCOM 和 Gamma 表保持原值，比较结果须观察实体屏幕；帧缓冲截图不能
证明实体屏幕的残影或边缘发白已消除。恢复普通构建时显式传入
`-DPXA_DOIT_S31_PANEL_DIAGNOSTICS=OFF`。

## 摄像头接口

JP1 标注为 DVP-OV5640；D0–D7 为 13/11/10/12/15/17/18/4，
VSYNC/HSYNC/MCLK/PCLK 为 2/3/19/16。RESET 经电阻拉高，PWDN 拉低，均未接 MCU。
固件在共享 I2C0 上以 100 kHz 读取 SCCB 地址 `0x3c` 的芯片 ID。读到 GC2145 的
`0x2145` 后才发布相机接口。预览和拍照使用 10 MHz MCLK 下的 320×240 YUYV422。
预览直接转换为 RGB565，拍照由板端编码为 JPEG。相机应用首次使用时需授权。
所给 `ST2510-DJ-05-20A6-A-V2` 资料标注 BF20A6，24 针排布与 JP1 不同，
连接前须核对供电、地、SCCB、时钟和数据线的引脚位置。

## 构建与烧录

应用分区位于 `0x10000`，大小 6 MiB。LittleFS `pxa_data` 位于 `0x610000`，
大小 `0x9F0000`（9.94 MiB），挂载到 `/pxa`。
旧布局的 `pxa_data` 从 `0x510000` 开始，扩大的应用分区会覆盖其前部。
迁移旧设备时，先备份 `/pxa`，再烧录引导程序、分区表及应用，并将数据恢复到新布局。

从仓库根目录执行，串口使用本板的 USB-Uart：

```sh
source "$HOME/esp/esp-idf/esp-idf-main/export.sh"
tools/firmware.sh doit-esp32s31-devkit build
tools/firmware.sh doit-esp32s31-devkit flash --port /dev/ttyUSB0 --baud 921600
tools/firmware.sh doit-esp32s31-devkit monitor --port /dev/ttyUSB0 --baud 921600
```

ROM 控制台为 115200；应用控制台和 PXADB 为 921600。
构建使用 `build/firmware/doit-esp32s31-devkit/`，依赖锁由 Component Manager
生成到 `firmware/dependencies.lock.doit-esp32s31-devkit`。
开发入口 `tools/dev.sh device --board doit-esp32s31-devkit <app> --port /dev/ttyUSB0`
自动选择 S31 AOT 目标和串口波特率。

首次部署可生成包含中文字体的镜像并写入 `pxa_data`，该操作会替换分区内容。

```sh
artifact_dir="local/artifacts/doit-esp32s31-devkit/$(date +%Y%m%d-%H%M%S)"
mkdir -p "$artifact_dir"
tools/factory.sh image doit-esp32s31-devkit --output "$artifact_dir/pxa-data-font.bin"
python -m esptool --chip esp32s31 --port /dev/ttyUSB0 --baud 921600 \
  write-flash 0x610000 "$artifact_dir/pxa-data-font.bin"
```

确认设备已采用新布局后，日常更新可使用 `app-flash`。模拟器 profile 为
`simulator/profiles/doit-esp32s31-devkit.toml`，与实机共用分辨率、密度及导航布局。

板级测试运行 `bash firmware/boards/doit-esp32s31-devkit/tests/test_host.sh`，
覆盖合成、透明覆盖层、触摸槽位、报文错误和扫描边界；运行产物写入 `local/artifacts/`。

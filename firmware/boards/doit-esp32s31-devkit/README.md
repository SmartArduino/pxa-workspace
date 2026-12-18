# DOIT ESP32-S31 DevKit

Board ID：`doit-esp32s31-devkit`。使用 ESP-IDF（`>=6.2,<7.0`）、ESP32-S31、16 MiB Flash，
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

### ST7102 上电与复位

屏幕命令表沿用仓库中经过 Apache-2.0 授权的 ST7102 配置。GPIO9 按高、低、高
分别保持 100、100、120 ms。EN 复位后若有背光却黑屏或白屏，先对照同一次启动的日志和实屏。
背光、音频和 VSYNC 正常只能证明相关外设在运行。

- SPI9 仍拥有 GPIO0/1 时读取电源状态和像素格式。仅在 `0x94/0x77` 时补发普通显示命令
  `0x13`，等待 25 ms 后重新读取状态。正常组合为 `0x9C/0x77`。移交给 I2C0 后不再发 SPI。
- RGB 启动后，先确认触摸身份。只有每次均处于 Normal 状态且三次成功读到扫描计数为零，
  才释放触摸设备、I2C0 和 RGB 面板，重新执行整套初始化，最多重试两次。读失败不能当作零。
- 复位重试必须先于 LVGL 绑定帧缓冲、相机探测和音频初始化。删除面板会释放两个帧缓冲。
  运行中遇到触摸错误时不要拉低 GPIO9，也不要为了单个设备重建共享总线。

### RGB 数据与时序

面板 `COLMOD=0x77`，物理接线仅使用各通道的高位。S31 以 16 位 RGB565 直接输出，
保持原始像素顺序。启用 RGB888 扩展或额外按 `x ^ 3` 倒序可能导致文字竖笔画破碎。
LCD PCLK 下降沿输出，GPIO43 驱动强度为 `GPIO_DRIVE_CAP_0`，数据引脚保持 `GPIO_DRIVE_CAP_2`。

**常规固件按原理图直出 RGB565，启动日志应显示 `route=native565`。**
开机后检查商城图标为蓝色、相机图标为深灰蓝色。若文字清楚但商城图标变粉，
应先核对 GPIO 路由。冷启动时强制轮换三通道会让蓝色变红、红色变绿、绿色变蓝，
还会丢掉绿色最低位。不要同时修改 LVGL、相机转换和屏幕路由。

`PXA_DOIT_S31_PANEL_COLOR_COMPENSATION` 默认关闭，只有同时启用面板诊断时才生效，
用于对照曾出现的红、绿、蓝色条变成蓝、红、绿的情况。即使旧 CMake 缓存中保留了
`ON`，普通版也按原理图输出。日志中的 `MADCTL` 来自面板寄存器 0x0B，
其 BGR 位只能反映红蓝交换，无法识别三通道轮换。电源状态和像素格式正常也不能证明颜色正确。

垂直同步、后肩、前肩固定为 **5/6/159**。原先 5/9/156 会让这块屏底部约 3 行回卷到顶部。
把 3 行从后肩移到前肩，保持 854 行有效区、1024 行总长。不要通过平移触摸坐标补偿整帧回卷。

| 构建选项 | 请求 PCLK | 水平同步/后肩/前肩 | 理论刷新率 | 理论 VFP 时间 |
| --- | --- | --- | --- | --- |
| `PXA_DOIT_S31_PANEL_LONG_VFP=ON`（默认） | 28.8 MHz | 5/40/40 | 49.779 Hz | 3.119 ms |
| `PXA_DOIT_S31_PANEL_LONG_VFP=OFF` | 34.7136 MHz | 5/40/40 | 60 Hz | 2.588 ms |

两档每行 565 个时钟。硬件分频可能使实际刷新率略有偏差，按 VSYNC 日志核对。
50 Hz 留给触摸重试的时间更多，60 Hz 缩短两次采样的间隔。UI 和相机帧率单独计算。

原生竖屏下，LVGL FULL 模式直接绘制两个 PSRAM 帧缓冲，合成 PXA Surface 与系统覆盖层后提交。
应用可通过 PXA Window 请求横屏（854×480）或反向显示。旋转时，LVGL 在按需分配的
约 0.78 MiB PSRAM 缓冲中合成逻辑画面，再旋转到空闲的原生扫描缓冲。回到原生竖屏时释放该缓冲。
RGB DMA 直接扫描 PSRAM 中的整帧。提交后等待 S31 的 DMA 链表切换事件，再使用另一帧缓冲绘制。
VSYNC 独立计时，截图在缓冲交接后的两个 VSYNC 后读取并按逻辑方向输出。首帧完成前保持背光关闭。

### 触摸和共享 I2C0

触摸使用硬件 I2C0、7 位地址 `0x55`、375 kHz。GPIO0/1 和 INT GPIO38 开启输入迟滞。初始化确认控制器已进入 Normal 状态。
高优先级采样任务使用内部 SRAM，固定在分配 GPIO、I2C 和 VSYNC 中断的 CPU 核心。
GPIO38 下降沿唤醒任务，任务按 VSYNC 定位前消隐期，由微秒定时器唤醒后直接读取坐标报告。
每次都按完整寻址估算时间。5 点报告在前消隐开始约 400 µs 后读，预留 1306 µs，
结束前留 150 µs。降低总线频率会增加占用时间，改动时同时测试 60 Hz 和 75 字节的 10 点包。

1. 首次写 16 位寄存器地址，发送 STOP，等 5 µs 再读取。5 点报告一次收满 40 字节，
   拆成 32+8 可能提前释放 INT。不要按当前按下的手指数缩短报文。
2. 上一包是有效坐标且相隔不足 100 ms 时可直接收包。访问其他触摸寄存器后必须清除地址缓存。
   连续两次复用失败后，本次运行固定恢复完整寻址。
3. 传输错误、校验失败或全 FF 时，仅在 INT 仍低且本窗口还容得下完整事务和 50 µs 余量时
   重新寻址重试一次。INT 已释放时不要补读或伪造抬手。
4. GC2145、ES8311 的 100 kHz 寄存器操作在进入 I2C 驱动前避开前消隐及之前的 1 ms，
   单次等待设 6 ms 上限。配置期间推迟空闲健康检查，真实触摸仍优先。DVP 和 I2S 数据不等待 VSYNC。

报告头、固定触点槽位及尾部校验字节一次读取，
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

空闲时查看串口 `Touch` 累计值的增量。`bus` 是传输错误，`invalid` 是收到的无效报告，
`crc` 是其中的校验失败。`retry` 和 `recovered` 分别记录重试和重试得到的有效坐标。
`errors` 是本轮最终读取失败次数。`window`、`late`、`overruns` 分别表示未等到窗口、
开始某阶段前剩余时间不足、接收完成时超窗。不能只凭一个校验错误判定 I2C 总线死锁。

### 音频与存储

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
高对比图案中，红、绿、蓝应从左到右排列。顶部青色、底部红色的阶梯从左到右由 1 行增至 20 行，
用于检查上下回卷。诊断期间保持显示活动，不修改保存的暗屏设置。每次复位恢复基准参数。
电压、VCOM 和 Gamma 表保持原值，比较结果须观察实体屏幕；帧缓冲截图不能
证明实体屏幕的残影或边缘发白已消除。恢复普通构建时显式传入
`-DPXA_DOIT_S31_PANEL_DIAGNOSTICS=OFF`。

## 摄像头接口

JP1 标注为 DVP-OV5640；D0–D7 为 13/11/10/12/15/17/18/4，
VSYNC/HSYNC/MCLK/PCLK 为 2/3/19/16。RESET 经电阻拉高，PWDN 拉低，均未接 MCU。
固件在共享 I2C0 上以 100 kHz 读取 SCCB 地址 `0x3c` 的芯片 ID。读到 GC2145 的
`0x2145` 后才发布相机接口。预览和拍照使用 10 MHz MCLK 下的 320×240 YUYV422。
预览直接转换为 RGB565，拍照由板端编码为 JPEG。相机应用首次使用时需授权。
每次打开相机都在 DVP 初始化后将 GPIO19 的驱动强度设为 `GPIO_DRIVE_CAP_0`。
为 GC2145 创建寄存器表副本，配置时保持 `0xF2=0`，只改第 0 页的 `0x24` 和 `0x86`。
前者降到最低驱动，后者仅置 bit3 以便在行消隐时停止输出 PCLK，保留同步极性。
当前表开流前应回读 `drive=0x00 sync=0x0b pre-stream=0x00`。传感器保留格式指针，
释放传感器后才能释放副本。升级 SCCB 组件时检查组合读以及分离的地址、接收回调。

预览期间即使没有密集的寄存器操作也可能出现校验错误。降低输出驱动和减少空闲时钟边沿
能减少这类错误，但尚未通过波形确认具体干扰路径。若异常仍随相机开关变化，应在触摸排线端
对照测量 SDA、SCL、供电与相机 PCLK，区分传输错误和调度超窗。

所给 `ST2510-DJ-05-20A6-A-V2` 资料标注 BF20A6，24 针排布与 JP1 不同，
连接前须核对供电、地、SCCB、时钟和数据线的引脚位置。

## 改动后的回归检查

- 先运行板级主机测试。修改显示时序、GPIO 矩阵、触摸或相机配置后，分别构建默认档和 60 Hz 档。
  CMake 会保留上次的开关值，切回默认档时显式指定三个选项。每次重新构建会覆盖同目录下的上一版。
- 分别断电重上电、多次按 EN，并在发生自动重试后观察首帧、实屏颜色、边缘和扫描计数。用诊断图案检查通道和回卷，
  再切回系统界面检查小字、四角点击及旋转。帧缓冲截图无法验证物理引脚映射。
- 多次开关相机，连续画圈、快点及多指交叉，检查预览行序、触点轨迹和抬手。
  再叠加播放、调音量、授权录音和 SD 读写，对照相机关闭时的错误增量与扫描频率。
  若校验失败但传输成功，也要保留原始错误统计。

```sh
tools/firmware.sh doit-esp32s31-devkit build -DPXA_DOIT_S31_PANEL_LONG_VFP=OFF -DPXA_DOIT_S31_PANEL_DIAGNOSTICS=ON -DPXA_DOIT_S31_PANEL_COLOR_COMPENSATION=OFF
tools/firmware.sh doit-esp32s31-devkit build -DPXA_DOIT_S31_PANEL_LONG_VFP=ON -DPXA_DOIT_S31_PANEL_DIAGNOSTICS=OFF -DPXA_DOIT_S31_PANEL_COLOR_COMPENSATION=OFF
```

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
构建使用 `build/firmware/idf-<major.minor>/doit-esp32s31-devkit/`，依赖锁由 Component Manager
生成到 `firmware/boards/doit-esp32s31-devkit/idf-<major.minor>.lock`。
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
覆盖合成、旋转、启动零计数确认、双档扫描与触摸窗口、坏包回退及 GC2145 分页配置。运行产物写入 `local/artifacts/`。

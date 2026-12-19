# DOIT GameKit 2 (V2.0)

维护中的 GameKit 板型，Board ID 为 `doit-gamekit-2`。ESP32-S31、ESP-IDF 6.2 或 6.3、
16 MiB Flash/PSRAM，默认 CPU 320 MHz、PSRAM 250 MHz。
硬件依据 [V2.0 原理图](docs/SCH_V2.0_2026-11-10.pdf) 和
[电池采样参考参数](docs/lQLPJyFyvbjorynNAXzNAXqwZ-qFYo92tusKxAFeuE7wAA_378_380.png_720x720.jpg)。

安装前请核对机身标注的 V2.0。不同版本的引脚和电源电路有差异，固件不能混刷。

## 接线与外设

| 功能 | GPIO / 配置 |
| --- | --- |
| ST7789V LCD SCLK / MOSI / CS / DC / RESET | 12 / 11 / 10 / 9 / 8 |
| 背光 PWM，高有效 | 7 |
| MAX98357A BCLK / LRCLK / DIN | 4 / 5 / 6 |
| 四线 SDMMC CLK / CMD / DAT0 / DAT1 / DAT2 / DAT3 | 24 / 25 / 20 / 21 / 22 / 23 |
| 上 / 下 / 左 / 右 | 45 / 42 / 44 / 43 |
| A / B / X / Y | 2 / 17 / 1 / 3 |
| START / SELECT / L / R | 39 / 40 / 46 / 0 |
| MENU / RETURN | 19 / 18 |
| FT6336U SDA / SCL / INT / RESET | 13 / 14 / 15 / 16 |
| 系统 I2C SDA / SCL，预留 | 34 / 33 |
| LED2，低有效 | 47 |
| VBAT_ADC，ADC1 channel 7 | 49 |
| USB_POWER，USB 接入为低，拔出为高 | 51 |

显示为 320×240 RGB565、125 DPI、无安全边距、默认无底部导航栏。LCD 使用
ST7789V TN 初始化和 80 MHz SPI，面板按小端 RGB565 接收，保持 240×320 原生扫描顺序。直出视频可用 PPA 一次完成 YUV420 转色、缩放及旋转。普通 RGB565 画面沿用 PPA 旋转，PPA 不可用时使用分块软件旋转。显示任务轮换接收两块 PSRAM 输出缓冲区。SPI2 可直接读取首地址和长度均按 64 字节对齐的整行像素，窄窗口、未对齐的区域及片内 DMA 路径仍使用独立缓冲区。触摸为 FT6336U，地址
`0x38`，原始 240×320 坐标映射为 `(y, 239-x)`。配置
`CONFIG_PXA_DOIT2_LCD_FLIP_180` 可同步翻转显示与触摸。小范围界面刷新使用
ST7789V 原生窗口送屏。默认 SPI2 从 PSRAM 分段读取，每次最多 64 行，
一帧分 5 段。关闭 `CONFIG_PXA_DOIT2_LCD_PSRAM_DMA_DIRECT` 后改用 4 行片内 DMA。

LCD 命令和像素传输均采用中断完成通知。等待超过 250 ms 或传输报错时，
显示任务复位 LCD，重新初始化并补发全帧。若 SPI 驱动尚未归还传输描述符，
先保留原 DMA 缓冲区，约 2 秒后再试。直读时，驱动归还描述符前不得复用对应的输出帧。重试仍拿不到 SPI2 完成结果时，
尝试把同一对时钟和数据引脚切换到备用 SPI3，改用独立的 4 行片内 DMA。
切换后本次开机一直使用 SPI3。该路径依赖 SPI3 空闲、DMA 通道和可用片内内存。
备用通道不可用时保留周期重试，不主动重启整机。
部分屏幕可以通过共享数据线回读电源模式、方向和像素格式。连续两次读到
符合初始化配置的值后才启用状态检测，随后连续三次异常才触发复位。
不支持回读的屏幕仍有传输错误检测。状态寄存器不能验证实际画面内容。
单绘制单元配置下，LVGL 软件绘制直接在带 FreeRTOS 锁的界面任务中执行。
可用 `-DPXA_GAMEKIT2_INLINE_DRAW=OFF` 切回 LVGL 的独立绘制线程。

MAX98357A 为 48 kHz、16 位双声道 I2S。SD 卡使用四线 SDMMC，最高协商到
40 MHz。尝试高速切换后挂载失败会以 20 MHz 重试，挂载日志记录实际频率。
支持 FAT16/FAT32，显示路径 `/sdcard`，实际挂载 `/pxa/sdcard`，不自动格式化，
不提供热插拔。内部 LittleFS `pxa_data` 保存系统资源、应用和存档。有 SD 卡时，
系统可校验并迁移字体及许可证到 `/sdcard/PXA/system/fonts`，再回收内部字体副本。
商城安装新应用时，确认框优先选择可用且空间充足的 SD 卡。已安装应用在原位置更新。
LED2 通过 `org.doit.peripherals` 的 `indicator.status` 逻辑端口使用。

默认接入 `org.doit.wifi-location` 的 `wifi.scan` 权限接口，复用现有 Wi-Fi
管理器，在独立任务中按需读取附近热点快照；没有应用查询时不启动扫描。
可用 `-DPXA_ENABLE_WIFI_LOCATION=OFF` 关闭，应用自行选择定位服务。
显示方向接口声明为原生横屏，不接受运行期竖屏或旋转请求。

## 电池与 USB 外部供电

R37 为 **120kΩ**、R52 为 **100kΩ**，C50 为 100 nF。Q5/Q6 在系统 3.3 V
建立后自动接通采样分压，关机后断开，无需 GPIO 控制。
GPIO49 使用 S31 的 0 dB ADC 和带通道的 line-fitting 校准，丢弃首样本后
平均 16 次采样，再平滑电压。ADC 与 Wi-Fi PHY 位于同一核心，避免模拟
寄存器锁的跨核冲突。按参考表校正，最后一步四舍五入到 mV：

```text
电池电压(mV) = round(ADC校准电压(mV) × (120+100)/100 × 1089/1000) + 127
```

例如 ADC 校准结果 1700 mV 对应约 4200 mV。Kconfig 参数以
`CONFIG_PXA_DOIT2_BATTERY_` 为前缀，分别为 `R37_KOHM`、`R52_KOHM`、
`GAIN_PERMILLE` 和 `OFFSET_MV`。增益/偏移是参考板的测量补偿，应结合实板
万用表核对；设为 `1000` / `0` 可关闭额外补偿。电量按 4.2 V 单节锂电池
曲线估算，受负载、温度和电芯影响，不能代替电量计。ADC 饱和或校正后超出
2500–4350 mV 时立即停止报告电量；连续采样失败 10 秒后清除旧电量。
ADC 每 2 秒采样一次。

GPIO51 读取 Q4 集电极，R51 已外接 10k 上拉。固件仅设为输入，不开启内部
上下拉，不驱动引脚。每 50 ms 检查一次，连续稳定至少 50 ms 后更新状态；
检测独立于 ADC，电池采样失败仍可报告外部供电。按本产品约定，USB 接入
代表充电：状态栏只显示一个 **充电图标**，电量不可用时也显示；拔出后恢复
电池图标。默认不显示电量百分比。

GPIO51 **只检测 USB 外部电源存在**，无法区分实际充电、充满、电池缺失或
电源线是否有数据连接。IP5306 没有向 MCU 接出充电完成或电池在位信号，
`charging` 按产品约定跟随 USB 接入状态，不从百分比推断充满。系统同时发布
`external_power_supported` / `external_power_connected`。SW5 将 IP5306 KEY
拉低，仅用于硬件唤醒升压；SW2 为硬件电源开关，不提供软件断电能力。

## 操作

方向键移动焦点，A 确认，B / RETURN 返回，L/R 顺序切换焦点。
MENU 短按打开最近任务，长按 600 ms 返回桌面；游戏中同样可用。
屏幕花屏或停在旧画面时，同时按住 MENU + START 约 1.2 秒再松开，
可单独复位屏幕并重画当前画面。组合键不向游戏发送 START。
MENU + L/R 调音量，MENU + X 开关兜底鼠标。系统界面可用 START 打开最近
任务、SELECT + START 长按回桌面、SELECT + L/R 调音量。
先按住 MENU 再短按 Y 可截屏，游戏中同样可用。截图保存在文件管理中的
`Pictures/Screenshots` 目录，也可从控制中心点按「截屏」。
SELECT + Y 长按 1.2 秒开启 `DOIT-GameKit-2` Wi-Fi 配网热点。
最近任务中方向键选卡片、A 切换、X 关闭、B / RETURN 返回。
熄屏后的第一组触摸/按键只亮屏；亮屏锁屏时任意手柄键解锁，吞掉本次按键
直至全部松开。游戏手柄保持 12 键，MENU/RETURN 仅用于系统操作。

0.11.4 起，`INTERACTION INFO` 上报此产品的触摸、手柄、焦点与游标操作路径，
以及 MENU/RETURN 的系统保留操作。触摸点数仅由已初始化的 FT6336U 和实际物理
输入路由确定，不使用 PXADB 的五点注入上限。关闭触摸时报告不可用，初始化失败时
保留未知。焦点与游标策略会消费部分组合输入，因此跨模式的并发能力和未验证的
长按上限保留未知；产品声明不能代替实机操作验收。

## 构建与烧录

GameKit 2 的蓝牙发现固件使用 ESP-IDF Bluedroid 双模协议栈。ESP-IDF
源码与其固定的蓝牙控制器子模块须配套。原厂布局的应用分区为 5 MiB，
LittleFS 起点为 `0x510000`。默认固件包含蓝牙，原厂分区的蓝牙构建对应用和 mbedTLS
采用 `-Os`，保留 H.264、音频解码和字体。系统日志和蓝牙服务状态仍然可用，
Bluedroid 的内部调试日志关闭。
断言仍会终止执行，部分错误宏仅返回错误码。
定位这类错误时可使用本次构建的 ELF 和回溯地址。这个配置的媒体帧率尚待实测。
使用独立构建目录可避免沿用旧 sdkconfig：

```sh
run_dir="$PWD/local/artifacts/bluetooth/$(date +%Y%m%d-%H%M%S)"
export PXA_FIRMWARE_BUILD_ROOT="$run_dir/build"
tools/firmware.sh doit-gamekit-2 build
# 确认设备为原厂分区布局后，仅更新应用，保留 LittleFS。
tools/firmware.sh doit-gamekit-2 app-flash --port /dev/ttyACM0
```

采用大应用布局的新机可保留板级 `-O2` 设置。另取构建目录生成固件与工厂文件系统：

```sh
run_dir="$PWD/local/artifacts/bluetooth/$(date +%Y%m%d-%H%M%S)"
PXA_FIRMWARE_BUILD_ROOT="$run_dir/build" tools/firmware.sh doit-gamekit-2 build \
  -DPXA_BLUETOOTH_DISCOVERY=ON -DPXA_GAMEKIT2_LARGE_APP=ON
PXA_PARTITION_TABLE=firmware/boards/doit-gamekit-2/partitions-large-app.csv \
  tools/factory.sh image doit-gamekit-2 --output "$run_dir/pxa-data.bin"
```

此布局将应用容量设为 7104 KiB，9 MiB 的 LittleFS 起点为 `0x700000`。
大应用固件内置预渲染的常用系统界面字形。工厂文件系统包含完整的
系统字体与许可文件。启动时会校验 SD 卡副本，界面优先使用内部字体。
已有设备的默认 LittleFS 起点为 `0x510000`，大应用镜像会覆盖其前部。
迁移须先导出内部应用、系统资源与用户数据，再按新布局部署和恢复数据。
下列默认烧录命令与默认文件系统地址用于原厂布局。

从仓库根目录运行：

```sh
source "$HOME/esp/esp-idf/esp-idf-main/export.sh"
tools/firmware.sh doit-gamekit-2 build
tools/firmware.sh doit-gamekit-2 flash --port /dev/ttyACM0 --baud 2000000
```

首次安装还需初始化系统字体，会覆盖内部 `pxa_data`，仅在首次安装时运行：

```sh
tools/factory.sh image doit-gamekit-2
python -m esptool --chip esp32s31 --port /dev/ttyACM0 --baud 2000000 --no-stub \
  write-flash 0x510000 out/pxa-partitions/doit-gamekit-2/pxa_data-empty.bin
```

日常更新用 `tools/firmware.sh doit-gamekit-2 app-flash --port ... --baud 2000000`，
保留应用、字体与数据。构建目录为 `build/firmware/idf-<major.minor>/doit-gamekit-2/`，依赖锁为
`firmware/boards/doit-gamekit-2/idf-<major.minor>.lock`。CH343P 使用 UART0，PXADB 和运行期
控制台为 2000000 波特率，ROM 早期控制台为 115200。应用开发可用
`tools/dev.sh device --board doit-gamekit-2 store --port /dev/ttyACM0`。

H.264 默认使用本地 `esp_openh264`，新配置使用 `MAX_SPEED` 解码档位和
`BALANCED` 内存配置。使用 `-DPXA_H264_DECODER=generic` 切换到通用解码器。
组件位置和构建选项见[视频编解码器说明](../../components/pxa_video_codecs/README.md)。

性能问题可从 [GameKit 2 与 PXA 性能调优](docs/pxa-performance-tuning.md) 的症状表开始。
桌面启动与图标加载见 [开机扫描与图标缓存](docs/launcher-cache.md)。
双核调度、画面提交、日志判读和实板复测方法见 [Billy 视频播放调优](docs/billy-video-tuning.md)。

TLS 握手使用 PSRAM。视频配置使用 8 个 Wi-Fi 静态接收缓冲、8 帧 Block Ack 窗口和 34,560 字节 TCP 接收窗口。解码、Wi-Fi 和显示 DMA 共用片内 SRAM，播放配置将音频输出栈和 LCD 提交栈优先放入 PSRAM。已有 `sdkconfig` 可参考
[`sdkconfig.esp_openh264.defaults`](sdkconfig.esp_openh264.defaults) 更新解码器内存配置。

默认同时启用原生 USB Serial/JTAG 与 UART0 PXADB，后者通过板载 CH343P
连接，速率为 2000000。原生 USB 需要对应数据口接线；板载 USB 串口不会因此
变成原生 USB。两端使用同一设备身份，各自维护握手、上传、日志订阅和系统写入
解锁。第二端连接或退出不取消第一端上传；安装或文件写入冲突返回
`transport_busy`。耗时控制命令仍由同一任务串行执行。
只需单端时可关闭 `CONFIG_PXADB_UART_SECONDARY`，或将主传输选为 UART。

## 板级回归测试

在工作区根目录运行以下命令。常规测试覆盖按键、触摸、画面合成、送屏、背光、电压采样与电源检测，以及音量和 Wi-Fi 设置持久化。
导航测试会单独编译带 ASan 和 UBSan 的 LVGL，覆盖焦点、输入法、权限弹窗、无响应对话框和刷新计数。
请先用 ESP-IDF 配置一次工程以获取 LVGL，或用 `PXA_LVGL_SOURCE` 指向同版本源码。导航测试还需要 Clang、CMake、pkg-config、SDL2 和 FreeType 开发包。

```sh
tools/board.sh test doit-gamekit-2
tools/board.sh test doit-gamekit-2 --suite test_navigation.sh
```

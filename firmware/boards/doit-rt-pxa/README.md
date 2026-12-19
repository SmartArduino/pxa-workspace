# DOIT RT-PXA v1.0

RT-PXA 游戏机使用 ESPP4-A 模组，复用 [ESPP4-A 板级驱动](../espp4-a/) 的
ST7102 初始化、RGB565 DMA 扫描、PPA 旋转和模组 SDIO 无线驱动。
接线依据 RT-PXA PCB v1.0。

## 修改载板适配

[board.cmake](board.cmake) 引入 [模组配置](../espp4-a/module.cmake) 和
[共享的 IDF 默认值](../espp4-a/sdkconfig.module.defaults)。本板的 USB Serial/JTAG、
串口波特率和产品配置由 [sdkconfig.defaults](sdkconfig.defaults) 指定。
修改接线时更新 [espp4_pins.h](include/espp4_pins.h)，应用与 bootloader 共用这份定义。
更换按键、电源或传感器时，修改 [载板接口](include/espp4_carrier.h) 和 [驱动](src/)。
本板使用固定面板，关闭独立光栅任务，不编入开发板专用的 GC4023 和 USB OTG 代码。

## 接线与按键

| 外设 | 配置 |
| --- | --- |
| 显示 | ST7102，480×854，MIPI DSI 双线 440 Mbps，LCD 复位 GPIO12，背光 GPIO13 高有效 |
| 触摸 | ST7123，I2C1 地址 0x55，SDA20 / SCL21，复位 GPIO22，中断 GPIO23 |
| 音频 | ES8311，I2C0 SDA50 / SCL51，I2S0 MCLK0 / BCLK1 / WS3 / DOUT4 / DIN2，LTK5325 使能 GPIO47。J1、J2 同源单声道，J3 为模拟麦克风输入 |
| 电池与 USB 供电 | CW2015，SDA27 / SCL28，TP4056 充满信号 GPIO30、USB 5 V 检测 GPIO31，均为低有效 |
| 惯性传感器 | SC7U22，软件 I²C SDA33 / SCL34，地址 `0x19`。PXA 提供芯片温度，体感通道需确认 PCB 安装方向后启用 |
| TF 卡 | SDMMC0 CLK43 / CMD44 / D0–D3 39–42，GPIO53 低有效供电。卡座无检测线，启动时探测并挂载 |
| 调试 | 原生 USB Serial/JTAG 和 UART0 均支持运行日志与 PXADB。UART0 为 TX37 / RX38，115200 baud |

实体按键使用上拉输入，按下为低电平。PXA 游戏读取控制器 0，支持组合键。
触摸初始化失败时仍上报实体手柄的 11 个按键。系统界面可用触摸操作，短按电源键唤醒或返回。电源开关由载板的硬件电路控制。
开机先初始化音频并等待无线驱动上电，再以 45% 默认亮度点亮背光。
功放在首次输出非静音 PCM 时使能。两路功放输入在 PCB 上都接到 ES8311 的同一组差分输出。
麦克风为 16 kHz 单声道采集，PXA 应用获得麦克风权限并打开输入后才启动采集。

| 实体按键 | GPIO | PXA 控制器 |
| --- | --- | --- |
| 上、下、左、右 | 48、45、49、46 | Up、Down、Left、Right |
| A、B、C、D | 8、9、10、11 | A、B、X、Y |
| 左、右功能键 | 52、5 | Select、Start |
| 右肩键 | 7 | R |
| 电源键 | 29 | 系统键 |

TF 与可选 SD NAND 共用 SDMMC0。探测或挂载失败时，系统保留介质内容并继续使用内置存储。
状态栏的电量来自 CW2015 自带的电池模型。USB 供电单独检测，充电图标根据电量计和
TP4056 的充满信号推断。

校准体感方向时，可用 `-DPXA_DOIT_RT_PXA_IMU_DIAGNOSTICS=ON` 构建台架固件，通过串口
读取芯片原始三轴数据。用屏幕朝上、上边朝上、右边朝上三个姿势确定设备坐标对应的芯片轴和正负方向。

## 构建与烧录

在仓库根目录执行以下命令。将 `RT_PXA_PORT` 指向本机识别的板卡串口。
原生 USB 枚举为 Espressif USB JTAG/serial debug unit，Linux 通常分配
`/dev/ttyACM*`。通过此端口烧录时，esptool 会自动切入 ROM 下载模式。
UART0 调试线通常为 `/dev/ttyUSB*`。

```sh
tools/board.sh check doit-rt-pxa
# 同时验证共用模组和本板的触摸与实体手柄能力
tools/board.sh test doit-rt-pxa
tools/firmware.sh doit-rt-pxa build
tools/firmware.sh doit-rt-pxa flash --port "$RT_PXA_PORT"
python3 tools/pxadb/pxadb.py info --port "$RT_PXA_PORT" --baud 115200
```

首次烧录使用 `flash` 更新 bootloader 和分区表，后续可以用 `app-flash`
仅更新系统应用。若已有完整合并镜像，烧录起始地址为 `0x0`，会同时重写
`pxa_data` 数据分区。

中文系统字体随工厂 LittleFS 镜像单独配置，使用与 ESPP4-A 相同的
`pxa_data` 布局，起始地址为 `0x710000`。新设备初始化和已有数据的迁移
按 [ESPP4-A 的工厂镜像说明](../espp4-a/README.md) 操作。

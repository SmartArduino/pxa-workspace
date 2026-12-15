# M5Stack Tab5

[English](README.md)

Board ID `m5stack-tab5`：ESP32-P4 平板，5 寸 720×1280 MIPI-DSI 触摸屏，板载
ESP32-C6 提供 Wi-Fi，带 TF 卡、扬声器、麦克风和 2S 电池。

> **尚未在真机上验证。** 本适配依据 M5Stack 公开的固件源码和乐鑫的
> `m5stack_tab5` 板级支持包编写，可以编译并通过系统许可证检查，但还没有在
> Tab5 上运行过。如果你试用了，无论是否正常，都欢迎到
> <https://github.com/SmartArduino/pxa-workspace/issues> 提交串口日志。

## 适用机型

本固件需要 **芯片版本 v3.1 及以上** 的 ESP32-P4，即 M5Stack 源码中称为
*Tab5X* 的机型。早期 Tab5 使用 v1.x 芯片，本镜像无法在其上启动。PXA 面向
ESP32-P4 的原生应用包以 v3.2 为基线，因此支持早期机型需要在运行时和商城中
新增一个应用目标，不是改一项板级配置就能解决。esptool 连接时会打印芯片
版本，启动日志里也有。

三种屏幕版本在启动时自动识别，依据是 I2C 上应答的触摸芯片：

| 屏幕 | 触摸 | 说明 |
| --- | --- | --- |
| ILI9881C | GT911，地址 0x14 或 0x5D | 轮询读取 |
| ST7123 | 屏内触摸，0x55 | 中断驱动 |
| ST7121 | 屏内触摸，0x55 | 中断驱动 |

约两秒内没有触摸芯片应答时，按 ST7123 处理并输出警告。

## 适配范围

| 部件 | 支持情况 |
| --- | --- |
| 显示 | 720×1280 RGB565，双通道 DSI，支持实时旋转，沿用 ESPP4-A 的显示管线 |
| 背光 | GPIO22 PWM 调光 |
| 触摸 | 最多 5 点独立触控 |
| Wi-Fi | ESP32-C6，通过 SDIO 插槽 1 上的 ESP-Hosted |
| TF 卡 | SDMMC 插槽 0，4 线，挂载在 `/pxa/sdcard` |
| 扬声器 | ES8388 加板载功放，16 kHz |
| 麦克风 | ES7210，板载第一路麦克风，16 kHz |
| 电池 | 通过 INA226 读取电量百分比和充电状态；启动时打开充电 |
| USB-C | 控制台、烧录和 PXADB（USB Serial/JTAG） |

暂不支持：蓝牙、两个摄像头、IMU、RTC、USB-A 主机口、RS-485、插入耳机时
自动关闭扬声器，以及软件关机。

### Wi-Fi 与 ESP32-C6 固件

ESP32-C6 运行乐鑫的 ESP-Hosted 协处理器固件，本适配使用 ESP-Hosted 3.1
主机端。M5Stack 出厂写入 ESP32-C6 的固件版本较旧，日志里会出现版本提示。
如果 Wi-Fi 无法启动，请按 ESP-Hosted 文档为 ESP32-C6 更新配套的协处理器
固件。ESP32-C6 没有应答时，平板会在没有 Wi-Fi 的情况下正常启动，并输出
`ESP32-C6 not reachable over SDIO`。

## 构建与安装

使用 ESP-IDF 6.1 或更新版本，以及 ESP32-P4 的 RISC-V 工具链。本适配使用
ESP-IDF 6.3 构建。

```sh
tools/firmware.sh m5stack-tab5 build
tools/firmware.sh m5stack-tab5 flash --port /dev/ttyACM0
tools/firmware.sh m5stack-tab5 monitor --port /dev/ttyACM0
```

esptool 连接不上时，按 M5Stack 的 Tab5 文档让平板进入下载模式后重新烧录。

烧录会覆盖出厂固件。需要恢复时可使用 M5Stack 提供的出厂固件。

`factory` 应用分区为 7 MiB，`pxa_data` 从 `0x710000` 开始，占用剩余
`0x8f0000` 字节。烧录固件不会覆盖数据分区。新设备需要先写入一次系统字体：

```sh
tools/factory.sh image m5stack-tab5 --profile factory/profiles/generic.toml \
  --output local/artifacts/m5stack-tab5/factory/pxa_data.bin
```

将镜像烧录到 `0x710000` 后重启。之后通过 PXADB 或商城安装 `.pxa` 应用，
设备目标为 `esp32-p4`。

## 可选项

`idf.py menuconfig` → *M5Stack Tab5*，或在构建命令行用 `-D` 传入。

| 选项 | 用途 |
| --- | --- |
| `PXA_TAB5_DENSITY_DPI` | 界面缩放，默认 320；`simulator/profiles/m5stack-tab5.toml` 需保持同一数值 |
| `PXA_TAB5_SD_CLOCK_KHZ` | TF 卡时钟，默认 20 MHz；卡报 CRC 错误时降低 |
| `PXA_TAB5_GT911_INT_DRIVE_LOW` | ILI9881C 机型触摸无响应时尝试 |
| `PXA_TAB5_EXT_5V`、`PXA_TAB5_USB_A_5V` | 启动时是否给扩展接口和 USB-A 口供 5 V |
| `PXA_TAB5_QUICK_CHARGE` | 充电芯片的大电流档 |

## 反馈问题

请附上从上电开始的串口日志，并尽量说明你的屏幕版本。带 `tab5_power`、
`tab5_panel`、`m5stack_tab5`、`tab5_audio` 标签的行会给出识别到的屏幕、
触摸芯片、ESP32-C6 链路和 TF 卡的状态。

## 资料来源

引脚分配、IO 扩展芯片的初始化顺序和各路电源依据 M5Stack 的 Tab5 用户示例
及 M5Unified/M5GFX。显示时序和 `src/vendor/esp-bsp/` 中的屏幕初始化表来自
乐鑫 `esp-bsp`（Apache-2.0），见该目录下的 `NOTICE`。

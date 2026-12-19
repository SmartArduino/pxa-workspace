# LilyGo T-Deck

[English](README.md)

Board ID `lilygo-t-deck`：ESP32-S3（16 MB Flash、8 MB PSRAM）掌机，2.8 寸
320×240 屏，带 QWERTY 键盘、轨迹球、扬声器和 TF 卡。同一份固件适用于
T-Deck 和 T-Deck Plus。

> **尚未在真机上验证。** 本适配依据 LilyGo 公开的引脚表和器件数据手册编写，
> 可以编译并通过系统许可证检查，但还没有在 T-Deck 上运行过。如果你试用了，
> 无论是否正常，都欢迎到 <https://github.com/SmartArduino/pxa-workspace/issues>
> 提交串口日志。

## 调优和测试

默认沿用本板的图像缓存配置。可用 `tools/firmware.sh lilygo-t-deck build --profile low-memory` 或 `--profile performance` 单独构建其他档位。运行 `tools/board.sh test lilygo-t-deck` 验证主机侧合成与直出条件。各档位预算及真机比较方法见[板级调优](../../../docs/zh-CN/boards/tuning.md)。

## 适配范围

| 部件 | 支持情况 |
| --- | --- |
| 显示 | ST7789，320×240，SPI 40 MHz |
| 背光 | 脉冲计数调光芯片，16 级亮度 |
| 触摸 | GT911，轮询读取；两个 I2C 地址都会探测 |
| 键盘 | 向当前输入框输入文字；按键映射见下表 |
| 轨迹球 | 焦点导航，按下为确认 |
| 扬声器 | I2S 功放，48 kHz |
| TF 卡 | SPI 模式，与屏幕共用总线，挂载在 `/pxa/sdcard` |
| 电池 | 通过 ADC 分压读取电量百分比 |
| Wi-Fi | ESP32-S3 自带 |
| USB-C | 控制台、烧录和 PXADB（USB Serial/JTAG） |

暂不支持：麦克风、LoRa 射频（其片选保持无效，不占用共享 SPI 总线）以及
T-Deck Plus 的 GPS。

## 按键

键盘只上报按下、不上报松开，因此长按不会连发。

| 输入 | 动作 |
| --- | --- |
| 可打印字符、Enter、Backspace | 编辑当前输入框 |
| 不在输入框时按 Backspace | 返回 |
| Alt + C | 回到桌面 |
| 滚动轨迹球 | 上 / 下 / 左 / 右 |
| 按下轨迹球 | A（确认），可以按住 |
| W A S D | 游戏中的上 / 左 / 下 / 右 |
| K、J、I、U | A、B、X、Y |
| Q、E | L、R |
| Enter、空格 | 游戏中为 Start、Select；系统界面中为确认 |

## 构建与安装

使用 ESP-IDF 6.2 或更新版本，以及 ESP32-S3 的 Xtensa 工具链。

```sh
tools/firmware.sh lilygo-t-deck build
tools/firmware.sh lilygo-t-deck flash --port /dev/ttyACM0
tools/firmware.sh lilygo-t-deck monitor --port /dev/ttyACM0
```

串口没有响应时，按住轨迹球再按复位键：轨迹球的按键就是 ESP32-S3 的 BOOT 键。

应用分区为 0x6f0000 字节，`pxa_data` 从 0x700000 开始，占用 16 MB Flash 的
剩余空间。烧录固件不会覆盖数据分区。新设备需要先写入一次系统字体：

```sh
tools/factory.sh image lilygo-t-deck --profile factory/profiles/generic.toml \
  --output local/artifacts/lilygo-t-deck/factory/pxa_data.bin
```

将镜像烧录到 0x700000 后重启。之后通过 PXADB 或商城安装 `.pxa` 应用，
设备目标为 `esp32-s3`。

## 可选项

`idf.py menuconfig` → *LilyGo T-Deck*，或在构建命令行用 `-D` 传入。

| 选项 | 用途 |
| --- | --- |
| `PXA_TDECK_TOUCH` | 不带触摸屏的机型请关闭 |
| `PXA_TDECK_LCD_FLIP_180`、`PXA_TDECK_LCD_INVERT`、`PXA_TDECK_LCD_BGR` | 画面上下颠倒、反色或红蓝互换时调整 |
| `PXA_TDECK_LCD_GAMMA_CURVE` | T-Deck Plus 屏幕发白时可换用的伽马曲线 |
| `PXA_TDECK_LCD_X_GAP`、`PXA_TDECK_LCD_Y_GAP` | 画面有偏移时平移 |
| `PXA_TDECK_LCD_CLOCK_HZ`、`PXA_TDECK_SD_CLOCK_KHZ` | 画面或 TF 卡不稳定时降低 |
| `PXA_TDECK_TRACKBALL_STEP_EDGES` | 轨迹球灵敏度 |
| `PXA_TDECK_BATTERY_*` | 电池读数的分压电阻与校准 |
| `PXA_TDECK_DENSITY_DPI` | 界面缩放；`simulator/profiles/lilygo-t-deck.toml` 需保持同一数值 |

## 反馈问题

请附上从上电开始的串口日志。带 `lilygo_t_deck` 和 `tdeck_*` 标签的行会说明触摸芯片在哪个
地址应答、是否找到键盘和 TF 卡，以及首帧何时显示。

# 点亮 SPI、RGB 和 MIPI-DSI 屏

本页假设板子尚未启动 LVGL。三个模板都在 `src/hardware.cc` 里先调用 `StartPanel`，再由 `esp_lvgl_port` 创建任务、时钟和 RGB565 显示，最后调用 `StartInput`。替换内部的 `StartBoardPanel` 和 `StartBoardInput`，或直接实现这两个函数。若 BSP 已经创建显示，请用[已有 LVGL 路线](existing-lvgl.md)。

## SPI 屏

```sh
tools/board.sh new my-spi --template spi-lcd --target esp32s3
```

对照原理图填写 `board-port.json`，确认 SPI 单次最大传输字节数。模板的 `DrawBuffers` 会根据逻辑宽度和分块行数计算 `buffers.transfer_bytes()`。双缓冲增加总内存，单次传输上限按一块计算。

若已有面板驱动，直接把它创建的两个句柄放入 `panel.io` 和 `panel.handle`。若使用独占 SPI 总线的标准 ST7789，可直接使用[共用 ST7789 驱动辅助函数](../../../firmware/components/pxa_board_common/include/pxa_board_common/st7789.h)。在 `hardware.cc` 顶部添加 `#include <pxa_board_common/st7789.h>`，填写 `mosi`、`clock`、`cs`、`dc`、`reset` 五个真实引脚，再替换 `StartPanel`。以下示例假定屏幕已经上电、低有效复位、20 MHz、SPI 模式 0、RGB 顺序以及发送前交换字节。先核对你的屏幕资料。

```cpp
bool StartPanel(Panel& panel) {
    using namespace board_config;
    const St7789 lcd{
        .host = SPI2_HOST,
        .mosi = gpio_mosi, .clock = gpio_clock,
        .cs = gpio_cs, .dc = gpio_dc, .reset = gpio_reset,
        .clock_hz = 20000000, .mode = 0,
        .color_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .invert = false, .swap_bytes = true,
    };
    return StartSt7789(lcd, buffers.transfer_bytes(), panel) == ESP_OK;
}
```

面板没有复位线时按驱动规定把 `.reset` 显式设为 `-1`，清单不需要虚构引脚。上例不控制背光。用产品的电源和背光驱动，在初始化成功且有有效画面后再开背光。若 SPI 总线与 SD 卡或其他设备共用，请在 BSP 里初始化总线一次并管理片选，参考 [T-Deck 的显示和 DMA](../../../firmware/boards/lilygo-t-deck/src/presenter.cc)及[共享存储](../../../firmware/boards/lilygo-t-deck/src/storage.cc)。

## RGB 并口屏

```sh
tools/board.sh new my-rgb --target esp32s3 --template rgb-lcd
```

在板端设置像素时钟、数据宽度、同步极性、前后肩、数据引脚和帧缓冲，再调用 `esp_lcd_new_rgb_panel`、复位和初始化。将 RGB 面板交给 `panel.handle`。若配置了 RGB bounce buffer，设置 `panel.bounce_buffer = true`，让端口使用相应的完成事件。校验显示内容时同时做 Flash 读取和应用加载，观察 PSRAM 带宽竞争、闪屏与行错位。

模板采用局部分块，RGB 扫描所需的整帧缓冲由 RGB 驱动另外管理。不要把 `width × lines × 2` 当作扫描总预算。硬件需要多帧防撕裂时，让本板接管 VSYNC 和缓冲交换，再决定是否使用直接模式。

## MIPI-DSI 屏

```sh
tools/board.sh new my-dsi --target esp32p4 --template mipi-dsi
```

按板级资料先准备 D-PHY 电源、DSI 总线和命令通道，核对 lane 数与速率、DPI 像素时钟、时序和供应商命令。将可接收绘图的面板设为 `panel.handle`。若命令通道由独立控制面板处理，设置 `panel.control`。模板使用 `lvgl_port_add_disp_dsi`，无需为 DSI 伪造 SPI IO。当前目标组合只允许 ESP32-P4。已有专用 P4 路径可参考 [ESPP4-A](../../../firmware/boards/espp4-a/) 和 [Tab5](../../../firmware/boards/m5stack-tab5/)。

## 输入与第一次刷新

在 `StartInput` 中把实际的 LVGL 输入设备绑定到传入的 `display`。仅做显示验证时，可暂时显式返回 `display != nullptr`，清单填 `"input": []`。交互设备继续完成[触摸和按键](peripherals.md#触摸和按键)。全部硬件接口就绪后移除编译阻断，执行[检查和构建](README.md#从新目录到第一帧)。

| 现象 | 优先检查 |
| --- | --- |
| 红蓝互换，灰阶正确 | 控制器 RGB/BGR 顺序 |
| 颜色与灰阶都异常 | RGB565 字节序、面板配置和 LVGL 是否交换了两次 |
| 首块正常，后续刷新停止 | 完成回调是否被覆盖，单次 SPI 传输上限是否足够 |
| 画面偏移或触摸方向不对 | 面板起点、`panel.orientation`、逻辑宽高和输入坐标变换 |
| 桌面正常，应用画面缺失 | Surface 合成器是否连接，是否有另一个 presenter 覆盖通知回调 |

`esp_lvgl_port` 已负责这些模板的刷新完成。不要再注册另一组会覆盖它的 DMA 完成回调，或额外调用 `lv_display_flush_ready`。

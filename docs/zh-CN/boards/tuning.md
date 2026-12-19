# 按板型调优

先用默认配置验证颜色、输入和应用退出。之后在同一块板、同一固件版本和同一场景下比较档位。`performance` 代表更高的资源预算，实际收益要用真机测量。

## 选择档位

`balanced` 沿用板级默认配置和原有构建目录。`low-memory`、`performance` 仅在板级目录提供对应文件时可选。以 [LilyGo T-Deck](../../../firmware/boards/lilygo-t-deck/) 和 IDF 6.2 为例。

```sh
tools/board.sh inspect lilygo-t-deck
tools/firmware.sh lilygo-t-deck build
tools/firmware.sh lilygo-t-deck build --profile low-memory
tools/firmware.sh lilygo-t-deck build --profile performance
tools/board.sh check lilygo-t-deck \
  --build-dir build/firmware/idf-6.2/profiles/low-memory/lilygo-t-deck
```

默认目录为 `build/firmware/idf-6.2/lilygo-t-deck`。其余档位按 `profiles/<档位>/<板名>` 隔离 `sdkconfig` 和镜像，刷写、监视或执行 `menuconfig` 时也要指定同一个 `--profile`。同一 IDF 系列的各档位共用本板依赖锁。更换 IDF 系列后使用相应的版本目录。

| 板型或模板 | low-memory | balanced | performance |
| --- | --- | --- | --- |
| T-Deck 图像缓存 / 头缓存条目 | 256 KiB / 12 | 1 MiB / 32 | 1.5 MiB / 48 |
| SPI、RGB、DSI 模板的每块行数 × 缓冲块数 | 10 × 1 | 20 × 1 | 20 × 2 |

RGB565 局部绘制缓冲预算为逻辑宽度 × 每块行数 × 2 字节 × 块数。宽 320 时，20 行单缓冲为 12,800 字节，双缓冲为 25,600 字节。核实内部 DMA 可用的最大连续块。面板扫描帧缓冲、传输队列、对齐、字体和应用 Surface 另外计入。SPI 总线单次传输上限要能容纳一块，模板用 `buffers.transfer_bytes()` 传给面板初始化函数。

## 给新板增加档位

在 `firmware/boards/<板名>/tuning/` 新建 `low-memory.defaults` 或 `performance.defaults`。只放需要改变的整数项，先从一组参数开始。例如使用托管屏模板的板可以写入以下配置。

```ini
CONFIG_PXA_LCD_BUFFER_LINES=10
CONFIG_PXA_LCD_BUFFER_COUNT=1
```

[配置校验](../../../firmware/cmake/tuning.cmake)允许上面两项，以及 `CONFIG_LV_CACHE_DEF_SIZE`、`CONFIG_LV_IMAGE_HEADER_CACHE_DEF_CNT`、`CONFIG_LV_FREETYPE_CACHE_FT_GLYPH_CNT`、`CONFIG_LV_DRAW_SW_SHADOW_CACHE_SIZE`、`CONFIG_LV_DEF_REFR_PERIOD`。需启用对应功能。重复、未知或最终未生效的参数会阻止构建。遇到已有 `sdkconfig` 覆盖默认值时，先备份自定义项，核对该档位目录，换空构建目录验证。引脚、时序、分区和组件选择保留在本板配置里。

## 专用显示路径

优先用[通用屏幕接入](displays.md)验证基础功能。需要自有 LVGL 任务、全帧直出、局部合成、旋转暂存或异步 DMA 时，选择 `custom`，实现 `StartHardware`、`LockDisplay` 和 `UnlockDisplay`。模板默认在 `src/board.cc` 调用 `presenter.Attach(display)`，适用于支持的 RGB565 LVGL 缓冲。接入自有合成器时移除该调用及不再使用的对象，由板级安装唯一的内容更新通知和送屏路径。

参考 [T-Deck presenter](../../../firmware/boards/lilygo-t-deck/src/presenter.cc) 和[直出条件](../../../firmware/boards/lilygo-t-deck/include/lilygo_t_deck_surface.h)。检查裁剪、步长、透明区域、方向和字节序，满足条件时才直接发送。保留回退合成路径。DMA 完成前不能复用仍在读取的内存，每次 LVGL 刷新只通知完成一次。把传输完成事件接到性能采样后再比较帧间隔。

## 验证取舍

1. 运行 `tools/board.sh test lilygo-t-deck` 或本板的测试脚本，验证直出条件、旋转及回退路径。
2. 在真机固定屏幕方向、亮度、应用版本、操作和预热时间。分别测桌面滑动、应用加载、持续动画和退出后的内存恢复。
3. 按[性能测量教程](performance.md)采集重复样本，比较显示完成间隔 P95/P99、可用内存及最大空闲块。没有完成事件时先核对采样路径和场景，不能推断刷新率。
4. 将适用场景和已确认的硬件限制写进板级 README。保留原始采集用于本机复查。

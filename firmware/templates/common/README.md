# @BOARD@

目标芯片为 `@TARGET@`，适配模板为 `@TEMPLATE@`。@REFERENCE@

1. 按原理图完成 `board-port.json`。构建时生成 `pxa_board_config.h`，提供逻辑宽高、DPI 和引脚。
2. 核实 `sdkconfig.defaults` 中的 Flash、PSRAM 和分区，准备好 LittleFS 及字体资源。
3. 实现 `src/hardware.cc`，确认设备已就绪后移除 `PXA_BOARD_BRINGUP_REQUIRED`。
4. 在工作区执行 `tools/board.sh check @BOARD@` 和 `tools/firmware.sh @BOARD@ build`。

参阅[板级教程](../../../docs/zh-CN/boards/README.md)。在此补充供电、屏幕时序、刷写要求和调优取舍。

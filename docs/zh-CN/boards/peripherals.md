# 接好输入、音频、电源和存储

先完成[屏幕点亮](displays.md)或[复用已有 LVGL](existing-lvgl.md)。新板可以先只验证显示。随后在同一块板上逐个接入外设，分别验证冷启动、应用运行、退出和唤醒。板级入口的字段及调用约定以 [pxa_board_port_t](../../../host/esp-idf/components/pxa_product/include/pxa/pxa_board_port.h) 为准。

## 触摸和按键

1. 检查 BSP 是否已经注册输入。已有的 LVGL 输入设备继续用原任务读取，并绑定到交给 PXA 的那块显示。不要对同一设备再启动轮询任务。
2. 新接触摸时，先在板级 `idf_component.yml` 加入已审查的控制器驱动，按驱动要求在本板组件声明依赖。用实际 I²C 或 SPI 总线创建 `esp_lcd_touch_handle_t`。确认 `esp_lvgl_port` 编译时启用了触摸支持，能看到 `ESP_LVGL_PORT_TOUCH_COMPONENT`。
3. 托管屏模板在 `src/hardware.cc` 的 `StartInput` 中绑定输入。例如板级函数 `StartTouchController()` 返回已初始化的控制器句柄时，可以这样接入。

```cpp
bool StartInput(lv_display_t* display) {
    auto* touch = StartTouchController();
    return touch && pxa_board_common::AddTouch(display, touch) != nullptr;
}
```

触摸句柄及其总线必须一直有效。绑定失败时由板级释放自己创建的资源。用四角和中心点核对触摸，检查按下、拖动、抬起及屏幕边界。先记录原始坐标，再确认控制器、BSP 和 LVGL 各自做了哪些变换，避免重复交换 XY 或镜像。

实体键和旋钮需要去抖。中断只记录事件，在任务中交给对应的输入通道。长按、组合键、应用切换和旋转时要能取消旧状态。系统导航和应用按键要明确由谁消费，避免一次按键触发两次动作。参考 [T-Deck 的键盘与轨迹球](../../../firmware/boards/lilygo-t-deck/src/input.cc) 及 [SenseCAP Watcher](../../../firmware/boards/sensecap-watcher/)。

## 音频和电源

- 先在 BSP 验证功放使能、I²S 时钟、采样率、左右声道和静音。把音频流与 DMA 放在驱动内。`set_level` 只处理亮度、音量等控制，未支持的类型返回 `PXSYS_STATUS_UNSUPPORTED`。参考 [Pai Touch 音频](../../../firmware/boards/pai-touch/src/pai_touch_audio.cc)。
- 硬件初始化时依次处理电源轨、复位和屏幕。需要等首帧再亮背光时使用 `show_initial_frame`。`set_idle_dim` 调整实际亮度，保留用户设置值。`idle_screen_off` 在 LVGL 线程执行，避免在这里等待长时间的硬件操作。
- 依赖系统对象的按键或状态上报放在 `system_ready` 之后。产品关闭参考桌面时，传入的 UI 指针可以为空。参考 [T-Deck 入口](../../../firmware/boards/lilygo-t-deck/src/lilygo_t_deck_board.cc)。可选回调按硬件支持情况填写。

## 存储和首次启动

先核实[Flash、分区及首次置备](../adding-a-board.md#flash-与存储)。正常启动时整机服务先尝试挂载主卷，板级负责自己的外置介质。需要先显示启动画面时才启用 `initialize_before_storage`，该阶段的资源必须能够脱离主卷读取。

外置 SD 和显示共用 SPI 时，只初始化一次总线，两个器件独立片选。确认未插卡、挂载失败及低速重试都不会影响 LCD。参考 [T-Deck 的挂载与重试](../../../firmware/boards/lilygo-t-deck/src/storage.cc)。应用目录需要单独准备时再实现 `prepare_catalog_storage`。挂载失败先检查分区偏移、文件系统和供电，保留设备上的数据。

验收时分别在有卡、无卡和冷启动条件下打开桌面，测试触摸或按键、调光、应用启动与返回。按[真机应用验收](../adding-a-board.md#第七步-在真机上验证一款应用)检查安装、重启后数据和卸载，再开始[板级调优](tuning.md)。

# 复用已有的 LVGL 和输入

已有固件想保留原来的首页，在一个页面里展示应用列表时，直接读[嵌入管理页与自绘应用列表](../../pxa-esp-host-sdk.zh-CN.md)。本页适用于已经有 BSP，并且希望使用 PXA 桌面作为主界面的设备。

## 复用一次初始化

```sh
tools/board.sh new my-bsp --target esp32s3 --template existing-lvgl
```

把 BSP 作为本板依赖加入 `CMakeLists.txt` 和必要的 `idf_component.yml`。按[入门步骤](README.md#硬件清单怎么填)完成清单、存储和 Flash 配置。

如果所有引脚都由 BSP 管理，可让 `pins` 保持 `{}`，在清单顶层补充 `"bsp_pin_map": "vendor-bsp/v2/board_pins.h"`，换成实际版本与引脚表位置。这样只需维护 BSP 里的引脚定义。本板另外连接的信号仍应填写在 `pins` 中。

在 `src/hardware.cc` 包含自己的 BSP 头文件。模板里的 `StartBspDisplay()` 是待替换的函数名。下面假设产品提供 `product_display_start()` 和一对递归锁，超时单位为毫秒，零表示无限等待。

```cpp
#include "hardware.h"
#include "product_bsp.h"

lv_display_t* StartHardware() {
    return product_display_start();
}

bool LockDisplay(void*, uint32_t timeout_ms) {
    return product_display_lock(timeout_ms);
}

void UnlockDisplay(void*) {
    product_display_unlock();
}
```

- 若已在更早阶段完成初始化，返回 BSP 持有的对象。不要重复调用 `lv_init`、`lvgl_port_init`，也不要增加第二个 tick、`lv_timer_handler` 任务或输入设备。
- 若 BSP 直接用 `esp_lvgl_port`，保留模板现成的锁即可。自有锁要成对替换，并确认所有显示操作采用同样的锁顺序。模板先取得显示锁，再取得 LVGL 锁。若产品使用 FreeRTOS tick 数作为超时，须明确换算并处理零值。
- 已存在的触摸、按键和编码器必须指向返回的显示对象。不要在 BSP 中同时启动另一套桌面或改变 PXA 所用的活动屏幕。
- `src/board.cc` 核对逻辑分辨率并绑定 RGB565 画面合成器。若板上已有 PXA 直出、特殊像素格式或自有帧缓冲交接，按[专用显示路径](tuning.md#专用显示路径)替换这一处。

## 验证

```sh
tools/board.sh check my-bsp
tools/firmware.sh my-bsp build
```

启动时关注 `Startup board ready`、`Display prepared for Host` 和 `Startup UI ready`。显示正常后依次测试桌面、使用 Surface 的应用、覆盖在应用上的系统对话框、返回桌面和再次进入。若只在唤醒时卡住，排查 BSP 的手动输入读取是否和 LVGL 定时处理使用同一把递归锁。独立产品使用 Host SDK 时参见[输入串行化](../../../host/esp-idf/components/pxa_lvgl_input/README.md)。

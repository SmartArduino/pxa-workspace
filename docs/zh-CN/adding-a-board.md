# 新增板子

[English](../adding-a-board.md)

在工作区根目录运行以下命令，生成 `firmware/boards/my-board/`。将板名和芯片改成实际值。
`--reference` 可省略，用于记录参考板型。

```sh
python3 deps/pxa-system/ai/agent.py board init my-board --target esp32s3 --reference pai-touch
```

生成器写入组件声明、端口实现骨架、硬件清单和分区配置，并开始记录本次板级修改的范围。
按原理图补全 `board-port.json`、驱动、`sdkconfig.defaults` 和 `partitions.csv`，
核对引脚、电源和闪存容量后再移除 `PXA_BOARD_BRINGUP_REQUIRED` 编译保护。
实现完成后运行静态检查，结束本次修改范围记录，再构建固件。

```sh
python3 deps/pxa-system/ai/agent.py board check my-board
python3 deps/pxa-system/ai/agent.py scope end
tools/firmware.sh my-board build
```

手动创建板型时，在该目录提供 `CMakeLists.txt`、`idf_component.yml`、`src/` 和板级配置。
只有需要公开头文件时才创建 `include/`。

添加 `board.cmake`，设置 `set(PXA_BOARD_TARGET "...")` 与
`set(PXA_BOARD_COMPONENT "...")`。`PXA_BOARD_COMPONENT` 是导出
`pxa_board_selected()` 的 ESP-IDF component，通常与板子目录名相同。根工程会在 ESP-IDF
发现 component 前读取这些元数据，使选中的板子、工具链和依赖解析器始终使用同一目标芯片。

所有板子都需要的软件包放在 `host/esp-idf/components/pxa_product/idf_component.yml`。显示、触控、编解码器、
蜂窝网络、电源等物理板级软件包，只放在 `firmware/boards/<id>/idf_component.yml`。ESP-IDF
只会处理已选中 component 的 manifest，因此未选中板子不会进入当前依赖图。根目录
自动生成的 `firmware/boards/<board>/idf-<major.minor>.lock` 应提交到版本控制，但绝不可手工修改。

必需 callback 为 `initialize`、`display` 与 `display_profile`。仅有显示能力的板子
也可以启动系统。网络、音量/亮度控制、`system_ready` 与诊断接口按硬件能力选择性
实现。

高频渲染必须留在板级层。例如板级 presenter 可以直接获取 PXA surface 并提交给 SPI
DMA；不要通过 `pxa_board_port_t` 复制帧，也不要通过通用 callback 逐像素、逐音频采样
或逐 DMA chunk 转发数据。

板级组件声明 `PRIV_REQUIRES pxa_product pxa_board_common`，包含
`<pxa_board_common/selected.h>`，实现以下函数。描述符和回调上下文在本次开机期间
一直有效，`struct_size` 填 `sizeof(pxa_board_port_t)`。

```cpp
extern "C" const pxa_board_port_t* pxa_board_selected(void) {
    return &kPort;
}
```

`main` 只调用一次 `pxa_product_start(&profile, pxa_board_selected())`。共用驱动的
板型在 `board.cmake` 指定相同的组件名即可。已有 LVGL 工程可以直接使用
[嵌入式应用管理页](../pxa-esp-host-sdk.zh-CN.md)，无需创建官方板型。

在板子的 `partitions.csv` 中定义一个 `data/littlefs` 分区，再在板级
`sdkconfig.defaults` 中设置完全一致的 `CONFIG_PXA_STORAGE_PARTITION_LABEL` 与绝对路径
`CONFIG_PXA_MOUNT_POINT`。这是板级属性，不应固定为 `assets`。可通过
`CONFIG_PXA_BUILTIN_PACKAGE_ROOT` 选择产品自有的可选出厂 Package 根目录。固件构建不会
创建或烧录此分区；通过 pxadb 开发交付与出厂镜像生成详见
[PXA 应用交付](pxa-app-delivery.md)。只为显示与输入语义新增
`simulator/profiles/<id>.toml`，不要将板级驱动复制进模拟器。

[系统时钟](../../host/esp-idf/components/pxa_system_clock/README.md)负责默认走时和关机恢复。
初始化和周期状态更新时调用 `pxa_system_clock_update_status()`。断电、关闭 RTC 总线或进入
深睡前调用 `pxa_system_clock_save()`，软件重启时系统自动保存。外置 RTC 或协处理器可在
初始化时通过 `pxa_system_clock_set_source()` 注册 UTC 读写回调。

## ESP-IDF 版本

工作区的两条构建线分别使用 `v6.2-beta1` 和 6.3 开发分支的 `ec0340e8777`。
建议将 IDF 检出到独立目录。使用其他提交时，先核对 I²C 驱动、预编译库的来源、许可与哈希。
构建只在输出目录生成修复后的驱动副本，源码变化会触发审查。

在新终端加载所选版本。例如使用 6.2 时执行以下命令。

```sh
source "$HOME/esp/esp-idf/esp-idf-v6.2-beta1/export.sh"
tools/firmware.sh pai-touch build
```

切换到 6.3 时，在另一个终端加载该检出的 `export.sh`，运行相同的构建命令。
脚本读取 `ESP_IDF_VERSION`，按版本和板型选择构建目录。CMake 通过 IDF 自身的版本号
选择板级依赖锁。两个版本各自保存 `sdkconfig`。旧工程如果修改过
`firmware/sdkconfig.<board>`，请将所需设置移入板型的 `sdkconfig.defaults` 或使用
`tools/firmware.sh <board> menuconfig` 重新设置。首次构建不会覆盖原文件。
指定 `PXA_FIRMWARE_BUILD_ROOT` 时，每个 IDF 版本应使用独立的自定义目录。

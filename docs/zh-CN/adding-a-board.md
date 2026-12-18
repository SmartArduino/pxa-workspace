# 给新硬件适配 PXA 固件

[English](../adding-a-board.md) · [已有 LVGL 固件接入](../pxa-esp-host-sdk.zh-CN.md) · [应用交付](pxa-app-delivery.md)

这条路线以 **PXA 参考桌面作为设备主界面**。从一块能点亮屏幕的开发板开始，
最终验证桌面显示、触摸或按键、应用安装和重启后的数据保留。已有产品要保留原来的
首页和导航时，优先选[嵌入管理页](../pxa-esp-host-sdk.zh-CN.md)。

| 现状 | 从哪一步开始 |
| --- | --- |
| 硬件与现有板型及版本完全一致 | 从[板型入口](../../README.md#板型入口)找到板级说明，按其分区、字体及烧录要求操作 |
| 首次移植，已有自己的 LCD 和输入驱动 | 从第一步做起，在工作区增加 `firmware/boards/my-board/` |
| 已有独立 IDF 工程，想直接使用 PXA 桌面 | 使用 [Host SDK 的 PRODUCT 模式](../pxa-esp-host-sdk.zh-CN.md#独立整机工程)，由产品传入自己的板级描述符 |

工作区已通过 [组件清单](../../host/esp-idf/components.json) 加载 `pxa_product`。
**不需要再安装离线 Host SDK，也不用新写 `app_main`。** [固件入口](../../firmware/main/app_main.cc)
负责 NVS、设备认证、整机配置和启动。板级代码通过 `pxa_board_selected()` 交出硬件能力。

可按当前进度跳到[生成目录](#第二步-生成板级目录)、[配置分区](#flash-与存储)、
[编写硬件端口](#第四步-让桌面使用真实的屏幕和输入)、[构建](#第五步-通过检查并构建)、
[烧录与排查](#第六步-首次启动与日常升级)或[应用验收](#第七步-在真机上验证一款应用)。

## 第一步 先构建一块参考板

以下命令以 Linux Bash 为例。需要 Git、Python 3、`flock`、GNU `realpath`、已安装工具链的 ESP-IDF，
以及 IDF 组件源或完整缓存。已有工作区可以跳过克隆。

```sh
git clone --recurse-submodules https://github.com/SmartArduino/pxa-workspace.git
cd pxa-workspace
git submodule status --recursive
```

### ESP-IDF 版本

当前基线为 `v6.2-beta1` 和 `v6.3-dev`（`ec0340e8777`），两者都是预发布版本。
建议分别检出并固定子模块，在新终端加载选定版本的 `export.sh`。以下路径换成本机安装目录。

```sh
source "$HOME/esp/esp-idf/esp-idf-v6.2-beta1/export.sh"
idf.py --version
tools/firmware.sh pai-touch build
```

成功时能看到 `pxa_esp_platform.bin binary size`，并通过系统源码和链接库的许可证检查。
本例输出在 `build/firmware/idf-6.2/pai-touch/`。这一步只构建，不能把参考板固件刷到不同硬件。

| 想了解的硬件路径 | 可阅读的实现 |
| --- | --- |
| ESP32-S3、SPI 屏、触摸 | [Pai Touch 端口](../../firmware/boards/pai-touch/src/pai_touch_board_port.cc) 和 [屏幕初始化](../../firmware/boards/pai-touch/src/pai_touch_hardware.cc) |
| ESP32-S3、圆屏与旋钮 | [SenseCAP Watcher](../../firmware/boards/sensecap-watcher/) |
| ESP32-S31、触摸与手柄 | [GameKit 2](../../firmware/boards/doit-gamekit-2/) |
| ESP32-P4、DSI 屏 | [ESPP4-A](../../firmware/boards/espp4-a/) |

S31 和 P4 的默认 H.264 配置需要已审查的 `esp_openh264`。放入 `local/esp_openh264`，
或指定 `PXA_ESP_OPENH264_DIR`。只验证基础端口时可用
`tools/firmware.sh my-board build -DPXA_H264_DECODER=generic` 选择通用解码器。

## 第二步 生成板级目录

本文以 `my-board`、ESP32-S3 和 320×240 SPI 屏为例。先确认板号、芯片和硬件版本。
板名以小写字母开头，使用 2 至 48 个小写字母、数字或连字符。生成器支持
`esp32s3`、`esp32s31` 和 `esp32p4`。后续命令均在工作区根目录执行。

```sh
python3 deps/pxa-system/ai/agent.py board init my-board \
  --target esp32s3 --reference pai-touch
```

`--reference` 只记录参考板的名字，不复制驱动、引脚或分区。生成器拒绝覆盖现有目录。
返回 `buildable: false` 是预期行为，`src/board.cc` 中的 `PXA_BOARD_BRINGUP_REQUIRED`
会阻止未完成的端口进入固件。

```text
firmware/boards/my-board/
├── board.cmake          选择目标芯片和板级组件
├── board-port.json      原理图、引脚、屏幕、容量和输入清单
├── CMakeLists.txt       声明本板源文件和所需 IDF 组件
├── idf_component.yml    只为这块板引入受管依赖
├── sdkconfig.defaults   本板的 IDF、LVGL 和 PXA 默认配置
├── partitions.csv       实际 Flash 分区表
├── src/board.cc         硬件回调和唯一的板级入口
└── AGENTS.md            本板的修改范围
```

生成器同时开始记录修改范围。适配期间在本板目录工作，可选增加 `simulator/profiles/my-board.toml`
来描述显示和输入。模拟器不驱动实际 GPIO 或 DMA。若要继续维护已存在的板型，
在没有其他活动范围时运行 `python3 deps/pxa-system/ai/agent.py scope begin --mode board --board my-board`。

先运行一次 `python3 deps/pxa-system/ai/agent.py board check my-board`。刚生成时该命令会
以非零状态退出。按 `missing`、`unknown_hardware` 和 `bringup_gates` 三项逐一补全。
`board-port.json` 是核对清单，驱动仍要在代码中配置实际参数。

- 填写原理图版本、Flash 和 PSRAM 的容量与类型、供电时序、复位与背光极性。
- 核对屏幕控制器、总线、原生分辨率、旋转方向、RGB565 字节序与颜色顺序。
- 写清 SPI/I²C、片选、数据命令、触摸中断、按键等引脚，检查启动脚和总线冲突。
- 确定触摸或按键输入、存储位置和首次置备方案。无输入的板子先验证显示，不能据此判定交互正常。

## 第三步 配置组件、内存和分区

### 组件依赖

生成的 `board.cmake` 在 IDF 发现组件前加载。独立实现通常保持默认值。

```cmake
set(PXA_BOARD_TARGET "esp32s3")
set(PXA_BOARD_COMPONENT "my-board")
```

如果只是同一硬件的不同配置，可参考 [doit-rt-pxa](../../firmware/boards/doit-rt-pxa/)
如何复用板级组件。确认复用的组件参与构建且提供唯一的 `pxa_board_selected()`。
不要在两个组件里同时定义入口。

以下 `CMakeLists.txt` 对应第四步的 SPI 例子。把实际驱动放入 `src/hardware.cc`，
按需要追加 GPIO、SPI、触摸等依赖。自有头文件放在本板目录，需要对外公开时再导出。

```cmake
idf_component_register(
    SRCS "src/board.cc" "src/hardware.cc"
    PRIV_REQUIRES lvgl pxa_product pxa_board_common
                  espressif__esp_lvgl_port esp_lcd esp_driver_spi esp_driver_gpio)
```

在本板 `idf_component.yml` 中替换生成的空依赖表。例如需要 FreeType 的产品可从以下配置开始，
再加入实际屏幕、触控或音频组件。核对许可证和传递依赖。

```yaml
dependencies:
  espressif/freetype: "^2.14.3~1"
```

LVGL、`esp_lvgl_port` 和 LittleFS 的共用依赖在
[整机组件清单](../../host/esp-idf/components/pxa_product/idf_component.yml)。
共用 Host 的功能开关由 `board.cmake` 中的 `PXA_BOARD_HOST_FEATURES` 选择，
[可选能力](../pxa-esp-host-sdk.zh-CN.md#组件边界与性能)按内存和硬件需求启用。

### Flash 与存储

先读出设备的实际 Flash 容量和已有分区布局。需要保留数据时，备份并核对 NVS、应用分区和
LittleFS 的位置及大小。**以下示例仅用于确认是 16 MiB、无 OTA 的新板**。
它使用 `0x8000` 分区表偏移，末尾为 `0x1000000`。有 OTA、加密、已有应用或其他容量的产品
必须按自己的布局设计。

```csv
# Name,   Type, SubType,  Offset,   Size, Flags
nvs,      data, nvs,      0x9000,   0x6000,
phy_init, data, phy,      0xF000,   0x1000,
factory,  app,  factory,  0x10000,  0x6F0000,
pxa_data, data, littlefs, 0x700000, 0x900000,
```

在本板的 `sdkconfig.defaults` 选择分区表。路径相对于 `firmware/`。
下面是与上表配套的关键设置，**还需补齐硬件和功能配置**。

```ini
CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y
CONFIG_PARTITION_TABLE_CUSTOM=y
CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="boards/my-board/partitions.csv"
CONFIG_PARTITION_TABLE_OFFSET=0x8000
CONFIG_PXA_ENABLED=y
CONFIG_PXSYS_REFERENCE_UI=y
CONFIG_PXA_STORAGE_PARTITION_LABEL="pxa_data"
CONFIG_PXA_MOUNT_POINT="/pxa"
CONFIG_PXA_STORAGE_FORMAT_IF_MOUNT_FAILED=n
CONFIG_PXA_TRUST_BUNDLED_DEVELOPMENT_KEY=n
CONFIG_LV_OS_FREERTOS=y
CONFIG_LV_USE_FREETYPE=y
CONFIG_ESP_MAIN_TASK_STACK_SIZE=16384
```

- 对照[工作区默认值](../../firmware/sdkconfig.defaults)和[参考板配置](../../firmware/boards/pai-touch/sdkconfig.defaults)
  核实 Flash 模式、PSRAM 总线和时钟、内部 DMA 预留、LVGL 字体与图片解码、WAMR 和任务栈。
  只选本板使用的功能，不要照搬参考板的外设、开发密钥或自动格式化配置。
- `pxa_data` 是分区标签，`/pxa` 是 VFS 的绝对挂载路径。`CONFIG_PXA_STATE_ROOT` 和
  `CONFIG_PXA_BUILTIN_PACKAGE_ROOT` 在该卷内使用相对路径。前者保存可变状态，后者可放出厂签名包。
- 关闭失败自动格式化后，空白 Flash 需要先置备有效的 LittleFS。确认是全新空白开发板时，
  也可在首次初始化固件中显式允许格式化该分区，再用关闭格式化的固件做后续验证。
  挂载失败也可能来自配置不匹配或介质损坏，已有设备应先排查并保留现场。
- 系统字体取决于板级字体配置和资源布局。对需要文件字体的板子，按参考实现核对字体路径，
  随出厂镜像提供字体和许可。常规固件构建不会自动写入这些资源。


## 第四步 让桌面使用真实的屏幕和输入

先在板级驱动中验证供电、背光、复位和 LCD 色条。输入至少能区分按下、移动和释放。
再把这些能力交给 [pxa_board_port_t](../../host/esp-idf/components/pxa_product/include/pxa/pxa_board_port.h)。

下面的 `src/board.cc` 演示 320×240、RGB565、固定方向、单屏 SPI 面板。
它使用 `esp_lvgl_port` 创建 LVGL 任务。**有两个硬件函数要在 `src/hardware.cc` 实现**，
函数名是本例的约定，SDK 不会提供它们。

| 函数 | 需要交付的结果 |
| --- | --- |
| `my_lcd_start` | 按原理图完成供电、SPI、面板初始化和背光控制，写回有效的 IO、panel 句柄。本例的 SPI 单次传输上限至少设为 12,800 字节（320 × 20 × 2） |
| `my_input_start` | 将真实触摸、按键或旋钮注册到这块 LVGL 显示上，完成坐标变换和释放事件处理。只有显示时可先省略这个调用 |

```cpp
#include <esp_lvgl_port.h>
#include <pxa_board_common/selected.h>

bool my_lcd_start(esp_lcd_panel_io_handle_t *io, esp_lcd_panel_handle_t *panel);
bool my_input_start(lv_display_t *display);

namespace {
constexpr uint32_t kWidth = 320, kHeight = 240;
lv_display_t *screen = nullptr;

bool initialize(void *) {
    esp_lcd_panel_io_handle_t io = nullptr;
    esp_lcd_panel_handle_t panel = nullptr;
    if (!my_lcd_start(&io, &panel) || !io || !panel) return false;

    const lvgl_port_cfg_t port = ESP_LVGL_PORT_INIT_CONFIG();
    if (lvgl_port_init(&port) != ESP_OK) return false;

    lvgl_port_display_cfg_t cfg = {};
    cfg.io_handle = io;
    cfg.panel_handle = panel;
    cfg.hres = kWidth;
    cfg.vres = kHeight;
    cfg.buffer_size = kWidth * 20;  // 单位是像素
    cfg.color_format = LV_COLOR_FORMAT_RGB565;
    cfg.flags.buff_dma = true;
    cfg.flags.swap_bytes = false;  // 按屏幕和驱动实际字节序调整
    screen = lvgl_port_add_disp(&cfg);
    return screen && my_input_start(screen);
}

lv_display_t *display(void *) { return screen; }

void display_profile(void *, pxsys_display_profile_t *out) {
    pxsys_display_profile_init(out, kWidth, kHeight);
}
}  // namespace

extern "C" const pxa_board_port_t *pxa_board_selected(void) {
    static const pxa_board_port_t board = {
        .struct_size = sizeof(pxa_board_port_t),
        .initialize = initialize,
        .display = display,
        .display_profile = display_profile,
    };
    return &board;
}
```

三个必需回调分别完成初始化、交出实际显示对象、描述逻辑视口。`board`、显示对象和回调上下文
必须在整个开机期间有效。驱动失败要返回错误，不要让空指针冒充可用显示。

- **LVGL 归属**。若 BSP 已经启动 LVGL，直接复用它的 display、tick、输入和任务，移除示例中
  重复的初始化。使用自有任务和锁时成对实现 `lock_display` 与 `unlock_display`。两者都留空时
  参考桌面使用 `lvgl_port_lock`。在 LVGL 线程外创建输入对象时遵循所用端口的加锁规则。
- **送屏**。`esp_lvgl_port` 接管上例的刷新。使用自写刷屏回调时，要等 DMA 真正完成再调用
  `lv_display_flush_ready()`，每次刷新只完成一次。单缓冲占用为宽 × 行数 × 每像素字节数，
  双缓冲再乘 2。把像素搬运、DMA 队列和音频数据留在板级驱动里。
- **旋转**。用屏幕四角和中心点校准。逻辑宽高要与 LVGL 一致，检查交换 XY、镜像、偏移和
  RGB565 字节序。动态旋转时实现 `supported_rotations` 和 `set_display_rotation`，
  切换前取消旧输入并完成缓冲交接。固定方向不需要这些扩展。
- **可选功能**。桌面能启动后，再按需接 `system_ready`、网络开关、亮度和音量、
  `prepare_catalog_storage` 及诊断接口。未实现的功能保留空回调。通过 `pxa_board_update_status`
  发布板级状态。需要外置 RTC 时参考[系统时钟](../../host/esp-idf/components/pxa_system_clock/README.md)。

默认启动顺序是尝试挂载存储、板级初始化、系统时钟、Host、桌面和运行时。
需要先点亮开机画面时才设置 `initialize_before_storage = true`，此时初始化不能依赖卷内资源。
工作区主程序调用 `pxa_product_start(&profile, pxa_board_selected())`，板级代码不要再启动一次。

## 第五步 通过检查并构建

确认驱动、硬件清单和实际分区都已落实，再移除 `src/board.cc` 的
`#error PXA_BOARD_BRINGUP_REQUIRED`。先做静态检查。

```sh
python3 deps/pxa-system/ai/agent.py board check my-board
python3 deps/pxa-system/ai/agent.py scope check
```

检查输出中 `static_ready`、`scope_matches_board` 和范围的 `passed` 应为 `true`。
`hardware_tested: false` 表示尚未做真机验证。若检查未过，按输出修改本板文件，
先不要结束当前范围。通过后再运行以下命令。

```sh
python3 deps/pxa-system/ai/agent.py scope end
tools/firmware.sh my-board build
```

构建后核对以下内容。

| 位置 | 要检查的内容 |
| --- | --- |
| `build/firmware/idf-6.2/my-board/sdkconfig` | Flash、PSRAM、分区表路径、LVGL、参考桌面和存储配置是否生效 |
| `build/firmware/idf-6.2/my-board/pxa_esp_platform.bin` | 镜像大小和最小应用分区余量。使用 OTA 时检查所有可启动槽 |
| `build/firmware/idf-6.2/my-board/flasher_args.json` | 烧录前核对写入文件和地址，确认不会覆盖要保留的数据 |
| `firmware/boards/my-board/idf-6.2.lock` | 组件管理器生成的依赖锁。审查版本和来源后随板级代码提交，避免手改 |

换用 6.3 时，在新终端加载该检出的 `export.sh`，执行相同的构建命令。
脚本用 `ESP_IDF_VERSION` 隔离构建目录，CMake 按 IDF 主次版本选择 `idf-6.3.lock`。
切换时工作区会串行刷新共用的受管组件。若自设 `PXA_FIRMWARE_BUILD_ROOT`，每个版本用独立目录。
旧的 `firmware/sdkconfig.<board>` 会保留，所需定制项请移入板级 defaults 或通过
`tools/firmware.sh my-board menuconfig` 重新设置。已有构建目录的配置优先于默认值。

换用其他 IDF 提交时，重新审查 I²C 驱动、预编译库和许可。
工作区只在构建目录生成修复后的 I²C 驱动副本。遇到未审查的源码或归档哈希时，
先核对上游变更，不能跳过检查或只替换哈希。

## 第六步 首次启动与日常升级

把串口替换为实际设备。先确认连接的是目标板，并核对安全启动、加密和分区策略。
**完整烧录与仅更新应用分区是两种操作，选择适用的一种。**

新板首次烧录或已安排完整迁移时，核对引导程序和分区表后执行以下命令。

```sh
tools/firmware.sh my-board flash --port /dev/ttyACM0
tools/firmware.sh my-board monitor --port /dev/ttyACM0
```

已有设备的引导程序和分区布局不变、目标应用分区可直接更新时，使用下列命令。
有 OTA 管理的设备遵循产品自己的升级流程。

```sh
tools/firmware.sh my-board app-flash --port /dev/ttyACM0
```

`flash` 会写入引导程序、分区表和固件。正常构建不会将 PXA LittleFS 镜像加入烧录清单。
出厂数据镜像会替换整个数据分区，仅在明确的首次置备或恢复流程使用。
请按[出厂镜像说明](pxa-app-delivery.md#出厂分区镜像)准备本板的资源、签名应用和字体。

### 从串口定位启动阶段

| 现象或最后一条日志 | 下一步 |
| --- | --- |
| 找不到模块、组件或编译器 | 核对递归子模块、`idf.py --version`、本板的 `idf_component.yml` 和缓存 |
| `PXA_BOARD_BRINGUP_REQUIRED` 或找不到 `my_lcd_start` | 完成真实驱动和分区，确认实现文件列入 `SRCS`，再移除保护 |
| `Cannot mount PXA storage` 或 `Primary volume registration failed` | 查分区标签、VFS 路径和文件系统置备。系统可能继续进入恢复界面，看到 `Startup storage ready` 仍要检查前面的警告 |
| 停在 `Startup storage ready` | 查看供电、总线、面板和板级初始化返回值 |
| `Board did not provide an LVGL display` | 检查显示对象创建、DMA 内存和 `display()` 返回值 |
| 已有 `Startup Host ready`，桌面尚未出现 | 查显示锁、`CONFIG_PXSYS_REFERENCE_UI`、字体及 UI 分配错误 |
| 已有 `Startup UI ready`，物理屏仍然黑或花屏 | 检查背光、面板使能、RGB/BGR、字节序、刷新完成回调和 DMA 生命周期 |

## 第七步 在真机上验证一款应用

启用并启动 PXADB 后，关闭占用同一串口的 monitor。下列命令以工作区提供的
[PXADB 客户端](../../tools/pxadb/README.md)和一个已签名的单架构测试包为例。
将路径、串口和应用 ID 换成实际值。开发设备启用 PXADB 时核对 `CONFIG_PXADB_ENABLED`、
`CONFIG_PXADB_AUTOSTART` 和设备设置，保留完整的 64 位格式化支持。

```sh
python3 -m pip install -e tools/pxadb
pxadb package install /path/to/example.pxa --port /dev/ttyACM0
pxadb package list --port /dev/ttyACM0
pxadb package run pxa-example --port /dev/ttyACM0
pxadb package stop pxa-example --port /dev/ttyACM0
```

按[应用交付流程](pxa-app-delivery.md)为每个目标单独签名，只安装匹配当前 CPU 和 AOT ABI 的包。
不要把多个 ABI 或 Wasm 回退塞进同一个原生包。只向设备提供需要的发布者公钥，私钥不进入固件。

交付前用实际设备逐项检查。

- 冷启动、复位、开关屏和唤醒后，桌面都能恢复，屏幕四角和颜色正确。
- 触摸或按键按下、拖动、释放和返回都只触发一次。启动应用后能退出并再次打开。
- 安装过程中 UI 能继续刷新，记录实际送屏完成间隔、内部可用内存和最大连续 DMA 内存块。
  观察重复启动和停止后是否持续减少。
- 重启后应用及其数据仍在。用测试应用验证升级、卸载和权限变化，确认没有影响其他应用。
- 检查目标机型的 Flash 余量、字体、第三方许可与生产信任配置，按产品策略关闭开发与测试能力。

# 固定版本 ESP-IDF Host SDK 接入

这是固件集成包。开发 PXA App 使用 Guest DevKit；让现有固件运行 App 使用本包。
包内含固定的 libpxa、PXA System、WAMR、PageManager、ESP Host、系统桥接、
LVGL 输入同步、渲染辅助、整机端口、时钟服务和 PXADB。它不包含板级驱动、产品主程序、旧应用或开发私钥。

## 固件依赖与产品边界

产品提交 `pxa-host-sdk.lock.json`、配套归档（或归档的固定下载地址）和产品适配。
锁包含 PXA 版本、Host 集成修订、四个源码提交、归档及文件清单 SHA-256。
离线归档安装后位于忽略的 `deps/`。配置阶段校验所有文件；修改、增加或删除包内
源码会失败。修复通用代码应在上游完成、重新发布修订包，再更新产品锁。

Host 集成包使用 `<PXA发行号>+idf.<修订>`；不同 ESP 适配修订可使用同一固定核心。
这不会改变 Core/Service/AOT 的运行兼容规则，不要求 App SDK 与固件发行号相等。

产品提供 ESP-IDF、LVGL 9、LittleFS、FreeType、mbedTLS 及 ESP Audio Codec。包内提供 LZ4 组件。
当前 Host 的应用存储依赖 `esp_blockdev` 和 LittleFS 的块设备接口，要求 ESP-IDF 6.0
或更高版本。具体芯片和板级驱动可能要求更新的 IDF。仍使用 IDF 5.x 的产品需先确认
显示、输入等驱动的迁移方案。按实际产品锁定 ESP-IDF 和组件依赖，包内不会附带第二份
LVGL 或初始化硬件。

接入时可选 ESP-IDF `v6.2-beta1` 或 `v6.3-dev` 的 `ec0340e8777`，两者使用同一份
Host SDK 和相同的 CMake 入口。请固定 IDF 提交及子模块，分别保存产品的组件依赖锁、
`sdkconfig` 和构建目录。切换 IDF 时在新终端加载对应的 `export.sh`，再重新配置工程。
上游更新后需复核驱动和链接库，不能直接沿用旧版本的审查结果。

## 选择入口

| 项目 | CMake 导入 | 业务组件依赖 | 生命周期 |
| --- | --- | --- | --- |
| 已有 LVGL 产品，需要管理页 | `pxa_sdk_import(MODE EMBED MANAGER ON)` | `pxa_embed` | 产品持有显示、输入、时钟、存储与导航 |
| 自绘应用列表 | `pxa_sdk_import(MODE EMBED MANAGER OFF)` | `pxa_embed` | 产品订阅事件，按需读取目录 |
| 新板或独立桌面 | `pxa_sdk_import(MODE PRODUCT)` | `pxa_product` | 板级端口提供硬件，产品入口启动参考桌面 |

`EMBED` 默认启用管理页，关闭内置音频输出。它不注册参考桌面、板级 API、系统时钟、
蓝牙提供者或 PXADB。网络等基础服务仍会引入部分 IDF 驱动。关闭管理页后，其源文件
不参加编译，调用挂载接口返回 `PXA_STATUS_UNSUPPORTED`。

## 安装和构建

将交付的锁和归档放在产品根目录，复制配套的 `tools/host-sdk/pxa_host_sdk.py`
及 `cmake/pxa.cmake`，执行以下命令。

```sh
python3 tools/host-sdk/pxa_host_sdk.py install --lock pxa-host-sdk.lock.json
```

在产品根 CMake 使用以下顺序。项目已有其他组件目录时保留其设置。

```cmake
cmake_minimum_required(VERSION 3.20)
include(cmake/pxa.cmake)
pxa_sdk_import(MODE EMBED MANAGER ON)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
pxa_sdk_configure()
project(my_product)
```

业务组件声明 `PRIV_REQUIRES pxa_embed`。按
`host/esp-idf/examples/consumer/main/idf_component.yml` 及 `sdkconfig.defaults`
核对已有依赖和配置。开启 PXA、LVGL 9 的 FreeRTOS 锁、FreeType 和所需字体。
使用项目自己的分区表、显示和内存参数。产品已有 LZ4 组件时可在导入前设
`PXA_HOST_SDK_EXTERNAL_LZ4=ON`。导入脚本先校验完整归档内容，再加载组件清单。

## 嵌入现有 LVGL 页面

1. 产品初始化 NVS。需要设备记录密钥时，先调用 `pxa_esp_security_initialize_early()`，
   再初始化射频、ADC 和 I²S。处理失败时保留原 NVS 内容。
2. 产品创建默认 display、输入设备和唯一的 LVGL 时钟与事件循环。保留原有 DMA 和刷屏回调。
   SDK 默认通过 `pxa_lvgl_input` 为事件唤醒路径串行化输入读取。确保 LVGL 互斥锁已启用。
   只有产品的唤醒读取、定时读取都使用同一把锁时，才在导入时指定 `SERIALIZE_INPUT OFF`。
   这个选项只移除 `lv_indev_read` 的链接包装，不改变渲染器和 LVGL tick 来源。
3. 将已挂载的 LittleFS 注册给 Host。分区标签、挂载点必须与产品配置一致。
   使用其他卷时由产品调用 `pxa_esp_storage_register_volume()`，跳过 LittleFS 帮助函数。
4. 在没有持有显示锁时启动一次 Host。管理页、返回键和应用 API 均在 LVGL 所属线程调用。

安装期间也要给产品的 UI 任务留出执行时间。双核 GameKit 2 的独立示例在 CPU0 上的
`app_main` 运行 LVGL，将 `CONFIG_PXA_RUNTIME_TASK_AFFINITY` 设为 `1`，把运行时和
安装校验放到 CPU1。已有产品按自己的任务优先级和核分配决定，单核设备不能选择 CPU1。
可在安装过程中同时观察目录查询耗时和送屏间隔，分别判断 UI 调度和显示是否正常。

```c
#include "pxa/pxa_embed.h"

pxa_status_t start_apps(uint32_t width, uint32_t height) {
    pxa_status_t status = pxa_embed_register_littlefs();
    if (status != PXA_STATUS_OK) return status;
    const pxa_port_t port = {.struct_size = sizeof(port), .width = width, .height = height};
    pxa_embed_config_t config = PXA_EMBED_CONFIG_INIT();
    config.port = &port;
    return pxa_embed_start(&config);
}

// 在产品的页面创建回调中调用
pxa_status_t show_apps(lv_obj_t *parent) {
    return pxa_embed_manager_mount(parent);
}
```

端口描述符会复制。回调上下文和借用的 System 必须在 Host 存活期间有效。
支持旋转时同时提供 `get_display`、`set_orientation`，前者允许从运行时线程查询。
已有 System 可通过 `config.system` 注入，确保它尚未绑定 PXA 桥。
产品按需用 `config.app_visible` 调整自己的导航栏。返回键先调用
`pxa_embed_back()`，返回 `false` 时再交给产品路由。删除管理页父对象会取消订阅，
Host 和正在执行的操作继续工作。

应用视图归 Host 持有，挂在默认显示的顶层，切换产品页面后仍可恢复。系统弹层、
产品切页、休眠时分别调用 `pxa_embed_set_suspended(reason, true)`，原因依次为
`PXA_EMBED_COVERED`、`PXA_EMBED_PAGE_HIDDEN`、`PXA_EMBED_SLEEPING`。
对应场景结束时传入同一原因和 `false`，所有原因解除后才恢复输入和显示。
同一原因重复设置不会累加，多层弹窗由产品在最后一个关闭时解除遮挡。
暂停期间继续运行 LVGL 事件循环。关机前在 UI 与运行时任务之外调用
`pxa_host_prepare_shutdown(timeout_ms)`，按返回值决定是否继续关机。

若要显示安装按钮，在启动前设 `config.select_file`。回调可以打开产品自己的异步文件选择器，
选定后在 UI 线程用 `pxa_apps_install_file(path, &id)` 提交已注册卷上的绝对路径。
安装由原生校验与确认流程处理。示例用固定的 `/pxa/inbox/example.pxa` 演示文件交接。

## 应用接口与并发

- `pxa_apps_query(offset, rows, capacity, &count, &total)` 只复制本页记录。
  扫描未完成或存储事务占用目录时立即返回 `PXA_STATUS_WOULD_BLOCK`，此时保留原页面，
  收到 `PXA_APPS_CATALOG` 后再读。成功且总数为零表示空目录。用记录中的
  `id`（发布者指纹和 App ID）操作应用。同名 App 的发行者可能不同。
- 跨页读取时用 `pxa_apps_query_versioned(offset, rows, capacity, &count, &total, expected, &version)`。
  首页传入 `expected = 0`，后续页传入首页的版本号。返回 `PXA_STATUS_BAD_STATE`
  且版本非零时，丢弃旧选择并从首页重新读取。版本号仅用于判断同一目录快照。
- `pxa_apps_launch` 和 `pxa_apps_stop` 关联具体的运行实例。启动、停止最多等待 30 秒，
  超时后应刷新状态，迟到事件仍可能改变实际前台。卸载、归档、清数据、启停用走
  `pxa_apps_manage`，授权变更走 `pxa_apps_set_permission`。卸载请求会先正常停止
  运行实例，再复查身份、挂载代次和记录版本。两步共用一个操作号，停止失败或记录变化
  时不会删除应用。其他要求应用空闲的管理操作需先显式停止。
- 同一时间接受一项操作。提交成功后保存非零操作号，最终结果通过
  `PXA_APPS_COMPLETED` 或 `pxa_operation_get` 读取。后者保留最近 8 条完成记录。
  安装确认与存储操作复用 Host 队列，不增加常驻任务。管理页只在事件或翻页后刷新。
  若已订阅的页面查询时遇到目录锁竞争，SDK 会合并请求，每 100 毫秒尝试一次非阻塞
  取锁，不扫描目录。锁可用、收到目录事件或最后一个订阅取消后停止重试。
- `pxa_apps_subscribe` 最多同时注册 8 个观察者。在页面销毁前调用
  `pxa_apps_unsubscribe(token)`。自绘页面自行提供危险操作确认，目录变化后使旧选择失效。

## 独立示例和新板

使用配套工具从归档创建独立工程。命令会校验并安装 SDK、复制引导脚本和示例，
拒绝覆盖已有目录。每种配置使用单独的工程副本，防止复用另一模式的 sdkconfig 或组件锁。

```sh
python3 tools/host-sdk/pxa_host_sdk.py example --lock /path/to/release/pxa-host-sdk.lock.json --output /path/to/my-product
idf.py -C /path/to/my-product -DIDF_TARGET=esp32s3 -DEXAMPLE_MODE=EMBED build
```

`CUSTOM` 示例展示自绘页面订阅应用数量，`PRODUCT` 示例提供最小板级端口并调用
`pxa_product_profile_init()`、`pxa_product_start(&profile, &board)`。示例使用无物理
输出的 320×240 显示回调，假设有已置备的 LittleFS、16 MiB Flash 和八线 PSRAM。
连接实际硬件前请替换示例的显示、输入和存储配置。官方固件继续使用
`firmware/boards/<id>/`，直接读取同一份组件清单，无需安装离线包。

官方板在 `board.cmake` 的 `PXA_BOARD_HOST_FEATURES` 声明所需特性。离线项目
可在 `pxa_sdk_import` 中指定 `HOST_FEATURES` 并列出同名选项。保持默认值即可
接入基础功能。按硬件和实测资源预算选择额外能力，未知选项会使配置失败。

| 选项 | 使用条件 |
| --- | --- |
| `ENCODED_AUDIO`、`BUFFERED_PCM` | 内置输出需要解码器，或需要 24 个 PCM 包槽位 |
| `RASTER_IRAM`、`OPTIMIZE_RASTER`、`OPTIMIZE_WAMR_CALLS`、`RENDER_PGO` | 板上有对应 IRAM 预算或已验证的性能构建配置 |
| `ALPHA_CANVAS_REFRESH`、`IME_SYSTEM_FONTS` | 显示后端要求刷新透明画布，或输入法使用系统字体 |
| `LARGE_PPA_FILL`、`COMPACT_PXADB` | 已验证大面积 PPA 填充，或需要压缩调试服务的代码体积 |
| `HTTP_REUSE`、`COMPACT_PACKAGE_CODE` | 有 PSRAM 可复用连接，或需要缩减包管理代码体积 |
| `LAUNCHER_CACHE`、`FACTORY_FONT_STAMP` | 产品有启动器缓存或预置字体校验记录，须配合相应存储布局 |

## 交互能力与旋转

产品在真实输入驱动及路由初始化成功后、启动 Host/PXADB 前，通过
`pxa/pxa_host_interaction.h` 注册物理交互描述。PXADB 注入能力不能代替物理按键或
触摸能力；驱动初始化失败时保留未报告状态，工具会显示未知。描述、字符串、数组
和回调上下文须一直有效且不可修改，注册入口在一次启动中合计只接受一次注册。

固定方向产品继续使用 `pxa_host_interaction_register`。支持旋转的产品可使用
`pxa_host_interaction_register_with_viewport` 提供只读的当前逻辑宽高回调。回调应从
一次旋转状态采样写出完整的非零宽高，支持并发查询，不改变屏幕或启动应用；查询
失败、只写一个维度或写零值时，本次描述返回未知。传空回调沿用描述中的固定尺寸。

## 音频所有权

已有 GMF/通话混音器的产品设 `PXA_HOST_SDK_BUILTIN_AUDIO=OFF`，通过公开 PCM、
声音对象和音乐 sink 注册实际支持的能力。不要把独立输出的 codec 分配钩子链接
进原生媒体系统。未实现的后端操作应返回不支持，并准确发布能力。
采用独立输出的产品可启用内置 `PxaAudioOutput`；它的解码内存受 PXA 预算约束。

## 存储与应用

Host 使用产品已经挂载的 LittleFS，分区标签、挂载点和状态根须保持一致。
禁止为了接入而格式化已有分区。保存发布者身份、App ID、权限、安装目录与私有
数据；AOT engine ABI 不匹配的旧包需要重编译，不能绕过检查。
应用打包与固件构建独立。出厂应用如有需要，可另行置备已签名包。

## 制作、升级与验证

```sh
python3 tools/host-sdk/pxa_host_sdk.py package \
  --workspace /path/to/committed/pxa-workspace \
  --system /path/to/clean/pinned/pxa-system \
  --revision 1 --output /path/to/release
python3 tools/host-sdk/pxa_host_sdk.py verify \
  --root /path/to/installed/sdk --lock /path/to/product/pxa-host-sdk.lock.json
```

打包器拒绝脏源码及未匹配的子模块。归档可重复生成，不包含绝对工作路径和构建
时间，不覆盖已有归档。版本升级产生新的安装目录，原目录保留用于回退。
更新锁及归档后运行同一安装命令；不自动跟随 latest/main。

验收至少覆盖：固定来源与篡改拒绝、产品桥接原生测试、IDF 构建、安装/升级/卸载、
C/C++ 应用、显示输入/系统弹窗、前后台/重复启动、原生媒体共存、稳定及本轮峰值
内存。真机先核对实际分区并备份；应用分区更新不应包含 bootloader、分区表或数据。

启用 PXADB 时必须关闭 `CONFIG_LIBC_NEWLIB_NANO_FORMAT`（旧 IDF 名称为
`CONFIG_NEWLIB_NANO_FORMAT`）。PXA 使用 64 位时间戳及计数；newlib nano
不支持 `%llu`，除了统计错误还会使后续 `%s` 错读参数，在截图时触发崩溃。
组件配置会拒绝这种组合。保留完整格式支持，不以这项代码体积节省换取功能风险。

## 迁移已有接入

本次调整改变了构建入口和源码目录。升级时同时替换锁、归档和产品保存的
`cmake/pxa.cmake`，并使用新的构建目录。需要回滚时一并恢复这三项。

- 移除旧 IDF 聚合目录、手写的组件列表和旧的 Host 配置调用，按上文的
  `pxa_sdk_import()` 与 `pxa_sdk_configure()` 顺序接入。
- 已有页面选择 EMBED。自绘列表将目录订阅、文件选择、安装结果和返回路由接至
  `pxa_apps_*` 与 `pxa_embed_back()`。自有音频继续使用公开的音频 sink。
- 使用参考桌面的板卡包含 `pxa/pxa_product.h`，直接把完整的静态端口描述符传入
  `pxa_product_start()`，不再自行注册。官方板卡的接线见工作区的 `docs/zh-CN/adding-a-board.md`。
- 桌面产品调用 `pxa_sdk_open()` 校验锁后链接 `pxa::simulator_host`。删除原有的逐文件
  编译列表，参考[产品模拟器接入说明](../host/simulator/README.md)。

目录迁移无需更改应用身份、挂载点和设备分区。首次使用新镜像前核对分区表。

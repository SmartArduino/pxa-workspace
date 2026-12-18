# 在已有 ESP-IDF 固件中接入 PXA 应用

目标是在产品现有的 LVGL 页面里增加一个「应用」入口。用户可以从文件安装签名的
`.pxa`，查看应用列表，启动、停止、调整权限、卸载应用，再返回原来的产品页面。
保留产品自己的 `app_main`、显示驱动、导航和存储布局。

| 你要做什么 | 使用的入口 | 第一件事 |
| --- | --- | --- |
| 在已有页面放入完整的管理界面 | `EMBED` + `MANAGER ON` | 跟着[接入步骤](#第一步-跑通独立工程)做到第五步 |
| 自己画列表、详情或快捷启动按钮 | `EMBED` + `MANAGER OFF` | 完成前三步的 Host 启动，再接[应用接口](#自绘应用列表) |
| 在自己的独立工程中运行 PXA 桌面 | `PRODUCT` | 参考[独立整机工程](#独立整机工程) |
| 在 PXA 工作区给新硬件适配整套固件 | `firmware/boards/<id>/` | 阅读工作区的 [新板适配教程](https://github.com/SmartArduino/pxa-workspace/blob/master/docs/zh-CN/adding-a-board.md)，无需在工作区安装离线包 |

下文以 **ESP32-S3、固定方向、LVGL 9、已挂载的 LittleFS** 为例。固件使用 Host SDK，
编写 App 使用 Guest DevKit。一个产品只启动一次 Host，可以多次进入和退出管理页。

已有 SDK 时可直接查看[接入工程](#第二步-把-sdk-接进现有工程)、[启动与挂载](#第三步-启动-host-并挂载管理页)、
[安装测试](#第四步-安装并运行第一个应用)和[返回与休眠](#第五步-接回产品导航)。
升级旧项目请看[迁移步骤](#迁移已有接入)，遇到错误先看[常见问题](#常见问题)。

## 第一步 跑通独立工程

### 先准备好工具和 SDK

- 在新终端加载 ESP-IDF 的 `export.sh`，用 `idf.py --version` 确认环境。
  当前构建基线是 `v6.2-beta1` 和 `v6.3-dev` 的 `ec0340e8777`，请同时固定子模块。
  Host 的块设备存储依赖 `esp_blockdev`，IDF 5.x 产品需先规划驱动和 IDF 迁移。
- 将交付的 Host SDK 压缩包解开。以下命令从解压后的目录运行，目录中应有
  `pxa-host-sdk.lock.json`、锁中指定的 `.tar.gz`、`cmake/pxa.cmake` 和
  `tools/host-sdk/pxa_host_sdk.py`。仅有工作区源码时，先看[自行制包](#制作升级与验证)。
- 准备 Python 3、ESP-IDF 工具链和组件管理器。离线包包含 libpxa、PXA System、
  WAMR、PageManager 和 ESP Host。LVGL、FreeType、LittleFS 等由产品的 IDF 工程解析，
  首次构建需要能访问组件源或准备好本地缓存。

```sh
idf.py --version
KIT="$PWD"
DEMO="$KIT/../pxa-demo-embed"
python3 "$KIT/tools/host-sdk/pxa_host_sdk.py" example \
  --lock "$KIT/pxa-host-sdk.lock.json" --output "$DEMO"
idf.py -C "$DEMO" -DIDF_TARGET=esp32s3 -DEXAMPLE_MODE=EMBED build
```

`DEMO` 必须是尚不存在的目录。成功时配置日志有 `Verified immutable PXA Host SDK`，
固件位于 `$DEMO/build/pxa_consumer.bin`。先看 `$DEMO/main/main.c`，其中的
`start_display()`、`flush()` 和 `app_main()` 展示了产品与 Host 的分工。

**这个示例用于验证编译和链接。** 它假设 16 MiB Flash、八线 PSRAM、已置备的 LittleFS，
使用 320×240 的无输出显示回调。直接烧录看不到物理画面。真实产品继续使用自己的
LCD 刷屏、触摸、输入路由和分区表。要比较三种模式，每次换一个新的 `DEMO` 目录，
再将 `EXAMPLE_MODE` 改为 `CUSTOM` 或 `PRODUCT`。

## 第二步 把 SDK 接进现有工程

在同一终端设置产品根目录。下面的复制步骤用于首次接入。已有同名文件时先比对版本，
升级按文末的迁移说明处理。

```sh
PRODUCT=/path/to/my-product
cd "$PRODUCT"
mkdir -p cmake tools/host-sdk
cp "$KIT/cmake/pxa.cmake" cmake/
cp "$KIT/tools/host-sdk/pxa_host_sdk.py" tools/host-sdk/
cp "$KIT/pxa-host-sdk.lock.json" .
ARCHIVE=$(python3 -c 'import json; print(json.load(open("pxa-host-sdk.lock.json"))["archive"])')
cp "$KIT/$ARCHIVE" .
SDK=$(python3 tools/host-sdk/pxa_host_sdk.py install --lock pxa-host-sdk.lock.json)
python3 tools/host-sdk/pxa_host_sdk.py verify --root "$SDK" --lock pxa-host-sdk.lock.json
```

完成后产品根目录应包含以下文件。`deps/` 下的实际目录名取自锁中的 `install_dir`。

```text
my-product/
├── CMakeLists.txt
├── cmake/pxa.cmake
├── tools/host-sdk/pxa_host_sdk.py
├── pxa-host-sdk.lock.json
├── pxa-host-sdk-<version>-idf.<revision>.tar.gz
├── deps/pxa-host-sdk-<version>-idf.<revision>/
└── main/
    ├── CMakeLists.txt
    ├── idf_component.yml
    ├── main.c
    └── product_apps.c    第三步新增
```

产品仓库保存锁、引导脚本、安装工具、产品适配代码和可恢复的归档来源。
把安装目录规则 `/deps/pxa-host-sdk-*/` 加入产品的 `.gitignore`。离线交付时将锁和归档放在一起。
安装工具会校验文件清单，重复执行会核验已有安装。不要直接修改 `deps/` 下的 SDK。

### 根目录 CMakeLists.txt

在现有 `project()` 周围合并以下调用。保留原项目名和其他组件目录，后续不要再用
`set(EXTRA_COMPONENT_DIRS ...)` 覆盖已追加的组件。

```cmake
cmake_minimum_required(VERSION 3.20)
include(cmake/pxa.cmake)
pxa_sdk_import(MODE EMBED MANAGER ON)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
pxa_sdk_configure()
project(my_product)
```

`pxa_sdk_import` 在 IDF 发现组件前注册目录，`pxa_sdk_configure` 在 IDF 初始化构建系统后传入配置。
已有 LZ4 组件时，在导入前设置 `set(PXA_HOST_SDK_EXTERNAL_LZ4 ON)`，核对组件名和公开头文件。
不要手抄整份组件列表，也不用把官方的 `firmware/` 目录复制进产品。

### 业务组件和配置

在使用 PXA 的业务组件中追加 `pxa_embed`。下例假设第三步的代码保存成 `main/product_apps.c`。
保留已有源文件和依赖，直接调用 NVS、LittleFS 等接口的组件也要声明相应依赖。

```cmake
idf_component_register(SRCS "main.c" "product_apps.c"
    PRIV_REQUIRES pxa_embed nvs_flash joltwallet__littlefs)
```

把 `$DEMO/main/idf_component.yml` 的依赖与产品清单合并。已存在的 LVGL 要统一版本和配置。
下列版本约束与独立示例一致。

```yaml
dependencies:
  idf: ">=6.0"
  lvgl/lvgl: "^9.6.0~1"
  espressif/freetype: "^2.14.3~1"
  joltwallet/littlefs: "1.22.3"
```

逐项对照 `$DEMO/sdkconfig.defaults`。以下是接入时最容易遗漏的设置，不能代替示例的完整配置。
存储例子使用分区名 `pxa_data` 和挂载点 `/pxa`，请同时换成产品实际值。

```ini
CONFIG_PXA_ENABLED=y
CONFIG_PXA_STORAGE_PARTITION_LABEL="pxa_data"
CONFIG_PXA_MOUNT_POINT="/pxa"
CONFIG_PXA_STORAGE_FORMAT_IF_MOUNT_FAILED=n
CONFIG_LITTLEFS_SPIFFS_COMPAT=n
CONFIG_PXA_TRUST_BUNDLED_DEVELOPMENT_KEY=n
CONFIG_LV_OS_FREERTOS=y
CONFIG_LV_USE_FREETYPE=y
```

- 核对 PSRAM、WAMR、任务栈、字体、图片解码、LittleFS 文件名长度和 VFS 数量。沿用产品的
  Flash 容量、PSRAM 类型、分区偏移和 OTA 策略。已有 `sdkconfig` 时用 `idf.py menuconfig`
  确认实际值，仅编辑 defaults 不会覆盖已保存的设置。
- 产品应已有足够空间的 `data,littlefs` 分区。标签对应 `partition_label`，挂载路径对应
  `base_path`，路径以 `/` 开头且末尾不加斜杠。产品自己的挂载代码也要设置 `.format_if_mount_failed = false`。
  没有可用卷时先制定分区和数据迁移方案。
- 完成第三步代码后在产品根目录执行 `idf.py reconfigure` 和 `idf.py build`。切换 IDF 版本时分别保留
  产品的 `sdkconfig`、组件依赖锁和构建目录。官方工作区的按版本隔离脚本不会接管外部产品。

## 第三步 启动 Host 并挂载管理页

按下面的顺序把调用放进现有启动流程。前两项通常已由产品完成。

1. 初始化 NVS，成功后调用 `pxa_esp_security_initialize_early()`（头文件
   `pxa/pxa_esp_security.h`）。放在射频、ADC 和 I²S 初始化前。遇到错误记录原因并保留 NVS，
   设备认证密钥也存放在这里。
2. 初始化默认 LVGL display、输入和 UI 调度，挂载 LittleFS。保留唯一的 tick 来源与
   `lv_timer_handler()` 循环。使用 `esp_lvgl_port` 的产品沿用原任务。
3. 在不持有显示锁的启动代码中调用一次 `product_apps_start(width, height)`。
   传入默认屏幕的逻辑宽高，检查返回值。启动成功后才允许用户进入应用页。
4. 在 LVGL 线程创建一个有实际宽高的父容器，调用 `product_apps_show(parent)`。
   同一父对象重复挂载会复用管理页，同时挂到另一个父对象会返回 `PXA_STATUS_BUSY`。

```c
#include "sdkconfig.h"
#include "esp_log.h"
#include "pxa/pxa_embed.h"

/* 首次联调使用固定路径。接上产品文件选择器后，在选中回调中提交实际路径。 */
static void select_file(void *context) {
    (void)context;
    pxa_operation_id_t id = 0;
    pxa_status_t status = pxa_apps_install_file(
        CONFIG_PXA_MOUNT_POINT "/inbox/example.pxa", &id);
    if (status != PXA_STATUS_OK) {
        ESP_LOGW("apps", "Install rejected (%ld)", (long)status);
        return;
    }
    ESP_LOGI("apps", "Install queued (%lu)", (unsigned long)id);
}

pxa_status_t product_apps_start(uint32_t width, uint32_t height) {
    pxa_status_t status = pxa_embed_register_littlefs();
    if (status != PXA_STATUS_OK) return status;
    const pxa_port_t port = {
        .struct_size = sizeof(pxa_port_t), .width = width, .height = height
    };
    pxa_embed_config_t config = PXA_EMBED_CONFIG_INIT();
    config.port = &port;
    config.select_file = select_file;
    return pxa_embed_start(&config);
}

pxa_status_t product_apps_show(lv_obj_t *parent) {
    return pxa_embed_manager_mount(parent);
}

bool product_apps_back(void) {
    return pxa_embed_back();
}
```

在产品头文件中声明这三个函数，C++ 调用 C 函数时给声明加 `extern "C"`。
例如 320×240 固定屏在启动阶段调用 `product_apps_start(320, 240)`，页面创建回调调用
`product_apps_show(content)`，其中 `content` 是产品创建的 LVGL 内容容器。
只在启动成功后挂载页面，失败时保留原有产品界面并记录错误码。

`pxa_embed_register_littlefs()` 只注册已经挂载的卷。自定义存储后端可改用
`pxa_esp_storage_register_volume()`，不要重复注册同一卷。端口描述符会复制，
`config.context` 指向的对象和借用的 `config.system` 要一直有效，借用的 System 须尚未绑定 PXA 桥。

**第一次打开页面**应能看到 `Apps`。扫描结束后空目录显示 `No apps`。
只有设置了 `config.select_file` 才会出现 `Install`。应用视图挂在默认显示的顶层，
删除管理页父对象会释放该页的订阅，Host 和已提交的操作继续运行。

## 第四步 安装并运行第一个应用

1. 准备与目标 CPU、AOT 引擎 ABI 匹配的、已签名的测试包。每个原生 `.pxa` 只放一种架构的 AOT，
   纯 Wasm 另行打包。生产固件保持开发密钥信任关闭。产品需要预置信任的发布者时，
   在随固件链接的产品代码中实现 `pxa/pxa_publisher_trust.h` 声明的
   `pxa_platform_trusted_publishers()`，返回常驻的 SPKI DER 公钥表。签名私钥留在签名环境。
2. 通过产品的下载或文件传输功能在已注册卷中创建 `/pxa/inbox/`，将完整文件保存为
   `/pxa/inbox/example.pxa`，写完并关闭文件再点 `Install`。这里是示例约定的**源文件**，
   不要手工向 Host 管理的安装目录写文件。安装完成前不要移动或删除源文件。
3. 按设备提示确认安装。提交返回 `PXA_STATUS_OK` 表示已入队。观察系统提示和目录刷新，
   再进入详情点 `Open`。测试 `Stop`、权限调整和重新启动。仅对可删除的测试应用执行卸载，
   确认提示后检查列表。卸载会删除私有数据，归档会保留数据和授权。
4. 将示例的固定路径替换为产品文件选择器。`select_file` 可以只负责打开选择器。
   用户取消时直接返回，选中后切回 LVGL 线程，用注册卷上的绝对路径调用
   `pxa_apps_install_file(path, &id)`。如果产品要自行显示安装进度或结果，请在提交前订阅应用事件，
   保存 `id`，用完成事件中的 `operation` 与它匹配。示例只记录入队结果。

## 第五步 接回产品导航

| 产品事件 | 应调用的接口 | 验收 |
| --- | --- | --- |
| 按下返回键 | 在 UI 线程先调用 `product_apps_back()`，仅在返回 `false` 时调用产品路由 | 一次按键只退一层 |
| 系统弹窗遮挡 | `pxa_embed_set_suspended(PXA_EMBED_COVERED, true)` | 弹窗下的应用收不到点击 |
| 离开产品应用页 | `pxa_embed_set_suspended(PXA_EMBED_PAGE_HIDDEN, true)` | 应用不会盖住其他产品页面 |
| 设备休眠 | `pxa_embed_set_suspended(PXA_EMBED_SLEEPING, true)` | 唤醒后能恢复交互 |
| 关机或切断电源前 | 在 UI 和运行时任务之外调用 `pxa_host_prepare_shutdown(timeout_ms)` | 检查结果后再断电 |

解除遮挡、页面再次可见或唤醒时，用**同一原因**和 `false` 恢复。原因可以叠加，
同一原因重复设置不会计数。多层弹窗由产品在最后一个关闭时解除遮挡。暂停期间继续调度 LVGL。
需要隐藏产品导航栏时设置 `config.app_visible`。重新进入已销毁的页面时创建新容器并重新挂载，
不要再次启动 Host。验证重启后仍能列出已安装应用，且原产品页面、音频和触摸保持正常。

## 自绘应用列表

产品有自己的列表样式时，改用 `pxa_sdk_import(MODE EMBED MANAGER OFF)`。
保留第三步的启动代码，移除 `product_apps_show()` 和管理页挂载调用。
`CUSTOM` 是独立示例的构建选项，导入 SDK 时仍然用 `MODE EMBED`。

下面的 C 代码管理一个页面的前四条记录。让页面创建回调调用 `open_list()`，
用 `rows` 中前 `used` 条记录渲染按钮。将 `close_list()` 接到页面删除回调。
真实页面可在 `refresh_list()` 成功时更新控件，收到完成事件时显示操作结果。

```c
#include "esp_log.h"
#include "pxa/pxa_embed.h"

static pxa_host_package_info_t rows[4];
static size_t used, total;
static uint32_t subscription;
static pxa_operation_id_t pending;
static bool ready;

static void refresh_list(void) {
    size_t count = 0, all = 0;
    pxa_status_t s = pxa_apps_query(0, rows, 4, &count, &all);
    ready = s == PXA_STATUS_OK;
    if (!ready) {
        if (s != PXA_STATUS_WOULD_BLOCK)
            ESP_LOGW("apps", "Query failed (%ld)", (long)s);
        return;  /* 保留已画出的内容，暂停点击 */
    }
    used = count;
    total = all;
    for (size_t i = 0; i < used; ++i)
        ESP_LOGI("apps", "%s  %s", rows[i].name, rows[i].id);
}

static void on_apps(void *context, const pxa_apps_event_t *event) {
    (void)context;
    if (event->type == PXA_APPS_COMPLETED && pending && event->operation == pending) {
        ESP_LOGI("apps", "Completed (%ld)", (long)event->status);
        pending = 0;
    }
    refresh_list();
}

pxa_status_t open_list(void) {
    if (subscription) return PXA_STATUS_BUSY;
    pxa_status_t s = pxa_apps_subscribe(on_apps, NULL, &subscription);
    if (s == PXA_STATUS_OK) refresh_list();
    return s;
}

void close_list(void) {
    if (subscription) pxa_apps_unsubscribe(subscription);
    subscription = 0;
    ready = false;
    pending = 0;  /* 放弃本页的跟踪，不会取消 Host 操作 */
}

pxa_status_t run_app(const char *identity) {
    if (!ready || pending) return PXA_STATUS_BUSY;
    return pxa_apps_launch(identity, &pending);
}
```

给每个按钮保存一份当前记录的 `id` 字符串副本。点击时传给 `run_app`，
目录变化后重新绑定按钮。名称、`app_id` 和行号都不能唯一确定一个发布者的应用。
对话框打开期间若目录、挂载代次或记录发生变化，丢弃原选择并让用户重新确认。

| 用户操作 | 在 UI 线程提交 |
| --- | --- |
| 运行或停止 | `pxa_apps_launch(identity, &id)`、`pxa_apps_stop(identity, &id)` |
| 安装本地文件 | `pxa_apps_install_file(path, &id)` |
| 确认后卸载 | `pxa_apps_manage(identity, PXA_HOST_APP_ACTION_UNINSTALL, &id)` |
| 归档、清数据 | `pxa_apps_manage` 配合 `PXA_HOST_APP_ACTION_ARCHIVE` 或 `PXA_HOST_APP_ACTION_CLEAR_DATA` |
| 启用、停用 | `pxa_apps_manage` 配合 `PXA_HOST_APP_ACTION_ENABLE` 或 `PXA_HOST_APP_ACTION_DISABLE` |
| 修改授权 | `pxa_apps_set_permission(identity, index, granted, &id)` |

表中 `id` 是 `pxa_operation_id_t` 类型的**操作号**，与 `rows[i].id` 表示的**应用身份**不同。
自绘页面要自己提供危险操作确认。`PXA_APPS_CATALOG` 表示目录变化，`PXA_APPS_RUNTIME`
表示运行状态变化，`PXA_APPS_COMPLETED` 携带操作号和最终状态。跨页面跟踪操作时，把操作号
保存在产品服务中，回来后调用 `pxa_operation_get(id, &result)`。接口返回 `PXA_STATUS_OK` 后还要检查
`result`，返回 `PXA_STATUS_WOULD_BLOCK` 表示尚未完成，返回 `PXA_STATUS_NOT_FOUND` 时重新查询实际状态。

## 应用接口与并发

- `pxa_apps_query(offset, rows, capacity, &count, &total)` 只复制本页记录。
  扫描未完成或存储事务占用目录时立即返回 `PXA_STATUS_WOULD_BLOCK`，此时保留原页面，
  收到 `PXA_APPS_CATALOG` 后再读。成功且总数为零表示空目录。用记录中的
  `id`（发布者指纹和 App ID）操作应用。同名 App 的发行者可能不同。
- 跨页读取时用 `pxa_apps_query_versioned(offset, rows, capacity, &count, &total, expected, &version)`。
  首页传入 `expected = 0`，后续页传入首页的版本号。返回 `PXA_STATUS_BAD_STATE`
  且版本非零时，丢弃旧选择并从首页重新读取。版本号仅用于判断同一目录快照。
- `pxa_apps_launch` 和 `pxa_apps_stop` 关联具体的运行实例。启动、停止的异步完成超时为 30 秒，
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

## 独立整机工程

如果需要 PXA 桌面，又希望保留独立的 IDF 工程，可从离线包创建 `PRODUCT` 工程。
在第一步的终端中运行，使用与 `EMBED` 不同的新目录。

```sh
DESKTOP="$KIT/../pxa-demo-product"
python3 "$KIT/tools/host-sdk/pxa_host_sdk.py" example \
  --lock "$KIT/pxa-host-sdk.lock.json" --output "$DESKTOP"
idf.py -C "$DESKTOP" -DIDF_TARGET=esp32s3 -DEXAMPLE_MODE=PRODUCT build
```

1. 根 CMake 选择 `pxa_sdk_import(MODE PRODUCT)`，业务组件依赖 `pxa_product`。
   `MANAGER ON` 仅用于嵌入模式。
2. 打开生成工程的 `main/main.c`，找到 `EXAMPLE_PRODUCT` 分支。用 BSP 替换
   `start_display()`、`display()` 和 `profile()`。示例自己驱动 LVGL，提供成对的
   `lock_display` 和 `unlock_display`。改用已有 LVGL 任务时一并替换锁，移除示例的第二个循环。
3. 让 `pxa_board_port_t` 和回调上下文在整个开机期间有效，调用
   `pxa_product_profile_init(&product)` 后启动 `pxa_product_start(&product, &board)`。
   默认由整机入口挂载存储。已有产品负责挂载并注册卷时，先完成注册，再设
   `product.mount_storage = false`。同一进程不要再调用 `pxa_embed_start()`。
4. 核对 `CONFIG_PXSYS_REFERENCE_UI`、实际显示尺寸、字体、数据分区和输入设备，再按产品流程烧录。
   出现 `Startup UI ready` 后检查物理画面和交互。独立工程直接传入 `&board`，
   工作区主程序则通过 `pxa_board_selected()` 取得它。

## 常见问题

| 现象 | 优先检查 |
| --- | --- |
| `Install the locked PXA Host SDK first` | 产品锁是否与根 CMake 放在一起，安装目录是否与锁中的 `install_dir` 一致 |
| 清单或 SHA‑256 不匹配 | 核对锁和归档是否同一修订。保留异常目录以便排查，换新目录从可信归档重装 |
| 注册卷返回 `PXA_STATUS_BAD_STATE` | 先确认产品已经成功挂载该标签的 LittleFS，再查标签和挂载路径 |
| 启动返回 `PXA_STATUS_BAD_STATE` | 检查默认显示是否就绪、宽高是否非零，借用的 System 是否已绑定 |
| 挂载管理页返回 `PXA_STATUS_UNSUPPORTED` | 检查 `MODE EMBED MANAGER ON` 和本次构建缓存 |
| 列表一直在扫描或按钮无响应 | 保持 LVGL 循环运行，检查目录事件、存储状态、显示锁和调度，避免在 UI 线程等待完成事件 |
| 安装失败或包不可运行 | 查最终状态、源文件路径、剩余空间、签名信任策略、目标架构和 AOT ABI |
| 页面切走后仍有画面或回来无法点击 | 对照导航表逐项核对暂停原因，确认每个置位都有对应的解除操作 |

## 组件边界与性能

`EMBED` 默认启用管理页，关闭内置音频输出。它不注册参考桌面、系统时钟、
蓝牙提供者或 PXADB。网络等基础服务仍会引入部分 IDF 驱动。关闭管理页后，
`manager.c` 不参加编译，调用挂载接口返回 `PXA_STATUS_UNSUPPORTED`。

SDK 默认通过 `pxa_lvgl_input` 串行化输入读取。只有唤醒读取、定时读取都使用同一把锁时，
才在导入时指定 `SERIALIZE_INPUT OFF`。这只移除 `lv_indev_read` 的链接包装，
不改变渲染器或 LVGL tick。支持旋转时同时提供 `get_display` 和 `set_orientation`，
前者必须允许从运行时线程查询。保留产品的 DMA 缓冲区和刷屏完成回调。

安装校验期间给 UI 任务留出执行时间。例如双核设备可让 LVGL 运行于 CPU0，
将 `CONFIG_PXA_RUNTIME_TASK_AFFINITY` 设为 `1`。按产品原有任务分配和实测负载决定，
单核设备不要选择 CPU1。分别测量目录查询耗时、显示传输完成间隔和内部内存余量。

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
触摸能力。驱动初始化失败时保留未报告状态，工具会显示未知。描述、字符串、数组
和回调上下文须一直有效且不可修改，注册入口在一次启动中合计只接受一次注册。

固定方向产品继续使用 `pxa_host_interaction_register`。支持旋转的产品可使用
`pxa_host_interaction_register_with_viewport` 提供只读的当前逻辑宽高回调。回调应从
一次旋转状态采样写出完整的非零宽高，支持并发查询，不改变屏幕或启动应用。查询
失败、只写一个维度或写零值时，本次描述返回未知。传空回调沿用描述中的固定尺寸。

## 音频所有权

已有 GMF/通话混音器的产品设 `PXA_HOST_SDK_BUILTIN_AUDIO=OFF`，通过公开 PCM、
声音对象和音乐 sink 注册实际支持的能力。不要把独立输出的 codec 分配钩子链接
进原生媒体系统。未实现的后端操作应返回不支持，并准确发布能力。
采用独立输出的产品可启用内置 `PxaAudioOutput`。它的解码内存受 PXA 预算约束。

## 存储与应用

Host 使用产品已经挂载的 LittleFS，分区标签、挂载点和状态根须保持一致。
禁止为了接入而格式化已有分区。保存发布者身份、App ID、权限、安装目录与私有
数据。AOT engine ABI 不匹配的旧包需要重编译，不能绕过检查。
应用打包与固件构建独立。出厂应用如有需要，可另行置备已签名包。

## 制作、升级与验证

每个 Host SDK 版本由 PXA 发行号和集成修订号组成。锁记录工作区、System、WAMR、
PageManager 四个提交，以及归档和清单的 SHA-256。Host 修订号与应用发行号独立，
应用兼容性仍取决于 Core、Service 和 AOT ABI。

已有离线包的产品可跳过制包步骤。自行制包时从已提交且干净的工作区根目录执行，
确认所有子模块都在工作区指定的提交。将示例修订号换成尚未使用的整数。
末尾的复制命令为接入方准备引导文件、工具和本教程。完成后进入生成的目录，从第一步开始。

```sh
git submodule update --init --recursive
KIT="$PWD/../pxa-host-kit"
python3 tools/host-sdk/pxa_host_sdk.py package \
  --workspace "$PWD" --system "$PWD/deps/pxa-system" \
  --revision 1 --output "$KIT"
mkdir -p "$KIT/cmake" "$KIT/tools/host-sdk" "$KIT/docs"
cp cmake/pxa.cmake "$KIT/cmake/"
cp tools/host-sdk/pxa_host_sdk.py "$KIT/tools/host-sdk/"
cp docs/pxa-esp-host-sdk.zh-CN.md "$KIT/docs/"
```

打包器要求源码已提交，工作区和子模块干净，且子模块提交与锁定值一致。归档可重复生成，不包含绝对工作路径和构建
时间，不覆盖已有归档。版本升级产生新的安装目录，原目录保留用于回退。
更新锁及归档后运行同一安装命令。安装工具只读取指定版本。

发布前请覆盖固定来源与篡改拒绝、产品桥接原生测试、IDF 构建、安装/升级/卸载、
C/C++ 应用、显示输入/系统弹窗、前后台/重复启动、原生媒体共存、稳态和峰值
内存。真机先核对实际分区并备份。应用分区更新不应包含 bootloader、分区表或数据。

启用 PXADB 时必须关闭 `CONFIG_LIBC_NEWLIB_NANO_FORMAT`（旧 IDF 名称为
`CONFIG_NEWLIB_NANO_FORMAT`）。PXA 使用 64 位时间戳及计数。newlib nano
不支持 `%llu`，除了统计错误还会使后续 `%s` 错读参数，在截图时触发崩溃。
组件配置会拒绝这种组合。保留完整格式支持，不以这项代码体积节省换取功能风险。

## 迁移已有接入

升级时同时替换锁、归档、`cmake/pxa.cmake` 和安装工具，并使用新的构建目录。
回滚时一并恢复引导文件、工具、锁和归档。

- 移除旧 IDF 聚合目录、手写的组件列表和旧的 Host 配置调用，按上文的
  `pxa_sdk_import()` 与 `pxa_sdk_configure()` 顺序接入。
- 已有页面选择 EMBED。自绘列表将目录订阅、文件选择、安装结果和返回路由接至
  `pxa_apps_*` 与 `pxa_embed_back()`。自有音频继续使用公开的音频 sink。
- 使用参考桌面的板卡包含 `pxa/pxa_product.h`，直接把完整的静态端口描述符传入
  `pxa_product_start()`，不再自行注册。官方板级接口见[新板适配教程](https://github.com/SmartArduino/pxa-workspace/blob/master/docs/zh-CN/adding-a-board.md)。
- 桌面产品调用 `pxa_sdk_open()` 校验锁后链接 `pxa::simulator_host`。删除原有的逐文件
  编译列表，参考[产品模拟器接入说明](https://github.com/SmartArduino/pxa-workspace/blob/master/host/simulator/README.md)。

目录迁移无需更改应用身份、挂载点和设备分区。首次使用新镜像前核对分区表。

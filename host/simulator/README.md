# 产品模拟器 Host 接入

`pxa::simulator_host` 为已有 LVGL 产品提供 `pxa_package_catalog.h` 中的
`simulator_pxa_*` 接口。执行引擎、签名安装、POSIX 存储和 LVGL 适配由系统仓库中的
libpxa 目标提供。产品只链接目标，模块负责选择源码和公开头文件。

## CMake

使用 CMake 3.20 或更新版本。配置以下目标后调用模块一次。示例中的 App Pages
和字体目标由产品提供。

```cmake
include(cmake/pxa.cmake)
pxa_sdk_open()
include("${PXA_HOST_SDK_ROOT}/host/simulator/PxaSimulatorHost.cmake")
pxa_add_simulator_host(
    APP_PAGES_TARGET product::app_pages
    FONT_TARGET product::fonts
    LVGL_TARGET lvgl
    LVGL_SOURCE_DIR "${PRODUCT_LVGL_SOURCE}"
    SDL2_TARGET SDL2::SDL2
    CURL_TARGET CURL::libcurl
    BUILTINS_DIR "${PRODUCT_SIMULATOR_RESOURCES}/packages"
    INBOX_DIR "${PRODUCT_SIMULATOR_DATA}/inbox"
    STATE_DIR "${PRODUCT_SIMULATOR_DATA}/state"
    PUBLISHER_KEY "${PRODUCT_SIMULATOR_RESOURCES}/publisher.der")
target_link_libraries(product_simulator PRIVATE pxa::simulator_host)
```

- `APP_PAGES_TARGET` 提供产品的 `app_pages.h`、目录和应用管理回调、Back、
  安装与权限提示及字体 getter。`FONT_TARGET` 提供 `font_awesome.h` 与
  `font_awesome_20_4` 字体符号。一个产品目标可以同时负责两者。
- `LVGL_SOURCE_DIR` 应与 `LVGL_TARGET` 和 `pxa::adapters_lvgl` 使用同一份
  LVGL 9.6。现有 Host 使用 LVGL 私有图片缓存头，适配器还使用公共 API。
- libpxa 需配置 `pxa::pxa` 和 `pxa::adapters_posix`、
  `pxa::adapters_openssl`、`pxa::adapters_wamr`、`pxa::adapters_lvgl`。
  用源码构建时启用 `PXA_BUILD_ADAPTERS`，将 `PXA_LVGL_TARGET` 设为同一个
  LVGL 目标，并通过 `PXA_WAMR_SOURCE_DIR` 使用系统仓库锁定的 WAMR。
  使用归档时，按产品的 SDK 锁验证归档，将 `PXA_HOST_SDK_ROOT` 设为解包目录，
  再用 SDK 内的 `libpxa` 构建。WAMR 从解包源码生成构建目录中的补丁层。
  Host 从 SDK 元数据读取 WAMR ABI，沿用现有 `linux-x86_64` 的 AOT 激活目标。
- `SDL2_TARGET` 和 `CURL_TARGET` 由产品显式提供。复用现有经过审查的
  DevKit 依赖构建和许可材料，检查实际传递链接。LVGL 构建须排除 FrogFS 和
  ThorVG 实现，可复用系统仓库的 `pxa_restrict_lvgl`。模块使用调用方提供的
  目标和库，无需获取依赖或重新配置产品的 LVGL 目标。

模块、`src/simulator_host.c`、`include/pxa_package_catalog.h` 和
`host/esp-idf/components/pxa/include/pxa/pxa_surface_transform.h` 须在同一 SDK 布局内。
使用归档前确认这些文件已列入对应版本的清单。

## 生命周期和数据边界

产品初始化 LVGL 与 display，按实际逻辑尺寸设置 `simulator_pxa_set_display_metrics`，
再调用 `simulator_pxa_initialize`。初始化会创建 inbox 和 state 目录、读取已配置的
DER SPKI 公钥、扫描包并注册 LVGL 定时器。相对路径由模拟器进程的工作目录解析。
内置包和公钥可从只读资源目录读取，inbox 和 state 放到各产品可写的数据目录。
文件选择路径须落在产品的 `APP_PAGES_FILE_MANAGER_ROOT` 内。

产品持续执行自己的 LVGL 循环，并在同一线程调用 Host API。需要覆盖默认语言时，
在初始化后调用 `simulator_pxa_set_locale`。关闭前先停用产品的启动与输入入口，
让已排队的 LVGL 启动回调结束，清除产品侧回调及上下文，再调用
`simulator_pxa_shutdown`，最后释放 LVGL 和 SDL。桌面 Host 采用进程内单例，
仅保留一个活动应用。旧目录和启动接口按 App ID 工作，产品使用完整发布者身份时
还需验收同名包和生命周期行为。

## 冒烟测试

`host/simulator/tests` 真实编译本模块与 libpxa，并使用真实 WAMR、
LVGL、SDL2 和 curl。测试夹具只实现产品侧 App Pages 和字体入口，运行空目录启动、
管理与 Back 回调、软件光栅呈现、音频与传感器服务和关闭后重新初始化。使用已经审查的 Linux DevKit
运行库目录和对应开发头，所有构建目录放入本地忽略产物目录。

```sh
cmake -S host/simulator/tests -B /path/to/artifacts/build -G Ninja \
  -DPXA_TEST_LVGL_SOURCE=/path/to/lvgl \
  -DPXA_TEST_NATIVE_RUNTIME=/path/to/devkit/runtime/lib \
  -DPXA_TEST_SDL2_INCLUDE_DIR=/path/to/sdl2/include \
  -DPXA_TEST_CURL_INCLUDE_DIR=/path/to/curl/include \
  -DPXA_TEST_OPENSSL_INCLUDE_DIR=/path/to/openssl3/include
cmake --build /path/to/artifacts/build -j 4
ctest --test-dir /path/to/artifacts/build --output-on-failure
```

以上命令默认从工作区加载 SDK。验证已解包的 SDK 时使用独立构建目录，配置时增加
`-DPXA_TEST_SDK_ROOT=/path/to/extracted/sdk`。两种方式均由调用者提供外部平台依赖。
SDL2 和 OpenSSL 的头目录分别包含 `SDL.h` 和 `openssl/opensslv.h`，对应
DevKit 的 SDL2 与 OpenSSL 3 运行库。真实产品的 App Pages、字体、签名包启动和
输入行为需由对应调用方迁移后验证。

验证真实应用启动时，另开构建目录，在上面的配置命令中同时传入以下三个参数。

- `PXA_TEST_SIGNED_BUILTINS_DIR` 指向仅含一个已签名 UI 应用目录的内置目录。应用只包含
  `linux-x86_64` 的 AOT，签名清单与实际文件一致。
- `PXA_TEST_SIGNED_PUBLISHER_KEY` 指向该应用的发布者公钥 DER 文件。
- `PXA_TEST_SIGNED_APP_ID` 填写签名清单中的完整应用 ID，包括名称中原有的前缀。

CTest 依次使用英语和 63 字节的从右到左语言标签启动应用，检查前台状态与退出。

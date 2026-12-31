# 工作区结构

[English](../workspace-layout.md)

工作区按职责划分。

| 目录 | 负责内容 | 不负责内容 |
| --- | --- | --- |
| `host/esp-idf/` | ESP Host、端口、整机服务、PXADB、示例与测试 | 具体硬件初始化 |
| `deps/pxa-system/` | 跨平台系统、运行时、渲染器、参考桌面及其 IDF 组件注册 | 产品驱动与存储策略 |
| `firmware/` | 官方产品入口、板卡配置与硬件驱动 | PXA App 源码和出厂镜像生成 |
| `factory/` | 受版本控制的板级出厂预置选择与静态基础内容 | 开发者本机源码路径 |
| `host/simulator/` | 产品 SDL 模拟器 Host 库与集成测试 | 产品页面与字体 |
| `simulator/` | 桌面显示与输入 Profile | ESP-IDF 驱动、DMA 与物理外设 |
| `local/` | 私有 App catalog、临时出厂覆盖和本地产物 | 任何需要追踪的产品策略 |

验证报告、跑分、日志、截图和实验数据（包括 Markdown 摘要）统一放在被忽略的
`local/artifacts/<topic>/<YYYYMMDD-HHMMSS>/`。`docs/` 保存长期维护的架构、接口、
使用说明和正式发布说明；只有用户明确要求时才将某份报告纳入版本控制。

## 主机测试

测试与被测代码放在一起：各组件的 `tests/` 目录，以及 `tools/` 下的 `test_*` 文件。不需要开发板、
模拟器或固件构建的测试，可在 Linux 上一次跑完：

```sh
tools/run_host_tests.py                 # 运行全部可用测试
tools/run_host_tests.py pxadb tools/    # 只运行路径包含任一关键字的测试
tools/run_host_tests.py --list          # 列出将运行的测试，以及其余测试被跳过的原因
```

新增的 `test_*.py`、`test_*.sh` 和 `*_test.py` 会按文件名自动发现。缺少可选工具或库的测试会跳过并
说明原因，`--strict` 则把它算作失败。部分测试要编译 `firmware/managed_components/` 中的源码，
该目录由固件构建生成；没有 ESP-IDF 时，用 `tools/fetch_test_components.py` 下载所需的锁定版本。
GitHub Actions 对推送到 `master` 的提交和每个 PR 运行同一条命令，所需软件包见
[工作流](../../.github/workflows/host-tests.yml)。

## 共用 Host

已有 LVGL 产品通过 `pxa_embed` 挂载管理页，或只使用应用接口。官方固件和新板通过
`pxa_product` 启动参考桌面。两条路径都读取 `host/esp-idf/components.json`。
ESP Host、存储、系统桥接与可选整机服务都在 `host/esp-idf/components/`。
`firmware/components/` 只保留跨板驱动工具、触控驱动和板级视频后端。新增系统组件应注册在
`deps/pxa-system/platforms/esp-idf/components/`，在清单中按是否需要桌面选择分组。
保留原有产品导航时，按[已有固件接入教程](../pxa-esp-host-sdk.zh-CN.md)挂载管理页或自绘列表。
如果设备主界面就是 PXA 桌面，选择[独立整机工程](../pxa-esp-host-sdk.zh-CN.md#独立整机工程)
或在工作区[新增板型](adding-a-board.md)。

## 板级开发

[板级教程](boards/README.md)从现有 BSP、SPI、RGB 和 DSI 等硬件条件选择模板。
`tools/board.sh` 统一创建、检查、测试和测量。`firmware/templates/` 提供新板起点，
[参考桌面默认配置](../../firmware/sdkconfig.reference-ui.defaults)与固件基础配置并列，`firmware/cmake/` 处理选择、依赖和配置校验。
可复用的显示与输入辅助代码在 `firmware/components/pxa_board_common/`。
资源档位由各板的 `tuning/` 选择性提供，见[板级调优](boards/tuning.md)。

将板子放在 `firmware/boards/<id>/`。该 component 拥有驱动、`idf_component.yml`、
`sdkconfig.defaults`、`partitions.csv` 以及 `pxa_board_port_t` 实现。使用统一入口，
每块板子都会有独立构建目录：

```sh
tools/firmware.sh pai-touch build
tools/firmware.sh pai-touch flash --port /dev/ttyACM0 --baud 406800
tools/firmware.sh pai-touch monitor --port /dev/ttyACM0 --baud 115200
```

不要将板级驱动放进通用 PXA component。已有产品可保持原有代码结构，仅在板级代码旁
添加 adapter。

## 设备工具

日常板级检查与采样使用 `tools/board.sh`。细分场景的测量和验证脚本集中在
[tools/device](../../tools/device/)，例如 `python3 tools/device/measure-display.py --help`。
连接设备前先查看各脚本的参数，安装、卸载及恢复测试可能会改变设备上的应用和数据。

## App 开发

PXA App 源码通常位于本工作区外，例如独立的 App 仓库。在被忽略的
`local/apps.toml` 中将 App ID 映射到其父源码目录，然后无需 ESP-IDF 即可打包：

```sh
tools/app.sh build pai-touch-diagnostics --board pai-touch
```

生成的 `.pxa` 用于 pxadb 安装。它不是固件依赖，也不会被常规固件构建自动包含。

## 出厂置备

`factory/profiles/<board>.toml` 保存某块板子可复现、受版本控制的 App 列表和基础内容；
实际源码路径保持在本机。临时或私有 App 放到被忽略的 overlay，并传给
`tools/factory.sh image`。出厂镜像会替换整个 PXA 数据分区；日常 App 迭代应使用 pxadb。

## 模拟器

使用 `tools/simulator.sh` 验证标准 UI 布局、鼠标/触摸输入与显示 Profile；未指定时使用
`generic`，其他 Profile 通过 `--profile` 选择。可指定外部 App manifest catalog：

```sh
tools/simulator.sh --profile pai-touch --app-root /work/pxa-apps
```

它刻意不是硬件模拟器。显示控制器初始化、DMA、触控 IC、音频和电源必须通过固件与对应真实
板子验证。真实 Guest 执行可先用 `tools/app.sh build <app-id> --target simulator` 独立打包，
再用 `tools/simulator.sh product --package <目录>` 运行已签名的解包目录；也可走持久化的
本地 PXADB 流程：

```sh
tools/simulator.sh service start --profile pai-touch
pxadb package install local/app-output/pai-touch/pxa-<app-id>.pxa --simulator pai-touch
tools/simulator.sh product --profile pai-touch --installed pxa-<app-id>
```

安装状态位于被忽略的 `local/simulator/<profile>/`；详情见[模拟器](../../simulator/README.md)。

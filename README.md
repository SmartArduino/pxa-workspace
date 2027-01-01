# PXA Workspace

[English](README.en.md) · [开发文档](https://pxa.doit.am/docs/) · [下载](https://pxa.doit.am/docs/downloads/) · [ESPP4-A 开发板](https://github.com/SmartArduino/ESPP4-A)

> **PXA Workspace** is the ESP32 firmware workspace for PXA, an Android-like app system for ESP32-class devices. **[Read this page in English →](README.en.md)**

面向 ESP32 设备的 PXA 固件工作区。把显示、触摸、按键、音频和存储接入统一的应用系统，让同一份 PXA 应用在不同板型上运行，并独立于固件安装和更新。

- **板级集成**：每块板子维护自己的驱动、配置、分区和依赖，使用统一命令构建。
- **应用开发**：桌面模拟器调试界面与交互，PXADB 连接真机安装应用、查看日志和传输文件。
- **产品交付**：按板型管理系统资源与出厂预置，日常应用迭代无需重新构建固件。

## 重点支持开发板 ESPP4-A

<p align="center"><a href="https://github.com/SmartArduino/ESPP4-A"><img src="docs/images/espp4-a-devkit.jpg" width="480" alt="ESPP4-A 开发板，搭载 ESP32-P4 模组"></a></p>

**[ESPP4-A](https://github.com/SmartArduino/ESPP4-A)** 是 PXA 重点支持的开发板。第一次接触 PXA，推荐从它开始：连上电脑用浏览器烧录，就能使用桌面、商城和应用。

| 部分 | 配置 |
| --- | --- |
| 主控 | ESP32-P4，双核 RISC-V，16 MB Flash，带 PSRAM |
| 无线 | 模组内置 2.4 / 5 GHz Wi-Fi 和 BLE，支持蓝牙手柄 |
| 显示与触摸 | 4.96 寸 480×854 MIPI-DSI 触摸屏 |
| 摄像头与音频 | GC4023 摄像头接口，板载麦克风，喇叭接口 |
| 存储与 USB | TF 卡，两个 Type-C（调试串口、高速 USB） |

- **资料与例程**：[SmartArduino/ESPP4-A](https://github.com/SmartArduino/ESPP4-A)，包含原理图、引脚、外设例程和基于这块板子的开源项目
- **资料站**：[p4a.doit.am](https://p4a.doit.am)，包含接线图、上手教程、引脚表、设计文件和这块板子的其他固件
- **安装 PXA**：[网页烧录](https://pxa.doit.am/flash) · [固件下载](https://github.com/SmartArduino/pxa-workspace/releases/latest) · [板级说明](firmware/boards/espp4-a/README.md)
- **购买**：[淘宝](https://item.taobao.com/item.htm?id=1095988190697)（国内）· [Doiting 商城](https://www.doiting.com/product/esp32-p4-development-board-with-espp4-a-module-dual-core-risc-v-dual-band-wi-fi-6-bluetooth-5-4-mipi/)（海外）

## 真机演示

| 商城安装 | 切换游戏 | 触屏跑酷 |
| :---: | :---: | :---: |
| <img src="docs/images/pxa-store-install-espp4-a.gif" width="240" alt="打开商城，安装天气应用并确认联网权限"> | <img src="docs/images/pxa-app-switch-esp-mosaico.gif" width="240" alt="从跳一跳 3D 返回桌面，滑动翻页后打开遗迹疾奔"> | <img src="docs/images/pxa-relic-run-esp-mosaico.gif" width="240" alt="在遗迹疾奔中滑动变道，连续跳过两根横木"> |
| ESPP4-A · 加速 | ESP-Mosaico · 原速 | ESP-Mosaico · 原速 |

从商城安装「天气」后，应用首次联网时会请求授权。在 [ESP-Mosaico](firmware/boards/esp-mosaico/README.md) 上，从《[跳一跳 3D](https://app.doit.am/apps/jump-jump-3d)》返回桌面就能打开《[遗迹疾奔](https://app.doit.am/apps/temple-runner)》，无需重刷固件。

三步上手：

1. **准备设备**：推荐 [ESPP4-A 开发板](#重点支持开发板-espp4-a)，也可以使用其他[已适配板型](#板型入口)。
2. **网页烧录**：用 USB 数据线连接电脑，打开 [pxa.doit.am/flash](https://pxa.doit.am/flash)，连接设备后选择安装方式。
3. **安装应用**：设备联网后打开「商城」安装应用；想自己开发，从 [DevKit 入门](https://pxa.doit.am/docs/first-app/)开始。

## 界面预览

| 系统桌面 | 系统设置 |
| :---: | :---: |
| <img src="docs/images/desktop.zh-CN.png" width="300" alt="PXA 系统桌面，显示已安装应用"> | <img src="docs/images/settings.zh-CN.png" width="300" alt="PXA 系统设置，包含网络、外观和语言"> |

以上为真实桌面模拟器画面；桌面应用需单独安装，设备可用功能取决于板级实现。

## 选择开发入口

| 你的目标 | 从这里开始 |
| --- | --- |
| 开发一个应用 | [DevKit 入门](https://pxa.doit.am/docs/first-app/)，无需先构建固件 |
| 运行或修改现有应用 | [pxa-apps](https://github.com/SmartArduino/pxa-apps) |
| 保留已有 LVGL 界面，增加应用安装、运行和管理 | [已有固件接入教程](docs/pxa-esp-host-sdk.zh-CN.md) · [自绘应用列表](docs/pxa-esp-host-sdk.zh-CN.md#自绘应用列表) |
| 在自己的 ESP-IDF 工程中使用 PXA 桌面 | [独立整机工程](docs/pxa-esp-host-sdk.zh-CN.md#独立整机工程) · [示例源码](host/esp-idf/examples/consumer/) |
| 给新板适配整套 PXA 固件 | [选模板与调优](docs/zh-CN/boards/README.md) · [从生成板级目录到真机安装应用](docs/zh-CN/adding-a-board.md) |
| 构建已有板型的固件 | [开始构建](#开始构建) · [板型入口](#板型入口) |
| 修改运行库、系统界面或 SDK | [pxa-system](https://github.com/SmartArduino/pxa-system) |

## 开始构建

```sh
git clone --recurse-submodules https://github.com/SmartArduino/pxa-workspace.git
cd pxa-workspace
```

按下表的板级说明准备对应 ESP-IDF 环境，然后在仓库根目录构建，例如：

```sh
tools/firmware.sh espp4-a build -DPXA_H264_DECODER=generic
```

ESP32-P4 和 ESP32-S31 默认使用需单独准备的 `esp_openh264` 解码组件，上面的参数改用源码自带的通用解码器，
可直接构建。组件的放置方法见[板级开发](docs/zh-CN/adding-a-board.md)。

固件支持两条 ESP-IDF 构建线，当前基线为 `v6.2-beta1` 和 `v6.3-dev`（`ec0340e8777`）。
两者都是预发布版本。首次接入建议固定 6.2 的标签。分别在新终端加载对应
`export.sh`，构建命令相同。生成的配置和编译结果按版本、板型隔离，例如
`build/firmware/idf-6.2/espp4-a/`。切换时保留两个目录，共用的第三方组件由脚本串行切换。
依赖锁、定制配置迁移和版本选择见[板级开发](docs/zh-CN/adding-a-board.md#esp-idf-版本)。

首次安装、系统字体初始化、串口参数和日常固件更新，均按对应板级说明执行。

### 板型入口

| Board ID | 设备与显示 | 接入说明 |
| --- | --- | --- |
| `espp4-a` | **重点支持** · ESP32-P4，480×854 DSI 屏，触摸、摄像头、双频 Wi-Fi 与 BLE | [ESPP4-A](firmware/boards/espp4-a/README.md) · [开发板仓库](https://github.com/SmartArduino/ESPP4-A) |
| `doit-gamekit-2` | ESP32-S31，320×240，触摸与手柄按键 | [GameKit V2.0](firmware/boards/doit-gamekit-2/README.md) |
| `esp-mosaico` | ESP32-S31，480×480，触摸与传感器 | [ESP-Mosaico](firmware/boards/esp-mosaico/README.md) |
| `doit-esp32s31-devkit` | ESP32-S31，480×854 RGB 屏 | [DOIT S31 DevKit](firmware/boards/doit-esp32s31-devkit/README.md) |
| `sensecap-watcher` | ESP32-S3，412×412 圆屏与旋钮 | [SenseCAP Watcher](firmware/boards/sensecap-watcher/README.md) |
| `pai-touch` | ESP32-S3，296×240，触摸与音频 | [Pai Touch](firmware/boards/pai-touch/README.zh-CN.md) |
| `epdiy-v7` | ESP32-S3，定制 40-pin 墨水屏接线，现有驱动不满足系统许可和 IDF 版本要求 | [EPDiy V7 适配限制](firmware/boards/epdiy-v7/README.md) |
| `m5stack-tab5` | ESP32-P4，720×1280 DSI 屏，ESP32-C6 Wi-Fi；尚未真机验证 | [M5Stack Tab5](firmware/boards/m5stack-tab5/README.zh-CN.md) |
| `lilygo-t-deck` | ESP32-S3，320×240，触摸、键盘与轨迹球；尚未真机验证 | [LilyGo T-Deck](firmware/boards/lilygo-t-deck/README.zh-CN.md) |

更多板级实现见 [firmware/boards](firmware/boards/)。

## 应用与真机联调

将应用仓库放在工作区的本地目录，从模拟器开始：

```sh
git clone https://github.com/SmartArduino/pxa-apps.git local/pxa-apps
tools/dev.sh sim pixel-dungeon --source-root local/pxa-apps
```

设备已运行 PXA 固件时，可直接安装并启动应用：

```sh
tools/dev.sh device --board espp4-a pixel-dungeon --port /dev/ttyACM0
```

串口名按实际设备修改。使用 `--watch` 开启保存后重新构建和运行。桌面管理工具入口为 `tools/pxadb-gui.sh`，操作见 [PXADB GUI](tools/pxadb-gui/README.md)。

## 工作区结构

```text
host/esp-idf/      固件 Host、端口、应用管理页、参考桌面入口与独立示例
host/simulator/    产品 SDL 模拟器的 Host 库和测试
firmware/          官方产品入口、板卡配置与硬件驱动
simulator/         桌面显示与输入配置
factory/           板级出厂预置
extensions/        产品扩展服务
tools/             固件、应用、模拟器与设备工具
deps/pxa-system/   固定版本的系统子模块
local/             本机应用仓库、覆盖配置与生成产物
```

## 继续阅读

- [工作区结构与日常流程](docs/zh-CN/workspace-layout.md)
- [应用打包、安装与出厂交付](docs/zh-CN/pxa-app-delivery.md)
- [模拟器与显示配置](simulator/README.md)
- [创建新板型](docs/zh-CN/adding-a-board.md) · [已有 LVGL 产品接入](docs/pxa-esp-host-sdk.zh-CN.md)
- [跨平台工具](tools/portable/README.md) · [Windows 原生构建](tools/portable/windows/README.md)

遇到问题或有改进建议，请使用 [Issue 模板](https://github.com/SmartArduino/pxa-workspace/issues/new/choose)，选择中文或英文，并提供板型、固件版本和复现步骤。

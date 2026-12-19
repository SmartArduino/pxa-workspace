# ESPP4-A

SmartArduino ESPP4-A / ESP32-P4 DevKit v1.1 的 PXA 板级适配。
硬件参数和 ST7102 初始化表来自
[SmartArduino/ESPP4-A](https://github.com/SmartArduino/ESPP4-A/tree/1e981d9f159a1afb30bd5e41b0137344ce3916a6)。

## 构建与接入

应用 AOT 以 ESP32-P4 v3.2 为硬件基线，固件按 ESP-IDF 6.1、6.2、6.3 分别维护依赖锁。
6.3 使用开发分支，构建时记录所用提交并使用配套的 RISC-V 工具链。
板级 defaults 选择 newlib，以匹配厂商无线二进制 ABI。

```sh
tools/firmware.sh espp4-a build
tools/firmware.sh espp4-a flash --port /dev/ttyUSB0 --baud 2000000
tools/firmware.sh espp4-a monitor --port /dev/ttyUSB0 --baud 2000000
# 安装本固件后，原生 USB HS 口提供 PXADB：
python3 tools/pxadb/pxadb.py info --port /dev/ttyACM0 --baud 2000000
# UART-DEBUG 口也提供 PXADB：
python3 tools/pxadb/pxadb.py info --port /dev/ttyUSB0 --baud 2000000
tools/firmware.sh espp4-a app-flash --port /dev/ttyACM0
```

端口编号由主机分配，以上仅为示例；应按 USB 产品名和 MAC 序列号确认目标，
Linux 可使用 `/dev/serial/by-id/` 的稳定链接。CH340X 的 RTS / DTR 接到
EN / BOOT，串口保留 UART0 启动日志和硬件自动下载，运行期默认速率为 2000000。
控制台使用 `CONFIG_ESP_CONSOLE_UART_BAUDRATE`，PXADB 使用
`CONFIG_PXADB_UART_BAUD`；共享 UART0 时应保持一致。烧录速率由 esptool 独立协商。
需要较低速率时可将这两个配置同时改为 `1000000` 或 `115200`，重新构建固件，
并给主机工具传入相同的 `--baud`。已有构建目录需同步更新其 `sdkconfig`；
板级 defaults 不会覆盖旧配置。板载 CH340X 的额定上限为
[2 Mbps](https://www.wch.cn/products/CH340.html)，不将 3 Mbps 作为该接口的支持档位。
本板默认将 PXADB 回复拆成 32 字节突发，并在 UART 排空后留出 100 微秒间隔，
给无硬件流控的 USB 串口接收端留出缓冲余量。板级配置分别为
`CONFIG_PXADB_UART_TX_BURST_BYTES` 和 `CONFIG_PXADB_UART_TX_GAP_US`；突发长度
设为 `0` 可关闭。此设置不改变波特率或原生 USB 的发送方式。
ROM 下载握手仍使用 115200，应用运行日志会切换到上述配置的速率。

本板 CH340X 的 RTS 直接连接 EN，DTR 直接连接 BOOT。Linux 打开 tty 时可能
在客户端设置控制线之前触发复位；需要跨多步保留应用状态的自动化应复用同一
`PxaDbClient` 连接，或使用保持连接的调试界面。重新连接后须刷新运行时与卷信息，
不沿用此前的挂载 epoch。此行为与原生 USB CDC 的连接策略分别处理。

原生 USB 默认运行 TinyUSB 高速 CDC，产品名为 `ESPP4-A`，序列号为本机
MAC；PXADB 的应用安装、文件、日志、输入和截图均使用该接口。CDC 的波特率
不决定 USB 总线速度。普通连接及关闭调试连接不会触发复位。

板级 `tools/usb_esptool.py` 已通过 `ESPTOOL_WRAPPER` 接入 IDF 烧录目标。
运行态使用 1200 波特率下的 DTR 下降沿请求下载；独立任务等待应用停止和存档，
退出 CDC，再经 IDF 完成双核、DMA、缓存与时钟清理后复位进入 ROM。主机按相同
MAC 等待 `ESP32-P4` ROM 重新枚举，并用 `no-reset` 连接，避免再次复位丢失下载模式。
已经处于 ROM 时直接连接；CH340、其他 USB 产品和离线镜像生成均保持原有行为。
首次安装其他厂商固件时，请先用 CH340 烧录；本适配不依赖其他固件响应下载请求。

默认同时启用原生 USB CDC 和 UART0 PXADB：主传输选择 USB CDC，
`CONFIG_PXADB_UART_SECONDARY=y` 保留 TX37/RX38 上的第二个会话。
两端独立握手、收发、订阅日志与解锁系统写入；同一设备的 MAC 相同。
上传和安装共用设备级写入占用锁，另一端的冲突操作返回 `transport_busy`，
不会因第二端连接或断开而删除第一端的上传。控制命令由同一任务执行，耗时操作
仍会串行等待。关闭 secondary 可只保留原生 USB；主传输改选 UART 则只运行 UART。
自适配板型需先确认原生 USB 接线及调试 UART 引脚，不能只照搬 VID/PID 或引脚号。

## 模组驱动与载板适配

ESPP4-A 开发板和 [DOIT RT-PXA](../doit-rt-pxa/README.md) 共用一个 IDF 组件。
构建时由 `board.cmake` 选择载板。启动、绘制和输入循环都直接调用选定的 `Carrier`，
无需运行时查找板型。接入新硬件前，先确认模组及无线驱动的授权范围。

| 要调整的内容 | 维护位置 |
| --- | --- |
| 公共像素操作、字体、SDIO 无线依赖 | [module.cmake](module.cmake) |
| CPU、缓存、PSRAM、DSI 和 DMA 的公共配置 | [sdkconfig.module.defaults](sdkconfig.module.defaults) |
| 产品功能、调度选项、串口和 USB | 各载板的 `board.cmake` 和 `sdkconfig.defaults` |
| 上电、LVGL 循环、PXA 端口绑定 | [src/board.cc](src/board.cc) |
| 显示与旋转、输入、TF 与无线协调、统计与抓屏 | [display.cc](src/display.cc)、[input.cc](src/input.cc)、[storage.cc](src/storage.cc)、[diagnostics.cc](src/diagnostics.cc) |
| 开发板引脚、背光、USB OTG 与 GC4023 | [src/carrier/](src/carrier/) |
| RT-PXA 按键、供电、电量及传感器 | [载板接口](../doit-rt-pxa/include/espp4_carrier.h) 和 [外设实现](../doit-rt-pxa/src/) |

### 增加一块使用同款模组的载板

1. 参照 [RT-PXA 的板型定义](../doit-rt-pxa/board.cmake) 指定 `esp32p4` 和 `espp4-a` 组件，
   引入 `module.cmake`，加入模组组件目录，使用 `sdkconfig.module.defaults` 作为配置基线。
   在载板目录维护产品默认值、依赖锁和 bootloader 组件。默认共用模组分区表，
   布局不同时在载板的 `sdkconfig.defaults` 覆盖分区表路径。
2. 载板组件导出 `espp4_pins.h` 和 `espp4_carrier.h`。引脚表同时供应用和 bootloader 使用。
   参照 [RT-PXA 引脚](../doit-rt-pxa/include/espp4_pins.h) 核对屏幕复位、背光有效电平、
   I²C、音频 MCLK 与功放、TF 供电，先保证复位期间不会误点亮屏幕。
   调试串口使用 IDF 控制台的 UART0 TX/RX 配置，修改走线时同步核对这两个选项。
3. 在 `espp4_a::Carrier` 中选择屏幕探测、背光时机和初始亮度、渲染任务及唤醒策略。
   在载板自己的组件中实现额外外设。`Describe` 只登记可用的输入设备，
   必须能处理零个触点。USB OTG 和相机仅随开发板编译。
4. 用独立构建目录检查新板，并复测两个现有板型。确认内存与时序后，再调整
   `PXA_BOARD_HOST_FEATURES`、线程优先级和加速开关。检查生成的 `sdkconfig` 时也要核对
   DW-GDMA 的 IRAM 选项，DSI 显示与 CSI 会共用底层 DMA 驱动。

在仓库根目录运行以下检查。主机测试覆盖像素、旋转、触摸与手柄、相机缓冲、
USB 重启及 SDIO 异常路径。单独的 LVGL 测试对比局部刷新与完整绘制的像素输出。

```sh
tools/board.sh check espp4-a
tools/board.sh check doit-rt-pxa
tools/board.sh test espp4-a
tools/board.sh test espp4-a --suite test_ui_render.sh
```

真机调优时先确认复位与背光时序，再检查旋转后的触点、息屏唤醒、TF 与无线并发、
持续写卡时的触摸，以及载板实际接出的相机、音频和控制器。

## 硬件与启动

| 资源 | 接线 / 配置 |
| --- | --- |
| 主控 | ESP32-P4，400 MHz，16 MB Flash，Hex PSRAM 250 MHz |
| 显示 | ST7102，480×854，约 6.1×11 cm，物理密度约 200 DPI，RGB565，DSI 两线 440 Mbps，像素时钟 36 MHz |
| 触摸 | ST7123 兼容，I2C1 SDA49 / SCL48，7 位地址 0x55，GPIO52 低有效中断 |
| 屏幕复位 / 触摸复位 | GPIO46 / GPIO47；初始化后不再复位触摸，以免同时重置屏幕 |
| 背光 | GPIO24，高有效，LEDC PWM |
| 音频 | ES8311，I2C0 SDA28 / SCL25，7 位地址 0x18 |
| I2S0 | MCLK26 / BCLK27 / WS30 / DOUT31 / DIN29，16 kHz 双声道时隙 |
| 摄像头 | GC4023，MIPI-CSI 两线 720 Mbps，LP-I2C0 SDA9 / SCL10，地址 0x29，复位11，MCLK21 / 24 MHz |
| TF 卡 | SDMMC0 CLK43 / CMD44 / D0…D3=39…42，检测45，电源4低有效 |
| 无线 | 模组专用 `p4_wireless`，SDMMC1，GPIO14…19 / 54 由厂商驱动占用 |
| BOOT | GPIO35：短按返回，长按后松开回桌面；休眠时先唤醒 |
| 调试 | UART0 TX37 / RX38，2000000；连接板载 CH340X 的 UART-DEBUG Type-C |

运行态串口波特率由 `CONFIG_PXADB_UART_BAUD` 与
`CONFIG_ESP_CONSOLE_UART_BAUDRATE` 配置，电脑端须使用同一速率。
板载 UART-DEBUG 链路在高波特率下仍可能丢失回复字节，ROM 烧录也可能中断；
不能以命令返回成功代替内容校验。必要时用 `--baud 115200` 进行 ROM 烧录，
这不会改变应用启动后的串口速率。降低运行态速率需同步修改上述配置并重建固件。
原生 USB 传输不使用 UART 波特率。

400 MHz 配置在创建系统 main 任务前临时切到 200 MHz，让调度器完成 main 与 idle 任务栈初始化。
板级初始化开始时恢复配置频率，再初始化外设。启动日志输出实际运行频率，运行阶段仍为 400 MHz。
板级 RTOS 适配只在调度器尚未启动、任务名为 main 时调整频率，保留内存保护和完整栈水位填充。
这是针对早期内部 SRAM 写入异常的板级启动处理，不降低相机和应用运行时的 CPU 频率。

启动时 bootloader 先将 GPIO24 拉低；PXA Logo 完整扫描并稳定 100 ms 后才
开启背光，系统界面就绪后接替 Logo。插卡时，SD 卡放电与显示、无线模块初始化
重叠。首帧后，运行时任务在共享 SDMMC Host 就绪时挂载 TF 卡，再扫描应用目录。
卡容量读自挂载信息，剩余空间缓存缺失时等到需要分配空间再查询。
首次更新含 bootloader 的启动策略需使用 `flash`，此后的应用固件
更新可用 `app-flash`。

## 屏幕识别与时序

关机后更换屏幕。ESPP4-A 开机复位 LCD，通过 MIPI DCS `0x04` 读取模组 ID，
并按下表选择配置。串口启动日志记录可读到的模组 ID、所选屏型、分辨率和双 lane 速率。

| 屏幕 | DCS `0x04` | 分辨率 | 单 lane 速率 | 界面密度 |
| --- | --- | --- | --- | --- |
| 原装 ST7102 | 默认配置（其他 ID 或读取失败） | 480×854 | 440 Mbps | 240 DPI |
| TR070HD40M011 / JD9165T | `91 65 00` | 1024×600 | 800 Mbps | 240 DPI |
| 10.1 寸 BOE B4TV101WXU-N91 / JD9365DA-H3 | 前两字节 `93 65` | 800×1280 | 850 Mbps | 240 DPI |

TR070HD40M011 使用厂商的 CSOT 初始化表和 60 Hz 标称时序，帧缓冲保持 RGB565，
DSI 桥输出 RGB888。模组需接成双 lane 模式。板载背光限流由硬件设定，
原板的 5 Ω 采样电阻对应约 40 mA，7 寸屏的标称背光电流为 140 mA。
JD9165T 的触摸坐标按 600×1024 上报，驱动先交换 X/Y 轴，再应用系统旋转。
7 寸屏的有效显示区为 154.21 × 85.92 mm，物理像素密度约为 171 PPI。
界面采用 240 逻辑 DPI，放大控件和文字，并匹配固件内置的 P4 抗锯齿字模。
应用通过显示环境获取密度，像素画布按应用自身的缩放策略显示。

10.1 寸 BOE 屏使用厂商提供的初始化表。ESP32-P4 v3.x 通过 APLL 提供约 70.22 MHz
像素时钟。屏端配置为双 lane，帧缓冲为 RGB565，DSI 桥输出 RGB888。
触摸沿用板载 I²C 上的 ST7123 路径
（地址 `0x55`），适用于带该触摸控制器的模组。

## 显示合成与旋转

二级缓存使用 128 KiB，为无线 DMA、TLS 和应用安装线程保留足够的内部 RAM。
改变缓存大小时需同时更新 bootloader 与应用固件；分区表和用户数据无需重写。

显示在板级完成合成。原生方向的桌面和系统控件使用 LVGL DIRECT 模式，
只重绘失效矩形，由 LVGL 同步两个 DSI DMA 缓冲中的已更新区域。
一次刷新含多个矩形时，仅在最后一个矩形完成后提交屏幕。
原生方向直接提交 DSI 驱动分配的帧缓冲。驱动按行回写缓存，范围合并本次绘制和
上一次刷新同步到备用缓冲的行。首次提交及渲染模式切换时回写整屏。
帧率浮层的小矩形也纳入失效区域，显示、隐藏和缓冲同步均不会留下旧数字。
应用 Surface 可见或切换到非零方向时恢复 FULL 模式：先重绘完整原生 UI，
再合成 PXA Surface 和透明层，避免复用含有旧应用像素的背景。
切换前排空待完成的 DMA 帧，返回桌面的第一帧完整重绘后再恢复局部更新。
首个应用 Surface 在原生绘制过程中才到达时，推迟到下一次完整合成再显示。
`PXA_ESPP4_NATIVE_UI_DIRECT=OFF` 可用于完整重绘对照，不增加第三块整屏缓冲。
`bash firmware/boards/espp4-a/tests/test_ui_render.sh` 使用真实 LVGL 对比完整
重绘与局部重绘的逐像素结果，覆盖多个失效矩形、浮层开关及应用/桌面切换。
DMA 在帧边界切换缓冲后允许
LVGL 绘制下一帧；帧率统计和截图另等完整扫描结束，避免把提交次数当成显示帧率。
RGB565 Surface 按可见跨度逐行复制，2 倍／4 倍放大按源行展开并复用重复行。
存在系统不透明遮挡区时仍使用逐行路径，只复用应用像素，不复制状态栏、导航条
等原生 UI；透明层在行复用后单独合成，保留每个物理像素的透明度。
ARGB 同尺寸画面按行合成，按遮挡区和透明度平面跳过不可见跨度；其他缩放
与复杂混合保留通用合成。
Window 0.5 支持应用动态选择横屏、竖屏和 0°/90°/180°/270°。本板原生方向为
480×854；90°/270° 的逻辑画面为 854×480。非零角度首次分配一个约 801 KiB
的 PSRAM 缓冲，先按逻辑方向合成，再使用 P4 PPA 的 RGB565 硬件旋转写入
DSI DMA 缓冲。旋转事务完成后才提交显示；缓冲按 L2 缓存行对齐，由 IDF
驱动同步 CPU 缓存与 DMA。硬件初始化或事务返回错误时退回软件旋转。
PPA 只旋转，不进行插值缩放，保留像素画布的整数缩放效果。
旋转画面在首次 DMA EOF 完成缓冲交接后复用退出扫描的缓冲，让下一帧合成、
旋转与当前帧扫描并行；完整帧统计仍等待随后一次 EOF。截图和切换方向会先
排空待完成帧，避免读取正在复用的缓冲。此流水线不额外分配整屏缓冲。
RGB565 Surface 可在背景干净时跳过重复的 LVGL 绘制。铺满屏幕的纯视频或游戏帧
可直接合成。带黑边或有应用透明层的画面须先检查 LVGL 留边是否为纯色背景，
随后只填充这些留边，再合成应用画面。原生方向下，如果透明层完全位于视频
矩形内且性能浮层关闭，两个 DSI 缓冲可各自保留已填好的留边。
弹幕等应用透明 Canvas 的内容更新只刷新合成层，由板级呈现线程混合到 RGB565。
Video 读取等尺寸 RGB565、应用写入普通 Surface 和合成连续 RGB565 区域时，
Host 可由 DMA2D 搬运大块 PSRAM 数据。调用在传输完成后返回，可写缓冲的所有权
保持到完成时。CPU 处理首尾不足整缓存行的部分，保护同一行内的相邻数据。
小块、非连续行或硬件不可用时沿用软件复制。
同一个映射视频帧上的连续弹幕更新可合并入下一帧，最多等到当前帧开始合成后
80 毫秒。首次显示和清除透明层仍立即请求呈现。
系统透明层和不透明遮挡区继续触发正常合成。
画面位置或尺寸变化时，先重新绘制背景并检查新的留边。
通过公开的 LVGL 区域失效事件记录绘制版本；页面、系统栏或弹窗变化后，必须
先完成正常 LVGL 绘制才能恢复快速路径。原生方向直接写入退出扫描的 DMA
缓冲，交接完成后通过公开缓冲 API 将 LVGL 下一绘制目标重绑到已释放的缓冲。
铺满视口、尺寸一致的紧密 RGB565 Surface，在没有遮挡、透明层或弹窗时
直接交给 PPA 旋转，省去一次整屏逻辑缓冲复制；帧率浮层仅补绘自身的小区域。
其他旋转画面保留逻辑缓冲与 PPA。Host 的前台、解锁、恢复屏障、完整扫描统计和
截图等待规则保持一致；ARGB、非纯色背景、系统界面和缺失快照均走正常合成。
LVGL 任务和公共定时器继续运行；快速路径只省去重复的背景绘制，不暂停输入、
输入法、系统栏或息屏处理。桌面和设置页的旧控件树由系统框架在切页时销毁。
回到 0° 恢复原有直接绘制路径。物理触摸同步反变换，PXADB 输入及截图使用当前逻辑坐标。
退回桌面恢复系统方向，重新进入应用恢复该应用的方向请求。

GameRender 的 PSRAM 分配和缓存写回按配置的 L2 缓存行大小对齐，支持本板
128 字节缓存行；帧尾保留完整缓存行，避免写回相邻对象。
DSI／DW-GDMA 中断及帧完成回调驻留 IRAM，回调上下文与静态信号量驻留
内部 DRAM，Flash 存档暂停缓存时仍能继续扫描。串口每 10 秒输出扫描次数、
超时扫描间隔及 Surface 获取失败计数，并输出平均合成、旋转耗时和硬件／软件
旋转次数；背光日志仅在状态变化时输出。
PXA Surface、系统透明层、
锁屏、物理触摸优先级和 PXADB 输入都在同一个板级显示锁下协调。

## 触摸、导航与唤醒

触摸支持五个独立触点，按 ST7123 原始报告的固定槽保留触点身份；抬起一指
不会移动其余触点的 ID。五个 LVGL pointer 同时供原生触屏和 PXADB 多指测试
使用，真实触摸优先接管。读取短暂失败保留触点，连续失败 150 ms 后取消全部
触点并等待松手，防止误点击或卡住的拖动；唤醒、锁屏与系统按键同样取消旧输入。
GPIO52 中断唤醒输入任务；按住或中断线持续拉低时保留 16 ms 轮询兜底。
首次收到真实中断之前也维持此轮询，确认中断工作后空闲检查降为 500 ms。
读取失败按 10～160 ms 退避，避免连续错误重试占用总线。每 10 秒的诊断还包括
触摸中断、读取与错误次数，以及输入、LVGL 定时器耗时和直接呈现帧数；这些
耗时包含任务等待与抢占，不能直接换算为 CPU 占用率。

全屏应用请求永久隐藏系统栏时，系统仍保留底部边缘手势。三按键模式下从最底边
上滑可临时唤出导航，中间主页键返回桌面；右侧最近任务可划掉卡片结束应用。
手势模式保持底部上滑回桌面的操作。应用无法通过隐藏系统栏屏蔽此入口。

## BLE 与游戏手柄

ESPP4-A 默认构建 BLE 支持，通过板载 AIC8800D40LS-N 的 SDIO 接口与 Wi-Fi 共用无线驱动。开机后可在「设置 → 蓝牙」或控制中心开启。让手柄进入 BLE 配对模式，在蓝牙详情页扫描，发现手柄后即可点选。显示「手柄已就绪」后，支持 PXA 手柄事件的前台游戏即可接收按键。系统记住蓝牙开关和上次就绪的手柄，重启后可自动回连。

关闭蓝牙会断开手柄、清空按键并释放 NimBLE 的运行时内存。迁移旧构建配置时，使用新的 `PXA_FIRMWARE_BUILD_ROOT` 后执行 `tools/firmware.sh espp4-a build`。[手柄操作与构建配置](../../../host/esp-idf/components/pxa_bluetooth/README.md)

## 音频

音频输出由 PXA 混音工作线程写入 I2S；麦克风 RX 仅在授权捕获资源打开期间启用。
ES8311 使用 BCLK 派生时钟，NS4150 由 3.3 V 供电且控制脚通过电阻固定使能，
没有需要软件拉高的功放 GPIO。扬声器需接在板载 J1 接口；初始化和输出错误
通过 `espp4_audio` 日志报告。维护时可用 `-DPXA_ESPP4_AUDIO_SELFTEST=ON`
构建开机短音与 DAC 数字回采检查，普通固件默认关闭；数字回采通过仍须听音
确认扬声器端的实际输出。
Audio 0.16 的缓冲 PCM 模式可由语音应用显式请求：默认会话仍为 4 个 20 ms 包，
缓冲会话最多 24 个包（480 ms），预存 400 ms 或启动期限到达后播放。
队列排空后下一句重新预存，打断会清空队列并重置预存状态。ESPP4-A 将扩大的
约 139 KiB 混音工作区放在受预算管理的 PSRAM；其他板型保留默认包池大小。

## GC4023 相机

GC4023 使用 CSI RAW10、ISP 去马赛克与 Gamma、自动曝光及灰度世界白平衡，
通过 P4 硬件 JPEG 编码提供以下档位，原有档位 ID 保持稳定：

| ID | 拍摄尺寸 | JPEG 质量 | 用途 |
| --- | --- | --- | --- |
| 9 | 320×240 | 75 | 快速档，中央 4:3 裁切，原生像素预览 |
| 1 | 320×180 | 75 | 16:9 宽屏预览与录像 |
| 2 | 640×360 | 80 | 标准画质 |
| 3 | 160×90 | 60 | 减少 JPEG 数据量 |
| 4 | 480×270 | 78 | 屏幕宽度档 |
| 5 | 800×450 | 80 | 增加细节 |
| 6 | 960×540 | 78 | 中高分辨率 |
| 7 | 1280×720 | 70 | 720p |
| 8 | 1920×1080 | 60 | Host 默认 1080p 流畅，直接使用原生 CSI 帧编码 |
| 10 | 1920×1080 | 82 | 相机 App 照片默认 1080p 高清，需 peripherals 0.8 |
| 11 | 240×320 | 75 | 竖屏 4:3，对应横屏 ID 9 |
| 12 | 180×320 | 75 | 竖屏 16:9，对应横屏 ID 1 |
| 13 | 270×480 | 78 | 竖屏屏幕宽度档，对应横屏 ID 4 |
| 14 | 720×1280 | 70 | 竖屏 720p，对应横屏 ID 7 |
| 15 | 1080×1920 | 60 | 竖屏 1080p 流畅，对应横屏 ID 8 |
| 16 | 1080×1920 | 82 | 竖屏 1080p 高清，对应横屏 ID 10 |

高清档的 JPEG 单帧上限为 1 MiB，其余档保持 256 KiB；复杂画面超过档位
上限时报告限制错误。旧客户端枚举不到高清档，默认回退到 1080p 流畅档。
传感器固定为 25 FPS，实际录像速度取决于 JPEG 编码、显示及存储。
1080p 使用 PPA 将 CSI 帧按 7/16 缩为 840×472（竖屏为 472×840），直接写入尚未发布的 Core 预览图像，
在 480×854 屏幕上按原始像素居中显示，避免 CPU 遍历完整 1080p 帧与屏幕放大重采样。
较小的窗口按比例缩小，PPA 不可用时回退到 CPU 小预览。
Core 图像分配器为 DMA 额外保留并计入资源预算的对齐空间；只有实际像素地址和长度满足缓存行要求时才直写，
否则使用暂存后复制的路径。PPA 完成并同步缓存后才发布图像，不覆盖仍由 UI 或其他消费者持有的预览。
显示 DPI 与 CSI 使用 IDF 的同一 DW-GDMA 中断组；本板将相机工作线程固定在初始化显示的核心，
确保 CSI 中断在同核注册。其他板型保持原有的任务调度方式。

构建时可用 `-DPXA_ESPP4_CAMERA_DMA_IMAGE_SELFTEST=ON` 开启内存 DMA 自检，默认关闭。
它在启动 CSI 前，用独立内存中的两种图案、横竖两种方向比较 PPA 暂存与 Core 图像的完整输出，
并检查旧图像在后续 DMA 后保持不变；失败会拒绝启动相机。测试图案不会显示或写入文件。
离线所有权与失败回退测试使用 `python3 firmware/boards/espp4-a/tests/test_camera_preview_image.py`，
公共相机任务的测试使用 `bash firmware/components/pxa_board_common/tests/test_rgb.sh`。
JPEG 编码器直接写入 Host 中对齐到 128 字节的帧流缓冲，避免编码结果的额外复制。
竖屏档按顺时针 90° 旋转传感器画面，JPEG 与 MKV 保存实际竖屏尺寸。
原生竖屏使用 PPA 旋转到一个固定的 1080×1920 RGB565 DMA 缓冲，再做硬件
JPEG 编码；CSI 归还前已完成旋转，避免编码期间覆盖源图。PPA 故障时回退
CPU 变换，小尺寸竖屏合并缩放与旋转，不创建完整传感器尺寸的中间图像。
竖屏 1080p 比横屏额外需要约 4 MiB DMA 存储，按快门时才为拍照分配。
预览缓冲优先由 PPA 直接写入 Core 图像，缺少暂存空间时使用较小的 CPU 预览。
其他档位直接从 CSI 帧生成小预览，不分配拍摄尺寸的预览中间图像。
320×240、320×180 档的预览图像同时作为 JPEG 输入 DMA 的只读缓冲；
1080p 直接读取受持有保护的 CSI 帧，其余档位只为 JPEG 保留一次缩放。
编码为独立图像后提前归还 CSI 帧；Flash 写入等背压后丢弃超过 80 ms 的旧帧，
等待当前画面。录像的 JPEG 和预览复用同一帧。相机硬件仅在获得
`camera.jpeg` 权限后由相机工作线程启动，关闭后停止采集并释放 DMA 缓冲、
ISP、JPEG、LP-I2C 和 MCLK。摄像头不重新配置或释放显示共享的 MIPI LDO3。
两个固定 1080p CSI 缓冲与当前档位的编码缓冲为有界板级 DMA 内存；发布到
Core 的图像另受8 MiB外部资源预算约束。固定 CSI 双缓冲与缩放、预览缓冲分别
分配，避免录像、相册访问后的堆碎片要求一次连续分配约13 MiB。板级 DMA 与
Core 资源的合计用量仍须用实际 PSRAM 空闲值检查。CSI 和显示的 DMA 中断保持缓存暂停期间可用。
`src/carrier/camera.lf` 补齐当前 IDF 未纳入 IRAM 的 DW-GDMA 传输配置函数，确保相册
写入 Flash 时 CSI 中断可以继续交接缓冲；ISP 使用独立 160 MHz 时钟源。
普通内存 JPEG 通过板级完整图像解码入口复用 `esp_lv_decoder`，避免把其仅供
分片格式使用的区域回调应用于相册 JPEG。PXA 图片服务按调用方请求的宽高和
像素预算解码，原始尺寸取自 JPEG 文件头。缩略图可以直接缩小解码，漫画正文
在预算内可以保留原图尺寸。普通 LVGL 预览在边长超过 640 像素时仍将解码
长边限制为 512 像素。

## TF 卡与 SDIO 总线

无 SD 卡时继续启动，挂载失败不会格式化存储卡。

TF 卡在无线模组完成共享 SDMMC 初始化后挂载，配置为四线 2.5 MHz、固定
3.3 V，不请求 1.8 V UHS 电压切换。接线与 DevKit v1.1 原理图一致；DAT0～3、
CMD 及检测脚有 51 kΩ 上拉，CLK 直接连接。上电前通过 GPIO4 关闭 Q1，
拉低数据/命令线协助放电，等待 2 秒后释放引脚并重新供电，避免卡片异常状态
跨主控复位保留。
GPIO4 在启用输出前设为最弱驱动级别 0，以限制电源开关边沿；默认驱动可能在
插卡上电时使 USB 串口桥断连。此设置只作用于电源控制，不改变 SD 总线驱动。
卡初始化前将 GPIO39～44 的驱动强度设为级别 1。IDF 的最大驱动强度以及
更高的时钟在本板与当前 SDSC 卡组合上出现写入 CRC 错误或超时，因此不直接
沿用上游的 10 MHz。仍使用四线和多块 DMA；提高频率前需重新验证大文件写入、
回读校验与无线共存，不能用成功挂载或小文本读写作为稳定性依据。
`espp4_a_sd_bus.h` 的递归协议锁覆盖整段卡初始化、块读写及无线 CMD52/CMD53，
保留 CMD55/ACMD 和数据/状态命令序列的插槽所有权；不锁住 SDIO 中断等待。
SD 挂载时优先在 PSRAM 预留 16 KiB 对齐的 DMA 缓冲，供不满足直传条件的读写
复用。支持对齐直传的请求仍使用调用方缓冲，避免每次传输临时占用内部 DMA 堆。
每次块命令最多 16 KiB，保持在当前 IDF 默认四个 DMA 描述符的窗口内，
已满足 DMA 条件的缓冲不额外复制。写命令在原生控制器锁内等待 DAT0 忙状态
结束，超时及错误仍交给上层处理，不自动重试或格式化。
`PXA_ESPP4_SD_SINGLE_BLOCK` 只供排查多块命令问题，默认关闭。
当前持续 TF 写入仍可能触发触摸控制器 I2C NACK，之后读取持续失败，重启可
恢复。触摸退避只限制失败重试与总线占用，并未修复此问题；不能以文件回读
校验通过代替触摸与存储同时工作的验证。
开发构建可用 `-DPXA_ESPP4_SD_SELFTEST=ON`，在独立临时目录内写入并读回
4 MiB 加 37 字节，检查 CRC、文件尾及缓冲边界，报告原生 VFS 读写速度；
成功后删除自己创建的文件，失败时保留诊断文件。正式固件默认不包含该测试。
`tests/sd_probe_fw` 是独立 IDF 诊断程序，串口命令可比较总线宽度、频率、驱动强度
及传输块数，使用 POSIX 读写直接测试对齐的 DMA 缓冲。仅将其应用镜像写入
`0x10000`，测试结束后恢复 PXA 应用；不烧写诊断工程的分区表或引导程序。
挂载点为 `/pxa/sdcard`，使用 UTF-8 长文件名，支持直接安装相机应用，
其私有相册随应用保存在同一卷。相机应用支持 JPEG 拍照、MJPEG/Opus MKV
录像及相册回放；麦克风需要另行取得 `audio.capture/microphone` 权限。
本板每应用私有文件总配额为 16 MiB，照片和录像共享配额，且仍受卡片剩余
空间限制。挂载失败时不会格式化卡片，移除卡片前应先停止录像并退出相机。

## 工厂镜像与应用安装

`factory` 应用分区为 7 MiB，`pxa_data` 从 `0x710000` 开始，占用剩余
`0x8f0000` 字节。固件烧录不覆盖该数据分区；已有数据挂载失败时保留原内容。
首次出厂接入可使用通用工厂配置生成带系统字体的 LittleFS 镜像：

```sh
out="local/artifacts/espp4-a/$(date +%Y%m%d-%H%M%S)"
mkdir -p "$out"
tools/factory.sh image espp4-a --profile factory/profiles/generic.toml \
  --output "$out/pxa_data.bin"
```

为新设备烧录此镜像到 `0x710000` 后重启。对已有设备，先备份数据，按
项目的 PXA 应用交付流程迁移；不要把工厂镜像当作日常应用安装方式。
后续使用 PXADB 安装独立的 `.pxa` 应用。设备目标是 `esp32-p4`，AOT
产物必须匹配此目标；不能安装 S3 或 S31 的专用机器码。
像素游戏应使用 `pxa build ./game --target esp32p4 --aot-only` 构建 P4 原生包。
仅提供通用 WASM 时会使用解释执行，安装兼容不代表具有原生包的帧率。
比较板卡性能时应固定游戏版本、场景和画布尺寸，并统计实际完成显示的帧。

SDK 和工作区打包工具共用 P4 v3.2 的 AOT 配方。`esp32-p4` 产物采用 `riscv32` / `ilp32f`，
默认启用 Zba/Zbb/Zbs、Zcb、乐鑫 PIE 标量指令及非对齐访问优化。构建产物的 provenance
记录最低芯片版本。需要同时记录已核实的实机芯片版本时，可使用板级构建脚本：

```sh
python3 firmware/boards/espp4-a/tools/build-v3-app.py local/pxa-apps/duke3d \
  --chip-revision 3.2 --output "local/artifacts/espp4-a-v3/$(date +%Y%m%d-%H%M%S)/duke3d"
```

## 像素加速与显示自检

`PXA_ESPP4_PIXEL_ACCEL` 默认开启，使用两个 HP 核上的 PIE 指令加速 RGB565
填充及精确 2/4 倍最近邻展开。接入原生 LVGL 实色填充、GameRender 填充和
板级 Surface 放大；遮罩、混合、对齐不满足要求或未绑定核心的任务继续使用
原有实现。PPA 继续承担整屏旋转；其缩放使用插值，不能替代像素游戏的精确
最近邻展开。`PXA_ESPP4_PPA_FILL` 默认关闭，仅供比较大面积清屏使用。
原生 LVGL 默认启用 `PXA_ESPP4_LVGL_PPA_FILL`，将 PSRAM 中大块不透明实色
区域交给 PPA。DMA 只覆盖区域内部完整对齐的缓存行，首尾行继续由 CPU 填充；
硬件调用失败后，本次启动回退到原有路径。可用
`-DPXA_ESPP4_LVGL_PPA_FILL=OFF` 关闭此加速。
开发构建可用 `-DPXA_ESPP4_LVGL_PPA_SELFTEST=ON`，在首次硬件填充前检查
RGB565 颜色、对齐和相邻保护区；此检查及其计时日志默认关闭。
开发构建可用 `-DPXA_ESPP4_PIXEL_SELFTEST=ON`，启动时分别在两个 HP 核
运行像素差分、边界检查及填充/展开微基准；正式固件默认不包含此测试。

`tests/display-probe` 提供不写存档的原生 GameRender 测试应用：四个色块与移动
标记持续重绘，点击切换四个方向。按应用签名流程构建为 `esp32p4` 包后，
可用 `tools/device/measure-display.py` 测量；`--install --keep-installed` 安装并
记录本轮测试包归属，之后使用相同的包和 `--ownership` 文件对比固件。
每次使用新的 `--output` 目录，日志、截图和结果统一放在 `local/artifacts/<topic>/<YYYYMMDD-HHMMSS>/`。
最终一轮加 `--cleanup`，只移除本轮安装的测试应用并检查原有应用及版本仍在。
测试期间独占串口，关闭其他烧录和监视进程；截图及内存查询均在计时窗口外执行。

硬件旋转的整屏逐像素比对可在开发构建中通过
`-DPXA_ESPP4_ROTATION_SELFTEST=ON` 启用。首次进入非零方向时测试三种旋转，
比较 PPA 输出与软件参考实现，临时使用约 1.6 MiB PSRAM，完成后释放。
此检查默认关闭，正式固件不包含测试代码和临时缓冲。

## 视频与内存预算

Host 视频后端支持软件 H.264 / MJPEG，能力与内存约束见
[编解码器说明](../../components/pxa_video_codecs/README.md)。本板的 PXA 外部
资源预算按检测到的 PSRAM 容量的一半设置。视频默认使用本地
`esp_openh264` 的异步解码后端，颜色转换通过 PPA 加速。
使用 `-DPXA_H264_DECODER=generic` 可切换到通用解码器。
Surface 和音频队列使用同一资源预算。
每次分配仍检查实际空闲 PSRAM，并保留至少总容量八分之一的原生堆余量。
超出预算时返回错误。可选的双核解码须另行核对板级预算。

## 无线与许可证

无线驱动随源码保存在 `vendor/p4_wireless/`，固定于上述上游提交并保持原样。
它支持 STA 或 SoftAP，不支持 APSTA。共享的 [pxa_wifi](../../../host/esp-idf/components/pxa_wifi/include/pxa_wifi/manager.h)
先停止当前模式，再启动另一模式。热点配网提交后，设备关闭热点并尝试连接目标网络。
日常联网可直接在系统 Wi-Fi 设置中扫描和连接。
`src/sdio.cc` 在 SDMMC 公共 API 边界为不满足当前 IDF DMA 对齐要求的
无线缓冲提供内部 DMA 暂存，保留原始地址、传输长度及错误返回，不修改厂商库。
板级 RTOS 包装将无线总线工作线程的最小栈设为 6 KiB，满足当前 IDF 的
SDMMC 调用深度。启动时暂留 40 KiB 连续 SRAM，串口服务初始化后交还给
PXA 运行时，避免外围设备分配将运行时线程所需的连续栈空间碎片化。

`p4_wireless` 采用厂商专用许可，只允许在 SmartArduino 或其授权分销商的
ESPP4-A 模组上使用和随产品原样分发。必须保留
`vendor/p4_wireless/LICENSE`，不得修改二进制或绕过模组授权。
ST7102 初始化表采用上游 Apache-2.0 许可，完整许可证保存在
`vendor/LICENSE.upstream`。newlib 和 GCC 运行库的归属声明保存在
`vendor/runtime-licenses/`；自动许可门禁固定审查通过的目标归档和许可证哈希。

GC4023 的 ESP32 适配保留 SmartArduino 的 Apache-2.0 许可，寄存器及增益表
核对自 OpenHisilicon 的 MIT 传感器库，保留 Shenshu 原始版权。OpenHisilicon
对传感器库和内核模块分别声明 MIT 与 GPL，固件只使用前者。固定来源、完整
许可及修改说明见 `vendor/gc4023/NOTICE`，不以无许可的 HiSpark 副本作为授权依据。

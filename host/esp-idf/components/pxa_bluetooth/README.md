# PXA 蓝牙设置、设备发现与手柄

系统设置和应用共享同一个蓝牙适配器。ESP32-S31 使用 Bluedroid，提供 BLE 和经典蓝牙发现。ESP32-S3 使用片上 BLE 控制器和 NimBLE。ESPP4-A 使用板载 AIC8800 的 SDIO HCI 和 NimBLE。三个目标均支持一条 BLE 连接。应用通过发现服务 0.1 查询固件支持的传输类型。设备改名、可发现和 BLE 连接由系统设置管理。

## 连接 BLE 游戏手柄

1. 让手柄进入 BLE HID（HID over GATT）配对模式。
2. 打开「设置 → 蓝牙」，开启蓝牙并扫描 BLE 设备。手柄出现在列表后即可点选，系统会停止扫描、加密链路并订阅输入报告。页面显示「手柄已就绪」后即可使用。
3. 打开支持 PXA 手柄输入的游戏。蓝牙手柄连接后占用主手柄槽位。断开或关闭蓝牙会清空按键，有板载手柄的设备会恢复板载输入。

在桌面、设置和系统弹窗中，方向键或左摇杆移动焦点，A 确认，B 返回。切回游戏后，前台游戏可继续接收手柄事件。

系统将蓝牙开关和最后一只已就绪的手柄保存在 NVS。重启后恢复开关，手柄开机并进入可连接状态时会自动回连。手动断开会清除自动回连目标，再次连接后恢复。

输入支持 Game Pad 和 Joystick 的 HID 应用集合。方向键、方向帽和左摇杆映射到 PXA 的四个方向键。通用 Button Usage 1 至 8 依次映射为 A、B、X、Y、L、R、Select、Start。前台应用收到数字按键事件。适用范围为一只使用标准 BLE HID 输入报告的手柄。

## 两台设备互连

1. 在两台 S31 设备上打开「设置 → 蓝牙」。点本机名称可改名，限 29 个 UTF-8 字节。系统在名称发生变化时写入 NVS，关机后保留。GameKit 2 和 Mosaico 各有独立的默认名称。
2. 在接收端开启蓝牙，选择允许附近设备发现。120 秒内，附近设备可通过 BLE 或经典蓝牙发现本机。此窗口也允许一条临时 BLE 连接。关闭蓝牙、手动结束窗口以及连接成功都会结束可发现状态。
3. 在另一端扫描 BLE，点击列表中的可连接设备。页面按控制器报告显示连接状态。可在两端断开，也可在发起端取消正在建立的连接。连接等待上限为 20 秒。

经典蓝牙查询可用于查找设备名及地址。手柄配对、绑定和输入订阅由系统的 BLE HID 主机处理。

## 生命周期与成本

- 系统有权开关适配器。首次启动时蓝牙关闭，后续启动恢复上次设置。设置首页、蓝牙页和控制中心共用一个开关状态。S31 在启动前检查内部 DMA 堆，资源不足时保持关闭。
- 一次只运行一种传输的扫描。BLE 扫描窗口与间隔之比为 1:4，默认时长 8 秒。经典蓝牙查询以 1.28 秒为单位，设备名查询可能延长完成时间。
- 电源、发现及连接命令由同一个短时任务串行执行。可发现和等待连接期间，该任务阻塞等待事件或到期。操作结束后任务退出。结果数组首次扫描时分配，最多 16 项，以地址类型和地址去重。缓存满后优先保留有名称的设备，同类中优先保留信号较强者，替换阈值为 8 dB。其余设备保留原位置。取得相同 generation 时只复制元数据。本机名称、可发现和连接状态使用单独的版本号，身份变化不会触发扫描列表拷贝。
- 扫描自然结束后，持有者可以继续读取缓存。退出扫描页、关闭应用句柄、关闭蓝牙或开始下一次扫描会释放或替换旧会话。延迟到达的结果按令牌核对归属。
- 关闭蓝牙会取消扫描，结束广播，断开连接并释放结果缓存和命令任务。S31 反初始化 Bluedroid。使用通过重复开关回归的 ESP-IDF 控制器版本时，也反初始化控制器，释放其动态内存。未匹配该版本的 S31 构建只禁用控制器，保留它再次启用所需的内存。S3 关闭时停止并反初始化 NimBLE host 和控制器。

## 接口

原生系统通过 `pxsys_bt_provider_t` 读取快照、申请扫描令牌和结束会话。系统开关状态通过各板已有的状态发布周期更新。适配器的状态转换和错误可由蓝牙页面单独读取。应用的 `bluetooth.scan` 权限和 `nearby` 范围在 Host 端检查，每个前台组件只能读取自己申请的会话。应用可以按页读取设备，每页最多四项。权限回收、组件退出或转入后台都会关闭扫描句柄。[应用协议与调用顺序](https://github.com/SmartArduino/pxa-system/blob/main/spec/draft/bluetooth.md)

按需初始化、适配器状态与扫描会话分离的设计参考了 openVela 的公开接口。固件直接调用 ESP-IDF 的后端。[openVela 适配器接口](https://github.com/open-vela/frameworks_bluetooth/blob/dev/framework/include/bt_adapter.h)、[openVela BLE 扫描接口](https://github.com/open-vela/frameworks_bluetooth/blob/dev/framework/include/bt_le_scan.h)、[ESP32-S31 蓝牙 API](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s31/api-reference/bluetooth/index.html)、[ESP32-S3 蓝牙 API](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/api-reference/bluetooth/index.html)。

## 构建

板级构建通过 `-DPXA_BLUETOOTH_DISCOVERY=ON` 启用扫描、连接和 BLE 手柄支持。ESPP4-A、Pai Touch、DOIT ESP32-S31 DevKit、GameKit 2 和 Mosaico 默认启用。切换配置时使用独立的 `PXA_FIRMWARE_BUILD_ROOT`，避免已有 sdkconfig 覆盖选项。GameKit 2 需核对板上 factory 分区和 LittleFS 地址，再选择匹配的镜像。[GameKit 2 构建与分区](https://github.com/SmartArduino/pxa-workspace/blob/master/firmware/boards/doit-gamekit-2/README.md)、[Pai Touch 构建选项](https://github.com/SmartArduino/pxa-workspace/blob/master/firmware/boards/pai-touch/README.md)

## 真机发现回归

在已激活项目所用 ESP-IDF 的终端中，从仓库根目录执行以下命令。把 `chip` 改为 `esp32s3` 可构建 BLE 版本。工程直接编译固件的蓝牙组件并复用对应芯片的协议栈配置。

```sh
chip=esp32s31
run="$PWD/local/artifacts/bluetooth-device/$(date +%Y%m%d-%H%M%S)"
mkdir -p "$run"
IDF_COMPONENT_MANAGER=0 idf.py -C host/esp-idf/components/pxa_bluetooth/tests/device \
  -B "$run/$chip" -DIDF_TARGET="$chip" build > "$run/$chip.log" 2>&1
```

测试镜像启动时先初始化板载 NVS，协议栈可正常读写蓝牙命名空间。NVS 初始化失败会输出含错误码的 `BT_TEST_RESULT FAIL` 并直接结束测试。独立测试板运行镜像后会执行三轮开机、扫描及关机，第二轮取消扫描，另外两轮检查自然结束和会话释放。每个阶段通过串口输出 `BT_TEST`，包含耗时、内部堆可用字节和最大连续块、PSRAM 容量与可用空间、任务数。若需测量板载 PSRAM，可用 `-DPXA_TEST_BOARD_DEFAULTS=/绝对路径/板级内存.defaults` 追加与硬件匹配的内存配置。默认未启用 PSRAM 时容量为零。以 `BT_TEST_RESULT PASS` 和 `completed_cycles=3` 验收，附近没有设备时结果数允许为零。对比同一固件的三次 `off_idle` 可观察首次初始化的保留开销和重复开关后的变化。

两台 S31 测试板可复用上面的工程，分别在独立构建目录中添加 `-DPXA_BT_PEER_TEST=gamekit2` 或 `-DPXA_BT_PEER_TEST=mosaico`。另一端也可以运行完整系统的蓝牙设置页。探针串口列出单字符命令，支持改名、开启和结束可发现、按名称分别扫描 BLE 和经典蓝牙、发起和断开 BLE 连接。以双方报告的地址、名称及物理连接事件验收。

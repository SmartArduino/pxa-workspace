# PXA 蓝牙设备发现

系统设置和应用共享同一个蓝牙适配器。ESP32-S31 使用 Bluedroid 执行 BLE 扫描和经典蓝牙查询，ESP32-S3 使用 NimBLE observer 执行 BLE 扫描。应用可以查询当前固件实际提供的传输类型。服务版本 0.1 提供设备发现，连接、配对、HID 和音频需要各自的协议实现。

## 生命周期与成本

- 系统有权开关适配器。开机状态为关闭，进入设置或查询能力不会初始化控制器。设置与控制中心共用同一个开关。
- 一次只运行一种传输的扫描。BLE 扫描窗口与间隔之比为 1:4，默认时长 8 秒。经典蓝牙查询以 1.28 秒为单位，设备名查询可能延长完成时间。
- 电源和扫描命令在短时任务里串行执行，控制器回调只更新有界缓存。命令完成后退出调度任务。结果数组首次扫描时分配，最多 16 项，以地址类型和地址去重。缓存满后优先保留有名称的设备，同类中优先保留信号较强者，替换阈值为 8 dB。其余设备保留原位置。取得相同 generation 时只复制元数据。
- 扫描自然结束后，持有者可以继续读取缓存。退出扫描页、关闭应用句柄、关闭蓝牙或开始下一次扫描会释放或替换旧会话。延迟到达的结果按令牌核对归属。
- S31 首次启用后，关闭蓝牙会停止控制器并反初始化 Bluedroid。为支持同次开机再次启用，控制器保留初始化所需的内存。S3 关闭时会停止 NimBLE host，并调用端口的反初始化接口。

## 接口

原生系统通过 `pxsys_bt_provider_t` 读取快照、申请扫描令牌和结束会话。系统开关状态通过各板已有的状态发布周期更新。适配器的状态转换和错误可由蓝牙页面单独读取。应用的 `bluetooth.scan` 权限和 `nearby` 范围在 Host 端检查，每个前台组件只能读取自己申请的会话。应用可以按页读取设备，每页最多四项。权限回收、组件退出或转入后台都会关闭扫描句柄。[应用协议与调用顺序](../../../deps/pxa-system/spec/draft/bluetooth.md)

按需初始化、适配器状态与扫描会话分离的设计参考了 openVela 的公开接口。固件直接调用 ESP-IDF 的后端。[openVela 适配器接口](https://github.com/open-vela/frameworks_bluetooth/blob/dev/framework/include/bt_adapter.h)、[openVela BLE 扫描接口](https://github.com/open-vela/frameworks_bluetooth/blob/dev/framework/include/bt_le_scan.h)、[ESP32-S31 蓝牙 API](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s31/api-reference/bluetooth/index.html)、[ESP32-S3 蓝牙 API](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/api-reference/bluetooth/index.html)。

## 构建

板级构建可通过 `-DPXA_BLUETOOTH_DISCOVERY=ON` 选择适配的协议栈。切换配置时使用独立的 `PXA_FIRMWARE_BUILD_ROOT`，避免已有 sdkconfig 覆盖选项。GameKit 2 需核对板上 factory 分区和 LittleFS 地址，再选择匹配的镜像。[GameKit 2 构建与分区](../../boards/doit-gamekit-2/README.md)、[Pai Touch 构建选项](../../boards/pai-touch/README.md)

## 真机发现回归

在已激活项目所用 ESP-IDF 的终端中，从仓库根目录执行以下命令。把 `chip` 改为 `esp32s3` 可构建 BLE 版本。工程直接编译固件的蓝牙组件并复用对应芯片的协议栈配置。

```sh
chip=esp32s31
run="$PWD/local/artifacts/bluetooth-device/$(date +%Y%m%d-%H%M%S)"
mkdir -p "$run"
IDF_COMPONENT_MANAGER=0 idf.py -C firmware/components/pxa_bluetooth/tests/device \
  -B "$run/$chip" -DIDF_TARGET="$chip" build > "$run/$chip.log" 2>&1
```

测试镜像启动时先初始化板载 NVS，协议栈可正常读写蓝牙命名空间。NVS 初始化失败会输出含错误码的 `BT_TEST_RESULT FAIL` 并结束测试，保留原有分区内容。独立测试板运行镜像后会执行三轮开机、扫描及关机，第二轮取消扫描，另外两轮检查自然结束和会话释放。每个阶段通过串口输出 `BT_TEST`，包含耗时、内部堆可用字节和最大连续块、PSRAM 容量与可用空间、任务数。若需测量板载 PSRAM，可用 `-DPXA_TEST_BOARD_DEFAULTS=/绝对路径/板级内存.defaults` 追加与硬件匹配的内存配置。默认未启用 PSRAM 时容量为零。以 `BT_TEST_RESULT PASS` 和 `completed_cycles=3` 验收，附近没有设备时结果数允许为零。对比同一固件的三次 `off_idle` 可观察首次初始化的保留开销和重复开关后的变化。

# PXA 原生模拟器探针

ESPP4-A 可选构建项 `CONFIG_PXA_NATIVE_EMULATOR_PROBE` 为同一个签名探针提供固件静态核心和 PSRAM 按需装载核心。探针先运行包内 AOT 核心，再分别运行两个原生核心。三条路径编译同一份 Peanut-GB 及固定测试卡带，使用相同的输入、RGB565 输出和 Surface。测试卡带随源码构建，模拟原始 Game Boy CPU 与 LCD。探针用于验证执行路径及资源生命周期。

## 构建

ESPP4-A 的独立实验配置需要 `CONFIG_SPIRAM_XIP_FROM_PSRAM=y`、`CONFIG_PXA_NATIVE_EMULATOR_PROBE=y` 和 `CONFIG_PXA_NATIVE_EMULATOR_PUBLISHER`。最后一项填签名公钥 DER 的 SHA-256 十六进制值。固件构建在 `espp4-a/esp-idf/pxa/` 下生成 `peanut-gb.esp32-p4.pxn`，并将镜像 SHA-256 编译到 Host。

在 ESP-IDF 环境中构建固件后，从仓库根目录打包：

```sh
export PXA_SIGNING_KEY=/path/to/probe-publisher-private.pem
extensions/native-emulator/tools/package_probe.sh "$artifacts" \
  "$firmware_build/espp4-a/esp-idf/pxa/peanut-gb.esp32-p4.pxn"
```

使用 PXADB 安装 `$artifacts/packages/pxa-pxa-native-emulator-probe.pxa`。探针日志每种路径输出 120 帧的输出哈希、核心调用耗时和提交数。设备测试脚本需要串口、设备序列号、本地包和产物路径，使用 `tests/device_probe.py --help` 查看参数。

## 运行约束

- Host 用签名应用身份和已批准镜像哈希验证请求。可执行页最多一页，动态镜像自包含，链接时禁止可写全局区和运行时符号导入。升级批准镜像需要重新构建固件。
- 模块状态属于 PXA 组件句柄。每帧同步借用 Guest 帧缓冲，返回后不保留指针。后台暂停推进，退出时由运行时撤销句柄并解除可执行映射。
- 机器码运行在 Host 的权限级别。该构建项适用于开发机，要求试验版本固定镜像并保持系统现有的 PMP 配置。附带的核心及归属声明见 `apps/pxa-native-emulator-probe/vendor/peanut-gb/`。

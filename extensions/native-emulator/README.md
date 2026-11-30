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

## GBA 原生后端

`pxa-gba` 的各目标分包共用应用 ID、签名身份、发布版本和私有数据目录。默认使用应用内的 gpSP 内核。支持原生服务的固件会在游戏库显示内核选择按钮，切换后从下一款打开的游戏生效。原生服务 `33029` 使用 MIT 的 SkyEmu GBA 核心和 MIT 的 Cult-of-GBA BIOS。原生后端打开失败时，应用自动用 gpSP 重开同一 ROM。两个核心各自使用电池存档文件，gpSP 继续读取原有电池存档和即时快照。

- ESPP4-A 和 ESP-Mosaico 可用 `CONFIG_PXA_NATIVE_GBA=y` 和 `CONFIG_PXA_NATIVE_GBA_STATIC=y` 将核心链接进实验固件。`CONFIG_PXA_NATIVE_GBA_PUBLISHER` 填应用签名公钥的 SHA-256 指纹。
- P4 v3.2 还可启用 `CONFIG_PXA_NATIVE_GBA_DYNAMIC=y` 和 `CONFIG_SPIRAM_XIP_FROM_PSRAM=y`。构建产物 `esp-idf/pxa/gba.esp32-p4.pxn` 随应用资产分发，固件批准该镜像的精确哈希。仅测试动态路径时，可关闭 `CONFIG_PXA_NATIVE_GBA_STATIC` 以节省固件中的核心代码空间。

### 构建商城分包

在工作区的产物目录准备独立的发行工作区，使用支持 P4 v3.2 编译配置的 PXA DevKit。将 `pxn` 指向同版本 P4 固件生成的 `gba.esp32-p4.pxn`，将 `devkit` 指向发行用 DevKit 的绝对路径。省略镜像参数可构建静态后端发行包。脚本从 `local/pxa-apps` 复制前端，也可通过 `PXA_APPS_SOURCE_ROOT` 指定源码。

```sh
out="$PWD/local/artifacts/gba-store-variants/$(date +%Y%m%d-%H%M%S)"
app=$(extensions/native-emulator/tools/package_gba.sh "$out" "$pxn")
kit="$PWD/deps/pxa-system/ai"
uv run --locked --project "$kit" "$kit/agent.py" --workspace "$out" setup \
  --engine native --sdk "$devkit" --sdk-version "$(cat "$devkit/VERSION")" --no-mcp --no-smoke
"$devkit/bin/pxa" build "$app" --target wasm --offline --update-lock --output "$out/local/artifacts/lock-check"
"$out/.pxa/pxa" store build "$app" --targets esp32p4 esp32s31 esp32s3
```

构建前通过 `PXA_SIGNING_KEY` 指定已有的 `pxa-gba` 发布密钥，指纹须与原生固件配置一致。首次构建更新暂存项目的 `pxa.lock`，后续构建复用缓存。SDK 会为各个 AOT 目标和通用 Wasm 生成独立签名包。只有 P4 分包包含 `.pxn` 和对应 MIT 许可，模块哈希是签名包内容的一部分。发布时把本次暂存项目和构建输出的 `packages.json` 交给 `store publish-targets`，整组归入商城的同一个 `pxa-gba` 版本。

打开会话时，Host 检查签名应用和 ROM 文件句柄，完成 ROM 校验与保存类型探测，返回专属句柄。ROM 缓存按 32 KiB 页读取，最多 32 页。Host 在打开时取得并保存核心的逐帧函数，静态和动态路径随后使用同一个 `STEP` ABI。一次 `pxa_io()` 包含按键和输出标记，RGB565 和 PCM 直接写入调用借出的缓冲。可跳过画面输出或静音，模拟时间和音频状态继续推进。会话关闭时释放分页缓存和核心状态，动态路径同时释放可执行映射。

原生服务在固件中默认关闭。应用签名、模块批准哈希和可执行映射检查均在打开阶段完成。机器码以 Host 权限运行，固件只执行其构建时批准的镜像。在具备静态核心的固件中，缺少动态模块时可使用静态核心。

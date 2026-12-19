# PXA 固件 0.13.0

## 中文

本版提供 ESPP4-A、DOIT GameKit 2、M5Stack Tab5 和 LilyGo T-Deck 的 16 MiB Flash 固件。请按机身型号选包。其他型号可在[历史版本](https://github.com/SmartArduino/pxa-workspace/releases)查找对应固件。

| 板型 | 应用分区起点 | 应用分区大小 | 数据分区起点 |
| --- | --- | --- | --- |
| espp4-a | `0x10000` | `0x700000` | `0x710000` |
| doit-gamekit-2 | `0x10000` | `0x6F0000` | `0x700000` |
| [m5stack-tab5](https://github.com/SmartArduino/pxa-workspace/releases/download/v0.13.0/pxa-firmware-0.13.0-m5stack-tab5.zip) | `0x10000` | `0x700000` | `0x710000` |
| [lilygo-t-deck](https://github.com/SmartArduino/pxa-workspace/releases/download/v0.13.0/pxa-firmware-0.13.0-lilygo-t-deck.zip) | `0x10000` | `0x6F0000` | `0x700000` |

**Tab5 与 T-Deck 固件尚未真机验证。** Tab5 仅支持 ESP32-P4 v3.1 及以上的 Tab5X。初次安装会覆盖出厂固件，试用前请备份并确认可恢复出厂固件。

**GameKit 2 的旧版 5 MiB 布局从 `0x510000` 开始存放数据，直接写入新版应用会破坏数据。** 请先导出存档、应用数据和设置，再完整安装并恢复数据。能否保留数据以完整分区表是否一致为准。

- 首次安装或迁移分区时，在[网页烧录工具](https://pxa.doit.am/flash/)选择完整安装。手动烧录使用对应的 `-merged.bin`，起点为 `0x0`。它包含启动程序、分区表、固件、中文字体和 PXA 应用商城 0.9.16，会覆盖机内应用、数据与设置。
- 仅当设备分区表与发行包完全一致时，才可在 `0x10000` 写入 `-app.bin`。此方式保留原有字体、商城和用户数据。联网后在商城检查更新。ZIP 内含写入说明、分区信息和各镜像。
- 本版改进 Wi-Fi 切换、视频帧输出和内存分配。GameKit 2 还调整了音量曲线、音频缓冲与双核视频播放路径。实际播放效果取决于片源、网络与设备负载。

## English

This release covers ESPP4-A, DOIT GameKit 2, M5Stack Tab5 and LilyGo T-Deck with 16 MiB flash. Match the exact board. [Earlier releases](https://github.com/SmartArduino/pxa-workspace/releases) remain available for other models.

**Hardware testing for the Tab5 and T-Deck firmware is pending.** Tab5 requires the Tab5X model with ESP32-P4 v3.1 or later. The first installation replaces the stock firmware. Back up your data and confirm that you can restore the stock firmware before trying PXA.

**The old 5 MiB GameKit 2 layout starts user data at `0x510000`. Writing the new application there would overwrite data.** Export saves, private data and settings, then perform a full installation and restore them. The new data offset is `0x700000` on GameKit 2 and `0x710000` on ESPP4-A. Check the entire partition table before updating.

Use the [web flasher](https://pxa.doit.am/en/flash/) or write the matching `-merged.bin` at `0x0` for first installation or migration. It includes the bootloader, partition table, firmware, Chinese font and PXA App Store 0.9.16. It replaces on-device apps, data and settings. Only write `-app.bin` at `0x10000` when the installed layout matches exactly. This preserves the existing fonts, store and user data. Check for app updates afterward. The ZIP contains instructions, a flash map and images.

This release improves Wi-Fi switching, video output and memory allocation. GameKit 2 also gains revised volume control, audio buffering and dual-core video playback. Results depend on the stream, network and device load.

// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
#include <span>

namespace doit_s31 {
// 0xF2 控制 DVP 输出，表内所有提前开启输出的写入都要关掉，最后由
// S_STREAM 开流。0x24 和 0x86 只改第 0 页，同地址在其他页有不同含义。
// 0x86 仅置 bit3 让行消隐停钟，保留同步极性。返回 0 表示表结构不匹配。
template<class Register>
uint8_t ConfigureGc2145(std::span<Register> registers) {
    unsigned page = 0;
    bool drive = false, output = false;
    uint8_t sync = 0;
    for (auto& entry : registers) {
        if (entry.reg == 0xfe) page = entry.val & 7;
        if (entry.reg == 0xf2) {
            entry.val = 0; // Keep DVP pads off through both early stream-on writes.
            output = true;
        }
        if (page != 0) continue;
        if (entry.reg == 0x24) {
            entry.val = 0;
            drive = true;
        }
        if (entry.reg == 0x86) {
            entry.val |= 0x08; // Stop PCLK in horizontal blanking, preserve polarities.
            sync = entry.val;
        }
    }
    return drive && output ? sync : 0;
}
} // namespace doit_s31

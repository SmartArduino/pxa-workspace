// SPDX-License-Identifier: Apache-2.0
#include "doit_s31_gc2145.h"
#include <cassert>
#include <cstdio>

int main() {
    struct Register { uint8_t reg, val; };
    Register table[] = {
        {0xfe, 0xf0}, {0xf2, 0x0f}, {0x24, 0x1e}, {0x86, 0x03},
        {0xfe, 0x02}, {0x24, 0xf9}, {0x86, 0xf0}, {0xfe, 0x00}, {0xf2, 0x0f},
    };
    std::span<Register> regs(table);
    assert(doit_s31::ConfigureGc2145(regs) == 0x0b);
    assert(table[1].val == 0 && table[8].val == 0);
    assert(table[2].val == 0 && table[3].val == 0x0b);
    assert(table[5].val == 0xf9 && table[6].val == 0xf0);
    table[3].val = 0x05;
    assert(doit_s31::ConfigureGc2145(regs) == 0x0d);
    assert(!doit_s31::ConfigureGc2145(regs.first(3))); // no sync
    assert(!doit_s31::ConfigureGc2145(regs.subspan(3))); // no page-zero drive
    assert(!doit_s31::ConfigureGc2145(regs.subspan(2, 2))); // no pad enable
    puts("DOIT-S31: GC2145 bank isolation, PCLK gating, pad enable and incomplete tables passed");
}

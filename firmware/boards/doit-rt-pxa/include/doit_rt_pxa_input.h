// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <pxa/pxa_host_interaction.h>

struct pxsys_reference_lvgl;

class DoitRtPxaInput {
public:
    bool Initialize();
    uint32_t Read() const;
    void Poll(pxsys_reference_lvgl* ui, uint32_t raw, uint32_t now, bool blocked);
    static void Describe(pxa_host_interaction_t& descriptor, int8_t touch_contacts);

private:
    std::array<uint32_t, 11> changed_at_{};
    uint32_t candidate_ = 0, stable_ = 0, reported_ = 0, report_at_ = 0;
    bool reported_connected_ = false, swallow_until_release_ = false;
};

// SPDX-License-Identifier: Apache-2.0
#include "m5stack_tab5_power.h"
#include "m5stack_tab5_pins.h"
#include <algorithm>
#include <driver/gpio.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdkconfig.h>

namespace {
constexpr char kTag[] = "tab5_power";

// PI4IOE5V6408 registers. After power-up or a software reset every pin is
// high impedance with a pull-down: all rails off, all resets asserted.
constexpr uint8_t kChipReset = 0x01, kDirection = 0x03, kOutput = 0x05, kHighImpedance = 0x07,
    kInputDefault = 0x09, kPullEnable = 0x0b, kPullSelect = 0x0d, kInterruptMask = 0x11;

// Expander at 0x43. P0 selects the Wi-Fi antenna (0 = internal), P3 powers
// the second external port on later units, P7 is the headphone detect input.
constexpr uint8_t kRailsAddress = 0x43;
constexpr uint8_t kSpeakerEnable = 1 << 1, kExternal5v = 1 << 2, kLcdReset = 1 << 4,
    kTouchReset = 1 << 5;
// Expander at 0x44. P4 is the power-off pulse: it stays an output at 0 and is
// never part of a blanket write. P6 is the charger status input.
constexpr uint8_t kSupplyAddress = 0x44;
constexpr uint8_t kRadioPower = 1 << 0, kUsbHost5v = 1 << 3, kSlowCharge = 1 << 5,
    kChargeEnable = 1 << 7;

#if CONFIG_PXA_TAB5_EXT_5V
constexpr uint8_t kExternal5vDefault = kExternal5v;
#else
constexpr uint8_t kExternal5vDefault = 0;
#endif
#if CONFIG_PXA_TAB5_USB_A_5V
constexpr uint8_t kUsbHost5vDefault = kUsbHost5v;
#else
constexpr uint8_t kUsbHost5vDefault = 0;
#endif
#if CONFIG_PXA_TAB5_QUICK_CHARGE
constexpr uint8_t kChargeStepDefault = 0;
#else
constexpr uint8_t kChargeStepDefault = kSlowCharge;
#endif

constexpr uint8_t kMonitorAddress = 0x41;      // INA226 across a 5 mOhm shunt
constexpr uint8_t kSt712xAddress = 0x55;
constexpr uint8_t kGt911Addresses[] = {0x14, 0x5d};

i2c_master_dev_handle_t Add(i2c_master_bus_handle_t bus, uint8_t address, uint32_t hz) {
    const i2c_device_config_t config = {.dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = address, .scl_speed_hz = hz};
    i2c_master_dev_handle_t device = nullptr;
    return i2c_master_bus_add_device(bus, &config, &device) == ESP_OK ? device : nullptr;
}
bool Write(i2c_master_dev_handle_t device, uint8_t reg, uint8_t value) {
    const uint8_t bytes[] = {reg, value};
    return i2c_master_transmit(device, bytes, sizeof(bytes), 50) == ESP_OK;
}
bool Read(i2c_master_dev_handle_t device, uint8_t reg, uint8_t* value) {
    return i2c_master_transmit_receive(device, &reg, 1, value, 1, 50) == ESP_OK;
}
// Other bits of an output latch carry rails and the charger enable: change
// single bits only.
bool Update(i2c_master_dev_handle_t device, uint8_t reg, uint8_t clear, uint8_t set) {
    uint8_t value;
    return Read(device, reg, &value) && Write(device, reg, uint8_t((value & ~clear) | set));
}

// Resting voltage of one cell of the 2S pack.
uint8_t Percent(uint32_t cell_mv) {
    static constexpr struct { uint16_t mv; uint8_t percent; } curve[] = {
        {4150, 100}, {4050, 90}, {3950, 80}, {3880, 70}, {3820, 60}, {3770, 50},
        {3730, 40}, {3690, 30}, {3650, 20}, {3580, 10}, {3450, 5}, {3300, 0}};
    if (cell_mv >= curve[0].mv) return 100;
    for (size_t i = 1; i < sizeof(curve) / sizeof(curve[0]); ++i) {
        if (cell_mv < curve[i].mv) continue;
        const uint32_t span = curve[i - 1].mv - curve[i].mv;
        const uint32_t gain = curve[i - 1].percent - curve[i].percent;
        return uint8_t(curve[i].percent + (cell_mv - curve[i].mv) * gain / span);
    }
    return 0;
}
}

bool Tab5Power::Initialize() {
    i2c_master_bus_config_t config{};
    config.i2c_port = I2C_NUM_0;
    config.sda_io_num = gpio_num_t(PXA_TAB5_I2C_SDA_GPIO);
    config.scl_io_num = gpio_num_t(PXA_TAB5_I2C_SCL_GPIO);
    config.clk_source = I2C_CLK_SRC_DEFAULT;
    config.glitch_ignore_cnt = 7;
    config.flags.enable_internal_pullup = true;
    if (i2c_new_master_bus(&config, &bus_) != ESP_OK) return false;
    rails_ = Add(bus_, kRailsAddress, 400000);
    supply_ = Add(bus_, kSupplyAddress, 400000);
    if (!rails_ || !supply_) return false;
    // A GT911 samples its interrupt line when its reset is released: high
    // selects address 0x14. Hold the line high through the pull-up.
    const gpio_config_t irq = {.pin_bit_mask = 1ULL << PXA_TAB5_TOUCH_IRQ_GPIO,
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    if (gpio_config(&irq) != ESP_OK) return false;

    uint8_t flag;
    // 0x43: every pin but the headphone input is an output. Latch the levels
    // first so that enabling the drivers produces them directly: external
    // 5 V as configured, amplifier off, LCD, touch and camera in reset.
    bool ok = Write(rails_, kChipReset, 0xff) && Read(rails_, kChipReset, &flag) &&
        Write(rails_, kPullSelect, 0x77) && Write(rails_, kPullEnable, 0x7f) &&
        Write(rails_, kOutput, kExternal5vDefault) && Write(rails_, kHighImpedance, 0x00) &&
        Write(rails_, kDirection, 0x7f);
    // 0x44: the radio supply comes up here, long before ESP-Hosted starts.
    ok = ok && Write(supply_, kChipReset, 0xff) && Read(supply_, kChipReset, &flag) &&
        Write(supply_, kOutput, uint8_t(kRadioPower | kUsbHost5vDefault | kChargeStepDefault)) &&
        Write(supply_, kHighImpedance, 0x06) && Write(supply_, kDirection, 0xb9) &&
        Write(supply_, kPullSelect, 0xb9) && Write(supply_, kPullEnable, 0xf9) &&
        Write(supply_, kInputDefault, 0x40) && Write(supply_, kInterruptMask, 0xff);
    if (!ok) {
        ESP_LOGE(kTag, "IO expander setup failed; rails and resets are in their power-on state");
        return false;
    }
    // The vendor firmware selects the charge current step first and enables
    // the charger 50 ms later. Without this bit the battery never charges.
    vTaskDelay(pdMS_TO_TICKS(50));
    if (!Update(supply_, kOutput, 0, kChargeEnable)) ESP_LOGW(kTag, "Charger enable failed");

    monitor_ = Add(bus_, kMonitorAddress, 400000);
    // 16 averages of 1.1 ms shunt and bus conversions, continuous.
    const uint8_t setup[] = {0x00, 0x45, 0x27};
    if (!monitor_ || i2c_master_transmit(monitor_, setup, sizeof(setup), 50) != ESP_OK)
        ESP_LOGW(kTag, "Battery monitor unavailable");
    return true;
}

m5stack_tab5_panel_variant_t Tab5Power::ReleaseResetsAndDetect(uint8_t* gt911_address) {
    *gt911_address = 0;
    // Both resets have been low since Initialize().
    vTaskDelay(pdMS_TO_TICKS(100));
    // LCD_RST is a 1.8 V input on the ST712x panels and must not be driven
    // to 3.3 V: release it by turning the pin into an input with its pull-up.
    if (!Update(rails_, kOutput, 0, kTouchReset) || !Update(rails_, kDirection, kLcdReset, 0))
        ESP_LOGE(kTag, "Reset release failed");
    // An in-cell controller acknowledges its address early but answers
    // register reads only about 300 ms after a cold reset.
    vTaskDelay(pdMS_TO_TICKS(300));
    for (int attempt = 0; attempt < 12; ++attempt) {
        if (i2c_master_probe(bus_, kSt712xAddress, 20) == ESP_OK) {
            auto* touch = Add(bus_, kSt712xAddress, 100000);
            const uint8_t reg[] = {0x00, 0x00};
            uint8_t version = 0;
            const bool read = touch &&
                i2c_master_transmit_receive(touch, reg, sizeof(reg), &version, 1, 50) == ESP_OK;
            if (touch) (void)i2c_master_bus_rm_device(touch);
            if (read && version == 3) return M5STACK_TAB5_PANEL_ST7123;
            if (read && version == 1) return M5STACK_TAB5_PANEL_ST7121;
            if (read) ESP_LOGW(kTag, "Unknown ST712x version byte %u", unsigned(version));
        } else {
            for (const auto address : kGt911Addresses) {
                if (i2c_master_probe(bus_, address, 20) != ESP_OK) continue;
                *gt911_address = address;
                return M5STACK_TAB5_PANEL_ILI9881C;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    ESP_LOGW(kTag, "No touch controller answered; assuming an ST7123 panel");
    return M5STACK_TAB5_PANEL_ST7123;
}

bool Tab5Power::SetSpeaker(bool on) {
    return rails_ && Update(rails_, kOutput, on ? 0 : kSpeakerEnable, on ? kSpeakerEnable : 0);
}

void Tab5Power::PollBattery() {
    if (!monitor_ || polls_++ % 5) return;
    const uint8_t bus_register = 0x02, shunt_register = 0x01;
    uint8_t bus[2], shunt[2];
    if (i2c_master_transmit_receive(monitor_, &bus_register, 1, bus, sizeof(bus), 20) != ESP_OK ||
        i2c_master_transmit_receive(monitor_, &shunt_register, 1, shunt, sizeof(shunt), 20) != ESP_OK) {
        battery_.store(0);
        return;
    }
    // Bus voltage: 1.25 mV per bit. Shunt: 2.5 uV per bit across 5 mOhm,
    // which is 0.5 mA per bit; current into the pack reads negative.
    const uint32_t millivolts = (uint32_t(bus[0]) << 8 | bus[1]) * 5 / 4;
    const int milliamps = int16_t(uint16_t(shunt[0]) << 8 | shunt[1]) / 2;
    // The pack is removable. Outside a 2S pack's range, report no battery.
    const bool valid = millivolts >= 5000 && millivolts <= 9000;
    const bool charging = valid && milliamps <= -50;
    const uint32_t percent = valid ? Percent(millivolts / 2) : 0;
    battery_.store(uint32_t(valid) << 31 | uint32_t(charging) << 30 | percent << 16 |
                   std::min<uint32_t>(millivolts, UINT16_MAX));
}

Tab5Power::Battery Tab5Power::battery() const {
    const uint32_t packed = battery_.load();
    Battery battery;
    battery.valid = packed >> 31;
    battery.charging = (packed >> 30) & 1;
    battery.percent = uint8_t(packed >> 16);
    battery.millivolts = uint16_t(packed);
    return battery;
}

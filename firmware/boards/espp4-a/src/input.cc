// SPDX-License-Identifier: Apache-2.0
#include "board.h"
#include <algorithm>
#include <cstring>
#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <pxa/pxa_host_interaction.h>

namespace espp4_a {

constexpr auto kTouchIrq = gpio_num_t(PXA_ESPP4_TOUCH_IRQ_GPIO);

bool Board::InitializeInput() {
    touch_ready_ = OpenTouchBus() && Touch();
    if (!touch_ready_) ESP_LOGW(kTag, "Touch unavailable; PXADB input remains available");
    if (!Pointers()) return false;
    const gpio_config_t button = {.pin_bit_mask = 1ULL << kSystemKey, .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE};
    if (gpio_config(&button) != ESP_OK) return false;
    if constexpr (Carrier::kWakeOnPress)
        button_down_ = suppress_key_release_ = !gpio_get_level(kSystemKey);
    return carrier_.InitializeInputs();
}

// Published once before Host/PXADB; no injected-input capability is inferred.
bool Board::RegisterInteraction() {
    unsigned contacts = 0;
    // Physical contact0 must have a route; a hole cannot count as a contact.
    for (auto* pointer : pointers_) {
        if (!pointer) break;
        ++contacts;
    }
    contacts = touch_ready_ ? std::min<unsigned>(contacts, touch_slots_) : 0;
    if (!contacts && !Carrier::kHasGamepad) return false;
    const auto* app = esp_app_get_description();
    if (!app || !app->project_name[0] || !app->version[0] ||
        !std::memchr(app->project_name, 0, sizeof(app->project_name)) ||
        !std::memchr(app->version, 0, sizeof(app->version))) return false;
    uint8_t any = 0, common = 0xff;
    for (const auto byte : app->app_elf_sha256) { any |= byte; common &= byte; }
    if (!any || common == 0xff) return false;
    static const std::array<char, 65> build_id = [app] {
        std::array<char, 65> text{};
        static constexpr char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < sizeof(app->app_elf_sha256); ++i) {
            text[i * 2] = hex[app->app_elf_sha256[i] >> 4];
            text[i * 2 + 1] = hex[app->app_elf_sha256[i] & 15];
        }
        return text;
    }();
    // The registry borrows this descriptor for the lifetime of the firmware.
    // A repeated registration must never modify its published input routes.
    static const pxa_host_interaction_t descriptor = [this, app, contacts] {
        pxa_host_interaction_t result = {
            .struct_size = sizeof(pxa_host_interaction_t),
            .model = PXA_ESPP4_MODEL,
            .firmware_id = app->project_name, .firmware_version = app->version,
            .build_id = build_id.data(), .revision = 1,
            .width = Width(), .height = Height(), .shape = "rectangle",
            .simultaneous = -1,
        };
        Carrier::Describe(result, static_cast<int8_t>(contacts));
        return result;
    }();
    return pxa_host_interaction_register_with_viewport(&descriptor,
        [](void* context, uint16_t* width, uint16_t* height) {
            static_cast<Board*>(context)->DisplaySize(width, height);
            return *width && *height;
        }, this);
}

bool Board::OpenTouchBus() {
    if (touch_bus_) return true;
    i2c_master_bus_config_t bus_config{};
    bus_config.i2c_port = I2C_NUM_1; bus_config.sda_io_num = gpio_num_t(PXA_ESPP4_TOUCH_SDA_GPIO);
    bus_config.scl_io_num = gpio_num_t(PXA_ESPP4_TOUCH_SCL_GPIO); bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_config.glitch_ignore_cnt = 7; bus_config.flags.enable_internal_pullup = true;
    return i2c_new_master_bus(&bus_config, &touch_bus_) == ESP_OK;
}

bool Board::OpenJadard(uint32_t speed_hz) {
    if (jadard_) return true;
    if (!OpenTouchBus() || i2c_master_probe(touch_bus_, kJadardAddress, 20) != ESP_OK) return false;
    const i2c_device_config_t config = {.dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = kJadardAddress, .scl_speed_hz = speed_hz, .scl_wait_us = 2000};
    return i2c_master_bus_add_device(touch_bus_, &config, &jadard_) == ESP_OK;
}

uint16_t Board::ProbeRxId() {
    if (!OpenJadard(400000)) {
        ESP_LOGI(kTag, "No RX touch response at I2C 0x68");
        return 0;
    }
    // RX supplier I2C traces: re-enter register mode, then read four
    // silicon ID bytes at 0x40008074. The last two are little-endian.
    const uint8_t exit_mode[] = {0xf2, 0xaa, 0x88, 0, 0, 0};
    const uint8_t enter_mode[] = {0xf2, 0xaa, 0x55, 0x0f, 0xf0, 0x68};
    const uint8_t read_id[] = {0xf3, 0x40, 0, 0x80, 0x74, 0x03};
    if (i2c_master_transmit(jadard_, exit_mode, sizeof(exit_mode), 20) != ESP_OK) return 0;
    vTaskDelay(pdMS_TO_TICKS(16));
    if (i2c_master_transmit(jadard_, enter_mode, sizeof(enter_mode), 20) != ESP_OK) return 0;
    vTaskDelay(pdMS_TO_TICKS(32));
    uint8_t data[4]{};
    if (i2c_master_transmit_receive(jadard_, read_id, sizeof(read_id), data, sizeof(data), 20) != ESP_OK)
        return 0;
    ESP_LOGI(kTag, "RX touch ID: %02x %02x %02x %02x", data[0], data[1], data[2], data[3]);
    return uint16_t(data[3] << 8 | data[2]);
}

esp_err_t Board::ReadJadard(uint32_t address, uint8_t* data, size_t size) {
    const uint8_t command[] = {uint8_t(address >> 24), uint8_t(address >> 16),
                               uint8_t(address >> 8), uint8_t(address)};
    return i2c_master_transmit_receive(jadard_, command, sizeof(command), data, size, 20);
}

void IRAM_ATTR Board::TouchInterrupt(void* context) {
    auto* board = static_cast<Board*>(context);
    board->touch_pending_.store(1, std::memory_order_relaxed);
    board->touch_irq_observed_.store(1, std::memory_order_relaxed);
    board->touch_irq_count_.fetch_add(1, std::memory_order_relaxed);
    if (board->ui_task_) {
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(board->ui_task_, &woken);
        if (woken) portYIELD_FROM_ISR();
    }
}

bool Board::Touch() {
    if (IsRx(panel_profile_->id) || panel_profile_->id == ESPP4_JD9165T) {
        if (IsRx(panel_profile_->id)) {
            const uint16_t expected = panel_profile_->id == ESPP4_RX050T ? 0x9084 : 0x9386;
            if (ProbeRxId() != expected) return false;
        } else {
            if (!OpenJadard(100000)) return false;
            uint8_t id[2]{};
            if (ReadJadard(kJadardChipIdRegister, id, sizeof(id)) == ESP_OK)
                ESP_LOGI(kTag, "Jadard touch chip ID 0x%02x%02x", id[1], id[0]);
        }
        const gpio_config_t irq = {.pin_bit_mask = 1ULL << kTouchIrq, .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_NEGEDGE};
        if (gpio_config(&irq) != ESP_OK) return false;
        const auto status = gpio_install_isr_service(0);
        if ((status != ESP_OK && status != ESP_ERR_INVALID_STATE) ||
            gpio_isr_handler_add(kTouchIrq, TouchInterrupt, this) != ESP_OK) return false;
        touch_slots_ = espp4_a::kTouchPointers;
        touch_success_ms_ = lv_tick_get();
        ESP_LOGI(kTag, "Jadard touch ready, %u independent fingers", unsigned(touch_slots_));
        return true;
    }
    esp_lcd_panel_io_i2c_config_t io_config{};
    io_config.dev_addr = 0x55; io_config.control_phase_bytes = 1;
    io_config.lcd_cmd_bits = 16; io_config.scl_speed_hz = 100000;
    // A NACK can leave ST7123's bus busy. The panel IO default waits forever,
    // including the driver's NACK drain loop, so bound UI-thread reads.
    io_config.transaction_timeout_ms = 20;
    io_config.flags.disable_control_phase = true;
    if (esp_lcd_new_panel_io_i2c(touch_bus_, &io_config, &touch_io_) != ESP_OK) return false;
    esp_lcd_touch_config_t touch_config{};
    touch_config.x_max = Width(); touch_config.y_max = Height();
    touch_config.rst_gpio_num = GPIO_NUM_NC; touch_config.int_gpio_num = kTouchIrq;
    touch_config.user_data = this;
    touch_config.interrupt_callback = [](esp_lcd_touch_handle_t touch) {
        TouchInterrupt(touch->config.user_data);
    };
    if (esp_lcd_touch_new_i2c_st7123(touch_io_, &touch_config, &touch_) != ESP_OK ||
        esp_lcd_panel_io_rx_param(touch_io_, 9, &touch_slots_, 1) != ESP_OK ||
        !touch_slots_ || touch_slots_ > espp4_a::kTouchPointers) return false;
    if (gpio_set_pull_mode(kTouchIrq, GPIO_PULLUP_ONLY) != ESP_OK) return false;
    touch_success_ms_ = lv_tick_get();
    ESP_LOGI(kTag, "ST7123 touch ready at I2C1 0x55: %u independent fingers", touch_slots_);
    return true;
}

bool Board::Pointers() {
    for (unsigned id = 0; id < espp4_a::kTouchPointers; ++id) {
        auto* pointer = lv_indev_create();
        if (!pointer) return false;
        pointers_[id] = pointer;
        lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
        lv_indev_set_display(pointer, display_);
        lv_indev_set_driver_data(pointer, this);
        lv_indev_set_user_data(pointer, reinterpret_cast<void*>(uintptr_t(id)));
        lv_timer_set_period(lv_indev_get_read_timer(pointer), 5);
        lv_indev_set_read_cb(pointer, [](lv_indev_t* input, lv_indev_data_t* data) {
            auto* b = static_cast<Board*>(lv_indev_get_driver_data(input));
            const auto id = uint8_t(reinterpret_cast<uintptr_t>(lv_indev_get_user_data(input)));
            bool more = false;
            const auto sample = b->samples_.Read(id, more);
            if (sample.cancel) lv_indev_wait_release(input);
            data->point = {sample.x, sample.y};
            data->timestamp = lv_tick_get();
            data->state = sample.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
            data->continue_reading = more;
        });
    }
    return true;
}

void Board::CancelPointers() {
    top_pull_.Cancel();
    for (unsigned id = 0; id < espp4_a::kTouchPointers; ++id) (void)samples_.Cancel(id);
}

TouchRead Board::ReadTouchReport(espp4_a::TouchReport& report) {
    esp_err_t status = ESP_OK;
    bool decoded;
    if (IsRx(panel_profile_->id)) {
        // Match the RX fixture's 400 kHz bus (about 1.6 ms for 60 bytes).
        // A frame can change during a read. Retry malformed data once, but
        // leave bus failures to TouchSchedule's bounded backoff.
        const auto result = ReadRxTouch([&](const auto& command, auto& bytes) {
            status = i2c_master_transmit_receive(jadard_, command.data(), command.size(),
                                                 bytes.data(), bytes.size(), 20);
            return status == ESP_OK;
        }, panel_profile_->id, Width(), Height(), report);
        if (result != TouchRead::Error) return result;
        decoded = false;
    } else if (panel_profile_->id == ESPP4_JD9165T) {
        std::array<uint8_t, kJadardReportBytes> bytes{};
        status = ReadJadard(kJadardReportRegister, bytes.data(), bytes.size());
        decoded = status == ESP_OK && DecodeJadardTouch(bytes, Width(), Height(), report);
    } else {
        decoded = espp4_a::ReadTouch([&](int reg, uint8_t* p, size_t n) {
            status = esp_lcd_panel_io_rx_param(touch_io_, reg, p, n);
            return status == ESP_OK;
        }, touch_slots_, Width(), Height(), report);
    }
    if (!decoded) {
        static int64_t last_error_us;
        const int64_t now_us = esp_timer_get_time();
        if (now_us - last_error_us >= 1000000) {
            last_error_us = now_us;
            ESP_LOGW(kTag, "Touch report failed: %s",
                status == ESP_OK ? "invalid report" : esp_err_to_name(status));
        }
    }
    return decoded ? TouchRead::Ready : TouchRead::Error;
}

void Board::Input() {
    const bool installing = pxa_install_input_blocked();
    if (installing && !install_input_blocked_) CancelPointers();
    install_input_blocked_ = installing;
    const uint32_t now = lv_tick_get();
    if (touch_pending_.exchange(0, std::memory_order_relaxed)) touch_schedule_.Request();
    if (touch_ready_ && touch_schedule_.Due(now, pressed_, !gpio_get_level(kTouchIrq),
            touch_irq_observed_.load(std::memory_order_relaxed))) {
        touch_schedule_.Begin(now);
        ++touch_reads_;
        espp4_a::TouchReport report;
        const bool from_cover = touch_schedule_.AwaitingCoordinates();
        const auto result = ReadTouchReport(report);
        touch_schedule_.Complete(result);
        if (result == TouchRead::Error) ++touch_errors_;
        if (result == TouchRead::Ready) {
            for (auto& point : report) {
                uint32_t x, y;
                pxa_display_native_to_logical(Width(), Height(), rotation_, point.x, point.y, &x, &y);
                point.x = x; point.y = y;
            }
            touch_success_ms_ = now;
            const bool any = std::any_of(report.begin(), report.end(),
                [](const auto& p) { return p.pressed; });
            const auto count = std::count_if(report.begin(), report.end(),
                [](const auto& p) { return p.pressed; });
            const auto previous_count = std::count_if(physical_.begin(), physical_.end(),
                [](const auto& p) { return p.pressed; });
            if (count != previous_count && (count >= 2 || previous_count >= 2))
                ESP_LOGI(kTag, "Physical touch contacts: %u", unsigned(count));
            if (any && !pressed_) {
                CancelPointers();
                if (takeover_) takeover_(takeover_context_);
                touch_blocked_ = Wake() || touch_blocked_;
            }
            if (any) {
                Wake();
                touch_blocked_ = touch_blocked_ || installing;
            }
            else touch_blocked_ = false;
            const bool allow_pull = !touch_blocked_ && !pressed_ && count == 1 &&
                IsRx(panel_profile_->id) && ui_ && !pxsys_reference_lvgl_is_locked(ui_) &&
                pxsys_reference_lvgl_covered_top(ui_) == 0;
            if (!touch_blocked_) for (unsigned id = 0; id < report.size(); ++id) {
                const auto& p = report[id];
                const auto& previous = physical_[id];
                if ((p.pressed || previous.pressed) &&
                    !top_pull_.Push(samples_, id, p, previous, now, count == 1,
                                    allow_pull, panel_profile_->density_dpi, from_cover)) {
                    CancelPointers(); touch_blocked_ = any; break;
                }
            }
            physical_ = report; pressed_ = any;
        }
    }
    if (pressed_ && now - touch_success_ms_ >= 150) {
        CancelPointers(); physical_ = {}; pressed_ = false; touch_blocked_ = true;
        ESP_LOGW(kTag, "Touch read timed out; all fingers cancelled until release");
    }
    const bool down = gpio_get_level(kSystemKey) == 0;
    if (down && !button_down_) {
        button_since_ = now;
        if constexpr (Carrier::kWakeOnPress) suppress_key_release_ = Wake();
        CancelPointers();
        touch_blocked_ = pressed_;
        if (takeover_) takeover_(takeover_context_);
    }
    if (!down && button_down_ && now - button_since_ >= 40) {
        if constexpr (Carrier::kWakeOnPress) {
            if (!suppress_key_release_) Key(pxadb::TestControlKey::kBack);
        } else {
            Key(now - button_since_ >= 800 ? pxadb::TestControlKey::kHome : pxadb::TestControlKey::kBack);
        }
    }
    button_down_ = down;
    if constexpr (Carrier::kHasGamepad) {
        const uint32_t raw = carrier_.Buttons();
        const bool woke = raw && Wake();
        if (raw && !gamepad_down_ && !pressed_) {
            CancelPointers();
            if (takeover_) takeover_(takeover_context_);
        }
        gamepad_down_ = raw != 0;
        carrier_.PollGamepad(ui_, raw, now, installing || down || woke || !screen_on_);
    }
}

void Board::Key(pxadb::TestControlKey key) {
    if (Wake() || !ui_) return;
    if (pxa_install_input_blocked()) return;
    if (key == pxadb::TestControlKey::kHome) (void)pxsys_reference_lvgl_home(ui_);
    else if (key == pxadb::TestControlKey::kBack) (void)pxsys_reference_lvgl_back(ui_);
    else if (audio_ready_) {
        int value = audio_.volume() + (key == pxadb::TestControlKey::kVolumeUp ? 5 : -5);
        (void)audio_.SetVolume(uint8_t(std::max(0, std::min(100, value))));
        Status();
    }
}

}  // namespace espp4_a

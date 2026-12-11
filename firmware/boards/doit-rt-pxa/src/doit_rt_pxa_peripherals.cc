// SPDX-License-Identifier: Apache-2.0
#include "doit_rt_pxa_peripherals.h"
#include "doit_rt_pxa_pins.h"

#include <atomic>
#include <cstddef>
#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <pxa/pxa_esp_sensor.h>

namespace {
constexpr char kTag[] = "rt_pxa_peripherals";

// The other two buses use the P4's two HP I2C controllers. The carrier's
// auxiliary buses are wired to GPIOs outside the LP I2C pin set.
class GpioI2c {
public:
    constexpr GpioI2c(int sda, int scl) : sda_(gpio_num_t(sda)), scl_(gpio_num_t(scl)) {}

    bool Initialize() {
        const gpio_config_t config = {
            .pin_bit_mask = (1ULL << sda_) | (1ULL << scl_),
            .mode = GPIO_MODE_INPUT_OUTPUT_OD,
        };
        gpio_set_level(sda_, 1);
        gpio_set_level(scl_, 1);
        if (gpio_config(&config) != ESP_OK) return false;
        Delay();
        if (gpio_get_level(sda_)) return true;
        // A warm reset can interrupt a register read while the slave is
        // driving SDA. Finish its byte before attempting a new START.
        for (unsigned bit = 0; bit < 9 && !gpio_get_level(sda_); ++bit) {
            gpio_set_level(scl_, 0);
            Delay();
            if (!RaiseClock()) return false;
            Delay();
        }
        return Stop();
    }

    bool Read(uint8_t address, uint8_t reg, uint8_t* data, size_t size) {
        bool ok = Start() && Send(address << 1) && Send(reg) && Start() && Send((address << 1) | 1);
        for (size_t i = 0; ok && i < size; ++i) {
            data[i] = 0;
            for (unsigned bit = 0; ok && bit < 8; ++bit) {
                bool high = false;
                ok = ClockBit(true, &high);
                data[i] = (data[i] << 1) | high;
            }
            ok = ok && ClockBit(i + 1 == size);
        }
        return Stop() && ok;
    }

    bool Write(uint8_t address, uint8_t reg, uint8_t value) {
        const bool ok = Start() && Send(address << 1) && Send(reg) && Send(value);
        return Stop() && ok;
    }

private:
    static void Delay() { esp_rom_delay_us(6); }

    bool RaiseClock() {
        gpio_set_level(scl_, 1);
        if (gpio_get_level(scl_)) return true;
        const int64_t deadline = esp_timer_get_time() + 250;
        do {
            if (gpio_get_level(scl_)) return true;
        } while (esp_timer_get_time() < deadline);
        return false;
    }

    bool Start() {
        gpio_set_level(sda_, 1);
        Delay();
        if (!RaiseClock()) return false;
        Delay();
        if (!gpio_get_level(sda_)) return false;
        gpio_set_level(sda_, 0);
        Delay();
        gpio_set_level(scl_, 0);
        return true;
    }

    bool Stop() {
        gpio_set_level(scl_, 0);
        gpio_set_level(sda_, 0);
        Delay();
        const bool ok = RaiseClock();
        Delay();
        gpio_set_level(sda_, 1);
        Delay();
        return ok && gpio_get_level(sda_);
    }

    bool ClockBit(bool release, bool* sampled = nullptr) {
        gpio_set_level(sda_, release);
        Delay();
        const bool ok = RaiseClock();
        Delay();
        if (sampled) *sampled = gpio_get_level(sda_);
        gpio_set_level(scl_, 0);
        return ok;
    }

    bool Send(uint8_t byte) {
        for (unsigned mask = 0x80; mask; mask >>= 1) {
            if (!ClockBit(byte & mask)) return false;
        }
        bool nack;
        return ClockBit(true, &nack) && !nack;
    }

    const gpio_num_t sda_, scl_;
};

constexpr auto kUsbVbus = gpio_num_t(PXA_RT_PXA_USB_VBUS_GPIO);
constexpr auto kChargeComplete = gpio_num_t(PXA_RT_PXA_CHARGE_COMPLETE_GPIO);
constexpr uint8_t kGaugeAddress = 0x62;
constexpr uint8_t kGaugeVoltageReg = 0x02;
constexpr uint8_t kGaugeModeReg = 0x0a;
constexpr uint8_t kGaugeSleep = 0xc0;
constexpr uint32_t kBatteryValid = 1U << 8, kUsbValid = 1U << 9, kUsbConnected = 1U << 10;
constexpr uint32_t kCharging = 1U << 11;
GpioI2c gauge(PXA_RT_PXA_BATTERY_SDA_GPIO, PXA_RT_PXA_BATTERY_SCL_GPIO);
bool gauge_ready = false, power_pins_ready = false;
std::atomic<uint32_t> power_state{0};

GpioI2c imu(PXA_RT_PXA_IMU_SDA_GPIO, PXA_RT_PXA_IMU_SCL_GPIO);
constexpr uint8_t kImuAddress = 0x19;  // SA0 is open with internal pull-up.
constexpr uint8_t kImuWhoAmI = 0x01;
constexpr uint8_t kImuId = 0x6a;
constexpr uint8_t kImuPower = 0x7d;

enum ImuSensor : uint16_t { kTemperature = 1, kAcceleration, kAngularVelocity };
struct ImuChannel {
    uint8_t output_reg, power_bit;
    uint16_t users = 0;
    int64_t ready_us = 0;
};
ImuChannel imu_channels[] = {{0x22, 0x08}, {0x0c, 0x04}, {0x12, 0x02}};

// A signed permutation from chip X/Y/Z to the Android device axes. Keep the
// motion descriptors hidden until the PCB mounting is measured.
constexpr int kImuDeviceAxes[] = {0, 0, 0};

pxa_bytes_t SensorName(const char* name, size_t size) {
    return {reinterpret_cast<const uint8_t*>(name), size - 1};
}
const pxa_sensor_descriptor_t imu_descriptors[] = {
    {kTemperature, SensorName("imu-temperature", sizeof("imu-temperature")),
     PXA_SENSOR_UNIT_MILLI_CELSIUS, 1, 100, 60000},
    {kAcceleration, SensorName("motion.acceleration", sizeof("motion.acceleration")),
     PXA_SENSOR_UNIT_MICRO_METERS_PER_SECOND_SQUARED, 3, 10, 60000},
    {kAngularVelocity, SensorName("motion.angular-velocity", sizeof("motion.angular-velocity")),
     PXA_SENSOR_UNIT_MICRO_RADIANS_PER_SECOND, 3, 10, 60000},
};
constexpr uint16_t kImuDescriptorCount = kImuDeviceAxes[0] ? 3 : 1;

bool ImuWrite(uint8_t reg, uint8_t value) { return imu.Write(kImuAddress, reg, value); }

int16_t ReadInt16(const uint8_t* bytes) {
    return int16_t((uint16_t(bytes[0]) << 8) | bytes[1]);
}

uint8_t ActiveImuChannels() {
    uint8_t bits = 0;
    for (const auto& channel : imu_channels) {
        if (channel.users) bits |= channel.power_bit;
    }
    return bits;
}

pxa_status_t SubscribeImu(void*, uint16_t id, uint32_t, void** subscription) {
    if (!subscription || !id || id > kImuDescriptorCount) return PXA_STATUS_INVALID_ARGUMENT;
    auto& channel = imu_channels[id - 1];
    if (!channel.users) {
        if (!ImuWrite(kImuPower, ActiveImuChannels() | channel.power_bit)) return PXA_STATUS_IO_ERROR;
        channel.ready_us = esp_timer_get_time() + (id == kAngularVelocity ? 250000 : 80000);
    }
    ++channel.users;
    *subscription = &channel;
    return PXA_STATUS_OK;
}

void UnsubscribeImu(void*, void* subscription, uint16_t id) {
    auto& channel = imu_channels[id - 1];
    if (subscription != &channel || !channel.users || --channel.users) return;
    if (!ImuWrite(kImuPower, ActiveImuChannels())) ESP_LOGW(kTag, "SC7U22 power update failed");
}

pxa_status_t ReadImu(void*, void* subscription, uint16_t id, int32_t values[3]) {
    auto& channel = imu_channels[id - 1];
    if (subscription != &channel || !channel.users) return PXA_STATUS_NOT_FOUND;
    if (esp_timer_get_time() < channel.ready_us) return PXA_STATUS_UNAVAILABLE;
    uint8_t data[6];
    if (!imu.Read(kImuAddress, channel.output_reg, data, id == kTemperature ? 2 : 6)) {
        return PXA_STATUS_IO_ERROR;
    }
    if (id == kTemperature) {
        values[0] = 23000 + 1000 * int32_t(ReadInt16(data)) / 512;
        values[1] = values[2] = 0;
    } else {
        // 1 g equals 9.80665 m/s², and 250 degrees/s equals 4.363323 rad/s.
        const int64_t micro_full_scale = id == kAcceleration ? 19613300 : 4363323;
        for (size_t i = 0; i < 3; ++i) {
            const int axis = kImuDeviceAxes[i];
            if (!axis) return PXA_STATUS_UNAVAILABLE;
            const int index = (axis < 0 ? -axis : axis) - 1;
            const int32_t raw = ReadInt16(data + 2 * index);
            values[i] = int32_t((axis < 0 ? -raw : raw) * micro_full_scale / 32768);
        }
    }
    return PXA_STATUS_OK;
}

bool ConfigureImu() {
    // Common configuration: block updates and consecutive register reads.
    // Accelerometer and gyro: 100 Hz, +/-2 g and +/-250 degrees/s.
    return ImuWrite(kImuPower, 0) && ImuWrite(0x04, 0x50) && ImuWrite(0x40, 0xa8) &&
           ImuWrite(0x41, 0x00) && ImuWrite(0x42, 0xa8) && ImuWrite(0x43, 0x03);
}

#if PXA_DOIT_RT_PXA_IMU_DIAGNOSTICS
bool imu_diagnostics_ready = false;

void LogImu() {
    uint8_t data[13];
    if (imu.Read(kImuAddress, 0x0b, data, sizeof(data))) {
        int raw[6];
        for (size_t i = 0; i < 6; ++i) {
            raw[i] = ReadInt16(data + 1 + 2 * i);
        }
        ESP_LOGI(kTag, "SC7U22 status=%02x raw acceleration=%d,%d,%d gyro=%d,%d,%d",
                 data[0], raw[0], raw[1], raw[2], raw[3], raw[4], raw[5]);
    }
}
#endif
}  // namespace

void DoitRtPxaInitializePeripherals() {
    const gpio_config_t power_inputs = {
        .pin_bit_mask = (1ULL << kUsbVbus) | (1ULL << kChargeComplete),
        .mode = GPIO_MODE_INPUT,
    };
    power_pins_ready = gpio_config(&power_inputs) == ESP_OK;
    gauge_ready = gauge.Initialize();
    if (!gauge_ready) ESP_LOGW(kTag, "CW2015 bus unavailable");
    uint8_t id = 0;
    if (imu.Initialize() && imu.Read(kImuAddress, kImuWhoAmI, &id, 1) && id == kImuId && ConfigureImu()) {
#if PXA_DOIT_RT_PXA_IMU_DIAGNOSTICS
        // Keep the raw-axis diagnostic separate from app subscriptions.
        imu_diagnostics_ready = ImuWrite(kImuPower, 0x06);
#else
        pxa_sensor_config_t provider{};
        provider.struct_size = sizeof(provider);
        provider.descriptors = imu_descriptors;
        provider.descriptor_count = kImuDescriptorCount;
        provider.subscribe = SubscribeImu;
        provider.read = ReadImu;
        provider.unsubscribe = UnsubscribeImu;
        pxa_esp_sensor_set_provider(&provider);
#endif
        ESP_LOGI(kTag, "SC7U22 ready at 0x%02x", kImuAddress);
    } else {
        ESP_LOGW(kTag, "SC7U22 unavailable (WHO_AM_I=0x%02x)", id);
    }
    DoitRtPxaPollPower();
}

void DoitRtPxaPollPower() {
    const bool usb = power_pins_ready && !gpio_get_level(kUsbVbus);
    const bool complete = power_pins_ready && !gpio_get_level(kChargeComplete);
    uint32_t state = (power_pins_ready ? kUsbValid : 0) | (usb ? kUsbConnected : 0);
    uint8_t mode;
    uint8_t sample[3];
    int millivolts = 0;
    if (gauge_ready && gauge.Read(kGaugeAddress, kGaugeModeReg, &mode, 1)) {
        if (mode & kGaugeSleep) {
            // Wake the gauge using its own battery profile, with quick-start
            // and power-on reset command bits clear.
            (void)gauge.Write(kGaugeAddress, kGaugeModeReg, 0);
        } else if (gauge.Read(kGaugeAddress, kGaugeVoltageReg, sample, sizeof(sample))) {
            millivolts = (uint32_t((sample[0] & 0x3f) << 8 | sample[1]) * 305 + 500) / 1000;
            if (millivolts >= 2500 && millivolts <= 4400 && sample[2] <= 100) {
                state |= kBatteryValid | sample[2];
                // STDBY indicates charge completion. There is no CHRG input.
                if (usb && !complete) state |= kCharging;
            }
        }
    }
    const uint32_t previous = power_state.exchange(state);
    if ((previous ^ state) & ~0xffU) {
        ESP_LOGI(kTag, "Power: USB=%d battery_valid=%d battery_mv=%d SOC=%u standby=%d",
                 usb, bool(state & kBatteryValid), millivolts, unsigned(state & 0xff), complete);
    }
#if PXA_DOIT_RT_PXA_IMU_DIAGNOSTICS
    if (imu_diagnostics_ready) LogImu();
#endif
}

DoitRtPxaPower DoitRtPxaGetPower() {
    const uint32_t state = power_state.load();
    return {uint8_t(state), bool(state & kBatteryValid), bool(state & kUsbValid),
            bool(state & kUsbConnected), bool(state & kCharging)};
}

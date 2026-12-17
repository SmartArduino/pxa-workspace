// SPDX-License-Identifier: Apache-2.0
#include "doit_s31_camera.h"
#include "doit_s31_bus.h"
#include "doit_s31_gc2145.h"
#include <cstring>
#include <driver/gpio.h>

#include <esp_cache.h>
#include <esp_cam_ctlr_dvp.h>
#include <esp_cam_sensor.h>
#include <esp_heap_caps.h>
#include <esp_jpeg_enc.h>
#include <esp_log.h>
#include <esp_private/esp_cache_private.h>
extern "C" {
#include <esp_sccb_i2c.h>
#include <esp_sccb_io_interface.h>
}
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <gc2145.h>
#include <gc2145_types.h>
#include <pxa/pxa_esp_resource_memory.h>
#include <pxa/raster_assets.h>
#include <pxa_board_common/vision_port.h>
#include <pxa_board_common/vision_yuyv.h>

#include <atomic>

namespace {
constexpr char kTag[] = "doit_s31_camera";
constexpr uint32_t kClockHz = 10000000;
constexpr pxa_camera_profile_t kProfile{
    1, PXA_VISION_JPEG, 320, 240, 75, PXA_VISION_MAX_JPEG, 80000, PXA_CAMERA_PROFILE_DEFAULT,
};
constexpr size_t kFrameBytes = size_t(kProfile.width) * kProfile.height * 2;
constexpr gpio_num_t kData[] = {GPIO_NUM_13, GPIO_NUM_11, GPIO_NUM_10, GPIO_NUM_12,
    GPIO_NUM_15, GPIO_NUM_17, GPIO_NUM_18, GPIO_NUM_4};

struct Camera {
    i2c_master_bus_handle_t bus = nullptr;
    esp_cam_ctlr_handle_t controller = nullptr;
    esp_sccb_io_handle_t sccb = nullptr;
    esp_sccb_io_t timed_sccb{};
    esp_cam_sensor_format_t format{};
    gc2145_reginfo_t* registers = nullptr;
    esp_cam_sensor_device_t* sensor = nullptr;
    jpeg_enc_handle_t encoder = nullptr;
    void* allocation = nullptr;
    uint8_t* buffers[2]{};
    uint8_t* issued = nullptr;
    std::atomic<uint8_t*> completed{nullptr};
    StaticSemaphore_t semaphore_storage;
    SemaphoreHandle_t done = nullptr;
    bool enabled = false;
    bool started = false;
} camera;
static_assert(std::atomic<uint8_t*>::is_always_lock_free);

esp_err_t OpenController() {
    esp_cam_ctlr_dvp_pin_config_t pins{};
    pins.data_width = static_cast<cam_ctlr_data_width_t>(8);
    for (unsigned i = 0; i < 8; ++i) pins.data_io[i] = kData[i];
    pins.pclk_io = GPIO_NUM_16;
    pins.xclk_io = GPIO_NUM_19;
    pins.vsync_io = GPIO_NUM_2;
    pins.de_io = GPIO_NUM_3;

    esp_cam_ctlr_dvp_config_t config{};
    config.clk_src = CAM_CLK_SRC_DEFAULT;
    config.h_res = kProfile.width;
    config.v_res = kProfile.height;
    config.input_data_color_type = CAM_CTLR_COLOR_YUV422_YUYV;
    config.output_data_color_type = CAM_CTLR_COLOR_YUV422_YUYV;
    config.cam_data_width = 8;
    config.bk_buffer_dis = true;
    config.dma_burst_size = 64;
    config.xclk_freq = kClockHz;
    config.pin = &pins;
    // XCLK 仍是 10 MHz。只降低 GPIO19 驱动强度，减少预览期间的干扰。
    // 必须在 DVP 驱动配置引脚之后设置，每次重开相机都要重新执行。
    const auto error = esp_cam_new_dvp_ctlr(&config, &camera.controller);
    return error == ESP_OK ? gpio_set_drive_capability(pins.xclk_io, GPIO_DRIVE_CAP_0) : error;
}

esp_err_t OpenSensorBus() {
    sccb_i2c_config_t config{};
    config.scl_speed_hz = 100000;
    config.device_address = GC2145_SCCB_ADDR;
    config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    const auto error = sccb_new_i2c_io(camera.bus, &config, &camera.sccb);
    if (error != ESP_OK) return error;
    const auto* io = camera.sccb;
    if (!io->transmit_reg_a8v8 || !io->transmit_receive_reg_a8v8 ||
        !io->transmit_v16 || !io->receive_v16) return ESP_ERR_NOT_SUPPORTED;
    // esp_sccb_intf 1.0 先检查组合读回调，实际分两次调用 transmit_v16 /
    // receive_v16。缺任一回调都可能在读 ID 时崩溃。升级组件须核对调用链。
    // 代理只用于 GC2145 读写，底层回调和删除操作必须传原始句柄。
    auto& timed = camera.timed_sccb;
    timed.transmit_reg_a8v8 = [](esp_sccb_io_t*, const uint8_t* src, size_t n, int ms) {
        doit_s31::DeferControl();
        return camera.sccb->transmit_reg_a8v8(camera.sccb, src, n, ms);
    };
    timed.transmit_receive_reg_a8v8 = [](esp_sccb_io_t*, const uint8_t* src, size_t n,
                                          uint8_t* dst, size_t count, int ms) {
        doit_s31::DeferControl();
        return camera.sccb->transmit_receive_reg_a8v8(camera.sccb, src, n, dst, count, ms);
    };
    timed.transmit_v16 = [](esp_sccb_io_t*, const uint8_t* src, size_t n, int ms) {
        doit_s31::DeferControl();
        return camera.sccb->transmit_v16(camera.sccb, src, n, ms);
    };
    timed.receive_v16 = [](esp_sccb_io_t*, uint8_t* dst, size_t n, int ms) {
        doit_s31::DeferControl();
        return camera.sccb->receive_v16(camera.sccb, dst, n, ms);
    };
    return ESP_OK;
}

esp_err_t SetSensorFormat(const esp_cam_sensor_format_t& selected) {
    if (!selected.regs || selected.regs_size <= 0) return ESP_ERR_INVALID_ARG;
    // 驱动会保存 cur_format 指针。格式和寄存器副本必须活到传感器释放后，
    // 不能用栈变量，也不能原地改组件只读表。开流前回读三项，失败不启流。
    const size_t count = selected.regs_size;
    camera.registers = static_cast<gc2145_reginfo_t*>(
        heap_caps_calloc(count, sizeof(gc2145_reginfo_t), MALLOC_CAP_8BIT));
    if (!camera.registers) return ESP_ERR_NO_MEM;
    std::memcpy(camera.registers, selected.regs, count * sizeof(gc2145_reginfo_t));
    camera.format = selected;
    camera.format.regs = camera.registers;
    const auto expected = doit_s31::ConfigureGc2145(std::span(camera.registers, count));
    if (!expected) return ESP_ERR_NOT_SUPPORTED;
    auto error = esp_cam_sensor_set_format(camera.sensor, &camera.format);
    if (error != ESP_OK) return error;
    esp_cam_sensor_reg_val_t page{.regaddr = 0xfe, .value = 0};
    esp_cam_sensor_reg_val_t drive{.regaddr = 0x24}, sync{.regaddr = 0x86}, pads{.regaddr = 0xf2};
    error = esp_cam_sensor_ioctl(camera.sensor, ESP_CAM_SENSOR_IOC_S_REG, &page);
    for (auto* reg : {&drive, &sync, &pads}) {
        if (error != ESP_OK) return error;
        error = esp_cam_sensor_ioctl(camera.sensor, ESP_CAM_SENSOR_IOC_G_REG, reg);
    }
    if (error != ESP_OK) return error;
    ESP_LOGI(kTag, "GC2145 drive=0x%02x sync=0x%02x pre-stream=0x%02x",
             unsigned(drive.value), unsigned(sync.value), unsigned(pads.value));
    return !drive.value && !pads.value && sync.value == expected ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

bool IRAM_ATTR NextBuffer(esp_cam_ctlr_handle_t, esp_cam_ctlr_trans_t* transfer, void*) {
    auto* next = camera.issued == camera.buffers[0] ? camera.buffers[1] : camera.buffers[0];
    // The controller starts the next DMA transaction before reporting completion.
    // Keep the first complete frame intact until the worker stops the controller.
    if (next == camera.completed.load(std::memory_order_acquire)) next = camera.issued;
    camera.issued = next;
    transfer->buffer = next;
    transfer->buflen = kFrameBytes;
    return false;
}

bool IRAM_ATTR FrameDone(esp_cam_ctlr_handle_t, esp_cam_ctlr_trans_t* transfer, void*) {
    if (camera.completed.load(std::memory_order_relaxed) || transfer->received_size != kFrameBytes)
        return false;
    camera.completed.store(static_cast<uint8_t*>(transfer->buffer), std::memory_order_release);
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR(camera.done, &wake);
    return wake == pdTRUE;
}

esp_err_t StopCapture() {
    if (camera.started) {
        const auto error = esp_cam_ctlr_stop(camera.controller);
        if (error != ESP_OK) return error;
        camera.started = false;
    }
    if (camera.enabled) {
        const auto error = esp_cam_ctlr_disable(camera.controller);
        if (error != ESP_OK) return error;
        camera.enabled = false;
    }
    return ESP_OK;
}

void Finish(void*) {
    doit_s31::ControlActivity activity;
    if (StopCapture() != ESP_OK) {
        ESP_LOGE(kTag, "Could not stop DVP DMA");
        return;
    }
    if (camera.sensor) {
        int stream = 0;
        (void)esp_cam_sensor_ioctl(camera.sensor, ESP_CAM_SENSOR_IOC_S_STREAM, &stream);
        esp_cam_sensor_del_dev(camera.sensor);
        camera.sensor = nullptr;
    }
    heap_caps_free(camera.registers);
    camera.registers = nullptr;
    camera.format = {};
    if (camera.sccb) {
        esp_sccb_del_i2c_io(camera.sccb);
        camera.sccb = nullptr;
    }
    if (camera.controller) {
        esp_cam_ctlr_del(camera.controller);
        camera.controller = nullptr;
    }
    if (camera.encoder) {
        jpeg_enc_close(camera.encoder);
        camera.encoder = nullptr;
    }
    pxa_memory_release(camera.allocation);
    camera.allocation = nullptr;
    camera.buffers[0] = camera.buffers[1] = nullptr;
}

pxa_status_t PrepareProfile(void*, const pxa_camera_profile_t& profile) {
    doit_s31::ControlActivity activity;
    if (profile.id != kProfile.id) return PXA_STATUS_UNSUPPORTED;
    if (camera.controller) return PXA_STATUS_BAD_STATE;
    auto error = OpenController();
    if (error != ESP_OK) return PXA_STATUS_IO_ERROR;
    vTaskDelay(pdMS_TO_TICKS(20));
    if (OpenSensorBus() != ESP_OK) return PXA_STATUS_IO_ERROR;

    esp_cam_sensor_config_t sensor{};
    sensor.sccb_handle = &camera.timed_sccb;
    sensor.sensor_port = ESP_CAM_SENSOR_DVP;
    sensor.xclk_pin = GPIO_NUM_NC;
    sensor.reset_pin = GPIO_NUM_NC;
    sensor.pwdn_pin = GPIO_NUM_NC;
    sensor.xclk_freq_hz = kClockHz;
    camera.sensor = gc2145_detect(&sensor);
    if (!camera.sensor) return PXA_STATUS_UNAVAILABLE;

    esp_cam_sensor_format_array_t formats{};
    if (esp_cam_sensor_query_format(camera.sensor, &formats) != ESP_OK) return PXA_STATUS_IO_ERROR;
    const esp_cam_sensor_format_t* selected = nullptr;
    for (unsigned i = 0; i < formats.count; ++i) {
        const auto& format = formats.format_array[i];
        if (format.format == ESP_CAM_SENSOR_PIXFORMAT_YUV422_YUYV && format.xclk == kClockHz &&
            format.width == kProfile.width && format.height == kProfile.height) {
            selected = &format;
            break;
        }
    }
    if (!selected) return PXA_STATUS_UNSUPPORTED;
    error = SetSensorFormat(*selected);
    if (error != ESP_OK) {
        ESP_LOGE(kTag, "GC2145 setup failed: %s", esp_err_to_name(error));
        return error == ESP_ERR_NO_MEM ? PXA_STATUS_RESOURCE_LIMIT : PXA_STATUS_IO_ERROR;
    }

    size_t alignment = 0;
    if (esp_cache_get_alignment(MALLOC_CAP_SPIRAM, &alignment) != ESP_OK ||
        !alignment || (alignment & (alignment - 1)) || kFrameBytes % alignment)
        return PXA_STATUS_INTERNAL;
    camera.allocation = pxa_memory_allocate(
        pxa_esp_device_resource_allocator(PXA_MEMORY_EXTERNAL, PXA_MEMORY_FRAME),
        2 * kFrameBytes + alignment - 1);
    if (!camera.allocation) return PXA_STATUS_RESOURCE_LIMIT;
    const auto address = reinterpret_cast<uintptr_t>(camera.allocation);
    camera.buffers[0] = reinterpret_cast<uint8_t*>((address + alignment - 1) & ~(uintptr_t(alignment) - 1));
    camera.buffers[1] = camera.buffers[0] + kFrameBytes;

    jpeg_enc_config_t jpeg = DEFAULT_JPEG_ENC_CONFIG();
    jpeg.width = kProfile.width;
    jpeg.height = kProfile.height;
    jpeg.src_type = JPEG_PIXEL_FORMAT_YCbYCr;
    jpeg.quality = profile.quality;
    jpeg.task_enable = false;
    if (jpeg_enc_open(&jpeg, &camera.encoder) != JPEG_ERR_OK) return PXA_STATUS_RESOURCE_LIMIT;
    const esp_cam_ctlr_evt_cbs_t callbacks{NextBuffer, FrameDone, nullptr};
    if (esp_cam_ctlr_register_event_callbacks(camera.controller, &callbacks, nullptr) != ESP_OK)
        return PXA_STATUS_IO_ERROR;
    int stream = 1;
    if (esp_cam_sensor_ioctl(camera.sensor, ESP_CAM_SENSOR_IOC_S_STREAM, &stream) != ESP_OK)
        return PXA_STATUS_IO_ERROR;
    return PXA_STATUS_OK;
}

pxa_status_t Prepare(void* context, uint16_t format) {
    return format == PXA_VISION_JPEG ? PrepareProfile(context, kProfile) : PXA_STATUS_UNSUPPORTED;
}

pxa_status_t AcquireFrame(uint8_t** pixels) {
    camera.issued = nullptr;
    camera.completed.store(nullptr, std::memory_order_release);
    (void)xSemaphoreTake(camera.done, 0);
    if (esp_cam_ctlr_enable(camera.controller) != ESP_OK) return PXA_STATUS_IO_ERROR;
    camera.enabled = true;
    if (esp_cam_ctlr_start(camera.controller) != ESP_OK) {
        (void)StopCapture();
        return PXA_STATUS_IO_ERROR;
    }
    camera.started = true;
    const bool ready = xSemaphoreTake(camera.done, pdMS_TO_TICKS(500)) == pdTRUE;
    if (StopCapture() != ESP_OK) return PXA_STATUS_IO_ERROR;
    if (!ready) return PXA_STATUS_TIMED_OUT;
    *pixels = camera.completed.load(std::memory_order_acquire);
    if (esp_cache_msync(*pixels, kFrameBytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C) != ESP_OK)
        return PXA_STATUS_IO_ERROR;
    return PXA_STATUS_OK;
}

pxa_status_t Capture(void*, uint8_t* output, size_t capacity, size_t* size) {
    *size = 0;
    uint8_t* pixels = nullptr;
    const auto status = AcquireFrame(&pixels);
    if (status != PXA_STATUS_OK) return status;
    int encoded = 0;
    if (jpeg_enc_process(camera.encoder, pixels, kFrameBytes, output, capacity, &encoded) != JPEG_ERR_OK ||
        encoded <= 0 || size_t(encoded) > capacity) return PXA_STATUS_IO_ERROR;
    *size = encoded;
    return PXA_STATUS_OK;
}

pxa_status_t Preview(void*, pxa_raster_asset_t** output) {
    *output = nullptr;
    uint8_t* frame = nullptr;
    const auto captured = AcquireFrame(&frame);
    if (captured != PXA_STATUS_OK) return captured;
    pxa_asset_info_t info{};
    info.kind = PXA_ASSET_IMAGE;
    info.encoding = PXA_ASSET_ENCODING_RGB565;
    info.format_version = 1;
    info.payload_offset = PXA_ASSET_FILE_HEADER_BYTES;
    info.width = kProfile.width;
    info.height = kProfile.height;
    info.decoded_bytes = kFrameBytes;
    info.stored_bytes = kFrameBytes + PXA_ASSET_FILE_HEADER_BYTES;
    uint8_t* pixels = nullptr;
    const auto status = pxa_asset_object_create(&info,
        [](void*, size_t bytes) { return pxa_memory_allocate(
            pxa_esp_device_resource_allocator(PXA_MEMORY_EXTERNAL, PXA_MEMORY_FRAME), bytes); },
        [](void*, void* memory) { pxa_memory_release(memory); }, nullptr, output, &pixels);
    if (status != PXA_STATUS_OK) return status;
    if (!pxa_board_common::YuyvToRgb565({frame, kFrameBytes}, kProfile.width,
        kProfile.height, 1, {reinterpret_cast<uint16_t*>(pixels), kFrameBytes / 2})) {
        pxa_raster_asset_release(*output);
        *output = nullptr;
        return PXA_STATUS_PROTOCOL_ERROR;
    }
    pxa_raster_asset_finish_loading(*output);
    return PXA_STATUS_OK;
}
}

void DoitS31InitializeCamera(i2c_master_bus_handle_t bus) {
    if (!bus) return;
    camera.bus = bus;
    auto error = OpenController();
    if (error == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(20));
        error = OpenSensorBus();
    }
    uint8_t high = 0, low = 0;
    if (error == ESP_OK) error = esp_sccb_transmit_receive_reg_a8v8(&camera.timed_sccb, 0xf0, &high);
    if (error == ESP_OK) error = esp_sccb_transmit_receive_reg_a8v8(&camera.timed_sccb, 0xf1, &low);
    Finish(nullptr);
    if (error != ESP_OK) {
        ESP_LOGW(kTag, "SCCB 0x3c chip ID read failed: %s", esp_err_to_name(error));
        return;
    }
    const auto chip = (unsigned(high) << 8) | low;
    ESP_LOGI(kTag, "SCCB 0x3c chip ID: 0x%04x", chip);
    if (chip != GC2145_PID) return;
    camera.done = xSemaphoreCreateBinaryStatic(&camera.semaphore_storage);
    if (camera.done) {
        const PxaBoardVisionDriver driver{nullptr, true, false, Prepare, Capture, Finish,
            &kProfile, 1, PrepareProfile, Preview};
        if (pxa_board_vision_port_initialize(&driver)) ESP_LOGI(kTag, "GC2145 camera ready");
    }
}

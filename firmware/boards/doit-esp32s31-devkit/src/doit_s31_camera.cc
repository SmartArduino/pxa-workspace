// SPDX-License-Identifier: Apache-2.0
#include "doit_s31_camera.h"

#include <esp_cache.h>
#include <esp_cam_ctlr_dvp.h>
#include <esp_cam_sensor.h>
#include <esp_heap_caps.h>
#include <esp_jpeg_enc.h>
#include <esp_log.h>
#include <esp_private/esp_cache_private.h>
extern "C" {
#include <esp_sccb_i2c.h>
}
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <gc2145.h>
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
    return esp_cam_new_dvp_ctlr(&config, &camera.controller);
}

esp_err_t OpenSensorBus() {
    sccb_i2c_config_t config{};
    config.scl_speed_hz = 100000;
    config.device_address = GC2145_SCCB_ADDR;
    config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    return sccb_new_i2c_io(camera.bus, &config, &camera.sccb);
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
    if (profile.id != kProfile.id) return PXA_STATUS_UNSUPPORTED;
    if (camera.controller) return PXA_STATUS_BAD_STATE;
    auto error = OpenController();
    if (error != ESP_OK) return PXA_STATUS_IO_ERROR;
    vTaskDelay(pdMS_TO_TICKS(20));
    if (OpenSensorBus() != ESP_OK) return PXA_STATUS_IO_ERROR;

    esp_cam_sensor_config_t sensor{};
    sensor.sccb_handle = camera.sccb;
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
    if (esp_cam_sensor_set_format(camera.sensor, selected) != ESP_OK) return PXA_STATUS_IO_ERROR;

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
    if (error == ESP_OK) error = esp_sccb_transmit_receive_reg_a8v8(camera.sccb, 0xf0, &high);
    if (error == ESP_OK) error = esp_sccb_transmit_receive_reg_a8v8(camera.sccb, 0xf1, &low);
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

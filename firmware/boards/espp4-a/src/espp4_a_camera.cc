// SPDX-License-Identifier: Apache-2.0
#include "espp4_a_camera.h"
#include "espp4_a_camera_buffers.h"
#include "espp4_a_camera_geometry.h"
#include "espp4_a_camera_image.h"
#include <pxa_board_common/vision_port.h>
#include <pxa_board_common/vision_jpeg_preview.h>
#include <pxa/pxa_esp_resource_memory.h>
#include <driver/gpio.h>
#include <driver/ppa.h>
#include <driver/i2c_master.h>
#include <driver/isp.h>
#include <driver/jpeg_encode.h>
#include <esp_h264_enc_single_hw.h>
#include <esp_h264_alloc.h>
#include <esp_cam_ctlr.h>
#include <esp_cam_ctlr_csi.h>
#include <esp_cam_sensor.h>
#include <esp_cam_sensor_xclk.h>
extern "C" {
#include <esp_sccb_i2c.h>
}
#include <gc4023.h>
#include <esp_cache.h>
#include <esp_private/esp_cache_private.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <soc/mipi_csi_host_struct.h>
#include <soc/isp_struct.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <cmath>

#ifndef PXA_ESPP4_CAMERA_DMA_IMAGE_SELFTEST
#define PXA_ESPP4_CAMERA_DMA_IMAGE_SELFTEST 0
#endif
static_assert(PXA_ESPP4_CAMERA_DMA_IMAGE_SELFTEST == 0 ||
              PXA_ESPP4_CAMERA_DMA_IMAGE_SELFTEST == 1);

namespace {
constexpr char kTag[] = "espp4_camera";
constexpr unsigned kSensorWidth = 1920, kSensorHeight = 1080;
constexpr size_t kSensorBytes = kSensorWidth * kSensorHeight * 2;
constexpr pxa_camera_profile_t kProfiles[] = {
    {9, PXA_VISION_JPEG, 320, 240, 75, PXA_VISION_MAX_JPEG, 40000, PXA_CAMERA_PROFILE_LIVE_PHOTO},
    {1, PXA_VISION_JPEG, 320, 180, 75, PXA_VISION_MAX_JPEG, 40000, PXA_CAMERA_PROFILE_LIVE_PHOTO},
    {2, PXA_VISION_JPEG, 640, 360, 80, PXA_VISION_MAX_JPEG, 40000, PXA_CAMERA_PROFILE_LIVE_PHOTO},
    {3, PXA_VISION_JPEG, 160, 90, 60, PXA_VISION_MAX_JPEG, 40000, PXA_CAMERA_PROFILE_LIVE_PHOTO},
    {4, PXA_VISION_JPEG, 480, 270, 78, PXA_VISION_MAX_JPEG, 40000, PXA_CAMERA_PROFILE_LIVE_PHOTO},
    {5, PXA_VISION_JPEG, 800, 450, 80, PXA_VISION_MAX_JPEG, 40000, PXA_CAMERA_PROFILE_LIVE_PHOTO},
    {6, PXA_VISION_JPEG, 960, 540, 78, PXA_VISION_MAX_JPEG, 40000, PXA_CAMERA_PROFILE_LIVE_PHOTO},
    {7, PXA_VISION_JPEG, 1280, 720, 70, PXA_VISION_MAX_JPEG, 40000, PXA_CAMERA_PROFILE_LIVE_PHOTO},
    {8, PXA_VISION_JPEG, 1920, 1080, 60, PXA_VISION_MAX_JPEG, 40000,
        PXA_CAMERA_PROFILE_LIVE_PHOTO | PXA_CAMERA_PROFILE_NATIVE_SIZE | PXA_CAMERA_PROFILE_DEFAULT},
    {10, PXA_VISION_JPEG, 1920, 1080, 82, PXA_VISION_MAX_JPEG_HD, 40000,
        PXA_CAMERA_PROFILE_LIVE_PHOTO | PXA_CAMERA_PROFILE_NATIVE_SIZE},
    {11, PXA_VISION_JPEG, 240, 320, 75, PXA_VISION_MAX_JPEG, 40000, PXA_CAMERA_PROFILE_LIVE_PHOTO},
    {12, PXA_VISION_JPEG, 180, 320, 75, PXA_VISION_MAX_JPEG, 40000, PXA_CAMERA_PROFILE_LIVE_PHOTO},
    {13, PXA_VISION_JPEG, 270, 480, 78, PXA_VISION_MAX_JPEG, 40000, PXA_CAMERA_PROFILE_LIVE_PHOTO},
    {14, PXA_VISION_JPEG, 720, 1280, 70, PXA_VISION_MAX_JPEG, 40000, PXA_CAMERA_PROFILE_LIVE_PHOTO},
    {15, PXA_VISION_JPEG, 1080, 1920, 60, PXA_VISION_MAX_JPEG, 40000, PXA_CAMERA_PROFILE_LIVE_PHOTO | PXA_CAMERA_PROFILE_NATIVE_SIZE},
    {16, PXA_VISION_JPEG, 1080, 1920, 82, PXA_VISION_MAX_JPEG_HD, 40000, PXA_CAMERA_PROFILE_LIVE_PHOTO | PXA_CAMERA_PROFILE_NATIVE_SIZE},
    {PXA_CAMERA_H264_PROFILE_ID | 17u, PXA_VISION_H264, 1280, 720, 0, PXA_VISION_MAX_H264, 40000, 0},
    {PXA_CAMERA_H264_PROFILE_ID | 18u, PXA_VISION_H264, 720, 1280, 0, PXA_VISION_MAX_H264, 40000, 0},
};
struct Camera {
    i2c_master_bus_handle_t bus = nullptr;
    esp_sccb_io_handle_t sccb = nullptr;
    esp_cam_sensor_device_t* sensor = nullptr;
    esp_cam_sensor_xclk_handle_t xclk = nullptr;
    esp_cam_ctlr_handle_t controller = nullptr;
    isp_proc_handle_t isp = nullptr;
    jpeg_encoder_handle_t encoder = nullptr;
    esp_h264_enc_handle_t h264 = nullptr;
    uint8_t* h264_input = nullptr;
    bool h264_mode = false;
    ppa_client_handle_t ppa = nullptr;
    uint8_t* preview_dma = nullptr;
    uint8_t* buffers[2]{};
    uint8_t* scaled = nullptr;
    size_t jpeg_capacity = 0;
    uint16_t* columns = nullptr;
    pxa_raster_asset_t* pending_preview = nullptr;
    portMUX_TYPE buffers_lock = portMUX_INITIALIZER_UNLOCKED;
    espp4_a::CameraBuffers frames_dma;
    uint32_t acquired_us = 0;
    std::atomic<uint32_t> requests{0}, completions{0}, errors{0};
    StaticSemaphore_t done_storage{}, preview_done_storage{};
    SemaphoreHandle_t done = nullptr;
    SemaphoreHandle_t preview_done = nullptr;
    size_t stride = 0, scaled_stride = 0;
    unsigned width = 0, height = 0, quality = 0, frames = 0;
    unsigned crop_x = 0, crop_width = kSensorWidth;
    uint32_t exposure = 1000, gain = 0;
    bool enabled = false, started = false, isp_enabled = false;
    bool portrait = false, ppa_failed = false, video_preview_failed = false;
    bool demosaic = false, gamma = false, wbg = false, blc = false;
    uint32_t red_gain = 256, blue_gain = 256;
    uint64_t wait_us = 0, sample_us = 0, encode_us = 0;
    int64_t last_meter_us = 0;
    unsigned captures = 0, previews = 0;
    unsigned stale_drops = 0, preview_allocation_offset = 0, preview_intermediate_copies = 0;
    size_t cache_alignment = 0;
};
// CSI callbacks and all state touched by them remain accessible during Flash writes.
DRAM_ATTR Camera camera;
bool IRAM_ATTR GetBuffer(esp_cam_ctlr_handle_t, esp_cam_ctlr_trans_t* trans, void*) {
    camera.requests.fetch_add(1, std::memory_order_relaxed);
    portENTER_CRITICAL_SAFE(&camera.buffers_lock);
    trans->buffer = camera.frames_dma.Next(camera.buffers[0], camera.buffers[1]);
    portEXIT_CRITICAL_SAFE(&camera.buffers_lock);
    trans->buflen = camera.stride;
    return false;
}
bool IRAM_ATTR Completed(esp_cam_ctlr_handle_t, esp_cam_ctlr_trans_t* trans, void*) {
    camera.completions.fetch_add(1, std::memory_order_relaxed);
    const auto now = uint32_t(esp_timer_get_time());
    portENTER_CRITICAL_ISR(&camera.buffers_lock);
    const bool published = camera.frames_dma.Complete(trans->buffer, trans->received_size, kSensorBytes, now);
    portEXIT_CRITICAL_ISR(&camera.buffers_lock);
    if (!published) return false;
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR(camera.done, &wake);
    return wake == pdTRUE;
}
bool IRAM_ATTR CsiError(esp_cam_ctlr_handle_t, const esp_cam_ctlr_error_event_data_t* event, void*) {
    camera.errors.fetch_or(event->csi_host_err_evts, std::memory_order_relaxed);
    return false;
}
bool IRAM_ATTR VideoPreviewDone(ppa_client_handle_t, ppa_event_data_t*, void* semaphore) {
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR(static_cast<SemaphoreHandle_t>(semaphore), &wake);
    return wake == pdTRUE;
}
pxa_status_t Error(const char* operation, esp_err_t error) {
    ESP_LOGW(kTag, "%s: %s", operation, esp_err_to_name(error));
    return error == ESP_ERR_NO_MEM ? PXA_STATUS_RESOURCE_LIMIT : PXA_STATUS_IO_ERROR;
}
void Finish(void*) {
    if (camera.started) (void)esp_cam_ctlr_stop(camera.controller);
    if (camera.enabled) (void)esp_cam_ctlr_disable(camera.controller);
    camera.started = camera.enabled = false;
    if (camera.sensor) {
        int stream = 0;
        (void)esp_cam_sensor_ioctl(camera.sensor, ESP_CAM_SENSOR_IOC_S_STREAM, &stream);
        (void)esp_cam_sensor_del_dev(camera.sensor); camera.sensor = nullptr;
    }
    if (camera.controller) { (void)esp_cam_ctlr_del(camera.controller); camera.controller = nullptr; }
    if (camera.wbg) (void)esp_isp_wbg_disable(camera.isp);
    camera.wbg = false;
    if (camera.blc) (void)esp_isp_blc_disable(camera.isp);
    camera.blc = false;
    if (camera.demosaic) (void)esp_isp_demosaic_disable(camera.isp);
    if (camera.gamma) (void)esp_isp_gamma_disable(camera.isp);
    camera.demosaic = camera.gamma = false;
    if (camera.isp_enabled) (void)esp_isp_disable(camera.isp);
    camera.isp_enabled = false;
    if (camera.isp) { (void)esp_isp_del_processor(camera.isp); camera.isp = nullptr; }
    if (camera.encoder) { (void)jpeg_del_encoder_engine(camera.encoder); camera.encoder = nullptr; }
    if (camera.h264) {
        (void)esp_h264_enc_close(camera.h264);
        (void)esp_h264_enc_del(camera.h264);
        camera.h264 = nullptr;
    }
    heap_caps_free(camera.h264_input); camera.h264_input = nullptr;
    if (camera.ppa) { (void)ppa_unregister_client(camera.ppa); camera.ppa = nullptr; }
    heap_caps_free(camera.preview_dma); camera.preview_dma = nullptr;
    if (camera.sccb) { (void)esp_sccb_del_i2c_io(camera.sccb); camera.sccb = nullptr; }
    if (camera.bus) { (void)i2c_del_master_bus(camera.bus); camera.bus = nullptr; }
    if (camera.xclk) {
        (void)esp_cam_sensor_xclk_stop(camera.xclk);
        (void)esp_cam_sensor_xclk_free(camera.xclk); camera.xclk = nullptr;
    }
    for (auto& buffer : camera.buffers) {
        heap_caps_free(buffer);
        buffer=nullptr;
    }
    heap_caps_free(camera.scaled); camera.scaled = nullptr;
    camera.frames_dma = {};
    heap_caps_free(camera.columns); camera.columns = nullptr;
    pxa_raster_asset_release(camera.pending_preview); camera.pending_preview = nullptr;
    if (camera.done) while (xSemaphoreTake(camera.done, 0) == pdTRUE) {}
}
#if PXA_ESPP4_CAMERA_DMA_IMAGE_SELFTEST
pxa_status_t CameraDmaImageSelftest();
#endif
pxa_status_t PrepareProfile(void*, const pxa_camera_profile_t& profile) {
    Finish(nullptr);
    camera.h264_mode = profile.encoding == PXA_VISION_H264;
    camera.width = profile.width; camera.height = profile.height; camera.quality = profile.quality;
    camera.portrait = espp4_a::CameraPortrait(camera.width, camera.height);
    camera.ppa_failed = camera.video_preview_failed = false;
    camera.jpeg_capacity = profile.max_frame_bytes;
    camera.crop_width = std::min(kSensorWidth, espp4_a::CameraCropWidth(camera.width, camera.height));
    camera.crop_x = (kSensorWidth - camera.crop_width) / 2;
    camera.frames = 0; camera.exposure = 1000; camera.gain = 0;
    camera.requests = 0; camera.completions = 0; camera.errors = 0;
    camera.wait_us = camera.sample_us = camera.encode_us = 0;
    camera.captures = camera.previews = 0;
    camera.stale_drops = 0;
    camera.preview_allocation_offset = camera.preview_intermediate_copies = 0;
    if (!camera.done) camera.done = xSemaphoreCreateBinaryStatic(&camera.done_storage);
    if (camera.h264_mode && !camera.preview_done)
        camera.preview_done = xSemaphoreCreateBinaryStatic(&camera.preview_done_storage);
    auto error = esp_cam_sensor_xclk_allocate(ESP_CAM_SENSOR_XCLK_ESP_CLOCK_ROUTER, &camera.xclk);
    if (error != ESP_OK) return Error("MCLK allocate", error);
    esp_cam_sensor_xclk_config_t clock{};
    clock.esp_clock_router_cfg.xclk_pin = GPIO_NUM_21;
    clock.esp_clock_router_cfg.xclk_freq_hz = 24000000;
    if ((error = esp_cam_sensor_xclk_start(camera.xclk, &clock)) != ESP_OK) return Error("MCLK start", error);
    // Board manager holds CSI_RSTN low before detection in the supplier demo.
    // Reproduce that sequencing for cold boot and every permission session.
    const gpio_config_t reset{.pin_bit_mask = 1ULL << 11, .mode = GPIO_MODE_OUTPUT};
    if ((error = gpio_set_level(GPIO_NUM_11, 0)) != ESP_OK ||
        (error = gpio_config(&reset)) != ESP_OK) return Error("sensor reset", error);
    vTaskDelay(pdMS_TO_TICKS(10));
    i2c_master_bus_config_t bus{};
    bus.i2c_port = LP_I2C_NUM_0; bus.sda_io_num = GPIO_NUM_9; bus.scl_io_num = GPIO_NUM_10;
    bus.lp_source_clk = LP_I2C_SCLK_DEFAULT; bus.flags.enable_internal_pullup = true;
    if ((error = i2c_new_master_bus(&bus, &camera.bus)) != ESP_OK) return Error("LP I2C", error);
    sccb_i2c_config_t sccb{};
    sccb.scl_speed_hz = 100000; sccb.device_address = GC4023_SCCB_ADDR;
    sccb.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    if ((error = sccb_new_i2c_io(camera.bus, &sccb, &camera.sccb)) != ESP_OK) return Error("SCCB", error);
    esp_cam_sensor_config_t sensor{};
    sensor.sccb_handle = camera.sccb; sensor.xclk_pin = GPIO_NUM_NC;
    sensor.reset_pin = GPIO_NUM_11; sensor.pwdn_pin = GPIO_NUM_NC;
    sensor.xclk_freq_hz = 24000000; sensor.sensor_port = ESP_CAM_SENSOR_MIPI_CSI;
    camera.sensor = gc4023_detect(&sensor);
    if (!camera.sensor) return PXA_STATUS_UNAVAILABLE;
    if ((error = esp_cam_sensor_set_format(camera.sensor, nullptr)) != ESP_OK) return Error("sensor format", error);
    size_t alignment = 0;
    if ((error = esp_cache_get_alignment(MALLOC_CAP_SPIRAM, &alignment)) != ESP_OK || !alignment)
        return PXA_STATUS_INTERNAL;
    const auto align = [alignment](size_t n) { return (n + alignment - 1) & ~(alignment - 1); };
    camera.cache_alignment = alignment;
    camera.stride = align(kSensorBytes);
    const bool native = espp4_a::CameraNativePixels(camera.width, camera.height);
    const bool direct_native = native && !camera.portrait;
    const bool shared_preview = (camera.portrait ? camera.height : camera.width) == espp4_a::kCameraPreviewWidth;
    camera.scaled_stride = direct_native || shared_preview || camera.h264_mode ? 0 : align(size_t(camera.width) * camera.height * 2);
    if (native || camera.h264_mode) {
        ppa_client_config_t ppa_config{};
        ppa_config.oper_type = PPA_OPERATION_SRM;
        const auto registered = ppa_register_client(&ppa_config, &camera.ppa);
        if (registered != ESP_OK) {
            if (camera.h264_mode) return Error("PPA capture", registered);
            ESP_LOGW(kTag, "PPA preview unavailable: %s", esp_err_to_name(registered));
        }
        if (camera.h264_mode) {
            const ppa_event_callbacks_t callbacks{.on_trans_done = VideoPreviewDone};
            if ((error = ppa_client_register_event_callbacks(camera.ppa, &callbacks)) != ESP_OK)
                return Error("PPA preview callback", error);
        }
    }
    const size_t capture_bytes = 2 * camera.stride;
    // Preview startup only needs the two CSI buffers. The JPEG transform and
    // the staging buffer for an unaligned preview are allocated on first use.
    constexpr auto caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    for (auto& buffer : camera.buffers) {
        buffer=static_cast<uint8_t*>(heap_caps_aligned_alloc(alignment,camera.stride,caps));
        if (!buffer) {
            ESP_LOGW(kTag, "CSI DMA storage unavailable: frame=%u largest=%u",
                unsigned(camera.stride), unsigned(heap_caps_get_largest_free_block(caps)));
            return PXA_STATUS_RESOURCE_LIMIT;
        }
    }
    if (!camera.portrait && (camera.scaled_stride || shared_preview)) {
        camera.columns = static_cast<uint16_t*>(heap_caps_malloc(camera.width * sizeof(uint16_t), caps));
        if (camera.columns) espp4_a::CameraColumns(camera.columns, camera.crop_width, camera.width);
    }
#if PXA_ESPP4_CAMERA_DMA_IMAGE_SELFTEST
    // Opt-in RAM/DMA differential proof uses its OWN source before CSI exists.
    const pxa_status_t dma_image_test = CameraDmaImageSelftest();
    if (dma_image_test != PXA_STATUS_OK) return dma_image_test;
#endif
    // LDO3 is already held by the DSI panel. Never release/reconfigure that shared rail.
    esp_cam_ctlr_csi_config_t csi{};
    csi.ctlr_id = 0; csi.h_res = kSensorWidth; csi.v_res = kSensorHeight;
    csi.data_lane_num = 2; csi.lane_bit_rate_mbps = 720;
    // With ISP in the CSI path, the bridge receives the ISP's RGB565 output.
    // RAW10 belongs to the ISP input, not the CSI bridge format converter.
    csi.input_data_color_type = CAM_CTLR_COLOR_RGB565; csi.output_data_color_type = CAM_CTLR_COLOR_RGB565;
    csi.queue_items = 1; csi.bk_buffer_dis = true;
    if ((error = esp_cam_new_csi_ctlr(&csi, &camera.controller)) != ESP_OK) return Error("CSI create", error);
    const esp_cam_ctlr_evt_cbs_t callbacks{GetBuffer, Completed, CsiError};
    if ((error = esp_cam_ctlr_register_event_callbacks(camera.controller, &callbacks, nullptr)) != ESP_OK) return Error("CSI callbacks", error);
    isp_proc_handle_t& isp = camera.isp;
    esp_isp_processor_cfg_t config{};
    // Two 720 Mbps RAW10 lanes deliver bursts at up to 144 Mpixel/s.
    config.clk_src = ISP_CLK_SRC_PLL160;
    config.clk_hz = 160000000; config.input_data_source = ISP_INPUT_DATA_SOURCE_CSI;
    config.input_data_color_type = ISP_COLOR_RAW10; config.output_data_color_type = ISP_COLOR_RGB565;
    config.h_res = kSensorWidth; config.v_res = kSensorHeight; config.bayer_order = COLOR_RAW_ELEMENT_ORDER_RGGB;
    if ((error = esp_isp_new_processor(&config, &isp)) != ESP_OK) return Error("ISP create", error);
    if ((error = esp_isp_enable(isp)) != ESP_OK) return Error("ISP enable", error);
    camera.isp_enabled = true;
    // The supplier's GC4023 tuning uses the official GC4053 ISP baseline:
    // black offset 16 in the ISP's normalized channel domain.
    esp_isp_blc_config_t black{};
    black.window.btm_right = {kSensorWidth, kSensorHeight};
    black.stretch = {true, true, true, true};
    black.flags.update_once_configured = true;
    if ((error = esp_isp_blc_configure(isp, &black)) != ESP_OK) return Error("black level configure", error);
    if ((error = esp_isp_blc_enable(isp)) != ESP_OK) return Error("black level enable", error);
    camera.blc = true;
    esp_isp_blc_offset_t offset{16, 16, 16, 16};
    if ((error = esp_isp_blc_set_correction_offset(isp, &offset)) != ESP_OK) return Error("black level offset", error);
    esp_isp_demosaic_config_t demosaic{};
    demosaic.grad_ratio.integer = 1;
    demosaic.padding_mode = ISP_DEMOSAIC_EDGE_PADDING_MODE_SRND_DATA;
    if ((error = esp_isp_demosaic_configure(isp, &demosaic)) != ESP_OK) return Error("demosaic configure", error);
    if ((error = esp_isp_demosaic_enable(isp)) != ESP_OK) return Error("demosaic enable", error);
    camera.demosaic = true;
    isp_gamma_curve_points_t curve{};
    if ((error = esp_isp_gamma_fill_curve_points([](uint32_t x) -> uint32_t {
        return x == 256 ? 256 : std::min<uint32_t>(255, uint32_t(std::pow(float(x) / 256.f, 1.f / 2.2f) * 256.f));
    }, &curve)) != ESP_OK) return Error("gamma curve", error);
    for (auto component : {COLOR_COMPONENT_R, COLOR_COMPONENT_G, COLOR_COMPONENT_B})
        if ((error = esp_isp_gamma_configure(isp, component, &curve)) != ESP_OK) return Error("gamma configure", error);
    if ((error = esp_isp_gamma_enable(isp)) != ESP_OK) return Error("gamma enable", error);
    camera.gamma = true;
    esp_isp_wbg_config_t white_balance{};
    // No sensor frames exist yet: apply initialization immediately so the
    // following gain write cannot collide with a pending frame-boundary update.
    white_balance.flags.update_once_configured = true;
    if ((error = esp_isp_wbg_configure(isp, &white_balance)) != ESP_OK) return Error("white balance configure", error);
    if ((error = esp_isp_wbg_enable(isp)) != ESP_OK) return Error("white balance enable", error);
    camera.wbg = true; camera.red_gain = camera.blue_gain = 256;
    if ((error = esp_isp_wbg_set_wb_gain(isp, {256, 256, 256})) != ESP_OK) return Error("white balance gain", error);
    if ((error = esp_cam_ctlr_enable(camera.controller)) != ESP_OK) return Error("CSI enable", error);
    camera.enabled = true;
    if (camera.ppa)
        for (auto* buffer : camera.buffers) {
            error = esp_cache_msync(buffer,camera.stride,
                ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
            if (error != ESP_OK) return Error("CSI cache prepare", error);
        }
    if ((error = esp_cam_ctlr_start(camera.controller)) != ESP_OK) return Error("CSI start", error);
    camera.started = true;
    camera.last_meter_us = esp_timer_get_time();
    int stream = 1;
    if ((error = esp_cam_sensor_ioctl(camera.sensor, ESP_CAM_SENSOR_IOC_S_STREAM, &stream)) != ESP_OK) return Error("sensor stream", error);
    ESP_LOGI(kTag, "GC4023 CSI RAW10 1920x1080 25 fps -> RGB565/HW %s %ux%u q%u, CSI buffers=%u",
        camera.h264_mode ? "H264" : "JPEG", camera.width, camera.height, camera.quality, unsigned(capture_bytes));
    return PXA_STATUS_OK;
}
pxa_status_t Prepare(void* context, uint16_t format) {
    return format == PXA_VISION_JPEG ? PrepareProfile(context, kProfiles[0]) : PXA_STATUS_UNSUPPORTED;
}
// Bounded host-side exposure and gray-world white balance. Sample the scaled
// frame at low cadence; sensor register writes remain on the permission worker.
void UpdateControls(const uint16_t* pixels, unsigned width, unsigned height) {
    camera.last_meter_us = esp_timer_get_time();
    uint32_t red = 0, green = 0, blue = 0, count = 0;
    const unsigned dx = std::max(1u, width / 32), dy = std::max(1u, height / 24);
    for (unsigned y = dy / 2; y < height; y += dy) for (unsigned x = dx / 2; x < width; x += dx) {
        const uint16_t p = pixels[y * width + x];
        red += ((p >> 11) & 31) * 255 / 31;
        green += ((p >> 5) & 63) * 255 / 63;
        blue += (p & 31) * 255 / 31; ++count;
    }
    const uint32_t luma = (77 * red + 150 * green + 29 * blue) / (256 * count);
    if (luma < 90 || luma > 120) {
        const uint32_t wanted = camera.exposure * 105 / std::max<uint32_t>(1, luma);
        const uint32_t exposure = std::clamp<uint32_t>(std::clamp<uint32_t>(wanted,
            camera.exposure * 3 / 4, camera.exposure * 5 / 4), 4u, 1642u);
        if (exposure != camera.exposure &&
            esp_cam_sensor_set_para_value(camera.sensor, ESP_CAM_SENSOR_EXPOSURE_VAL, &exposure, sizeof(exposure)) == ESP_OK)
            camera.exposure = exposure;
        uint32_t gain = camera.gain;
        if (exposure == 1642 && luma < 70) gain = std::min<uint32_t>(12, gain + 1);
        else if (luma > 150 && gain) --gain;
        if (gain != camera.gain && esp_cam_sensor_set_para_value(camera.sensor, ESP_CAM_SENSOR_GAIN, &gain, sizeof(gain)) == ESP_OK)
            camera.gain = gain;
    }
    if (red > count * 8 && green > count * 8 && blue > count * 8 && luma < 220) {
        const auto r = std::clamp<uint32_t>(camera.red_gain * green / red, 128u, 768u);
        const auto b = std::clamp<uint32_t>(camera.blue_gain * green / blue, 128u, 768u);
        const auto nr = (camera.red_gain * 7 + r) / 8, nb = (camera.blue_gain * 7 + b) / 8;
        if ((nr != camera.red_gain || nb != camera.blue_gain) &&
            esp_isp_wbg_set_wb_gain(camera.isp, {nr, 256, nb}) == ESP_OK) {
            camera.red_gain = nr; camera.blue_gain = nb;
        }
    }
}
void ReleaseFrame() {
    portENTER_CRITICAL(&camera.buffers_lock);
    camera.frames_dma.held = nullptr;
    portEXIT_CRITICAL(&camera.buffers_lock);
}
pxa_status_t AcquireFrame(const uint16_t** output) {
    const int64_t begin = esp_timer_get_time();
    for (;;) {
        portENTER_CRITICAL(&camera.buffers_lock);
        *output = static_cast<const uint16_t*>(camera.frames_dma.Take(camera.acquired_us));
        portEXIT_CRITICAL(&camera.buffers_lock);
        if (*output) {
            if (espp4_a::CameraFrameFresh(camera.acquired_us, uint32_t(esp_timer_get_time()))) break;
            ReleaseFrame();
            ++camera.stale_drops;
        }
        const int64_t remaining = 2000000 - (esp_timer_get_time() - begin);
        if (remaining <= 0 ||
            xSemaphoreTake(camera.done, std::max<TickType_t>(1, pdMS_TO_TICKS((remaining + 999) / 1000))) != pdTRUE) {
            ESP_LOGW(kTag, "capture timeout: requests=%lu completed=%lu errors=0x%lx",
                static_cast<unsigned long>(camera.requests.load()), static_cast<unsigned long>(camera.completions.load()),
                static_cast<unsigned long>(camera.errors.load()));
            return PXA_STATUS_TIMED_OUT;
        }
    }
    // Native 1080p stays DMA-to-DMA: PPA and JPEG read CSI storage without
    // a CPU walk/invalidation of its full 4 MiB image.
    const auto error = camera.ppa && !camera.ppa_failed ? ESP_OK : esp_cache_msync(
        const_cast<uint16_t*>(*output), camera.stride, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    if (error != ESP_OK) {
        ReleaseFrame();
        return Error("capture cache", error);
    }
    camera.wait_us += esp_timer_get_time() - begin;
    return PXA_STATUS_OK;
}
void* AllocateImageResource(size_t bytes) {
    return pxa_memory_allocate(pxa_esp_device_resource_allocator(PXA_MEMORY_EXTERNAL, PXA_MEMORY_FRAME), bytes);
}
void ReleaseImageResource(void* pointer) { pxa_memory_release(pointer); }
// Both contexts outlive every immutable image, including retained task previews.
const espp4_a::CameraImageAllocator kImageAllocators[] = {
    {0, AllocateImageResource, ReleaseImageResource},
    {PXA_ASSET_IMAGE_ALIGNMENT, AllocateImageResource, ReleaseImageResource},
};
bool PpaImage(const uint16_t* source, void* output, size_t capacity, unsigned width, unsigned height) {
    if (!camera.ppa || camera.ppa_failed) return false;
    ppa_srm_oper_config_t scale{};
    scale.in.buffer = source; scale.in.pic_w = scale.in.block_w = kSensorWidth;
    scale.in.pic_h = scale.in.block_h = kSensorHeight;
    scale.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    scale.out.buffer = output; scale.out.buffer_size = capacity;
    scale.out.pic_w = width; scale.out.pic_h = height;
    scale.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    scale.rotation_angle = camera.portrait ? PPA_SRM_ROTATION_ANGLE_270 : PPA_SRM_ROTATION_ANGLE_0;
    scale.scale_x = float(camera.portrait ? height : width) / kSensorWidth;
    // Both axes use the same exact 1/16 scale; the shorter side rounds down.
    scale.scale_y = scale.scale_x;
    scale.mode = PPA_TRANS_MODE_BLOCKING;
    const auto error = ppa_do_scale_rotate_mirror(camera.ppa, &scale);
    if (error == ESP_OK) return true;
    camera.ppa_failed = true;
    ESP_LOGW(kTag, "PPA image unavailable: %s; using CPU transform", esp_err_to_name(error));
    return false;
}
#if PXA_ESPP4_CAMERA_DMA_IMAGE_SELFTEST
#include "espp4_a_camera_dma_image_selftest.inc"
#endif
pxa_status_t AllocatePreview(unsigned width, unsigned height, bool use_ppa, pxa_raster_asset_t** output,
                             uint8_t*& bytes, bool& direct_preview) {
    pxa_asset_info_t info{};
    info.kind = PXA_ASSET_IMAGE; info.encoding = PXA_ASSET_ENCODING_RGB565; info.format_version = 1;
    info.payload_offset = PXA_ASSET_FILE_HEADER_BYTES; info.width = width; info.height = height;
    info.decoded_bytes = width * height * 2; info.stored_bytes = info.decoded_bytes + PXA_ASSET_FILE_HEADER_BYTES;
    auto create_image = [&] {
        return pxa_asset_object_create(&info, espp4_a::CameraImageAllocate, espp4_a::CameraImageRelease,
            const_cast<espp4_a::CameraImageAllocator*>(&kImageAllocators[camera.preview_allocation_offset]), output, &bytes);
    };
    auto result = create_image();
    if (result != PXA_STATUS_OK) return result;
    direct_preview = use_ppa && espp4_a::CameraImageDmaReady(bytes, info.decoded_bytes, camera.cache_alignment);
    if (use_ppa && !direct_preview && espp4_a::CameraImageDmaSize(info.decoded_bytes, camera.cache_alignment)) {
        // The public 64-byte payload alignment has only two classes modulo128.
        // Discover the opaque object's class once; do not depend on its layout.
        pxa_raster_asset_release(*output); *output = nullptr; bytes = nullptr;
        camera.preview_allocation_offset ^= 1u;
        result = create_image();
        if (result != PXA_STATUS_OK) return result;
        direct_preview = espp4_a::CameraImageDmaReady(bytes, info.decoded_bytes, camera.cache_alignment);
    }
    return PXA_STATUS_OK;
}
uint8_t* PreviewScratch() {
    if (!camera.preview_dma) {
        const auto bytes = (espp4_a::kCameraPpaPreviewBytes + camera.cache_alignment - 1) &
                           ~(camera.cache_alignment - 1);
        camera.preview_dma = static_cast<uint8_t*>(heap_caps_aligned_alloc(
            camera.cache_alignment, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    return camera.preview_dma;
}
pxa_status_t MakePreview(const uint16_t* source, pxa_raster_asset_t** output) {
    const int64_t begin = esp_timer_get_time();
    const bool dma_source = camera.ppa && !camera.ppa_failed;
    const unsigned small_width =
        (camera.portrait ? espp4_a::kCameraPreviewWidth * camera.width / camera.height : espp4_a::kCameraPreviewWidth);
    const unsigned small_height =
        (camera.portrait ? espp4_a::kCameraPreviewWidth : camera.height * small_width / camera.width);
    auto width = dma_source ? (camera.portrait ? espp4_a::kCameraPpaPreviewHeight : espp4_a::kCameraPpaPreviewWidth) : small_width;
    auto height = dma_source ? (camera.portrait ? espp4_a::kCameraPpaPreviewWidth : espp4_a::kCameraPpaPreviewHeight) : small_height;
    uint8_t* bytes = nullptr;
    bool direct_preview = false;
    auto result = AllocatePreview(width, height, dma_source, output, bytes, direct_preview);
    const bool staging_unavailable = dma_source && result == PXA_STATUS_OK && !direct_preview && !PreviewScratch();
    bool use_ppa = dma_source;
    if (dma_source && (result == PXA_STATUS_RESOURCE_LIMIT || staging_unavailable)) {
        pxa_raster_asset_release(*output); *output = nullptr;
        bytes = nullptr;
        use_ppa = false;
        width = small_width; height = small_height;
        result = AllocatePreview(width, height, false, output, bytes, direct_preview);
    }
    if (result != PXA_STATUS_OK) return result;
    auto* pixels = reinterpret_cast<uint16_t*>(bytes);
    // Native profiles use a fixed 7/16-size PPA preview; CPU fallback
    // samples CSI directly. Neither creates a full-resolution CPU copy.
    camera.preview_intermediate_copies = 0;
    void* const preview_target = direct_preview ? static_cast<void*>(pixels) : camera.preview_dma;
    const size_t preview_capacity = direct_preview ? size_t(width) * height * 2 : espp4_a::kCameraPpaPreviewBytes;
    if (use_ppa && PpaImage(source, preview_target, preview_capacity, width, height)) {
        const auto error = esp_cache_msync(preview_target,
            preview_capacity, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        if (error != ESP_OK) {
            pxa_raster_asset_release(*output); *output = nullptr;
            return Error("PPA preview", error);
        }
        // PPA completes before the image is published. Retained Core images are
        // never reused as DMA targets; unusual alignments keep the copy path.
        if (!direct_preview) {
            std::memcpy(pixels, camera.preview_dma, width * height * 2);
            camera.preview_intermediate_copies = 1;
        }
    } else {
        if (dma_source) { // The DMA-to-DMA path has not invalidated the CPU cache.
            const auto error = esp_cache_msync(const_cast<uint16_t*>(source), camera.stride, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
            if (error != ESP_OK) { pxa_raster_asset_release(*output); *output=nullptr; return Error("preview cache", error); }
        }
        espp4_a::CameraResizeOriented(source + camera.crop_x, camera.crop_width, kSensorHeight, kSensorWidth,
            pixels, width, height, !camera.portrait && width == camera.width ? camera.columns : nullptr, camera.portrait);
    }
    if (camera.frames % 4 == 0) UpdateControls(pixels, width, height);
    pxa_raster_asset_finish_loading(*output);
    ++camera.frames; ++camera.previews;
    camera.sample_us += esp_timer_get_time() - begin;
    if (camera.previews % 120 == 0)
        ESP_LOGI(kTag, "pipeline: preview=%u capture=%u wait_avg_us=%llu sample_avg_us=%llu encode_avg_us=%llu extent=%ux%u preview_ppa=%u preview_intermediate_copies=%u jpeg_copies=0 stale_drops=%u csi_done=%lu errors=0x%lx",
            camera.previews, camera.captures, camera.wait_us / camera.previews,
            camera.sample_us / camera.previews, camera.captures ? camera.encode_us / camera.captures : 0, width, height,
            camera.ppa && !camera.ppa_failed, camera.preview_intermediate_copies,
            camera.stale_drops, static_cast<unsigned long>(camera.completions.load()), static_cast<unsigned long>(camera.errors.load()));
    return PXA_STATUS_OK;
}
// Espressif requests contiguous SRAM for codec reference and deblocking
// pixels. The P4 video DMA can also address unencrypted PSRAM. Keep its DMA
// descriptors and small control allocations in SRAM.
std::atomic<TaskHandle_t> h264_open_task{nullptr};
bool CanUseH264Psram(uint32_t n, uint32_t bytes, uint32_t caps) {
    return caps == ESP_H264_MEM_INTERNAL_DMA && n == 1 && bytes >= 4096 &&
        h264_open_task.load(std::memory_order_relaxed) == xTaskGetCurrentTaskHandle();
}
struct VideoPreview {
    uint8_t* pixels = nullptr;
    bool direct = false;
};
bool StartVideoPreview(pxa_raster_asset_t** image, VideoPreview& preview) {
    const unsigned width = camera.width / 2, height = camera.height / 2;
    if (AllocatePreview(width, height, true, image, preview.pixels, preview.direct) != PXA_STATUS_OK)
        return false;
    if (!preview.direct && !PreviewScratch()) {
        pxa_raster_asset_release(*image); *image = nullptr;
        camera.video_preview_failed = true;
        return false;
    }
    ppa_srm_oper_config_t transform{};
    transform.in.buffer = camera.h264_input;
    transform.in.pic_w = transform.in.block_w = camera.width;
    transform.in.pic_h = transform.in.block_h = camera.height;
    transform.in.srm_cm = PPA_SRM_COLOR_MODE_YUV420;
    transform.in.yuv_range = PPA_COLOR_RANGE_LIMIT;
    transform.in.yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601;
    transform.out.buffer = preview.direct ? preview.pixels : camera.preview_dma;
    transform.out.buffer_size = width * height * 2;
    transform.out.pic_w = width; transform.out.pic_h = height;
    transform.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    transform.scale_x = transform.scale_y = 0.5f;
    transform.mode = PPA_TRANS_MODE_NON_BLOCKING;
    transform.user_data = camera.preview_done;
    const auto status = ppa_do_scale_rotate_mirror(camera.ppa, &transform);
    if (status == ESP_OK) return true;
    pxa_raster_asset_release(*image); *image = nullptr;
    camera.video_preview_failed = true;
    ESP_LOGW(kTag, "PPA video preview unavailable: %s; using CSI preview", esp_err_to_name(status));
    return false;
}
void FinishVideoPreview(pxa_raster_asset_t** image, const VideoPreview& preview) {
    // The PPA and H.264 engine both read the same immutable YUV buffer.
    // Do not reuse it until both consumers have completed.
    xSemaphoreTake(camera.preview_done, portMAX_DELAY);
    const unsigned width = camera.width / 2, height = camera.height / 2;
    const size_t bytes = size_t(width) * height * 2;
    auto* target = preview.direct ? preview.pixels : camera.preview_dma;
    const auto error = esp_cache_msync(target, bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    if (error != ESP_OK) {
        pxa_raster_asset_release(*image); *image = nullptr;
        (void)Error("PPA video preview cache", error);
        return;
    }
    if (!preview.direct) std::memcpy(preview.pixels, target, bytes);
    if (camera.frames % 4 == 0) UpdateControls(reinterpret_cast<const uint16_t*>(preview.pixels), width, height);
    ++camera.frames;
    pxa_raster_asset_finish_loading(*image);
}
pxa_status_t CaptureH264(const uint16_t* source, uint8_t* output, size_t capacity, size_t* size,
                         pxa_raster_asset_t** preview) {
    const uint32_t raw_bytes = camera.width * camera.height * 3 / 2;
    if (!camera.h264) {
        esp_h264_enc_cfg_hw_t config{};
        config.pic_type = ESP_H264_RAW_FMT_O_UYY_E_VYY;
        config.gop = config.fps = 25;
        config.res = {uint16_t(camera.width), uint16_t(camera.height)};
        config.rc = {2000000, 22, 42};
        camera.h264_input = static_cast<uint8_t*>(heap_caps_aligned_alloc(
            camera.cache_alignment, raw_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!camera.h264_input) return PXA_STATUS_RESOURCE_LIMIT;
        h264_open_task.store(xTaskGetCurrentTaskHandle(), std::memory_order_relaxed);
        auto result = esp_h264_enc_hw_new(&config, &camera.h264);
        h264_open_task.store(nullptr, std::memory_order_relaxed);
        if (result == ESP_H264_ERR_OK) result = esp_h264_enc_open(camera.h264);
        if (result != ESP_H264_ERR_OK) {
            ESP_LOGW(kTag, "H264 open: %d", int(result));
            return result == ESP_H264_ERR_MEM ? PXA_STATUS_RESOURCE_LIMIT : PXA_STATUS_IO_ERROR;
        }
    }
    // PPA scales and rotates CSI pixels directly into the encoder's packed
    // YUV420 format. 11/16 of the centered crop rounds down to 1280x720.
    constexpr unsigned crop_width = 1862, crop_height = 1048;
    ppa_srm_oper_config_t transform{};
    transform.in.buffer = source;
    transform.in.pic_w = kSensorWidth; transform.in.pic_h = kSensorHeight;
    transform.in.block_w = crop_width; transform.in.block_h = crop_height;
    transform.in.block_offset_x = (kSensorWidth - crop_width) / 2;
    transform.in.block_offset_y = (kSensorHeight - crop_height) / 2;
    transform.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    transform.out.buffer = camera.h264_input; transform.out.buffer_size = raw_bytes;
    transform.out.pic_w = camera.width; transform.out.pic_h = camera.height;
    transform.out.srm_cm = PPA_SRM_COLOR_MODE_YUV420;
    transform.out.yuv_range = PPA_COLOR_RANGE_LIMIT;
    transform.out.yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601;
    transform.rotation_angle = camera.portrait ? PPA_SRM_ROTATION_ANGLE_270 : PPA_SRM_ROTATION_ANGLE_0;
    transform.scale_x = transform.scale_y = 11.0f / 16.0f;
    transform.mode = PPA_TRANS_MODE_BLOCKING;
    const int64_t transform_start = esp_timer_get_time();
    if (const auto status = ppa_do_scale_rotate_mirror(camera.ppa, &transform); status != ESP_OK)
        return Error("PPA H264 input", status);
    // PPA writes RAM. Discard stale CPU lines before the encoder's DMA
    // synchronization helper can write back the input cache.
    if (const auto status = esp_cache_msync(camera.h264_input, raw_bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        status != ESP_OK) return Error("H264 input cache", status);
    const int64_t transform_us = esp_timer_get_time() - transform_start;
    // Only the fallback preview still reads CSI. Release it before allocating
    // the normal preview so the next frame can finish during encode.
    const bool fallback_preview = preview && camera.video_preview_failed;
    if (fallback_preview) (void)MakePreview(source, preview);
    ReleaseFrame();
    VideoPreview preview_target;
    const bool preview_in_flight = preview && !fallback_preview && StartVideoPreview(preview, preview_target);
    esp_h264_enc_in_frame_t input{{camera.h264_input, raw_bytes}, camera.captures * 40};
    esp_h264_enc_out_frame_t encoded{};
    encoded.raw_data = {output, uint32_t(capacity)};
    const int64_t begin = esp_timer_get_time();
    const auto status = esp_h264_enc_process(camera.h264, &input, &encoded);
    const int64_t hardware_us = esp_timer_get_time() - begin;
    camera.encode_us += hardware_us;
    const int64_t preview_start = esp_timer_get_time();
    if (preview_in_flight) FinishVideoPreview(preview, preview_target);
    if (++camera.captures % 30 == 1)
        ESP_LOGI(kTag, "H264 capture: %ux%u bytes=%lu ppa_us=%lld hardware_us=%lld preview_tail_us=%lld",
                 camera.width, camera.height, static_cast<unsigned long>(encoded.length), transform_us,
                 hardware_us, esp_timer_get_time() - preview_start);
    if (status != ESP_H264_ERR_OK || !encoded.length || encoded.length > capacity) {
        ESP_LOGW(kTag, "H264 encode: %d, output=%lu", int(status), static_cast<unsigned long>(encoded.length));
        return status == ESP_H264_ERR_OVERFLOW ? PXA_STATUS_LIMIT_EXCEEDED : PXA_STATUS_IO_ERROR;
    }
    *size = encoded.length;
    return PXA_STATUS_OK;
}
pxa_status_t CaptureVideo(void*, uint8_t* output, size_t capacity, size_t* size, uint64_t* capture_us,
                          pxa_raster_asset_t** preview) {
    const uint16_t* source = nullptr;
    auto status = AcquireFrame(&source);
    if (status != PXA_STATUS_OK) return status;
    const auto now = uint64_t(esp_timer_get_time());
    *capture_us = now - uint32_t(uint32_t(now) - camera.acquired_us);
    status = CaptureH264(source, output, capacity, size, preview);
    if (status != PXA_STATUS_OK) ReleaseFrame();
    return status;
}
pxa_status_t Capture(void*, uint8_t* output, size_t capacity, size_t* size) {
    if (!output || !size || !camera.started) return PXA_STATUS_INVALID_ARGUMENT;
    if (camera.h264_mode) {
        uint64_t capture_us = 0;
        return CaptureVideo(nullptr, output, capacity, size, &capture_us, nullptr);
    }
    *size = 0;
    if (camera.scaled_stride && !camera.scaled) {
        constexpr auto caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        // Give the full-resolution shot priority over an optional preview copy.
        heap_caps_free(camera.preview_dma); camera.preview_dma = nullptr;
        camera.scaled = static_cast<uint8_t*>(heap_caps_aligned_alloc(camera.cache_alignment, camera.scaled_stride, caps));
        if (!camera.scaled) {
            ESP_LOGW(kTag, "JPEG transform unavailable: bytes=%u largest=%u",
                unsigned(camera.scaled_stride), unsigned(heap_caps_get_largest_free_block(caps)));
            return PXA_STATUS_RESOURCE_LIMIT;
        }
    }
    if (!camera.encoder) {
        jpeg_encode_engine_cfg_t cfg{}; cfg.timeout_ms = 500;
        const auto error = jpeg_new_encoder_engine(&cfg, &camera.encoder);
        if (error != ESP_OK) return Error("JPEG create", error);
    }
    pxa_raster_asset_release(camera.pending_preview); camera.pending_preview = nullptr;
    const uint16_t* source = nullptr;
    auto status = AcquireFrame(&source);
    if (status != PXA_STATUS_OK) return status;
    const auto* input = reinterpret_cast<const uint8_t*>(source);
    const bool native = camera.width == kSensorWidth && camera.height == kSensorHeight;
    const bool shared_preview = (camera.portrait ? camera.height : camera.width) == espp4_a::kCameraPreviewWidth;
    if (shared_preview) {
        const auto preview_status = MakePreview(source, &camera.pending_preview);
        if (preview_status != PXA_STATUS_OK) {
            ReleaseFrame();
            return preview_status;
        }
        // One immutable Core image feeds both the display and JPEG input DMA.
        // Input DMA accepts the Core image's 64-byte alignment; only JPEG's
        // output bitstream requires the separate 128-byte-aligned buffer.
        pxa_asset_object_view_t view{};
        pxa_asset_object_view(camera.pending_preview, &view);
        input = view.data;
    }
    bool dma_input = native;
    if (camera.scaled_stride) {
        dma_input = PpaImage(source, camera.scaled, camera.scaled_stride, camera.width, camera.height);
        if (!dma_input) {
            if (camera.ppa) {
                const auto error = esp_cache_msync(const_cast<uint16_t*>(source), camera.stride, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
                if (error != ESP_OK) { ReleaseFrame(); return Error("rotation cache", error); }
            }
            espp4_a::CameraResizeOriented(source + camera.crop_x, camera.crop_width, kSensorHeight, kSensorWidth,
                reinterpret_cast<uint16_t*>(camera.scaled), camera.width, camera.height, camera.columns, camera.portrait);
        }
        input = camera.scaled;
    }
    if (!native) ReleaseFrame();
    jpeg_encode_cfg_t config{};
    config.width = camera.width; config.height = camera.height; config.src_type = JPEG_ENCODE_IN_FORMAT_RGB565;
    config.sub_sample = JPEG_DOWN_SAMPLING_YUV422; config.image_quality = camera.quality;
    uint32_t encoded = 0;
    const int64_t begin = esp_timer_get_time();
    const auto error = jpeg_encoder_process(camera.encoder, &config, input, camera.width * camera.height * 2,
        output, std::min(capacity, camera.jpeg_capacity), &encoded);
    camera.encode_us += esp_timer_get_time() - begin; ++camera.captures;
    if (camera.captures % 30 == 1)
        ESP_LOGI(kTag, "capture: %ux%u jpeg=%lu input=%s encode_us=%lld",
            camera.width, camera.height, static_cast<unsigned long>(encoded),
            native ? "CSI" : shared_preview ? "Core-preview" : "scaled", esp_timer_get_time() - begin);
    if (error != ESP_OK) status = Error("JPEG encode", error);
    else if (!encoded || encoded > capacity) status = PXA_STATUS_LIMIT_EXCEEDED;
    else {
        *size = encoded;
    }
    // Capture-only clients still need exposure and white balance. Sample the
    // existing encoder input when recent live previews have not supplied them.
    if (!shared_preview && esp_timer_get_time() - camera.last_meter_us >= 320000) {
        if (!dma_input || esp_cache_msync(const_cast<uint8_t*>(input), native ? camera.stride : camera.scaled_stride,
                ESP_CACHE_MSYNC_FLAG_DIR_M2C) == ESP_OK)
            UpdateControls(reinterpret_cast<const uint16_t*>(input), camera.width, camera.height);
    }
    if (native) ReleaseFrame();
    return status;
}
pxa_status_t Preview(void*, pxa_raster_asset_t** output) {
    if (!output) return PXA_STATUS_INVALID_ARGUMENT;
    *output = nullptr;
    if (camera.pending_preview) {
        *output = camera.pending_preview; camera.pending_preview = nullptr;
        return PXA_STATUS_OK;
    }
    const uint16_t* source = nullptr;
    auto status = AcquireFrame(&source);
    if (status != PXA_STATUS_OK) return status;
    status = MakePreview(source, output);
    ReleaseFrame();
    return status;
}
}
bool Espp4AInitializeCamera() {
    const PxaBoardVisionDriver driver{nullptr, true, false, Prepare, Capture, Finish,
        kProfiles, sizeof(kProfiles) / sizeof(kProfiles[0]), PrepareProfile, Preview, PxaBoardVisionPreviewJpeg,
        CaptureVideo};
    return pxa_board_vision_port_initialize(&driver);
}

extern "C" void* __real_esp_h264_aligned_malloc(uint32_t, uint32_t, uint32_t, uint32_t*, uint32_t);
extern "C" void* __real_esp_h264_aligned_calloc(uint32_t, uint32_t, uint32_t, uint32_t*, uint32_t);

extern "C" void* __wrap_esp_h264_aligned_malloc(uint32_t alignment, uint32_t n, uint32_t bytes,
                                               uint32_t* allocated, uint32_t caps) {
    void* result = __real_esp_h264_aligned_malloc(alignment,n,bytes,allocated,caps);
    if (!result && CanUseH264Psram(n,bytes,caps))
        result = __real_esp_h264_aligned_malloc(alignment,n,bytes,allocated,ESP_H264_MEM_SPIRAM);
    return result;
}

extern "C" void* __wrap_esp_h264_aligned_calloc(uint32_t alignment, uint32_t n, uint32_t bytes,
                                               uint32_t* allocated, uint32_t caps) {
    void* result = __real_esp_h264_aligned_calloc(alignment,n,bytes,allocated,caps);
    if (!result && CanUseH264Psram(n,bytes,caps))
        result = __real_esp_h264_aligned_calloc(alignment,n,bytes,allocated,ESP_H264_MEM_SPIRAM);
    return result;
}

// SPDX-License-Identifier: Apache-2.0
#include "espp4_a_images.h"
#include <lvgl.h>
#include <lvgl_private.h>
#include <src/image/lv_image_decoder_private.h>
#include <esp_jpeg_dec.h>
#include <esp_heap_caps.h>
#include <pxa/image/codecs.h>
#include <algorithm>
#include <mutex>

namespace espp4_a {
namespace {
// The camera keeps its encoder for a session. Debug snapshots can borrow
// the same hardware between sessions, never while the camera is recording.
std::mutex encoder_lock;
bool camera_owns_encoder = false;
}  // namespace

esp_err_t OpenCameraEncoder(jpeg_encoder_handle_t* encoder) {
    std::lock_guard guard(encoder_lock);
    if (camera_owns_encoder) return ESP_ERR_INVALID_STATE;
    jpeg_encode_engine_cfg_t config{};
    config.timeout_ms = 500;
    const auto status = jpeg_new_encoder_engine(&config, encoder);
    camera_owns_encoder = status == ESP_OK;
    return status;
}

void CloseCameraEncoder(jpeg_encoder_handle_t encoder) {
    std::lock_guard guard(encoder_lock);
    (void)jpeg_del_encoder_engine(encoder);
    camera_owns_encoder = false;
}

uint8_t* TryEncodeScreenshot(const uint16_t* pixels, uint32_t width, uint32_t height,
                             uint8_t quality, size_t* size) {
    if (!pixels || !size || !width || !height ||
        static_cast<uint64_t>(width) * height > UINT32_MAX / sizeof(uint16_t)) return nullptr;
    std::unique_lock guard(encoder_lock, std::try_to_lock);
    if (!guard || camera_owns_encoder) return nullptr;
    // Input is the completed, tightly packed RGB565 snapshot owned by PXADB.
    // Ask IDF for a cache-line-aligned DMA output, released after transmission.
    const uint32_t bytes = width * height * sizeof(uint16_t);
    jpeg_encode_memory_alloc_cfg_t memory{};
    memory.buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER;
    size_t capacity = 0;
    auto* output = static_cast<uint8_t*>(jpeg_alloc_encoder_mem(bytes, &memory, &capacity));
    if (!output) return nullptr;
    jpeg_encode_engine_cfg_t engine{};
    engine.timeout_ms = 250;
    jpeg_encoder_handle_t encoder = nullptr;
    if (jpeg_new_encoder_engine(&engine, &encoder) == ESP_OK) {
        jpeg_encode_cfg_t config{};
        config.width = width;
        config.height = height;
        config.src_type = JPEG_ENCODE_IN_FORMAT_RGB565;
        config.sub_sample = JPEG_DOWN_SAMPLING_YUV420;
        config.image_quality = quality;
        uint32_t encoded = 0;
        const auto status = jpeg_encoder_process(encoder, &config,
            reinterpret_cast<const uint8_t*>(pixels), bytes, output, capacity, &encoded);
        (void)jpeg_del_encoder_engine(encoder);
        if (status == ESP_OK && encoded && encoded <= capacity) {
            *size = encoded;
            return output;
        }
    }
    heap_caps_free(output);
    return nullptr;
}
}  // namespace espp4_a

namespace {
lv_result_t JpegInfo(lv_image_decoder_t* decoder, lv_image_decoder_dsc_t* session,
                    lv_image_header_t* header) {
    // Core supplies an in-memory, bounded JPEG. Split images and other formats
    // continue through the native decoder with their area callback unchanged.
    if (session->src_type != LV_IMAGE_SRC_VARIABLE || !session->src)
        return LV_RESULT_INVALID;
    const auto* image = static_cast<const lv_image_dsc_t*>(session->src);
    if (!image->data || image->data_size < 3 || image->data[0] != 0xff ||
        image->data[1] != 0xd8 || image->data[2] != 0xff) return LV_RESULT_INVALID;
    auto* native = static_cast<lv_image_decoder_t*>(decoder->user_data);
    const auto result = native->info_cb(native, session, header);
    if (result != LV_RESULT_OK) return result;
    unsigned w = header->w, h = header->h;
    if (image->header.flags & LV_IMAGE_FLAGS_USER8) {
        // PXA already bounded these dimensions by the caller's pixel budget.
        w = std::min(w, unsigned(image->header.w));
        h = std::min(h, unsigned(image->header.h));
    } else if (w > 640 || h > 640) {
        const unsigned longest = std::max(w, h);
        w = w * 512 / longest;
        h = h * 512 / longest;
    }
    if ((w != header->w || h != header->h) && header->w >= 8 && header->h >= 8) {
        // The scaled JPEG output must have multiples of eight on both axes.
        header->w = std::max(8u, w & ~7u);
        header->h = std::max(8u, h & ~7u);
        header->cf = LV_COLOR_FORMAT_RGB565;
        header->stride = header->w * 2;
    }
    return result;
}
lv_result_t JpegOpen(lv_image_decoder_t* decoder, lv_image_decoder_dsc_t* session) {
    auto* native = static_cast<lv_image_decoder_t*>(decoder->user_data);
    lv_image_header_t original{};
    if (native->info_cb(native, session, &original) != LV_RESULT_OK) return LV_RESULT_INVALID;
    if (session->header.w == original.w && session->header.h == original.h)
        return native->open_cb(native, session);
    const auto* image = static_cast<const lv_image_dsc_t*>(session->src);
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    config.scale.width = session->header.w; config.scale.height = session->header.h;
    jpeg_dec_handle_t jpeg = nullptr;
    if (jpeg_dec_open(&config, &jpeg) != JPEG_ERR_OK || !jpeg) return LV_RESULT_INVALID;
    jpeg_dec_io_t io{};
    io.inbuf = const_cast<uint8_t*>(image->data); io.inbuf_len = image->data_size;
    jpeg_dec_header_info_t info{};
    int output_bytes = 0;
    auto result = LV_RESULT_INVALID;
    lv_draw_buf_t* buffer = nullptr;
    if (jpeg_dec_parse_header(jpeg, &io, &info) == JPEG_ERR_OK &&
        jpeg_dec_get_outbuf_len(jpeg, &output_bytes) == JPEG_ERR_OK && output_bytes > 0 &&
        unsigned(output_bytes) <= session->header.w * session->header.h * 2) {
        buffer = lv_draw_buf_create_ex(&LV_GLOBAL_DEFAULT()->image_cache_draw_buf_handlers, session->header.w,
            session->header.h, LV_COLOR_FORMAT_RGB565, LV_STRIDE_AUTO);
        if (buffer && (reinterpret_cast<uintptr_t>(buffer->data) & 15) == 0 &&
            unsigned(output_bytes) <= buffer->data_size) {
            io.outbuf = buffer->data;
            if (jpeg_dec_process(jpeg, &io) == JPEG_ERR_OK) {
                session->decoded = buffer; buffer = nullptr; result = LV_RESULT_OK;
            }
        }
    }
    if (buffer) lv_draw_buf_destroy_user(&LV_GLOBAL_DEFAULT()->image_cache_draw_buf_handlers, buffer);
    jpeg_dec_close(jpeg);
    return result;
}
}

bool Espp4AInitializeJpegImages(esp_lv_decoder_handle_t native_decoder) {
    auto* native = static_cast<lv_image_decoder_t*>(native_decoder);
    if (!native || !native->info_cb || !native->open_cb || !native->close_cb) return false;
    auto* jpeg = lv_image_decoder_create();
    if (!jpeg) return false;
    jpeg->name = "espp4_jpeg";
    jpeg->user_data = native;
    lv_image_decoder_set_info_cb(jpeg, JpegInfo);
    lv_image_decoder_set_open_cb(jpeg, JpegOpen);
    lv_image_decoder_set_close_cb(jpeg, native->close_cb);
    pxa_lvgl_image_enable_jpeg_target_size();
    // esp_lv_decoder decodes ordinary JPEGs into one complete draw buffer.
    // Its area callback only handles split formats. Expose the full-buffer
    // contract to Core while retaining the supplier's decoder and allocation
    // handlers, including the existing memory-budget hooks.
    return true;
}

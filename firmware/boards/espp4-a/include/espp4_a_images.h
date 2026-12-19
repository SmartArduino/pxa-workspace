// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <driver/jpeg_encode.h>
#include <esp_lv_decoder.h>
bool Espp4AInitializeJpegImages(esp_lv_decoder_handle_t native_decoder);

namespace espp4_a {
esp_err_t OpenCameraEncoder(jpeg_encoder_handle_t* encoder);
void CloseCameraEncoder(jpeg_encoder_handle_t encoder);
uint8_t* TryEncodeScreenshot(const uint16_t* pixels, uint32_t width, uint32_t height,
                             uint8_t quality, size_t* size);
}  // namespace espp4_a

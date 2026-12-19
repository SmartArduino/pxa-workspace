#pragma once

#include <cstddef>
#include <cstdint>

#include <esp_err.h>

#include "capture_bands.h"

namespace pxadb {

enum class TestControlKey : uint8_t {
    kBack,
    kHome,
    kVolumeUp,
    kVolumeDown,
};

struct TestControlCaptureInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride_bytes = 0;
    uint64_t frame_id = 0;
    uint64_t completed_timestamp_us = 0;
    const char* source = "unknown";
};

using TestControlTakeoverCallback = void (*)(void* callback_context);
using PowerOffCallback = bool (*)(void* context);
struct TestControlInputState {
    uint32_t physical_buttons = 0;
    uint8_t physical_active = 0;
};

// Product adapter for logical input injection and final visible-frame capture.
// Configure it before Start()/StartAutostart(); the service copies this table.
struct TestControlAdapter {
    uint16_t struct_size = sizeof(TestControlAdapter);
    uint8_t max_pointers = 1;
    void* context = nullptr;
    uint16_t width = 0;
    uint16_t height = 0;
    bool (*route_pointer_down)(void* context) = nullptr;
    bool (*inject_pointer)(void* context, uint8_t pointer_id, uint16_t x, uint16_t y,
                           bool pressed) = nullptr;
    bool (*cancel_pointer)(void* context, uint8_t pointer_id) = nullptr;
    bool (*route_key)(void* context, TestControlKey key) = nullptr;
    bool (*capture_rgb565)(void* context, uint16_t* pixels,
                           size_t pixel_count, bool after_present,
                           TestControlCaptureInfo* info) = nullptr;
    void (*set_input_takeover_callback)(
        void* context, TestControlTakeoverCallback callback,
        void* callback_context) = nullptr;
    /* Optional actual completed-content FPS x10; diagnostic refreshes must
     * not count. A null callback means this metric is unavailable. */
    uint32_t (*presentation_fps_x10)(void* context) = nullptr;
    // Optional full controller-state injection. CANCEL/session close and any
    // physical input revoke this test state through cancel_controller.
    bool (*inject_controller)(void* context, uint8_t controller, bool connected,
                              uint32_t buttons) = nullptr;
    void (*cancel_controller)(void* context) = nullptr;
    // Optional lossless e-paper capture, avoiding a full RGB565 staging frame.
    // Output is (uint8 run 1..255, uint8 packed gray4), low nibble first.
    bool (*capture_gray4_rle)(void* context, uint8_t* bytes, size_t capacity,
                              size_t* byte_count, bool after_present,
                              TestControlCaptureInfo* info) = nullptr;
    // Optional read-only diagnostic. It never releases or overrides physical
    // input; physical_buttons uses the board's own switch bit assignment.
    bool (*physical_input_state)(void* context, TestControlInputState* output) = nullptr;
    // Atomic logical viewport query, including live display rotation.
    void (*display_size)(void* context, uint16_t* width, uint16_t* height) = nullptr;
    bool (*capture_rgb565_bands)(void* context, const Rgb565Bands& bands,
                                 bool after_present, TestControlCaptureInfo* info) = nullptr;
    // Optional synchronous acceleration after releasing the display lock.
    // Input is an immutable logical RGB565 snapshot. Return a heap_caps_free
    // compatible JPEG and its length, or null to use the software encoder.
    uint8_t* (*try_encode_jpeg)(void* context, const uint16_t* pixels,
                               const TestControlCaptureInfo& info, uint8_t quality,
                               size_t* encoded_size) = nullptr;
};

esp_err_t ConfigureTestControl(const TestControlAdapter* adapter);

// Optional board-owned soft power-off control. Boards without a controllable
// power latch leave this unconfigured and PXADB reports power-off unsupported.
struct PowerControlAdapter {
    size_t struct_size = sizeof(PowerControlAdapter);
    void* context = nullptr;
    PowerOffCallback power_off = nullptr;
};

esp_err_t ConfigurePowerControl(const PowerControlAdapter* adapter);
// Set before Start when the primary debug port has no system console writers.
void ConfigurePrimaryTransportConsoleSharing(bool shares_console);

// Starts the configured primary transport and optional independent UART
// endpoint. One control task serializes commands; transfer ownership is per
// connection. It never exposes a shell or raw partition access.
esp_err_t Start();

// Starts PXADB from a short-lived retry task without delaying UI startup.
esp_err_t StartAutostart();
void Stop();
bool IsRunning();
bool IsEnabled();
bool SetEnabled(bool enabled);

bool SetLanEnabled(bool enabled);
bool IsLanEnabled();
bool ReadLanEndpoint(char* address, size_t address_size, char* pairing, size_t pairing_size);

}  // namespace pxadb

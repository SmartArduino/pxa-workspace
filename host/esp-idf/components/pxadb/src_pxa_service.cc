#include "pxa/container.h"
#include "pxadb/pxadb_service.h"
#include "pxadb_fs_policy.h"
#include "pxadb_bulk.h"
#include "pxadb_s31_counters.h"
#if PXA_RENDER_PGO_GENERATE
#include "pxadb_pgo.h"
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <inttypes.h>
#include <initializer_list>
#include <sys/stat.h>
#include <string>
#include <unistd.h>

#include "sdkconfig.h"
#if CONFIG_PXA_RENDER_ACCEL_SELF_TEST
#include "pxa_render_accel.h"
#endif

#include "pxadb_jpeg_encode.h"

#if CONFIG_PXADB_ENABLED && (CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32S31 || CONFIG_IDF_TARGET_ESP32P4)

#include "pxadb_transport.h"
#if CONFIG_PXADB_LAN
#include "pxadb_lan.h"
#endif
#include <esp_app_desc.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_littlefs.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_private/log_lock.h>
#include <esp_rom_crc.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <mbedtls/base64.h>
#include <psa/crypto.h>

#if CONFIG_PXADB_TEST_CONTROL
#include "pxadb_input_mailbox.h"
#endif

#if CONFIG_PXA_ENABLED
#include "pxa/pxa_host.h"
#include "pxa/pxa_debug_install.h"
#include "pxa/wire_generated.h"
#include "pxa/device_runtime_info_generated.h"
#include "pxa/pxa_host_interaction.h"
#include "pxa/pxa_container_stream.h"
#include "pxa/pxa_esp_surface.h"
#include "pxa/pxa_esp_storage.h"
#include "pxa/pxa_esp_sensor.h"
#include "pxa/posix/pxa_posix_fs.h"
#include "pxa/version.h"
#include "pxa/wire.h"
#endif

namespace pxadb {
namespace {

constexpr char kTag[] = "Pxadb";
constexpr char kProtocol[] = "PXADB1";
constexpr size_t kMaxCommandLength = 2048;
constexpr size_t kMaxFramePayload = 320;
constexpr size_t kMaxLogFramePayload = kMaxFramePayload + 12;
constexpr size_t kMaxEncodedPayload = 2048;
/* Capture data is a single continuous burst: the host is only reading it, so
 * one frame can carry more than the paced FS window without the interleaved
 * command traffic that loses frames. The META frame still carries a SHA-256,
 * so a rare dropped frame fails loudly instead of writing a corrupt image. */
constexpr size_t kScreenshotChunkSize = 1024;
constexpr size_t kLogQueueDepth = 4;
#ifndef CONFIG_PXADB_LOG_HISTORY_DEPTH
#define CONFIG_PXADB_LOG_HISTORY_DEPTH 16
#endif
constexpr size_t kLogHistoryDepth = CONFIG_PXADB_LOG_HISTORY_DEPTH;
constexpr size_t kLogScratchCount = 2;
constexpr size_t kFsPathLength = pxadb::kFsPathCapacity;
#ifndef CONFIG_PXA_MOUNT_POINT
#define CONFIG_PXA_MOUNT_POINT "/assets"
#endif
#ifndef CONFIG_PXA_STATE_ROOT
#define CONFIG_PXA_STATE_ROOT "pxa-state"
#endif
constexpr char kFsUploadTemporary[] = CONFIG_PXA_MOUNT_POINT "/.pxadb-upload";
constexpr char kPxaMountPoint[] = CONFIG_PXA_MOUNT_POINT;
constexpr char kPxaStateRoot[] = CONFIG_PXA_STATE_ROOT;
constexpr char kPxaInboxRoot[] = CONFIG_PXA_STATE_ROOT "/inbox";
constexpr char kPxaReceivingPrefix[] = CONFIG_PXA_STATE_ROOT "/inbox/.receiving-";
constexpr size_t kFsAbsolutePathLength =
    kFsPathLength + sizeof(kPxaMountPoint) + 1;
constexpr size_t kFsDataChunkSize = 192;
// A paced read window bounds how much data the device sends between two host
// requests. A burst large enough to outrun the host/CH340 buffer silently
// loses frames on a 2 Mbaud link, so the host re-requests from the first
// missing offset. The window is read with one filesystem call and stays below
// the point where a host scheduling hiccup can drop a frame.
constexpr size_t kFsReadWindowChunks = 32;
// Filled by SendFsRead; the PXADB task serializes commands, so one buffer is
// enough and it stays out of the control task's internal stack.
// Task-only staging data; transport drivers retain their internal ISR buffers.
EXT_RAM_BSS_ATTR uint8_t s_fs_read_buffer[kFsDataChunkSize * kFsReadWindowChunks] = {};
// Host-to-device uploads are request/response paced, so a larger FSDATA chunk
// is the main throughput lever on UART links. Device-to-host FSGET frames
// stay at kFsDataChunkSize because they share the 320-byte frame payload.
constexpr size_t kFsUploadChunkSize = 1024;
// A complete encoded batch fits both the 4 KiB UART and USB driver rings.
// This bounds loss even if another task delays us; never assume USB applies
// backpressure (the IDF RX ISR drops bytes when its software ring is full).
constexpr size_t kFsBulkSize = 2 * 1024;
constexpr size_t kFsBulkEncodedSize = kFsBulkSize + kFsBulkSize / 254 + 1;
struct BulkUpload {
    uint8_t* bytes = nullptr;
    size_t used = 0, expected = 0;
    size_t capacity = 0;
    unsigned long sequence = 0;
    uint32_t crc = 0;
    uint64_t last_us = 0;
    bool draining = false;
    bool fast = false;
};
#if CONFIG_PXA_ENABLED
constexpr size_t kPxaPackageListCapacity = 64;
#endif
// Package and file operations access LittleFS. ESP-IDF disables cache during
// Flash operations, so this task's stack must remain in internal SRAM.
constexpr uint32_t kTaskStackSize = CONFIG_PXADB_TASK_STACK_SIZE;
constexpr uint32_t kAutostartTaskStackSize = 3 * 1024;
constexpr uint32_t kSessionIdleTimeoutMs = 30000;
constexpr TickType_t kIoTimeout = pdMS_TO_TICKS(1000);
PowerControlAdapter s_power_control;

bool PowerControlAvailable() {
    return s_power_control.struct_size >= sizeof(PowerControlAdapter) &&
           s_power_control.power_off != nullptr;
}

#if CONFIG_PXADB_TEST_CONTROL
/* Input injection runs LVGL indev reads and their event callbacks on this
 * task's stack, so it needs room for event dispatch and UI work, not just the
 * mailbox loop. A 5 KiB stack overflowed during injected drags and killed the
 * task, which left LVGL locked and froze the UI. */
constexpr uint32_t kInputTaskStackSize = 12 * 1024;
constexpr size_t kInputMailboxCapacity = 16;
constexpr uint16_t kDefaultTapDurationMs = 35;
constexpr uint16_t kInputTimeoutMs = 5000;
constexpr uint8_t kDefaultSwipeSteps = 12;
constexpr uint8_t kMaximumSwipeSteps = 120;
constexpr uint32_t kCaptureMinimumIntervalMs =
    CONFIG_PXADB_CAPTURE_MIN_INTERVAL_MS;
#endif

struct LogRecord {
    uint32_t timestamp_ms;
    char message[kMaxFramePayload];
};

struct LogScratch {
    LogRecord record = {};
    bool claimed = false;
};

struct FileUpload {
#if CONFIG_PXA_ENABLED
    pxa_host_container_stream_t* stream = nullptr;
    uint64_t stream_epoch = 0;
#endif
    FILE* file = nullptr;
    char* io_buffer = nullptr;
    size_t total = 0;
    size_t remaining = 0;
    char destination[kFsAbsolutePathLength] = {};
    char temporary[kFsAbsolutePathLength + 16] = {};
    char expected_sha256[65] = {};
    bool has_expected_sha256 = false;
    bool refresh_pxa_inbox = false;
    bool track_install_progress = false;
};

struct ControlParser {
    char command[kMaxCommandLength];
    uint8_t input[512];
    size_t command_length = 0;
    bool discarding = false;
};

#if CONFIG_PXADB_UART_SECONDARY
constexpr size_t kLocalSessionCount = 2;
#else
constexpr size_t kLocalSessionCount = 1;
#endif
#if CONFIG_PXADB_LAN
constexpr size_t kSessionCount = kLocalSessionCount + 1;
#else
constexpr size_t kSessionCount = kLocalSessionCount;
#endif
constexpr uint8_t kNoSession = UINT8_MAX;
struct Session {
    Transport transport = Transport::kPrimary;
    bool enabled = false;
    ControlParser* parser = nullptr;
    BulkUpload bulk;
    FileUpload upload;
    std::atomic<bool> active{false};
    std::atomic<uint32_t> generation{1};
    std::atomic<uint64_t> last_activity_us{0};
    std::atomic<uint64_t> unlock_expiry_us{0};
    std::atomic<bool> log_subscribed{false};
    std::atomic<uint32_t> dropped_logs{0};
    QueueHandle_t log_queue = nullptr;
    StaticQueue_t log_queue_control = {};
    uint8_t* log_queue_records = nullptr;
    bool package_staging = false;
    bool legacy_receiving = false;
#if CONFIG_PXA_ENABLED
    uint32_t install_ui = 0;
    uint64_t install_bytes = 0;
    uint64_t install_total = 0;
#endif
};
Session s_sessions[kSessionCount];
// Only the single control task selects this context. Async input replies and
// log producers use an explicit endpoint and never read this pointer.
Session* s_current_session = &s_sessions[0];
Session& CurrentSession() { return *s_current_session; }
uint8_t CurrentSessionIndex() { return static_cast<uint8_t>(s_current_session - s_sessions); }
uint8_t s_mutation_owner = kNoSession;

void ResetBulkUpload() {
    free(CurrentSession().bulk.bytes);
    CurrentSession().bulk = {};
}

std::atomic<bool> s_running{false};
std::atomic<bool> s_primary_shares_console{true};
std::atomic<bool> s_task_active{false};
std::atomic<bool> s_autostart_active{false};
std::atomic<bool> s_autostart_cancelled{false};
// Zero while the read-only system tree stays locked. FSUNLOCK arms an expiry
// so a development session can stage factory content under system/.
SemaphoreHandle_t s_tx_mutex = nullptr;
StaticSemaphore_t s_tx_mutex_storage = {};
std::atomic<vprintf_like_t> s_previous_vprintf{nullptr};
bool s_log_hook_installed = false;
std::atomic<unsigned> s_log_writers{0};
portMUX_TYPE s_history_lock = portMUX_INITIALIZER_UNLOCKED;
portMUX_TYPE s_log_scratch_lock = portMUX_INITIALIZER_UNLOCKED;
LogRecord* s_log_history = nullptr;
size_t s_log_history_start = 0;
size_t s_log_history_count = 0;
LogScratch s_log_scratch[kLogScratchCount];
std::atomic<bool> s_package_cleanup_pending{false};
int64_t s_next_package_cleanup_us=0;

const char* DeviceSerial() {
    static char serial[18] = {};
    static bool initialized = false;
    if (!initialized) {
        uint8_t mac[6] = {};
        // P4 has an external radio, so use its eFuse base MAC when no on-chip
        // Wi-Fi MAC is available. This also matches its ROM/native USB serial.
        if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK ||
            esp_efuse_mac_get_default(mac) == ESP_OK) {
            snprintf(serial, sizeof(serial), "%02x:%02x:%02x:%02x:%02x:%02x",
                     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        } else {
            snprintf(serial, sizeof(serial), "unavailable");
        }
        initialized = true;
    }
    return serial;
}

#if CONFIG_PXADB_TEST_CONTROL
InputMailbox<kInputMailboxCapacity> s_input_mailbox;
PointerState s_accepted_pointer;
uint8_t s_input_owner = kNoSession; // Protected by s_input_lock.
std::atomic<bool> s_input_cancel_pending{false};
std::atomic<unsigned> s_input_cancel_callers{0};
portMUX_TYPE s_input_lock = portMUX_INITIALIZER_UNLOCKED;
SemaphoreHandle_t s_input_signal = nullptr;
StaticSemaphore_t s_input_signal_storage = {};
std::atomic<bool> s_input_task_active{false};
std::atomic<uint32_t> s_next_input_event{1};
uint64_t s_last_capture_us = 0;
TestControlAdapter s_test_control;
#endif

#if CONFIG_PXADB_TEST_CONTROL
void TestControlDisplaySize(uint16_t& width, uint16_t& height) {
    width = s_test_control.width;
    height = s_test_control.height;
    if (s_test_control.display_size)
        s_test_control.display_size(s_test_control.context, &width, &height);
}

bool TestControlAvailable() {
    /* Serial and input workers run concurrently. Keep the registered adapter
     * immutable, and read one coherent size pair into each caller's locals. */
    uint16_t width, height;
    TestControlDisplaySize(width, height);
    return s_input_task_active.load() &&
           s_test_control.struct_size >= sizeof(TestControlAdapter) &&
           width != 0 && height != 0 &&
           s_test_control.route_pointer_down != nullptr &&
           s_test_control.inject_pointer != nullptr &&
           s_test_control.cancel_pointer != nullptr &&
           s_test_control.route_key != nullptr &&
           s_test_control.capture_rgb565 != nullptr;
}
#endif

bool WriteAll(Session& session, const void* data, size_t length, uint32_t generation = 0) {
    if (s_tx_mutex != nullptr && xSemaphoreTake(s_tx_mutex, kIoTimeout) != pdTRUE) {
        return false;
    }
    if (generation && (!session.active.load() || session.generation.load() != generation)) {
        if (s_tx_mutex) xSemaphoreGive(s_tx_mutex);
        return false;
    }
    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t offset = 0;
    bool success = true;
    /* The USB Serial/JTAG driver accepts a write only when the complete
     * buffer fits its 512-byte TX ring, so one long frame line is split into
     * pieces that fit and retried while the host drains. UART writes already
     * return partial counts. */
    const int64_t deadline_us = esp_timer_get_time() +
        static_cast<int64_t>(kIoTimeout) * 1000000 / configTICK_RATE_HZ;
    while (offset < length) {
        const size_t piece =
            std::min(TransportWriteChunk(session.transport), length - offset);
        const int written = TransportWrite(session.transport, bytes + offset, piece);
        if (written > 0) {
            offset += static_cast<size_t>(written);
            continue;
        }
        if ((written < 0 && session.transport == Transport::kLan) ||
            esp_timer_get_time() >= deadline_us) {
            success = false;
#if CONFIG_PXADB_LAN
            /* The computer waits for the rest of this frame. It would take
             * the next one for it, so the connection is of no more use. */
            if (session.transport == Transport::kLan) DropLan();
#endif
            break;
        }
        vTaskDelay(1);
    }
    if (success) success = TransportTxDone(session.transport);
    if (s_tx_mutex != nullptr) xSemaphoreGive(s_tx_mutex);
    return success;
}

bool SendFrameTo(Session& session, unsigned long sequence, const char* type, const char* payload,
                 uint32_t generation = 0) {
    const size_t payload_length = payload == nullptr ? 0 : strlen(payload);
    char encoded[kMaxEncodedPayload] = {};
    size_t encoded_length = 0;
    if (payload_length > 0 &&
        mbedtls_base64_encode(reinterpret_cast<unsigned char*>(encoded), sizeof(encoded) - 1,
                              &encoded_length, reinterpret_cast<const unsigned char*>(payload),
                              payload_length) != 0) {
        return false;
    }
    encoded[encoded_length] = '\0';

    char line[kMaxEncodedPayload + 64] = {};
    const int length = snprintf(line, sizeof(line), "\n%s %lu %s %s\n", kProtocol, sequence, type,
                                payload_length == 0 ? "-" : encoded);
    if (length <= 0 || static_cast<size_t>(length) >= sizeof(line)) return false;
    if (session.transport == Transport::kLan ||
        (session.transport == Transport::kPrimary && !s_primary_shares_console.load()))
        return WriteAll(session, line, static_cast<size_t>(length), generation);
    // Newlib vprintf serializes console output with its FILE lock, not the
    // ESP_LOG tag-level mutex. Hold the same locks over every transport chunk,
    // including direct stderr diagnostics, to keep logs outside this frame.
#if CONFIG_LIBC_NEWLIB
    flockfile(stdout);
    flockfile(stderr);
#else
    esp_log_impl_lock();
#endif
    const bool sent = WriteAll(session, line, static_cast<size_t>(length), generation);
#if CONFIG_LIBC_NEWLIB
    funlockfile(stderr);
    funlockfile(stdout);
#else
    esp_log_impl_unlock();
#endif
    return sent;
}

bool SendFrame(unsigned long sequence, const char* type, const char* payload) {
    return SendFrameTo(CurrentSession(), sequence, type, payload);
}

bool IsSafeIdentity(const char* identity) {
    if (identity == nullptr || identity[0] == '\0' || strlen(identity) > 64 ||
        identity[0] < 'a' || identity[0] > 'z') {
        return false;
    }
    for (const char* character = identity; *character != '\0'; ++character) {
        const bool allowed = (*character >= 'a' && *character <= 'z') ||
                             (*character >= '0' && *character <= '9') ||
                             *character == '.' || *character == '_' || *character == '-';
        if (!allowed) return false;
    }
    return true;
}

bool FileUploadActive() {
#if CONFIG_PXA_ENABLED
    if (CurrentSession().upload.stream) return true;
#endif
    return CurrentSession().upload.file != nullptr;
}

#if CONFIG_PXA_ENABLED
void BeginInstallUi(pxa_debug_install_phase_t phase, uint64_t received=0, uint64_t total=0,
                    const char* name=nullptr, const char* version=nullptr) {
    auto& token=CurrentSession().install_ui;
    if(!token)token=pxa_debug_install_begin(name,version,total);
    pxa_debug_install_progress(token,phase,received,total);
}

bool DecodeInstallLabel(const char* value, char* buffer, size_t capacity) {
    if (!value || !strcmp(value, "-")) return true;
    size_t length = 0;
    if (mbedtls_base64_decode(reinterpret_cast<uint8_t*>(buffer), capacity - 1, &length,
            reinterpret_cast<const uint8_t*>(value), strlen(value)) != 0) return false;
    for (size_t i = 0; i < length; ++i) {
        const unsigned char byte = buffer[i];
        if (byte < ' ' || byte == 127) return false;
    }
    buffer[length] = '\0';
    return pxa_device_info_valid_utf8(reinterpret_cast<const uint8_t*>(buffer), length);
}

void EndInstallUi(pxa_status_t status) {
    auto& token=CurrentSession().install_ui;
    pxa_debug_install_end(token,status);
    token=0;
    CurrentSession().install_bytes = 0;
    CurrentSession().install_total = 0;
}
#endif

void AbortFileUpload(bool keep_install_ui=false) {
    ResetBulkUpload();
#if CONFIG_PXA_ENABLED
    pxa_host_container_stream_close(CurrentSession().upload.stream);
    CurrentSession().upload.stream = nullptr;
    if(!keep_install_ui)EndInstallUi(PXA_STATUS_CANCELLED);
#else
    (void)keep_install_ui;
#endif
    if (CurrentSession().upload.file != nullptr) {
        fclose(CurrentSession().upload.file);
        CurrentSession().upload.file = nullptr;
    }
    if (CurrentSession().upload.temporary[0] != '\0') unlink(CurrentSession().upload.temporary);
    free(CurrentSession().upload.io_buffer);
    CurrentSession().upload = {};
}

bool PackageCleanupPending() {
#if CONFIG_PXA_ENABLED
    return s_package_cleanup_pending.load() || pxa_host_package_transfer_cleanup_pending();
#else
    return false;
#endif
}

void TryDiscardPackageTransfers() {
#if CONFIG_PXA_ENABLED
    if (!PackageCleanupPending()) return;
    if (s_mutation_owner != kNoSession) return;
    const int64_t now=esp_timer_get_time();
    if (now<s_next_package_cleanup_us) return;
    if (pxa_host_try_discard_package_transfers()==PXA_STATUS_OK)
        s_package_cleanup_pending.store(false);
    else
        s_next_package_cleanup_us=now+1000000;
#endif
}

bool PackageTransfersReady(const char* command, const char* argument) {
    if (!PackageCleanupPending()) return true;
    if (!strcmp(command, "PACKAGE") && argument &&
        (!strcmp(argument, "paths") || !strcmp(argument, "run") || !strcmp(argument, "stop")))
        return true;
    /* Drain the old session before accepting a new transport namespace.
     * Otherwise deferred cleanup could erase newly uploaded receiving files. */
    if (strcmp(command,"PACKAGE") && strcmp(command,"FSPUT") && strcmp(command,"FSINSTALL") &&
        strcmp(command,"FSDATA") && strcmp(command,"FSDATA2") && strcmp(command,"FSBULK") && strcmp(command,"FSFAST") && strcmp(command,"FSFETCH") &&
        strcmp(command,"FSMKDIR") && strcmp(command,"FSMOVE") &&
        strcmp(command,"FSCOPY") && strcmp(command,"FSRM") && strcmp(command,"FSRMTREE"))
        return true;
    TryDiscardPackageTransfers();
    return !PackageCleanupPending();
}

void AbortTransfers(bool explicit_abort = false) {
    const bool may_discard = s_mutation_owner == kNoSession ||
                             s_mutation_owner == CurrentSessionIndex();
    AbortFileUpload();
    if (!may_discard) return;
    s_mutation_owner = kNoSession;
    // Normal uploads own and unlink their exact temporary file in AbortFileUpload.
    // An explicit recovery command can also clear a pre-reset partial file
    // when the package store could not start.
    if (explicit_abort) (void)unlink(kFsUploadTemporary);
    CurrentSession().package_staging = false;
    if (!CurrentSession().legacy_receiving) return;
    CurrentSession().legacy_receiving = false;
#if CONFIG_PXA_ENABLED
    /* HELLO and startup must stay responsive while runtime bootstrap owns
     * the package transaction lock. No transfer receipt is touched here. */
    s_package_cleanup_pending.store(true);
    s_next_package_cleanup_us=0;
    TryDiscardPackageTransfers();
#endif
}

bool IsMutatingCommand(const char* command, const char* argument) {
    if (!strcmp(command, "PACKAGE"))
        return !argument || strcmp(argument, "paths") != 0;
    for (const char* mutation : {"FSPUT", "FSINSTALL", "FSDATA", "FSDATA2",
            "FSBULK", "FSFAST", "FSFETCH", "FSMKDIR", "FSMOVE", "FSCOPY", "FSRM", "FSRMTREE",
            "REBOOT", "POWEROFF"})
        if (!strcmp(command, mutation)) return true;
    return false;
}

bool AdmitMutation(unsigned long sequence, const char* command, const char* argument) {
    if (!IsMutatingCommand(command, argument)) return true;
    if (!CurrentSession().active.load()) {
        SendFrame(sequence, "ERR", "hello_required");
        return false;
    }
    if (s_mutation_owner != kNoSession && s_mutation_owner != CurrentSessionIndex()) {
        SendFrame(sequence, "ERR", "transport_busy");
        return false;
    }
    s_mutation_owner = CurrentSessionIndex();
    return true;
}

void ReleaseMutationIfIdle() {
    if (s_mutation_owner == CurrentSessionIndex() &&
        !FileUploadActive() && !CurrentSession().package_staging)
        s_mutation_owner = kNoSession;
}

bool DecodeFsPath(const char* encoded, char* relative, size_t relative_capacity,
                  char* absolute, size_t absolute_capacity) {
    if (encoded == nullptr || relative == nullptr || absolute == nullptr ||
        relative_capacity < 2 || absolute_capacity < sizeof(kPxaMountPoint)) {
        return false;
    }
    size_t decoded_length = 0;
    if (mbedtls_base64_decode(reinterpret_cast<unsigned char*>(relative),
                              relative_capacity - 1, &decoded_length,
                              reinterpret_cast<const unsigned char*>(encoded),
                              strlen(encoded)) != 0 ||
        decoded_length >= relative_capacity ||
        !pxadb::valid_fs_path(std::string_view(relative, decoded_length))) {
        return false;
    }
    relative[decoded_length] = '\0';
    if (strcmp(relative, ".") == 0) {
        const int length = snprintf(absolute, absolute_capacity, "%s", kPxaMountPoint);
        return length > 0 && static_cast<size_t>(length) < absolute_capacity;
    }
    const int length = snprintf(absolute, absolute_capacity, "%s/%s", kPxaMountPoint,
                                relative);
    return length > 0 && static_cast<size_t>(length) < absolute_capacity;
}

bool IsSystemWriteUnlocked() {
    const uint64_t expiry =
        CurrentSession().unlock_expiry_us.load(std::memory_order_relaxed);
    return expiry != 0 &&
           static_cast<uint64_t>(esp_timer_get_time()) < expiry;
}

bool IsPxaInboxPath(const char* relative) {
    return relative != nullptr &&
           strncmp(relative, kPxaInboxRoot, sizeof(kPxaInboxRoot) - 1) == 0 &&
           (relative[sizeof(kPxaInboxRoot) - 1] == '\0' ||
            relative[sizeof(kPxaInboxRoot) - 1] == '/');
}

bool IsWritableFsPath(const char* relative, bool system_unlocked = IsSystemWriteUnlocked()) {
    if (relative == nullptr) return false;
    if (IsPxaInboxPath(relative)) {
#if CONFIG_PXA_ENABLED
        // Boot recovery owns the legacy receive directory until it finishes.
        return pxa_host_package_catalog_status() != PXA_STATUS_WOULD_BLOCK;
#else
        return true;
#endif
    }
#if CONFIG_PXA_ENABLED
    if (pxa_esp_storage_debug_path(relative, system_unlocked, nullptr, 0)) return true;
#endif
    if (strncmp(relative, ".pxadb-upload", sizeof(".pxadb-upload") - 1) == 0) return false;
    if (strcmp(relative, kPxaStateRoot) == 0) return true;
    // The factory tree is read-only until FSUNLOCK. The mount root itself and
    // the two managed subtrees stay in place even while unlocked.
    return system_unlocked &&
           strncmp(relative, "system/", 7) == 0 &&
           !pxadb::protected_system_directory(relative);
}

bool TrackInboxStaging(const char* relative) {
    if (!IsPxaInboxPath(relative)) return false;
    CurrentSession().package_staging = true;
    if (!strncmp(relative, kPxaReceivingPrefix, sizeof(kPxaReceivingPrefix) - 1))
        CurrentSession().legacy_receiving = true;
    return true;
}

bool ShouldRefreshPxaInboxAfterUpload(const char* relative) {
    if (!IsPxaInboxPath(relative)) return false;
    if (relative[sizeof(kPxaInboxRoot) - 1] == '\0') return false;
    const char* leaf = relative + sizeof(kPxaInboxRoot);
    if (strncmp(leaf, ".receiving-", sizeof(".receiving-") - 1) == 0) return false;
    const char* filename = strrchr(relative, '/');
    filename = filename == nullptr ? relative : filename + 1;
    const size_t length = strlen(filename);
    return strcmp(filename, "manifest.pxm") == 0 ||
           (length > 4 && strcmp(filename + length - 4, ".pxa") == 0);
}

void RefreshPxaInboxAfterFsMutation() {
#if CONFIG_PXA_ENABLED
    if (pxa_host_ready() && !pxa_host_refresh_inbox()) {
        ESP_LOGW(kTag, "PXA Inbox refresh failed after filesystem mutation");
    }
#endif
}

bool DecodeFileChunk(const char* encoded, uint8_t* data, size_t capacity,
                     size_t* data_length) {
    if (encoded == nullptr || data == nullptr || data_length == nullptr) return false;
    return mbedtls_base64_decode(data, capacity, data_length,
                                 reinterpret_cast<const unsigned char*>(encoded),
                                 strlen(encoded)) == 0;
}

bool IsSha256Hex(const char* value) {
    if (value == nullptr || strlen(value) != 64) return false;
    for (const char* character = value; *character != '\0'; ++character) {
        if (!((*character >= '0' && *character <= '9') ||
              (*character >= 'a' && *character <= 'f'))) {
            return false;
        }
    }
    return true;
}

bool FileSha256Hex(const char* path, char output[65]) {
    FILE* file;
    psa_hash_operation_t operation = PSA_HASH_OPERATION_INIT;
    uint8_t digest[32] = {};
    size_t digest_length = 0;
    bool success;
    if (path == nullptr || output == nullptr) return false;
    file = fopen(path, "rb");
    if (file == nullptr) return false;
    success = psa_hash_setup(&operation, PSA_ALG_SHA_256) == PSA_SUCCESS;
    while (success) {
        // Commands run on one PXADB task. Reuse its bulk-read buffer so large
        // SD files avoid one filesystem and crypto update per 512 bytes,
        // without increasing the internal task stack or retaining more RAM.
        const size_t read = fread(s_fs_read_buffer, 1,
                                 sizeof(s_fs_read_buffer), file);
        if (read > 0)
            success = psa_hash_update(&operation, s_fs_read_buffer, read) == PSA_SUCCESS;
        if (read < sizeof(s_fs_read_buffer)) {
            success = success && ferror(file) == 0;
            break;
        }
    }
    if (success)
        success = psa_hash_finish(&operation, digest, sizeof(digest),
                                  &digest_length) == PSA_SUCCESS;
    else
        psa_hash_abort(&operation);
    fclose(file);
    if (!success || digest_length != sizeof(digest)) return false;
    for (size_t index = 0; index < sizeof(digest); ++index) {
        snprintf(output + index * 2, 65 - index * 2, "%02x", digest[index]);
    }
    return true;
}

bool FileMatchesSha256(const char* path, const char* expected) {
    char actual[65] = {};
    return path != nullptr && IsSha256Hex(expected) &&
           FileSha256Hex(path, actual) && strcmp(actual, expected) == 0;
}

void SendFsDigest(unsigned long sequence, const char* encoded_path) {
    char relative[kFsPathLength] = {};
    char path[kFsAbsolutePathLength] = {};
    struct stat metadata = {};
    if (!DecodeFsPath(encoded_path, relative, sizeof(relative), path, sizeof(path))) {
        SendFrame(sequence, "ERR", "invalid_path");
        return;
    }
    if (stat(path, &metadata) != 0 || !S_ISREG(metadata.st_mode)) {
        SendFrame(sequence, "ERR", "file_not_found");
        return;
    }
    char digest[65] = {};
    if (!FileSha256Hex(path, digest)) {
        SendFrame(sequence, "ERR", "file_read_failed");
        return;
    }
    char payload[128] = {};
    snprintf(payload, sizeof(payload), "sha256=%s;bytes=%llu", digest,
             static_cast<unsigned long long>(metadata.st_size));
    SendFrame(sequence, "OK", payload);
}

void SendFsUploadReady(unsigned long sequence) {
    char payload[32] = {};
    snprintf(payload, sizeof(payload), "%u", static_cast<unsigned>(CurrentSession().upload.remaining));
    SendFrame(sequence, "READY", payload);
}

void SendFsList(unsigned long sequence, const char* encoded_path) {
    char relative[kFsPathLength] = {};
    char path[kFsAbsolutePathLength] = {};
    if (!DecodeFsPath(encoded_path, relative, sizeof(relative), path, sizeof(path))) {
        SendFrame(sequence, "ERR", "invalid_path");
        return;
    }
    DIR* directory = opendir(path);
    if (directory == nullptr) {
        SendFrame(sequence, "ERR", "path_not_found");
        return;
    }
    bool sent = true;
    while (sent) {
        struct dirent* entry = readdir(directory);
        if (entry == nullptr) break;
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        char child[kFsAbsolutePathLength] = {};
        const int child_length = snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
        if (child_length < 0 || static_cast<size_t>(child_length) >= sizeof(child)) continue;
        struct stat metadata = {};
        if (stat(child, &metadata) != 0) continue;
        char payload[kMaxFramePayload] = {};
        const char kind = S_ISDIR(metadata.st_mode) ? 'D' : 'F';
        const uint32_t size = metadata.st_size > UINT32_MAX
                                  ? UINT32_MAX
                                  : static_cast<uint32_t>(metadata.st_size);
        const int payload_length = snprintf(payload, sizeof(payload), "%c\t%u\t%s", kind,
                                            static_cast<unsigned>(size), entry->d_name);
        if (payload_length < 0 || static_cast<size_t>(payload_length) >= sizeof(payload) ||
            !SendFrame(sequence, "ENTRY", payload)) {
            sent = false;
        }
    }
    closedir(directory);
    if (sent) SendFrame(sequence, "OK", "");
}

void SendFsFile(unsigned long sequence, const char* encoded_path) {
    char relative[kFsPathLength] = {};
    char path[kFsAbsolutePathLength] = {};
    if (!DecodeFsPath(encoded_path, relative, sizeof(relative), path, sizeof(path))) {
        SendFrame(sequence, "ERR", "invalid_path");
        return;
    }
    struct stat metadata = {};
    if (stat(path, &metadata) != 0 || !S_ISREG(metadata.st_mode)) {
        SendFrame(sequence, "ERR", "file_not_found");
        return;
    }
    FILE* file = fopen(path, "rb");
    if (file == nullptr) {
        SendFrame(sequence, "ERR", "file_open_failed");
        return;
    }
    bool sent = true;
    uint64_t offset = 0;
    while (sent) {
        uint8_t bytes[kFsDataChunkSize] = {};
        const size_t read = fread(bytes, 1, sizeof(bytes), file);
        if (read == 0) break;
        char payload[kFsDataChunkSize * 2 + 24] = {};
        const int prefix = snprintf(payload, sizeof(payload), "%llu\t",
                                    static_cast<unsigned long long>(offset));
        size_t payload_length = 0;
        if (prefix <= 0 ||
            mbedtls_base64_encode(
                reinterpret_cast<unsigned char*>(payload + prefix),
                sizeof(payload) - static_cast<size_t>(prefix) - 1,
                &payload_length, bytes, read) != 0) {
            sent = false;
            break;
        }
        payload[static_cast<size_t>(prefix) + payload_length] = '\0';
        offset += read;
        sent = SendFrame(sequence, "DATA", payload);
    }
    const bool read_failed = ferror(file) != 0;
    fclose(file);
    if (!sent) return;
    SendFrame(sequence, read_failed ? "ERR" : "OK",
              read_failed ? "file_read_failed" : "");
}

/* Host-paced read: one response carries at most kFsReadWindowChunks offset
 * tagged DATA frames for [offset, offset + window). On a lossy link the host
 * validates the contiguous offsets, truncates to the first gap and re-issues
 * FSREAD for that byte offset, so only the missing window is re-sent. */
void SendFsRead(unsigned long sequence, const char* encoded_path,
                const char* offset_text) {
    char relative[kFsPathLength] = {};
    char path[kFsAbsolutePathLength] = {};
    char* end = nullptr;
    unsigned long long offset = 0;
    struct stat metadata = {};
    FILE* file;
    uint64_t position;
    bool eof = false;
    if (!DecodeFsPath(encoded_path, relative, sizeof(relative), path, sizeof(path))) {
        SendFrame(sequence, "ERR", "invalid_path");
        return;
    }
    if (offset_text != nullptr) {
        offset = strtoull(offset_text, &end, 10);
        if (end == offset_text || *end != '\0') {
            SendFrame(sequence, "ERR", "invalid_offset");
            return;
        }
    }
    if (stat(path, &metadata) != 0 || !S_ISREG(metadata.st_mode)) {
        SendFrame(sequence, "ERR", "file_not_found");
        return;
    }
    if (offset > static_cast<unsigned long long>(metadata.st_size)) {
        SendFrame(sequence, "ERR", "invalid_offset");
        return;
    }
    file = fopen(path, "rb");
    if (file == nullptr) {
        SendFrame(sequence, "ERR", "file_open_failed");
        return;
    }
    if (offset != 0 && fseek(file, static_cast<long>(offset), SEEK_SET) != 0) {
        fclose(file);
        SendFrame(sequence, "ERR", "seek_failed");
        return;
    }
    position = offset;
    {
        const size_t window_bytes = fread(s_fs_read_buffer, 1,
                                          sizeof(s_fs_read_buffer), file);
        size_t sent_bytes = 0;
        if (window_bytes == 0) eof = true;
        while (sent_bytes < window_bytes) {
            const size_t read = std::min(kFsDataChunkSize,
                                         window_bytes - sent_bytes);
            char payload[kFsDataChunkSize * 2 + 32] = {};
            const uint32_t crc = esp_rom_crc32_le(
                0, s_fs_read_buffer + sent_bytes, static_cast<uint32_t>(read));
            const int prefix = snprintf(
                payload, sizeof(payload), "%llu\t%08x\t",
                static_cast<unsigned long long>(position),
                static_cast<unsigned>(crc));
            size_t payload_length = 0;
            if (prefix <= 0 ||
                mbedtls_base64_encode(
                    reinterpret_cast<unsigned char*>(payload + prefix),
                    sizeof(payload) - static_cast<size_t>(prefix) - 1,
                    &payload_length, s_fs_read_buffer + sent_bytes,
                    read) != 0) {
                fclose(file);
                SendFrame(sequence, "ERR", "file_read_failed");
                return;
            }
            payload[static_cast<size_t>(prefix) + payload_length] = '\0';
            position += read;
            sent_bytes += read;
            if (!SendFrame(sequence, "DATA", payload)) {
                fclose(file);
                return;
            }
        }
    }
    if (position >= static_cast<uint64_t>(metadata.st_size)) eof = true;
    if (ferror(file) != 0) {
        fclose(file);
        SendFrame(sequence, "ERR", "file_read_failed");
        return;
    }
    fclose(file);
    SendFrame(sequence, "OK", eof ? "eof" : "more");
}

void StartFsUpload(unsigned long sequence, const char* encoded_path,
                   const char* size_text, const char* expected_sha256) {
    const bool system_unlocked = IsSystemWriteUnlocked();
    char relative[kFsPathLength] = {};
    char path[kFsAbsolutePathLength] = {};
    char* end = nullptr;
    const unsigned long size = size_text == nullptr ? 0 : strtoul(size_text, &end, 10);
    if (size_text == nullptr || end == size_text || *end != '\0' ||
        !DecodeFsPath(encoded_path, relative, sizeof(relative), path, sizeof(path)) ||
        !IsWritableFsPath(relative, system_unlocked)) {
        SendFrame(sequence, "ERR", "invalid_path_or_size");
        return;
    }
    const bool has_expected_sha256 = expected_sha256 != nullptr;
    if (has_expected_sha256 && !IsSha256Hex(expected_sha256)) {
        SendFrame(sequence, "ERR", "invalid_sha256");
        return;
    }
    const bool inbox_upload = TrackInboxStaging(relative);
    if (CurrentSession().upload.file != nullptr && CurrentSession().upload.total == static_cast<size_t>(size) &&
        strcmp(CurrentSession().upload.destination, path) == 0 &&
        CurrentSession().upload.has_expected_sha256 == has_expected_sha256 &&
        (!has_expected_sha256 || strcmp(CurrentSession().upload.expected_sha256, expected_sha256) == 0)) {
        SendFsUploadReady(sequence);
        return;
    }
    struct stat existing = {};
    if (has_expected_sha256 && stat(path, &existing) == 0 && S_ISREG(existing.st_mode) &&
        existing.st_size == static_cast<off_t>(size) && FileMatchesSha256(path, expected_sha256)) {
        SendFrame(sequence, "OK", "");
        return;
    }
    AbortFileUpload(inbox_upload);
    bool external = false;
#if CONFIG_PXA_ENABLED
    external = pxa_esp_storage_debug_path(relative, system_unlocked, CurrentSession().upload.temporary,
                                         sizeof(CurrentSession().upload.temporary));
#endif
    const int temporary_length = external ? static_cast<int>(strlen(CurrentSession().upload.temporary)) :
        snprintf(CurrentSession().upload.temporary, sizeof(CurrentSession().upload.temporary), "%s", kFsUploadTemporary);
    if (temporary_length < 0 ||
        static_cast<size_t>(temporary_length) >= sizeof(CurrentSession().upload.temporary)) {
        AbortFileUpload();
        SendFrame(sequence, "ERR", "path_too_long");
        return;
    }
    // The mutation lease reserves this existing recovery slot for its owner.
    // Keep the established name so boot cleanup also recovers interrupted
    // uploads after session state has been lost in a reset.
    CurrentSession().upload.file = fopen(CurrentSession().upload.temporary, "wb");
    if (CurrentSession().upload.file == nullptr) {
        AbortFileUpload();
        SendFrame(sequence, "ERR", "file_open_failed");
        return;
    }
    if (external && size) {
        // This is optional write coalescing, never a fixed RAM reservation.
        const size_t budget=heap_caps_get_free_size(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)/16;
        const size_t buffer_size=std::min<size_t>(size,std::min<size_t>(64*1024,budget));
        CurrentSession().upload.io_buffer=static_cast<char*>(heap_caps_malloc(buffer_size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
        if (CurrentSession().upload.io_buffer && setvbuf(CurrentSession().upload.file,CurrentSession().upload.io_buffer,_IOFBF,buffer_size)) {
            free(CurrentSession().upload.io_buffer);CurrentSession().upload.io_buffer=nullptr;
        }
    }
    snprintf(CurrentSession().upload.destination, sizeof(CurrentSession().upload.destination), "%s", path);
    CurrentSession().upload.total = static_cast<size_t>(size);
    CurrentSession().upload.remaining = static_cast<size_t>(size);
    CurrentSession().upload.has_expected_sha256 = has_expected_sha256;
    if (has_expected_sha256) {
        snprintf(CurrentSession().upload.expected_sha256, sizeof(CurrentSession().upload.expected_sha256), "%s", expected_sha256);
    }
    CurrentSession().upload.refresh_pxa_inbox =
        ShouldRefreshPxaInboxAfterUpload(relative);
    CurrentSession().upload.track_install_progress = inbox_upload;
    if (CurrentSession().upload.remaining == 0) {
        const bool refresh_pxa_inbox = CurrentSession().upload.refresh_pxa_inbox;
        fclose(CurrentSession().upload.file);
        CurrentSession().upload.file = nullptr;
        const bool checksum_matches = !CurrentSession().upload.has_expected_sha256 ||
                                      FileMatchesSha256(CurrentSession().upload.temporary,
                                                        CurrentSession().upload.expected_sha256);
        if (!checksum_matches) {
            AbortFileUpload();
            SendFrame(sequence, "ERR", "checksum_mismatch");
            return;
        }
        const bool renamed = rename(CurrentSession().upload.temporary, CurrentSession().upload.destination) == 0;
        if (!renamed) AbortFileUpload();
        else CurrentSession().upload = {};
        // Answer before refreshing: the inbox scan verifies signatures and can
        // take seconds, which must not delay the upload acknowledgement.
        SendFrame(sequence, renamed ? "OK" : "ERR",
                  renamed ? "" : "file_commit_failed");
        if (renamed && refresh_pxa_inbox) RefreshPxaInboxAfterFsMutation();
        return;
    }
    SendFsUploadReady(sequence);
}

#if CONFIG_PXA_ENABLED
size_t StreamFastLimit(uint64_t capabilities) {
    return capabilities & PXA_VOLUME_REMOVABLE ? kFsBulkSize : 3840;
}

const char* StreamUploadFailure(pxa_status_t status, const char* fallback) {
    if(status==PXA_STATUS_OK)return "";
    if(status==PXA_STATUS_RESOURCE_LIMIT)return "insufficient_memory";
    const char* reason=pxa_host_container_stream_failure(CurrentSession().upload.stream);
    if(reason)return reason;
    if(status==PXA_STATUS_IO_ERROR)return "stream_storage_failed";
    if(status==PXA_STATUS_UNAVAILABLE || status==PXA_STATUS_NOT_FOUND)return "stream_volume_unavailable";
    return fallback;
}

void StartFsStream(unsigned long sequence, const char* encoded_path,
                   const char* size_text, const char* expected_sha256, const char* epoch_text,
                   const char* encoded_name, const char* encoded_version) {
    char relative[kFsPathLength] = {}, path[kFsAbsolutePathLength] = {};
    char* end = nullptr;
    errno=0;unsigned long size = size_text?strtoul(size_text,&end,10):0;
    if(errno || !size_text || size_text[0]=='-' || end==size_text || *end) {
        SendFrame(sequence,"ERR","invalid_stream_upload");return;
    }
    uint64_t epoch=0;
    if(epoch_text && strcmp(epoch_text, "-")) {
        errno=0;epoch=strtoull(epoch_text,&end,10);
        if(errno || !epoch || epoch_text[0]=='-' || end==epoch_text || *end) {
            SendFrame(sequence,"ERR","invalid_stream_volume");return;
        }
    }
    if (size < 64 || !IsSha256Hex(expected_sha256) ||
        !DecodeFsPath(encoded_path, relative, sizeof(relative), path, sizeof(path)) ||
        (epoch ? !pxa_host_container_stream_volume_path(epoch,path) :
            (strncmp(relative,kPxaReceivingPrefix,sizeof(kPxaReceivingPrefix)-1) ||
             !IsSafeIdentity(relative+sizeof(kPxaReceivingPrefix)-1)))) {
        SendFrame(sequence, "ERR", "invalid_stream_upload"); return;
    }
    if (CurrentSession().upload.stream && CurrentSession().upload.total == size && CurrentSession().upload.stream_epoch==epoch &&
        !strcmp(CurrentSession().upload.destination,path) && !strcmp(CurrentSession().upload.expected_sha256,expected_sha256)) {
        if(!CurrentSession().upload.remaining)SendFrame(sequence,"OK","");else SendFsUploadReady(sequence);
        return;
    }
    char name[PXA_DEBUG_INSTALL_NAME_CAPACITY]={}, version[PXA_DEBUG_INSTALL_VERSION_CAPACITY]={};
    if (!DecodeInstallLabel(encoded_name,name,sizeof(name)) ||
        !DecodeInstallLabel(encoded_version,version,sizeof(version))) {
        SendFrame(sequence,"ERR","invalid_install_metadata");return;
    }
    AbortFileUpload(true);
    BeginInstallUi(PXA_DEBUG_INSTALL_RECEIVE,0,size,name,version);
    uint8_t digest[32];
    for (size_t i=0;i<32;++i) {char hex[3]={expected_sha256[i*2],expected_sha256[i*2+1],0};digest[i]=strtoul(hex,nullptr,16);}
    CurrentSession().package_staging = true;
    if (!epoch) CurrentSession().legacy_receiving = true;
    pxa_status_t status=epoch?pxa_host_container_stream_begin_volume(epoch,path,size,digest,&CurrentSession().upload.stream):
        pxa_host_container_stream_begin(path,size,digest,&CurrentSession().upload.stream);
    if (status!=PXA_STATUS_OK) {
        EndInstallUi(status);
        SendFrame(sequence,"ERR",StreamUploadFailure(status,"stream_open_failed"));return;
    }
    CurrentSession().upload.total=CurrentSession().upload.remaining=size;
    CurrentSession().upload.stream_epoch=epoch;
    snprintf(CurrentSession().upload.destination,sizeof(CurrentSession().upload.destination),"%s",path);
    snprintf(CurrentSession().upload.expected_sha256,sizeof(CurrentSession().upload.expected_sha256),"%s",expected_sha256);
    SendFsUploadReady(sequence);
}
void FetchFsStream(unsigned long sequence,const char* encoded_url) {
    if(!CurrentSession().upload.stream || CurrentSession().upload.remaining!=CurrentSession().upload.total) {
        SendFrame(sequence,"ERR","stream_fetch_not_ready");return;
    }
    char url[768]={};size_t bytes=0;
    if(!encoded_url || mbedtls_base64_decode(reinterpret_cast<uint8_t*>(url),sizeof(url)-1,&bytes,
        reinterpret_cast<const uint8_t*>(encoded_url),strlen(encoded_url)) ||
        memchr(url,0,bytes) || memchr(url,'\r',bytes) || memchr(url,'\n',bytes)) {
        SendFrame(sequence,"ERR","invalid_fetch_url");return;
    }
    const pxa_status_t status=pxa_host_container_stream_fetch_with_progress(
        CurrentSession().upload.stream,url,[](void*,uint64_t received) {
            const size_t total=CurrentSession().upload.total;
            pxa_debug_install_progress(CurrentSession().install_ui,
                received>=total?PXA_DEBUG_INSTALL_VERIFY:PXA_DEBUG_INSTALL_RECEIVE,received,total);
        },nullptr);
    const char* result=StreamUploadFailure(status,"stream_fetch_failed");
    if(status==PXA_STATUS_OK)CurrentSession().upload.remaining=0;
    if(status!=PXA_STATUS_OK)EndInstallUi(status);
    if(status!=PXA_STATUS_OK || !CurrentSession().upload.stream_epoch)AbortFileUpload(true);
    SendFrame(sequence,status==PXA_STATUS_OK?"OK":"ERR",result);
}
#endif

// Called only after the complete batch has been received and checked. Flash
// writes therefore cannot stall the receiver in the middle of this batch.
void CommitFsUploadBytes(unsigned long sequence, const uint8_t* bytes, size_t length) {
#if CONFIG_PXA_ENABLED
    if (CurrentSession().upload.stream) {
        pxa_status_t status=pxa_host_container_stream_feed(CurrentSession().upload.stream,bytes,length);
        if (status==PXA_STATUS_OK) {
            CurrentSession().upload.remaining-=length;
            const size_t total=CurrentSession().upload.total;
            pxa_debug_install_progress(CurrentSession().install_ui,
                CurrentSession().upload.remaining?PXA_DEBUG_INSTALL_RECEIVE:PXA_DEBUG_INSTALL_VERIFY,
                total-CurrentSession().upload.remaining,total);
            if (CurrentSession().upload.remaining) {SendFsUploadReady(sequence);return;}
            status=pxa_host_container_stream_finish(CurrentSession().upload.stream);
        }
        const char* result=StreamUploadFailure(status,"stream_verification_failed");
        if(status!=PXA_STATUS_OK)EndInstallUi(status);
        if(status!=PXA_STATUS_OK || !CurrentSession().upload.stream_epoch)AbortFileUpload(true);
        SendFrame(sequence,status==PXA_STATUS_OK?"OK":"ERR",result);
        return;
    }
#endif
    errno = 0;
    if (fwrite(bytes, 1, length, CurrentSession().upload.file) != length) {
        const int write_error = errno;
        AbortFileUpload();
        char reason[64];
        snprintf(reason,sizeof(reason),"file_write_failed;errno=%d",write_error);
        SendFrame(sequence, "ERR", reason);
        return;
    }
    CurrentSession().upload.remaining -= length;
#if CONFIG_PXA_ENABLED
    auto& session = CurrentSession();
    if (session.upload.track_install_progress && session.install_total) {
        session.install_bytes += std::min<uint64_t>(length, session.install_total - session.install_bytes);
        pxa_debug_install_progress(session.install_ui,
            session.install_bytes == session.install_total ? PXA_DEBUG_INSTALL_VERIFY : PXA_DEBUG_INSTALL_RECEIVE,
            session.install_bytes, session.install_total);
    }
#endif
    if (CurrentSession().upload.remaining != 0) {
        SendFsUploadReady(sequence);
        return;
    }
    const bool refresh_pxa_inbox = CurrentSession().upload.refresh_pxa_inbox;
    const bool has_expected_sha256 = CurrentSession().upload.has_expected_sha256;
    char expected_sha256[sizeof(CurrentSession().upload.expected_sha256)] = {};
    snprintf(expected_sha256, sizeof(expected_sha256), "%s", CurrentSession().upload.expected_sha256);
    char temporary[sizeof(CurrentSession().upload.temporary)] = {};
    snprintf(temporary, sizeof(temporary), "%s", CurrentSession().upload.temporary);
    const int close_error = fclose(CurrentSession().upload.file);
    CurrentSession().upload.file = nullptr;
    free(CurrentSession().upload.io_buffer);CurrentSession().upload.io_buffer=nullptr;
    if (close_error) {
        AbortFileUpload();
        SendFrame(sequence, "ERR", "file_close_failed");
        return;
    }
    if (has_expected_sha256 && !FileMatchesSha256(temporary, expected_sha256)) {
        AbortFileUpload();
        SendFrame(sequence, "ERR", "checksum_mismatch");
        return;
    }
    const bool renamed = rename(CurrentSession().upload.temporary, CurrentSession().upload.destination) == 0;
    if (!renamed) {
        AbortFileUpload();
        SendFrame(sequence, "ERR", "file_commit_failed");
        return;
    }
    CurrentSession().upload = {};
    // Answer before refreshing: the inbox scan verifies signatures and can
    // take seconds, which must not delay the upload acknowledgement.
    SendFrame(sequence, "OK", "");
    if (refresh_pxa_inbox) RefreshPxaInboxAfterFsMutation();
}
// Two-phase admission: clients send no binary bytes before CONTINUE. All
// bytes until the zero delimiter belong to this batch, never to the command
// parser. Timed-out/oversized batches drain through that delimiter as well.
void StartFsBulk(unsigned long sequence, const char* offset_text,
                 const char* size_text, const char* crc_text) {
    if (!FileUploadActive()) { SendFrame(sequence, "ERR", "no_upload_in_progress"); return; }
    char *end = nullptr;
    if (!offset_text || !size_text || !crc_text || strlen(crc_text) != 8) {
        SendFrame(sequence, "ERR", "invalid_file_chunk"); return;
    }
    const unsigned long offset = strtoul(offset_text, &end, 10);
    if (end == offset_text || *end || offset != CurrentSession().upload.total - CurrentSession().upload.remaining) {
        SendFrame(sequence, "ERR", "offset_mismatch"); return;
    }
    const unsigned long size = strtoul(size_text, &end, 10);
    if (end == size_text || *end || !size || size > kFsBulkSize || size > CurrentSession().upload.remaining) {
        SendFrame(sequence, "ERR", "invalid_file_chunk"); return;
    }
    for (unsigned i = 0; i < 8; ++i) {
        const char c = crc_text[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            SendFrame(sequence, "ERR", "invalid_chunk_checksum"); return;
        }
    }
    ResetBulkUpload();
    CurrentSession().bulk.bytes = static_cast<uint8_t*>(heap_caps_malloc(kFsBulkEncodedSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!CurrentSession().bulk.bytes) { SendFrame(sequence, "ERR", "bulk_no_memory"); return; }
    CurrentSession().bulk.expected = size;
    CurrentSession().bulk.capacity = kFsBulkEncodedSize;
    CurrentSession().bulk.sequence = sequence;
    CurrentSession().bulk.crc = static_cast<uint32_t>(strtoul(crc_text, nullptr, 16));
    CurrentSession().bulk.last_us = esp_timer_get_time();
    char accepted[24]; snprintf(accepted, sizeof(accepted), "%lu", size);
    if (!SendFrame(sequence, "CONTINUE", accepted)) ResetBulkUpload();
}

void StartFsFast(unsigned long sequence, const char* requested) {
    char* end=nullptr;
    const unsigned long wanted=requested?strtoul(requested,&end,10):0;
    if(!FileUploadActive() || !CurrentSession().upload.remaining || !requested || end==requested || *end ||
       wanted<256 || wanted>65536) {SendFrame(sequence,"ERR","invalid_fast_request");return;}
    size_t limit=wanted;
#if CONFIG_PXA_ENABLED
    if(const uint64_t epoch=CurrentSession().upload.stream_epoch) {
        pxa_volume_info_t volume={};
        const size_t maximum=pxa_esp_storage_volume(epoch,&volume)==PXA_STATUS_OK
            ?StreamFastLimit(volume.capabilities):kFsBulkSize;
        limit=std::min(limit,maximum);
    }
#endif
    ResetBulkUpload();
    // Prefer PSRAM. Fall back to a small internal buffer on devices without it.
    for(unsigned caps : {MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT, MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT}) {
        size_t chunk=fast_chunk_limit(limit,heap_caps_get_free_size(caps),heap_caps_get_largest_free_block(caps));
        for(;chunk>=256;chunk=chunk>512?chunk/2:256) {
            const size_t raw=chunk+24, capacity=raw+raw/254+1;
            auto* buffer=static_cast<uint8_t*>(heap_caps_malloc(capacity,caps));
            if(!buffer) {if(chunk==256)break;continue;}
            CurrentSession().bulk.bytes=buffer;CurrentSession().bulk.capacity=capacity;CurrentSession().bulk.expected=chunk;CurrentSession().bulk.fast=true;
            CurrentSession().bulk.sequence=sequence;CurrentSession().bulk.last_us=esp_timer_get_time();
            char answer[64];snprintf(answer,sizeof(answer),"chunk=%u;timeout_ms=10000;window=1",unsigned(chunk));
            if(!SendFrame(sequence,"OK",answer))AbortFileUpload();
            return;
        }
    }
    SendFrame(sequence,"ERR","bulk_no_memory");
}

size_t ConsumeFsBulk(const uint8_t* input, size_t available) {
    if (!CurrentSession().bulk.bytes && !CurrentSession().bulk.draining) return 0;
    CurrentSession().bulk.last_us = esp_timer_get_time();
    CurrentSession().last_activity_us.store(CurrentSession().bulk.last_us, std::memory_order_relaxed);
    const auto* end = static_cast<const uint8_t*>(memchr(input, 0, available));
    const size_t amount = end ? static_cast<size_t>(end - input) : available;
    if (CurrentSession().bulk.bytes && amount <= CurrentSession().bulk.capacity - CurrentSession().bulk.used) {
        memcpy(CurrentSession().bulk.bytes + CurrentSession().bulk.used, input, amount);
        CurrentSession().bulk.used += amount;
    } else CurrentSession().bulk.draining = true;
    if (!end) return amount;
    // Detach before commit: a failed write/abort must not free this buffer twice.
    const BulkUpload batch = CurrentSession().bulk;
    CurrentSession().bulk = {};
    if (!batch.bytes) return amount + 1;  // Drain after a timeout already reported.
    if(batch.fast) {
        // Leave binary mode without discarding verified bytes. FSABORT is
        // the explicit cancellation. Two delimiters also drain partial frames.
        if(!batch.used && !batch.draining) {
            free(batch.bytes);return amount+1;
        }
        uint32_t sequence=uint32_t(batch.sequence);uint64_t offset=0;size_t length=0;
        size_t decoded=batch.draining?0:decode_bulk_size(batch.bytes,batch.used,batch.expected+24);
        bool valid=parse_fast(batch.bytes,decoded,batch.expected,&sequence,&offset,&length);
        const char* error="invalid_file_chunk";
        if(valid) {
            uint32_t crc=0;
            for(unsigned i=0;i<4;++i)crc|=uint32_t(batch.bytes[decoded-4+i])<<(i*8);
            if(esp_rom_crc32_le(0,batch.bytes,decoded-4)!=crc) {valid=false;error="chunk_checksum_mismatch";}
            else if(!FileUploadActive() || offset!=CurrentSession().upload.total-CurrentSession().upload.remaining ||
                    length>CurrentSession().upload.remaining) {valid=false;error="offset_mismatch";}
        }
        if(!valid) SendFrame(sequence,"ERR",error);
        else CommitFsUploadBytes(sequence,batch.bytes+20,length);
        if(valid && FileUploadActive() && CurrentSession().upload.remaining) {
            CurrentSession().bulk=batch;CurrentSession().bulk.used=0;CurrentSession().bulk.last_us=esp_timer_get_time();
        } else free(batch.bytes);
        // Decoding, storage flushes and final verification are active work.
        // Start the control-session idle lease after the ACK, just as the
        // text-command path does, including when the final frame frees bulk.
        CurrentSession().last_activity_us.store(esp_timer_get_time(), std::memory_order_relaxed);
        return amount+1;
    }
    if (batch.draining || !decode_bulk(batch.bytes, batch.used, batch.expected)) {
        ESP_LOGW(kTag, "Bulk frame rejected: encoded=%u expected=%u draining=%u",
                 static_cast<unsigned>(batch.used), static_cast<unsigned>(batch.expected), batch.draining);
        SendFrame(batch.sequence, "ERR", "invalid_file_chunk");
    } else if (esp_rom_crc32_le(0, batch.bytes, batch.expected) != batch.crc)
        SendFrame(batch.sequence, "ERR", "chunk_checksum_mismatch");
    else CommitFsUploadBytes(batch.sequence, batch.bytes, batch.expected);
    free(batch.bytes);
    CurrentSession().last_activity_us.store(esp_timer_get_time(), std::memory_order_relaxed);
    return amount + 1;
}

void WriteFsUpload(unsigned long sequence, const char* offset_text,
                   const char* encoded_data, const char* checksum = nullptr) {
    if (!FileUploadActive()) {
        SendFrame(sequence, "ERR", "no_upload_in_progress");
        return;
    }
    const bool has_offset = encoded_data != nullptr;
    if (!has_offset) encoded_data = offset_text;
    const size_t expected_offset = CurrentSession().upload.total - CurrentSession().upload.remaining;
    if (has_offset) {
        if (offset_text == nullptr) {
            SendFrame(sequence, "ERR", "offset_mismatch");
            return;
        }
        char* end = nullptr;
        const unsigned long parsed_offset = strtoul(offset_text, &end, 10);
        if (end == offset_text || *end != '\0' || parsed_offset > expected_offset) {
            SendFrame(sequence, "ERR", "offset_mismatch");
            return;
        }
        if (static_cast<size_t>(parsed_offset) < expected_offset) {
            SendFsUploadReady(sequence);
            return;
        }
    }
    uint8_t bytes[kFsUploadChunkSize] = {};
    size_t length = 0;
    uint32_t expected_crc = 0;
    if (checksum != nullptr) {
        if (strlen(checksum) != 8) {
            SendFrame(sequence, "ERR", "invalid_chunk_checksum");
            return;
        }
        for (unsigned i = 0; i < 8; ++i) {
            const unsigned char c = static_cast<unsigned char>(checksum[i]);
            unsigned digit;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            else {
                SendFrame(sequence, "ERR", "invalid_chunk_checksum");
                return;
            }
            expected_crc = (expected_crc << 4) | digit;
        }
    }
    if (!DecodeFileChunk(encoded_data, bytes, sizeof(bytes), &length) || length == 0 ||
        length > CurrentSession().upload.remaining) {
        if (checksum == nullptr) AbortFileUpload();
        SendFrame(sequence, "ERR", "invalid_file_chunk");
        return;
    }
    // Validate before fwrite: preserve the confirmed prefix for a retry even
    // when a shortened Base64 line still decodes successfully. The final
    // SHA-256 check continues to gate publication of the complete file.
    if (checksum != nullptr && esp_rom_crc32_le(
            0, bytes, static_cast<uint32_t>(length)) != expected_crc) {
        SendFrame(sequence, "ERR", "chunk_checksum_mismatch");
        return;
    }
    CommitFsUploadBytes(sequence, bytes, length);
}

void MakeFsDirectory(unsigned long sequence, const char* encoded_path) {
    char relative[kFsPathLength] = {};
    char path[kFsAbsolutePathLength] = {};
    if (!DecodeFsPath(encoded_path, relative, sizeof(relative), path, sizeof(path)) ||
        !pxadb::may_create_directory(relative, IsWritableFsPath(relative),
                                     IsSystemWriteUnlocked())) {
        SendFrame(sequence, "ERR", "invalid_path");
        return;
    }
    if (mkdir(path, 0775) == 0 || errno == EEXIST) {
        (void)TrackInboxStaging(relative);
        SendFrame(sequence, "OK", "");
    } else {
        SendFrame(sequence, "ERR", "mkdir_failed");
    }
}

/* Same external volume, regular files only, no overwrite. Native FAT rename
 * avoids copying large game archives through the serial link or RAM. */
void MoveExternalFile(unsigned long sequence, const char* encoded_source,
                      const char* encoded_destination,bool copy=false) {
#if CONFIG_PXA_ENABLED
    char source_relative[kFsPathLength] = {}, destination_relative[kFsPathLength] = {};
    char source[kFsAbsolutePathLength] = {}, destination[kFsAbsolutePathLength] = {};
    char source_volume[PXA_ESP_STORAGE_PATH_BYTES + 32] = {};
    char destination_volume[PXA_ESP_STORAGE_PATH_BYTES + 32] = {};
    const bool system_unlocked = IsSystemWriteUnlocked();
    if (!DecodeFsPath(encoded_source, source_relative, sizeof(source_relative), source, sizeof(source)) ||
        !DecodeFsPath(encoded_destination, destination_relative, sizeof(destination_relative), destination, sizeof(destination)) ||
        !pxa_esp_storage_debug_path(source_relative, system_unlocked, source_volume, sizeof(source_volume)) ||
        !pxa_esp_storage_debug_path(destination_relative, system_unlocked, destination_volume, sizeof(destination_volume))) {
        SendFrame(sequence, "ERR", "invalid_path"); return;
    }
    if (strcmp(source_volume, destination_volume) != 0) {
        SendFrame(sequence, "ERR", "cross_volume_unsupported"); return;
    }
    struct stat metadata = {};
    if (stat(source, &metadata) != 0 || !S_ISREG(metadata.st_mode)) {
        SendFrame(sequence, "ERR", "source_not_regular_file"); return;
    }
    const uint64_t source_bytes=uint64_t(metadata.st_size);
    if (stat(destination, &metadata) == 0) {
        SendFrame(sequence, "ERR", "destination_exists"); return;
    }
    if (errno != ENOENT) { SendFrame(sequence, "ERR", "destination_stat_failed"); return; }
    if(copy) {
        if(FileUploadActive()) {SendFrame(sequence,"ERR","file_upload_active");return;}
        if(!strcmp(source,destination_volume) || !strcmp(destination,destination_volume)) {
            SendFrame(sequence,"ERR","reserved_transfer_path");return;
        }
        FILE* input=fopen(source,"rb");
        if(input==nullptr) {SendFrame(sequence,"ERR","source_open_failed");return;}
        const size_t buffer_size=64*1024;
        auto* buffer=static_cast<uint8_t*>(heap_caps_malloc(buffer_size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
        if(buffer==nullptr) {fclose(input);SendFrame(sequence,"ERR","copy_buffer_unavailable");return;}
        /* Use the selected external volume's existing Host transfer slot.
         * The source stays in place; a failed copy never publishes a target. */
        (void)unlink(destination_volume);
        FILE* output=fopen(destination_volume,"wb");
        bool success=output!=nullptr;uint64_t copied=0;
        while(success) {
            const size_t bytes=fread(buffer,1,buffer_size,input);
            if(bytes==0) {success=!ferror(input);break;}
            copied+=bytes;
            if(copied>source_bytes) {success=false;break;}
            if(fwrite(buffer,1,bytes,output)!=bytes)success=false;
            vTaskDelay(1);
        }
        if(fclose(input)!=0)success=false;
        heap_caps_free(buffer);
        if(output!=nullptr) {
            if(fflush(output)!=0 || fsync(fileno(output))!=0)success=false;
            if(fclose(output)!=0)success=false;
        }
        struct stat unchanged={};
        if(copied!=source_bytes || stat(source,&unchanged)!=0 || !S_ISREG(unchanged.st_mode) ||
            uint64_t(unchanged.st_size)!=copied)success=false;
        if(success && stat(destination,&unchanged)==0)success=false;
        if(success && errno!=ENOENT)success=false;
        if(success && rename(destination_volume,destination)!=0)success=false;
        if(!success)(void)unlink(destination_volume);
        SendFrame(sequence,success?"OK":"ERR",success?"":"copy_failed");return;
    }
    const bool moved = rename(source, destination) == 0;
    SendFrame(sequence, moved ? "OK" : "ERR", moved ? "" : "move_failed");
#else
    (void)encoded_source; (void)encoded_destination;(void)copy;
    SendFrame(sequence, "ERR", "unsupported");
#endif
}

void RemoveFsPath(unsigned long sequence, const char* encoded_path) {
    char relative[kFsPathLength] = {};
    char path[kFsAbsolutePathLength] = {};
    if (!DecodeFsPath(encoded_path, relative, sizeof(relative), path, sizeof(path))) {
        SendFrame(sequence, "ERR", "invalid_path");
        return;
    }
    // A full private-data volume can prevent the Host from initializing.
    // After explicit FSUNLOCK, allow removing an interrupted .part upload
    // during that failed boot. Keep installed packages, completed user files,
    // recursive deletion and normal-boot private data protected.
    constexpr char recovery_root[] = CONFIG_PXA_STATE_ROOT "/data/";
    const size_t length = strlen(relative);
    const bool recovery_partial = !pxa_host_ready() && IsSystemWriteUnlocked() &&
        strncmp(relative, recovery_root, sizeof(recovery_root) - 1) == 0 &&
        length > sizeof(recovery_root) - 1 + 5 &&
        strcmp(relative + length - 5, ".part") == 0;
    if ((!IsWritableFsPath(relative) && !recovery_partial) ||
        strcmp(relative, kPxaStateRoot) == 0) {
        SendFrame(sequence, "ERR", "invalid_path");
        return;
    }
    if (unlink(path) == 0 || rmdir(path) == 0) {
        if (IsPxaInboxPath(relative)) RefreshPxaInboxAfterFsMutation();
        SendFrame(sequence, "OK", "");
    } else {
        SendFrame(sequence, "ERR", errno == ENOTEMPTY ? "directory_not_empty" : "remove_failed");
    }
}

/* Removes a staged directory in one transaction. Removing a tree entry by
 * entry would run the inbox refresh (and its signature scan) once per file. */
bool RemoveTreeAt(const char* path) {
#if CONFIG_PXA_ENABLED
    /* Transport paths bound the requested root, not every installer-created
     * descendant. Signed owners may have longer internal names. Reuse the
     * SDK's bounded traversal instead of growing the UART task's C stack. */
    const pxa_status_t status = pxa_posix_fs_remove_tree(path);
    return status == PXA_STATUS_OK || status == PXA_STATUS_NOT_FOUND;
#else
    struct stat metadata = {};
    if (stat(path, &metadata) != 0) return errno == ENOENT;
    if (!S_ISDIR(metadata.st_mode)) return unlink(path) == 0;

    DIR* directory = opendir(path);
    if (directory == nullptr) return false;
    // LittleFS directory cursors may skip entries when the current tree is
    // mutated. Explicitly rewind after each child instead of retaining a
    // heap-backed name list.
    while (true) {
        char child[kFsAbsolutePathLength + 1] = {};
        struct dirent* entry;
        rewinddir(directory);
        while ((entry = readdir(directory)) != nullptr) {
            int length;
            if (strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0) {
                continue;
            }
            length = snprintf(child, sizeof(child), "%s/%s", path,
                              entry->d_name);
            if (length < 0 || static_cast<size_t>(length) >= sizeof(child)) {
                closedir(directory);
                return false;
            }
            break;
        }
        if (child[0] == '\0') break;
        if (!RemoveTreeAt(child)) {
            closedir(directory);
            return false;
        }
    }
    closedir(directory);
    return rmdir(path) == 0 || errno == ENOENT;
#endif
}

void RemoveFsTree(unsigned long sequence, const char* encoded_path) {
    char relative[kFsPathLength] = {};
    char path[kFsAbsolutePathLength] = {};
    struct stat metadata = {};
    if (!DecodeFsPath(encoded_path, relative, sizeof(relative), path, sizeof(path)) ||
        !IsWritableFsPath(relative) || strcmp(relative, "pxa-state") == 0) {
        SendFrame(sequence, "ERR", "invalid_path");
        return;
    }
    if (stat(path, &metadata) != 0) {
        SendFrame(sequence, "ERR", "file_not_found");
        return;
    }
    if (!RemoveTreeAt(path)) {
        SendFrame(sequence, "ERR", "remove_failed");
        return;
    }
    if (IsPxaInboxPath(relative)) RefreshPxaInboxAfterFsMutation();
    SendFrame(sequence, "OK", "");
}

void HandleFsUnlock(unsigned long sequence, const char* minutes_text) {
    unsigned long minutes = 10;
    uint64_t expiry;
    char payload[64] = {};
    if (minutes_text != nullptr) {
        char* end = nullptr;
        minutes = strtoul(minutes_text, &end, 10);
        if (end == minutes_text || *end != '\0' || minutes == 0 ||
            minutes > 1440) {
            SendFrame(sequence, "ERR", "invalid_unlock_duration");
            return;
        }
    }
    expiry = static_cast<uint64_t>(esp_timer_get_time()) +
             static_cast<uint64_t>(minutes) * 60u * 1000000u;
    CurrentSession().unlock_expiry_us.store(expiry, std::memory_order_relaxed);
    snprintf(payload, sizeof(payload), "system;seconds=%lu", minutes * 60ul);
    SendFrame(sequence, "OK", payload);
}

void HandleFsLock(unsigned long sequence) {
    CurrentSession().unlock_expiry_us.store(0, std::memory_order_relaxed);
    SendFrame(sequence, "OK", "locked");
}

// Callers advance by at most one complete ring.
size_t LogHistoryIndex(size_t position) {
    return position < kLogHistoryDepth ? position : position - kLogHistoryDepth;
}

void RememberLog(const LogRecord& record) {
    if (kLogHistoryDepth == 0 || s_log_history == nullptr) return;
    portENTER_CRITICAL(&s_history_lock);
    const size_t destination = LogHistoryIndex(s_log_history_start + s_log_history_count);
    s_log_history[destination] = record;
    if (s_log_history_count < kLogHistoryDepth) {
        ++s_log_history_count;
    } else {
        s_log_history_start = LogHistoryIndex(s_log_history_start + 1);
    }
    portEXIT_CRITICAL(&s_history_lock);
}

LogScratch* AcquireLogScratch() {
    LogScratch* scratch = nullptr;
    portENTER_CRITICAL(&s_log_scratch_lock);
    for (size_t index = 0; index < kLogScratchCount; ++index) {
        if (!s_log_scratch[index].claimed) {
            s_log_scratch[index].claimed = true;
            scratch = &s_log_scratch[index];
            break;
        }
    }
    portEXIT_CRITICAL(&s_log_scratch_lock);
    return scratch;
}

void ReleaseLogScratch(LogScratch* scratch) {
    if (scratch == nullptr) return;
    portENTER_CRITICAL(&s_log_scratch_lock);
    scratch->claimed = false;
    portEXIT_CRITICAL(&s_log_scratch_lock);
}

int PxaLogVprintf(const char* format, va_list arguments);

bool AnyLogSubscribed() {
    for (auto& session : s_sessions)
        if (session.log_subscribed.load()) return true;
    return false;
}

void EnableLogCapture() {
    if (!s_log_hook_installed) {
        s_previous_vprintf.store(esp_log_set_vprintf(PxaLogVprintf));
        s_log_hook_installed = true;
    }
    CurrentSession().log_subscribed.store(true);
}

void DisableLogCapture() {
    CurrentSession().log_subscribed.store(false);
    if (!AnyLogSubscribed() && s_log_hook_installed) {
        esp_log_set_vprintf(s_previous_vprintf.load());
        s_log_hook_installed = false;
    }
}

int PxaLogVprintf(const char* format, va_list arguments) {
    struct Writer {
        Writer() { s_log_writers.fetch_add(1); }
        ~Writer() { s_log_writers.fetch_sub(1); }
    } writer;
    if (!AnyLogSubscribed()) {
        const auto previous = s_previous_vprintf.load();
        if (!previous) return 0;
        va_list copied; va_copy(copied, arguments);
        const int result = previous(format, copied);
        va_end(copied);
        return result;
    }
    LogScratch* scratch = AcquireLogScratch();
    if (!scratch) {
        for (auto& session : s_sessions)
            if (session.log_subscribed.load()) session.dropped_logs.fetch_add(1);
        return 0;
    }
    LogRecord& record = scratch->record;
    record.timestamp_ms = static_cast<uint32_t>(esp_log_timestamp());
    va_list copied; va_copy(copied, arguments);
    const int result = vsnprintf(record.message, sizeof(record.message), format, copied);
    va_end(copied);
    size_t length = strnlen(record.message, sizeof(record.message));
    while (length && (record.message[length-1] == '\n' || record.message[length-1] == '\r'))
        record.message[--length] = '\0';
    RememberLog(record);
    // Producers may run on either CPU. They never consult the control task's
    // current session; slow/disconnected subscribers lose only their own logs.
    for (auto& session : s_sessions) {
        if (session.log_subscribed.load() && session.log_queue &&
            xQueueSend(session.log_queue, &record, 0) != pdTRUE)
            session.dropped_logs.fetch_add(1);
    }
    ReleaseLogScratch(scratch);
    return result;
}

void SendHello(unsigned long sequence) {
    const esp_app_desc_t* app = esp_app_get_description();
    // Keep complete capability and version fields without enlarging log records.
    char payload[1152] = {};
    char transport_info[160] = {};
    unsigned endpoints = 0;
    for (const auto& session : s_sessions) if (session.enabled) ++endpoints;
    if (TransportIsUart(CurrentSession().transport))
        snprintf(transport_info, sizeof(transport_info),
                 ";transport=uart;uart_baud=%u;uart_rx_buffer=%u;uart_rx_fifo_threshold=%d;transport_sessions=%u",
                 TransportBaudRate(CurrentSession().transport), TransportUartRxCapacity(),
                 TransportUartRxFifoThreshold(), endpoints);
    else
        snprintf(transport_info, sizeof(transport_info), ";transport=%s;transport_sessions=%u",
                 TransportName(CurrentSession().transport), endpoints);
    const char* kTestCapabilities =
#if CONFIG_PXADB_TEST_CONTROL
        TestControlAvailable()
             ? ",input-v2,screenshot-rgb565,screenshot-jpeg"
            : "";
#else
        "";
#endif
    const char* kPowerCapabilities =
        PowerControlAvailable() ? ",poweroff" : "";
    const char* kUiCapability =
#if CONFIG_PXA_ENABLED && CONFIG_PXADB_TEST_CONTROL
        ",ui-inspect";
#else
        "";
#endif
    const char* kRuntimeCapability =
#if CONFIG_PXA_ENABLED
        ",runtime-info";
#else
        "";
#endif
    const char* kGrayCapability =
#if CONFIG_PXADB_TEST_CONTROL
        TestControlAvailable() && s_test_control.capture_gray4_rle != nullptr
            ? ",screenshot-gray4-rle" : "";
#else
        "";
#endif
    const char* kPerfCapabilities =
#if CONFIG_PXA_ENABLED && CONFIG_PXADB_TEST_CONTROL
        ",perf-raster,heap-local,ime";
#else
        "";
#endif
    const char* kFpsCapability =
#if CONFIG_PXA_ENABLED && CONFIG_PXADB_TEST_CONTROL
        TestControlAvailable() && s_test_control.presentation_fps_x10 != nullptr
            ? ",perf-fps" : "";
#else
        "";
#endif
    snprintf(payload, sizeof(payload),
             "protocol=1;mode=normal;capabilities=interaction-info,info,memory,logcat,packages,package-storage,package-move-data,package-deploy,package-run,package-stop,fs,reboot,doctor%s%s%s%s%s%s%s;max_chunk=%u;fs_offset=1;fs_sha256=1;fs_chunk_crc32=1;fs_bulk_cobs=1;max_bulk=2048;fs_fast=1;fs_fast_resume=1;max_fast=3840;package_stream=2;package_install_ui=1;package_install_meta=1;package_legacy=%u;package_codecs=0,1,2;package_max_block=32768;package_stream_volume=1;package_legacy_update_volume=1;package_location=1;stream_fetch=1;target=%s;serial=%s;version=%s%s",
             kTestCapabilities, kPowerCapabilities, kPerfCapabilities,kFpsCapability, kGrayCapability, kUiCapability, kRuntimeCapability,
             static_cast<unsigned>(kFsUploadChunkSize),
             static_cast<unsigned>(PXA_ENABLE_LEGACY_CONTAINER),
             CONFIG_IDF_TARGET, DeviceSerial(), app == nullptr ? "unknown" : app->version,
             transport_info);
    SendFrame(sequence, "OK", payload);
}

#include "pxadb/pxadb_interaction_handler.inc"

void SendInfo(unsigned long sequence) {
    const esp_app_desc_t* app = esp_app_get_description();
#if CONFIG_PXA_ENABLED
    const auto catalog_status = pxa_host_package_catalog_status();
#endif
    char payload[1024] = {};
    snprintf(payload, sizeof(payload), "target=%s;serial=%s;version=%s;free_heap=%u;pxa=%s",
             CONFIG_IDF_TARGET, DeviceSerial(),
             app == nullptr ? "unknown" : app->version,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
#if CONFIG_PXA_ENABLED
             catalog_status == PXA_STATUS_OK ? "ready" :
             catalog_status == PXA_STATUS_WOULD_BLOCK ? "starting" : "unavailable"
#else
             "disabled"
#endif
    );
#if CONFIG_PXA_ENABLED
    const size_t capability_offset = strlen(payload);
    snprintf(payload + capability_offset, sizeof(payload) - capability_offset,
             ";package_directory_adopt=1;package_receive=1;package_stream=2;board=%s;pxa_version=%s;pxa_core=%u.%u;permission_policy=%u",
             PXA_FIRMWARE_BOARD, PXA_VERSION_STRING,
             static_cast<unsigned>(PXA_CORE_VERSION_MAJOR),
             static_cast<unsigned>(PXA_CORE_VERSION_MINOR),
             static_cast<unsigned>(PXA_ENABLE_PERMISSIONS));
    pxa_sensor_config_t sensors = {};
    pxa_esp_sensor_configure(&sensors);
    size_t used = strlen(payload);
    snprintf(payload + used, sizeof(payload) - used, ";sensor_count=%u;sensors=",
             unsigned(sensors.descriptor_count));
    for (uint16_t i = 0; i < sensors.descriptor_count; ++i) {
        const pxa_bytes_t name = sensors.descriptors[i].semantic;
        bool valid = name.data && name.size && name.size <= 64;
        for (size_t j = 0; valid && j < name.size; ++j) {
            const uint8_t c = name.data[j];
            valid = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
        }
        used = strlen(payload);
        if (!valid || used + name.size + 400 >= sizeof(payload)) break;
        snprintf(payload + used, sizeof(payload) - used, "%s%.*s", i ? "," : "",
                 int(name.size), reinterpret_cast<const char*>(name.data));
    }
    pxa_volume_info_t storage={};
    if(catalog_status!=PXA_STATUS_WOULD_BLOCK &&
        pxa_esp_storage_resolve_volume(CONFIG_PXA_MOUNT_POINT,&storage)==PXA_STATUS_OK &&
        // INFO drives upload admission. Its free-space value must include
        // recent uninstalls and filesystem writes, not a cached mount sample.
        // This runs on the PXADB worker, outside the application Host path.
        pxa_esp_storage_refresh_volume(storage.mount_epoch)==PXA_STATUS_OK &&
        pxa_esp_storage_resolve_volume(CONFIG_PXA_MOUNT_POINT,&storage)==PXA_STATUS_OK &&
        (storage.space_known&3)==3 && storage.free_bytes<=storage.total_bytes){
        const size_t used=strlen(payload);
        snprintf(payload+used,sizeof(payload)-used,";storage_total=%" PRIu64 ";storage_used=%" PRIu64 ";storage_free=%" PRIu64,
                 storage.total_bytes,storage.total_bytes-storage.free_bytes,storage.free_bytes);
    }
#endif
#if CONFIG_PXADB_TEST_CONTROL
    if (TestControlAvailable()) {
        uint16_t width, height;
        TestControlDisplaySize(width, height);
        const size_t used = strlen(payload);
        snprintf(payload + used, sizeof(payload) - used,
                 ";width=%u;height=%u;debug_max_pointers=%u;debug_controller_mask=%u",
                 unsigned(width), unsigned(height),
                 unsigned(s_test_control.max_pointers), s_test_control.inject_controller ? 4095u : 0u);
    }
    if (TestControlAvailable() && s_test_control.presentation_fps_x10 != nullptr) {
        const size_t used = strlen(payload);
        snprintf(payload + used, sizeof(payload) - used, ";presentation_fps_x10=%u",
                 static_cast<unsigned>(s_test_control.presentation_fps_x10(s_test_control.context)));
    }
#if CONFIG_PXA_ENABLED
    bool guest_maintenance, guest_watchdog;
    pxa_host_guest_timers(&guest_maintenance, &guest_watchdog);
    const size_t timer_offset = strlen(payload);
    snprintf(payload + timer_offset, sizeof(payload) - timer_offset,
             ";guest_maintenance=%u;guest_watchdog=%u",
             unsigned(guest_maintenance), unsigned(guest_watchdog));
#endif
#endif
    // Bind measurements and panic addresses to the exact running ELF without
    // resetting the device or reading its application partition over UART.
    char elf_sha256[65] = {};
    if (app != nullptr) {
        // The IDF panic helper can expose only CONFIG_APP_RETRIEVE_LEN_ELF_SHA
        // characters. The image description always carries the full digest.
        static constexpr char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < sizeof(app->app_elf_sha256); ++i) {
            elf_sha256[i * 2] = hex[app->app_elf_sha256[i] >> 4];
            elf_sha256[i * 2 + 1] = hex[app->app_elf_sha256[i] & 15];
        }
    }
    const size_t identity_offset = strlen(payload);
    snprintf(payload + identity_offset, sizeof(payload) - identity_offset,
             ";elf_sha256=%s;pxadb_stack_bytes=%u;pxadb_stack_min_free=%u", elf_sha256,
             static_cast<unsigned>(kTaskStackSize),
             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    SendFrame(sequence, "OK", payload);
}

void SendRuntimeInfo(unsigned long sequence) {
#if CONFIG_PXA_ENABLED
    pxa_host_runtime_info_t info = {};
    if (!pxa_host_runtime_info(&info) || !info.artifact_kinds) {
        // Host initialization can still be in progress. Missing data stays
        // unknown; querying capabilities must never initialize a Guest engine.
        SendFrame(sequence,"OK","schema=0;reason=runtime_not_initialized");
        return;
    }
    char payload[kMaxFramePayload] = {};
    for (size_t i=0;i<info.activation.service_count;++i) {
        const auto& service = info.services[i];
        char features[24];
        if (info.unknown_features & (UINT32_C(1) << i))
            snprintf(features,sizeof(features),"unknown");
        else snprintf(features,sizeof(features),"%" PRIu64,service.features);
        snprintf(payload,sizeof(payload),"id=%u;version=%u.%u;features=%s",
                 unsigned(service.service),unsigned(service.version.major),
                 unsigned(service.version.minor),features);
        SendFrame(sequence,"DATA",payload);
    }
    const char* kinds = (info.artifact_kinds & (1u << PXA_ARTIFACT_WASM))
        ? ((info.artifact_kinds & (1u << PXA_ARTIFACT_AOT)) ? "1,2" : "1") : "2";
    const int length = snprintf(payload,sizeof(payload),
        "schema=1;core=%u.%u;target=%.*s;engine=%.*s;engine_abi=%.*s;memory_model=%u;artifact_kinds=%s;artifact_features=%" PRIu64 ";execution_models=%" PRIu32 ";manifest_max=%u.%u;service_count=%u",
        unsigned(info.activation.core_version.major),unsigned(info.activation.core_version.minor),
        int(info.host.target.size),reinterpret_cast<const char*>(info.host.target.data),
        int(info.host.engine.size),reinterpret_cast<const char*>(info.host.engine.data),
        int(info.host.engine_abi.size),reinterpret_cast<const char*>(info.host.engine_abi.data),
        unsigned(info.host.memory_model),kinds,info.host.supported_features,
        info.activation.execution_models,unsigned(info.manifest_major),unsigned(info.manifest_minor),
        unsigned(info.activation.service_count));
    SendFrame(sequence,length < 0 || size_t(length) >= sizeof(payload) ? "ERR" : "OK",
              length < 0 || size_t(length) >= sizeof(payload) ? "runtime_capabilities_too_large" : payload);
#else
    SendFrame(sequence,"ERR","runtime_capabilities_unavailable");
#endif
}

void SendMemory(unsigned long sequence, bool finish = true) {
    char payload[kMaxFramePayload] = {};
    const uint32_t internal_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    int count = snprintf(payload, sizeof(payload),
        "scope=heap;sram_total=%u;sram_free=%u;sram_min=%u;sram_largest=%u;"
        "psram_total=%u;psram_free=%u;psram_min=%u;psram_largest=%u",
        static_cast<unsigned>(heap_caps_get_total_size(internal_caps)),
        static_cast<unsigned>(heap_caps_get_free_size(internal_caps)),
        static_cast<unsigned>(heap_caps_get_minimum_free_size(internal_caps)),
        static_cast<unsigned>(heap_caps_get_largest_free_block(internal_caps)),
        static_cast<unsigned>(heap_caps_get_total_size(MALLOC_CAP_SPIRAM)),
        static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
        static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM)),
        static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
    if (count <= 0 || static_cast<size_t>(count) >= sizeof(payload) ||
        !SendFrame(sequence, "DATA", payload)) return;
#if CONFIG_PXA_ENABLED
    pxa_host_resource_memory_snapshot_t budget = {};
    if (pxa_host_resource_memory_snapshot(&budget)) {
        count = snprintf(payload, sizeof(payload),
            "scope=budget;internal=%u;external=%u;peak_internal=%u;peak_external=%u;"
            "temporary_peak_internal=%u;temporary_peak_external=%u;fixed=%u;"
            "denied=%llu;allocation_failures=%llu",
            static_cast<unsigned>(budget.current[0]),
            static_cast<unsigned>(budget.current[1]),
            static_cast<unsigned>(budget.peak[0]),
            static_cast<unsigned>(budget.peak[1]),
            static_cast<unsigned>(budget.temporary_peak[0]),
            static_cast<unsigned>(budget.temporary_peak[1]),
            static_cast<unsigned>(budget.fixed_bytes),
            static_cast<unsigned long long>(budget.denied),
            static_cast<unsigned long long>(budget.allocation_failures));
        if (count <= 0 || static_cast<size_t>(count) >= sizeof(payload) ||
            !SendFrame(sequence, "DATA", payload)) return;
        static constexpr const char* kinds[] = {
            "raster", "image", "audio", "temporary", "metadata", "frame"};
        static_assert(sizeof(kinds) / sizeof(kinds[0]) == PXA_MEMORY_KINDS);
        for (unsigned kind = 0; kind < PXA_MEMORY_KINDS; ++kind) {
            count = snprintf(payload, sizeof(payload),
                "scope=kind;name=%s;internal=%u;external=%u", kinds[kind],
                static_cast<unsigned>(budget.by_kind[kind][0]),
                static_cast<unsigned>(budget.by_kind[kind][1]));
            if (count <= 0 || static_cast<size_t>(count) >= sizeof(payload) ||
                !SendFrame(sequence, "DATA", payload)) return;
        }
    }
    pxa_esp_surface_memory_info_t surface = {};
    pxa_esp_surface_memory_snapshot(&surface);
    count = snprintf(payload, sizeof(payload),
        "scope=surface;frame=%u;scratch=%u;mailbox=%u;probe=%u;peak_total=%u",
        static_cast<unsigned>(surface.frame_bytes),
        static_cast<unsigned>(surface.scratch_bytes),
        static_cast<unsigned>(surface.mailbox_bytes),
        static_cast<unsigned>(surface.probe_bytes),
        static_cast<unsigned>(surface.peak_total_bytes));
    if (count <= 0 || static_cast<size_t>(count) >= sizeof(payload) ||
        !SendFrame(sequence, "DATA", payload)) return;
#endif
    if (finish) SendFrame(sequence, "OK", "");
}

#if CONFIG_PXADB_TEST_CONTROL
bool ParseUnsigned(const char* text, uint32_t maximum, uint32_t* value) {
    if (text == nullptr || value == nullptr || text[0] == '-') return false;
    char* end = nullptr;
    const unsigned long parsed = strtoul(text, &end, 10);
    if (end == text || *end != '\0' || parsed > maximum)
        return false;
    *value = static_cast<uint32_t>(parsed);
    return true;
}

#if CONFIG_PXA_ENABLED
void HandlePerf(unsigned long sequence, char* const* arguments,
                size_t argument_count) {
#if PXADB_S31_COUNTERS
    if (argument_count == 2 && strcmp(arguments[0], "COUNTERS") == 0) {
        if (CurrentSession().transport == Transport::kLan || !TestControlAvailable()) {
            SendFrame(sequence, "ERR", "counters_require_local_test_control");
            return;
        }
        SendS31Counters(sequence, arguments[1], SendFrame);
        return;
    }
#endif
#if PXA_RENDER_PGO_GENERATE
    if (argument_count == 1 && strcmp(arguments[0], "PGO") == 0) {
        if (CurrentSession().transport == Transport::kLan || !TestControlAvailable()) {
            SendFrame(sequence, "ERR", "pgo_requires_local_test_control");
            return;
        }
        SendRenderProfile(sequence, SendFrame);
        return;
    }
#endif
#if CONFIG_PXADB_TEST_CONTROL && CONFIG_PXA_RENDER_ACCEL_SELF_TEST
    if (argument_count == 1 && strcmp(arguments[0], "ACCELTEST") == 0) {
        if (!TestControlAvailable()) { SendFrame(sequence, "ERR", "test_control_unavailable"); return; }
        const bool passed = pxa_render_accel_self_test();
        SendFrame(sequence, passed ? "OK" : "ERR", passed ? "render_accel_self_test=passed" : "render_accel_self_test=failed");
        return;
    }
#endif
    if (argument_count == 1 && strcmp(arguments[0], "FPS") == 0) {
#if CONFIG_PXADB_TEST_CONTROL
        if (TestControlAvailable() && s_test_control.presentation_fps_x10 != nullptr) {
            char payload[64] = {};
            snprintf(payload,sizeof(payload),"presentation_fps_x10=%u",
                     static_cast<unsigned>(s_test_control.presentation_fps_x10(s_test_control.context)));
            SendFrame(sequence,"OK",payload);
            return;
        }
#endif
        SendFrame(sequence,"ERR","presentation_fps_unavailable");
        return;
    }
    if (argument_count == 1 && strcmp(arguments[0], "INPUT") == 0) {
        // Drain the existing counters at explicit test-window boundaries.
        // This does not enable display logging, change settings or allocate.
        pxa_esp_surface_input_metrics_t metrics = {};
        pxa_esp_surface_take_input_metrics(&metrics);
        auto send_stage = [&](const char* stage, uint64_t total, uint32_t count,
                              uint32_t p95, uint32_t maximum) {
            char payload[kMaxFramePayload] = {};
            const int length = snprintf(payload, sizeof(payload),
                "%s_total_us=%llu;%s_count=%u;%s_p95_us=%u;%s_max_us=%u",
                stage, static_cast<unsigned long long>(total), stage,
                static_cast<unsigned>(count), stage, static_cast<unsigned>(p95),
                stage, static_cast<unsigned>(maximum));
            return length > 0 && static_cast<size_t>(length) < sizeof(payload) &&
                SendFrame(sequence, "DATA", payload);
        };
        if (!send_stage("guest", metrics.sample_to_guest_total_us,
                        metrics.sample_to_guest_count,
                        metrics.sample_to_guest_p95_us,
                        metrics.sample_to_guest_max_us) ||
            !send_stage("present", metrics.sample_to_present_total_us,
                        metrics.sample_to_present_count,
                        metrics.sample_to_present_p95_us,
                        metrics.sample_to_present_max_us) ||
            !send_stage("visible", metrics.sample_to_visible_total_us,
                        metrics.sample_to_visible_count,
                        metrics.sample_to_visible_p95_us,
                        metrics.sample_to_visible_max_us)) return;
        SendFrame(sequence, "OK", "");
        return;
    }
    if (argument_count == 1 && strcmp(arguments[0], "START") == 0) {
        SendFrame(sequence, pxa_esp_surface_perf_start() ? "OK" : "ERR",
                  "recording");
        return;
    }
    if (argument_count == 2 && strcmp(arguments[0], "START") == 0 &&
        strcmp(arguments[1], "display") == 0) {
        SendFrame(sequence, pxa_esp_surface_perf_start_display() ? "OK" : "ERR",
                  "recording_display");
        return;
    }
    if (argument_count == 1 && strcmp(arguments[0], "STOP") == 0) {
        pxa_esp_surface_perf_info_t info = {};
        if (!pxa_esp_surface_perf_stop(&info)) {
            SendFrame(sequence, "ERR", "not_recording");
            return;
        }
        char payload[kMaxFramePayload] = {};
        snprintf(payload, sizeof(payload),
                 "capacity=%u;raster=%u;present=%u;raster_overflow=%u;"
                 "present_overflow=%u;list_min=%u;list_max=%u;"
                 "pixels_min=%u;pixels_max=%u;surface_changed=%u;"
                 "completed=%u;window_us=%u;display=%u;"
                 "max_gap_us=%u;first_us=%u;tail_us=%u",
                 PXA_ESP_SURFACE_PERF_CAPACITY,
                 static_cast<unsigned>(info.raster_count),
                 static_cast<unsigned>(info.present_interval_count),
                 static_cast<unsigned>(info.raster_overflow),
                 static_cast<unsigned>(info.present_interval_overflow),
                 static_cast<unsigned>(info.list_min_bytes),
                 static_cast<unsigned>(info.list_max_bytes),
                 static_cast<unsigned>(info.covered_min_pixels),
                 static_cast<unsigned>(info.covered_max_pixels),
                 static_cast<unsigned>(info.surface_changed),
                 static_cast<unsigned>(info.completed_frames),
                 static_cast<unsigned>(info.window_us),
                 static_cast<unsigned>(info.display_mode),
                 static_cast<unsigned>(info.max_interval_us),
                 static_cast<unsigned>(info.first_delay_us),
                 static_cast<unsigned>(info.tail_delay_us));
        SendFrame(sequence, "OK", payload);
        return;
    }
    if (argument_count == 1 && strcmp(arguments[0], "CLEAR") == 0) {
        pxa_esp_surface_perf_clear();
        SendFrame(sequence, "OK", "cleared");
        return;
    }
    if (argument_count == 3 && strcmp(arguments[0], "READ") == 0) {
        pxa_esp_surface_perf_kind_t kind;
        uint32_t offset = 0;
        uint32_t values[16] = {};
        uint32_t count = 0;
        if (strcmp(arguments[1], "raster") == 0)
            kind = PXA_ESP_SURFACE_PERF_RASTER;
        else if (strcmp(arguments[1], "present") == 0)
            kind = PXA_ESP_SURFACE_PERF_PRESENT_INTERVAL;
        else {
            SendFrame(sequence, "ERR", "invalid_kind");
            return;
        }
        if (!ParseUnsigned(arguments[2], PXA_ESP_SURFACE_PERF_CAPACITY,
                           &offset) ||
            !pxa_esp_surface_perf_read(kind, offset, values, 16, &count)) {
            SendFrame(sequence, "ERR", "invalid_read");
            return;
        }
        char payload[kMaxFramePayload] = {};
        int length = snprintf(payload, sizeof(payload), "offset=%u;count=%u;values=",
                              static_cast<unsigned>(offset),
                              static_cast<unsigned>(count));
        for (uint32_t index = 0; index < count && length > 0 &&
                                 static_cast<size_t>(length) < sizeof(payload);
             ++index) {
            length += snprintf(payload + length, sizeof(payload) - length,
                               "%s%u", index == 0 ? "" : ",",
                               static_cast<unsigned>(values[index]));
        }
        if (length <= 0 || static_cast<size_t>(length) >= sizeof(payload))
            SendFrame(sequence, "ERR", "read_overflow");
        else
            SendFrame(sequence, "OK", payload);
        return;
    }
    SendFrame(sequence, "ERR", "invalid_perf_command");
}
#endif

bool InputSessionActive(const InputCommand& command) {
    return command.session_id < kSessionCount && s_sessions[command.session_id].active.load() &&
           s_sessions[command.session_id].generation.load() == command.session_generation;
}

void SendInputAck(const InputCommand& command, const char* status) {
    if (!command.request_sequence || !InputSessionActive(command)) return;
    auto& session = s_sessions[command.session_id];
    char payload[112] = {};
    snprintf(payload, sizeof(payload),
             "event=%u;device_us=%" PRIu64 ";log_ms=%u;status=%s",
             static_cast<unsigned>(command.event_sequence),
             static_cast<uint64_t>(esp_timer_get_time()),
             static_cast<unsigned>(esp_log_timestamp()), status);
    SendFrameTo(session, command.request_sequence, "OK", payload, command.session_generation);
}

bool QueueInput(const InputCommand& requested, const char** error) {
    InputCommand command = requested;
    InputCommand replaced = {};
    PointerState next_state;
    MailboxPushResult result = MailboxPushResult::kFull;
    bool valid = true;
    portENTER_CRITICAL(&s_input_lock);
    if (s_input_cancel_pending.load() || (command.kind != InputCommandKind::kSync &&
        s_input_owner != kNoSession && s_input_owner != command.session_id)) {
        portEXIT_CRITICAL(&s_input_lock);
        *error = "input_session_busy";
        return false;
    }
    next_state = s_accepted_pointer;
    if (command.kind == InputCommandKind::kPointer) {
        valid = command.pointer_id < s_test_control.max_pointers &&
                next_state.Apply(command.pointer_action, command.pointer_id);
    } else if (command.kind == InputCommandKind::kTap ||
               command.kind == InputCommandKind::kSwipe) {
        valid = !next_state.pressed();
    } else if (command.kind == InputCommandKind::kCancel) {
        next_state.Reset();
    } else if (command.kind == InputCommandKind::kKey) {
        next_state.Reset();
    }
    if (valid) {
        result = s_input_mailbox.Push(command, &replaced);
        if (result != MailboxPushResult::kFull) {
            s_accepted_pointer = next_state;
            if (command.kind != InputCommandKind::kSync) s_input_owner = command.session_id;
        }
    }
    portEXIT_CRITICAL(&s_input_lock);
    if (!valid) {
        *error = "invalid_pointer_state";
        return false;
    }
    if (result == MailboxPushResult::kFull) {
        *error = "input_queue_full";
        return false;
    }
    if (replaced.event_sequence != 0) SendInputAck(replaced, "replaced");
    xSemaphoreGive(s_input_signal);
    return true;
}

void QueueSessionCancel(uint8_t session = kNoSession) {
    struct Caller {
        Caller() { s_input_cancel_callers.fetch_add(1); }
        ~Caller() { s_input_cancel_callers.fetch_sub(1); }
    } caller;
    if (!s_running.load()) return;
    portENTER_CRITICAL(&s_input_lock);
    const bool owned = session == kNoSession || s_input_owner == session;
    if (owned) s_input_cancel_pending.store(true);
    portEXIT_CRITICAL(&s_input_lock);
    if (owned && s_input_signal) xSemaphoreGive(s_input_signal);
}

void HandleSystemInputTakeover(void*) {
    if (s_running.load()) QueueSessionCancel();
}

bool ParsePoint(const char* x_text, const char* y_text, uint16_t width,
                uint16_t height, uint16_t* x, uint16_t* y) {
    uint32_t parsed_x = 0;
    uint32_t parsed_y = 0;
    if (!ParseUnsigned(x_text, UINT16_MAX, &parsed_x) ||
        !ParseUnsigned(y_text, UINT16_MAX, &parsed_y) ||
        !CoordinateInBounds(static_cast<uint16_t>(parsed_x),
                            static_cast<uint16_t>(parsed_y), width, height)) {
        return false;
    }
    *x = static_cast<uint16_t>(parsed_x);
    *y = static_cast<uint16_t>(parsed_y);
    return true;
}

void SendInputCapabilities(unsigned long sequence) {
    if (!TestControlAvailable()) {
        SendFrame(sequence, "ERR", "input_unavailable");
        return;
    }
    if (!CurrentSession().active.load()) { SendFrame(sequence, "ERR", "hello_required"); return; }
    char payload[256] = {};
    uint16_t width, height;
    TestControlDisplaySize(width, height);
    TestControlInputState state = {};
    const bool physical_known = s_test_control.physical_input_state &&
        s_test_control.physical_input_state(s_test_control.context, &state);
    snprintf(payload, sizeof(payload),
             "protocol=1;width=%d;height=%d;max_pointers=%u;keys=back,home,volume-up,volume-down;coordinates=logical;controller_mask=%u;physical_state=%s;physical_buttons=%lu;physical_active=%u",
             static_cast<int>(width),
             static_cast<int>(height),
             static_cast<unsigned>(s_test_control.max_pointers),
             s_test_control.inject_controller ? 4095u : 0u,
             physical_known ? "available" : "unavailable",
             static_cast<unsigned long>(state.physical_buttons), unsigned(state.physical_active));
    SendFrame(sequence, "OK", payload);
}

void HandleInput(unsigned long sequence, char* const* arguments,
                 size_t argument_count) {
    if (!CurrentSession().active.load()) { SendFrame(sequence, "ERR", "hello_required"); return; }
    if (argument_count == 0 || arguments[0] == nullptr) {
        SendFrame(sequence, "ERR", "invalid_input");
        return;
    }
    if (strcmp(arguments[0], "CAPABILITIES") == 0) {
        SendInputCapabilities(sequence);
        return;
    }
    if (!TestControlAvailable()) {
        SendFrame(sequence, "ERR", "input_unavailable");
        return;
    }
    uint16_t width, height;
    TestControlDisplaySize(width, height);
    InputCommand command;
    command.session_id = CurrentSessionIndex();
    command.session_generation = CurrentSession().generation.load();
    command.request_sequence = static_cast<uint32_t>(sequence);
    command.event_sequence = s_next_input_event.fetch_add(1);

    const bool pointer = strcmp(arguments[0], "POINTER") == 0 ||
                         strcmp(arguments[0], "TOUCH") == 0;
    if (pointer) {
        if (argument_count < 4) {
            SendFrame(sequence, "ERR", "invalid_pointer");
            return;
        }
        command.kind = InputCommandKind::kPointer;
        if (strcmp(arguments[1], "DOWN") == 0) {
            command.pointer_action = PointerAction::kDown;
        } else if (strcmp(arguments[1], "MOVE") == 0) {
            command.pointer_action = PointerAction::kMove;
        } else if (strcmp(arguments[1], "UP") == 0) {
            command.pointer_action = PointerAction::kUp;
        } else if (strcmp(arguments[1], "CANCEL") == 0) {
            command.pointer_action = PointerAction::kCancel;
        } else {
            SendFrame(sequence, "ERR", "invalid_pointer_action");
            return;
        }
        if (!ParsePoint(arguments[2], arguments[3], width, height,
                        &command.x, &command.y)) {
            SendFrame(sequence, "ERR", "pointer_out_of_bounds");
            return;
        }
        if (argument_count >= 5) {
            uint32_t id = 0;
            if (!ParseUnsigned(arguments[4], UINT8_MAX, &id)) {
                SendFrame(sequence, "ERR", "invalid_pointer_id");
                return;
            }
            command.pointer_id = static_cast<uint8_t>(id);
        }
    } else if (strcmp(arguments[0], "TAP") == 0) {
        command.kind = InputCommandKind::kTap;
        command.duration_ms = kDefaultTapDurationMs;
        if (argument_count != 3 ||
            !ParsePoint(arguments[1], arguments[2], width, height,
                        &command.x, &command.y)) {
            SendFrame(sequence, "ERR", "invalid_tap");
            return;
        }
    } else if (strcmp(arguments[0], "SWIPE") == 0) {
        command.kind = InputCommandKind::kSwipe;
        uint32_t duration = 0;
        uint32_t steps = kDefaultSwipeSteps;
        if ((argument_count != 6 && argument_count != 7) ||
            !ParsePoint(arguments[1], arguments[2], width, height,
                        &command.x, &command.y) ||
            !ParsePoint(arguments[3], arguments[4], width, height,
                        &command.end_x, &command.end_y) ||
            !ParseUnsigned(arguments[5], UINT16_MAX, &duration) ||
            duration == 0 ||
            (argument_count == 7 &&
             !ParseUnsigned(arguments[6], kMaximumSwipeSteps, &steps)) ||
            steps == 0) {
            SendFrame(sequence, "ERR", "invalid_swipe");
            return;
        }
        command.duration_ms = static_cast<uint16_t>(duration);
        command.steps = static_cast<uint8_t>(steps);
    } else if (strcmp(arguments[0], "KEY") == 0) {
        command.kind = InputCommandKind::kKey;
        if (argument_count != 2) {
            SendFrame(sequence, "ERR", "invalid_key");
            return;
        }
        if (strcmp(arguments[1], "BACK") == 0) {
            command.key = InputKey::kBack;
        } else if (strcmp(arguments[1], "HOME") == 0) {
            command.key = InputKey::kHome;
        } else if (strcmp(arguments[1], "VOLUME-UP") == 0) {
            command.key = InputKey::kVolumeUp;
        } else if (strcmp(arguments[1], "VOLUME-DOWN") == 0) {
            command.key = InputKey::kVolumeDown;
        } else {
            SendFrame(sequence, "ERR", "invalid_key");
            return;
        }
    } else if (strcmp(arguments[0], "CONTROLLER") == 0) {
        uint32_t controller = 0, connected = 0, buttons = 0;
        if (!s_test_control.inject_controller || argument_count != 4 ||
            !ParseUnsigned(arguments[1], 0, &controller) ||
            !ParseUnsigned(arguments[2], 1, &connected) ||
            !ParseUnsigned(arguments[3], 4095, &buttons) ||
            (!connected && buttons)) {
            SendFrame(sequence, "ERR", "invalid_controller_state");
            return;
        }
        command.kind = InputCommandKind::kController;
        command.controller = static_cast<uint8_t>(controller);
        command.connected = connected != 0;
        command.buttons = buttons;
    } else if (strcmp(arguments[0], "CANCEL") == 0) {
        command.kind = InputCommandKind::kCancel;
    } else if (strcmp(arguments[0], "SYNC") == 0) {
        command.kind = InputCommandKind::kSync;
    } else {
        SendFrame(sequence, "ERR", "invalid_input_kind");
        return;
    }

    const char* error = nullptr;
    if (!QueueInput(command, &error)) SendFrame(sequence, "ERR", error);
}

bool Sha256Bytes(CaptureBytes bytes, char output[65]) {
    uint8_t digest[32] = {};
    size_t digest_length = 0;
    if (!bytes.valid() || output == nullptr) return false;
    // PSA copies input into private memory unless exclusive buffers are
    // enabled. A one-shot capture hash therefore reserved an entire JPEG (or
    // RGB565 frame) in internal SRAM. Bound each copy without weakening the
    // digest or changing mbedTLS allocation policy for other services.
    psa_hash_operation_t operation = PSA_HASH_OPERATION_INIT;
    bool success = psa_hash_setup(&operation, PSA_ALG_SHA_256) == PSA_SUCCESS;
    for (size_t offset = 0; success && offset < bytes.size;) {
        const auto chunk = bytes.chunk(offset, kScreenshotChunkSize);
        success = psa_hash_update(&operation, chunk.data, chunk.size) == PSA_SUCCESS;
        offset += chunk.size;
    }
    if (success)
        success = psa_hash_finish(&operation, digest, sizeof(digest),
                                  &digest_length) == PSA_SUCCESS;
    if (!success) {
        psa_hash_abort(&operation);
        return false;
    }
    if (digest_length != sizeof(digest)) return false;
    for (size_t index = 0; index < sizeof(digest); ++index) {
        snprintf(output + index * 2, 65 - index * 2, "%02x", digest[index]);
    }
    return true;
}

bool SendCaptureFrames(unsigned long sequence, CaptureBytes bytes, const char* format,
                       const TestControlCaptureInfo& info,
                       uint32_t stride_bytes) {
    const size_t byte_count = bytes.size;
    char sha256[65] = {};
    if (!Sha256Bytes(bytes, sha256)) return false;
    char metadata[kMaxFramePayload] = {};
    if (stride_bytes != 0) {
        snprintf(metadata, sizeof(metadata),
                 "format=%s;width=%u;height=%u;stride=%u;orientation=logical;frame_id=%" PRIu64 ";device_us=%" PRIu64 ";source=%s;bytes=%u;sha256=%s",
                 format, static_cast<unsigned>(info.width),
                 static_cast<unsigned>(info.height),
                 static_cast<unsigned>(stride_bytes), info.frame_id,
                 info.completed_timestamp_us, info.source,
                 static_cast<unsigned>(byte_count), sha256);
    } else {
        snprintf(metadata, sizeof(metadata),
                 "format=%s;width=%u;height=%u;orientation=logical;frame_id=%" PRIu64 ";device_us=%" PRIu64 ";source=%s;bytes=%u;sha256=%s",
                 format, static_cast<unsigned>(info.width),
                 static_cast<unsigned>(info.height), info.frame_id,
                 info.completed_timestamp_us, info.source,
                 static_cast<unsigned>(byte_count), sha256);
    }
    if (!SendFrame(sequence, "META", metadata)) return false;
    int64_t last_yield_us = esp_timer_get_time();
    for (size_t offset = 0; offset < byte_count;) {
        const auto slice = bytes.chunk(offset, kScreenshotChunkSize);
        char encoded[kScreenshotChunkSize * 2] = {};
        size_t encoded_length = 0;
        if (mbedtls_base64_encode(
                reinterpret_cast<unsigned char*>(encoded), sizeof(encoded) - 1,
                &encoded_length,
                slice.data, slice.size) != 0)
            return false;
        encoded[encoded_length] = '\0';
        char chunk[kScreenshotChunkSize * 2 + 16] = {};
        const int chunk_length = snprintf(chunk, sizeof(chunk), "%u\t%s",
                                          static_cast<unsigned>(offset),
                                          encoded);
        if (chunk_length <= 0 ||
            static_cast<size_t>(chunk_length) >= sizeof(chunk) ||
            !SendFrame(sequence, "DATA", chunk))
            return false;
        offset += slice.size;
        if (esp_timer_get_time() - last_yield_us >= 20000) {
            vTaskDelay(1);
            last_yield_us = esp_timer_get_time();
        }
    }
    return SendFrame(sequence, "OK", "");
}

void SendJpegSelfTest(unsigned long sequence) {
    uint8_t* encoded = nullptr;
    size_t size = 0;
    JpegEncodeStats stats;
    if (!MakeJpegSelfTest(&encoded, &size, &stats)) {
        SendFrame(sequence, "ERR", "jpeg_selftest_encode_failed");
        return;
    }
    char details[96];
    snprintf(details, sizeof(details), "attempts=%u;capacity=%u;bytes=%u",
             static_cast<unsigned>(stats.attempts), static_cast<unsigned>(stats.capacity),
             static_cast<unsigned>(size));
    SendFrame(sequence, "JPEGTEST", details);
    TestControlCaptureInfo info;
    info.width = info.height = 256;
    info.stride_bytes = 512;
    info.completed_timestamp_us = static_cast<uint64_t>(esp_timer_get_time());
    info.source = "codec-self-test";
    if (!SendCaptureFrames(sequence, {encoded, size}, "jpeg", info, 0))
        ESP_LOGE(kTag, "PXADB JPEG self-test transmit failed");
    heap_caps_free(encoded);
}

void SendScreenshot(unsigned long sequence, bool after_present, bool jpeg, bool gray4) {
    const uint64_t requested_us = static_cast<uint64_t>(esp_timer_get_time());
    if (s_last_capture_us != 0 &&
        requested_us - s_last_capture_us <
            static_cast<uint64_t>(kCaptureMinimumIntervalMs) * 1000u) {
        SendFrame(sequence, "ERR", "screenshot_rate_limited");
        return;
    }
    s_last_capture_us = requested_us;
    if (!TestControlAvailable()) {
        SendFrame(sequence, "ERR", "screenshot_unavailable");
        return;
    }
    uint16_t width, height;
    TestControlDisplaySize(width, height);
    if (gray4) {
        if (s_test_control.capture_gray4_rle == nullptr) {
            SendFrame(sequence, "ERR", "screenshot_gray4_unavailable");
            return;
        }
        const size_t stride = (size_t(width) + 1) / 2;
        const size_t capacity = stride * height * 2;
        auto* bytes = static_cast<uint8_t*>(heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        size_t count = 0;
        TestControlCaptureInfo info;
        const bool ready = bytes && s_test_control.capture_gray4_rle(
            s_test_control.context, bytes, capacity, &count, after_present, &info);
        if (!ready || !count || count > capacity || info.width != width ||
            info.height != height || info.stride_bytes != stride) {
            if (bytes) heap_caps_free(bytes);
            SendFrame(sequence, "ERR", "screenshot_failed");
            return;
        }
        if (!SendCaptureFrames(sequence, {bytes, count}, "gray4-rle", info, stride))
            ESP_LOGE(kTag, "PXADB gray4 screenshot transmit failed");
        heap_caps_free(bytes);
        return;
    }
    const size_t pixel_count = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (!pixel_count || pixel_count > SIZE_MAX / sizeof(uint16_t)) {
        SendFrame(sequence, "ERR", "screenshot_layout_changed");
        return;
    }
    const size_t byte_count = pixel_count * sizeof(uint16_t);
    // DMA encoders can read directly from a cache-line-aligned snapshot.
    // Preserve the vendor software encoder's 16-byte alignment otherwise.
    const size_t alignment = jpeg && s_test_control.try_encode_jpeg ? 128 : 16;
    auto* pixels = static_cast<uint16_t*>(heap_caps_aligned_alloc(
        alignment, byte_count, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    TestControlCaptureInfo info;
    struct Storage {
        uint16_t* parts[64]{};
        ~Storage() {
            for (auto* part : parts) {
                if (!part) break;
                heap_caps_free(part);
            }
        }
    } storage;
    const size_t rows = std::min<size_t>(height, std::max<size_t>(16, (height + 63) / 64));
    const Rgb565Bands bands{storage.parts, 1 + (height - 1) / rows, rows, width, height};
    if (!pixels && !jpeg && s_test_control.capture_rgb565_bands) {
        for (size_t index = 0; index < bands.count; ++index) {
            storage.parts[index] = static_cast<uint16_t*>(heap_caps_malloc(
                bands.rows(index) * width * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (!storage.parts[index]) break;
        }
    }
    if (!pixels && !bands.valid()) {
        ESP_LOGW(kTag, "Capture allocation failed: frame=%u largest_psram=%u",
                 unsigned(byte_count), unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
        SendFrame(sequence, "ERR", "screenshot_no_memory");
        return;
    }
    const bool captured = pixels
        ? s_test_control.capture_rgb565(s_test_control.context, pixels, pixel_count, after_present, &info)
        : s_test_control.capture_rgb565_bands(s_test_control.context, bands, after_present, &info);
    if (!captured) {
        heap_caps_free(pixels);
        SendFrame(sequence, "ERR", "screenshot_failed");
        return;
    }
    if (info.width != static_cast<uint32_t>(width) ||
        info.height != static_cast<uint32_t>(height) ||
        info.stride_bytes != info.width * sizeof(uint16_t)) {
        heap_caps_free(pixels);
        SendFrame(sequence, "ERR", "screenshot_layout_changed");
        return;
    }
    if (jpeg) {
        uint8_t* encoded = nullptr;
        size_t encoded_size = 0;
        const bool encoded_ok =
            EncodeCaptureJpeg(pixels, info, &encoded, &encoded_size, nullptr, &s_test_control);
        heap_caps_free(pixels);
        if (!encoded_ok) {
            SendFrame(sequence, "ERR", "screenshot_encode_failed");
            return;
        }
        if (!SendCaptureFrames(sequence, {encoded, encoded_size}, "jpeg", info, 0))
            ESP_LOGE(kTag, "PXADB JPEG screenshot transmit failed");
        heap_caps_free(encoded);
        return;
    }
    const CaptureBytes raw{reinterpret_cast<const uint8_t*>(pixels), byte_count, pixels ? nullptr : &bands};
    if (!SendCaptureFrames(sequence, raw, "rgb565le", info, info.stride_bytes))
        ESP_LOGE(kTag, "PXADB screenshot transmit failed");
    heap_caps_free(pixels);
}

void SendUiInspection(unsigned long sequence) {
#if CONFIG_PXA_ENABLED
    size_t bytes = 0;
    const pxa_status_t status = pxa_host_inspect_ui(nullptr, 0, &bytes);
    if (status == PXA_STATUS_RESOURCE_LIMIT || bytes > 256u * 1024u) {
        SendFrame(sequence, "ERR", "ui_inspection_too_large");
        return;
    }
    if (status != PXA_STATUS_OK) {
        SendFrame(sequence, "ERR", "ui_inspection_unavailable");
        return;
    }
    if (!bytes || bytes > 256u * 1024u) {
        SendFrame(sequence, "ERR", "ui_inspection_too_large");
        return;
    }
    const size_t capacity = bytes + 1;
    auto* json = static_cast<char*>(heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!json) json = static_cast<char*>(heap_caps_malloc(capacity, MALLOC_CAP_8BIT));
    if (!json) {
        SendFrame(sequence, "ERR", "no_memory");
        return;
    }
    if (pxa_host_inspect_ui(json, capacity, &bytes) != PXA_STATUS_OK)
        SendFrame(sequence, "ERR", "ui_inspection_changed");
    else {
        TestControlCaptureInfo info;
        info.source = "retained-ui";
        if (!SendCaptureFrames(sequence, {reinterpret_cast<const uint8_t*>(json), bytes}, "json", info, 0))
            ESP_LOGE(kTag, "PXADB UI inspection transmit failed");
    }
    heap_caps_free(json);
#else
    SendFrame(sequence, "ERR", "ui_inspection_unavailable");
#endif
}
#else
void HandleInput(unsigned long sequence, char* const*, size_t) {
    SendFrame(sequence, "ERR", "test_control_disabled");
}

void SendScreenshot(unsigned long sequence, bool, bool, bool) {
    SendFrame(sequence, "ERR", "test_control_disabled");
}
void SendUiInspection(unsigned long sequence) {
    SendFrame(sequence, "ERR", "test_control_disabled");
}
#endif

void SendPackages(unsigned long sequence) {
#if CONFIG_PXA_ENABLED
    const size_t capacity =
        std::min(pxa_host_package_count(), kPxaPackageListCapacity);
    if (capacity == 0) {
        SendFrame(sequence, "OK", "");
        return;
    }
    auto* apps = static_cast<pxa_host_package_info_t*>(heap_caps_calloc(
        capacity, sizeof(pxa_host_package_info_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (apps == nullptr) {
        SendFrame(sequence, "ERR", "package_list_memory_unavailable");
        return;
    }

    const size_t count = pxa_host_list_packages(apps, capacity);
    bool sent = true;
    for (size_t index = 0; index < count; ++index) {
        const pxa_host_package_info_t& app = apps[index];
        char payload[kMaxFramePayload] = {};
        snprintf(payload, sizeof(payload), "%s\t%s\t%s\tbuiltin=%u;installed=%u;staged=%u;enabled=%u;active=%u;archived=%u;ambiguous=%u;volume=%llu",
                 app.id, app.name, app.version, static_cast<unsigned>(app.built_in),
                 static_cast<unsigned>(app.installed), static_cast<unsigned>(app.staged),
                 static_cast<unsigned>(app.enabled), static_cast<unsigned>(app.active),static_cast<unsigned>(app.archived),
                 static_cast<unsigned>(app.ambiguous),static_cast<unsigned long long>(app.mount_epoch));
        if (!SendFrame(sequence, "PKG", payload)) {
            sent = false;
            break;
        }
#if CONFIG_IDF_TARGET_ESP32S31
        // Leave time for media and Wi-Fi work between bursts on a busy UART.
        if ((index & 3u) == 3u && index + 1 < count && TransportIsUart(CurrentSession().transport))
            vTaskDelay(1);
#endif
    }
    heap_caps_free(apps);
    if (sent) SendFrame(sequence, "OK", "");
#else
    SendFrame(sequence, "ERR", "pxa_disabled");
#endif
}

bool IsQualifiedIdentity(const char* identity) {
    if(identity==nullptr || strlen(identity)<66 || identity[64]!=':' || !IsSafeIdentity(identity+65))return false;
    for(unsigned i=0;i<64;++i)if(!((identity[i]>='0'&&identity[i]<='9')||(identity[i]>='a'&&identity[i]<='f')))return false;
    return true;
}
bool IsPackageQuery(const char* identity) {
    return IsSafeIdentity(identity) || IsQualifiedIdentity(identity);
}
void HandlePackagePaths(unsigned long sequence,const char* identity) {
#if CONFIG_PXA_ENABLED
    if(!IsQualifiedIdentity(identity)){SendFrame(sequence,"ERR","qualified_identity_required");return;}
    char private_root[160],media[140],mount[128],payload[kMaxFramePayload];
    auto status=pxa_host_app_storage_paths(identity,private_root,sizeof(private_root),media,sizeof(media));
    const size_t prefix=strlen(CONFIG_PXA_MOUNT_POINT);
    if(status!=0 || strncmp(private_root,CONFIG_PXA_MOUNT_POINT,prefix) || private_root[prefix]!='/') {
        SendFrame(sequence,"ERR","storage_paths_unavailable");return;
    }
    snprintf(payload,sizeof(payload),"private\t%s",private_root+prefix+1);
    if(!SendFrame(sequence,"PATH",payload))return;
    if(pxa_esp_storage_media_mount(mount,sizeof(mount))!=PXA_STATUS_OK) {
        SendFrame(sequence,"OK","media=unavailable");return;
    }
    int n=snprintf(payload,sizeof(payload),"media\t%s%s%s",mount,*mount?"/":"",media);
    if(n<0 || size_t(n)>=sizeof(payload)){SendFrame(sequence,"ERR","storage_path_too_long");return;}
    if(SendFrame(sequence,"PATH",payload))SendFrame(sequence,"OK","media=ready");
#else
    (void)identity;SendFrame(sequence,"ERR","pxa_disabled");
#endif
}
void HandleVolumes(unsigned long sequence) {
#if CONFIG_PXA_ENABLED
    pxa_volume_info_t* volumes=static_cast<pxa_volume_info_t*>(heap_caps_calloc(
        PXA_ESP_STORAGE_MAX_VOLUMES,sizeof(pxa_volume_info_t),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
    if(volumes==nullptr) {SendFrame(sequence,"ERR","volume_snapshot_unavailable");return;}
    const size_t count=pxa_esp_storage_volumes(volumes,PXA_ESP_STORAGE_MAX_VOLUMES);
    for(size_t i=0;i<count && i<PXA_ESP_STORAGE_MAX_VOLUMES;++i) {
        auto& volume=volumes[i];
        char path[PXA_ESP_STORAGE_PATH_BYTES]={};
        // The response includes both the absolute path and its relative suffix.
        char payload[2 * sizeof(path) + sizeof(volume.name) + 256]={};
        (void)pxa_esp_storage_refresh_volume(volume.mount_epoch);
        (void)pxa_esp_storage_volume(volume.mount_epoch,&volume);
        (void)pxa_esp_storage_volume_path(volume.mount_epoch,path,sizeof(path));
        const size_t root_length=strlen(kPxaMountPoint);
        const char *relative=!strcmp(path,kPxaMountPoint)?".":
            (!strncmp(path,kPxaMountPoint,root_length) && path[root_length]=='/'?path+root_length+1:"");
        snprintf(payload,sizeof(payload),"epoch=%" PRIu64 ";capabilities=%" PRIu64
            ";free=%" PRIu64 ";known=%u;ambiguous=%u;path=%s;name=%s;relative=%s;state=%u;unit=%u;private_bytes=%" PRIu64 ";stream_max_fast=%u",
            volume.mount_epoch,volume.capabilities,volume.free_bytes,
            unsigned(volume.space_known),unsigned(volume.ambiguous),path,volume.name,relative,
            unsigned(volume.state),unsigned(volume.allocation_unit),pxa_host_package_private_capacity(),
            unsigned(StreamFastLimit(volume.capabilities)));
        if(!SendFrame(sequence,"DATA",payload)) {heap_caps_free(volumes);return;}
    }
    heap_caps_free(volumes);SendFrame(sequence,"OK","");
#else
    SendFrame(sequence,"ERR","pxa_disabled");
#endif
}
void SendNetworkInfo(unsigned long sequence) {
    esp_netif_t *netif=esp_netif_get_default_netif();esp_netif_ip_info_t info={};
    if(!netif || !esp_netif_is_netif_up(netif) || esp_netif_get_ip_info(netif,&info)!=ESP_OK || !info.ip.addr) {
        SendFrame(sequence,"ERR","network_unavailable");return;
    }
    char payload[96];snprintf(payload,sizeof(payload),"ipv4=" IPSTR ";netmask=" IPSTR,
        IP2STR(&info.ip),IP2STR(&info.netmask));
    SendFrame(sequence,"OK",payload);
}
void HandlePackageInstallVolume(unsigned long sequence,const char* epoch_text,const char* source_text) {
#if CONFIG_PXA_ENABLED
    char relative[kFsPathLength]={},source[kFsAbsolutePathLength]={},*end=nullptr;
    errno=0;const unsigned long long epoch=epoch_text?strtoull(epoch_text,&end,10):0;
    if(errno || end==epoch_text || *end || epoch_text[0]=='-' ||
        !DecodeFsPath(source_text,relative,sizeof(relative),source,sizeof(source))) {
        SendFrame(sequence,"ERR","invalid_install_placement");return;
    }
    const bool owned=CurrentSession().upload.stream && CurrentSession().upload.stream_epoch;
    if(owned && (CurrentSession().upload.remaining || CurrentSession().upload.stream_epoch!=epoch || strcmp(source,CurrentSession().upload.destination))) {
        SendFrame(sequence,"ERR","stream_install_not_ready");return;
    }
    BeginInstallUi(PXA_DEBUG_INSTALL_WRITE);
    const int32_t status=pxa_host_install_package_file_on_volume(source,uint64_t(epoch));
    EndInstallUi(status);
    if(owned)AbortFileUpload();
    char payload[64]={};snprintf(payload,sizeof(payload),"install_status=%" PRId32,status);
    SendFrame(sequence,status==0?"OK":"ERR",payload);
#else
    (void)epoch_text;(void)source_text;SendFrame(sequence,"ERR","pxa_disabled");
#endif
}
void HandlePackageCacheImport(unsigned long sequence,const char* owner,const char* encoded) {
#if CONFIG_PXA_ENABLED
    char relative[kFsPathLength]={},source[kFsAbsolutePathLength]={},token[20]={};
    if(!IsQualifiedIdentity(owner) || !DecodeFsPath(encoded,relative,sizeof(relative),source,sizeof(source))) {
        SendFrame(sequence,"ERR","invalid_cache_import");return;
    }
    const int32_t status=pxa_host_import_cached_package_file(source,owner,token,sizeof(token));
    char payload[96]={};snprintf(payload,sizeof(payload),"cache_status=%" PRId32 ";token=%s",status,token);
    SendFrame(sequence,status==0?"OK":"ERR",payload);
#else
    (void)owner;(void)encoded;SendFrame(sequence,"ERR","pxa_disabled");
#endif
}
void SendPendingLogs();
void HandlePackageMoveVolume(unsigned long sequence,const char *epoch_text,const char *identity,bool resume) {
#if CONFIG_PXA_ENABLED
    char *end=nullptr;errno=0;
    unsigned long long epoch=epoch_text?strtoull(epoch_text,&end,10):0;
    if(!epoch_text || errno || end==epoch_text || *end || epoch_text[0]=='-' || !epoch || !IsQualifiedIdentity(identity)) {
        SendFrame(sequence,"ERR","invalid_move_placement");return;
    }
    struct Progress { unsigned long sequence;int64_t next_log_us; } progress{sequence,0};
    const int32_t status=pxa_host_move_package_volume_with_progress(identity,uint64_t(epoch),resume,
        [](void* context,uint8_t phase) {
            auto* state=static_cast<Progress*>(context);
            if(phase==1)SendFrame(state->sequence,"PROGRESS","transfer_phase=copying");
            const int64_t now=esp_timer_get_time();
            if(phase || now>=state->next_log_us) {SendPendingLogs();state->next_log_us=now+100000;}
        },&progress);
    char payload[64]={};snprintf(payload,sizeof(payload),"move_status=%" PRId32,status);
    SendFrame(sequence,status==0?"OK":"ERR",payload);
#else
    (void)epoch_text;(void)identity;(void)resume;SendFrame(sequence,"ERR","pxa_disabled");
#endif
}
void HandlePackageMoveData(unsigned long sequence,const char* from,const char* to) {
#if CONFIG_PXA_ENABLED
    if(!IsQualifiedIdentity(from) || !IsQualifiedIdentity(to)) {
        SendFrame(sequence,"ERR","qualified_identity_required");return;
    }
    auto status=pxa_host_move_app_data(from,to);
    char response[64];snprintf(response,sizeof(response),"data_move_status=%ld",long(status));
    SendFrame(sequence,status==0?"OK":"ERR",response);
#else
    (void)from;(void)to;SendFrame(sequence,"ERR","pxa_disabled");
#endif
}

void HandlePermissions(unsigned long sequence,char* const* arguments,size_t count) {
#if CONFIG_PXA_ENABLED
    if((count!=1 && count!=3) || !IsPackageQuery(arguments[0])) {
        SendFrame(sequence,"ERR","invalid_permission_command");return;
    }
    if(count==3) {
        char* end=nullptr;errno=0;
        const unsigned long index=strtoul(arguments[1],&end,10);
        if(errno || end==arguments[1] || *end || arguments[1][0]=='-' || index>=64 ||
            (strcmp(arguments[2],"allow") && strcmp(arguments[2],"deny"))) {
            SendFrame(sequence,"ERR","invalid_permission_decision");return;
        }
        const bool success=pxa_host_set_app_permission(arguments[0],size_t(index),!strcmp(arguments[2],"allow"));
        SendFrame(sequence,success?"OK":"ERR",success?"":"permission_update_failed");return;
    }
    const size_t capacity=pxa_host_list_app_permissions(arguments[0],nullptr,0);
    if(capacity>64) {SendFrame(sequence,"ERR","permission_limit");return;}
    auto* permissions=capacity?static_cast<pxa_host_app_permission_t*>(heap_caps_calloc(
        capacity,sizeof(pxa_host_app_permission_t),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)):nullptr;
    if(capacity && !permissions) {SendFrame(sequence,"ERR","permission_snapshot_unavailable");return;}
    const size_t listed=capacity?pxa_host_list_app_permissions(arguments[0],permissions,capacity):0;
    for(size_t i=0;i<listed;++i) {
        char payload[2*PXA_HOST_PERMISSION_TEXT_MAX+80];
        snprintf(payload,sizeof(payload),"%u\t%s\t%s\trequired=%u;granted=%u",unsigned(i),
            permissions[i].name,permissions[i].scope,unsigned(permissions[i].required),unsigned(permissions[i].granted));
        if(!SendFrame(sequence,"PERMISSION",payload)) {heap_caps_free(permissions);return;}
    }
    heap_caps_free(permissions);SendFrame(sequence,"OK","");
#else
    (void)arguments;(void)count;SendFrame(sequence,"ERR","pxa_disabled");
#endif
}

void HandlePackageAction(unsigned long sequence, const char* action, const char* identity) {
#if CONFIG_PXA_ENABLED
    if (!IsPackageQuery(identity)) {
        SendFrame(sequence, "ERR", "invalid_identity");
        return;
    }
    pxa_host_app_action_t requested_action;
    if (strcmp(action, "install") == 0) {
        requested_action = PXA_HOST_APP_ACTION_INSTALL;
    } else if (strcmp(action, "archive") == 0) {
        requested_action = PXA_HOST_APP_ACTION_ARCHIVE;
    } else if (strcmp(action, "uninstall") == 0) {
        requested_action = PXA_HOST_APP_ACTION_UNINSTALL;
    } else if (strcmp(action, "enable") == 0) {
        requested_action = PXA_HOST_APP_ACTION_ENABLE;
    } else if (strcmp(action, "disable") == 0) {
        requested_action = PXA_HOST_APP_ACTION_DISABLE;
    } else if (strcmp(action, "clear-data") == 0) {
        requested_action = PXA_HOST_APP_ACTION_CLEAR_DATA;
    } else {
        SendFrame(sequence, "ERR", "invalid_package_action");
        return;
    }
    if (!pxa_host_ready()) {
        SendFrame(sequence, "ERR", "pxa_unavailable");
    } else {
        const bool installing=requested_action==PXA_HOST_APP_ACTION_INSTALL;
        if(installing) {
            const char* separator = strrchr(identity, ':');
            BeginInstallUi(PXA_DEBUG_INSTALL_WRITE,0,0,separator?separator+1:identity);
        }
        const bool success = pxa_host_manage_app(requested_action, identity);
        if(installing)EndInstallUi(success?PXA_STATUS_OK:PXA_STATUS_IO_ERROR);
        SendFrame(sequence, success ? "OK" : "ERR", success ? "" : "package_action_failed");
    }
#else
    (void)action;
    (void)identity;
    SendFrame(sequence, "ERR", "pxa_disabled");
#endif
}

void HandlePackageRun(unsigned long sequence, const char* identity) {
#if CONFIG_PXA_ENABLED
    if (!IsPackageQuery(identity)) {
        SendFrame(sequence, "ERR", "invalid_identity");
        return;
    }
    if (!pxa_host_ready()) {
        SendFrame(sequence, "ERR", "pxa_unavailable");
        return;
    }
    const bool success = pxa_host_request_launch(identity);
    SendFrame(sequence, success ? "OK" : "ERR",
              success ? "launch_queued" : "package_launch_failed");
#else
    (void)identity;
    SendFrame(sequence, "ERR", "pxa_disabled");
#endif
}

void HandlePackageStop(unsigned long sequence, const char* identity) {
#if CONFIG_PXA_ENABLED
    if (!IsPackageQuery(identity)) {
        SendFrame(sequence, "ERR", "invalid_identity");
        return;
    }
    if (!pxa_host_ready()) {
        SendFrame(sequence, "ERR", "pxa_unavailable");
        return;
    }
    const auto status = pxa_host_request_stop_status(identity);
    const char* message = status == PXA_STATUS_OK ? "stop_queued" :
                          status == PXA_STATUS_BUSY ? "stop_queue_busy" :
                          status == PXA_STATUS_NOT_FOUND ? "package_not_running" :
                          status == PXA_STATUS_BAD_STATE ? "ambiguous_identity" :
                          "stop_unavailable";
    SendFrame(sequence, status == PXA_STATUS_OK ? "OK" : "ERR", message);
#else
    (void)identity;
    SendFrame(sequence, "ERR", "pxa_disabled");
#endif
}

void HandlePackageDeploy(unsigned long sequence, const char* identity) {
#if CONFIG_PXA_ENABLED
    if (!IsPackageQuery(identity)) {
        SendFrame(sequence, "ERR", "invalid_identity");
        return;
    }
    if (!pxa_host_ready()) {
        SendFrame(sequence, "ERR", "pxa_unavailable");
        return;
    }
    pxa_host_package_deploy_result_t result = {};
    ESP_LOGI(kTag, "Package deploy started: %s stack_free=%uB", identity,
             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    const char* separator = strrchr(identity, ':');
    BeginInstallUi(PXA_DEBUG_INSTALL_WRITE,0,0,separator?separator+1:identity);
    const bool success = pxa_host_deploy_package_detailed(identity, &result);
    EndInstallUi(success?PXA_STATUS_OK:result.status?result.status:PXA_STATUS_IO_ERROR);
    ESP_LOGI(kTag,
             "Package deploy finished: %s success=%u stage=%s status=%" PRId32
             " stack_free=%uB",
             identity, static_cast<unsigned>(success), result.stage,
             result.status,
             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    if (success) {
        SendFrame(sequence, "OK", "");
        return;
    }
    char error[96] = {};
    snprintf(error, sizeof(error), "package_deploy_failed;stage=%s;status=%" PRId32,
             result.stage[0] != '\0' ? result.stage : "unknown", result.status);
    SendFrame(sequence, "ERR", error);
#else
    (void)identity;
    SendFrame(sequence, "ERR", "pxa_disabled");
#endif
}

void SendLogHistory(unsigned long sequence) {
    if (kLogHistoryDepth == 0 || s_log_history == nullptr) return;
    size_t start = 0;
    size_t count = 0;
    portENTER_CRITICAL(&s_history_lock);
    start = s_log_history_start;
    count = s_log_history_count;
    portEXIT_CRITICAL(&s_history_lock);
    for (size_t index = 0; index < count; ++index) {
        LogRecord record = {};
        portENTER_CRITICAL(&s_history_lock);
        record = s_log_history[LogHistoryIndex(start + index)];
        portEXIT_CRITICAL(&s_history_lock);
        char payload[kMaxLogFramePayload] = {};
        const int length = snprintf(
            payload, sizeof(payload), "%u\t%.*s",
            static_cast<unsigned>(record.timestamp_ms),
            static_cast<int>(sizeof(record.message) - 1u), record.message);
        if (length <= 0 || static_cast<size_t>(length) >= sizeof(payload) ||
            !SendFrame(sequence, "LOG", payload))
            return;
    }
}

void ResetControlSession(bool connected) {
#if CONFIG_PXADB_TEST_CONTROL
    QueueSessionCancel(CurrentSessionIndex());
#endif
    if (CurrentSession().generation.fetch_add(1) == UINT32_MAX) CurrentSession().generation.store(1);
    CurrentSession().active.store(connected);
    CurrentSession().unlock_expiry_us.store(0);
    DisableLogCapture();
    if (CurrentSession().log_queue) xQueueReset(CurrentSession().log_queue);
    CurrentSession().dropped_logs.store(0);
    AbortTransfers();
}

void HandleCommand(char* line) {
    char* save = nullptr;
    char* protocol = strtok_r(line, " ", &save);
    char* sequence_text = strtok_r(nullptr, " ", &save);
    char* command = strtok_r(nullptr, " ", &save);
    char* arguments[10] = {};
    size_t argument_count = 0;
    while (argument_count < sizeof(arguments) / sizeof(arguments[0])) {
        char* value = strtok_r(nullptr, " ", &save);
        if (value == nullptr) break;
        arguments[argument_count++] = value;
    }
    char* argument = argument_count > 0 ? arguments[0] : nullptr;
    char* second_argument = argument_count > 1 ? arguments[1] : nullptr;
    char* third_argument = argument_count > 2 ? arguments[2] : nullptr;
    if (protocol == nullptr || sequence_text == nullptr || command == nullptr ||
        strcmp(protocol, kProtocol) != 0) {
        return;
    }
    char* end = nullptr;
    const unsigned long sequence = strtoul(sequence_text, &end, 10);
    if (end == sequence_text || *end != '\0') return;
    CurrentSession().last_activity_us.store(
        static_cast<uint64_t>(esp_timer_get_time()), std::memory_order_relaxed);

    if (!PackageTransfersReady(command, argument)) {
        SendFrame(sequence,"ERR","package_cleanup_pending");
        return;
    }

#if CONFIG_PXA_ENABLED
    if(pxa_install_input_blocked() &&
       (!strcmp(command,"REBOOT") || !strcmp(command,"POWEROFF") ||
        (!strcmp(command,"INPUT") && argument &&
         strcmp(argument,"CANCEL") && strcmp(argument,"SYNC")))) {
        SendFrame(sequence,"ERR","install_in_progress");
        return;
    }
#endif
    if (!AdmitMutation(sequence, command, argument)) return;
#if CONFIG_PXA_ENABLED
    const auto catalog_status = pxa_host_package_catalog_status();
    if (catalog_status != PXA_STATUS_OK &&
        (!strcmp(command, "PACKAGES") || !strcmp(command, "PACKAGE") ||
         !strcmp(command, "PERMISSIONS") || !strcmp(command, "FSINSTALL"))) {
        SendFrame(sequence, "ERR", catalog_status == PXA_STATUS_WOULD_BLOCK
            ? "package_catalog_starting" : "pxa_unavailable");
        return;
    }
#endif
    if (strcmp(command, "HELLO") == 0) {
        ResetControlSession(true);
        SendHello(sequence);
        ESP_LOGI(kTag, "PXADB %s control session connected", TransportName(CurrentSession().transport));
    } else if (strcmp(command, "BYE") == 0) {
        ResetControlSession(false);
        SendFrame(sequence, "OK", "disconnected");
        ESP_LOGI(kTag, "PXADB %s control session disconnected", TransportName(CurrentSession().transport));
    } else if (strcmp(command, "PING") == 0) {
        SendFrame(sequence, "OK", "pong");
    } else if (strcmp(command, "INTERACTION") == 0) {
        if (argument_count == 1 && strcmp(argument,"INFO") == 0) SendInteractionInfo(sequence);
        else SendFrame(sequence,"ERR","invalid_interaction_command");
    } else if (strcmp(command, "INFO") == 0) {
        SendInfo(sequence);
    } else if (strcmp(command,"RUNTIME") == 0) {
        if (argument_count == 1 && strcmp(argument,"INFO") == 0) SendRuntimeInfo(sequence);
        else SendFrame(sequence,"ERR","invalid_runtime_command");
    } else if (strcmp(command,"VOLUMES")==0) {
        HandleVolumes(sequence);
    } else if (strcmp(command, "UI") == 0) {
        if (argument_count == 1 && strcmp(argument, "INSPECT") == 0) SendUiInspection(sequence);
        else SendFrame(sequence, "ERR", "invalid_ui_command");
    } else if (strcmp(command, "MEMORY") == 0) {
        if (argument_count == 0) {
            SendMemory(sequence);
#if CONFIG_PXADB_TEST_CONTROL
        } else if (argument_count == 1 && strcmp(argument, "START") == 0) {
            // ESP-IDF records allocation minima, including allocations freed
            // between snapshots. No extra sampling buffer or task is needed.
            const esp_err_t result = heap_caps_monitor_local_minimum_free_size_start();
            SendFrame(sequence, result == ESP_OK ? "OK" : "ERR",
                      result == ESP_OK ? "minimum_scope=local" : "already_monitoring");
        } else if (argument_count == 1 && strcmp(argument, "STOP") == 0) {
            SendMemory(sequence, false);
            const esp_err_t result = heap_caps_monitor_local_minimum_free_size_stop();
            SendFrame(sequence, result == ESP_OK ? "OK" : "ERR",
                      result == ESP_OK ? "minimum_scope=boot" : "not_monitoring");
#endif
        } else {
            SendFrame(sequence, "ERR", "invalid_memory_command");
        }
#if CONFIG_PXA_ENABLED && CONFIG_PXADB_TEST_CONTROL
    } else if (strcmp(command, "IME") == 0) {
        if (argument_count == 0) {
            char selected[PXA_HOST_PACKAGE_ID_MAX]={};
            pxa_host_selected_input_method(selected,sizeof(selected));
            SendFrame(sequence,"SELECTED",selected);
            pxa_host_input_method_timing_t timing={}; pxa_host_input_method_timing(&timing);
            char metrics[448]; std::snprintf(metrics,sizeof(metrics),
                "count=%llu;queue_us=%llu;processing_us=%llu;queue_max_us=%llu;processing_max_us=%llu;"
                "provider_load_us=%llu;keyboard_drawn=%u;first_draw_ms=%u;candidates_ready=%u;candidates_ready_ms=%u;provider_steps=%u;provider_step_max_us=%u",
                (unsigned long long)timing.count,(unsigned long long)timing.queue_us,
                (unsigned long long)timing.processing_us,(unsigned long long)timing.queue_max_us,
                (unsigned long long)timing.processing_max_us,(unsigned long long)timing.provider_load_us,
                (unsigned)timing.keyboard_drawn,(unsigned)timing.first_draw_ms,
                (unsigned)timing.candidates_ready,(unsigned)timing.candidates_ready_ms,
                (unsigned)timing.provider_steps,(unsigned)timing.provider_step_max_us);
            SendFrame(sequence,"TIMING",metrics);
            const auto count=pxa_host_list_input_methods(nullptr,0);
            auto* methods=static_cast<pxa_host_input_method_info_t*>(
                std::calloc(count,sizeof(pxa_host_input_method_info_t)));
            if (methods) {
                const auto listed=pxa_host_list_input_methods(methods,count);
                for (size_t i=0;i<listed;++i) SendFrame(sequence,"METHOD",methods[i].identity);
                std::free(methods);
            }
            SendFrame(sequence,"OK","listed");
        } else if (argument_count==2 && strcmp(argument,"select")==0) {
            const char* identity=strcmp(second_argument,"builtin")==0 ? "" : second_argument;
            const bool success=pxa_host_select_input_method(identity);
            SendFrame(sequence,success ? "OK" : "ERR",success ? "selected" : "invalid_input_method");
        } else SendFrame(sequence,"ERR","invalid_ime_command");
    } else if (strcmp(command, "PERF") == 0) {
        HandlePerf(sequence, arguments, argument_count);
#endif
    } else if (strcmp(command, "LOGSUB") == 0) {
        CurrentSession().dropped_logs.store(0);
        EnableLogCapture();
        SendLogHistory(sequence);
        SendFrame(sequence, "OK", "subscribed");
    } else if (strcmp(command, "LOGUNSUB") == 0) {
        SendFrame(sequence, "OK", "unsubscribed");
        DisableLogCapture();
    } else if (strcmp(command, "PACKAGES") == 0) {
        SendPackages(sequence);
        ESP_LOGI(kTag, "Package list finished: stack_free=%uB",
                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    } else if(strcmp(command,"PERMISSIONS")==0) {
        HandlePermissions(sequence,arguments,argument_count);
    } else if (strcmp(command, "INPUT") == 0) {
        HandleInput(sequence, arguments, argument_count);
#if CONFIG_PXADB_TEST_CONTROL
    } else if (strcmp(command, "JPEGTEST") == 0 && argument_count == 0) {
        SendJpegSelfTest(sequence);
#endif
    } else if (strcmp(command, "SCREENSHOT") == 0) {
        bool jpeg = false;
        bool gray4 = false;
        bool after_present = false;
        bool valid = true;
        for (size_t index = 0; index < argument_count; ++index) {
            const char* value = arguments[index];
            if (strcmp(value, "JPEG") == 0 && !jpeg && !gray4) {
                jpeg = true;
            } else if (strcmp(value, "GRAY4") == 0 && !gray4 && !jpeg) {
                gray4 = true;
            } else if (strcmp(value, "AFTER_PRESENT") == 0 && !after_present) {
                after_present = true;
            } else if (index == 0 && value[0] >= '0' && value[0] <= '9') {
                /* Legacy screenshot quality argument; the device captures
                 * lossless RGB565 and JPEG uses its configured quality. */
            } else {
                valid = false;
                break;
            }
        }
        if (!valid) {
            SendFrame(sequence, "ERR", "invalid_screenshot_mode");
        } else {
            SendScreenshot(sequence, after_present, jpeg, gray4);
        }
    } else if (strcmp(command, "FSLIST") == 0 && argument != nullptr) {
        SendFsList(sequence, argument);
    } else if (strcmp(command, "FSGET") == 0 && argument != nullptr) {
        SendFsFile(sequence, argument);
    } else if (strcmp(command, "FSREAD") == 0 && argument != nullptr) {
        SendFsRead(sequence, argument, second_argument);
    } else if (strcmp(command, "FSSHA") == 0 && argument != nullptr) {
        SendFsDigest(sequence, argument);
    } else if (strcmp(command, "FSABORT") == 0) {
        AbortTransfers(true);
        SendFrame(sequence, "OK", "aborted");
#if CONFIG_PXA_ENABLED
    } else if (strcmp(command, "FSINSTALL") == 0 && argument && second_argument && third_argument) {
        StartFsStream(sequence, argument, second_argument, third_argument, arguments[3], arguments[4], arguments[5]);
    } else if (strcmp(command,"FSFETCH")==0 && argument) {
        FetchFsStream(sequence,argument);
#endif
    } else if (strcmp(command,"NETINFO")==0) {
        SendNetworkInfo(sequence);
    } else if (strcmp(command, "FSPUT") == 0 && argument != nullptr && second_argument != nullptr) {
        StartFsUpload(sequence, argument, second_argument, third_argument);
    } else if (strcmp(command, "FSDATA") == 0 && argument != nullptr) {
        WriteFsUpload(sequence, argument, second_argument);
    } else if (strcmp(command, "FSDATA2") == 0) {
        if (argument != nullptr && second_argument != nullptr && third_argument != nullptr)
            WriteFsUpload(sequence, argument, third_argument, second_argument);
        else
            SendFrame(sequence, "ERR", "invalid_file_chunk");
    } else if (strcmp(command, "FSBULK") == 0) {
        StartFsBulk(sequence, argument, second_argument, third_argument);
    } else if (strcmp(command, "FSFAST") == 0) {
        StartFsFast(sequence, argument);
    } else if (strcmp(command, "FSMKDIR") == 0 && argument != nullptr) {
        MakeFsDirectory(sequence, argument);
    } else if (strcmp(command, "FSMOVE") == 0 && argument != nullptr && second_argument != nullptr) {
        MoveExternalFile(sequence, argument, second_argument);
    } else if (strcmp(command,"FSCOPY")==0 && argument!=nullptr && second_argument!=nullptr) {
        MoveExternalFile(sequence,argument,second_argument,true);
    } else if (strcmp(command, "FSRM") == 0 && argument != nullptr) {
        RemoveFsPath(sequence, argument);
    } else if (strcmp(command, "FSRMTREE") == 0 && argument != nullptr) {
        RemoveFsTree(sequence, argument);
    } else if (strcmp(command, "FSUNLOCK") == 0) {
        HandleFsUnlock(sequence, argument);
    } else if (strcmp(command, "FSLOCK") == 0) {
        HandleFsLock(sequence);
    } else if (strcmp(command,"PACKAGE")==0 && argument!=nullptr &&
               strcmp(argument,"install-volume")==0 && second_argument!=nullptr && third_argument!=nullptr) {
        HandlePackageInstallVolume(sequence,second_argument,third_argument);
    } else if (strcmp(command,"PACKAGE")==0 && argument!=nullptr &&
               strcmp(argument,"cache-import")==0 && second_argument!=nullptr && third_argument!=nullptr) {
        HandlePackageCacheImport(sequence,second_argument,third_argument);
    } else if (strcmp(command,"PACKAGE")==0 && argument!=nullptr &&
               strcmp(argument,"move")==0 && second_argument!=nullptr) {
#if CONFIG_PXA_ENABLED
        const bool accepted=IsQualifiedIdentity(second_argument) && pxa_host_request_move_package(second_argument);
        SendFrame(sequence,accepted?"OK":"ERR",accepted?"queued":"app_move_unavailable");
#else
        SendFrame(sequence,"ERR","pxa_disabled");
#endif
    } else if (strcmp(command,"PACKAGE")==0 && argument!=nullptr &&
               strcmp(argument,"move-resources")==0 && second_argument!=nullptr) {
#if CONFIG_PXA_ENABLED
        const bool accepted=IsQualifiedIdentity(second_argument) && pxa_host_request_move_resources(second_argument);
        SendFrame(sequence,accepted?"OK":"ERR",accepted?"queued":"resource_move_unavailable");
#else
        SendFrame(sequence,"ERR","pxa_disabled");
#endif
    } else if (strcmp(command,"PACKAGE")==0 && argument!=nullptr &&
               (strcmp(argument,"move-volume")==0 || strcmp(argument,"resume-volume")==0) &&
               second_argument!=nullptr && third_argument!=nullptr) {
        HandlePackageMoveVolume(sequence,second_argument,third_argument,strcmp(argument,"resume-volume")==0);
    } else if (strcmp(command, "PACKAGE") == 0 && argument != nullptr &&
               strcmp(argument, "paths") == 0 && second_argument != nullptr) {
        HandlePackagePaths(sequence,second_argument);
    } else if (strcmp(command, "PACKAGE") == 0 && argument != nullptr &&
               strcmp(argument, "move-data") == 0 && second_argument != nullptr && third_argument != nullptr) {
        HandlePackageMoveData(sequence,second_argument,third_argument);
    } else if (!strcmp(command, "PACKAGE") && argument && !strcmp(argument, "receive-progress")) {
#if CONFIG_PXA_ENABLED
        char* size_end = nullptr;
        errno = 0;
        const uint64_t total = second_argument ? strtoull(second_argument, &size_end, 10) : 0;
        char name[PXA_DEBUG_INSTALL_NAME_CAPACITY]={}, version[PXA_DEBUG_INSTALL_VERSION_CAPACITY]={};
        if (argument_count < 2 || argument_count > 4 || errno || !total ||
            second_argument[0] == '-' || *size_end) {
            SendFrame(sequence, "ERR", "invalid_package_size");
        } else if (!DecodeInstallLabel(third_argument,name,sizeof(name)) ||
                   !DecodeInstallLabel(arguments[3],version,sizeof(version))) {
            SendFrame(sequence, "ERR", "invalid_install_metadata");
        } else if (CurrentSession().install_ui || FileUploadActive()) {
            SendFrame(sequence, "ERR", "install_in_progress");
        } else {
            CurrentSession().package_staging = true;
            CurrentSession().install_total = total;
            BeginInstallUi(PXA_DEBUG_INSTALL_RECEIVE, 0, total, name, version);
            SendFrame(sequence, "OK", "");
        }
#else
        SendFrame(sequence, "ERR", "pxa_disabled");
#endif
    } else if (strcmp(command, "PACKAGE") == 0 && argument != nullptr &&
               strcmp(argument, "publish") == 0 && second_argument != nullptr) {
#if CONFIG_PXA_ENABLED
        const bool success = IsSafeIdentity(second_argument) &&
                             pxa_host_publish_package_transfer(second_argument);
        SendFrame(sequence, success ? "OK" : "ERR", success ? "published" : "package_publish_failed");
#else
        SendFrame(sequence, "ERR", "pxa_disabled");
#endif
    } else if (strcmp(command, "PACKAGE") == 0 && argument != nullptr &&
               strcmp(argument, "deploy") == 0 && second_argument != nullptr) {
        HandlePackageDeploy(sequence, second_argument);
    } else if (strcmp(command, "PACKAGE") == 0 && argument != nullptr &&
               strcmp(argument, "run") == 0 && second_argument != nullptr) {
        HandlePackageRun(sequence, second_argument);
    } else if (strcmp(command, "PACKAGE") == 0 && argument != nullptr &&
               strcmp(argument, "stop") == 0 && second_argument != nullptr) {
        HandlePackageStop(sequence, second_argument);
    } else if (strcmp(command, "PACKAGE") == 0 && argument != nullptr && second_argument != nullptr) {
        HandlePackageAction(sequence, argument, second_argument);
    } else if (strcmp(command, "REBOOT") == 0) {
        SendFrame(sequence, "OK", "rebooting");
        vTaskDelay(pdMS_TO_TICKS(20));
        esp_restart();
    } else if (strcmp(command, "POWEROFF") == 0) {
        if (!PowerControlAvailable()) {
            SendFrame(sequence, "ERR", "poweroff_not_supported");
        } else {
            SendFrame(sequence, "OK", "powering_off");
            vTaskDelay(pdMS_TO_TICKS(20));
            if (!s_power_control.power_off(s_power_control.context))
                ESP_LOGE(kTag, "Board rejected PXADB power-off request");
        }
    } else {
        SendFrame(sequence, "ERR", "unknown_command");
    }
    if (!strcmp(command, "PACKAGE") && argument &&
        (!strcmp(argument, "publish") || !strcmp(argument, "deploy") ||
         !strcmp(argument, "install") || !strcmp(argument, "install-volume") ||
         !strcmp(argument, "cache-import"))) {
        // A single session can stage multiple receiving paths. Retire any
        // unpublished ones when a terminal request releases its lease.
        AbortTransfers();
    }
    ReleaseMutationIfIdle();
}

void SendPendingLogs() {
    if (!CurrentSession().log_subscribed.load() || CurrentSession().log_queue == nullptr) return;
    const uint32_t dropped = CurrentSession().dropped_logs.exchange(0);
    if (dropped > 0) {
        char payload[64] = {};
        snprintf(payload, sizeof(payload), "dropped=%u", static_cast<unsigned>(dropped));
        SendFrame(0, "DROP", payload);
    }
    for (int index = 0; index < 4; ++index) {
        LogRecord record = {};
        if (xQueueReceive(CurrentSession().log_queue, &record, 0) != pdTRUE) break;
        char payload[kMaxLogFramePayload] = {};
        const int length = snprintf(
            payload, sizeof(payload), "%u\t%.*s",
            static_cast<unsigned>(record.timestamp_ms),
            static_cast<int>(sizeof(record.message) - 1u), record.message);
        if (length <= 0 || static_cast<size_t>(length) >= sizeof(payload) ||
            !SendFrame(0, "LOG", payload))
            break;
    }
}

#if CONFIG_PXADB_TEST_CONTROL
bool TakeInput(InputCommand* command) {
    bool taken = false;
    portENTER_CRITICAL(&s_input_lock);
    taken = s_input_mailbox.Take(command);
    portEXIT_CRITICAL(&s_input_lock);
    return taken;
}

void ResetAcceptedPointer() {
    portENTER_CRITICAL(&s_input_lock);
    s_accepted_pointer.Reset();
    portEXIT_CRITICAL(&s_input_lock);
}

bool ExecutePointer(PointerState* state, uint16_t* delivered,
                    PointerAction action, uint16_t x,
                    uint16_t y, uint8_t pointer_id) {
    if (!TestControlAvailable() || state == nullptr || delivered == nullptr ||
        pointer_id >= s_test_control.max_pointers) return false;
    return DeliverPointer(*state, *delivered, s_test_control, action, x, y,
                          pointer_id);
}

bool CancelPointers(PointerState* state, uint16_t* delivered) {
    bool success = true;
    while (state->pressed()) {
        const uint8_t id = state->pointer_id();
        if (!ExecutePointer(state, delivered, PointerAction::kCancel, 0, 0, id)) {
            // Clear local ownership even if a disconnected adapter rejects it.
            (void)state->Apply(PointerAction::kCancel, id);
            *delivered &= ~(uint16_t{1} << id);
            success = false;
        }
    }
    return success;
}

void DelayUntil(TickType_t target) {
    constexpr TickType_t kMaximumSlice = pdMS_TO_TICKS(20);
    while (s_running.load() && !s_input_cancel_pending.load()) {
        const TickType_t now = xTaskGetTickCount();
        if (now >= target) return;
        const TickType_t remaining = target - now;
        vTaskDelay(remaining < kMaximumSlice ? remaining : kMaximumSlice);
    }
}

bool ExecuteInput(const InputCommand& command, PointerState* pointer,
                  uint16_t* delivered) {
    if (s_input_cancel_pending.load()) return false;
    if (command.kind == InputCommandKind::kPointer) {
        return ExecutePointer(pointer, delivered,
                              command.pointer_action, command.x, command.y,
                              command.pointer_id);
    }
    if (command.kind == InputCommandKind::kCancel) {
        if (s_test_control.cancel_controller)
            s_test_control.cancel_controller(s_test_control.context);
        return CancelPointers(pointer, delivered);
    }
    if (command.kind == InputCommandKind::kController) {
        return s_test_control.inject_controller &&
            s_test_control.inject_controller(s_test_control.context,
                command.controller, command.connected, command.buttons);
    }
    if (command.kind == InputCommandKind::kKey) {
        if (s_test_control.cancel_controller)
            s_test_control.cancel_controller(s_test_control.context);
        if (!CancelPointers(pointer, delivered)) {
            return false;
        }
        TestControlKey key = TestControlKey::kBack;
        switch (command.key) {
            case InputKey::kBack:
                key = TestControlKey::kBack;
                break;
            case InputKey::kHome:
                key = TestControlKey::kHome;
                break;
            case InputKey::kVolumeUp:
                key = TestControlKey::kVolumeUp;
                break;
            case InputKey::kVolumeDown:
                key = TestControlKey::kVolumeDown;
                break;
        }
        return s_test_control.route_key(s_test_control.context, key);
    }
    if (command.kind == InputCommandKind::kSync) return true;

    if (pointer->pressed() ||
        !ExecutePointer(pointer, delivered, PointerAction::kDown,
                        command.x, command.y, command.pointer_id)) {
        return false;
    }
    if (command.kind == InputCommandKind::kTap) {
        const TickType_t target = xTaskGetTickCount() +
                                  pdMS_TO_TICKS(command.duration_ms);
        DelayUntil(target);
        if (s_input_cancel_pending.load()) return false;
        return ExecutePointer(pointer, delivered, PointerAction::kUp,
                              command.x, command.y, command.pointer_id);
    }

    const TickType_t started = xTaskGetTickCount();
    for (uint16_t step = 1; step <= command.steps && s_running.load() && !s_input_cancel_pending.load(); ++step) {
        const TickType_t target = started + pdMS_TO_TICKS(
            static_cast<uint32_t>(command.duration_ms) * step / command.steps);
        DelayUntil(target);
        if (s_input_cancel_pending.load()) return false;
        const uint16_t x = InterpolateCoordinate(
            command.x, command.end_x, step, command.steps);
        const uint16_t y = InterpolateCoordinate(
            command.y, command.end_y, step, command.steps);
        if (!ExecutePointer(pointer, delivered, PointerAction::kMove,
                            x, y, command.pointer_id)) {
            return false;
        }
    }
    return !s_input_cancel_pending.load() && ExecutePointer(pointer, delivered, PointerAction::kUp,
                          command.end_x, command.end_y, command.pointer_id);
}

void PxadbInputTask(void*) {
    PointerState pointer;
    bool controller_active = false;
    uint16_t delivered = 0;
    uint64_t last_activity_us = static_cast<uint64_t>(esp_timer_get_time());
    while (s_running.load()) {
        (void)xSemaphoreTake(s_input_signal, pdMS_TO_TICKS(50));
        InputCommand command;
        if (s_input_cancel_pending.load()) {
            while (TakeInput(&command)) SendInputAck(command, "cancelled");
            (void)CancelPointers(&pointer, &delivered);
            if (s_test_control.cancel_controller)
                s_test_control.cancel_controller(s_test_control.context);
            controller_active = false;
            portENTER_CRITICAL(&s_input_lock);
            s_accepted_pointer.Reset();
            s_input_owner = kNoSession;
            s_input_cancel_pending.store(false);
            portEXIT_CRITICAL(&s_input_lock);
        }
        while (s_running.load() && !s_input_cancel_pending.load() && TakeInput(&command)) {
            const bool success = InputSessionActive(command) && ExecuteInput(command, &pointer, &delivered);
            if (success && command.kind == InputCommandKind::kController)
                controller_active = command.connected && command.buttons != 0;
            if (command.kind == InputCommandKind::kCancel ||
                command.kind == InputCommandKind::kKey) controller_active = false;
            last_activity_us = static_cast<uint64_t>(esp_timer_get_time());
            SendInputAck(command, success ? "processed" : "rejected");
            if (!success) {
                if (s_test_control.cancel_controller)
                    s_test_control.cancel_controller(s_test_control.context);
                controller_active = false;
                (void)CancelPointers(&pointer, &delivered);
                ResetAcceptedPointer();
            }
        }
        const uint64_t now_us = static_cast<uint64_t>(esp_timer_get_time());
        if ((pointer.pressed() || controller_active) &&
            now_us - last_activity_us >=
                static_cast<uint64_t>(kInputTimeoutMs) * 1000u) {
            (void)CancelPointers(&pointer, &delivered);
            if (s_test_control.cancel_controller)
                s_test_control.cancel_controller(s_test_control.context);
            controller_active = false;
            ResetAcceptedPointer();
            ESP_LOGW(kTag, "Synthetic input cancelled after input timeout");
        }
        if (!pointer.pressed() && !controller_active) {
            portENTER_CRITICAL(&s_input_lock);
            if (!s_input_mailbox.size()) s_input_owner = kNoSession;
            portEXIT_CRITICAL(&s_input_lock);
        }
    }
    if (pointer.pressed()) {
        (void)CancelPointers(&pointer, &delivered);
    }
    if (s_test_control.cancel_controller)
        s_test_control.cancel_controller(s_test_control.context);
    ResetAcceptedPointer();
    s_input_task_active.store(false);
    vTaskDeleteWithCaps(nullptr);
}
#endif

bool PollControlSession(Session& session) {
    s_current_session = &session;
    auto* parser = session.parser;
    const int received = TransportRead(session.transport, parser->input, sizeof(parser->input), 0);
    if (session.transport == Transport::kLan && received == -2) {
        ResetControlSession(false);
        parser->command_length = 0;
        parser->discarding = false;
        return false;
    }
    if (received <= 0) {
        if (session.bulk.bytes && static_cast<uint64_t>(esp_timer_get_time()) - session.bulk.last_us > 10000000u) {
            const unsigned long sequence = session.bulk.sequence;
            const bool partial = session.bulk.used != 0;
            const bool fast = session.bulk.fast;
            ResetBulkUpload();
            session.bulk.draining = !fast || partial;
            if (!fast) SendFrame(sequence, "ERR", "bulk_timeout");
        }
        const uint64_t last_us = session.last_activity_us.load();
        const auto now = static_cast<uint64_t>(esp_timer_get_time());
        if (session.active.load() && last_us && now - last_us >= uint64_t(kSessionIdleTimeoutMs) * 1000u) {
            ResetControlSession(false);
            parser->command_length = 0;
            parser->discarding = false;
            ESP_LOGI(kTag, "PXADB %s control session timed out", TransportName(session.transport));
        }
    } else {
        for (int index = 0; index < received; ++index) {
            const size_t consumed = ConsumeFsBulk(parser->input + index, received - index);
            if (consumed) { index += static_cast<int>(consumed) - 1; ReleaseMutationIfIdle(); continue; }
            const char character = static_cast<char>(parser->input[index]);
            if (!character) { parser->command_length = 0; parser->discarding = false; continue; }
            if (character == '\r') continue;
            if (character == '\n') {
                if (!parser->discarding && parser->command_length) {
                    parser->command[parser->command_length] = '\0';
                    HandleCommand(parser->command);
                    session.last_activity_us.store(static_cast<uint64_t>(esp_timer_get_time()));
                }
                parser->command_length = 0;
                parser->discarding = false;
            } else if (!parser->discarding) {
                if (parser->command_length + 1 < sizeof(parser->command))
                    parser->command[parser->command_length++] = character;
                else { parser->command_length = 0; parser->discarding = true; }
            }
        }
    }
    if (!session.bulk.bytes && !session.bulk.draining) SendPendingLogs();
    TryDiscardPackageTransfers();
    return received > 0;
}

void PxadbTask(void*) {
    // One task and one bounded parser per endpoint: long device operations
    // serialize, but a partial line/bulk body never blocks the other endpoint.
    constexpr TickType_t max_idle_ticks = std::max<TickType_t>(1, pdMS_TO_TICKS(4));
    TickType_t idle_ticks = 1;
    while (s_running.load()) {
        bool received = false;
        for (auto& session : s_sessions)
            if (session.enabled) received = PollControlSession(session) || received;
        if (received) {
            idle_ticks = 1;
        } else {
            TickType_t limit = max_idle_ticks;
#if CONFIG_PXA_ENABLED && CONFIG_IDF_TARGET_ESP32S31
            // The dual-core software decoder is sensitive to frequent cold
            // USB, UART and network polls. Back off only on a quiet link.
            // Keep bulk transfers and interactive commands on the fast path.
            if (idle_ticks >= max_idle_ticks) {
                bool transferring = false;
                for (const auto& session : s_sessions)
                    transferring |= session.enabled && (session.bulk.bytes || session.bulk.draining);
                pxa_esp_surface_present_info_t surface{};
                if (!transferring && pxa_esp_surface_get_present_info(&surface) &&
                    surface.visible && (surface.host_produced || surface.unobstructed))
                    limit = std::max(max_idle_ticks, pdMS_TO_TICKS(surface.host_produced ? 24 : 12));
            }
#endif
            vTaskDelay(std::min(limit, idle_ticks));
            idle_ticks = std::min(limit, idle_ticks + 1);
        }
    }
    for (auto& session : s_sessions) {
        s_current_session = &session;
        ResetControlSession(false);
    }
    s_current_session = &s_sessions[0];
    s_task_active.store(false);
    vTaskDeleteWithCaps(nullptr);
}

void PxadbAutostartTask(void*) {
    esp_err_t result = ESP_FAIL;
    for (unsigned attempt = 1;
         attempt <= 5 && !s_autostart_cancelled.load(); ++attempt) {
        result = Start();
        if (result == ESP_OK) break;
        ESP_LOGW(kTag, "PXADB autostart attempt %u/5 failed: %s",
                 attempt, esp_err_to_name(result));
        if (attempt != 5) {
            vTaskDelay(pdMS_TO_TICKS(250u << (attempt - 1)));
        }
    }
    if (result != ESP_OK && !s_autostart_cancelled.load()) {
        ESP_LOGE(kTag, "PXADB autostart exhausted retries: %s",
                 esp_err_to_name(result));
    }
    s_autostart_active.store(false);
    vTaskDeleteWithCaps(nullptr);
}

void CleanupService(bool cancel_autostart) {
    if (cancel_autostart) s_autostart_cancelled.store(true);
    s_running.store(false);
#if CONFIG_PXADB_TEST_CONTROL
    if (s_test_control.set_input_takeover_callback)
        s_test_control.set_input_takeover_callback(s_test_control.context, nullptr, nullptr);
    if (s_input_signal) xSemaphoreGive(s_input_signal);
#endif
    const TickType_t started = xTaskGetTickCount();
    while ((s_task_active.load()
#if CONFIG_PXADB_TEST_CONTROL
            || s_input_task_active.load() || s_input_cancel_callers.load()
#endif
            ) && xTaskGetTickCount() - started < pdMS_TO_TICKS(3500)) vTaskDelay(1);
    if (s_task_active.load()
#if CONFIG_PXADB_TEST_CONTROL
        || s_input_task_active.load() || s_input_cancel_callers.load()
#endif
    ) {
        ESP_LOGE(kTag, "PXADB tasks did not stop; retaining session resources");
        return;
    }
    for (auto& session : s_sessions) {
        s_current_session = &session;
        ResetControlSession(false);
    }
    const auto log_started = xTaskGetTickCount();
    while (s_log_writers.load() && xTaskGetTickCount() - log_started < pdMS_TO_TICKS(1000))
        vTaskDelay(1);
    if (s_log_writers.load()) return; // No queue can outlive an in-flight producer.
    for (auto& session : s_sessions) {
        if (session.log_queue) vQueueDelete(session.log_queue);
        session.log_queue = nullptr;
        heap_caps_free(session.log_queue_records);
        session.log_queue_records = nullptr;
        heap_caps_free(session.parser);
        session.parser = nullptr;
        session.enabled = false;
    }
    s_current_session = &s_sessions[0];
    if (s_tx_mutex) vSemaphoreDelete(s_tx_mutex);
    s_tx_mutex = nullptr;
#if CONFIG_PXADB_TEST_CONTROL
    if (s_input_signal) vSemaphoreDelete(s_input_signal);
    s_input_signal = nullptr;
    portENTER_CRITICAL(&s_input_lock);
    s_input_mailbox.Clear();
    s_accepted_pointer.Reset();
    s_input_owner = kNoSession;
    s_input_cancel_pending.store(false);
    portEXIT_CRITICAL(&s_input_lock);
#endif
}

}  // namespace

esp_err_t ConfigureTestControl(const TestControlAdapter* adapter) {
#if CONFIG_PXADB_TEST_CONTROL
    if (s_running.load()) return ESP_ERR_INVALID_STATE;
    if (adapter == nullptr) {
        s_test_control = {};
        return ESP_OK;
    }
    constexpr size_t base_size = offsetof(TestControlAdapter, presentation_fps_x10);
    if (adapter->struct_size < base_size ||
        adapter->width == 0 || adapter->height == 0 ||
        adapter->max_pointers == 0 ||
        adapter->max_pointers > PointerState::kMaximumPointers ||
        adapter->route_pointer_down == nullptr ||
        adapter->inject_pointer == nullptr ||
        adapter->cancel_pointer == nullptr || adapter->route_key == nullptr ||
        adapter->capture_rgb565 == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    s_test_control = {};
    s_test_control.struct_size = sizeof(TestControlAdapter);
    s_test_control.max_pointers = adapter->max_pointers;
    s_test_control.context = adapter->context;
    if (adapter->struct_size >= offsetof(TestControlAdapter, display_size) + sizeof(adapter->display_size))
        s_test_control.display_size = adapter->display_size;
    if (adapter->struct_size >= offsetof(TestControlAdapter, capture_rgb565_bands) + sizeof(adapter->capture_rgb565_bands))
        s_test_control.capture_rgb565_bands = adapter->capture_rgb565_bands;
    if (adapter->struct_size >= offsetof(TestControlAdapter, try_encode_jpeg) + sizeof(adapter->try_encode_jpeg))
        s_test_control.try_encode_jpeg = adapter->try_encode_jpeg;
    s_test_control.width = adapter->width;
    s_test_control.height = adapter->height;
    s_test_control.route_pointer_down = adapter->route_pointer_down;
    s_test_control.inject_pointer = adapter->inject_pointer;
    s_test_control.cancel_pointer = adapter->cancel_pointer;
    s_test_control.route_key = adapter->route_key;
    s_test_control.capture_rgb565 = adapter->capture_rgb565;
    s_test_control.set_input_takeover_callback = adapter->set_input_takeover_callback;
    if (adapter->struct_size >= offsetof(TestControlAdapter, presentation_fps_x10)
                               + sizeof(adapter->presentation_fps_x10))
        s_test_control.presentation_fps_x10 = adapter->presentation_fps_x10;
    if (adapter->struct_size >= offsetof(TestControlAdapter, cancel_controller)
                               + sizeof(adapter->cancel_controller)) {
        if (!!adapter->inject_controller != !!adapter->cancel_controller)
            return ESP_ERR_INVALID_ARG;
        s_test_control.inject_controller = adapter->inject_controller;
        s_test_control.cancel_controller = adapter->cancel_controller;
    }
    if (adapter->struct_size >= offsetof(TestControlAdapter, capture_gray4_rle)
                               + sizeof(adapter->capture_gray4_rle))
        s_test_control.capture_gray4_rle = adapter->capture_gray4_rle;
    if (adapter->struct_size >= offsetof(TestControlAdapter, physical_input_state)
                               + sizeof(adapter->physical_input_state))
        s_test_control.physical_input_state = adapter->physical_input_state;
    return ESP_OK;
#else
    (void)adapter;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t ConfigurePowerControl(const PowerControlAdapter* adapter) {
    if (s_running.load()) return ESP_ERR_INVALID_STATE;
    if (adapter == nullptr) {
        s_power_control = {};
        return ESP_OK;
    }
    if (adapter->struct_size < sizeof(PowerControlAdapter) ||
        adapter->power_off == nullptr)
        return ESP_ERR_INVALID_ARG;
    s_power_control = *adapter;
    return ESP_OK;
}

esp_err_t Start() {
    if (s_running.load()) return ESP_OK;
    if (s_task_active.load()
#if CONFIG_PXADB_TEST_CONTROL
        || s_input_task_active.load() || s_input_cancel_callers.load()
#endif
    ) return ESP_ERR_INVALID_STATE;
    // A previous long operation may have outlived Stop's bounded wait.
    if (s_tx_mutex || s_sessions[0].log_queue || s_sessions[0].parser)
        CleanupService(false);
    if (s_log_writers.load()) return ESP_ERR_INVALID_STATE;
    bool available = false;
    esp_err_t last_error = ESP_ERR_INVALID_STATE;
    for (size_t index = 0; index < kSessionCount; ++index) {
        auto& session = s_sessions[index];
        session.transport = index >= kLocalSessionCount ? Transport::kLan
            : index == 0 ? Transport::kPrimary : Transport::kUart;
        last_error = TransportStart(session.transport);
        session.enabled = last_error == ESP_OK;
        available = available || session.enabled;
        if (!session.enabled)
            ESP_LOGW(kTag, "PXADB %s unavailable: %s", TransportName(session.transport), esp_err_to_name(last_error));
    }
    if (!available) return last_error;
    s_running.store(true);
    for (auto& session : s_sessions) {
        if (!session.enabled) continue;
        // Only task-context log subscribers access record payloads. Keep the
        // kernel queue control and its wait lists in internal memory.
        size_t depth = kLogQueueDepth;
#if PXADB_S31_COUNTERS
        // A single video stats burst can exceed four records. Increase only
        // local test queues in external RAM, preserving the SRAM fallback.
        if (session.transport != Transport::kLan) {
            constexpr size_t kBurstDepth = 16;
            session.log_queue_records = static_cast<uint8_t*>(heap_caps_malloc(
                kBurstDepth * sizeof(LogRecord), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (session.log_queue_records) depth = kBurstDepth;
        }
#endif
        if (!session.log_queue_records) {
            session.log_queue_records = static_cast<uint8_t*>(heap_caps_malloc_prefer(
                kLogQueueDepth * sizeof(LogRecord), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        }
        if (session.log_queue_records) {
            session.log_queue = xQueueCreateStatic(depth, sizeof(LogRecord),
                session.log_queue_records, &session.log_queue_control);
        }
        session.parser = static_cast<ControlParser*>(heap_caps_calloc(
            1, sizeof(ControlParser), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!session.parser) session.parser = static_cast<ControlParser*>(heap_caps_calloc(
            1, sizeof(ControlParser), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        if (!session.log_queue || !session.parser) {
            CleanupService(false);
            return ESP_ERR_NO_MEM;
        }
    }
    s_tx_mutex = xSemaphoreCreateMutexStatic(&s_tx_mutex_storage);
    if (!s_tx_mutex) { CleanupService(false); return ESP_ERR_NO_MEM; }
#if CONFIG_PXADB_TEST_CONTROL
    s_input_signal = xSemaphoreCreateBinaryStatic(&s_input_signal_storage);
    if (!s_input_signal) { CleanupService(false); return ESP_ERR_NO_MEM; }
    portENTER_CRITICAL(&s_input_lock);
    s_input_mailbox.Clear();
    s_accepted_pointer.Reset();
    s_input_owner = kNoSession;
    s_input_cancel_pending.store(false);
    portEXIT_CRITICAL(&s_input_lock);
#endif
    s_task_active.store(true);
    if (xTaskCreateWithCaps(PxadbTask, "pxadbd", kTaskStackSize, nullptr, 4,
                           nullptr, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
        s_task_active.store(false);
        CleanupService(false);
        return ESP_ERR_NO_MEM;
    }
#if CONFIG_PXADB_TEST_CONTROL
    s_input_task_active.store(true);
    const auto start_input = [](uint32_t caps) {
        return xTaskCreateWithCaps(PxadbInputTask, "pxadb-input", kInputTaskStackSize,
                                   nullptr, 5, nullptr, caps | MALLOC_CAP_8BIT) == pdPASS;
    };
#if CONFIG_PXADB_INPUT_STACK_PSRAM
    const bool input_started = start_input(MALLOC_CAP_SPIRAM) || start_input(MALLOC_CAP_INTERNAL);
#else
    const bool input_started = start_input(MALLOC_CAP_INTERNAL);
#endif
    if (!input_started) {
        s_input_task_active.store(false);
        ESP_LOGW(kTag,
                 "PXADB input control unavailable: free_sram=%u largest_sram=%u",
                 static_cast<unsigned>(heap_caps_get_free_size(
                     MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(
                     MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    } else if (s_test_control.set_input_takeover_callback != nullptr) {
        s_test_control.set_input_takeover_callback(
            s_test_control.context, HandleSystemInputTakeover, nullptr);
    }
#endif
    // History is optional and shares the record queues' task-context lifetime.
    if (kLogHistoryDepth > 0 && s_log_history == nullptr) {
        s_log_history = static_cast<LogRecord*>(heap_caps_calloc_prefer(
            kLogHistoryDepth, sizeof(LogRecord), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        if (s_log_history == nullptr)
            ESP_LOGW(kTag, "PXADB log history is unavailable; live logcat remains enabled");
    }
    portENTER_CRITICAL(&s_history_lock);
    s_log_history_start = 0;
    s_log_history_count = 0;
    portEXIT_CRITICAL(&s_history_lock);
    ESP_LOGI(kTag, "PXADB service ready: control_stack=%uB internal; free_sram=%u largest_sram=%u",
             static_cast<unsigned>(kTaskStackSize),
             static_cast<unsigned>(heap_caps_get_free_size(
                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(
                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    return ESP_OK;
}

esp_err_t StartAutostart() {
    if (s_running.load() || s_autostart_active.exchange(true)) return ESP_OK;
    s_autostart_cancelled.store(false);
    if (xTaskCreateWithCaps(PxadbAutostartTask, "pxadb-start",
                            kAutostartTaskStackSize, nullptr, 3, nullptr,
                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
        s_autostart_active.store(false);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void ConfigurePrimaryTransportConsoleSharing(bool shares_console) {
#if CONFIG_PXADB_TRANSPORT_USB_CDC
    s_primary_shares_console.store(shares_console);
#else
    (void)shares_console;
#endif
}

void Stop() {
    (void)SetLanEnabled(false);
    CleanupService(true);
}

bool IsRunning() {
    return s_running.load();
}

bool IsEnabled() {
    return IsRunning();
}

bool SetEnabled(bool enabled) {
    if (!enabled) {
        Stop();
        return true;
    }

    const esp_err_t err = Start();
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Unable to enable PXADB: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

}  // namespace pxadb

#else

namespace pxadb {
esp_err_t ConfigureTestControl(const TestControlAdapter*) {
    return ESP_ERR_NOT_SUPPORTED;
}
esp_err_t ConfigurePowerControl(const PowerControlAdapter*) {
    return ESP_ERR_NOT_SUPPORTED;
}
void ConfigurePrimaryTransportConsoleSharing(bool) {}
esp_err_t Start() { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t StartAutostart() { return ESP_ERR_NOT_SUPPORTED; }
void Stop() {}
bool IsRunning() { return false; }
bool IsEnabled() { return false; }
bool SetEnabled(bool enabled) {
    (void)enabled;
    return false;
}
}  // namespace pxadb

#endif

#if !CONFIG_PXADB_LAN
namespace pxadb {
bool SetLanEnabled(bool enabled) { return !enabled; }
bool IsLanEnabled() { return false; }
bool ReadLanEndpoint(char*, size_t, char*, size_t) { return false; }
}  // namespace pxadb
#endif

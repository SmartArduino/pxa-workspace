// SPDX-License-Identifier: Apache-2.0
#include "display.h"
#include "test_package.h"
#include <driver/uart.h>
#include <esp_littlefs.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs_flash.h>
#include <psa/crypto.h>
#include <pxa/pxa_embed.h>
#include <pxa/pxa_esp_security.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define FILESYSTEM "/pxa"
#define TEST_ROOT FILESYSTEM "/PXA/media/host-sdk-gamekit"
#define TEST_COPY TEST_ROOT "/test-input.pxa"
#define PARTITION_LABEL "pxa_data"
#define TEST_LIMIT (8u * 1024u * 1024u)

#if CONFIG_PXA_STORAGE_FORMAT_IF_MOUNT_FAILED || CONFIG_PXA_STORAGE_GROW_ON_MOUNT
#error The test requires formatting and partition growth to be disabled.
#endif

static const char *const tag = "gamekit-host-test";
typedef enum { NO_JOB, INSTALL, LAUNCH, STOP, UNINSTALL } job_t;
static job_t job;
static pxa_operation_id_t operation;
static bool attempted, started, empty_at_start, blocked, install_armed, installed_by_test, guest_visible;
static lv_indev_t *pointer;
static lv_point_t point;
static lv_indev_state_t pointer_state = LV_INDEV_STATE_RELEASED;

static pxa_status_t find_package(pxa_host_package_info_t *selected)
{
    pxa_host_package_info_t rows[2];
    size_t count, total;
    pxa_status_t status = pxa_apps_query(0, rows, 2, &count, &total);
    if (status != PXA_STATUS_OK) return status;
    if (total == 0) return PXA_STATUS_NOT_FOUND;
    if (total != 1 || count != 1 || strcmp(rows[0].id, TEST_IDENTITY))
        return PXA_STATUS_DENIED;
    *selected = rows[0];
    return PXA_STATUS_OK;
}

static void check_initial_catalog(void)
{
    if (empty_at_start || blocked) return;
    pxa_host_package_info_t row;
    pxa_status_t status = find_package(&row);
    if (status == PXA_STATUS_NOT_FOUND) {
        empty_at_start = true;
        ESP_LOGI(tag, "fresh catalog proven; commands enabled for %s", TEST_IDENTITY);
    } else if (status == PXA_STATUS_OK || status == PXA_STATUS_DENIED) {
        blocked = true;
        ESP_LOGE(tag, "startup catalog is not empty; mutations disabled");
    }
}

static bool valid_digest(const uint8_t digest[32])
{
    static const char hex[] = "0123456789abcdef";
    char text[65] = {0};
    for (size_t i = 0; i < 32; ++i) {
        text[2 * i] = hex[digest[i] >> 4];
        text[2 * i + 1] = hex[digest[i] & 15];
    }
    return strcmp(text, TEST_SHA256) == 0;
}

static bool verify_file(const char *path, FILE *copy)
{
    struct stat info;
    if (stat(path, &info) || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
        (uint64_t)info.st_size > TEST_LIMIT)
        return false;
    FILE *source = fopen(path, "rb");
    if (!source) return false;
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    bool ok = psa_crypto_init() == PSA_SUCCESS &&
              psa_hash_setup(&hash, PSA_ALG_SHA_256) == PSA_SUCCESS;
    uint8_t buffer[4096], digest[32];
    size_t bytes = 0, used = 0;
    while (ok) {
        size_t length = fread(buffer, 1, sizeof(buffer), source);
        if (!length) break;
        bytes += length;
        ok = bytes <= TEST_LIMIT && psa_hash_update(&hash, buffer, length) == PSA_SUCCESS &&
             (!copy || fwrite(buffer, 1, length, copy) == length);
    }
    ok = ok && !ferror(source) && bytes == (size_t)info.st_size &&
         psa_hash_finish(&hash, digest, sizeof(digest), &used) == PSA_SUCCESS &&
         used == sizeof(digest) && valid_digest(digest);
    (void)psa_hash_abort(&hash);
    return fclose(source) == 0 && ok;
}

static bool prepare_test_copy(void)
{
    int fd = open(TEST_COPY, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return errno == EEXIST && verify_file(TEST_COPY, NULL);
    FILE *copy = fdopen(fd, "wb");
    if (!copy) {
        close(fd);
        unlink(TEST_COPY);
        return false;
    }
    bool ok = verify_file(TEST_SOURCE, copy);
    if (fclose(copy) != 0) ok = false;
    if (!ok) unlink(TEST_COPY);
    return ok;
}

static void record_submission(job_t kind, pxa_status_t status, pxa_operation_id_t id)
{
    if (status == PXA_STATUS_OK && id) {
        job = kind;
        operation = id;
    }
    ESP_LOGI(tag, "submit kind=%d status=%ld operation=%lu", kind, (long)status, (unsigned long)id);
}

static void observe(void *context, const pxa_apps_event_t *event)
{
    (void)context;
    if (event->type == PXA_APPS_CATALOG) {
        check_initial_catalog();
        ESP_LOGI(tag, "catalog event status=%ld", (long)event->status);
    } else if (event->type == PXA_APPS_COMPLETED && job != NO_JOB && event->operation == operation) {
        ESP_LOGI(tag, "completed kind=%d operation=%lu status=%ld", job,
                 (unsigned long)operation, (long)event->status);
        if (event->status == PXA_STATUS_OK) {
            if (job == INSTALL) installed_by_test = true;
            if (job == UNINSTALL) installed_by_test = false;
        }
        job = NO_JOB;
    }
}

static void file_picker(void *context)
{
    (void)context;
    if (!install_armed || !empty_at_start || blocked || job != NO_JOB) return;
    install_armed = false;
    pxa_operation_id_t id = 0;
    pxa_status_t status = pxa_apps_install_file(TEST_COPY, &id);
    record_submission(INSTALL, status, id);
}

static void app_visible(void *context, bool visible)
{
    (void)context;
    guest_visible = visible;
    ESP_LOGI(tag, "guest visible=%d", visible);
}

static bool start_host(void)
{
    if (attempted) return false;
    attempted = true;
    if (strcmp(CONFIG_PXA_MOUNT_POINT, TEST_ROOT) || strcmp(CONFIG_PXA_STATE_ROOT, "test-state") ||
        strcmp(CONFIG_PXA_STORAGE_PARTITION_LABEL, PARTITION_LABEL)) return false;
    const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
        ESP_PARTITION_SUBTYPE_DATA_LITTLEFS, PARTITION_LABEL);
    const esp_partition_t *app = esp_ota_get_running_partition();
    if (!partition || partition->address != 0x700000 || partition->size != 0x900000 ||
        !app || app->subtype != ESP_PARTITION_SUBTYPE_APP_FACTORY ||
        app->address != 0x10000 || app->size != 0x6f0000) {
        ESP_LOGE(tag, "required GameKit 2 large-app partition table was not found");
        return false;
    }

    esp_vfs_littlefs_conf_t filesystem = {
        .base_path = FILESYSTEM, .partition_label = PARTITION_LABEL,
        .format_if_mount_failed = false, .read_only = true, .grow_on_mount = false,
    };
    if (esp_vfs_littlefs_register(&filesystem) != ESP_OK) return false;
    struct stat info;
    const bool absent = stat(TEST_ROOT, &info) != 0 && errno == ENOENT;
    const bool verified = absent && verify_file(TEST_SOURCE, NULL);
    if (esp_vfs_littlefs_unregister(PARTITION_LABEL) != ESP_OK || !verified) {
        ESP_LOGE(tag, "read-only preflight refused: test root absent=%d source verified=%d",
                 absent, verified);
        return false;
    }
    const esp_err_t nvs = nvs_flash_init();
    if (nvs != ESP_OK || pxa_esp_security_initialize_early() != PXA_STATUS_OK) {
        ESP_LOGE(tag, "existing NVS initialization failed (%s)", esp_err_to_name(nvs));
        return false;
    }

    filesystem.read_only = false;
    if (esp_vfs_littlefs_register(&filesystem) != ESP_OK || mkdir(TEST_ROOT, 0700) != 0 ||
        pxa_embed_register_littlefs() != PXA_STATUS_OK) return false;
    static const pxa_port_t port = {.struct_size = sizeof(port),
        .width = GAMEKIT_WIDTH, .height = GAMEKIT_HEIGHT};
    pxa_embed_config_t config = PXA_EMBED_CONFIG_INIT();
    config.port = &port;
    config.select_file = file_picker;
    config.app_visible = app_visible;
    if (pxa_embed_start(&config) != PXA_STATUS_OK) return false;

    lv_lock();
    lv_obj_clean(lv_screen_active());
    uint32_t token;
    bool ok = pxa_apps_subscribe(observe, NULL, &token) == PXA_STATUS_OK &&
              pxa_embed_manager_mount(lv_screen_active()) == PXA_STATUS_OK;
    if (ok) check_initial_catalog();
    lv_unlock();
    return ok;
}

static void pointer_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point = point;
    data->state = pointer_state;
}

static void tap(int x, int y)
{
    point.x = x;
    point.y = y;
    pointer_state = LV_INDEV_STATE_PRESSED;
    lv_indev_read(pointer);
    pointer_state = LV_INDEV_STATE_RELEASED;
    lv_indev_read(pointer);
}

static lv_obj_t *find_label(lv_obj_t *obj, const char *text, bool substring)
{
    if (!lv_obj_is_visible(obj)) return NULL;
    if (lv_obj_check_type(obj, &lv_label_class)) {
        const char *label = lv_label_get_text(obj);
        if (substring ? strstr(label, text) != NULL : strcmp(label, text) == 0) return obj;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        lv_obj_t *label = find_label(lv_obj_get_child(obj, i), text, substring);
        if (label) return label;
    }
    return NULL;
}

static bool press_label(lv_obj_t *root, const char *text, const char *translated)
{
    lv_obj_update_layout(root);
    lv_obj_t *label = find_label(root, text, false);
    if (!label && translated) label = find_label(root, translated, false);
    if (!label) return false;
    lv_obj_t *button = lv_obj_get_parent(label);
    if (!lv_obj_check_type(button, &lv_button_class) || lv_obj_has_state(button, LV_STATE_DISABLED))
        return false;
    lv_area_t area;
    lv_obj_get_coords(button, &area);
    int x = (area.x1 + area.x2) / 2, y = (area.y1 + area.y2) / 2;
    if (x < 0 || y < 0 || x >= GAMEKIT_WIDTH || y >= GAMEKIT_HEIGHT) return false;
    tap(x, y);
    return true;
}

static void log_labels(lv_obj_t *obj, unsigned *remaining)
{
    if (!*remaining || !lv_obj_is_visible(obj)) return;
    if (lv_obj_check_type(obj, &lv_label_class)) {
        lv_area_t area;
        lv_obj_get_coords(obj, &area);
        ESP_LOGI(tag, "ui [%d,%d] %.*s", (int)area.x1, (int)area.y1, 96, lv_label_get_text(obj));
        --*remaining;
    }
    for (uint32_t i = 0; *remaining && i < lv_obj_get_child_count(obj); ++i)
        log_labels(lv_obj_get_child(obj, i), remaining);
}

static bool respond_to_install(bool approve)
{
    if (job != INSTALL) return false;
    char publisher_prefix[13];
    snprintf(publisher_prefix, sizeof(publisher_prefix), "%.12s", TEST_IDENTITY);
    lv_obj_t *layer = lv_layer_top();
    lv_obj_update_layout(layer);
    for (uint32_t i = lv_obj_get_child_count(layer); i > 0; --i) {
        lv_obj_t *modal = lv_obj_get_child(layer, i - 1);
        if (find_label(modal, publisher_prefix, true))
            return press_label(modal, approve ? "Install" : "Cancel", approve ? "安装" : "取消");
    }
    ESP_LOGW(tag, "test package's native install confirmation is not ready");
    return false;
}

static bool tap_guest(const char *line)
{
    if (strncmp(line, "tap ", 4) != 0) return false;
    char *next, *end;
    long x = strtol(line + 4, &next, 10);
    if (next == line + 4 || *next != ' ' || x < 0 || x >= GAMEKIT_WIDTH) return false;
    long y = strtol(next + 1, &end, 10);
    if (end == next + 1 || *end || y < 0 || y >= GAMEKIT_HEIGHT) return false;
    tap((int)x, (int)y);
    return true;
}

static void command(const char *line)
{
    if (!strcmp(line, "start")) {
        if (!started) started = start_host();
        ESP_LOGI(tag, "start=%d", started);
        return;
    }
    if (!strcmp(line, "help")) {
        ESP_LOGI(tag, "start | status | ui | redraw | install | approve | cancel | open | back | stop | uninstall | tap X Y");
        return;
    }

    lv_lock();
    pxa_host_package_info_t app = {0};
    pxa_status_t found = PXA_STATUS_BAD_STATE;
    if (started) {
        check_initial_catalog();
        found = find_package(&app);
    }
    if (!strcmp(line, "status")) {
        ESP_LOGI(tag, "started=%d ready_empty=%d blocked=%d catalog=%ld installed=%d active=%d "
                 "installed_here=%d pending=%lu job=%d visible=%d", started, empty_at_start,
                 blocked, (long)found, app.installed, app.active, installed_by_test,
                 (unsigned long)(job != NO_JOB ? operation : 0), job, guest_visible);
        gamekit_display_status();
    } else if (!strcmp(line, "ui")) {
        unsigned remaining = 32;
        log_labels(lv_screen_active(), &remaining);
        log_labels(lv_layer_top(), &remaining);
    } else if (!strcmp(line, "redraw")) {
        lv_obj_invalidate(lv_screen_active());
    } else if (!started || !empty_at_start || blocked) {
        ESP_LOGW(tag, "operation refused: fresh test catalog is not ready");
    } else if (!strcmp(line, "approve") || !strcmp(line, "cancel")) {
        if (!respond_to_install(!strcmp(line, "approve"))) ESP_LOGW(tag, "no response sent");
    } else if (job != NO_JOB) {
        ESP_LOGW(tag, "test operation is pending");
    } else if (!strcmp(line, "install")) {
        if (found == PXA_STATUS_NOT_FOUND && !installed_by_test && prepare_test_copy()) {
            install_armed = true;
            (void)press_label(lv_screen_active(), "Install", NULL);
            if (install_armed) ESP_LOGW(tag, "manager Install button is not ready");
            install_armed = false;
        } else {
            ESP_LOGW(tag, "install refused: package exists or verified test copy unavailable");
        }
    } else if (!installed_by_test || found != PXA_STATUS_OK || !app.installed) {
        ESP_LOGW(tag, "operation refused: test package not installed by this boot");
    } else {
        pxa_operation_id_t id = 0;
        if (!strcmp(line, "open")) {
            pxa_status_t status = pxa_apps_launch(app.id, &id);
            record_submission(LAUNCH, status, id);
        } else if (!strcmp(line, "stop")) {
            pxa_status_t status = pxa_apps_stop(app.id, &id);
            record_submission(STOP, status, id);
        } else if (!strcmp(line, "uninstall")) {
            pxa_status_t status = pxa_apps_manage(app.id, PXA_HOST_APP_ACTION_UNINSTALL, &id);
            record_submission(UNINSTALL, status, id);
        } else if (!strcmp(line, "back")) {
            bool handled = app.active && guest_visible && pxa_embed_back();
            ESP_LOGI(tag, "guest back handled=%d", handled);
        } else if (!app.active || !guest_visible || !tap_guest(line)) {
            ESP_LOGW(tag, "unrecognized or disallowed command; try help");
        }
    }
    lv_unlock();
}

static void read_uart(void)
{
    static char line[72];
    static size_t length;
    static bool overflow;
    uint8_t input[32];
    int bytes = uart_read_bytes(UART_NUM_0, input, sizeof(input), 0);
    for (int i = 0; i < bytes; ++i) {
        const char byte = input[i];
        if (byte == '\r' || byte == '\n') {
            if (!overflow && length) {
                line[length] = 0;
                command(line);
            }
            length = 0;
            overflow = false;
        } else if (length < sizeof(line) - 1 && byte >= ' ' && byte <= '~') {
            line[length++] = byte;
        } else {
            overflow = true;
        }
    }
}

void app_main(void)
{
    if (uart_driver_install(UART_NUM_0, 512, 0, 0, NULL, 0) != ESP_OK ||
        uart_set_baudrate(UART_NUM_0, 2000000) != ESP_OK ||
        !gamekit_display_start()) {
        ESP_LOGE(tag, "UART or LCD setup failed");
        return;
    }
    pointer = lv_indev_create();
    if (!pointer) return;
    lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
    lv_indev_set_mode(pointer, LV_INDEV_MODE_EVENT);
    lv_indev_set_read_cb(pointer, pointer_read);
    lv_obj_t *label = lv_label_create(lv_screen_active());
    lv_label_set_text(label, "GameKit 2 Host SDK test\nWaiting for UART start");
    lv_obj_center(label);
    lv_obj_invalidate(lv_screen_active());
    ESP_LOGI(tag, "ready for explicit UART commands at 2000000 baud; type help");
    for (;;) {
        read_uart();
        (void)lv_timer_handler();
        vTaskDelay(pdMS_TO_TICKS(8));
    }
}

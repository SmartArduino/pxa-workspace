#pragma once
// Just enough of ESP-IDF to run the touch driver against a scripted chip.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGD(tag, ...) ((void)(tag))
#define ESP_RETURN_ON_ERROR(x, tag, ...) \
    do { esp_err_t error_ = (x); if (error_ != ESP_OK) return error_; } while (0)
#define ESP_RETURN_ON_FALSE(condition, error, tag, ...) \
    do { if (!(condition)) return (error); } while (0)
#define ESP_GOTO_ON_ERROR(x, label, tag, ...) \
    do { ret = (x); if (ret != ESP_OK) goto label; } while (0)
#define ESP_GOTO_ON_FALSE(condition, error, label, tag, ...) \
    do { if (!(condition)) { ret = (error); goto label; } } while (0)

typedef int gpio_num_t;
#define GPIO_NUM_NC -1
#define BIT64(n) (UINT64_C(1) << (n))
enum { GPIO_MODE_INPUT, GPIO_MODE_OUTPUT, GPIO_INTR_NEGEDGE, GPIO_INTR_POSEDGE };
typedef struct { uint64_t pin_bit_mask; int mode; int intr_type; } gpio_config_t;
static inline esp_err_t gpio_config(const gpio_config_t *config) { (void)config; return ESP_OK; }
static inline esp_err_t gpio_set_level(gpio_num_t pin, int level) { (void)pin; (void)level; return ESP_OK; }
static inline esp_err_t gpio_reset_pin(gpio_num_t pin) { (void)pin; return ESP_OK; }
static inline esp_err_t gpio_isr_handler_remove(gpio_num_t pin) { (void)pin; return ESP_OK; }

typedef struct { int owner; } portMUX_TYPE;
#define portMUX_FREE_VAL 0
#define portENTER_CRITICAL(lock) ((void)(lock))
#define portEXIT_CRITICAL(lock) ((void)(lock))
#define pdMS_TO_TICKS(ms) (ms)
typedef uint32_t TickType_t;
static inline void vTaskDelay(TickType_t ticks) { (void)ticks; }
static inline void esp_rom_delay_us(uint32_t us) { (void)us; }

#define CONFIG_ESP_LCD_TOUCH_MAX_POINTS 5
typedef void *esp_lcd_panel_io_handle_t;
esp_err_t esp_lcd_panel_io_rx_param(esp_lcd_panel_io_handle_t io, int command, void *data, size_t size);
esp_err_t esp_lcd_panel_io_tx_param(esp_lcd_panel_io_handle_t io, int command, const void *data, size_t size);
typedef struct esp_lcd_touch_s esp_lcd_touch_t;
typedef esp_lcd_touch_t *esp_lcd_touch_handle_t;
typedef void (*esp_lcd_touch_interrupt_callback_t)(esp_lcd_touch_handle_t);
typedef struct {
    uint16_t x_max, y_max;
    gpio_num_t rst_gpio_num, int_gpio_num;
    struct { unsigned reset : 1, interrupt : 1; } levels;
    esp_lcd_touch_interrupt_callback_t interrupt_callback;
} esp_lcd_touch_config_t;
struct esp_lcd_touch_s {
    esp_err_t (*read_data)(esp_lcd_touch_handle_t);
    bool (*get_xy)(esp_lcd_touch_handle_t, uint16_t *, uint16_t *, uint16_t *, uint8_t *, uint8_t);
    esp_err_t (*get_track_id)(esp_lcd_touch_handle_t, uint8_t *, uint8_t);
    esp_err_t (*del)(esp_lcd_touch_handle_t);
    esp_lcd_touch_config_t config;
    esp_lcd_panel_io_handle_t io;
    struct {
        uint8_t points;
        struct { uint16_t x, y, strength; uint8_t track_id; } coords[CONFIG_ESP_LCD_TOUCH_MAX_POINTS];
        portMUX_TYPE lock;
    } data;
};
static inline esp_err_t esp_lcd_touch_register_interrupt_callback(
    esp_lcd_touch_handle_t touch, esp_lcd_touch_interrupt_callback_t callback) {
    (void)touch; (void)callback; return ESP_OK;
}

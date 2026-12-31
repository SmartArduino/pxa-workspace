#include "watcher_spd2010_touch.h"

#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* A chip with one point to report and a scripted completion status. */
static uint8_t selected[2];
static unsigned remaining_length, unfinished_polls, status_polls, remain_reads, interrupts_cleared;

esp_err_t esp_lcd_panel_io_tx_param(esp_lcd_panel_io_handle_t io, int command,
                                    const void *data, size_t size) {
    (void)io;
    (void)command;
    assert(size >= 2);
    memcpy(selected, data, 2);
    if (size == 4 && selected[0] == 0x02) ++interrupts_cleared;
    return ESP_OK;
}

esp_err_t esp_lcd_panel_io_rx_param(esp_lcd_panel_io_handle_t io, int command,
                                    void *data, size_t size) {
    uint8_t *bytes = data;
    (void)io;
    (void)command;
    if (size == 0) return ESP_ERR_INVALID_ARG;
    memset(bytes, 0, size);
    if (selected[0] == 0x20) {
        bytes[0] = 0x01;  /* A point exists, */
        bytes[1] = 0x08;  /* the CPU runs, */
        bytes[2] = 10;    /* and the report has one record. */
    } else if (selected[0] == 0xfc) {
        assert(size == 8 && ++status_polls <= 100);
        bytes[2] = (uint8_t)remaining_length;
        bytes[3] = (uint8_t)(remaining_length >> 8);
        bytes[5] = status_polls > unfinished_polls ? 0x82 : 0x00;
    } else if (selected[0] == 0x00) {
        if (status_polls == 0) {
            const uint8_t record[] = {0, 0, 0, 0, 1, 0x34, 0x56, 0x10, 0x20, 0};
            assert(size == sizeof(record));
            memcpy(bytes, record, sizeof(record));
        } else {
            memset(bytes, 0xee, size);
            ++remain_reads;
        }
    }
    return ESP_OK;
}

static esp_err_t read_report(esp_lcd_touch_handle_t touch, unsigned length, unsigned unfinished) {
    remaining_length = length;
    unfinished_polls = unfinished;
    status_polls = remain_reads = interrupts_cleared = 0;
    return touch->read_data(touch);
}

int main(void) {
    const esp_lcd_touch_config_t config = {
        .x_max = 412, .y_max = 412, .rst_gpio_num = GPIO_NUM_NC, .int_gpio_num = GPIO_NUM_NC,
    };
    esp_lcd_touch_handle_t touch = NULL;
    int io;
    uint16_t x, y, strength;
    uint8_t points;
    assert(watcher_spd2010_touch_new(&io, &config, &touch) == ESP_OK);

    assert(read_report(touch, 0, 0) == ESP_OK);
    assert(remain_reads == 0 && interrupts_cleared == 1);
    assert(touch->get_xy(touch, &x, &y, &strength, &points, 1));
    assert(points == 1 && x == 0x134 && y == 0x56 && strength == 0x20);

    /* A normal remainder, then lengths a disturbed bus can return. */
    assert(read_report(touch, 6, 1) == ESP_OK);
    assert(remain_reads == 1 && interrupts_cleared == 1);
    assert(read_report(touch, 0xffff, 2) == ESP_OK);
    assert(remain_reads == 2 && interrupts_cleared == 1);
    assert(read_report(touch, 0, 1) == ESP_OK);
    assert(interrupts_cleared == 1);

    /* A chip that never finishes must not hold the UI task. */
    assert(read_report(touch, 33, 1000) == ESP_OK);
    assert(status_polls < 20 && interrupts_cleared == 1);
    assert(touch->get_xy(touch, &x, &y, &strength, &points, 1) && points == 1);

    assert(touch->del(touch) == ESP_OK);
    puts("SPD2010 report completion and length limits passed");
    return 0;
}

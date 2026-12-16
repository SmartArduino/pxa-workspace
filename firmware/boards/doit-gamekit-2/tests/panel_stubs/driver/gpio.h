#pragma once
#include <driver/spi_master.h>
using gpio_num_t = int;
enum { GPIO_MODE_OUTPUT = 1 };
struct gpio_config_t { uint64_t pin_bit_mask; int mode; };
inline esp_err_t gpio_config(const gpio_config_t*) { return ESP_OK; }
esp_err_t gpio_set_level(gpio_num_t, int);

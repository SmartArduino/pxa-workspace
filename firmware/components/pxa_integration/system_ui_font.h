#pragma once

#include <lvgl.h>

bool IsFactorySystemUiFont(const char* path);
const lv_font_t* SystemUiBitmapFont(unsigned size, const lv_font_t* fallback,
                                   lv_font_t& bitmap);

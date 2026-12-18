#include "system_ui_font.h"
#include "sdkconfig.h"

#include <cstdio>
#include <cstring>
#include <sys/stat.h>

#if defined(PXA_SYSTEM_UI_BITMAP_KORVO)
extern const uint8_t kBitmaps[] asm("_binary_system_ui_glyphs_korvo_bin_start");
#elif defined(PXA_SYSTEM_UI_BITMAP_GAMEKIT2)
extern const uint8_t kBitmaps[] asm("_binary_system_ui_glyphs_gamekit_2_bin_start");
#elif PXA_SYSTEM_UI_BITMAP_P4
extern const uint8_t kBitmaps[] asm("_binary_system_ui_glyphs_p4_bin_start");
#else
extern const uint8_t kBitmaps[] asm("_binary_system_ui_glyphs_bin_start");
#endif

namespace {
struct BitmapFace {
    unsigned size;
    const lv_font_fmt_txt_dsc_t* data;
    unsigned line_height = 0;
    unsigned base_line = 0;
};

#if defined(PXA_SYSTEM_UI_BITMAP_KORVO)
#include "system_ui_font_data_korvo.inc"
#elif defined(PXA_SYSTEM_UI_BITMAP_GAMEKIT2)
#include "system_ui_font_data_gamekit_2.inc"
#elif PXA_SYSTEM_UI_BITMAP_P4
#include "system_ui_font_data_p4.inc"
#else
#include "system_ui_font_data.inc"
#endif
} // namespace

bool IsFactorySystemUiFont(const char* path) {
    constexpr char kFactoryPath[] =
        CONFIG_PXA_MOUNT_POINT "/system/fonts/noto_sans_cjk_common.ttf";
    if (path == nullptr || std::strcmp(path, kFactoryPath) != 0) return false;

    FILE* file = std::fopen(path, "rb");
    if (file == nullptr) return false;
    struct stat info = {};
    uint8_t checksum[sizeof(kFactoryChecksum)];
    const bool matches = fstat(fileno(file), &info) == 0 &&
        info.st_size == kFactoryFontBytes &&
        std::fseek(file, kFactoryChecksumOffset, SEEK_SET) == 0 &&
        std::fread(checksum, 1, sizeof(checksum), file) == sizeof(checksum) &&
        std::memcmp(checksum, kFactoryChecksum, sizeof(checksum)) == 0;
    std::fclose(file);
    return matches;
}

const lv_font_t* SystemUiBitmapFont(unsigned size, const lv_font_t* fallback,
                                   lv_font_t& bitmap) {
    if (fallback == nullptr) fallback = LV_FONT_DEFAULT;
    for (const auto& face : kFaces) {
        if (face.size != size) continue;
        bitmap = *fallback;
        if (face.line_height) {
            bitmap.line_height = face.line_height;
            bitmap.base_line = face.base_line;
        }
        bitmap.get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt;
        bitmap.get_glyph_bitmap = lv_font_get_bitmap_fmt_txt;
        bitmap.release_glyph = nullptr;
        bitmap.static_bitmap = 1;
        bitmap.dsc = face.data;
        bitmap.fallback = fallback;
        return &bitmap;
    }
    return fallback;
}

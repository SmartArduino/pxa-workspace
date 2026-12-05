/* Emit the scalable FreeType glyph metrics and bitmap used by LVGL's bitmap face. */
#include <ft2build.h>
#include FT_FREETYPE_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 4) return 2;
    FT_Library library;
    FT_Face face;
    if (FT_Init_FreeType(&library)) return 1;
    int first = 3;
    long face_index = 0;
    if (argc > 5 && strcmp(argv[first], "--face") == 0) {
        face_index = strtol(argv[first + 1], NULL, 10);
        first += 2;
    }
    if (FT_New_Face(library, argv[1], face_index, &face)) {
        FT_Done_FreeType(library);
        return 1;
    }
    /* LVGL would consult a legacy kerning table in the scalable fallback. */
    int failed = FT_HAS_KERNING(face) ||
        FT_Set_Pixel_Sizes(face, 0, strtoul(argv[2], NULL, 10));
    if (!failed && strcmp(argv[first], "--metrics") == 0) {
        printf("%ld %ld\n", face->size->metrics.height >> 6,
               -(face->size->metrics.descender >> 6));
        ++first;
    }
    for (int i = first; !failed && i < argc; ++i) {
        const unsigned long codepoint = strtoul(argv[i], NULL, 16);
        const FT_UInt index = FT_Get_Char_Index(face, codepoint);
        if (!index || FT_Load_Glyph(face, index, FT_LOAD_COMPUTE_METRICS | FT_LOAD_NO_AUTOHINT)) {
            failed = 1;
            break;
        }
        const FT_GlyphSlot slot = face->glyph;
        const unsigned width = slot->bitmap.width, height = slot->bitmap.rows;
        const int left = slot->bitmap_left, bottom = slot->bitmap_top - (int)height;
        const long advance = slot->advance.x >> 6;
        if (FT_Load_Glyph(face, index, FT_LOAD_COLOR | FT_LOAD_RENDER |
                          FT_LOAD_TARGET_NORMAL | FT_LOAD_NO_AUTOHINT) ||
            slot->bitmap.width != width || slot->bitmap.rows != height ||
            slot->bitmap_left != left || slot->bitmap_top - (int)height != bottom ||
            slot->bitmap.pixel_mode != FT_PIXEL_MODE_GRAY || slot->bitmap.num_grays != 256 ||
            slot->bitmap.pitch < (int)width) {
            failed = 1;
            break;
        }
        printf("%lx %ld %u %u %d %d ", codepoint, advance, width, height, left, bottom);
        for (unsigned y = 0; y < height; ++y) {
            const unsigned char *row = slot->bitmap.buffer + y * slot->bitmap.pitch;
            for (unsigned x = 0; x < width; ++x)
                printf("%x", (row[x] + 8u) / 17u);
        }
        putchar('\n');
    }
    FT_Done_Face(face);
    FT_Done_FreeType(library);
    return failed != 0;
}

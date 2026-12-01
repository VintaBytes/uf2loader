#include <stdint.h>
#include <stddef.h>
#include "lcdspi.h"
#include "font6x13_cp437.h"
#include "ui_text.h"

_Static_assert(PICO_FONT6X13_WIDTH == UI_TEXT_WIDTH, "font width");
_Static_assert(PICO_FONT6X13_HEIGHT == UI_TEXT_HEIGHT, "font height");
_Static_assert(PICO_FONT6X13_GLYPHS == 256, "font glyphs");

/* Only BOOTnnnn uses this buffer. ILI9488 SPI expects three bytes/pixel. */
static uint8_t scanline[LCD_WIDTH * 3];

void ui_text_draw(int x, int y, const char *text, int max_cols, int fg, int bg)
{
    if (!text || x < 0 || y < 0 || x >= LCD_WIDTH ||
        y > LCD_HEIGHT - UI_TEXT_HEIGHT || max_cols <= 0) return;
    int available = (LCD_WIDTH - x) / UI_TEXT_WIDTH;
    if (max_cols > available) max_cols = available;
    int count = 0;
    while (count < max_cols && text[count]) ++count;
    if (!count) return;

    const uint8_t colors[2][3] = {
        {(uint8_t)(bg >> 16), (uint8_t)(bg >> 8), (uint8_t)bg},
        {(uint8_t)(fg >> 16), (uint8_t)(fg >> 8), (uint8_t)fg}
    };
    int pixels = count * UI_TEXT_WIDTH;
    define_region_spi(x, y, x + pixels - 1, y + UI_TEXT_HEIGHT - 1, 1);
    for (int gy = 0; gy < UI_TEXT_HEIGHT; ++gy) {
        size_t pos = 0;
        for (int col = 0; col < count; ++col) {
            uint8_t ch = (uint8_t)text[col];
            /* CP437 up/down arrows are used by the footer. */
            if ((ch < 32 && ch != 0x18 && ch != 0x19) || ch == 127) ch = '?';
            uint8_t bits = pico_font6x13_cp437[ch][gy];
            for (int gx = 0; gx < UI_TEXT_WIDTH; ++gx) {
                const uint8_t *rgb = colors[!!(bits & (0x80u >> gx))];
                scanline[pos++] = rgb[0];
                scanline[pos++] = rgb[1];
                scanline[pos++] = rgb[2];
            }
        }
        spi_write_fast(Pico_LCD_SPI_MOD, scanline, pos);
    }
    spi_finish(Pico_LCD_SPI_MOD);
    lcd_spi_raise_cs();
}

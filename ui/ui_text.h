#ifndef PICOLOADER_UI_TEXT_H
#define PICOLOADER_UI_TEXT_H

#define UI_TEXT_WIDTH 6
#define UI_TEXT_HEIGHT 13
#define UI_TEXT_COLS 53

/* Bounded CP437 text. Colors use lcdspi RGB(r,g,b), not packed RGB565. */
void ui_text_draw(int x, int y, const char *text, int max_cols, int fg, int bg);

#endif

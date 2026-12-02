/**
 * PicoCalc UF2 Loader
 *
 * Originally by : Hsuan Han Lai
 * Email: hsuan.han.lai@gmail.com
 * Website: https://hsuanhanlai.com
 * Year: 2025
 *
 * text_directory_ui.c
 *
 * Implementation for the Text Directory UI Navigator.
 *
 * This module provides a text-based UI for navigating directories and files on an SD card.
 * It uses lcdspi APIs for rendering, key_event APIs for input handling, and pico-vfs/standard POSIX
 * APIs for filesystem operations.
 *
 * Features:
 *  - UI Initialization: Sets up the display, input handling, and mounts the SD card filesystem.
 *  - Directory Navigation: Allows navigation through directories and files using arrow keys.
 *  - File Selection: Invokes a callback when a file is selected.
 *  - Status Messages: Displays temporary status messages at the bottom of the UI.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <hardware/watchdog.h>
#include "binary_info_reader.h"
#include "lcdspi.h"
#include "key_event.h"
#include "text_directory_ui.h"
#include "ui_text.h"
#include "uf2.h"
#include "debug.h"

#include "ff.h"

#include "proginfo.h"

#include "ui.h"

#if ENABLE_USB
#include "usb_msc.h"
#include "tusb.h"
#endif

// UI layout: 24 text rows on the 320x320 LCD, with 8 pixels of separators/gaps.
#define UI_WIDTH 320
#define UI_HEIGHT 320
#define UI_X 0
#define UI_Y 0
#define TITLE_Y 0
#define PATH_Y 13
#define LIST_Y 29
#define META_Y 264
#define FOOTER_Y 307
#define TEXT_X 1
#define TEXT_COLS 53
#define COLOR_BG BLACK
#define COLOR_FG WHITE
#define COLOR_HIGHLIGHT RGB(25, 60, 107)
#define COLOR_META RGB(140, 158, 173)
#define COLOR_PATH RGB(99, 223, 239)
#define COLOR_DIR RGB(222, 170, 66)
#define COLOR_CURRENT RGB(82, 219, 132)
#define COLOR_WARNING RGB(239, 208, 77)
#define COLOR_BLOCKED RGB(255, 85, 85)
#define COLOR_RULE RGB(64, 80, 92)
#define COLOR_FOOTER RGB(20, 35, 49)

_Static_assert(LIST_Y + ITEMS_PER_PAGE * FONT_HEIGHT <= META_Y, "list overlaps metadata");
_Static_assert(META_Y + 3 * FONT_HEIGHT <= FOOTER_Y, "metadata overlaps footer");
_Static_assert(FOOTER_Y + FONT_HEIGHT <= UI_HEIGHT, "footer outside screen");
_Static_assert(TEXT_X + TEXT_COLS * UI_TEXT_WIDTH <= UI_WIDTH, "text outside screen");

// Maximum number of directory entries
#if PICO_RP2350
#define MAX_ENTRIES 512
#else
#define MAX_ENTRIES 128
#endif

enum entry_type_e
{
  ENTRY_IS_FILE,
  ENTRY_IS_DIR,
  ENTRY_IS_LAST_APP,
};

// Data structure for directory entries
typedef struct
{
  char name[256];
  int type;
  off_t file_size;  // Size of the file in bytes
  uint8_t inspection;
  uint8_t reserved[3];
  uf2_header_info_t header;
} dir_entry_t;

// Symbol, name and size are independent fields.
#define FILE_NAME_X 13
#define FILE_NAME_VISIBLE_CHARS 38
#define FILE_SIZE_X 253
#define FILE_SIZE_COLS 11
#define LIST_RIGHT 313
#define SCROLL_X 316
#define SCROLL_DELAY_MS 300

#if PICO_RP2040
#define FW_PATH "/pico1-apps"
#elif PICO_RP2350
#define FW_PATH "/pico2-apps"
#endif

// Global variables for UI state
static char current_path[512] = FW_PATH;  // Current directory path
static dir_entry_t entries[MAX_ENTRIES];  // Directory entries
static bool listing_truncated = false;
static int entry_count = 0;               // Number of entries in the current directory
static int last_selected_index = 0, selected_index = 0;
static int page_index = 0;
static int last_page_index = -1;
static uint8_t update_required = 0;
static char status_message[256] = "";                     // Status message
static final_selection_callback_t final_callback = NULL;  // Callback for file selection
static bool spanish = false;
static bool help_open = false;
static bool delete_open = false;
static bool info_open = false;
static char delete_path[512];
static uint32_t last_scrolling = 0;                       // for text scrolling in selected entry
// Forward declarations
static void load_directory(const char *path);
static void ui_draw_title(void);
static void ui_draw_directory_list(void);
static void ui_draw_directory_entry(int entry_idx);
static void ui_draw_status_bar(void);
static void ui_draw_empty_tip(void);
static void ui_draw_help(void);
static void ui_refresh(void);
static void format_file_size(off_t size, int type, char *buf, size_t buf_size);
static void get_scrolling_text(const char *text, char *out, size_t out_size, int visible_chars);

// Helper: Draw a filled rectangle
static void draw_filled_rect(int x, int y, int width, int height, int color)
{
  draw_rect_spi(x, y, x + width - 1, y + height - 1, color);
}

// Helper: Draw text at a specific position
static void draw_text(int x, int y, const char *text, int foreground, int background)
{
  ui_text_draw(x, y, text, TEXT_COLS, foreground, background);
}

/* UI strings use CP437 octal escapes for Spanish accents. File paths stay
 * byte-for-byte unchanged for FatFs; filesystem encoding is a separate concern. */
static const char *tr(const char *en, const char *es)
{
  return spanish ? es : en;
}

static void draw_field(int x, int y, const char *text, int cols, int fg, int bg)
{
  ui_text_draw(x, y, text, cols, fg, bg);
}

static void fit_text(const char *text, char *out, size_t capacity, int cols)
{
  if (!capacity) return;
  if (cols < 0) cols = 0;
  if ((size_t)cols >= capacity) cols = (int)capacity - 1;
  size_t n = strlen(text);
  if (n <= (size_t)cols) {
    memcpy(out, text, n + 1);
    return;
  }
  memcpy(out, text, (size_t)cols);
  if (cols >= 3) memcpy(out + cols - 3, "...", 3);
  out[cols] = '\0';
}

static void draw_rule(int y)
{
  draw_rect_spi(0, y, UI_WIDTH - 1, y, COLOR_RULE);
}

/* Draw a reverse-video keycap followed by its normal action label. */
static void draw_shortcut(int x, const char *key, const char *action)
{
  int key_cols = (int)strlen(key);
  draw_field(x, FOOTER_Y, key, key_cols, COLOR_FOOTER, COLOR_FG);
  x += key_cols * UI_TEXT_WIDTH;
  draw_field(x, FOOTER_Y, action, (int)strlen(action), COLOR_FG, COLOR_FOOTER);
}

static void draw_footer(void)
{
  draw_filled_rect(0, FOOTER_Y, UI_WIDTH, FONT_HEIGHT, COLOR_FOOTER);
  draw_shortcut(TEXT_X, " \030\031 ", "");
  draw_shortcut(TEXT_X + 5 * UI_TEXT_WIDTH, " ENT ", tr(" Open", " Abrir"));
  draw_shortcut(TEXT_X + 16 * UI_TEXT_WIDTH, " BS ", tr(" Back", " Atr\240s"));
  if (entry_count > 0 && selected_index >= 0 && selected_index < entry_count &&
      entries[selected_index].type == ENTRY_IS_FILE)
    draw_shortcut(TEXT_X + 26 * UI_TEXT_WIDTH, " DEL ", tr(" Delete", " Borrar"));
  const char *action = tr("-HELP", "-AYUDA");
  draw_shortcut(UI_WIDTH - 1 - (4 + (int)strlen(action)) * UI_TEXT_WIDTH,
                " F1 ", action);
}

/* Status producers continue to use their existing English messages. */
static const char *localized_status(const char *msg, char *out, size_t capacity)
{
  if (!spanish) return msg;
  static const struct { const char *en, *es; } pairs[] = {
    {"Loading app...", "Cargando aplicaci\242n..."},
    {"Checking UF2...", "Comprobando UF2..."},
    {"File deleted", "Archivo eliminado"},
    {"Deletion cancelled", "Eliminaci\242n cancelada"},
    {"ERR: Cannot delete file", "ERR: No se pudo eliminar archivo"},
    {"ERR: SD unavailable", "ERR: SD no disponible"},
    {"Launching...", "Iniciando..."},
    {"ERR: Not for this device", "ERR: No es para este equipo"},
    {"ERR: Bad UF2 file", "ERR: Archivo UF2 inv\240lido"},
    {"ERR: Unexpected error", "ERR: Error inesperado"},
    {"ERR: File must be .uf2", "ERR: El archivo debe ser .uf2"},
    {"Failed to mount SD card!", "No se pudo montar la SD"},
    {"Remounting...", "Montando SD..."},
    {"Failed to remount SD card!", "No se pudo remontar la SD"},
    {"SD card removed.", "Tarjeta SD retirada"},
    {"USB is connected", "USB conectado"},
    {"ERR: Path too long", "ERR: Ruta demasiado larga"},
    {"Invalid bootloader!", "Cargador inv\240lido"},
    {"Erasing flash...", "Borrando flash..."},
    {"Launching RAM-only app", "Iniciando aplicaci\242n RAM"}
  };
  for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); ++i)
    if (!strcmp(msg, pairs[i].en)) return pairs[i].es;
  if (!strncmp(msg, "ERR: UF2 target: ", 17)) {
    snprintf(out, capacity, "ERR: UF2 para: %s", msg + 17);
    return out;
  }
  if (!strncmp(msg, "ERR: UF2 rejected (", 19)) {
    snprintf(out, capacity, "ERR: UF2 rechazado (%s", msg + 19);
    return out;
  }
  if (!strncmp(msg, "Loading ", 8)) {
    snprintf(out, capacity, "Cargando %s", msg + 8);
    return out;
  }
  if (!strncmp(msg, "SEL: ", 5)) return msg;
  return msg;
}

/**
 * Format file size into human-readable string
 * Converts raw byte count to KB or MB with appropriate suffix
 */
static void format_file_size(off_t size, int type, char *buf, size_t buf_size)
{
  if (type == ENTRY_IS_LAST_APP)
  {
    snprintf(buf, buf_size, "");
  }
  else if (type == ENTRY_IS_DIR)
  {
    snprintf(buf, buf_size, "DIR");
  }
  else if (size >= 1024 * 1024)
  {
    double mb = size / (1024.0 * 1024.0);
    snprintf(buf, buf_size, "%.1f MB", mb);
  }
  else
  {
    int kb = size / 1024;
    if (kb < 1) kb = 1;
    snprintf(buf, buf_size, "%d KB", kb);
  }
}

static void set_default_entry()
{
  entry_count = 0;

  const char *filename = pr_binary_info_program_name();

  if (!filename)
  {
    filename = bl_proginfo_filename();
  }

  if (!filename)
  {
    filename = "Current App";
  }

  snprintf(entries[entry_count].name, sizeof(entries[entry_count].name), "[%s]", filename);

  entries[entry_count].type = ENTRY_IS_LAST_APP;
  entries[entry_count].file_size = 0;
}

/**
 * Create scrolling text for long filenames
 * Creates a continuous scroll effect for text that exceeds visible area
 */
static void get_scrolling_text(const char *text, char *out, size_t out_size, int visible_chars)
{
  size_t len = strlen(text);
  if (!out_size) return;
  if (visible_chars < 0) visible_chars = 0;
  if ((size_t)visible_chars >= out_size) visible_chars = (int)out_size - 1;
  if (len <= (size_t)visible_chars) {
    memcpy(out, text, len + 1);
    return;
  }
  size_t cycle = len + 3;
  uint32_t elapsed = (uint32_t)(time_us_64() / 1000) - last_scrolling;
  size_t offset = (elapsed / SCROLL_DELAY_MS) % cycle;
  for (int i = 0; i < visible_chars; ++i) {
    size_t idx = (offset + (size_t)i) % cycle;
    out[i] = idx < len ? text[idx] : ' ';
  }
  out[visible_chars] = '\0';
}

bool has_suffix(const char *filename, const char *suffix)
{
  size_t len_filename = strlen(filename);
  size_t len_suffix = strlen(suffix);
  if (len_filename < len_suffix) return false;
  return strcasecmp(filename + len_filename - len_suffix, suffix) == 0;
}

/* Stable natural order: compare digit runs without integer overflow.
 * Equal names retain their original directory order. */
static unsigned char ascii_fold(unsigned char c)
{
  return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

static bool ascii_digit(unsigned char c) { return c >= '0' && c <= '9'; }

static int natural_compare(const char *a, const char *b)
{
  while (*a && *b) {
    if (ascii_digit(*a) && ascii_digit(*b)) {
      const char *ae = a, *be = b, *az = a, *bz = b;
      while (ascii_digit(*ae)) ++ae;
      while (ascii_digit(*be)) ++be;
      while (az < ae && *az == '0') ++az;
      while (bz < be && *bz == '0') ++bz;
      size_t al = ae - az, bl = be - bz;
      if (al != bl) return al < bl ? -1 : 1;
      int c = memcmp(az, bz, al);
      if (c) return c < 0 ? -1 : 1;
      a = ae; b = be;
      continue;
    }
    int c = (int)ascii_fold(*a) - (int)ascii_fold(*b);
    if (c) return c;
    ++a; ++b;
  }
  return (int)ascii_fold(*a) - (int)ascii_fold(*b);
}

static int entry_rank(int type)
{
  return type == ENTRY_IS_LAST_APP ? 0 : type == ENTRY_IS_DIR ? 1 : 2;
}

static bool entry_before(const dir_entry_t *a, const dir_entry_t *b)
{
  int ar = entry_rank(a->type), br = entry_rank(b->type);
  return ar != br ? ar < br : natural_compare(a->name, b->name) < 0;
}

static void sort_directory(void)
{
  /* Stable insertion sort, no extra directory-sized allocation. */
  static dir_entry_t temp;
  for (int i = 1; i < entry_count; ++i) {
    temp = entries[i];
    int j = i;
    while (j > 0 && entry_before(&temp, &entries[j - 1])) {
      entries[j] = entries[j - 1];
      --j;
    }
    entries[j] = temp;
  }
}

// Load directory entries into the global entries array
static void load_directory(const char *path)
{
  DIR dir;
  FILINFO fno;

  listing_truncated = false;
  FRESULT res = f_opendir(&dir, path);
  if (res != FR_OK)
  {
    entry_count = 0;
    selected_index = 0;
    return;
  }
  entry_count = 0;
  if (strcmp(path, FW_PATH) == 0)
  {
    set_default_entry();
    entry_count = 1;
  }

  while ((f_readdir(&dir, &fno)) == FR_OK)
  {
    if (fno.fname[0] == 0) break;                                // end of dir
    if (fno.fname[0] == '.') continue;                           // hide dotfiles
    if (fno.fattrib & AM_HID || fno.fattrib & AM_SYS) continue;  // hide hidden files
    bool is_dir = (fno.fattrib & AM_DIR) != 0;
    if (!is_dir && !has_suffix(fno.fname, ".uf2")) continue;
    if (entry_count >= MAX_ENTRIES) { listing_truncated = true; break; }

    strlcpy(entries[entry_count].name, fno.fname, sizeof(entries[entry_count].name));

    // Determine if the entry is a directory and get file size
    entries[entry_count].type = is_dir ? ENTRY_IS_DIR : ENTRY_IS_FILE;
    entries[entry_count].file_size = is_dir ? 0 : fno.fsize;
    entries[entry_count].inspection = UF2_INSPECT_UNKNOWN;
    memset(&entries[entry_count].header, 0, sizeof(entries[entry_count].header));
    entry_count++;
  }
  f_closedir(&dir);
  sort_directory();
  static char inspect_path[512];
  for (int i = 0; i < entry_count; ++i) {
    if (entries[i].type != ENTRY_IS_FILE) continue;
    int n = snprintf(inspect_path, sizeof(inspect_path), "%s/%s", path, entries[i].name);
    if (n >= 0 && n < (int)sizeof(inspect_path))
      entries[i].inspection = uf2_inspect_info(inspect_path, &entries[i].header);
  }
  selected_index = 0;
}

// Draw the title header
static void ui_draw_title(void)
{
  draw_filled_rect(0, TITLE_Y, UI_WIDTH, FONT_HEIGHT, COLOR_BG);
  draw_field(TEXT_X, TITLE_Y, "PicoLoader " PICO_PROGRAM_VERSION_STRING,
             43, COLOR_FG, COLOR_BG);
}

static void ui_draw_empty_tip()
{
  draw_text(TEXT_X + 6, LIST_Y + 6 * FONT_HEIGHT,
            tr("No UF2 files or directories", "Sin archivos UF2 ni carpetas"), COLOR_META, COLOR_BG);
  draw_text(TEXT_X + 6, LIST_Y + 7 * FONT_HEIGHT,
            tr("Backspace to go back", "Backspace para volver"), COLOR_FG, COLOR_BG);
}

// Draw the current path header
void text_directory_ui_update_path(void)
{
  char path[44];
  char counter[12];
  draw_filled_rect(0, PATH_Y, UI_WIDTH, FONT_HEIGHT, COLOR_BG);
  if (!sd_insert_state) {
    fit_text(tr("SD card not found", "Tarjeta SD ausente"), path, sizeof(path), 43);
  } else {
    size_t len = strlen(current_path);
    if (len <= 40) snprintf(path, sizeof(path), "SD:%s", current_path);
    else snprintf(path, sizeof(path), "SD:...%s", current_path + len - 37);
  }
  draw_field(TEXT_X, PATH_Y, path, 43, COLOR_PATH, COLOR_BG);
  snprintf(counter, sizeof(counter), "%d/%d%s", entry_count ? selected_index + 1 : 0, entry_count, listing_truncated ? "+" : "");
  draw_field(UI_WIDTH - 1 - (int)strlen(counter) * UI_TEXT_WIDTH,
             PATH_Y, counter, (int)strlen(counter), listing_truncated ? COLOR_WARNING : COLOR_META, COLOR_BG);
  draw_rule(27);
}

/**
 * Draw a single directory entry
 *
 * @param entry_idx Index of the entry in the entries array
 * @param posY Vertical position to draw the entry
 * @param font_height Height of the font
 * @param is_selected Whether this entry is currently selected
 */
static void ui_draw_directory_entry(int entry_idx)
{
  if (entry_idx < page_index || entry_idx >= page_index + ITEMS_PER_PAGE ||
      entry_idx < 0 || entry_idx >= entry_count) return;
  int y = LIST_Y + (entry_idx - page_index) * FONT_HEIGHT;
  const dir_entry_t *entry = &entries[entry_idx];
  bool selected = entry_idx == selected_index;
  int bg = selected ? COLOR_HIGHLIGHT : COLOR_BG;
  int fg = COLOR_FG;
  const char *symbol = " ";
  int symbol_color = COLOR_FG;
  if (entry->type == ENTRY_IS_DIR) {
    symbol = ">";
    symbol_color = COLOR_DIR;
    if (!selected) fg = COLOR_DIR;
  } else if (entry->type == ENTRY_IS_LAST_APP) {
    symbol = "*";
    symbol_color = COLOR_CURRENT;
  } else {
    switch (entry->inspection) {
      case UF2_INSPECT_MATCH: break;
      case UF2_INSPECT_WARNING: symbol = "!"; symbol_color = COLOR_WARNING; break;
      case UF2_INSPECT_BLOCKED: symbol = "X"; symbol_color = COLOR_BLOCKED; break;
      case UF2_INSPECT_RAM: symbol = "R"; symbol_color = COLOR_PATH; break;
      default: symbol = "?"; symbol_color = COLOR_PATH; break;
    }
  }

  draw_filled_rect(0, y, FILE_NAME_X - 1, FONT_HEIGHT, COLOR_BG);
  draw_filled_rect(FILE_NAME_X - 1, y, LIST_RIGHT - FILE_NAME_X + 1, FONT_HEIGHT, bg);
  draw_field(TEXT_X, y, symbol, 1, symbol_color, COLOR_BG);
  char name[FILE_NAME_VISIBLE_CHARS + 1];
  if (selected) get_scrolling_text(entry->name, name, sizeof(name), FILE_NAME_VISIBLE_CHARS);
  else fit_text(entry->name, name, sizeof(name), FILE_NAME_VISIBLE_CHARS);
  draw_field(FILE_NAME_X, y, name, FILE_NAME_VISIBLE_CHARS, fg, bg);

  char size[20];
  format_file_size(entry->file_size, entry->type, size, sizeof(size));
  size_t len = strlen(size);
  if (len > FILE_SIZE_COLS) len = FILE_SIZE_COLS;
  draw_field(LIST_RIGHT - (int)len * UI_TEXT_WIDTH, y, size, (int)len,
             selected ? COLOR_FG : COLOR_META, bg);
}

/**
 * Update only the selected entry row
 * This is an optimization to avoid redrawing the entire directory list
 * when only the selected entry needs to be updated (e.g., for scrolling text)
 */
static void ui_update_selected_entry()
{
  if (last_selected_index != selected_index) ui_draw_directory_entry(last_selected_index);
  ui_draw_directory_entry(selected_index);
  last_selected_index = selected_index;
}

static void ui_scroll_selected_entry()
{
  static uint32_t last_scroll_update = 0;
  uint32_t now = (uint32_t)(time_us_64() / 1000);
  if (help_open || delete_open || info_open || entry_count <= 0 || selected_index < 0 || selected_index >= entry_count) return;
  if (now - last_scroll_update >= SCROLL_UPDATE_MS) {
    last_scroll_update = now;
    if (strlen(entries[selected_index].name) > FILE_NAME_VISIBLE_CHARS) {
      ui_draw_directory_entry(selected_index);
      ui_draw_status_bar();
    }
  }
}

static void ui_clear_directory_list(void)
{
  /* Only the real Current App entry may remain accessible while FAT is unmounted. */
  entry_count = (entry_count > 0 && entries[0].type == ENTRY_IS_LAST_APP) ? 1 : 0;
  selected_index = last_selected_index = 0;
  listing_truncated = false;
  help_open = false;
  delete_open = false;
  info_open = false;
  ui_refresh();
}

// Draw the directory list
static void ui_draw_directory_list(void)
{
  if (entry_count <= 0) selected_index = 0;
  page_index = (selected_index / ITEMS_PER_PAGE) * ITEMS_PER_PAGE;
  bool redraw = update_required || page_index != last_page_index || entry_count <= 0;
  if (redraw) {
    draw_filled_rect(0, LIST_Y, UI_WIDTH, ITEMS_PER_PAGE * FONT_HEIGHT, COLOR_BG);
    if (entry_count <= 0) ui_draw_empty_tip();
    else for (int i = page_index; i < page_index + ITEMS_PER_PAGE && i < entry_count; ++i)
      ui_draw_directory_entry(i);
    last_page_index = page_index;
    last_selected_index = selected_index;
  } else if (entry_count > 0) {
    ui_update_selected_entry();
  }
  if (entry_count > ITEMS_PER_PAGE) {
    const int height = ITEMS_PER_PAGE * FONT_HEIGHT;
    int thumb = height * ITEMS_PER_PAGE / entry_count;
    if (thumb < 8) thumb = 8;
    int max_page = (entry_count - 1) / ITEMS_PER_PAGE;
    int offset = (height - thumb) * (page_index / ITEMS_PER_PAGE) / max_page;
    draw_filled_rect(SCROLL_X, LIST_Y, 3, height, COLOR_RULE);
    draw_filled_rect(SCROLL_X, LIST_Y + offset, 3, thumb, COLOR_PATH);
  }
  update_required = 0;
  text_directory_ui_update_path();
  ui_draw_status_bar();
}

// Draw the status bar
static void ui_draw_status_bar(void)
{
  if (help_open || delete_open || info_open) return;
  draw_rule(263);
  draw_filled_rect(0, META_Y, UI_WIDTH, 3 * FONT_HEIGHT, COLOR_BG);
  char line[TEXT_COLS + 1];
  char translated[256];
  char detail[44];
  const char *hint = tr("Select an entry", "Seleccionar una entrada");
  if (entry_count > 0 && selected_index >= 0 && selected_index < entry_count) {
    const dir_entry_t *entry = &entries[selected_index];
    const char *type = "UF2 FILE";
    int color = COLOR_META;
    if (entry->type == ENTRY_IS_DIR) {
      type = tr("> DIRECTORY", "> CARPETA");
      color = COLOR_DIR;
      hint = tr("Enter to browse directory", "Enter para explorar carpeta");
    } else if (entry->type == ENTRY_IS_LAST_APP) {
      type = tr("* CURRENT APPLICATION", "* Aplicaci\242n actual");
      color = COLOR_CURRENT;
      hint = tr("Enter to start current app", "Enter para iniciar aplicaci\242n");
    } else {
      type = tr("UF2 FILE", "ARCHIVO UF2");
      switch (entry->inspection) {
        case UF2_INSPECT_MATCH: hint = tr("Enter: validate/load   F2: info", "Enter: valida/carga   F2: info"); break;
        case UF2_INSPECT_WARNING: hint = tr("! Unusual flash start; Enter to check", "! Inicio flash inusual; Enter verifica"); color = COLOR_WARNING; break;
        case UF2_INSPECT_BLOCKED: hint = tr("X Invalid or incompatible UF2", "X UF2 inv\240lido o incompatible"); color = COLOR_BLOCKED; break;
        case UF2_INSPECT_RAM: hint = tr("R RAM target; Enter to validate", "R Destino RAM; Enter valida"); color = COLOR_PATH; break;
        default: hint = tr("? Target unknown; Enter to check", "? Destino desconocido; Enter verifica"); color = COLOR_PATH; break;
      }
      if (entry->inspection == UF2_INSPECT_BLOCKED) type = tr("X UF2 REJECTED", "X UF2 RECHAZADO");
      else if (entry->header.has_family && (entry->inspection == UF2_INSPECT_MATCH ||
               entry->inspection == UF2_INSPECT_WARNING || entry->inspection == UF2_INSPECT_RAM)) {
        const char *family = uf2_family_name(entry->header.family_id);
        if (family) {
          snprintf(detail, sizeof(detail), "%s | %s", family,
                   entry->inspection == UF2_INSPECT_RAM ? "RAM" : "FLASH");
          type = detail;
        }
      }
    }
    draw_text(TEXT_X, META_Y, type, color, COLOR_BG);
    char size[20];
    format_file_size(entry->file_size, entry->type, size, sizeof(size));
    int n = (int)strlen(size);
    if (n > 0 && n <= FILE_SIZE_COLS)
      draw_field(UI_WIDTH - 1 - n * UI_TEXT_WIDTH, META_Y, size, n, COLOR_META, COLOR_BG);
    get_scrolling_text(entry->name, line, sizeof(line), TEXT_COLS);
    draw_text(TEXT_X, META_Y + FONT_HEIGHT, line, COLOR_FG, COLOR_BG);
  } else {
    hint = tr("Backspace to return", "Backspace para volver");
  }
  const char *status = status_message[0] ? localized_status(status_message, translated, sizeof(translated)) : hint;
  fit_text(status, line, sizeof(line), TEXT_COLS);
  int status_color = !strncmp(status_message, "ERR:", 4) ? RGB(255, 85, 85) : COLOR_META;
  draw_text(TEXT_X, META_Y + 2 * FONT_HEIGHT, line, status_color, COLOR_BG);
  draw_rule(305);
  draw_footer();
}

/* Replace only the status row; the selected file stays visible. */
void text_directory_ui_progress(bool checking, uint32_t done, uint32_t total)
{
  if (!total || help_open || delete_open || info_open) return;
  if (done > total) done = total;
  unsigned percent = (unsigned)((uint64_t)done * 100u / total);
  char label[24];
  snprintf(label, sizeof(label), "%s %u%%",
           checking ? tr("Check", "Validar") : tr("Write", "Grabar"), percent);
  const int y = META_Y + 2 * FONT_HEIGHT;
  draw_filled_rect(0, y, UI_WIDTH, FONT_HEIGHT, COLOR_BG);
  draw_field(TEXT_X, y, label, 20, COLOR_FG, COLOR_BG);
  const int bx = 122, bw = 196;
  draw_filled_rect(bx, y + 2, bw, 9, COLOR_RULE);
  draw_filled_rect(bx + 1, y + 3, bw - 2, 7, COLOR_BG);
  int fill = (bw - 2) * percent / 100;
  if (fill) draw_filled_rect(bx + 1, y + 3, fill, 7,
                            checking ? COLOR_PATH : COLOR_CURRENT);
}

void text_directory_ui_update_title()
{
  if (help_open || delete_open || info_open) return;
  int pcnt = keypad_get_battery();
  if (pcnt < 0) return;
  if (pcnt > 100) pcnt = 100;
  char buf[8];
  snprintf(buf, sizeof(buf), "%d%%", pcnt);
  draw_filled_rect(265, TITLE_Y, 55, FONT_HEIGHT, COLOR_BG);
  draw_field(299 - (int)strlen(buf) * UI_TEXT_WIDTH, TITLE_Y, buf, 4, COLOR_META, COLOR_BG);
  draw_battery_icon(302, 3, pcnt * 13 / 100);
}

// Refresh the entire UI
static void ui_refresh(void)
{
  draw_filled_rect(0, 0, UI_WIDTH, UI_HEIGHT, COLOR_BG);
  update_required = 1;
  last_page_index = -1;
  last_scrolling = (uint32_t)(time_us_64() / 1000);
  ui_draw_title();
  ui_draw_directory_list();
  text_directory_ui_update_title();
}

static void ui_draw_help(void)
{
  draw_filled_rect(0, 0, UI_WIDTH, UI_HEIGHT, COLOR_BG);
  draw_text(TEXT_X, TITLE_Y, tr("PicoLoader - Help", "PicoLoader - Ayuda"), COLOR_FG, COLOR_BG);
  draw_text(TEXT_X, PATH_Y, tr("Keyboard", "Teclado"), COLOR_PATH, COLOR_BG);
  draw_rule(27);
  draw_text(TEXT_X, 29, tr("\030 / \031       Select entry", "\030 / \031       Seleccionar entrada"), COLOR_FG, COLOR_BG);
  draw_text(TEXT_X, 42, tr("Left/Right  Previous/Next page", "Izq./Der.   P\240gina anterior/siguiente"), COLOR_FG, COLOR_BG);
  draw_text(TEXT_X, 55, tr("Enter       Open / Load", "Enter       Abrir / Cargar"), COLOR_FG, COLOR_BG);
  draw_text(TEXT_X, 68, tr("Backspace   Parent directory", "Backspace   Carpeta anterior"), COLOR_FG, COLOR_BG);
  draw_text(TEXT_X, 81, tr("F1          Close help", "F1          Cerrar ayuda"), COLOR_FG, COLOR_BG);
  draw_text(TEXT_X, 94, tr("F2          Change language", "F2          Cambiar idioma"), COLOR_FG, COLOR_BG);
  draw_text(TEXT_X, 107, tr("DEL         Delete UF2 file", "DEL         Eliminar archivo UF2"), COLOR_FG, COLOR_BG);
  draw_rule(122);
  draw_text(TEXT_X, 130, tr("> Directory", "> Carpeta"), COLOR_DIR, COLOR_BG);
  draw_text(TEXT_X, 143, tr("* Current application", "* Aplicaci\242n actual"), COLOR_CURRENT, COLOR_BG);
  draw_text(TEXT_X, 156, tr("(blank) Matching family", "(vac\241o) Familia compatible"), COLOR_FG, COLOR_BG);
  draw_text(TEXT_X, 169, tr("! Unusual flash start", "! Inicio flash inusual"), COLOR_WARNING, COLOR_BG);
  draw_text(TEXT_X, 182, tr("X Invalid or incompatible UF2", "X UF2 inv\240lido o incompatible"), COLOR_BLOCKED, COLOR_BG);
  draw_text(TEXT_X, 195, tr("? Unknown target / read error", "? Destino desconocido / error de lectura"), COLOR_PATH, COLOR_BG);
  draw_text(TEXT_X, 208, tr("R RAM target (header only)", "R Destino RAM (solo cabecera)"), COLOR_PATH, COLOR_BG);
  draw_text(TEXT_X, 221, tr("F2: UF2 information (in directory)", "F2: Informaci\242n UF2 (en directorio)"), COLOR_FG, COLOR_BG);
  draw_text(TEXT_X, 234, tr("Header check does not guarantee boot.", "La cabecera no garantiza el arranque."), COLOR_META, COLOR_BG);
  draw_text(TEXT_X, 247, tr("Delete: Y/N; ESC/BS cancel", "Borrar: S/N; ESC/BS cancelan"), COLOR_FG, COLOR_BG);
  draw_text(TEXT_X, 260, tr("F3/F4       First/last entry", "F3/F4       Primera/\243ltima entrada"), COLOR_FG, COLOR_BG);
  draw_text(TEXT_X, 273, tr("F2 toggles EN/ES for this session", "F2 alterna EN/ES en esta sesi\242n"), COLOR_META, COLOR_BG);
  draw_rule(305);
  draw_filled_rect(0, FOOTER_Y, UI_WIDTH, FONT_HEIGHT, COLOR_FOOTER);
  draw_shortcut(TEXT_X, " F1 ", tr("-BACK", "-VOLVER"));
  draw_shortcut(TEXT_X + 14 * UI_TEXT_WIDTH, " F2 ", tr("-LANGUAGE", "-IDIOMA"));
}

void move_selection(int dir)
{
  if (entry_count <= 0) return;
  last_selected_index = selected_index;
  selected_index = (selected_index + dir) % entry_count;
  if (selected_index < 0) selected_index += entry_count;
  status_message[0] = '\0';
  last_scrolling = (uint32_t)(time_us_64() / 1000);
  ui_draw_directory_list();
}

static void move_page(int direction)
{
  if (entry_count <= 0) return;
  int target = selected_index + direction * ITEMS_PER_PAGE;
  if (target < 0) target = 0;
  if (target >= entry_count) target = entry_count - 1;
  move_selection(target - selected_index);
}

void enter_dir(void)
{
  static char new_path[512];
  int n = snprintf(new_path, sizeof(new_path), "%s/%s", current_path, entries[selected_index].name);
  if (n < 0 || n >= (int)sizeof(new_path)) {
    text_directory_ui_set_status("ERR: Path too long");
    return;
  }
  strlcpy(current_path, new_path, sizeof(current_path));
  load_directory(current_path);
  status_message[0] = '\0';
  ui_refresh();
}

void leave_dir(void)
{
  if (strcmp(current_path, FW_PATH) != 0) {
    char *last_slash = strrchr(current_path, '/');
    static char child[256];
    if (!last_slash) return;
    strlcpy(child, last_slash + 1, sizeof(child));
    *last_slash = '\0';
    if (current_path[0] == '\0') strlcpy(current_path, FW_PATH, sizeof(current_path));
    load_directory(current_path);
    for (int i = 0; i < entry_count; ++i) {
      if (entries[i].type == ENTRY_IS_DIR && !strcmp(entries[i].name, child)) {
        selected_index = i;
        break;
      }
    }
    status_message[0] = '\0';
    ui_refresh();
  }
}

/* Modal confirmation: keep the exact path stable until explicit confirmation. */
static void begin_delete(void)
{
  if (entry_count <= 0 || selected_index < 0 || selected_index >= entry_count ||
      entries[selected_index].type != ENTRY_IS_FILE) return;
  if (!sd_card_inserted()) return;
  const dir_entry_t *entry = &entries[selected_index];
  if (!has_suffix(entry->name, ".uf2")) return;
  int n = snprintf(delete_path, sizeof(delete_path), "%s/%s", current_path, entry->name);
  if (n < 0 || n >= (int)sizeof(delete_path)) {
    text_directory_ui_set_status("ERR: Path too long");
    return;
  }
  delete_open = true;

  /* Overlay only the dialog rectangle; redraw the list when it closes. */
  enum { MODAL_COLS = 42, MODAL_PAD = 6 };
  const int w = MODAL_COLS * UI_TEXT_WIDTH + 2 * MODAL_PAD;
  const int x = (UI_WIDTH - w) / 2;
  const int tx = x + MODAL_PAD;
  const size_t len = strlen(entry->name);
  const int rows = (int)((len + MODAL_COLS - 1) / MODAL_COLS);
  const int h = 2 * MODAL_PAD + (rows + 5) * FONT_HEIGHT + 8;
  const int y = (UI_HEIGHT - h) / 2;
  int ty = y + MODAL_PAD;

  /* Pixel-based dialog standard: six black pixels on every side. */
  enum { MODAL_GUTTER = 6 };
  draw_filled_rect(x - MODAL_GUTTER, y - MODAL_GUTTER,
                   w + 2 * MODAL_GUTTER, h + 2 * MODAL_GUTTER, COLOR_BG);
  draw_filled_rect(x, y, w, h, COLOR_WARNING);
  draw_filled_rect(x + 1, y + 1, w - 2, h - 2, COLOR_BG);
  draw_field(tx, ty, tr("DELETE UF2 FILE?", "\250ELIMINAR ARCHIVO UF2?"),
             MODAL_COLS, COLOR_WARNING, COLOR_BG);
  ty += FONT_HEIGHT + 4;
  draw_rect_spi(tx, ty - 2, x + w - MODAL_PAD - 1, ty - 2, COLOR_RULE);

  char line[MODAL_COLS + 1];
  for (size_t offset = 0; offset < len; offset += MODAL_COLS) {
    size_t ncols = len - offset;
    if (ncols > MODAL_COLS) ncols = MODAL_COLS;
    memcpy(line, entry->name + offset, ncols);
    line[ncols] = '\0';
    draw_field(tx, ty, line, MODAL_COLS, COLOR_FG, COLOR_BG);
    ty += FONT_HEIGHT;
  }
  format_file_size(entry->file_size, entry->type, line, sizeof(line));
  draw_field(tx, ty, line, MODAL_COLS, COLOR_META, COLOR_BG);
  ty += FONT_HEIGHT;
  draw_field(tx, ty, tr("Remove from SD card?", "\250Eliminar de la tarjeta SD?"),
             MODAL_COLS, COLOR_FG, COLOR_BG);
  ty += FONT_HEIGHT;
  draw_field(tx, ty, tr("This cannot be undone.", "Esta acci\242n es irreversible."),
             MODAL_COLS, COLOR_BLOCKED, COLOR_BG);
  ty += FONT_HEIGHT + 4;
  draw_filled_rect(tx, ty, MODAL_COLS * UI_TEXT_WIDTH, FONT_HEIGHT, COLOR_FOOTER);
  draw_field(tx, ty, tr(" Y ", " S "), 3, COLOR_FOOTER, COLOR_FG);
  draw_field(tx + 3 * UI_TEXT_WIDTH, ty, tr(" Delete", " Eliminar"),
             10, COLOR_FG, COLOR_FOOTER);
  draw_field(tx + 15 * UI_TEXT_WIDTH, ty, " N ", 3, COLOR_FOOTER, COLOR_FG);
  draw_field(tx + 18 * UI_TEXT_WIDTH, ty, tr(" Cancel", " Cancelar"),
             10, COLOR_FG, COLOR_FOOTER);
  draw_field(tx + 32 * UI_TEXT_WIDTH, ty, " ESC/BS ", 8, COLOR_FOOTER, COLOR_FG);
}

static void finish_delete(bool confirmed)
{
  int old_index = selected_index;
  const char *message = "Deletion cancelled";
  delete_open = false;
  if (confirmed) {
    if (!sd_card_inserted()) {
      ui_clear_directory_list();
      text_directory_ui_set_status("ERR: SD unavailable");
      return;
    }
    /* Recheck the object on disk, not only the cached directory entry. */
    static FILINFO info;
    if (!has_suffix(delete_path, ".uf2") ||
        f_stat(delete_path, &info) != FR_OK ||
        (info.fattrib & (AM_DIR | AM_HID | AM_SYS | AM_RDO)) ||
        f_unlink(delete_path) != FR_OK) {
      message = "ERR: Cannot delete file";
    } else {
      message = "File deleted";
    }
    load_directory(current_path);
    selected_index = entry_count > 0 ? (old_index < entry_count ? old_index : entry_count - 1) : 0;
  }
  strlcpy(status_message, message, sizeof(status_message));
  ui_refresh();
}

/* Read-only information overlay; declared metadata is not a full validation. */
static void show_file_info(void)
{
  if (entry_count <= 0 || selected_index < 0 || selected_index >= entry_count ||
      entries[selected_index].type != ENTRY_IS_FILE) return;
  const dir_entry_t *e = &entries[selected_index];
  enum { COLS = 42, PAD = 6, GUTTER = 6 };
  const int w = COLS * UI_TEXT_WIDTH + 2 * PAD;
  const int x = (UI_WIDTH - w) / 2;
  const int tx = x + PAD;
  size_t len = strlen(e->name);
  int rows = (len + COLS - 1) / COLS;
  int h = 2 * PAD + (rows + 10) * FONT_HEIGHT + 4;
  int y = (UI_HEIGHT - h) / 2, ty = y + PAD;
  char line[COLS + 1];
  static uf2_program_info_t program;
  static char path[512];
  memset(&program, 0, sizeof(program));
  int path_len = snprintf(path, sizeof(path), "%s/%s", current_path, e->name);
  if (path_len >= 0 && path_len < (int)sizeof(path))
    uf2_read_program_info(path, &program);
  info_open = true;
  draw_filled_rect(x-GUTTER, y-GUTTER, w+2*GUTTER, h+2*GUTTER, COLOR_BG);
  draw_filled_rect(x,y,w,h,COLOR_PATH);
  draw_filled_rect(x+1,y+1,w-2,h-2,COLOR_BG);
  draw_field(tx,ty,tr("UF2 INFORMATION","INFORMACI\340N UF2"),COLS,COLOR_PATH,COLOR_BG);
  ty += FONT_HEIGHT + 4;
  for (size_t p = 0; p < len; p += COLS) {
    size_t n = len-p > COLS ? COLS : len-p;
    memcpy(line,e->name+p,n); line[n]=0;
    draw_field(tx,ty,line,COLS,COLOR_FG,COLOR_BG); ty+=FONT_HEIGHT;
  }
  snprintf(line,sizeof(line),"%s: %s",tr("Name","Nombre"),program.name[0]?program.name:tr("not available","no disponible"));
  draw_field(tx,ty,line,COLS,COLOR_FG,COLOR_BG); ty+=FONT_HEIGHT;
  snprintf(line,sizeof(line),"%s: %s",tr("Version","Versi\242n"),program.version[0]?program.version:tr("not available","no disponible"));
  draw_field(tx,ty,line,COLS,COLOR_FG,COLOR_BG); ty+=FONT_HEIGHT;
  const char *family = e->header.has_family ? uf2_family_name(e->header.family_id) : NULL;
  if (family) snprintf(line,sizeof(line),"%s: %s",tr("Family","Familia"),family);
  else if (e->header.has_family) snprintf(line,sizeof(line),"ID: 0x%08lX",(unsigned long)e->header.family_id);
  else snprintf(line,sizeof(line),"%s",tr("Family: unknown","Familia: desconocida"));
  draw_field(tx,ty,line,COLS,COLOR_FG,COLOR_BG); ty+=FONT_HEIGHT;
  snprintf(line,sizeof(line),"%s: %lu B",tr("File","Archivo"),(unsigned long)e->file_size);
  draw_field(tx,ty,line,COLS,COLOR_META,COLOR_BG); ty+=FONT_HEIGHT;
  if (e->header.payload_bytes) snprintf(line,sizeof(line),"%s: %lu B",tr("Declared data","Datos declarados"),(unsigned long)e->header.payload_bytes);
  else snprintf(line,sizeof(line),"%s",tr("Declared data: unknown","Datos declarados: desconocidos"));
  draw_field(tx,ty,line,COLS,COLOR_META,COLOR_BG); ty+=FONT_HEIGHT;
  if (e->header.payload_bytes) snprintf(line,sizeof(line),"%s: 0x%08lX",tr("Start address","Direcci\242n inicial"),(unsigned long)e->header.address);
  else snprintf(line,sizeof(line),"%s",tr("Start address: unknown","Direcci\242n inicial: desconocida"));
  draw_field(tx,ty,line,COLS,COLOR_META,COLOR_BG); ty+=FONT_HEIGHT;
  draw_field(tx,ty,tr("Header data only; not proof of boot.","Solo cabecera; no garantiza arranque."),COLS,COLOR_WARNING,COLOR_BG); ty+=FONT_HEIGHT;
  draw_field(tx,ty,e->inspection==UF2_INSPECT_BLOCKED?tr("X Rejected","X Rechazado"):tr("Structure checked on load.","Estructura verificada al cargar."),COLS,e->inspection==UF2_INSPECT_BLOCKED?COLOR_BLOCKED:COLOR_META,COLOR_BG); ty+=FONT_HEIGHT;
  draw_filled_rect(tx,ty,COLS*UI_TEXT_WIDTH,FONT_HEIGHT,COLOR_FOOTER);
  draw_field(tx,ty," F2/ESC/BS ",11,COLOR_FOOTER,COLOR_FG);
  draw_field(tx+11*UI_TEXT_WIDTH,ty,tr(" Close"," Cerrar"),COLS-11,COLOR_FG,COLOR_FOOTER);
}

// Handle key events for navigation and selection
void process_key_event()
{
  int key = keypad_get_key();
  if (key <= 0)
  {
    return;
  }

  if (info_open) {
    if (key == KEY_F2 || key == KEY_ESCAPE || key == KEY_ESCAPE_ASCII || key == KEY_BACKSPACE) {
      info_open = false;
      ui_refresh();
    }
    return;
  }
  if (delete_open) {
    if (key == 'n' || key == 'N' || key == KEY_BACKSPACE ||
        key == KEY_ESCAPE || key == KEY_ESCAPE_ASCII)
      finish_delete(false);
    else if (spanish ? (key == 's' || key == 'S') : (key == 'y' || key == 'Y'))
      finish_delete(true);
    return;
  }

  if (help_open) {
    if (key == KEY_F2) {
      spanish = !spanish;
      ui_draw_help();
    } else if (key == KEY_F1 || key == KEY_BACKSPACE) {
      help_open = false;
      ui_refresh();
    }
    return;
  }
  if (key == KEY_F1) {
    help_open = true;
    ui_draw_help();
    return;
  }

  switch (key)
  {
    case KEY_ARROW_UP:
      move_selection(-1);
      break;
    case KEY_ARROW_DOWN:
      move_selection(1);
      break;
    case KEY_ARROW_LEFT:
      move_page(-1);
      break;
    case KEY_ARROW_RIGHT:
      move_page(1);
      break;
    case KEY_ENTER:
      if (entry_count <= 0)
      {
        break;
      }

      {
        switch (entries[selected_index].type)
        {
          case ENTRY_IS_DIR:
            enter_dir();
            break;
          case ENTRY_IS_LAST_APP:
            if (final_callback)
            {
              final_callback(NULL);
            }
            break;
          default:
            if (final_callback)
            {
              static char final_selected[512];
              int n = snprintf(final_selected, sizeof(final_selected), "%s/%s", current_path,
                               entries[selected_index].name);
              if (n < 0 || n >= (int)sizeof(final_selected))
                text_directory_ui_set_status("ERR: Path too long");
              else final_callback(final_selected);
            }
        }
      }
      break;
    case 0x83: /* F3 */
      move_selection(-selected_index);
      break;
    case 0x84: /* F4 */
      if (entry_count > 0) move_selection(entry_count - 1 - selected_index);
      break;
    case KEY_F2:
      show_file_info();
      break;
    case KEY_DELETE:
      begin_delete();
      break;
    case KEY_BACKSPACE:
      leave_dir();
      break;
    default:
      break;
  }
}

// Public API: Set the final selection callback
void text_directory_ui_set_final_callback(final_selection_callback_t callback)
{
  final_callback = callback;
}

// Public API: Initialize the UI
void text_directory_ui_init(void)
{
  spanish = false;
  help_open = false;
  delete_open = false;
  info_open = false;
  status_message[0] = '\0';
  strlcpy(current_path, FW_PATH, sizeof(current_path));
  load_directory(current_path);
  ui_refresh();
}

// Public API: Set a status message
void text_directory_ui_set_status(const char *msg)
{
  if (entry_count > 0 && selected_index >= 0 && selected_index < entry_count &&
      entries[selected_index].type == ENTRY_IS_FILE &&
      (!strcmp(msg, "ERR: Bad UF2 file") || !strcmp(msg, "ERR: Not for this device") ||
       !strncmp(msg, "ERR: UF2 target: ", 17) || !strncmp(msg, "ERR: UF2 rejected (", 19))) {
    entries[selected_index].inspection = UF2_INSPECT_BLOCKED;
    if (!help_open && !delete_open && !info_open) ui_draw_directory_entry(selected_index);
  }
  if (strcmp(status_message, msg) == 0)
  {
    return;
  }
  strlcpy(status_message, msg, sizeof(status_message));
  ui_draw_status_bar();
}

void ui_bat_update(void)
{
  static int next_bat_update = 0;
  int uptime_ms = time_us_64() / 1000;

  if (uptime_ms - next_bat_update < 0)
  {
    return;
  }

  next_bat_update = uptime_ms + BAT_UPDATE_MS;
  text_directory_ui_update_title();
}

void ui_sd_remount()
{
  // Once reinserted, update the UI and reinitialize filesystem
  text_directory_ui_set_status("Remounting...");
  bool mounted = false;
  for (int retry = 5; retry > 0 && !mounted; retry--)
  {
    sleep_ms(500);
    mounted = fs_init();
  }

  if (!mounted)
  {
    text_directory_ui_set_status("Failed to remount SD card!");
    sleep_ms(2000);
    reboot();
  }

  // Refresh the directory listing
  load_directory(current_path);
  help_open = false;
  delete_open = false;
  info_open = false;
  status_message[0] = '\0';
  ui_refresh();
}

void ui_sd_removed()
{
  fs_deinit();

  ui_clear_directory_list();
  text_directory_ui_set_status("SD card removed.");

  // Wait until the SD card is reinserted
  while (!sd_card_inserted())
  {
    ui_bat_update();
    process_key_event();

    sleep_ms(20);
  }

  ui_sd_remount();
}

#if ENABLE_USB
void ui_usb_mount()
{
  fs_deinit();

  ui_clear_directory_list();
  text_directory_ui_set_status("USB is connected");

  // Run mass storage until usb is disconnected
  while (usb_msc_is_mounted())
  {
    tud_task();
    __wfe();
  }

  ui_sd_remount();
}
#endif

// Public API: Main event loop for the UI
void text_directory_ui_run(void)
{
  process_key_event();

  ui_scroll_selected_entry();

  ui_bat_update();

  // Check for SD card removal during runtime
  if (!sd_card_inserted())
  {
    ui_sd_removed();
  }
#if ENABLE_USB
  tud_task();

  if (usb_msc_is_mounted())
  {
    ui_usb_mount();
  }
#endif

}

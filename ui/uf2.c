// UF2 parser implementation
// Originally from https://github.com/muzkr/hachi
// Copyright (c) 2024 muzkr
// Modified for SD boot by pelrun 2025

#include <pico.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

#include "boot/uf2.h"
#include "hardware/flash.h"
#include "pico/bootrom.h"
#include "pico/binary_info.h"

#include "debug.h"
#include "proginfo.h"
#include "text_directory_ui.h"
#include "uf2.h"
#include "ff.h"
#include "ui.h"

uintptr_t prog_area_end;

typedef struct
{
  const char* filename;
  uint32_t prog_addr;
  uint32_t num_blks;
  uint32_t num_blks_read;
  uint32_t num_blks_written;
  uint32_t family_id;
  bool malformed_uf2;  // indicates a badly formed pico2 uf2
} prog_state_t;

static struct uf2_block _block_buf __attribute((aligned(256)));
static prog_state_t s __attribute((aligned(4)));

/* Format only a family actually observed in a rejected UF2 block. */
const char *uf2_family_name(uint32_t family_id)
{
  switch (family_id)
  {
    case RP2040_FAMILY_ID: return "RP2040";
    case RP2350_ARM_NS_FAMILY_ID: return "RP2350 ARM NS";
    case RP2350_ARM_S_FAMILY_ID: return "RP2350 ARM S";
    case RP2350_RISCV_FAMILY_ID: return "RP2350 RISC-V";
    default: return NULL;
  }
}

const char *uf2_rejected_family_name(void) { return uf2_family_name(s.family_id); }

uint32_t uf2_rejected_family_id(void) { return s.family_id; }

static bool check_generic_block(const struct uf2_block* b);
static bool check_1st_block(const struct uf2_block* b);
static bool check_block(const prog_state_t* s, const struct uf2_block* b);

#if PICO_RP2040

#define BOOT2_SIZE 256

static inline int FLASH_ERASE(uintptr_t address, uint32_t size_bytes)
{
  flash_range_erase(address - XIP_BASE, size_bytes);
  return 0;
}

static inline int FLASH_PROG(uintptr_t address, const void* buf, uint32_t size_bytes)
{
  flash_range_program(address - XIP_BASE, buf, size_bytes);
  return 0;
}

bool handle_boot_stage2(const struct uf2_block* b)
{
  if (b->target_addr >= XIP_BASE + FLASH_SECTOR_SIZE)
  {
    return false;
  }

  // Sector #0 -----

  // We reuse our boot_stage2 instead of the one from the uf2
  // Unfortunately we can't avoid erasing it
  DEBUG_PRINT("\nErasing/reprogramming boot_stage2\n");
  uint8_t boot2[BOOT2_SIZE];
  memcpy(boot2, (void*)XIP_BASE, BOOT2_SIZE);

  FLASH_ERASE(XIP_BASE, b->num_blocks * b->payload_size);
  FLASH_PROG(XIP_BASE, boot2, BOOT2_SIZE);

  if (b->target_addr != XIP_BASE)
  {
    FLASH_PROG(b->target_addr, b->data, FLASH_PAGE_SIZE);
  }

  return true;
}

bool family_valid(uint32_t family_id) { return family_id == RP2040_FAMILY_ID; }

#elif PICO_RP2350

bool family_valid(uint32_t family_id)
{
  return family_id == RP2350_ARM_NS_FAMILY_ID || family_id == RP2350_ARM_S_FAMILY_ID ||
         family_id == RP2350_RISCV_FAMILY_ID;
}

static inline int FLASH_ERASE(uintptr_t address, uint32_t size_bytes)
{
  cflash_flags_t cflash_flags = {(CFLASH_OP_VALUE_ERASE << CFLASH_OP_LSB) |
                                 (CFLASH_SECLEVEL_VALUE_SECURE << CFLASH_SECLEVEL_LSB) |
                                 (CFLASH_ASPACE_VALUE_RUNTIME << CFLASH_ASPACE_LSB)};

  // Round up size_bytes or rom_flash_op will throw an alignment error
  uint32_t size_aligned = (size_bytes + 0x1FFF) & -FLASH_SECTOR_SIZE;

  return rom_flash_op(cflash_flags, address, size_aligned, NULL);
}

static inline int FLASH_PROG(uintptr_t address, const void* buf, uint32_t size_bytes)
{
  cflash_flags_t cflash_flags = {(CFLASH_OP_VALUE_PROGRAM << CFLASH_OP_LSB) |
                                 (CFLASH_SECLEVEL_VALUE_SECURE << CFLASH_SECLEVEL_LSB) |
                                 (CFLASH_ASPACE_VALUE_RUNTIME << CFLASH_ASPACE_LSB)};

  return rom_flash_op(cflash_flags, address, size_bytes, (void*)buf);
}

// we don't use a modified boot stage2 on RP2350
bool handle_boot_stage2(const struct uf2_block* b) { return false; }

#endif

/* Inspect at most two headers, without changing loader state or flash. */
enum uf2_inspection_e __attribute__((optimize("-O0"))) uf2_inspect_info(const char *filename, uf2_header_info_t *info)
{
  FIL fp;
  struct uf2_block *b = &_block_buf;
  unsigned int n;
  enum uf2_inspection_e result = UF2_INSPECT_UNKNOWN;
  if (info) memset(info, 0, sizeof(*info));
  if (f_open(&fp, filename, FA_READ) != FR_OK) return result;
  if (!f_size(&fp) || f_size(&fp) % sizeof(*b)) {
    result = UF2_INSPECT_BLOCKED;
    goto done;
  }
  bool legacy_dummy = false;
  for (int i = 0; i < 2; ++i) {
    if (f_read(&fp, b, sizeof(*b), &n) != FR_OK) goto done;
    if (n != sizeof(*b) || b->magic_start0 != UF2_MAGIC_START0 ||
        b->magic_start1 != UF2_MAGIC_START1 || b->magic_end != UF2_MAGIC_END ||
        (b->flags & UF2_FLAG_NOT_MAIN_FLASH) ||
        b->payload_size != FLASH_PAGE_SIZE || !b->num_blocks ||
        b->block_no >= b->num_blocks || b->target_addr % FLASH_PAGE_SIZE) {
      result = UF2_INSPECT_BLOCKED;
      goto done;
    }
#if PICO_RP2350
    if (!i && (b->flags & UF2_FLAG_FAMILY_ID_PRESENT) &&
        b->file_size == ABSOLUTE_FAMILY_ID && b->block_no == 0 &&
        b->target_addr == 0x10FFFF00) {
      legacy_dummy = b->num_blocks != 2;
      continue;
    }
#endif
    if (info) {
      info->has_family = (b->flags & UF2_FLAG_FAMILY_ID_PRESENT) != 0;
      info->family_id = info->has_family ? b->file_size : 0;
      info->address = b->target_addr;
      uint32_t blocks = b->num_blocks - (legacy_dummy ? 1u : 0u);
      if (blocks <= UINT32_MAX / FLASH_PAGE_SIZE)
        info->payload_bytes = blocks * FLASH_PAGE_SIZE;
    }
    if (!(b->flags & UF2_FLAG_FAMILY_ID_PRESENT)) goto done;
    if (!family_valid(b->file_size)) {
      result = UF2_INSPECT_BLOCKED;
      goto done;
    }
#if ENABLE_RAM_APPS
    if (b->target_addr >= SRAM_BASE && b->target_addr < SRAM_END) {
      result = UF2_INSPECT_RAM;
      goto done;
    }
#endif
    uintptr_t end = (uintptr_t)bl_info_get_flash_end();
    if (!end) goto done;
    if (b->target_addr < XIP_BASE || b->target_addr >= end) {
      result = UF2_INSPECT_BLOCKED;
      goto done;
    }
    /* A matching family is not proof of compatibility with the resident loader. */
    result = UF2_INSPECT_MATCH;
    if (b->target_addr % FLASH_SECTOR_SIZE) result = UF2_INSPECT_BLOCKED;
    else if (b->target_addr != XIP_BASE) result = UF2_INSPECT_WARNING;
    goto done;
  }
done:
  f_close(&fp);
  return result;
}

enum uf2_inspection_e uf2_inspect_header(const char *filename)
{
  return uf2_inspect_info(filename, NULL);
}

/* Translate image addresses into file offsets, never dereference image pointers.
 * Only directly mapped contiguous SDK metadata is supported. */
typedef struct {
  FIL *fp;
  uint32_t base, blocks, skip, cached, family, numbered;
  bool tagged;
} bi_file_t;

static bool bi_file_read(bi_file_t *m, uint32_t addr, void *out, size_t len)
{
  if (addr < m->base) return false;
  uint64_t offset = (uint64_t)addr - m->base;
  if (offset + len > (uint64_t)m->blocks * FLASH_PAGE_SIZE) return false;
  uint8_t *dest = out;
  while (len) {
    uint32_t index = (uint32_t)(offset / FLASH_PAGE_SIZE);
    unsigned within = offset % FLASH_PAGE_SIZE;
    struct uf2_block *b = &_block_buf;
    if (index != m->cached) {
      m->cached = UINT32_MAX;
      unsigned int n;
      if (f_lseek(m->fp, (FSIZE_t)(index + m->skip) * sizeof(*b)) != FR_OK ||
          f_read(m->fp, b, sizeof(*b), &n) != FR_OK || n != sizeof(*b) ||
          b->magic_start0 != UF2_MAGIC_START0 || b->magic_start1 != UF2_MAGIC_START1 ||
          b->magic_end != UF2_MAGIC_END || b->payload_size != FLASH_PAGE_SIZE ||
          (b->flags & UF2_FLAG_NOT_MAIN_FLASH) ||
          b->target_addr != (uint64_t)m->base + (uint64_t)index * FLASH_PAGE_SIZE ||
          b->block_no != index + m->numbered || b->num_blocks != m->blocks + m->numbered ||
          ((b->flags & UF2_FLAG_FAMILY_ID_PRESENT) != 0) != m->tagged ||
          (m->tagged && b->file_size != m->family)) return false;
      m->cached = index;
    }
    size_t n = FLASH_PAGE_SIZE - within;
    if (n > len) n = len;
    memcpy(dest, b->data + within, n);
    dest += n; offset += n; len -= n;
  }
  return true;
}

static void bi_file_string(bi_file_t *m, uint32_t addr, char *out, size_t cap)
{
  for (size_t i = 0; i < cap - 1; ++i) {
    unsigned char c;
    if (addr > UINT32_MAX - i || !bi_file_read(m, addr + i, &c, 1)) {
      out[0] = 0; return;
    }
    if (!c) { out[i] = 0; return; }
    out[i] = c >= 32 && c < 127 ? (char)c : '?';
  }
  out[cap - 1] = 0;
}

void __attribute__((optimize("-O0"))) uf2_read_program_info(const char *filename, uf2_program_info_t *info)
{
  memset(info, 0, sizeof(*info));
  uf2_header_info_t h;
  enum uf2_inspection_e kind = uf2_inspect_info(filename, &h);
  if ((kind != UF2_INSPECT_MATCH && kind != UF2_INSPECT_WARNING && kind != UF2_INSPECT_RAM) ||
      !h.payload_bytes) return;
  static FIL fp;
  if (f_open(&fp, filename, FA_READ) != FR_OK) return;
  bi_file_t m = { .fp = &fp, .base = h.address, .blocks = h.payload_bytes / FLASH_PAGE_SIZE,
                  .cached = UINT32_MAX, .family = h.family_id, .tagged = h.has_family };
  struct uf2_block *b = &_block_buf;
  unsigned int n;
  if (f_read(&fp,b,sizeof(*b),&n) != FR_OK || n != sizeof(*b)) goto done;
#if PICO_RP2350
  if ((b->flags & UF2_FLAG_FAMILY_ID_PRESENT) && b->file_size == ABSOLUTE_FAMILY_ID &&
      b->target_addr == 0x10FFFF00 && b->block_no == 0) {
    m.skip = 1; m.numbered = b->num_blocks != 2;
  }
#endif
  if ((uint64_t)(m.blocks + m.skip) * sizeof(*b) != f_size(&fp)) goto done;
  /* SDK descriptor occupies five 32-bit words; search first 1024 image bytes. */
  uint32_t d[5];
  for (uint32_t off = 0; off < 1024; off += 4) {
    if (!bi_file_read(&m, m.base + off, d, sizeof(d))) break;
    if (d[0] != BINARY_INFO_MARKER_START || d[4] != BINARY_INFO_MARKER_END) continue;
    if (d[2] < d[1] || (d[1] & 3u) || (d[2] & 3u) || d[2] - d[1] > 4096u) continue;
    for (uint32_t p = d[1]; p < d[2]; p += 4) {
      uint32_t record, fields[3];
      if (!bi_file_read(&m, p, &record, 4) || !bi_file_read(&m, record, fields, sizeof(fields))) continue;
      if ((fields[0] & 0xffffu) != BINARY_INFO_TYPE_ID_AND_STRING ||
          (fields[0] >> 16) != BINARY_INFO_TAG_RASPBERRY_PI) continue;
      if (fields[1] == BINARY_INFO_ID_RP_PROGRAM_NAME && !info->name[0])
        bi_file_string(&m, fields[2], info->name, sizeof(info->name));
      if (fields[1] == BINARY_INFO_ID_RP_PROGRAM_VERSION_STRING && !info->version[0])
        bi_file_string(&m, fields[2], info->version, sizeof(info->version));
      if (info->name[0] && info->version[0]) break;
    }
    break;
  }
done:
  f_close(&fp);
}

char* get_short_path(const char* path)
{
  static char sfn_path[512];

  // walk the path and get the SFN version of each part
  static char str[512];
  if (strlen(path) >= sizeof(str)) return NULL;
  char* token;
  char* rest = str;

  strlcpy(str, path, sizeof(str));
  sfn_path[0] = 0;

  f_chdir("/");

  while ((token = strtok_r(rest, "/", &rest)))
  {
    FILINFO fno;

    if ((f_stat(token, &fno) != FR_OK) || ((fno.fattrib & AM_DIR) && (f_chdir(token) != FR_OK)))
    {
      f_chdir("/");
      return NULL;
    }

    const char *component = fno.altname[0] ? fno.altname : fno.fname;
    size_t used = strlen(sfn_path), needed = strlen(component);
    if (!needed || needed > 12 || used + 1 + needed >= sizeof(sfn_path)) {
      f_chdir("/");
      return NULL;
    }
    sfn_path[used++] = '/';
    memcpy(sfn_path + used, component, needed + 1);
  }

  f_chdir("/");
  return sfn_path;
}


/* Read-only preflight for contiguous flash and supported RAM images.
 * Accept both RP2350-E10 numbering conventions for flash images. */
static enum uf2_result_e __attribute__((optimize("-O0"))) preflight_flash(FIL *fp)
{
  struct uf2_block *b = &_block_buf;
  uint32_t count = 0, total = 0, first = 0, family = 0;
  bool dummy = false, legacy = false, tagged = false;
  bool ram = false;
  unsigned int n;
  uint32_t read_blocks = 0;
  uint32_t file_blocks = (uint32_t)(f_size(fp) / sizeof(*b));
  text_directory_ui_progress(true, 0, file_blocks);
  for (;;)
  {
    if (f_read(fp, b, sizeof(*b), &n) != FR_OK) return UF2_UNKNOWN;
    if (!n) break;
    if (n != sizeof(*b)) return UF2_BAD;
    ++read_blocks;
    if (read_blocks % 100u == 0) text_directory_ui_progress(true, read_blocks, file_blocks);
    if (b->magic_start0 != UF2_MAGIC_START0 ||
        b->magic_start1 != UF2_MAGIC_START1 || b->magic_end != UF2_MAGIC_END ||
        (b->flags & UF2_FLAG_NOT_MAIN_FLASH) || b->payload_size != FLASH_PAGE_SIZE ||
        !b->num_blocks || b->block_no >= b->num_blocks ||
        b->target_addr % FLASH_PAGE_SIZE) return UF2_BAD;
#if PICO_RP2350
    if (!count && !dummy && (b->flags & UF2_FLAG_FAMILY_ID_PRESENT) &&
        b->file_size == ABSOLUTE_FAMILY_ID && b->block_no == 0 &&
        b->target_addr == 0x10FFFF00)
    {
      dummy = true;
      legacy = b->num_blocks != 2;
      if (legacy) total = b->num_blocks - 1;
      continue;
    }
#endif
    bool block_tagged = (b->flags & UF2_FLAG_FAMILY_ID_PRESENT) != 0;
    if (block_tagged && !family_valid(b->file_size))
    {
      s.family_id = b->file_size;
      return UF2_WRONG_PLATFORM;
    }
#if ENABLE_RAM_APPS
    if (!count && b->target_addr >= SRAM_BASE && b->target_addr < SRAM_END)
    {
      ram = true;
      /* The resident loader chains from SRAM_BASE and does not accept legacy
       * E10 numbering or RISC-V RAM images. Protect its actual linker region. */
      if (legacy || b->target_addr != SRAM_BASE) return UF2_BAD;
#if PICO_RP2350
      if (block_tagged && b->file_size == RP2350_RISCV_FAMILY_ID) {
        s.family_id = b->file_size;
        return UF2_WRONG_PLATFORM;
      }
#endif
    }
#endif
    if (!count)
    {
      first = b->target_addr;
      tagged = block_tagged;
      family = b->file_size;
      if (legacy && b->num_blocks != total + 1) return UF2_BAD;
      total = b->num_blocks - (legacy ? 1u : 0u);
      if (ram) {
#if PICO_RP2350
        const uintptr_t resident_start = SRAM_BASE + 512u * 1024u - 8192u;
#else
        const uintptr_t resident_start = SRAM_BASE + 256u * 1024u - 4096u;
#endif
        uintptr_t limit = SRAM_END - 0x2000u;
        if (limit > resident_start) limit = resident_start;
        if (!total || first >= limit ||
            total > (limit - first) / FLASH_PAGE_SIZE) return UF2_BAD;
      } else {
        if (!total || first < XIP_BASE || first >= prog_area_end ||
            first % FLASH_SECTOR_SIZE ||
            total > (prog_area_end - first) / FLASH_PAGE_SIZE) return UF2_BAD;
#if PICO_RP2350
        /* Match the existing erase rounding, including its extra sector. */
        uint64_t erase_size = ((uint64_t)total * FLASH_PAGE_SIZE + 0x1FFFu) &
                              ~(uint64_t)(FLASH_SECTOR_SIZE - 1u);
        if (erase_size > prog_area_end - first) return UF2_BAD;
#endif
      }
    }
    if (count >= total || b->num_blocks != total + (legacy ? 1u : 0u) ||
        b->block_no != count + (legacy ? 1u : 0u) ||
        b->target_addr != first + count * FLASH_PAGE_SIZE ||
        block_tagged != tagged || (tagged && b->file_size != family)) return UF2_BAD;
    ++count;
  }
  if (!count || count != total) return UF2_BAD;
  text_directory_ui_progress(true, file_blocks, file_blocks);
  return f_lseek(fp, 0) == FR_OK ? UF2_LOADED : UF2_UNKNOWN;
}

// FIXME: hardfaults when compiled under -Os!
// why is gcc producing unaligned reads?
enum uf2_result_e __attribute__((optimize("-O0"))) load_application_from_uf2(const char* filename)
{
  FIL fp;
  FRESULT res;
  unsigned int bytes_read;

  prog_area_end = (uintptr_t)bl_info_get_flash_end();
  if (!prog_area_end)
  {
    text_directory_ui_set_status("Invalid bootloader!");
    return UF2_UNKNOWN;
  }

  // explicitly clear state in case a previous attempt failed
  memset(&s, 0, sizeof(s));

  s.filename = filename;

  res = f_open(&fp, filename, FA_READ);

  if (res != FR_OK)
  {
    DEBUG_PRINT("open %s fail: %s\n", filename, res);
    return UF2_UNKNOWN;
  }

  text_directory_ui_set_status("Checking UF2...");
  enum uf2_result_e preflight = preflight_flash(&fp);
  if (preflight != UF2_LOADED)
  {
    f_close(&fp);
    return preflight;
  }

  struct uf2_block* b = &_block_buf;

  while ((res = f_read(&fp, b, sizeof(struct uf2_block), &bytes_read)) == FR_OK)
  {
    if (bytes_read < sizeof(struct uf2_block))
    {
      if (bytes_read != 0)
      {
        f_close(&fp);
        return UF2_BAD;
      }
      break;
    }

    s.num_blks_read++;

    if (s.num_blks_written > 0)
    {
      // Not the first block -------

      if (!check_block(&s, b))
      {
        continue;
      }

      // if block contains proginfo area, set it to all 0xFF's
      bl_proginfo_clear(b->data, b->target_addr, b->payload_size);

      if (FLASH_PROG(b->target_addr, b->data, FLASH_PAGE_SIZE) < 0)
      {
        f_close(&fp);
        return UF2_UNKNOWN;
      }

      s.num_blks_written++;
      if (s.num_blks_written % 100u == 0 || s.num_blks_written == s.num_blks)
        text_directory_ui_progress(false, s.num_blks_written, s.num_blks);
    }
    else
    {
      // The 1st block
      s.num_blks = b->num_blocks - (s.malformed_uf2 ? 1 : 0);

      if (!check_1st_block(b))
      {
        continue;
      }

      text_directory_ui_set_status("Erasing flash...");
      if (!handle_boot_stage2(b))
      {
        if (FLASH_ERASE(b->target_addr, s.num_blks * b->payload_size) < 0)
        {
          // Don't even attempt to program if the erase fails
          f_close(&fp);
          return UF2_UNKNOWN;
        }

        if (FLASH_PROG(b->target_addr, b->data, FLASH_PAGE_SIZE) < 0)
      {
        f_close(&fp);
        return UF2_UNKNOWN;
      }
      }

      s.prog_addr = b->target_addr;
      s.num_blks_written++;
      text_directory_ui_progress(false, s.num_blks_written, s.num_blks);
    }
  }

  f_close(&fp);
  if (res != FR_OK) return UF2_UNKNOWN;

  DEBUG_PRINT("Number of blocks parsed: %d\n", s.num_blks_read);
  DEBUG_PRINT("Number of blocks to flash: %d\n", s.num_blks);
  DEBUG_PRINT("Number of blocks flashed: %d\n", s.num_blks_written);

  if (s.num_blks == 0)
  {
    return UF2_BAD;
  }

  if (s.num_blks_written == 0)
  {
    return UF2_WRONG_PLATFORM;
  }

  if (s.num_blks != s.num_blks_written)
  {
    return UF2_BAD;
  }

#if PICO_RP2040
  // reflash the page containing the proginfo
  // Since we're only clearing bits, erase is unnecessary
  uint8_t page_copy[FLASH_PAGE_SIZE];
  memcpy(page_copy, (void*)bl_proginfo_page(), FLASH_PAGE_SIZE);

  bl_proginfo_set(page_copy, bl_proginfo_page(), FLASH_PAGE_SIZE, prog_area_end, filename);
  FLASH_PROG(bl_proginfo_page(), page_copy, FLASH_PAGE_SIZE);
#endif

  return UF2_LOADED;
}

static bool check_generic_block(const struct uf2_block* b)
{
  if (UF2_MAGIC_START0 != b->magic_start0 || UF2_MAGIC_START1 != b->magic_start1  //
      || UF2_MAGIC_END != b->magic_end)
  {
    DEBUG_PRINT("Invalid UF2 magic\n");
    return false;
  }
  if (b->flags & UF2_FLAG_NOT_MAIN_FLASH)
  {
    DEBUG_PRINT("Not for flashing\n");
    return false;
  }
  if (b->target_addr % FLASH_PAGE_SIZE)
  {
    DEBUG_PRINT("Bad alignment\n");
    return false;
  }
  if (b->payload_size != FLASH_PAGE_SIZE)
  {
    DEBUG_PRINT("Incorrect block size\n");
    return false;
  }
  if (b->num_blocks == 0)
  {
    DEBUG_PRINT("Nothing to write\n");
    return false;
  }
  if (b->block_no >= b->num_blocks)
  {
    DEBUG_PRINT("Block count exceeded\n");
    return false;
  }

  // *yes* b->file_size is actually family_id when the UF2_FLAG_FAMILY_ID_PRESENT flag is set

  if (b->flags & UF2_FLAG_FAMILY_ID_PRESENT && b->file_size == ABSOLUTE_FAMILY_ID &&
      b->block_no == 0 && b->target_addr == 0x10FFFF00)
  {
    // Skip RP2350-E10 workaround block
    DEBUG_PRINT("Skip RP2350-E10 dummy block\n");

    if (b->num_blocks != 2)
    {
      // need to deal with a malformed uf2
      s.malformed_uf2 = true;
    }

    return false;
  }

  if (b->flags & UF2_FLAG_FAMILY_ID_PRESENT && !family_valid(b->file_size))
  {
    DEBUG_PRINT("Not for this platform\n");
    s.family_id = b->file_size;
    return false;
  }
#if ENABLE_RAM_APPS
  if (b->target_addr >= SRAM_BASE && b->target_addr < SRAM_END)
  {
    // This is a no-flash binary, so we're going to immediately reboot into the bootloader to run it
    // convert path completely to short filename as bootloader can't use LFN

    char* sfn_path = get_short_path(s.filename);
    if (sfn_path)
    {
      text_directory_ui_set_status("Launching RAM-only app");
      bl_stage3_command(BOOT_RAM, (uintptr_t)sfn_path);
      reboot();
    }
    return false;
  }
#endif

  if (b->target_addr < XIP_BASE || b->target_addr >= prog_area_end)
  {
    DEBUG_PRINT("Out of bounds %x > %x >= %x\n", XIP_BASE, b->target_addr, prog_area_end);
    return false;
  }

  return true;
}

static bool check_1st_block(const struct uf2_block* b)
{
  if (!check_generic_block(b))
  {
    return false;
  }

  if (b->block_no != (s.malformed_uf2 ? 1 : 0))
  {
    DEBUG_PRINT("First block is missing\n");
    return false;
  }

  if (b->target_addr + FLASH_PAGE_SIZE * s.num_blks > prog_area_end)
  {
    DEBUG_PRINT("Requested range exceeds flash area\n");
    return false;
  }

  return true;
}

static bool check_block(const prog_state_t* s, const struct uf2_block* b)
{
  if (!check_generic_block(b))
  {
    return false;
  }

  if (s->num_blks != b->num_blocks - (s->malformed_uf2 ? 1 : 0))
  {
    return false;
  }
  if (s->num_blks_written != b->block_no - (s->malformed_uf2 ? 1 : 0))
  {
    return false;
  }
  if (s->prog_addr + FLASH_PAGE_SIZE * s->num_blks_written != b->target_addr)
  {
    return false;
  }

  return true;
}

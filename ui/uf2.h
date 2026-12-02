#include <stdint.h>

enum uf2_result_e {
  UF2_LOADED = 0,
  UF2_WRONG_PLATFORM,
  UF2_BAD,
  UF2_UNKNOWN,
};


enum uf2_result_e load_application_from_uf2(const char *filename);


/* Information from the most recent rejected family-tagged block. */
const char *uf2_rejected_family_name(void);
uint32_t uf2_rejected_family_id(void);

/* Read-only inspection; a matching header does not guarantee bootability. */
enum uf2_inspection_e {
  UF2_INSPECT_UNKNOWN = 0,
  UF2_INSPECT_MATCH,
  UF2_INSPECT_WARNING,
  UF2_INSPECT_BLOCKED,
  UF2_INSPECT_RAM
};
enum uf2_inspection_e uf2_inspect_header(const char *filename);

/* Metadata from the first application block; payload size is declared, not verified. */
typedef struct {
  uint32_t family_id;
  uint32_t payload_bytes;
  uint32_t address;
  uint8_t has_family;
} uf2_header_info_t;
enum uf2_inspection_e uf2_inspect_info(const char *filename, uf2_header_info_t *info);
const char *uf2_family_name(uint32_t family_id);

/* Optional Pico SDK metadata; unsupported or absent fields remain empty. */
typedef struct {
  char name[64];
  char version[40];
} uf2_program_info_t;
void uf2_read_program_info(const char *filename, uf2_program_info_t *info);

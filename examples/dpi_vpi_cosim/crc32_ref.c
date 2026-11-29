// =============================================================================
// examples/dpi_vpi_cosim/crc32_ref.c
// IEEE 1800-2023 DPI-C Golden Reference Model (CRC-32 IEEE 802.3)
// Compiled into a shared library and loaded via `sv++ -sv_lib <lib>`.
// =============================================================================
#include <stddef.h>
#include <stdint.h>

#include "svpp/dpi/svdpi.h"

static int g_cb_count = 0;

unsigned int c_crc32_step(unsigned int crc_in, unsigned int byte_val) {
  unsigned int crc = crc_in ^ (byte_val & 0xFFu);
  for (int i = 0; i < 8; ++i) {
    if (crc & 1u) {
      crc = (crc >> 1) ^ 0xEDB88320u;
    } else {
      crc = (crc >> 1);
    }
  }
  return crc;
}

int c_check_and_notify(int idx, unsigned int hw_crc, unsigned int ref_crc) {
  svScope sc = svGetScope();
  const char* sname = sc ? svGetNameFromScope(sc) : NULL;
  if (sname != NULL) {
    int64_t args[2] = {(int64_t)idx, (int64_t)hw_crc};
    int64_t ret = 0;
    if (svpp_dpi_invoke_export_args("sv_crc_feedback", 2, args, NULL, &ret) == 0) {
      g_cb_count += (int)ret;
    }
  }
  return (hw_crc == ref_crc) ? 1 : 0;
}

int c_get_callback_count(void) {
  return g_cb_count;
}

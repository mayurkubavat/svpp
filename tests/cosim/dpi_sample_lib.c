/* Real compiled-C DPI-C shared library fixture for Milestone C5 tests. */
#include "svl/dpi/svdpi.h"

#include <string.h>

int32_t dpi_add_i32(int32_t a, int32_t b) { return a + b; }

/* Inverts known bits of a 4-state 8-bit svLogicVecVal while preserving X and Z! */
void dpi_invert_known_4state(const svLogicVecVal* in, svLogicVecVal* out) {
  out->aval = in->aval;
  out->bval = in->bval;
  for (int i = 0; i < 8; ++i) {
    svLogic b = svGetBitselLogic(in, i);
    if (b == sv_0) {
      svPutBitselLogic(out, i, sv_1);
    } else if (b == sv_1) {
      svPutBitselLogic(out, i, sv_0);
    } else {
      svPutBitselLogic(out, i, b); /* Preserve sv_x / sv_z! */
    }
  }
}

/* Reads active DPI scope name via svGetScope() + svGetNameFromScope(). */
int32_t dpi_check_scope(const char* expected_name) {
  svScope sc = svGetScope();
  const char* actual = svGetNameFromScope(sc);
  return (actual != NULL && strcmp(actual, expected_name) == 0) ? 1 : 0;
}

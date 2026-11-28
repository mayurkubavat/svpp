/* Real compiled-C DPI-C shared library fixture for Milestone C5 tests. */
#include <string.h>

#include "svpp/dpi/svdpi.h"

int32_t dpi_add_i32(int32_t a, int32_t b) {
  return a + b;
}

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

/* C->SV callback bridge declared by libs/svpp_dpi. */
extern int64_t svpp_dpi_invoke_export(const char* name, int64_t arg);

/* Invokes an SV `export "DPI-C"` function `sv_triple` from C and adds 1. */
int32_t dpi_call_sv_export(int32_t x) {
  int64_t r = svpp_dpi_invoke_export("sv_triple", (int64_t)x);
  return (int32_t)(r + 1);
}

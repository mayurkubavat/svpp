/* Compiled-C DPI-C library fixture for execution-tier & ABI parity verification.
 * Exercises >6 and >8 stack-spilled integer args, IEEE 754 `real` FP ABI under
 * `-ffp-contract=off`, 2D N-D open arrays, and scope-aware export callbacks. */

#include <stdint.h>
#include <string.h>

#include "svpp/dpi/svdpi.h"

/* >8 stack-spilled integer ABI (10 arguments). */
int64_t dpi_sum_10_ints(int32_t a0, int32_t a1, int32_t a2, int32_t a3, int32_t a4, int32_t a5,
                        int32_t a6, int32_t a7, int32_t a8, int32_t a9) {
  return (int64_t)a0 * 1 + (int64_t)a1 * 2 + (int64_t)a2 * 3 + (int64_t)a3 * 4 + (int64_t)a4 * 5 +
         (int64_t)a5 * 6 + (int64_t)a6 * 7 + (int64_t)a7 * 8 + (int64_t)a8 * 9 + (int64_t)a9 * 10;
}

/* IEEE 754 `real` ABI with uncontracted mul-add (compiled with -ffp-contract=off). */
double dpi_uncontracted_muladd(double a, double b, double c) {
  double prod = a * b;
  return prod + c;
}

/* Interleaved integer + double register banks + output double pointer writeback. */
double dpi_mixed_int_real_abi(int32_t k0, double x0, int32_t k1, double x1, int32_t k2, double x2,
                              double* out_weighted) {
  double w = ((double)k0 * x0) + ((double)k1 * x1) + ((double)k2 * x2);
  if (out_weighted != NULL) {
    *out_weighted = w;
  }
  return w + 0.5;
}

/* 2D N-D open array (`input int mat[][]`): verifies dimensions=2, bounds, and sums elements. */
int32_t dpi_open_array_2d_sum(const svOpenArrayHandle h) {
  if (svDimensions(h) != 2) {
    return -100;
  }
  int lo1 = svLow(h, 1);
  int hi1 = svHigh(h, 1);
  int lo2 = svLow(h, 2);
  int hi2 = svHigh(h, 2);
  int32_t acc = 0;
  for (int r = lo1; r <= hi1; ++r) {
    for (int c = lo2; c <= hi2; ++c) {
      const int32_t* elem = (const int32_t*)svGetArrElemPtr2(h, r, c);
      if (elem == NULL) {
        return -200;
      }
      acc += *elem * (r + 1) + c;
    }
  }
  return acc;
}

/* Scope-aware C->SV export task invocation with output writeback. */
int32_t dpi_call_export_reentrant(const char* scope_name, int32_t delta) {
  svScope saved = svGetScope();
  svScope target = svGetScopeFromName(scope_name);
  if (target == NULL) {
    return -1;
  }
  svSetScope(target);
  int64_t in_args[2] = {(int64_t)delta, 0};
  int64_t out_args[2] = {0, 0};
  int rc = svpp_dpi_invoke_export_task("sv_accum_task", 2, in_args, out_args);
  svSetScope(saved);
  if (rc != 0) {
    return -2;
  }
  return (int32_t)out_args[1];
}

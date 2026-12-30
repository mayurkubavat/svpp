/* Standard IEEE 1800-2023 §35.7/§35.8 portable C DPI-C library using direct `extern` calls
 * to `export "DPI-C"` SystemVerilog functions and tasks (zero simulator-specific shim APIs). */
#include <stdint.h>
#include <string.h>

#include "svpp/dpi/svdpi.h"

/* Standard C `extern` prototypes for SV `export "DPI-C"` functions and tasks. */
extern int32_t sv_cb_mul(int32_t x);
extern void sv_cb_add_task(int32_t delta, int32_t* after_val);
extern void sv_cb_delay_task(int32_t a, int32_t* doubled_out);
extern void sv_cb_logic_swap(const svLogicVecVal* in_v, svLogicVecVal* out_v);

int32_t c_extern_call_mul(int32_t x) {
  return sv_cb_mul(x);
}

int32_t c_extern_call_scoped_task(const char* scope0, const char* scope1, int32_t delta) {
  svScope saved = svGetScope();
  svScope s0 = svGetScopeFromName(scope0);
  svScope s1 = svGetScopeFromName(scope1);
  if (s0 == NULL || s1 == NULL) {
    return -1;
  }

  int32_t after0 = 0;
  svSetScope(s0);
  sv_cb_add_task(delta, &after0);
  int32_t mul0 = sv_cb_mul(2);

  int32_t after1 = 0;
  svSetScope(s1);
  sv_cb_add_task(delta * 3, &after1);
  int32_t mul1 = sv_cb_mul(2);

  svSetScope(saved);
  if (mul0 != after0 * 2 || mul1 != after1 * 2) {
    return -2;
  }
  return after0 + after1;
}

void c_extern_call_delay_task(int32_t val, int32_t* out_val) {
  int32_t tmp = 0;
  sv_cb_delay_task(val, &tmp);
  if (out_val != NULL) {
    *out_val = tmp + 1;
  }
}

void c_extern_call_logic_swap(const svLogicVecVal* in_v, svLogicVecVal* out_v) {
  sv_cb_logic_swap(in_v, out_v);
}

int32_t c_extern_verify_dpi_version(void) {
  const char* ver = svDpiVersion();
  return (ver != NULL && strcmp(ver, "1800-2005") == 0) ? 1 : 0;
}

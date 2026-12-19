/* Compiled-C DPI-C library fixture for >6-arg ABI, IEEE-754 real/shortreal,
 * real C export shims, and suspending DPI import/export task fibers. */
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "svpp/dpi/svdpi.h"

/* 1. >6 integer arguments (10 args: exceeds both x86-64 6-reg and ARM64 8-reg limits). */
int32_t c_sum_ten_ints(int32_t a0, int32_t a1, int32_t a2, int32_t a3, int32_t a4, int32_t a5,
                       int32_t a6, int32_t a7, int32_t a8, int32_t a9) {
  return a0 + (a1 * 2) + (a2 * 3) + (a3 * 4) + (a4 * 5) + (a5 * 6) + (a6 * 7) + (a7 * 8) +
         (a8 * 9) + (a9 * 10);
}

/* 2. 14 mixed arguments: int + double + float + string + stack ints + output ptrs. */
double c_mixed_fourteen_args(int32_t i0, double d0, float f0, const char* tag, int32_t i1,
                             double d1, float f1, int32_t i2, int32_t i3, int32_t i4, int32_t i5,
                             int32_t* out_int, double* out_dbl, float* out_flt) {
  int32_t tag_len = (tag != NULL) ? (int32_t)strlen(tag) : 0;
  int32_t isum = i0 + i1 + i2 + i3 + i4 + i5 + tag_len;
  double dsum = d0 + d1 + (double)f0 + (double)f1;
  if (out_int != NULL) {
    *out_int = isum;
  }
  if (out_dbl != NULL) {
    *out_dbl = dsum * 2.0;
  }
  if (out_flt != NULL) {
    *out_flt = f0 + f1 + 0.5f;
  }
  return dsum + (double)isum;
}

/* 3. Mixed real + shortreal + string + open array of int. */
float c_real_shortreal_open_array(double scale, float bias, const char* tag, svOpenArrayHandle arr,
                                  double* out_weighted_sum) {
  int lo = svLow(arr, 1);
  int hi = svHigh(arr, 1);
  double acc = 0.0;
  for (int i = lo; i <= hi; ++i) {
    int32_t* ep = (int32_t*)svGetArrElemPtr1(arr, i);
    if (ep != NULL) {
      acc += (double)(*ep) * scale;
      *ep = (*ep) + 10;
    }
  }
  if (tag != NULL) {
    acc += (double)strlen(tag);
  }
  if (out_weighted_sum != NULL) {
    *out_weighted_sum = acc;
  }
  return (float)acc + bias;
}

/* 4. Real C export shim invocation with IEEE-754 double/float & svSetScope. */
double c_call_real_export_shim(const char* scope_name, double x, float y, int32_t n,
                               float* out_short) {
  typedef double (*RealExportFn)(double, float, int32_t, float*);
  svScope saved = svGetScope();
  svScope target = svGetScopeFromName(scope_name);
  if (target == NULL) {
    return -999.0;
  }
  svSetScope(target);
  RealExportFn fn = (RealExportFn)svpp_dpi_get_export_shim("sv_real_compute");
  if (fn == NULL) {
    svSetScope(saved);
    return -888.0;
  }
  float sr_tmp = 0.0f;
  double res = fn(x, y, n, &sr_tmp);
  if (out_short != NULL) {
    *out_short = sr_tmp;
  }
  svSetScope(saved);
  return res;
}

/* 5. Real C export shim invocation across two instances via svSetScope/svGetScope. */
int32_t c_call_scoped_export_shims(const char* s0_name, const char* s1_name, int32_t delta) {
  typedef int32_t (*BumpFn)(int32_t, int32_t*);
  svScope saved = svGetScope();
  svScope s0 = svGetScopeFromName(s0_name);
  svScope s1 = svGetScopeFromName(s1_name);
  if (s0 == NULL || s1 == NULL) {
    return -10;
  }
  BumpFn fn = (BumpFn)svpp_dpi_get_export_shim("sv_bump_and_get");
  if (fn == NULL) {
    return -20;
  }
  int32_t prev0 = 0;
  int32_t prev1 = 0;
  svSetScope(s0);
  int32_t v0 = fn(delta, &prev0);
  svSetScope(s1);
  int32_t v1 = fn(delta * 3, &prev1);
  svSetScope(saved);
  return (v0 * 100) + v1 + prev0 + prev1;
}

/* 6. Suspending `import "DPI-C" context task` calling `export "DPI-C" task`s with
 *    #delay and @(posedge clk) while preserving C stack state across yields. */
int32_t c_suspending_master_task(int32_t iters, int32_t delay_steps, int32_t* out_sum,
                                 int32_t* out_last_cycle) {
  typedef int32_t (*WaitCyclesTask)(int32_t, int32_t*);
  typedef int32_t (*DelayStepTask)(int32_t, int32_t*);
  WaitCyclesTask wait_cycles = (WaitCyclesTask)svpp_dpi_get_export_shim("sv_wait_cycles");
  DelayStepTask delay_step = (DelayStepTask)svpp_dpi_get_export_shim("sv_delay_step");
  if (wait_cycles == NULL || delay_step == NULL) {
    return -1;
  }
  int32_t running_sum = 0;
  int32_t last_cyc = 0;
  for (int32_t k = 1; k <= iters; ++k) {
    int32_t cyc_obs = 0;
    int32_t t_obs = 0;
    if (wait_cycles(1, &cyc_obs) != 0) {
      return -2;
    }
    if (delay_step(delay_steps, &t_obs) != 0) {
      return -3;
    }
    running_sum += cyc_obs + (k * 10);
    last_cyc = cyc_obs;
  }
  if (out_sum != NULL) {
    *out_sum = running_sum;
  }
  if (out_last_cycle != NULL) {
    *out_last_cycle = last_cyc;
  }
  return 0;
}

/* Compiled-C DPI-C library fixture for Campaign 4 security & safety hardening tests. */
#include <stdint.h>
#include <string.h>

#include "svpp/dpi/svdpi.h"

/* Finding 3: suspending context task verifying scope isolation across interleaved fibers. */
void dpi_hardening_suspend_task(int32_t id) {
  svScope before = svGetScope();
  const char* name_before = svGetNameFromScope(before);
  char saved_name[128];
  size_t n = name_before != NULL ? strlen(name_before) : 0u;
  if (n >= sizeof(saved_name)) {
    n = sizeof(saved_name) - 1u;
  }
  if (n > 0u) {
    memcpy(saved_name, name_before, n);
  }
  saved_name[n] = '\0';

  /* Yield via exported SV task that delays #10. */
  int64_t in_a[1] = {(int64_t)id};
  int64_t out_a[1] = {0};
  int rc = svpp_dpi_invoke_export_task("sv_delay_10", 1, in_a, out_a);
  if (rc != 0) {
    /* Aborted cleanly (e.g. during DpiRuntime teardown). */
    return;
  }

  svScope after = svGetScope();
  const char* name_after = svGetNameFromScope(after);
  int32_t ok = (before != NULL && after == before && name_after != NULL &&
                strcmp(saved_name, name_after) == 0)
                   ? 1
                   : 0;

  int64_t rec_in[2] = {(int64_t)id, (int64_t)ok};
  int64_t rec_out[2] = {0, 0};
  int64_t ret_v = 0;
  (void)svpp_dpi_invoke_export_args("sv_record_scope_result", 2, rec_in, rec_out, &ret_v);
}

/* Finding 7A: verify export call with inout open array preserves caller 2D logic[63:0] box. */
typedef void (*export_oa_fn_t)(svOpenArrayHandle);

int32_t dpi_check_export_2d_open_array(svOpenArrayHandle h) {
  if (h == NULL || svDimensions(h) != 2) {
    return -1;
  }
  void* ptr_before = svGetArrayPtr(h);
  if (ptr_before == NULL) {
    return -2;
  }
  export_oa_fn_t fn = (export_oa_fn_t)svpp_dpi_get_export_shim("sv_export_open_array_noop");
  if (fn == NULL) {
    return -3;
  }
  fn(h);
  if (svDimensions(h) != 2) {
    return -4;
  }
  if (svGetArrayPtr(h) != ptr_before) {
    return -5;
  }
  svLogicVecVal v[2] = {{0u, 0u}, {0u, 0u}};
  svGetLogicArrElem2VecVal(v, h, 1, 2);
  /* Expect 64'hCAFE_BABE_1234_5678 preserved with zero X/Z bits. */
  if (v[0].aval != 0x12345678u || v[0].bval != 0u || v[1].aval != 0xCAFEBABEu || v[1].bval != 0u) {
    return -6;
  }
  return 1;
}

/* Finding 7B: string[] open array read & writeback without truncation or tag corruption. */
int32_t dpi_string_open_array_roundtrip(svOpenArrayHandle h) {
  if (h == NULL || svLength(h, 1) < 2) {
    return -1;
  }
  const char** elems = (const char**)svGetArrayPtr(h);
  if (elems == NULL || elems[0] == NULL || elems[1] == NULL) {
    return -2;
  }
  if (strcmp(elems[0], "hello_world_long_string") != 0 ||
      strcmp(elems[1], "second_string_payload") != 0) {
    return -3;
  }
  elems[0] = "updated_long_dpi_string_value";
  return 1;
}

/* Finding 8: 4-state svLogicVecVal return preserving bval. */
svLogicVecVal dpi_return_4state_xz(void) {
  svLogicVecVal r;
  r.aval = 0x0Fu; /* bits [3:0]=X (aval=1,bval=1), bits [7:4]=Z (aval=0,bval=1) */
  r.bval = 0xFFu;
  return r;
}

/* Finding 8: bitwise X/Z -> 0 coercion for 2-state uint32_t import arg. */
uint32_t dpi_echo_uint32(uint32_t x) {
  return x;
}

/* Finding 8: kOutput safety + 4-state export return + thread-local str_ring stress. */
typedef svLogicVecVal (*export_4state_fn_t)(void);
typedef const char* (*export_str_fn_t)(int32_t);

int32_t dpi_verify_export_abi_hardening(void) {
  /* 1. Call svpp_dpi_invoke_export_logic with poisoned kOutput buffer (must not be read). */
  svLogicVecVal in_arg = {0xA5u, 0x0Fu};
  svLogicVecVal out_arg;
  memset(&out_arg, 0xCC, sizeof(out_arg));
  svLogicVecVal* ptrs[2] = {&in_arg, &out_arg};
  svLogicVecVal ret_v = {0u, 0u};
  if (svpp_dpi_invoke_export_logic("sv_export_kout_test", 2, ptrs, &ret_v) != 0) {
    return -1;
  }
  /* SV sets out_arg = 8'h5A (known) regardless of caller buffer contents. */
  if ((out_arg.aval & 0xFFu) != 0x5Au || (out_arg.bval & 0xFFu) != 0u) {
    return -2;
  }

  /* 2. Direct export shim returning 4-state logic [7:0] = 8'bzzzz_xxxx must preserve bval. */
  export_4state_fn_t fn4 = (export_4state_fn_t)svpp_dpi_get_export_shim("sv_export_ret_4state");
  if (fn4 == NULL) {
    return -3;
  }
  svLogicVecVal r4 = fn4();
  if ((r4.aval & 0xFFu) != 0x0Fu || (r4.bval & 0xFFu) != 0xFFu) {
    return -4;
  }

  /* 3. Stress >64 string export returns (ring capacity is now 512 per thread). */
  export_str_fn_t fns = (export_str_fn_t)svpp_dpi_get_export_shim("sv_export_ret_str");
  if (fns == NULL) {
    return -5;
  }
  const char* first_ptr = fns(0);
  if (first_ptr == NULL || strcmp(first_ptr, "S_0") != 0) {
    return -6;
  }
  for (int32_t i = 1; i <= 100; ++i) {
    const char* p = fns(i);
    if (p == NULL || p[0] != 'S') {
      return -7;
    }
  }
  /* With 512-entry thread-local ring, entry 0 is still intact after 100 calls! */
  if (strcmp(first_ptr, "S_0") != 0) {
    return -8;
  }
  return 1;
}

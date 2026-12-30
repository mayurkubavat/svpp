/* Compiled-C DPI-C library fixture for IEEE 1800-2023 §35 Track 2 tests. */
#include <stdint.h>
#include <string.h>

#include "svpp/dpi/svdpi.h"

/* 1. Multi-instance scope-aware export function & task invocation via svSetScope(). */
int32_t c_call_scoped_exports(const char* scope0, const char* scope1, int32_t delta) {
  svScope saved = svGetScope();
  svScope s0 = svGetScopeFromName(scope0);
  svScope s1 = svGetScopeFromName(scope1);
  if (s0 == NULL || s1 == NULL) {
    return -100;
  }

  /* Verify svGetNameFromScope matches both registered scopes. */
  if (strcmp(svGetNameFromScope(s0), scope0) != 0 || strcmp(svGetNameFromScope(s1), scope1) != 0) {
    return -101;
  }

  /* Invoke exported task `c_bump_state` on scope0, then scope1 (with output writeback). */
  svSetScope(s0);
  int64_t in0[2] = {(int64_t)delta, 0};
  int64_t out0[2] = {0, 0};
  if (svpp_dpi_invoke_export_task("c_bump_state", 2, in0, out0) != 0) {
    svSetScope(saved);
    return -102;
  }

  svSetScope(s1);
  int64_t in1[2] = {(int64_t)(delta * 2), 0};
  int64_t out1[2] = {0, 0};
  if (svpp_dpi_invoke_export_task("c_bump_state", 2, in1, out1) != 0) {
    svSetScope(saved);
    return -103;
  }

  /* Query exported aliased function `c_read_state` in both scopes and sum with task outputs. */
  svSetScope(s0);
  int64_t r0 = svpp_dpi_invoke_export("c_read_state", 0);
  svSetScope(s1);
  int64_t r1 = svpp_dpi_invoke_export("c_read_state", 0);

  svSetScope(saved);
  /* Verify task output arg matched post-bump value on both instances. */
  if (out0[1] != r0 || out1[1] != r1) {
    return -104;
  }
  return (int32_t)(r0 + r1);
}

/* 2. C->SV 4-state `svLogicVecVal` export callback preserving X and Z. */
void c_call_logic_export(const svLogicVecVal* in_vec, svLogicVecVal* out_vec) {
  svLogicVecVal arg_in = *in_vec;
  svLogicVecVal arg_out = {0u, 0u};
  svLogicVecVal* ptrs[2] = {&arg_in, &arg_out};
  svLogicVecVal ret_v = {0u, 0u};
  if (svpp_dpi_invoke_export_logic("sv_mask_4state", 2, ptrs, &ret_v) == 0) {
    *out_vec = arg_out;
  }
}

/* 3. Open array of `int` (`inout int arr[]`): queries all sv* bounds & doubles each element. */
int32_t c_open_array_int_scale(svOpenArrayHandle h, int32_t factor) {
  int dims = svDimensions(h);
  int left = svLeft(h, 1);
  int right = svRight(h, 1);
  int low = svLow(h, 1);
  int high = svHigh(h, 1);
  int inc = svIncrement(h, 1);
  int len = svLength(h, 1);
  int sz = svSize(h, 1);
  if (dims != 1 || len != sz || len <= 0) {
    return -1;
  }
  if (svGetArrayPtr(h) == NULL) {
    return -2;
  }
  int32_t sum = 0;
  for (int idx = low; idx <= high; ++idx) {
    int32_t* elem = (int32_t*)svGetArrElemPtr1(h, idx);
    if (elem == NULL) {
      return -3;
    }
    *elem = (*elem) * factor;
    sum += *elem;
  }
  /* Encode metadata check into return value: return sum if left/right/inc consistent. */
  int expect_inc = (left >= right) ? 1 : -1;
  if (inc != expect_inc) {
    return -4;
  }
  return sum;
}

/* 4. Open array of 4-state `logic [7:0]` (`input logic [7:0] src[], output logic [7:0] dst[]`):
 *    copies & flips bit 0 of known elements while preserving X/Z in `aval`/`bval`! */
int32_t c_open_array_logic_xform(const svOpenArrayHandle src, svOpenArrayHandle dst) {
  int left = svLeft(src, 1);
  int right = svRight(src, 1);
  int low = svLow(src, 1);
  int high = svHigh(src, 1);
  int len = svLength(src, 1);
  if (len != svLength(dst, 1) || len <= 0) {
    return -1;
  }
  /* Verify out-of-bounds returns NULL. */
  if (svGetArrElemPtr1(src, low - 1) != NULL || svGetArrElemPtr1(src, high + 1) != NULL) {
    return -2;
  }
  for (int idx = low; idx <= high; ++idx) {
    svLogicVecVal v = {0u, 0u};
    svGetLogicArrElem1VecVal(&v, src, idx);
    /* Invert bit 0 only if known; preserve X/Z on every bit! */
    svLogic b0 = svGetBitselLogic(&v, 0);
    if (b0 == sv_0) {
      svPutBitselLogic(&v, 0, sv_1);
    } else if (b0 == sv_1) {
      svPutBitselLogic(&v, 0, sv_0);
    }
    svPutLogicArrElem1VecVal(dst, &v, idx);
  }
  return (left * 100) + (right * 10) + ((svIncrement(src, 1) > 0) ? 1 : 2);
}

/* 5. Wide 96-bit 4-state `svLogicVecVal` and 2-state `svBitVecVal` + packed struct marshaling. */
void c_wide_4state_xor_low_preserve_xz(const svLogicVecVal* in_v, svLogicVecVal* out_v) {
  /* Copy all 3 words (96 bits), then invert known bits in word 2 (bits 64..95). */
  for (int w = 0; w < 3; ++w) {
    out_v[w] = in_v[w];
  }
  for (int b = 64; b < 96; ++b) {
    svLogic s = svGetBitselLogic(in_v, b);
    if (s == sv_0) {
      svPutBitselLogic(out_v, b, sv_1);
    } else if (s == sv_1) {
      svPutBitselLogic(out_v, b, sv_0);
    }
  }
}

void c_wide_2state_add1(const svBitVecVal* in_v, svBitVecVal* out_v) {
  /* 96-bit 2-state increment with carry propagation across 32-bit `svBitVecVal` words. */
  uint64_t carry = 1u;
  for (int w = 0; w < 3; ++w) {
    uint64_t sum = (uint64_t)in_v[w] + carry;
    out_v[w] = (svBitVecVal)(sum & 0xFFFFFFFFu);
    carry = sum >> 32u;
  }
}

void c_packed_struct_4state_flip_tag(const svLogicVecVal* in_s, svLogicVecVal* out_s) {
  /* Struct layout: { logic [7:0] tag; logic [15:0] payload; } -> 24 bits, tag = [23:16]. */
  out_s[0] = in_s[0];
  for (int b = 16; b < 24; ++b) {
    svLogic s = svGetBitselLogic(in_s, b);
    if (s == sv_0) {
      svPutBitselLogic(out_s, b, sv_1);
    } else if (s == sv_1) {
      svPutBitselLogic(out_s, b, sv_0);
    }
  }
}

void c_packed_struct_2state_swap(const svBitVecVal* in_s, svBitVecVal* out_s) {
  /* Struct layout: { bit [15:0] hi; bit [31:0] lo; } -> 48 bits across 2 `svBitVecVal` words. */
  svBitVecVal lo_part = 0u;
  svBitVecVal hi_part = 0u;
  svGetPartselBit(&lo_part, in_s, 0, 32);
  svGetPartselBit(&hi_part, in_s, 32, 16);
  out_s[0] = lo_part ^ 0xA5A5A5A5u;
  out_s[1] = (hi_part + 1u) & 0xFFFFu;
}

svLogic c_scalar_logic_invert(svLogic in_bit, svLogic* out_bit) {
  svLogic res = in_bit;
  if (in_bit == sv_0) {
    res = sv_1;
  } else if (in_bit == sv_1) {
    res = sv_0;
  }
  if (out_bit != NULL) {
    *out_bit = res;
  }
  return res;
}

/* 6. Scalar 1-bit `logic[]` and `bit[]` open arrays accessed via `*ArrElem1VecVal` (ASan safe!). */
void c_open_array_scalar_vecval(svOpenArrayHandle l_arr, svOpenArrayHandle b_arr) {
  int l_low = svLow(l_arr, 1);
  int l_high = svHigh(l_arr, 1);
  for (int i = l_low; i <= l_high; ++i) {
    svLogicVecVal v = {0u, 0u};
    svGetLogicArrElem1VecVal(&v, l_arr, i);
    if (v.bval == 0u) {
      v.aval ^= 1u; /* Flip known 0/1; preserve X/Z! */
    }
    svPutLogicArrElem1VecVal(l_arr, &v, i);
  }
  int b_low = svLow(b_arr, 1);
  int b_high = svHigh(b_arr, 1);
  for (int i = b_low; i <= b_high; ++i) {
    svBitVecVal bv = 0u;
    svGetBitArrElem1VecVal(&bv, b_arr, i);
    bv ^= 1u;
    svPutBitArrElem1VecVal(b_arr, &bv, i);
  }
}

/* 7. IEEE 1800-2023 Annex I §I.7 `svDpiVersion()` verification helper. */
int32_t c_check_dpi_version_1800_2005(void) {
  const char* ver = svDpiVersion();
  return (ver != NULL && strcmp(ver, "1800-2005") == 0) ? 1 : 0;
}

/* 8. IEEE 1800-2023 §35.5.6 2-state vs 4-state import argument helpers for `--xprop-warn-2state`.
 */
int32_t c_xprop_take_2state_int(int32_t x) {
  return x + 1;
}

void c_xprop_take_2state_task(int32_t x, int32_t* out_y) {
  if (out_y != NULL) {
    *out_y = x + 2;
  }
}

int32_t c_xprop_take_2state_oa(const svOpenArrayHandle h) {
  int low = svLow(h, 1);
  int high = svHigh(h, 1);
  int32_t sum = 0;
  for (int i = low; i <= high; ++i) {
    const int32_t* p = (const int32_t*)svGetArrElemPtr1(h, i);
    if (p != NULL) {
      sum += *p;
    }
  }
  return sum;
}

void c_xprop_take_4state_logic(const svLogicVecVal* x) {
  (void)x;
}

void c_xprop_write_4state_x(svLogicVecVal* out_v) {
  if (out_v != NULL) {
    out_v[0].aval = 0x000000FFu;
    out_v[0].bval = 0x000000FFu; /* Low byte all X */
  }
}

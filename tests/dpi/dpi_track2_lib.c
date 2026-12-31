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

/* 9. Compiled C `offsetof`/`sizeof` ABI oracle for nested unpacked structs. */
typedef struct {
  int8_t tag;
  int64_t big;
  int16_t half;
  svLogicVecVal vec4[2]; /* logic [47:0] */
} c_inner_s_t;

typedef struct {
  int8_t b0;
  double dbl;
  const char* label;
  c_inner_s_t inner;
  int16_t arr[2][2];
  uint8_t tail_flag;
} c_outer_s_t;

int32_t c_verify_unpacked_struct_abi(const c_outer_s_t* in_s, c_outer_s_t* out_s,
                                     c_outer_s_t* io_s) {
  if (in_s == NULL || out_s == NULL || io_s == NULL) {
    return -1;
  }
  if (in_s->b0 != -17) return -2;
  if (in_s->dbl < 3.249 || in_s->dbl > 3.251) return -3;
  if (in_s->label == NULL || strcmp(in_s->label, "hello_sv") != 0) return -4;
  if (in_s->inner.tag != 42) return -5;
  if (in_s->inner.big != 0x1122334455667788LL) return -6;
  if (in_s->inner.half != -1234) return -7;
  /* Check 4-state logic [47:0]: low nibble 01zx -> aval=0b0101=5, bval=0b0011=3, hi 16 bits=0xCAFE */
  if ((in_s->inner.vec4[0].aval & 0xFu) != 0x5u || (in_s->inner.vec4[0].bval & 0xFu) != 0x3u) {
    return -8;
  }
  if ((in_s->inner.vec4[1].aval & 0xFFFFu) != 0xCAFEu ||
      (in_s->inner.vec4[1].bval & 0xFFFFu) != 0x0u) {
    return -9;
  }
  if (in_s->arr[0][0] != 10 || in_s->arr[0][1] != -20 || in_s->arr[1][0] != 30 ||
      in_s->arr[1][1] != -40) {
    return -10;
  }
  if (in_s->tail_flag != 0xA5u) return -11;

  /* Populate `out_s` completely from C. */
  memset(out_s, 0, sizeof(*out_s));
  out_s->b0 = 99;
  out_s->dbl = -6.5;
  out_s->label = "from_c_out";
  out_s->inner.tag = -5;
  out_s->inner.big = 0x0102030405060708LL;
  out_s->inner.half = 2468;
  out_s->inner.vec4[0].aval = 0xA5A5A50Au; /* low nibble 1010 with bval=0xC -> x,z,1,0 */
  out_s->inner.vec4[0].bval = 0x0000000Cu;
  out_s->inner.vec4[1].aval = 0x0000BEEFu;
  out_s->inner.vec4[1].bval = 0x00000000u;
  out_s->arr[0][0] = 101;
  out_s->arr[0][1] = 102;
  out_s->arr[1][0] = 103;
  out_s->arr[1][1] = 104;
  out_s->tail_flag = 0x5Au;

  /* Mutate `io_s` in place. */
  if (io_s->label == NULL || strcmp(io_s->label, "io_init") != 0) return -12;
  io_s->b0 = (int8_t)(io_s->b0 + 3);
  io_s->dbl += 1.25;
  io_s->label = "from_c_io";
  io_s->inner.big += 1000LL;
  io_s->arr[1][1] = (int16_t)(io_s->arr[1][1] * 2);
  io_s->tail_flag ^= 0xFFu;

  return (int32_t)(sizeof(c_outer_s_t) * 1000u + offsetof(c_outer_s_t, inner) * 10u +
                   offsetof(c_inner_s_t, big));
}

/* 10. 2D & 3D fixed-size unpacked arrays (direct C pointer ABI per IEEE §35.5.6). */
int32_t c_fixed_2d_bit8(const svBitVecVal a[4][4], int32_t out_b[2][3]) {
  int32_t sum = 0;
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) {
      sum += (int32_t)(a[r][c] & 0xFFu);
    }
  }
  for (int r = 0; r < 2; ++r) {
    for (int c = 0; c < 3; ++c) {
      out_b[r][c] = (r + 1) * 100 + c * 10 + (sum & 0xF);
    }
  }
  return sum;
}

void c_fixed_3d_logic32_inout(svLogicVecVal c[2][2][2]) {
  for (int i = 0; i < 2; ++i) {
    for (int j = 0; j < 2; ++j) {
      for (int k = 0; k < 2; ++k) {
        svLogicVecVal* cell = &c[i][j][k];
        if (cell->bval == 0u) {
          cell->aval = cell->aval + 10u + (uint32_t)(i * 4 + j * 2 + k);
        } else {
          /* Flip bit 0 only if known; preserve X/Z bits in `aval`/`bval`. */
          svLogic b0 = svGetBitselLogic(cell, 0);
          if (b0 == sv_0) svPutBitselLogic(cell, 0, sv_1);
          else if (b0 == sv_1) svPutBitselLogic(cell, 0, sv_0);
        }
      }
    }
  }
}

/* 11. >32 DPI arguments test (40 arguments: 36 ints, 2 doubles, 1 int64, 1 output int*). */
int64_t c_sum_40_args(int32_t a0, int32_t a1, int32_t a2, int32_t a3, int32_t a4, int32_t a5,
                      int32_t a6, int32_t a7, int32_t a8, int32_t a9, int32_t a10, int32_t a11,
                      int32_t a12, int32_t a13, int32_t a14, int32_t a15, int32_t a16, int32_t a17,
                      int32_t a18, int32_t a19, int32_t a20, int32_t a21, int32_t a22, int32_t a23,
                      int32_t a24, int32_t a25, int32_t a26, int32_t a27, int32_t a28, int32_t a29,
                      int32_t a30, int32_t a31, int32_t a32, int32_t a33, int32_t a34, int32_t a35,
                      double d0, double d1, int64_t l0, int32_t* out_last) {
  int32_t xs[36] = {a0,  a1,  a2,  a3,  a4,  a5,  a6,  a7,  a8,  a9,  a10, a11,
                    a12, a13, a14, a15, a16, a17, a18, a19, a20, a21, a22, a23,
                    a24, a25, a26, a27, a28, a29, a30, a31, a32, a33, a34, a35};
  int64_t acc = 0;
  for (int i = 0; i < 36; ++i) {
    acc += (int64_t)xs[i] * (int64_t)(i + 1);
  }
  acc += (int64_t)(d0 * 10.0) + (int64_t)(d1 * 100.0) + l0;
  if (out_last != NULL) {
    *out_last = a35 * 100 + a0;
  }
  return acc;
}

/* 12. Annex I: svIsDisabledState / svAckDisabledState & 2D/3D scalar bit/logic open-array helpers.
 */
int32_t c_annex_i_2d_3d_scalar_oa(svOpenArrayHandle b2, svOpenArrayHandle l2, svOpenArrayHandle b3,
                                  svOpenArrayHandle l3) {
  if (svIsDisabledState() != 0) return -1;
  svAckDisabledState();
  if (svIsDisabledState() != 0) return -2;

  /* 2D bit open array: invert every bit via svGetBitArrElem2 / svPutBitArrElem2. */
  int b2_ones = 0;
  for (int i = svLow(b2, 1); i <= svHigh(b2, 1); ++i) {
    for (int j = svLow(b2, 2); j <= svHigh(b2, 2); ++j) {
      svBit v = svGetBitArrElem2(b2, i, j);
      svBit v_var = svGetBitArrElem(b2, i, j);
      if (v != v_var) return -3;
      b2_ones += (int)(v & 1u);
      svPutBitArrElem2(b2, (svBit)(v ^ 1u), i, j);
    }
  }

  /* 2D logic open array: flip known 0/1, preserve X/Z via svGetLogicArrElem2 / svPutLogicArrElem2.
   */
  int l2_known = 0;
  for (int i = svLow(l2, 1); i <= svHigh(l2, 1); ++i) {
    for (int j = svLow(l2, 2); j <= svHigh(l2, 2); ++j) {
      svLogic v = svGetLogicArrElem2(l2, i, j);
      svLogic v_var = svGetLogicArrElem(l2, i, j);
      if (v != v_var) return -4;
      if (v == sv_0) {
        svPutLogicArrElem2(l2, sv_1, i, j);
        ++l2_known;
      } else if (v == sv_1) {
        svPutLogicArrElem2(l2, sv_0, i, j);
        ++l2_known;
      }
    }
  }

  /* 3D bit open array: invert every bit via svGetBitArrElem3 / svPutBitArrElem3. */
  int b3_ones = 0;
  for (int i = svLow(b3, 1); i <= svHigh(b3, 1); ++i) {
    for (int j = svLow(b3, 2); j <= svHigh(b3, 2); ++j) {
      for (int k = svLow(b3, 3); k <= svHigh(b3, 3); ++k) {
        svBit v = svGetBitArrElem3(b3, i, j, k);
        b3_ones += (int)(v & 1u);
        svPutBitArrElem3(b3, (svBit)(v ^ 1u), i, j, k);
      }
    }
  }

  /* 3D logic open array: flip known 0/1, preserve X/Z via svGetLogicArrElem3 / svPutLogicArrElem3.
   */
  int l3_known = 0;
  for (int i = svLow(l3, 1); i <= svHigh(l3, 1); ++i) {
    for (int j = svLow(l3, 2); j <= svHigh(l3, 2); ++j) {
      for (int k = svLow(l3, 3); k <= svHigh(l3, 3); ++k) {
        svLogic v = svGetLogicArrElem3(l3, i, j, k);
        if (v == sv_0) {
          svPutLogicArrElem3(l3, sv_1, i, j, k);
          ++l3_known;
        } else if (v == sv_1) {
          svPutLogicArrElem3(l3, sv_0, i, j, k);
          ++l3_known;
        }
      }
    }
  }

  return b2_ones * 1000 + l2_known * 100 + b3_ones * 10 + l3_known;
}

/* 13. Export "DPI-C" output 2D fixed array + inout 2D fixed array round-trip. */
int32_t c_call_export_fixed_2d(void) {
  typedef void (*fn_t)(int32_t out_m[2][3], int32_t io_m[2][2]);
  void* raw = svpp_dpi_get_export_shim("sv_fill_and_scale_2d");
  if (raw == NULL) return -1;
  fn_t fn = NULL;
  memcpy(&fn, &raw, sizeof(fn));

  int32_t out_m[2][3];
  memset(out_m, 0x5A, sizeof(out_m));
  int32_t io_m[2][2] = {{10, 20}, {30, 40}};

  fn(out_m, io_m);

  for (int r = 0; r < 2; ++r) {
    for (int c = 0; c < 3; ++c) {
      int32_t want = (r + 1) * 100 + c * 10 + 7;
      if (out_m[r][c] != want) return -(10 + r * 3 + c);
    }
  }
  int32_t want_io[2][2] = {{20, 41}, {61, 82}};
  for (int r = 0; r < 2; ++r) {
    for (int c = 0; c < 2; ++c) {
      if (io_m[r][c] != want_io[r][c]) return -(30 + r * 2 + c);
    }
  }
  return out_m[0][0] + out_m[1][2] + io_m[0][0] + io_m[1][1];
}

/* 14. Export "DPI-C" output/inout unpacked struct containing string fields (zero UAF). */
typedef struct {
  int32_t id;
  const char* name;
  const char* tag;
} c_str_rec_t;

int32_t c_call_export_struct_strings(void) {
  typedef void (*fn_t)(c_str_rec_t* out_s, c_str_rec_t* io_s);
  void* raw = svpp_dpi_get_export_shim("sv_fill_str_struct");
  if (raw == NULL) return -1;
  fn_t fn = NULL;
  memcpy(&fn, &raw, sizeof(fn));

  c_str_rec_t out_s;
  memset(&out_s, 0, sizeof(out_s));
  c_str_rec_t io_s;
  io_s.id = 7;
  io_s.name = "c_in_name";
  io_s.tag = "c_in_tag";

  fn(&out_s, &io_s);

  char stack_scrub[512];
  memset(stack_scrub, 0xCC, sizeof(stack_scrub));
  if (stack_scrub[0] == 0) return -99;

  if (out_s.id != 42) return -2;
  if (out_s.name == NULL || strcmp(out_s.name, "sv_out_alpha_long_string_no_sso") != 0) return -3;
  if (out_s.tag == NULL || strcmp(out_s.tag, "sv_out_beta_long_string_no_sso") != 0) return -4;
  if (io_s.id != 17) return -5;
  if (io_s.name == NULL || strcmp(io_s.name, "c_in_name_updated_by_sv_long") != 0) return -6;
  if (io_s.tag == NULL || strcmp(io_s.tag, "c_in_tag_suffix_long_heap_alloc") != 0) return -7;
  return out_s.id + io_s.id;
}

/* 15. IEEE §35.9 disabled export "DPI-C" task returns 1 + svIsDisabledState/svAckDisabledState. */
static int32_t g_disable_task_rc = -999;
static int32_t g_disable_state_before_ack = -999;
static int32_t g_disable_state_after_ack = -999;

int32_t c_import_calls_disabled_export_task(void) {
  typedef int (*task_fn_t)(void);
  void* raw = svpp_dpi_get_export_shim("sv_blocking_export_task");
  if (raw == NULL) {
    g_disable_task_rc = -1;
    return -1;
  }
  task_fn_t fn = NULL;
  memcpy(&fn, &raw, sizeof(fn));

  g_disable_task_rc = fn();
  g_disable_state_before_ack = svIsDisabledState();
  svAckDisabledState();
  g_disable_state_after_ack = svIsDisabledState();
  return g_disable_task_rc;
}

int32_t c_query_disable_task_results(int32_t* out_rc, int32_t* out_before, int32_t* out_after) {
  if (out_rc != NULL) *out_rc = g_disable_task_rc;
  if (out_before != NULL) *out_before = g_disable_state_before_ack;
  if (out_after != NULL) *out_after = g_disable_state_after_ack;
  return (g_disable_task_rc == 1 && g_disable_state_before_ack == 1 &&
          g_disable_state_after_ack == 0)
             ? 1
             : 0;
}

/* 16. Empty unpacked-struct open array must yield NULL from svGetArrayPtr(). */
int32_t c_check_empty_struct_open_array(const svOpenArrayHandle h) {
  if (svLength(h, 1) != 0) return -1;
  return (svGetArrayPtr(h) == NULL) ? 1 : 0;
}

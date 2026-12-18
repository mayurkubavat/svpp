/* ============================================================================
 * tests/formal_cbmc/cbmc_fst_sleb128_varint.c
 *
 * CBMC 6.11.0 formal proof harness for `FstReader` SLEB128/ULEB128 varint
 * decoding (`libs/svpp_wavedb/src/fst_internal.hpp`) and `INT64_MIN`-safe
 * negative alias negation (`libs/svpp_wavedb/src/fst_reader.cpp`).
 *
 * Proves zero shift >= 64 UB, zero signed-overflow UB, and zero buffer OOB
 * for ALL symbolic byte sequences.
 *
 * Run:
 *   cbmc --bounds-check --pointer-check --signed-overflow-check \
 *        --unsigned-overflow-check tests/formal_cbmc/cbmc_fst_sleb128_varint.c
 * ============================================================================ */

#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern uint8_t nondet_uint8(void);
extern size_t nondet_size_t(void);
extern int64_t nondet_int64(void);

#define MAX_VARINT_BUF 12u

static bool read_uleb128(const uint8_t* buf, size_t len, size_t* pos, uint64_t* out) {
  uint64_t acc = 0ULL;
  uint32_t shift = 0u;
  while (*pos < len && shift < 64u) {
    uint8_t b = buf[*pos];
    *pos += 1u;
    assert(shift < 64u);
    acc |= ((uint64_t)(b & 0x7Fu)) << shift;
    if ((b & 0x80u) == 0u) {
      *out = acc;
      return true;
    }
    shift += 7u;
  }
  return false;
}

static bool read_sleb128(const uint8_t* buf, size_t len, size_t* pos, int64_t* out) {
  uint64_t acc = 0ULL;
  uint32_t shift = 0u;
  while (*pos < len && shift < 64u) {
    uint8_t b = buf[*pos];
    *pos += 1u;
    assert(shift < 64u);
    acc |= ((uint64_t)(b & 0x7Fu)) << shift;
    shift += 7u;
    if ((b & 0x80u) == 0u) {
      if (shift < 64u && (b & 0x40u) != 0u) {
        acc |= (~0ULL << shift);
      }
      *out = (int64_t)acc;
      return true;
    }
  }
  return false;
}

/* Matches `record_negative_alias` in `libs/svpp_wavedb/src/fst_reader.cpp`:
 * unsigned two's-complement negation avoids signed overflow UB on INT64_MIN. */
static uint64_t safe_neg_alias_target(int64_t neg_val) {
  return (~(uint64_t)neg_val) + 1ULL;
}

int main(void) {
  uint8_t buf[MAX_VARINT_BUF];
  for (size_t i = 0u; i < MAX_VARINT_BUF; ++i) {
    buf[i] = nondet_uint8();
  }
  size_t len = nondet_size_t();
  __CPROVER_assume(len <= MAX_VARINT_BUF);

  /* 1. Symbolic ULEB128 decoding: zero OOB, zero shift >= 64 UB. */
  size_t pos_u = 0u;
  uint64_t u_out = 0ULL;
  (void)read_uleb128(buf, len, &pos_u, &u_out);
  assert(pos_u <= len);
  assert(pos_u <= 10u);

  /* 2. Symbolic SLEB128 decoding: zero OOB, zero shift >= 64 UB, zero signed UB. */
  size_t pos_s = 0u;
  int64_t s_out = 0;
  bool s_ok = read_sleb128(buf, len, &pos_s, &s_out);
  assert(pos_s <= len);
  assert(pos_s <= 10u);

  /* 3. Negative alias magnitude check including exact INT64_MIN. */
  if (s_ok && s_out < 0) {
    uint64_t target_1based = safe_neg_alias_target(s_out);
    assert(target_1based >= 1ULL);
    if (s_out == INT64_MIN) {
      assert(target_1based == 0x8000000000000000ULL);
    }
  }

  /* Direct INT64_MIN boundary verification. */
  int64_t sym_i = nondet_int64();
  if (sym_i < 0) {
    uint64_t mag = safe_neg_alias_target(sym_i);
    assert(mag >= 1ULL);
    if (sym_i == INT64_MIN) {
      assert(mag == 0x8000000000000000ULL);
    } else {
      assert(mag == (uint64_t)(-(sym_i + 1)) + 1ULL);
    }
  }

  return 0;
}

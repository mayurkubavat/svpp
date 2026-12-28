/* ============================================================================
 * tests/formal_cbmc/cbmc_state_buffer_layout.c
 *
 * CBMC 6.11.0 formal proof harness for `svpp::StateBuffer`
 * `DesignLayoutCertificate` planar bounds safety and `PartitionWriteLog`
 * 128-byte cache-line-aligned disjointness across parallel workers.
 *
 * Run:
 *   cbmc --bounds-check --pointer-check --signed-overflow-check \
 *        --unsigned-overflow-check tests/formal_cbmc/cbmc_state_buffer_layout.c
 * ============================================================================ */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern uint32_t nondet_uint32(void);
extern uint64_t nondet_uint64(void);

#define MAX_SIGNALS 4u
#define MAX_TOTAL_WORDS 16u
#define MAX_WORKERS 4u
#define CACHE_LINE_BYTES 128u

typedef struct {
  uint64_t word_offset;
  uint32_t word_count;
  uint32_t width;
} SignalLayoutC;

/* Matches `StateBuffer::BuildLayoutCertificate()` and `KernelSafety.layoutCertValid`. */
static bool layout_cert_valid(const SignalLayoutC* layouts, uint32_t n_sigs, uint64_t total_words) {
  uint64_t prev_end = 0u;
  for (uint32_t s = 0u; s < n_sigs; ++s) {
    uint64_t off = layouts[s].word_offset;
    uint32_t cnt = layouts[s].word_count;
    if (cnt == 0u || off > total_words || (uint64_t)cnt > total_words - off || off < prev_end) {
      return false;
    }
    prev_end = off + (uint64_t)cnt;
  }
  return true;
}

int main(void) {
  /* ------------------------------------------------------------------------
   * 1. Prove `DesignLayoutCertificate` guarantees overflow-free, in-bounds,
   *    non-aliasing check-free planar indexing for all symbolic layouts.
   * ------------------------------------------------------------------------ */
  uint64_t total_words = nondet_uint64();
  __CPROVER_assume(total_words >= 1u && total_words <= MAX_TOTAL_WORDS);

  SignalLayoutC layouts[MAX_SIGNALS];
  for (uint32_t s = 0u; s < MAX_SIGNALS; ++s) {
    layouts[s].word_offset = nondet_uint64();
    layouts[s].word_count = nondet_uint32();
    layouts[s].width = nondet_uint32();
  }

  if (layout_cert_valid(layouts, MAX_SIGNALS, total_words)) {
    uint32_t val_words[MAX_TOTAL_WORDS];
    uint32_t xz_words[MAX_TOTAL_WORDS];
    uint32_t force_mask[MAX_TOTAL_WORDS];
    uint32_t force_val[MAX_TOTAL_WORDS];
    for (uint32_t i = 0u; i < MAX_TOTAL_WORDS; ++i) {
      val_words[i] = 0u;
      xz_words[i] = 0u;
      force_mask[i] = 0u;
      force_val[i] = 0u;
    }

    /* Check-free read/write on any certified signal & word index i < word_count. */
    uint32_t s1 = nondet_uint32();
    uint32_t s2 = nondet_uint32();
    __CPROVER_assume(s1 < MAX_SIGNALS && s2 < MAX_SIGNALS);

    uint32_t i1 = nondet_uint32();
    uint32_t i2 = nondet_uint32();
    __CPROVER_assume(i1 < layouts[s1].word_count);
    __CPROVER_assume(i2 < layouts[s2].word_count);

    /* Zero 64-bit overflow and strict in-bounds planar access. */
    uint64_t idx1 = layouts[s1].word_offset + (uint64_t)i1;
    uint64_t idx2 = layouts[s2].word_offset + (uint64_t)i2;
    assert(idx1 >= layouts[s1].word_offset);
    assert(idx1 < total_words);
    assert(idx2 >= layouts[s2].word_offset);
    assert(idx2 < total_words);

    /* Distinct certified signals never alias on any planar word index. */
    if (s1 != s2) {
      assert(idx1 != idx2);
    }

    /* Actual dereference verified by CBMC --bounds-check and --pointer-check. */
    uint32_t fm = force_mask[idx1];
    uint32_t eff = (val_words[idx1] & ~fm) | (force_val[idx1] & fm);
    val_words[idx1] = eff ^ 1u;
    xz_words[idx1] = 0u;
  }

  /* ------------------------------------------------------------------------
   * 2. Prove 128-byte `PartitionWriteLog` slices are strictly 128B-aligned
   *    and pairwise disjoint across all distinct worker partitions.
   * ------------------------------------------------------------------------ */
  uint64_t base = nondet_uint64();
  uint32_t p1 = nondet_uint32();
  uint32_t p2 = nondet_uint32();
  uint32_t off1 = nondet_uint32();
  uint32_t off2 = nondet_uint32();

  __CPROVER_assume((base & 127ULL) == 0ULL);
  __CPROVER_assume(base <= 0x0000FFFF00000000ULL);
  __CPROVER_assume(p1 < MAX_WORKERS && p2 < MAX_WORKERS);
  __CPROVER_assume(off1 < CACHE_LINE_BYTES && off2 < CACHE_LINE_BYTES);

  uint64_t slot1 = base + (uint64_t)p1 * (uint64_t)CACHE_LINE_BYTES;
  uint64_t slot2 = base + (uint64_t)p2 * (uint64_t)CACHE_LINE_BYTES;
  assert((slot1 & 127ULL) == 0ULL);
  assert((slot2 & 127ULL) == 0ULL);

  uint64_t addr1 = slot1 + (uint64_t)off1;
  uint64_t addr2 = slot2 + (uint64_t)off2;
  if (p1 != p2) {
    assert(addr1 != addr2);
  }

  return 0;
}

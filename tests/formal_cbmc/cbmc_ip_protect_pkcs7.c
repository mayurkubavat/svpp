/* ============================================================================
 * tests/formal_cbmc/cbmc_ip_protect_pkcs7.c
 *
 * CBMC 6.11.0 formal proof harness for IEEE 1735 `ip_protect_crypto` PKCS#7
 * unpadding bounds/no-underflow safety and zero-leak error redaction
 * non-interference (`libs/svpp_frontend/src/ip_protect_crypto.cpp`).
 *
 * Run:
 *   cbmc --bounds-check --pointer-check --signed-overflow-check \
 *        --unsigned-overflow-check tests/formal_cbmc/cbmc_ip_protect_pkcs7.c
 * ============================================================================ */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern uint8_t nondet_uint8(void);
extern size_t nondet_size_t(void);
extern bool nondet_bool(void);

#define MAX_PLAIN_BYTES 32u
#define REDACT_SENTINEL 0x2Au

/* Mirrors `Aes128CbcDecrypt` PKCS#7 validation in `ip_protect_crypto.cpp`. */
static bool pkcs7_unpad_len(const uint8_t* plain, size_t plain_len, size_t* unpadded_len) {
  if (plain_len < 16u || (plain_len % 16u) != 0u) {
    return false;
  }
  uint8_t pad = plain[plain_len - 1u];
  if (pad == 0u || pad > 16u || (size_t)pad > plain_len) {
    return false;
  }
  size_t pad_start = plain_len - (size_t)pad;
  assert(pad_start < plain_len);
  for (size_t k = 0u; k < 16u; ++k) {
    if (k < (size_t)pad && plain[pad_start + k] != pad) {
      return false;
    }
  }
  *unpadded_len = pad_start;
  return true;
}

/* Mirrors IEEE 1735 `error_handling = redact` byte filter. */
static void redact_protected_bytes(const uint8_t* src, const bool* is_protected, uint8_t* dst,
                                   size_t len) {
  for (size_t i = 0u; i < len; ++i) {
    dst[i] = is_protected[i] ? REDACT_SENTINEL : src[i];
  }
}

int main(void) {
  /* ------------------------------------------------------------------------
   * 1. Symbolic PKCS#7 unpadding: prove zero underflow & zero OOB reads for
   *    all arbitrary decrypted buffers of length 0..32.
   * ------------------------------------------------------------------------ */
  uint8_t plain[MAX_PLAIN_BYTES];
  for (size_t i = 0u; i < MAX_PLAIN_BYTES; ++i) {
    plain[i] = nondet_uint8();
  }
  size_t plain_len = nondet_size_t();
  __CPROVER_assume(plain_len <= MAX_PLAIN_BYTES);

  size_t out_len = 0u;
  if (pkcs7_unpad_len(plain, plain_len, &out_len)) {
    assert(plain_len >= 16u);
    assert(out_len < plain_len);
    assert(plain_len - out_len >= 1u);
    assert(plain_len - out_len <= 16u);
    /* Every trailing pad byte equals (plain_len - out_len). */
    size_t pad_bytes = plain_len - out_len;
    for (size_t k = 0u; k < 16u; ++k) {
      if (k < pad_bytes) {
        assert(plain[out_len + k] == (uint8_t)pad_bytes);
      }
    }
  }

  /* ------------------------------------------------------------------------
   * 2. Zero-leak redaction non-interference: for ANY two arbitrary secret
   *    plaintexts `secret_a` and `secret_b` that agree on public bytes, the
   *    redacted outputs are byte-for-byte identical and contain zero secret
   *    bytes in any protected position.
   * ------------------------------------------------------------------------ */
  uint8_t secret_a[16];
  uint8_t secret_b[16];
  bool is_prot[16];
  uint8_t out_a[16];
  uint8_t out_b[16];

  for (size_t i = 0u; i < 16u; ++i) {
    is_prot[i] = nondet_bool();
    secret_a[i] = nondet_uint8();
    secret_b[i] = nondet_uint8();
    if (!is_prot[i]) {
      __CPROVER_assume(secret_a[i] == secret_b[i]);
    }
  }

  redact_protected_bytes(secret_a, is_prot, out_a, 16u);
  redact_protected_bytes(secret_b, is_prot, out_b, 16u);

  for (size_t i = 0u; i < 16u; ++i) {
    assert(out_a[i] == out_b[i]);
    if (is_prot[i]) {
      assert(out_a[i] == REDACT_SENTINEL);
    } else {
      assert(out_a[i] == secret_a[i]);
    }
  }

  return 0;
}

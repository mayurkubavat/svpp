/*
 * IEEE 1800-2023 Annex I DPI-C C runtime helpers and libffi call bridge.
 */

#include "svdpi.h"

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifdef SVRUN_DPI_MACOS
#include <ffi/ffi.h>
#else
#include <ffi.h>
#endif

/* Rust callbacks implemented in crates/svrun-dpi/src/ffi.rs */
extern svScope svrun_dpi_get_scope(void);
extern svScope svrun_dpi_set_scope(const svScope scope);
extern const char *svrun_dpi_get_name_from_scope(const svScope scope);
extern svScope svrun_dpi_get_scope_from_name(const char *scope_name);
extern int svrun_dpi_put_user_data(const svScope scope, void *user_key, void *user_data);
extern void *svrun_dpi_get_user_data(const svScope scope, void *user_key);

const char *svDpiVersion(void) {
    return "1800-2023";
}

svScope svGetScope(void) {
    return svrun_dpi_get_scope();
}

svScope svSetScope(const svScope scope) {
    return svrun_dpi_set_scope(scope);
}

const char *svGetNameFromScope(const svScope scope) {
    return svrun_dpi_get_name_from_scope(scope);
}

svScope svGetScopeFromName(const char *scopeName) {
    return svrun_dpi_get_scope_from_name(scopeName);
}

int svPutUserData(const svScope scope, void *userKey, void *userData) {
    return svrun_dpi_put_user_data(scope, userKey, userData);
}

void *svGetUserData(const svScope scope, void *userKey) {
    return svrun_dpi_get_user_data(scope, userKey);
}

svBit svGetBitselBit(const svBitVecVal *s, int i) {
    if (!s || i < 0) {
        return 0;
    }
    int word = i >> 5;
    int bit = i & 31;
    return (svBit)((s[word] >> bit) & 1u);
}

svLogic svGetBitselLogic(const svLogicVecVal *s, int i) {
    if (!s || i < 0) {
        return sv_x;
    }
    int word = i >> 5;
    int bit = i & 31;
    uint32_t a = (s[word].aval >> bit) & 1u;
    uint32_t b = (s[word].bval >> bit) & 1u;
    return (svLogic)((b << 1) | a);
}

void svPutBitselBit(svBitVecVal *d, int i, svBit s) {
    if (!d || i < 0) {
        return;
    }
    int word = i >> 5;
    int bit = i & 31;
    uint32_t mask = 1u << bit;
    if (s & 1u) {
        d[word] |= mask;
    } else {
        d[word] &= ~mask;
    }
}

void svPutBitselLogic(svLogicVecVal *d, int i, svLogic s) {
    if (!d || i < 0) {
        return;
    }
    int word = i >> 5;
    int bit = i & 31;
    uint32_t mask = 1u << bit;
    uint32_t a = s & 1u;
    uint32_t b = (s >> 1) & 1u;
    if (a) {
        d[word].aval |= mask;
    } else {
        d[word].aval &= ~mask;
    }
    if (b) {
        d[word].bval |= mask;
    } else {
        d[word].bval &= ~mask;
    }
}

void svGetPartselBit(svBitVecVal *d, const svBitVecVal *s, int i, int w) {
    if (!d || !s || i < 0 || w <= 0 || w > 32) {
        return;
    }
    uint32_t out = 0;
    for (int k = 0; k < w; ++k) {
        if (svGetBitselBit(s, i + k)) {
            out |= (1u << k);
        }
    }
    *d = out;
}

void svGetPartselLogic(svLogicVecVal *d, const svLogicVecVal *s, int i, int w) {
    if (!d || !s || i < 0 || w <= 0 || w > 32) {
        return;
    }
    uint32_t aval = 0;
    uint32_t bval = 0;
    for (int k = 0; k < w; ++k) {
        svLogic v = svGetBitselLogic(s, i + k);
        if (v & 1u) {
            aval |= (1u << k);
        }
        if (v & 2u) {
            bval |= (1u << k);
        }
    }
    d->aval = aval;
    d->bval = bval;
}

void svPutPartselBit(svBitVecVal *d, const svBitVecVal s, int i, int w) {
    if (!d || i < 0 || w <= 0 || w > 32) {
        return;
    }
    for (int k = 0; k < w; ++k) {
        svPutBitselBit(d, i + k, (svBit)((s >> k) & 1u));
    }
}

void svPutPartselLogic(svLogicVecVal *d, const svLogicVecVal s, int i, int w) {
    if (!d || i < 0 || w <= 0 || w > 32) {
        return;
    }
    for (int k = 0; k < w; ++k) {
        uint32_t a = (s.aval >> k) & 1u;
        uint32_t b = (s.bval >> k) & 1u;
        svPutBitselLogic(d, i + k, (svLogic)((b << 1) | a));
    }
}

/* libffi dynamic invocation bridge (ABI-accurate on arm64 & x86_64) */
enum {
    SVRUN_FFI_VOID = 0,
    SVRUN_FFI_SINT8 = 1,
    SVRUN_FFI_UINT8 = 2,
    SVRUN_FFI_SINT16 = 3,
    SVRUN_FFI_UINT16 = 4,
    SVRUN_FFI_SINT32 = 5,
    SVRUN_FFI_UINT32 = 6,
    SVRUN_FFI_SINT64 = 7,
    SVRUN_FFI_UINT64 = 8,
    SVRUN_FFI_FLOAT = 9,
    SVRUN_FFI_DOUBLE = 10,
    SVRUN_FFI_POINTER = 11
};

static ffi_type *svrun_ffi_type_from_tag(uint8_t tag) {
    switch (tag) {
        case SVRUN_FFI_VOID:    return &ffi_type_void;
        case SVRUN_FFI_SINT8:   return &ffi_type_sint8;
        case SVRUN_FFI_UINT8:   return &ffi_type_uint8;
        case SVRUN_FFI_SINT16:  return &ffi_type_sint16;
        case SVRUN_FFI_UINT16:  return &ffi_type_uint16;
        case SVRUN_FFI_SINT32:  return &ffi_type_sint32;
        case SVRUN_FFI_UINT32:  return &ffi_type_uint32;
        case SVRUN_FFI_SINT64:  return &ffi_type_sint64;
        case SVRUN_FFI_UINT64:  return &ffi_type_uint64;
        case SVRUN_FFI_FLOAT:   return &ffi_type_float;
        case SVRUN_FFI_DOUBLE:  return &ffi_type_double;
        case SVRUN_FFI_POINTER: return &ffi_type_pointer;
        default:                return NULL;
    }
}

int svrun_dpi_ffi_call(
    void *fn_ptr,
    uint8_t ret_tag,
    uint32_t nargs,
    const uint8_t *arg_tags,
    void **arg_ptrs,
    void *ret_buf
) {
    if (!fn_ptr) {
        return -1;
    }
    if (nargs > 64) {
        return -2;
    }
    ffi_type *rtype = svrun_ffi_type_from_tag(ret_tag);
    if (!rtype) {
        return -3;
    }
    ffi_type *atypes[64];
    for (uint32_t i = 0; i < nargs; ++i) {
        atypes[i] = svrun_ffi_type_from_tag(arg_tags[i]);
        if (!atypes[i]) {
            return -4;
        }
    }
    ffi_cif cif;
    if (ffi_prep_cif(&cif, FFI_DEFAULT_ABI, nargs, rtype, nargs ? atypes : NULL) != FFI_OK) {
        return -5;
    }
    ffi_call(&cif, FFI_FN(fn_ptr), ret_buf, arg_ptrs);
    return 0;
}

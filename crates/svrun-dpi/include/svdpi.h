/*
 * IEEE 1800-2023 Annex I — SystemVerilog Direct Programming Interface (DPI-C)
 * Standard C header shipped with svrun-dpi.
 */

#ifndef INCLUDED_SVDPI
#define INCLUDED_SVDPI

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Canonical scalar types */
typedef uint8_t svScalar;
typedef svScalar svBit;   /* 2-state scalar: 0 or 1 */
typedef svScalar svLogic; /* 4-state scalar: sv_0, sv_1, sv_z, sv_x */

#ifndef sv_0
#define sv_0 0
#endif
#ifndef sv_1
#define sv_1 1
#endif
#ifndef sv_z
#define sv_z 2
#endif
#ifndef sv_x
#define sv_x 3
#endif

/* Canonical packed vector chunk types (32 bits per chunk) */
typedef uint32_t svBitVecVal;

#ifndef VPI_VECVAL
#define VPI_VECVAL
typedef struct t_vpi_vecval {
    uint32_t aval;
    uint32_t bval;
} s_vpi_vecval, *p_vpi_vecval;
#endif

typedef s_vpi_vecval svLogicVecVal;

/* Opaque handles */
typedef void *svScope;
typedef void *svOpenArrayHandle;

/* Bit-mask & packed array helpers */
#define SV_MASK(n) ((uint32_t)((n) >= 32 ? 0xFFFFFFFFu : ((1u << (n)) - 1u)))
#define SV_GET_UNSIGNED_BITS(value, n) ((n) == 32 ? (value) : ((value) & SV_MASK(n)))
#define SV_GET_SIGNED_BITS(value, n) \
    ((n) == 32 ? (value) : (((value) & (1u << ((n) - 1))) ? ((value) | ~SV_MASK(n)) : ((value) & SV_MASK(n))))
#define SV_PACKED_DATA_NELEMS(WIDTH) (((WIDTH) + 31) >> 5)

/* Implementation-dependent version string */
const char *svDpiVersion(void);

/* Context & scope management (IEEE 1800-2023 §I.9.1.4) */
svScope svGetScope(void);
svScope svSetScope(const svScope scope);
const char *svGetNameFromScope(const svScope scope);
svScope svGetScopeFromName(const char *scopeName);
int svPutUserData(const svScope scope, void *userKey, void *userData);
void *svGetUserData(const svScope scope, void *userKey);

/* Bit-select and part-select helpers on canonical packed arrays */
svBit svGetBitselBit(const svBitVecVal *s, int i);
svLogic svGetBitselLogic(const svLogicVecVal *s, int i);
void svPutBitselBit(svBitVecVal *d, int i, svBit s);
void svPutBitselLogic(svLogicVecVal *d, int i, svLogic s);

void svGetPartselBit(svBitVecVal *d, const svBitVecVal *s, int i, int w);
void svGetPartselLogic(svLogicVecVal *d, const svLogicVecVal *s, int i, int w);
void svPutPartselBit(svBitVecVal *d, const svBitVecVal s, int i, int w);
void svPutPartselLogic(svLogicVecVal *d, const svLogicVecVal s, int i, int w);

#ifdef __cplusplus
}
#endif

#endif /* INCLUDED_SVDPI */

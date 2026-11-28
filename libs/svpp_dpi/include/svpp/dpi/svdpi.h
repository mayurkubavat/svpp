/* =============================================================================
 * svpp/dpi/svdpi.h — IEEE 1800-2023 Annex I Standard DPI-C Header
 * ============================================================================= */
#ifndef SVPP_DPI_SVDPI_H
#define SVPP_DPI_SVDPI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define sv_0 0
#define sv_1 1
#define sv_z 2
#define sv_x 3

typedef uint8_t svScalar;
typedef svScalar svBit;
typedef svScalar svLogic;

typedef uint32_t svBitVecVal;

typedef struct t_vpi_vecval {
  uint32_t aval;
  uint32_t bval;
} s_vpi_vecval, *p_vpi_vecval;

typedef s_vpi_vecval svLogicVecVal;

typedef void* svScope;

const char* svDpiVersion(void);
svScope svGetScope(void);
svScope svSetScope(const svScope scope);
const char* svGetNameFromScope(const svScope scope);
svScope svGetScopeFromName(const char* scopeName);
int svPutUserData(const svScope scope, void* userKey, void* userData);
void* svGetUserData(const svScope scope, void* userKey);

svBit svGetBitselBit(const svBitVecVal* s, int i);
svLogic svGetBitselLogic(const svLogicVecVal* s, int i);
void svPutBitselBit(svBitVecVal* d, int i, svBit s);
void svPutBitselLogic(svLogicVecVal* d, int i, svLogic s);

#ifdef __cplusplus
}
#endif

#endif /* SVPP_DPI_SVDPI_H */

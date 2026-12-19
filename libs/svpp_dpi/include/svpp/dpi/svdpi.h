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
typedef void* svOpenArrayHandle;

/* Version & Scope Management (IEEE 1800-2023 Annex I.9.1) */
const char* svDpiVersion(void);
svScope svGetScope(void);
svScope svSetScope(const svScope scope);
const char* svGetNameFromScope(const svScope scope);
svScope svGetScopeFromName(const char* scopeName);
int svPutUserData(const svScope scope, void* userKey, void* userData);
void* svGetUserData(const svScope scope, void* userKey);

/* Bit-Select & Part-Select Helpers (IEEE 1800-2023 Annex I.9.2) */
svBit svGetBitselBit(const svBitVecVal* s, int i);
svLogic svGetBitselLogic(const svLogicVecVal* s, int i);
void svPutBitselBit(svBitVecVal* d, int i, svBit s);
void svPutBitselLogic(svLogicVecVal* d, int i, svLogic s);

void svGetPartselBit(svBitVecVal* d, const svBitVecVal* s, int i, int w);
void svGetPartselLogic(svLogicVecVal* d, const svLogicVecVal* s, int i, int w);
void svPutPartselBit(svBitVecVal* d, const svBitVecVal s, int i, int w);
void svPutPartselLogic(svLogicVecVal* d, const svLogicVecVal s, int i, int w);

/* Open-Array Query & Access Functions (IEEE 1800-2023 §35.5.6.1 / Annex I.12) */
int svLeft(const svOpenArrayHandle h, int d);
int svRight(const svOpenArrayHandle h, int d);
int svLow(const svOpenArrayHandle h, int d);
int svHigh(const svOpenArrayHandle h, int d);
int svIncrement(const svOpenArrayHandle h, int d);
int svSize(const svOpenArrayHandle h, int d);
int svDimensions(const svOpenArrayHandle h);
int svLength(const svOpenArrayHandle h, int d);
int svSizeOfArray(const svOpenArrayHandle h);

void* svGetArrayPtr(const svOpenArrayHandle h);
void* svGetArrElemPtr(const svOpenArrayHandle h, int indx1, ...);
void* svGetArrElemPtr1(const svOpenArrayHandle h, int indx1);
void* svGetArrElemPtr2(const svOpenArrayHandle h, int indx1, int indx2);
void* svGetArrElemPtr3(const svOpenArrayHandle h, int indx1, int indx2, int indx3);

void svPutBitArrElem1VecVal(const svOpenArrayHandle d, const svBitVecVal* s, int indx1);
void svGetBitArrElem1VecVal(svBitVecVal* d, const svOpenArrayHandle s, int indx1);
void svPutLogicArrElem1VecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1);
void svGetLogicArrElem1VecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1);

void svPutBitArrElem2VecVal(const svOpenArrayHandle d, const svBitVecVal* s, int indx1, int indx2);
void svGetBitArrElem2VecVal(svBitVecVal* d, const svOpenArrayHandle s, int indx1, int indx2);
void svPutLogicArrElem2VecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1,
                              int indx2);
void svGetLogicArrElem2VecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1, int indx2);

void svPutBitArrElem3VecVal(const svOpenArrayHandle d, const svBitVecVal* s, int indx1, int indx2,
                            int indx3);
void svGetBitArrElem3VecVal(svBitVecVal* d, const svOpenArrayHandle s, int indx1, int indx2,
                            int indx3);
void svPutLogicArrElem3VecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1,
                              int indx2, int indx3);
void svGetLogicArrElem3VecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1, int indx2,
                              int indx3);

void svPutLogicArrElemVecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1, ...);
void svGetLogicArrElemVecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1, ...);

/* C->SV Export Trampolines & Direct C Export Shims (sv++ §35.8 runtime bridges) */
int64_t svpp_dpi_invoke_export(const char* name, int64_t arg);
int svpp_dpi_invoke_export_args(const char* name, int nargs, const int64_t* in_args,
                                int64_t* out_args, int64_t* ret_val);
int svpp_dpi_invoke_export_logic(const char* name, int nargs, svLogicVecVal* const* vec_args,
                                 svLogicVecVal* ret_vec);
int svpp_dpi_invoke_export_task(const char* name, int nargs, const int64_t* in_args,
                                int64_t* out_args);
void* svpp_dpi_get_export_shim(const char* name);

#ifdef __cplusplus
}
#endif

#endif /* SVPP_DPI_SVDPI_H */

/* =============================================================================
 * svpp/dpi/svdpi.h — IEEE 1800-2023 Annex I Standard DPI-C Header
 * ============================================================================= */

/**
 * @file svdpi.h
 * @brief IEEE 1800-2023 Annex I standard C ABI declarations for DPI-C scalar,
 *        bit/logic vector, scope, open-array, and export trampoline functions.
 */

#ifndef SVPP_DPI_SVDPI_H
#define SVPP_DPI_SVDPI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 4-state scalar encoding for logic `0` (`aval=0, bval=0`). */
#define sv_0 0
/** @brief 4-state scalar encoding for logic `1` (`aval=1, bval=0`). */
#define sv_1 1
/** @brief 4-state scalar encoding for logic `Z` (`aval=0, bval=1`). */
#define sv_z 2
/** @brief 4-state scalar encoding for logic `X` (`aval=1, bval=1`). */
#define sv_x 3

/** @brief Number of 32-bit canonical `svBitVecVal`/`svLogicVecVal` chunks for a @p WIDTH-bit vector. */
#define SV_CANONICAL_SIZE(WIDTH) (((WIDTH) + 31) >> 5)

/** @brief Canonical scalar storage type for IEEE 1800 Annex I `svBit` and `svLogic`. */
typedef uint8_t svScalar;
/** @brief Canonical 2-state scalar bit (`sv_0` or `sv_1`). */
typedef svScalar svBit;
/** @brief Canonical 4-state scalar logic value (`sv_0`, `sv_1`, `sv_z`, or `sv_x`). */
typedef svScalar svLogic;

/** @brief 32-bit chunk of a canonical 2-state packed bit vector. */
typedef uint32_t svBitVecVal;

/** @brief Canonical IEEE 1800 Annex I 32-bit 4-state vector chunk (`aval`/`bval`). */
typedef struct t_vpi_vecval {
  uint32_t aval;   /**< Value plane (`0=0, 1=1, Z=0, X=1`). */
  uint32_t bval;   /**< Control plane (`0` for known `0`/`1`, `1` for `Z`/`X`). */
} s_vpi_vecval,    /**< Struct typedef alias for `struct t_vpi_vecval`. */
    *p_vpi_vecval; /**< Pointer typedef alias for `struct t_vpi_vecval*`. */

/** @brief Canonical 4-state vector chunk alias (`s_vpi_vecval`). */
typedef s_vpi_vecval svLogicVecVal;

/** @brief Opaque handle identifying a SystemVerilog hierarchical DPI scope. */
typedef void* svScope;
/** @brief Opaque handle representing a SystemVerilog unpacked open-array argument. */
typedef void* svOpenArrayHandle;

/* Version & Scope Management (IEEE 1800-2023 Annex I.9.1) */

/**
 * @brief Returns the IEEE 1800 DPI-C specification version string supported by `sv++`.
 * @return Null-terminated version string (`"1800-2005"`, per IEEE 1800-2023 Annex I §I.7).
 */
const char* svDpiVersion(void);

/**
 * @brief Returns the currently active DPI scope handle on this thread.
 * @return Active `svScope`, or `NULL` if no scope is active.
 */
svScope svGetScope(void);

/**
 * @brief Sets the active DPI scope handle for subsequent scope-aware calls.
 * @param scope Target `svScope` handle to activate.
 * @return Previously active `svScope` handle.
 */
svScope svSetScope(const svScope scope);

/**
 * @brief Returns the full hierarchical path string associated with @p scope.
 * @param scope Registered `svScope` handle.
 * @return Null-terminated hierarchical path, or `""` if unknown.
 */
const char* svGetNameFromScope(const svScope scope);

/**
 * @brief Resolves a hierarchical scope path string to its registered `svScope`.
 * @param scopeName Null-terminated hierarchical scope path.
 * @return Registered `svScope` handle, or `NULL` if not found.
 */
svScope svGetScopeFromName(const char* scopeName);

/**
 * @brief Associates opaque user data with a `(scope, userKey)` pair.
 * @param scope Registered `svScope` handle.
 * @param userKey Non-null caller-chosen lookup key pointer.
 * @param userData Opaque user data pointer to store.
 * @return `0` on success, `-1` if @p scope or @p userKey is `NULL`.
 */
int svPutUserData(const svScope scope, void* userKey, void* userData);

/**
 * @brief Retrieves opaque user data previously stored via `svPutUserData()`.
 * @param scope Registered `svScope` handle.
 * @param userKey Lookup key pointer.
 * @return Stored user data pointer, or `NULL` if not present.
 */
void* svGetUserData(const svScope scope, void* userKey);

/* Disable-State Management (IEEE 1800-2023 §35.9 / Annex I.12) */

/**
 * @brief Returns non-zero (`1`) if the current DPI-C import task is in the disabled state
 *        (e.g. due to SystemVerilog `disable` / `disable fork`), or `0` otherwise.
 * @return `1` if disabled, `0` otherwise.
 */
int svIsDisabledState(void);

/**
 * @brief Acknowledges a pending disabled state on the current DPI-C import task so cleanup
 *        can complete cleanly before returning to SystemVerilog.
 */
void svAckDisabledState(void);

/* Bit-Select & Part-Select Helpers (IEEE 1800-2023 Annex I.9.2) */

/**
 * @brief Reads bit @p i from a 2-state canonical `svBitVecVal` vector.
 * @param s Source 2-state vector array.
 * @param i Zero-based bit index.
 * @return Bit value (`0` or `1`), or `0` on invalid input.
 */
svBit svGetBitselBit(const svBitVecVal* s, int i);

/**
 * @brief Reads bit @p i from a 4-state canonical `svLogicVecVal` vector.
 * @param s Source 4-state vector array.
 * @param i Zero-based bit index.
 * @return 4-state bit value (`sv_0`, `sv_1`, `sv_z`, `sv_x`), or `sv_x` on invalid input.
 */
svLogic svGetBitselLogic(const svLogicVecVal* s, int i);

/**
 * @brief Writes a single 2-state bit @p s into bit @p i of @p d.
 * @param d Destination 2-state vector array.
 * @param i Zero-based bit index.
 * @param s Bit value (`0` or `1`).
 */
void svPutBitselBit(svBitVecVal* d, int i, svBit s);

/**
 * @brief Writes a single 4-state logic bit @p s into bit @p i of @p d.
 * @param d Destination 4-state vector array.
 * @param i Zero-based bit index.
 * @param s 4-state bit value (`sv_0`, `sv_1`, `sv_z`, or `sv_x`).
 */
void svPutBitselLogic(svLogicVecVal* d, int i, svLogic s);

/**
 * @brief Extracts a @p w-bit part-select starting at bit @p i from 2-state vector @p s into @p d.
 * @param d Destination 2-state vector buffer.
 * @param s Source 2-state vector buffer.
 * @param i Zero-based starting bit index.
 * @param w Width in bits (`> 0`).
 */
void svGetPartselBit(svBitVecVal* d, const svBitVecVal* s, int i, int w);

/**
 * @brief Extracts a @p w-bit part-select starting at bit @p i from 4-state vector @p s into @p d.
 * @param d Destination 4-state vector buffer.
 * @param s Source 4-state vector buffer.
 * @param i Zero-based starting bit index.
 * @param w Width in bits (`> 0`).
 */
void svGetPartselLogic(svLogicVecVal* d, const svLogicVecVal* s, int i, int w);

/**
 * @brief Writes the low @p w bits (up to 32) of 2-state chunk @p s into @p d at bit @p i.
 * @param d Destination 2-state vector buffer.
 * @param s Source 32-bit 2-state chunk.
 * @param i Zero-based starting bit index.
 * @param w Width in bits (`1..32`).
 */
void svPutPartselBit(svBitVecVal* d, const svBitVecVal s, int i, int w);

/**
 * @brief Writes the low @p w bits (up to 32) of 4-state chunk @p s into @p d at bit @p i.
 * @param d Destination 4-state vector buffer.
 * @param s Source 32-bit 4-state chunk.
 * @param i Zero-based starting bit index.
 * @param w Width in bits (`1..32`).
 */
void svPutPartselLogic(svLogicVecVal* d, const svLogicVecVal s, int i, int w);

/* Open-Array Query & Access Functions (IEEE 1800-2023 §35.5.6.1 / Annex I.12) */

/**
 * @brief Returns the left bound of dimension @p d of open array @p h (`d=0` for packed width).
 * @param h Open array handle.
 * @param d 1-based unpacked dimension index (or `0` for element packed range).
 * @return Left bound, or `0` if invalid.
 */
int svLeft(const svOpenArrayHandle h, int d);

/**
 * @brief Returns the right bound of dimension @p d of open array @p h.
 * @param h Open array handle.
 * @param d 1-based unpacked dimension index (or `0` for element packed range).
 * @return Right bound, or `0` if invalid.
 */
int svRight(const svOpenArrayHandle h, int d);

/**
 * @brief Returns the lower bound `min(left, right)` of dimension @p d.
 * @param h Open array handle.
 * @param d 1-based unpacked dimension index (or `0` for element packed range).
 * @return Lower bound, or `0` if empty or invalid.
 */
int svLow(const svOpenArrayHandle h, int d);

/**
 * @brief Returns the upper bound `max(left, right)` of dimension @p d.
 * @param h Open array handle.
 * @param d 1-based unpacked dimension index (or `0` for element packed range).
 * @return Upper bound, `-1` for an empty dimension, or `0` if invalid.
 */
int svHigh(const svOpenArrayHandle h, int d);

/**
 * @brief Returns the index increment direction (`+1` if `left >= right`, `-1` otherwise).
 * @param h Open array handle.
 * @param d 1-based unpacked dimension index (or `0` for element packed range).
 * @return `+1`, `-1`, or `0` if invalid.
 */
int svIncrement(const svOpenArrayHandle h, int d);

/**
 * @brief Returns the number of elements along dimension @p d (alias of `svLength()`).
 * @param h Open array handle.
 * @param d 1-based unpacked dimension index (or `0` for element packed width).
 * @return Dimension length, or `0` if invalid.
 */
int svSize(const svOpenArrayHandle h, int d);

/**
 * @brief Returns the number of unpacked dimensions of open array @p h.
 * @param h Open array handle.
 * @return Unpacked dimension count, or `0` if @p h is `NULL`.
 */
int svDimensions(const svOpenArrayHandle h);

/**
 * @brief Returns the number of elements along dimension @p d (`d=0` returns element bit width).
 * @param h Open array handle.
 * @param d 1-based unpacked dimension index (or `0` for element packed width).
 * @return Dimension length, or `0` if invalid.
 */
int svLength(const svOpenArrayHandle h, int d);

/**
 * @brief Returns the total backing storage size of open array @p h in bytes.
 * @param h Open array handle.
 * @return Total size in bytes (clamped to `INT_MAX`), or `0` if @p h is `NULL`.
 */
int svSizeOfArray(const svOpenArrayHandle h);

/**
 * @brief Returns a pointer to the contiguous C-ABI backing buffer of open array @p h.
 * @param h Open array handle.
 * @return Base element pointer, or `NULL` if empty or @p h is `NULL`.
 */
void* svGetArrayPtr(const svOpenArrayHandle h);

/**
 * @brief Returns a pointer to an element of an N-dimensional open array using variadic indices.
 * @param h Open array handle.
 * @param indx1 Index along dimension 1 (followed by indices for dimensions 2..N).
 * @return Pointer to the indexed element, or `NULL` if out of bounds.
 */
void* svGetArrElemPtr(const svOpenArrayHandle h, int indx1, ...);

/**
 * @brief Returns a pointer to element `[indx1]` of a 1D open array.
 * @param h Open array handle.
 * @param indx1 Index along dimension 1.
 * @return Pointer to the indexed element, or `NULL` if invalid or out of bounds.
 */
void* svGetArrElemPtr1(const svOpenArrayHandle h, int indx1);

/**
 * @brief Returns a pointer to element `[indx1][indx2]` of a 2D open array.
 * @param h Open array handle (must have exactly 2 dimensions).
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 * @return Pointer to the indexed element, or `NULL` if dimension count != 2 or out of bounds.
 */
void* svGetArrElemPtr2(const svOpenArrayHandle h, int indx1, int indx2);

/**
 * @brief Returns a pointer to element `[indx1][indx2][indx3]` of a 3D open array.
 * @param h Open array handle (must have exactly 3 dimensions).
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 * @param indx3 Index along dimension 3.
 * @return Pointer to the indexed element, or `NULL` if dimension count != 3 or out of bounds.
 */
void* svGetArrElemPtr3(const svOpenArrayHandle h, int indx1, int indx2, int indx3);

/**
 * @brief Writes a 2-state canonical vector @p s into 1D open array element `[indx1]`.
 * @param d Destination open array handle.
 * @param s Source 2-state vector words.
 * @param indx1 Index along dimension 1.
 */
void svPutBitArrElem1VecVal(const svOpenArrayHandle d, const svBitVecVal* s, int indx1);

/**
 * @brief Reads 1D open array element `[indx1]` into 2-state canonical vector @p d.
 * @param d Destination 2-state vector words.
 * @param s Source open array handle.
 * @param indx1 Index along dimension 1.
 */
void svGetBitArrElem1VecVal(svBitVecVal* d, const svOpenArrayHandle s, int indx1);

/**
 * @brief Writes a 4-state canonical vector @p s into 1D open array element `[indx1]`.
 * @param d Destination open array handle.
 * @param s Source 4-state vector words.
 * @param indx1 Index along dimension 1.
 */
void svPutLogicArrElem1VecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1);

/**
 * @brief Reads 1D open array element `[indx1]` into 4-state canonical vector @p d.
 * @param d Destination 4-state vector words.
 * @param s Source open array handle.
 * @param indx1 Index along dimension 1.
 */
void svGetLogicArrElem1VecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1);

/**
 * @brief Writes a 2-state canonical vector @p s into 2D open array element `[indx1][indx2]`.
 * @param d Destination 2D open array handle.
 * @param s Source 2-state vector words.
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 */
void svPutBitArrElem2VecVal(const svOpenArrayHandle d, const svBitVecVal* s, int indx1, int indx2);

/**
 * @brief Reads 2D open array element `[indx1][indx2]` into 2-state canonical vector @p d.
 * @param d Destination 2-state vector words.
 * @param s Source 2D open array handle.
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 */
void svGetBitArrElem2VecVal(svBitVecVal* d, const svOpenArrayHandle s, int indx1, int indx2);

/**
 * @brief Writes a 4-state canonical vector @p s into 2D open array element `[indx1][indx2]`.
 * @param d Destination 2D open array handle.
 * @param s Source 4-state vector words.
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 */
void svPutLogicArrElem2VecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1,
                              int indx2);

/**
 * @brief Reads 2D open array element `[indx1][indx2]` into 4-state canonical vector @p d.
 * @param d Destination 4-state vector words.
 * @param s Source 2D open array handle.
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 */
void svGetLogicArrElem2VecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1, int indx2);

/**
 * @brief Writes a 2-state canonical vector @p s into 3D open array element `[indx1][indx2][indx3]`.
 * @param d Destination 3D open array handle.
 * @param s Source 2-state vector words.
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 * @param indx3 Index along dimension 3.
 */
void svPutBitArrElem3VecVal(const svOpenArrayHandle d, const svBitVecVal* s, int indx1, int indx2,
                            int indx3);

/**
 * @brief Reads 3D open array element `[indx1][indx2][indx3]` into 2-state canonical vector @p d.
 * @param d Destination 2-state vector words.
 * @param s Source 3D open array handle.
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 * @param indx3 Index along dimension 3.
 */
void svGetBitArrElem3VecVal(svBitVecVal* d, const svOpenArrayHandle s, int indx1, int indx2,
                            int indx3);

/**
 * @brief Writes a 4-state canonical vector @p s into 3D open array element `[indx1][indx2][indx3]`.
 * @param d Destination 3D open array handle.
 * @param s Source 4-state vector words.
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 * @param indx3 Index along dimension 3.
 */
void svPutLogicArrElem3VecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1,
                              int indx2, int indx3);

/**
 * @brief Reads 3D open array element `[indx1][indx2][indx3]` into 4-state canonical vector @p d.
 * @param d Destination 4-state vector words.
 * @param s Source 3D open array handle.
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 * @param indx3 Index along dimension 3.
 */
void svGetLogicArrElem3VecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1, int indx2,
                              int indx3);

/**
 * @brief Writes a 2-state canonical vector @p s into an N-dimensional open array element.
 * @param d Destination open array handle.
 * @param s Source 2-state vector words.
 * @param indx1 Index along dimension 1 (followed by indices for dimensions 2..N).
 */
void svPutBitArrElemVecVal(const svOpenArrayHandle d, const svBitVecVal* s, int indx1, ...);

/**
 * @brief Reads an N-dimensional open array element into 2-state canonical vector @p d.
 * @param d Destination 2-state vector words.
 * @param s Source open array handle.
 * @param indx1 Index along dimension 1 (followed by indices for dimensions 2..N).
 */
void svGetBitArrElemVecVal(svBitVecVal* d, const svOpenArrayHandle s, int indx1, ...);

/**
 * @brief Writes a 4-state canonical vector @p s into an N-dimensional open array element.
 * @param d Destination open array handle.
 * @param s Source 4-state vector words.
 * @param indx1 Index along dimension 1 (followed by indices for dimensions 2..N).
 */
void svPutLogicArrElemVecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1, ...);

/**
 * @brief Reads an N-dimensional open array element into 4-state canonical vector @p d.
 * @param d Destination 4-state vector words.
 * @param s Source open array handle.
 * @param indx1 Index along dimension 1 (followed by indices for dimensions 2..N).
 */
void svGetLogicArrElemVecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1, ...);

/**
 * @brief Reads a 2-state scalar `svBit` element from an N-dimensional open array.
 * @param s Source open array handle.
 * @param indx1 Index along dimension 1 (followed by indices for dimensions 2..N).
 * @return Scalar `svBit` (`sv_0` or `sv_1`), or `sv_0` if invalid or out of bounds.
 */
svBit svGetBitArrElem(const svOpenArrayHandle s, int indx1, ...);

/**
 * @brief Reads a 2-state scalar `svBit` element `[indx1]` from a 1D open array.
 * @param s Source 1D open array handle.
 * @param indx1 Index along dimension 1.
 * @return Scalar `svBit` (`sv_0` or `sv_1`), or `sv_0` if invalid or out of bounds.
 */
svBit svGetBitArrElem1(const svOpenArrayHandle s, int indx1);

/**
 * @brief Reads a 2-state scalar `svBit` element `[indx1][indx2]` from a 2D open array.
 * @param s Source 2D open array handle.
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 * @return Scalar `svBit` (`sv_0` or `sv_1`), or `sv_0` if invalid or out of bounds.
 */
svBit svGetBitArrElem2(const svOpenArrayHandle s, int indx1, int indx2);

/**
 * @brief Reads a 2-state scalar `svBit` element `[indx1][indx2][indx3]` from a 3D open array.
 * @param s Source 3D open array handle.
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 * @param indx3 Index along dimension 3.
 * @return Scalar `svBit` (`sv_0` or `sv_1`), or `sv_0` if invalid or out of bounds.
 */
svBit svGetBitArrElem3(const svOpenArrayHandle s, int indx1, int indx2, int indx3);

/**
 * @brief Reads a 4-state scalar `svLogic` element from an N-dimensional open array.
 * @param s Source open array handle.
 * @param indx1 Index along dimension 1 (followed by indices for dimensions 2..N).
 * @return Scalar `svLogic` (`sv_0`, `sv_1`, `sv_z`, `sv_x`), or `sv_x` if invalid/out of bounds.
 */
svLogic svGetLogicArrElem(const svOpenArrayHandle s, int indx1, ...);

/**
 * @brief Reads a 4-state scalar `svLogic` element `[indx1]` from a 1D open array.
 * @param s Source 1D open array handle.
 * @param indx1 Index along dimension 1.
 * @return Scalar `svLogic` (`sv_0`, `sv_1`, `sv_z`, `sv_x`), or `sv_x` if invalid/out of bounds.
 */
svLogic svGetLogicArrElem1(const svOpenArrayHandle s, int indx1);

/**
 * @brief Reads a 4-state scalar `svLogic` element `[indx1][indx2]` from a 2D open array.
 * @param s Source 2D open array handle.
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 * @return Scalar `svLogic` (`sv_0`, `sv_1`, `sv_z`, `sv_x`), or `sv_x` if invalid/out of bounds.
 */
svLogic svGetLogicArrElem2(const svOpenArrayHandle s, int indx1, int indx2);

/**
 * @brief Reads a 4-state scalar `svLogic` element `[indx1][indx2][indx3]` from a 3D open array.
 * @param s Source 3D open array handle.
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 * @param indx3 Index along dimension 3.
 * @return Scalar `svLogic` (`sv_0`, `sv_1`, `sv_z`, `sv_x`), or `sv_x` if invalid/out of bounds.
 */
svLogic svGetLogicArrElem3(const svOpenArrayHandle s, int indx1, int indx2, int indx3);

/**
 * @brief Writes a 2-state scalar `svBit` @p value into an N-dimensional open array element.
 * @param d Destination open array handle.
 * @param value Scalar `svBit` value (`sv_0` or `sv_1`).
 * @param indx1 Index along dimension 1 (followed by indices for dimensions 2..N).
 */
void svPutBitArrElem(const svOpenArrayHandle d, svBit value, int indx1, ...);

/**
 * @brief Writes a 2-state scalar `svBit` @p value into 1D open array element `[indx1]`.
 * @param d Destination 1D open array handle.
 * @param value Scalar `svBit` value (`sv_0` or `sv_1`).
 * @param indx1 Index along dimension 1.
 */
void svPutBitArrElem1(const svOpenArrayHandle d, svBit value, int indx1);

/**
 * @brief Writes a 2-state scalar `svBit` @p value into 2D open array element `[indx1][indx2]`.
 * @param d Destination 2D open array handle.
 * @param value Scalar `svBit` value (`sv_0` or `sv_1`).
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 */
void svPutBitArrElem2(const svOpenArrayHandle d, svBit value, int indx1, int indx2);

/**
 * @brief Writes a 2-state scalar `svBit` @p value into 3D open array element
 *        `[indx1][indx2][indx3]`.
 * @param d Destination 3D open array handle.
 * @param value Scalar `svBit` value (`sv_0` or `sv_1`).
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 * @param indx3 Index along dimension 3.
 */
void svPutBitArrElem3(const svOpenArrayHandle d, svBit value, int indx1, int indx2, int indx3);

/**
 * @brief Writes a 4-state scalar `svLogic` @p value into an N-dimensional open array element.
 * @param d Destination open array handle.
 * @param value Scalar `svLogic` value (`sv_0`, `sv_1`, `sv_z`, or `sv_x`).
 * @param indx1 Index along dimension 1 (followed by indices for dimensions 2..N).
 */
void svPutLogicArrElem(const svOpenArrayHandle d, svLogic value, int indx1, ...);

/**
 * @brief Writes a 4-state scalar `svLogic` @p value into 1D open array element `[indx1]`.
 * @param d Destination 1D open array handle.
 * @param value Scalar `svLogic` value (`sv_0`, `sv_1`, `sv_z`, or `sv_x`).
 * @param indx1 Index along dimension 1.
 */
void svPutLogicArrElem1(const svOpenArrayHandle d, svLogic value, int indx1);

/**
 * @brief Writes a 4-state scalar `svLogic` @p value into 2D open array element `[indx1][indx2]`.
 * @param d Destination 2D open array handle.
 * @param value Scalar `svLogic` value (`sv_0`, `sv_1`, `sv_z`, or `sv_x`).
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 */
void svPutLogicArrElem2(const svOpenArrayHandle d, svLogic value, int indx1, int indx2);

/**
 * @brief Writes a 4-state scalar `svLogic` @p value into 3D open array element
 *        `[indx1][indx2][indx3]`.
 * @param d Destination 3D open array handle.
 * @param value Scalar `svLogic` value (`sv_0`, `sv_1`, `sv_z`, or `sv_x`).
 * @param indx1 Index along dimension 1.
 * @param indx2 Index along dimension 2.
 * @param indx3 Index along dimension 3.
 */
void svPutLogicArrElem3(const svOpenArrayHandle d, svLogic value, int indx1, int indx2, int indx3);

/* C->SV Export Trampolines & Direct C Export Shims (sv++ §35.8 runtime bridges) */

/**
 * @brief Invokes a single-argument `export "DPI-C"` SV function by C name.
 * @param name Exported C symbol name.
 * @param arg 64-bit integer argument value.
 * @return 64-bit integer return value, or `0` on failure.
 */
int64_t svpp_dpi_invoke_export(const char* name, int64_t arg);

/**
 * @brief Invokes a multi-argument `export "DPI-C"` SV function with integer inputs/outputs.
 * @param name Exported C symbol name.
 * @param nargs Number of arguments (`>= 0`).
 * @param in_args Optional input argument array of length @p nargs.
 * @param out_args Optional output writeback array of length @p nargs.
 * @param ret_val Optional pointer receiving the function return value.
 * @return `0` on success, `-1` on error.
 */
int svpp_dpi_invoke_export_args(const char* name, int nargs, const int64_t* in_args,
                                int64_t* out_args, int64_t* ret_val);

/**
 * @brief Invokes a multi-argument `export "DPI-C"` SV function with 4-state vector arguments.
 * @param name Exported C symbol name.
 * @param nargs Number of arguments (`>= 0`).
 * @param vec_args Array of @p nargs pointers to `svLogicVecVal` buffers.
 * @param ret_vec Optional destination buffer for the 4-state return value.
 * @return `0` on success, `-1` on error.
 */
int svpp_dpi_invoke_export_logic(const char* name, int nargs, svLogicVecVal* const* vec_args,
                                 svLogicVecVal* ret_vec);

/**
 * @brief Invokes an `export "DPI-C"` SV task (suspending the active fiber when time-consuming).
 * @param name Exported C symbol name.
 * @param nargs Number of arguments (`>= 0`).
 * @param in_args Optional input argument array of length @p nargs.
 * @param out_args Optional output writeback array of length @p nargs.
 * @return `0` on success, `-1` on error.
 */
int svpp_dpi_invoke_export_task(const char* name, int nargs, const int64_t* in_args,
                                int64_t* out_args);

/**
 * @brief Looks up a direct callable C function pointer shim for an attached `export "DPI-C"`.
 * @param name Exported C symbol name.
 * @return Callable C function pointer, or `NULL` if not registered.
 */
void* svpp_dpi_get_export_shim(const char* name);

#ifdef __cplusplus
}
#endif

#endif /* SVPP_DPI_SVDPI_H */

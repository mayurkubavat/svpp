/*
 * IEEE 1800-2023 Annex K / Annex M VPI C header subset shipped with svrun-vpi.
 */

#ifndef INCLUDED_VPI_USER_H
#define INCLUDED_VPI_USER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int32_t  PLI_INT32;
typedef uint32_t PLI_UINT32;
typedef int64_t  PLI_INT64;
typedef uint64_t PLI_UINT64;
typedef int16_t  PLI_INT16;
typedef uint16_t PLI_UINT16;
typedef char     PLI_BYTE8;
typedef uint8_t  PLI_UBYTE8;

typedef PLI_UINT32 *vpiHandle;

/* Object types (IEEE 1800-2023 Annex K & Annex M) */
#define vpiConstant      7
#define vpiIntegerVar   25
#define vpiIterator     27
#define vpiMemory       29
#define vpiMemoryWord   30
#define vpiModule       32
#define vpiNet          36
#define vpiNetBit       37
#define vpiParameter    41
#define vpiPort         44
#define vpiPortBit      45
#define vpiRealVar      47
#define vpiReg          48
#define vpiRegBit       49
#define vpiCallback    107
#define vpiNetArray    114
#define vpiRange       115
#define vpiRegArray    116
#define vpiPackage     600
#define vpiInterface   601
#define vpiIntVar      612
#define vpiStringVar   616
#define vpiBitVar      620
#define vpiLogicVar    vpiReg
#define vpiArrayVar    vpiRegArray

/* Relationships */
#define vpiLeftRange      79
#define vpiParent         81
#define vpiRightRange     83
#define vpiScope          84
#define vpiBit            90
#define vpiInternalScope  92
#define vpiVariables     100
#define vpiPorts         125
#define vpiInstance      745

/* Properties */
#define vpiUndefined     -1
#define vpiType           1
#define vpiName           2
#define vpiFullName       3
#define vpiSize           4
#define vpiFile           5
#define vpiLineNo         6
#define vpiTopModule      7
#define vpiDefName        9
#define vpiTimeUnit      11
#define vpiTimePrecision 12
#define vpiDefFile       15
#define vpiDefLineNo     16
#define vpiScalar        17
#define vpiVector        18
#define vpiDirection     20
#define vpiInput          1
#define vpiOutput         2
#define vpiInout          3
#define vpiMixedIO        4
#define vpiNoDirection    5
#define vpiSigned        65

/* Control constants */
#define vpiStop          66
#define vpiFinish        67
#define vpiReset         68

/* Time */
#ifndef VPI_TIME
#define VPI_TIME
typedef struct t_vpi_time {
    PLI_INT32  type;
    PLI_UINT32 high, low;
    double     real;
} s_vpi_time, *p_vpi_time;

#define vpiScaledRealTime 1
#define vpiSimTime        2
#define vpiSuppressTime   3
#endif

/* Vector value */
#ifndef VPI_VECVAL
#define VPI_VECVAL
typedef struct t_vpi_vecval {
    PLI_UINT32 aval, bval;
} s_vpi_vecval, *p_vpi_vecval;
#endif

typedef struct t_vpi_strengthval {
    PLI_INT32 logic;
    PLI_INT32 s0, s1;
} s_vpi_strengthval, *p_vpi_strengthval;

typedef struct t_vpi_value {
    PLI_INT32 format;
    union {
        PLI_BYTE8                *str;
        PLI_INT32                 scalar;
        PLI_INT32                 integer;
        double                    real;
        struct t_vpi_time        *time;
        struct t_vpi_vecval      *vector;
        struct t_vpi_strengthval *strength;
        PLI_BYTE8                *misc;
    } value;
} s_vpi_value, *p_vpi_value;

/* Value formats */
#define vpiBinStrVal     1
#define vpiOctStrVal     2
#define vpiDecStrVal     3
#define vpiHexStrVal     4
#define vpiScalarVal     5
#define vpiIntVal        6
#define vpiRealVal       7
#define vpiStringVal     8
#define vpiVectorVal     9
#define vpiStrengthVal  10
#define vpiTimeVal      11
#define vpiObjTypeVal   12
#define vpiSuppressVal  13

/* Put value flags */
#define vpiNoDelay            1
#define vpiInertialDelay      2
#define vpiTransportDelay     3
#define vpiPureTransportDelay 4
#define vpiForceFlag          5
#define vpiReleaseFlag        6
#define vpiCancelEvent        7
#define vpiReturnEvent   0x1000

/* Scalars */
#define vpi0 0
#define vpi1 1
#define vpiZ 2
#define vpiX 3

/* Vlog info & errors */
typedef struct t_vpi_vlog_info {
    PLI_INT32   argc;
    PLI_BYTE8 **argv;
    PLI_BYTE8  *product;
    PLI_BYTE8  *version;
} s_vpi_vlog_info, *p_vpi_vlog_info;

typedef struct t_vpi_error_info {
    PLI_INT32  state;
    PLI_INT32  level;
    PLI_BYTE8 *message;
    PLI_BYTE8 *product;
    PLI_BYTE8 *code;
    PLI_BYTE8 *file;
    PLI_INT32  line;
} s_vpi_error_info, *p_vpi_error_info;

#define vpiCompile 1
#define vpiPLI     2
#define vpiRun     3

#define vpiNotice   1
#define vpiWarning  2
#define vpiError    3
#define vpiSystem   4
#define vpiInternal 5

/* Callbacks */
typedef struct t_cb_data {
    PLI_INT32    reason;
    PLI_INT32  (*cb_rtn)(struct t_cb_data *);
    vpiHandle    obj;
    p_vpi_time   time;
    p_vpi_value  value;
    PLI_INT32    index;
    PLI_BYTE8   *user_data;
} s_cb_data, *p_cb_data;

#define cbValueChange        1
#define cbAtStartOfSimTime   5
#define cbReadWriteSynch     6
#define cbReadOnlySynch      7
#define cbNextSimTime        8
#define cbAfterDelay         9
#define cbStartOfSimulation 11
#define cbEndOfSimulation   12

/* VPI functions */
vpiHandle  vpi_register_cb(p_cb_data cb_data_p);
PLI_INT32  vpi_remove_cb(vpiHandle cb_obj);
vpiHandle  vpi_handle_by_name(PLI_BYTE8 *name, vpiHandle scope);
vpiHandle  vpi_handle_by_index(vpiHandle object, PLI_INT32 indx);
vpiHandle  vpi_handle(PLI_INT32 type, vpiHandle refHandle);
vpiHandle  vpi_iterate(PLI_INT32 type, vpiHandle refHandle);
vpiHandle  vpi_scan(vpiHandle iterator);
PLI_INT32  vpi_free_object(vpiHandle object);
PLI_INT32  vpi_release_handle(vpiHandle object);
PLI_INT32  vpi_get(PLI_INT32 property, vpiHandle object);
PLI_INT64  vpi_get64(PLI_INT32 property, vpiHandle object);
PLI_BYTE8 *vpi_get_str(PLI_INT32 property, vpiHandle object);
void       vpi_get_value(vpiHandle expr, p_vpi_value value_p);
vpiHandle  vpi_put_value(vpiHandle object, p_vpi_value value_p, p_vpi_time time_p, PLI_INT32 flags);
void       vpi_get_time(vpiHandle object, p_vpi_time time_p);
PLI_INT32  vpi_control(PLI_INT32 operation, ...);
PLI_INT32  vpi_get_vlog_info(p_vpi_vlog_info vlog_info_p);
PLI_INT32  vpi_chk_error(p_vpi_error_info error_info_p);
PLI_INT32  vpi_printf(const char *format, ...);
PLI_INT32  vpi_mcd_printf(PLI_UINT32 mcd, const char *format, ...);

#ifdef __cplusplus
}
#endif

#endif /* INCLUDED_VPI_USER_H */

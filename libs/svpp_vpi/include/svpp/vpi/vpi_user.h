/* =============================================================================
 * svpp/vpi/vpi_user.h — IEEE 1800-2023 Annex K Standard VPI C ABI Header
 * ============================================================================= */
#ifndef SVPP_VPI_VPI_USER_H
#define SVPP_VPI_VPI_USER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int32_t PLI_INT32;
typedef uint32_t PLI_UINT32;
typedef int64_t PLI_INT64;
typedef char PLI_BYTE8;
typedef void* vpiHandle;

/* Object types (IEEE 1800-2023 Annex K) */
#define vpiConstant 7
#define vpiFunction 20
#define vpiIntegerVar 25
#define vpiIterator 27
#define vpiMemory 29
#define vpiMemoryWord 30
#define vpiModPath 31
#define vpiModule 32
#define vpiNamedBegin 33
#define vpiNamedEvent 34
#define vpiNamedFork 35
#define vpiNet 36
#define vpiNetBit 37
#define vpiParameter 41
#define vpiPartSelect 42
#define vpiPathTerm 43
#define vpiPort 44
#define vpiPortBit 45
#define vpiPrimitive 46
#define vpiRealVar 47
#define vpiReg 48
#define vpiRegBit 49
#define vpiTask 59
#define vpiTchk 60
#define vpiTchkTerm 61
#define vpiTimeVar 63
#define vpiIndex 78
#define vpiLeftRange 79
#define vpiParent 81
#define vpiRightRange 83
#define vpiScope 84
#define vpiBit 90
#define vpiInternalScope 92
#define vpiVariables 100
#define vpiCallback 107
#define vpiNetArray 114
#define vpiRange 115
#define vpiRegArray 116
#define vpiGenScopeArray 133
#define vpiGenScope 134
#define vpiInterface 601
#define vpiStringVar 616
#define vpiEnumVar 617
#define vpiStructVar 618
#define vpiArrayVar 622
#define vpiPackedArrayVar 623
#define vpiPacked 630
#define vpiEnumNet 680
#define vpiStructNet 683
#define vpiArrayNet 692
#define vpiPackedArrayNet 693
#define vpiMember 742
#define vpiInstance 745

/* Properties */
#define vpiUndefined (-1)
#define vpiType 1
#define vpiName 2
#define vpiFullName 3
#define vpiSize 4
#define vpiFile 5
#define vpiLineNo 6
#define vpiTopModule 7
#define vpiDefName 9
#define vpiTimeUnit 11
#define vpiTimePrecision 12
#define vpiScalar 17
#define vpiVector 18
#define vpiDirection 20
#define vpiInput 1
#define vpiOutput 2
#define vpiInout 3
#define vpiMixedIO 4
#define vpiNoDirection 5
#define vpiNetType 22
#define vpiArray 28
#define vpiConstType 40
#define vpiDecConst 1
#define vpiRealConst 2
#define vpiBinaryConst 3
#define vpiOctConst 4
#define vpiHexConst 5
#define vpiStringConst 6
#define vpiAutomatic 50
#define vpiSigned 65
#define vpiLocalParam 70

/* Timing check types & properties (IEEE 1800-2023 Annex K) */
#define vpiTchkType 44
#define vpiSetup 1
#define vpiHold 2
#define vpiPeriod 3
#define vpiWidth 4
#define vpiSkew 5
#define vpiRecovery 6
#define vpiNoChange 7
#define vpiSetupHold 8
#define vpiFullskew 9
#define vpiRecrem 10
#define vpiRemoval 11
#define vpiTimeskew 12

/* Drive & charge strength bitmasks (IEEE 1800-2023 Annex K) */
#define vpiSupplyDrive 0x80
#define vpiStrongDrive 0x40
#define vpiPullDrive 0x20
#define vpiWeakDrive 0x08
#define vpiLargeCharge 0x10
#define vpiMediumCharge 0x04
#define vpiSmallCharge 0x02
#define vpiHiZ 0x01

/* Value formats */
#define vpiBinStrVal 1
#define vpiOctStrVal 2
#define vpiDecStrVal 3
#define vpiHexStrVal 4
#define vpiScalarVal 5
#define vpiIntVal 6
#define vpiRealVal 7
#define vpiStringVal 8
#define vpiVectorVal 9
#define vpiStrengthVal 10
#define vpiTimeVal 11
#define vpiObjTypeVal 12
#define vpiSuppressVal 13

/* Scalar values */
#define vpi0 0
#define vpi1 1
#define vpiZ 2
#define vpiX 3
#define vpiH 4
#define vpiL 5
#define vpiDontCare 6

/* Put value flags */
#define vpiNoDelay 1
#define vpiInertialDelay 2
#define vpiTransportDelay 3
#define vpiPureTransportDelay 4
#define vpiForceFlag 5
#define vpiReleaseFlag 6
#define vpiReturnEvent 0x1000

/* Time types */
#define vpiScaledRealTime 1
#define vpiSimTime 2
#define vpiSuppressTime 3

/* Callback reasons */
#define cbValueChange 1
#define cbStmt 2
#define cbForce 3
#define cbRelease 4
#define cbAtStartOfSimTime 5
#define cbReadWriteSynch 6
#define cbReadOnlySynch 7
#define cbNextSimTime 8
#define cbAfterDelay 9
#define cbEndOfCompile 10
#define cbStartOfSimulation 11
#define cbEndOfSimulation 12
#define cbError 13
#define cbNBASynch 30
#define cbAtEndOfSimTime 31

/* Control operations */
#define vpiStop 66
#define vpiFinish 67
#define vpiReset 68

/* Error levels */
#define vpiNotice 1
#define vpiWarning 2
#define vpiError 3
#define vpiSystem 4
#define vpiInternal 5

typedef struct t_vpi_time {
  PLI_INT32 type;
  PLI_UINT32 high;
  PLI_UINT32 low;
  double real;
} s_vpi_time, *p_vpi_time;

typedef struct t_vpi_delay {
  struct t_vpi_time* da;  /* pointer to user-allocated array of s_vpi_time */
  PLI_INT32 no_of_delays; /* number of delays */
  PLI_INT32 time_type;    /* [vpiScaledRealTime, vpiSimTime] */
  PLI_INT32 mtm_flag;     /* true for min:typ:max values */
  PLI_INT32 append_flag;  /* true for append */
  PLI_INT32 pulsere_flag; /* true for pulsere values */
} s_vpi_delay, *p_vpi_delay;

typedef struct t_vpi_vecval_vpi {
  PLI_UINT32 aval;
  PLI_UINT32 bval;
} s_vpi_vecval_vpi, *p_vpi_vecval_vpi;

typedef struct t_vpi_strengthval {
  PLI_INT32 logic;
  PLI_INT32 s0;
  PLI_INT32 s1;
} s_vpi_strengthval, *p_vpi_strengthval;

typedef struct t_vpi_value {
  PLI_INT32 format;
  union {
    PLI_BYTE8* str;
    PLI_INT32 scalar;
    PLI_INT32 integer;
    double real;
    p_vpi_time time;
    p_vpi_vecval_vpi vector;
    p_vpi_strengthval strength;
    PLI_BYTE8* misc;
  } value;
} s_vpi_value, *p_vpi_value;

typedef struct t_cb_data {
  PLI_INT32 reason;
  PLI_INT32 (*cb_rtn)(struct t_cb_data*);
  vpiHandle obj;
  p_vpi_time time;
  p_vpi_value value;
  PLI_INT32 index;
  PLI_BYTE8* user_data;
} s_cb_data, *p_cb_data;

typedef struct t_vpi_vlog_info {
  PLI_INT32 argc;
  PLI_BYTE8** argv;
  PLI_BYTE8* product;
  PLI_BYTE8* version;
} s_vpi_vlog_info, *p_vpi_vlog_info;

typedef struct t_vpi_error_info {
  PLI_INT32 state;
  PLI_INT32 level;
  PLI_BYTE8* message;
  PLI_BYTE8* product;
  PLI_BYTE8* code;
  PLI_BYTE8* file;
  PLI_INT32 line;
} s_vpi_error_info, *p_vpi_error_info;

vpiHandle vpi_handle(PLI_INT32 type, vpiHandle refHandle);
vpiHandle vpi_handle_by_index(vpiHandle object, PLI_INT32 indx);
vpiHandle vpi_handle_by_name(const PLI_BYTE8* name, vpiHandle scope);
vpiHandle vpi_iterate(PLI_INT32 type, vpiHandle refHandle);
vpiHandle vpi_scan(vpiHandle iterator);
PLI_INT32 vpi_get(PLI_INT32 property, vpiHandle object);
PLI_BYTE8* vpi_get_str(PLI_INT32 property, vpiHandle object);
void vpi_get_value(vpiHandle expr, p_vpi_value value_p);
vpiHandle vpi_put_value(vpiHandle object, p_vpi_value value_p, p_vpi_time time_p, PLI_INT32 flags);
void vpi_get_delays(vpiHandle object, p_vpi_delay delay_p);
void vpi_put_delays(vpiHandle object, p_vpi_delay delay_p);
void vpi_get_time(vpiHandle object, p_vpi_time time_p);
vpiHandle vpi_register_cb(p_cb_data cb_data_p);
PLI_INT32 vpi_remove_cb(vpiHandle cb_obj);
PLI_INT32 vpi_control(PLI_INT32 operation, ...);
PLI_INT32 vpi_free_object(vpiHandle object);
PLI_INT32 vpi_release_handle(vpiHandle object);
PLI_INT32 vpi_get_vlog_info(p_vpi_vlog_info vlog_info_p);
PLI_INT32 vpi_chk_error(p_vpi_error_info error_info_p);
PLI_INT32 vpi_printf(const PLI_BYTE8* format, ...);

#ifdef __cplusplus
}
#endif

#endif /* SVPP_VPI_VPI_USER_H */

/* =============================================================================
 * svl/vpi/vpi_user.h — IEEE 1800-2023 Annex K Standard VPI C ABI Header
 * ============================================================================= */
#ifndef SVL_VPI_VPI_USER_H
#define SVL_VPI_VPI_USER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int32_t PLI_INT32;
typedef uint32_t PLI_UINT32;
typedef char PLI_BYTE8;
typedef void* vpiHandle;

/* Object types (IEEE 1800-2023 Annex K) */
#define vpiModule 32
#define vpiNet 36
#define vpiPort 44
#define vpiReg 48

/* Properties */
#define vpiType 1
#define vpiName 2
#define vpiFullName 3
#define vpiSize 4

/* Value formats */
#define vpiBinStrVal 1
#define vpiIntVal 6
#define vpiVectorVal 9

/* Put value flags */
#define vpiNoDelay 1
#define vpiInertialDelay 2
#define vpiForceFlag 5
#define vpiReleaseFlag 6

/* Time types */
#define vpiSimTime 2

/* Callback reasons */
#define cbValueChange 1
#define cbReadWriteSynch 6
#define cbReadOnlySynch 7
#define cbAfterDelay 9
#define cbStartOfSimulation 11
#define cbEndOfSimulation 12

/* Control operations */
#define vpiStop 66
#define vpiFinish 67

typedef struct t_vpi_time {
  PLI_INT32 type;
  PLI_UINT32 high;
  PLI_UINT32 low;
  double real;
} s_vpi_time, *p_vpi_time;

typedef struct t_vpi_vecval_vpi {
  PLI_UINT32 aval;
  PLI_UINT32 bval;
} s_vpi_vecval_vpi, *p_vpi_vecval_vpi;

typedef struct t_vpi_value {
  PLI_INT32 format;
  union {
    PLI_BYTE8* str;
    PLI_INT32 scalar;
    PLI_INT32 integer;
    double real;
    p_vpi_time time;
    p_vpi_vecval_vpi vector;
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

vpiHandle vpi_handle_by_name(const PLI_BYTE8* name, vpiHandle scope);
vpiHandle vpi_iterate(PLI_INT32 type, vpiHandle refHandle);
vpiHandle vpi_scan(vpiHandle iterator);
PLI_INT32 vpi_get(PLI_INT32 property, vpiHandle object);
PLI_BYTE8* vpi_get_str(PLI_INT32 property, vpiHandle object);
void vpi_get_value(vpiHandle expr, p_vpi_value value_p);
vpiHandle vpi_put_value(vpiHandle object, p_vpi_value value_p, p_vpi_time time_p, PLI_INT32 flags);
void vpi_get_time(vpiHandle object, p_vpi_time time_p);
vpiHandle vpi_register_cb(p_cb_data cb_data_p);
PLI_INT32 vpi_remove_cb(vpiHandle cb_obj);
PLI_INT32 vpi_control(PLI_INT32 operation, ...);
PLI_INT32 vpi_free_object(vpiHandle object);
PLI_INT32 vpi_get_vlog_info(p_vpi_vlog_info vlog_info_p);
PLI_INT32 vpi_printf(const PLI_BYTE8* format, ...);

#ifdef __cplusplus
}
#endif

#endif /* SVL_VPI_VPI_USER_H */

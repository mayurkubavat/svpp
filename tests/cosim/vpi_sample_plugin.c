/* Real compiled-C VPI plugin fixture for Milestone C5 tests. */
#include "svpp/vpi/vpi_user.h"

#include <string.h>

static int g_value_changes = 0;

static PLI_INT32 on_cnt_change(p_cb_data cb) {
  ++g_value_changes;
  vpi_printf("VPI_CHG t=%u val=%s\n", cb->time->low, cb->value->value.str);
  return 0;
}

static PLI_INT32 on_start_of_sim(p_cb_data cb) {
  (void)cb;
  vpiHandle cnt = vpi_handle_by_name("top.cnt", NULL);
  if (cnt != NULL) {
    s_cb_data vc;
    memset(&vc, 0, sizeof(vc));
    vc.reason = cbValueChange;
    vc.cb_rtn = on_cnt_change;
    vc.obj = cnt;
    vpi_register_cb(&vc);
    vpi_printf("VPI_START name=%s size=%d\n", vpi_get_str(vpiFullName, cnt), vpi_get(vpiSize, cnt));
  }
  return 0;
}

static PLI_INT32 on_end_of_sim(p_cb_data cb) {
  (void)cb;
  vpiHandle cnt = vpi_handle_by_name("top.cnt", NULL);
  s_vpi_value val;
  memset(&val, 0, sizeof(val));
  val.format = vpiIntVal;
  if (cnt != NULL) {
    vpi_get_value(cnt, &val);
  }
  vpi_printf("VPI_END changes=%d final=%d\n", g_value_changes, val.value.integer);
  return 0;
}

static void register_plugin(void) {
  s_cb_data s;
  memset(&s, 0, sizeof(s));
  s.reason = cbStartOfSimulation;
  s.cb_rtn = on_start_of_sim;
  vpi_register_cb(&s);

  s_cb_data e;
  memset(&e, 0, sizeof(e));
  e.reason = cbEndOfSimulation;
  e.cb_rtn = on_end_of_sim;
  vpi_register_cb(&e);
}

void (*vlog_startup_routines[])(void) = {register_plugin, NULL};

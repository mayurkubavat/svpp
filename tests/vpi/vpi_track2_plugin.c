/* Compiled-C VPI plugin fixture for IEEE 1800-2023 §36-§38 Track 2 tests. */
#include <stdio.h>
#include <string.h>

#include "svpp/vpi/vpi_user.h"

static int g_val_changes = 0;
static int g_rw_fired = 0;
static int g_ro_fired = 0;
static int g_ro_put_rejected = 0;
static int g_force_cb_seen = 0;
static int g_release_cb_seen = 0;
static int g_assert_sys_start = 0;
static int g_assert_sys_end = 0;

static PLI_INT32 on_assert_sys_start(PLI_INT32 reason, p_vpi_time cb_time, vpiHandle assertion,
                                     p_vpi_attempt_info info, PLI_BYTE8* user_data) {
  (void)cb_time;
  (void)assertion;
  (void)info;
  (void)user_data;
  if (reason == cbAssertionSysStart) {
    ++g_assert_sys_start;
  }
  return 0;
}

static PLI_INT32 on_assert_sys_end(PLI_INT32 reason, p_vpi_time cb_time, vpiHandle assertion,
                                   p_vpi_attempt_info info, PLI_BYTE8* user_data) {
  (void)cb_time;
  (void)assertion;
  (void)info;
  (void)user_data;
  if (reason == cbAssertionSysEnd) {
    ++g_assert_sys_end;
  }
  return 0;
}

static PLI_INT32 on_val_change(p_cb_data cb) {
  ++g_val_changes;
  vpi_printf("VC t=%u val=%s\n", cb->time->low,
             (cb->value != NULL && cb->value->value.str != NULL) ? cb->value->value.str : "?");
  return 0;
}

static PLI_INT32 on_force_cb(p_cb_data cb) {
  (void)cb;
  ++g_force_cb_seen;
  return 0;
}

static PLI_INT32 on_release_cb(p_cb_data cb) {
  (void)cb;
  ++g_release_cb_seen;
  return 0;
}

/* Fired in ReadOnlySynch at t=10 AFTER ReadWriteSynch write settled combinational fanout! */
static PLI_INT32 on_ro_synch_t10(p_cb_data cb) {
  ++g_ro_fired;
  vpiHandle y_h = vpi_handle_by_name("top.u_sub.y", NULL);
  s_vpi_value v;
  memset(&v, 0, sizeof(v));
  v.format = vpiHexStrVal;
  vpi_get_value(y_h, &v);
  vpi_printf("RO t=%u order=%d y_hex=%s\n", cb->time->low, g_rw_fired, v.value.str);

  /* Attempting vpi_put_value inside cbReadOnlySynch MUST fail and set vpi_chk_error! */
  s_vpi_value bad;
  memset(&bad, 0, sizeof(bad));
  bad.format = vpiIntVal;
  bad.value.integer = 99;
  vpiHandle a_h = vpi_handle_by_name("top.a", NULL);
  vpiHandle res = vpi_put_value(a_h, &bad, NULL, vpiNoDelay);
  s_vpi_error_info err;
  PLI_INT32 lvl = vpi_chk_error(&err);
  if (res == NULL && lvl == vpiError) {
    g_ro_put_rejected = 1;
  }
  return 0;
}

/* Fired in ReadWriteSynch at t=10 BEFORE ReadOnlySynch! Writes top.a -> wakes u_sub.y! */
static PLI_INT32 on_rw_synch_t10(p_cb_data cb) {
  ++g_rw_fired;
  vpiHandle a_h = vpi_handle_by_name("top.a", NULL);
  s_vpi_value v;
  memset(&v, 0, sizeof(v));
  v.format = vpiIntVal;
  v.value.integer = 0x2A;
  vpi_put_value(a_h, &v, NULL, vpiNoDelay);
  vpi_printf("RW t=%u ro_yet=%d\n", cb->time->low, g_ro_fired);
  return 0;
}

/* Fired at t=20 via cbAfterDelay: tests vpiForceFlag overriding continuous assign `y = a + 1`. */
static PLI_INT32 on_delay_t20_force(p_cb_data cb) {
  (void)cb;
  vpiHandle y_h = vpi_handle_by_name("top.u_sub.y", NULL);
  s_vpi_value fv;
  memset(&fv, 0, sizeof(fv));
  fv.format = vpiHexStrVal;
  fv.value.str = (PLI_BYTE8*)"f0";
  vpi_put_value(y_h, &fv, NULL, vpiForceFlag);

  /* Read back using bin, hex, int, and vector formats! */
  s_vpi_value vb, vh, vi, vv;
  memset(&vb, 0, sizeof(vb));
  memset(&vh, 0, sizeof(vh));
  memset(&vi, 0, sizeof(vi));
  memset(&vv, 0, sizeof(vv));
  vb.format = vpiBinStrVal;
  vh.format = vpiHexStrVal;
  vi.format = vpiIntVal;
  vv.format = vpiVectorVal;
  vpi_get_value(y_h, &vb);
  vpi_get_value(y_h, &vh);
  vpi_get_value(y_h, &vi);
  vpi_get_value(y_h, &vv);
  vpi_printf("FORCE bin=%s hex=%s int=%d aval=%u bval=%u\n", vb.value.str, vh.value.str,
             vi.value.integer, vv.value.vector[0].aval, vv.value.vector[0].bval);
  return 0;
}

/* Fired at t=25: releases force on u_sub.y so continuous assign `y = a + 1` resurfaces! */
static PLI_INT32 on_delay_t25_release(p_cb_data cb) {
  (void)cb;
  vpiHandle y_h = vpi_handle_by_name("top.u_sub.y", NULL);
  vpi_put_value(y_h, NULL, NULL, vpiReleaseFlag);

  s_vpi_value vi;
  memset(&vi, 0, sizeof(vi));
  vi.format = vpiIntVal;
  vpi_get_value(y_h, &vi);
  vpi_printf("RELEASE y_int=%d\n", vi.value.integer);

  /* Test vpiInertialDelay pulse cancellation: schedule 0x55 at +6 (t=31), then cancel at +2! */
  vpiHandle sig_in = vpi_handle_by_name("top.inert_sig", NULL);
  s_vpi_value iv1;
  memset(&iv1, 0, sizeof(iv1));
  iv1.format = vpiIntVal;
  iv1.value.integer = 0x55;
  s_vpi_time t6;
  memset(&t6, 0, sizeof(t6));
  t6.type = vpiSimTime;
  t6.low = 6;
  vpi_put_value(sig_in, &iv1, &t6, vpiInertialDelay);
  return 0;
}

/* Fired at t=27: overwrites pending inertial write on top.inert_sig with 0x77 at +6 (t=33). */
static PLI_INT32 on_delay_t27_cancel_inertial(p_cb_data cb) {
  (void)cb;
  vpiHandle sig_in = vpi_handle_by_name("top.inert_sig", NULL);
  s_vpi_value iv2;
  memset(&iv2, 0, sizeof(iv2));
  iv2.format = vpiIntVal;
  iv2.value.integer = 0x77;
  s_vpi_time t6;
  memset(&t6, 0, sizeof(t6));
  t6.type = vpiSimTime;
  t6.low = 6;
  vpi_put_value(sig_in, &iv2, &t6, vpiInertialDelay);
  return 0;
}

static PLI_INT32 on_start(p_cb_data cb) {
  (void)cb;
  /* 1. Full vpi_iterate / vpi_scan hierarchy walk. */
  int top_cnt = 0;
  int sub_cnt = 0;
  int net_cnt = 0;
  int reg_cnt = 0;
  int port_in_cnt = 0;
  int port_out_cnt = 0;
  int param_cnt = 0;
  int width_param_val = -1;

  vpiHandle top_it = vpi_iterate(vpiModule, NULL);
  vpiHandle top_h = NULL;
  while (top_it != NULL) {
    vpiHandle m = vpi_scan(top_it);
    if (m == NULL) {
      break;
    }
    ++top_cnt;
    top_h = m;
  }

  if (top_h != NULL) {
    vpiHandle sub_it = vpi_iterate(vpiInternalScope, top_h);
    vpiHandle sub_h = NULL;
    while (sub_it != NULL) {
      vpiHandle s = vpi_scan(sub_it);
      if (s == NULL) {
        break;
      }
      ++sub_cnt;
      sub_h = s;
    }

    if (sub_h != NULL) {
      vpiHandle net_it = vpi_iterate(vpiNet, sub_h);
      while (net_it != NULL && vpi_scan(net_it) != NULL) {
        ++net_cnt;
      }
      vpiHandle reg_it = vpi_iterate(vpiReg, sub_h);
      while (reg_it != NULL && vpi_scan(reg_it) != NULL) {
        ++reg_cnt;
      }
      vpiHandle port_it = vpi_iterate(vpiPort, sub_h);
      while (port_it != NULL) {
        vpiHandle p = vpi_scan(port_it);
        if (p == NULL) {
          break;
        }
        PLI_INT32 dir = vpi_get(vpiDirection, p);
        if (dir == vpiInput) {
          ++port_in_cnt;
        } else if (dir == vpiOutput) {
          ++port_out_cnt;
        }
      }
      vpiHandle par_it = vpi_iterate(vpiParameter, sub_h);
      while (par_it != NULL) {
        vpiHandle pr = vpi_scan(par_it);
        if (pr == NULL) {
          break;
        }
        ++param_cnt;
        if (strcmp(vpi_get_str(vpiName, pr), "W") == 0) {
          s_vpi_value pv;
          memset(&pv, 0, sizeof(pv));
          pv.format = vpiIntVal;
          vpi_get_value(pr, &pv);
          width_param_val = pv.value.integer;
        }
      }
    }
  }

  vpi_printf("WALK top=%d sub=%d nets=%d regs=%d pin=%d pout=%d params=%d W=%d\n", top_cnt, sub_cnt,
             net_cnt, reg_cnt, port_in_cnt, port_out_cnt, param_cnt, width_param_val);

  /* Register cbValueChange on top.inert_sig, cbForce/cbRelease on top.u_sub.y. */
  vpiHandle inert_h = vpi_handle_by_name("top.inert_sig", NULL);
  if (inert_h != NULL) {
    s_cb_data vc;
    memset(&vc, 0, sizeof(vc));
    vc.reason = cbValueChange;
    vc.cb_rtn = on_val_change;
    vc.obj = inert_h;
    s_vpi_value vfmt;
    memset(&vfmt, 0, sizeof(vfmt));
    vfmt.format = vpiHexStrVal;
    vc.value = &vfmt;
    vpi_register_cb(&vc);
  }
  vpiHandle y_h = vpi_handle_by_name("top.u_sub.y", NULL);
  if (y_h != NULL) {
    s_cb_data fc, rc;
    memset(&fc, 0, sizeof(fc));
    memset(&rc, 0, sizeof(rc));
    fc.reason = cbForce;
    fc.cb_rtn = on_force_cb;
    fc.obj = y_h;
    vpi_register_cb(&fc);
    rc.reason = cbRelease;
    rc.cb_rtn = on_release_cb;
    rc.obj = y_h;
    vpi_register_cb(&rc);
  }

  /* Schedule ReadWriteSynch & ReadOnlySynch at t=10 (register RO first to prove region ordering!). */
  s_vpi_time t10;
  memset(&t10, 0, sizeof(t10));
  t10.type = vpiSimTime;
  t10.low = 10;

  s_cb_data ro;
  memset(&ro, 0, sizeof(ro));
  ro.reason = cbReadOnlySynch;
  ro.cb_rtn = on_ro_synch_t10;
  ro.time = &t10;
  vpi_register_cb(&ro);

  s_cb_data rw;
  memset(&rw, 0, sizeof(rw));
  rw.reason = cbReadWriteSynch;
  rw.cb_rtn = on_rw_synch_t10;
  rw.time = &t10;
  vpi_register_cb(&rw);

  /* Schedule cbAfterDelay callbacks at t=20, t=25, t=27. */
  s_vpi_time t20 = {vpiSimTime, 0, 20, 0.0};
  s_cb_data d20;
  memset(&d20, 0, sizeof(d20));
  d20.reason = cbAfterDelay;
  d20.cb_rtn = on_delay_t20_force;
  d20.time = &t20;
  vpi_register_cb(&d20);

  s_vpi_time t25 = {vpiSimTime, 0, 25, 0.0};
  s_cb_data d25;
  memset(&d25, 0, sizeof(d25));
  d25.reason = cbAfterDelay;
  d25.cb_rtn = on_delay_t25_release;
  d25.time = &t25;
  vpi_register_cb(&d25);

  s_vpi_time t27 = {vpiSimTime, 0, 27, 0.0};
  s_cb_data d27;
  memset(&d27, 0, sizeof(d27));
  d27.reason = cbAfterDelay;
  d27.cb_rtn = on_delay_t27_cancel_inertial;
  d27.time = &t27;
  vpi_register_cb(&d27);

  return 0;
}

static PLI_INT32 on_end(p_cb_data cb) {
  (void)cb;
  vpi_printf("END vc=%d ro_rej=%d fcb=%d rcb=%d asys_s=%d asys_e=%d\n", g_val_changes,
             g_ro_put_rejected, g_force_cb_seen, g_release_cb_seen, g_assert_sys_start,
             g_assert_sys_end);
  return 0;
}

static void register_vpi_track2(void) {
  s_cb_data s, e;
  memset(&s, 0, sizeof(s));
  memset(&e, 0, sizeof(e));
  s.reason = cbStartOfSimulation;
  s.cb_rtn = on_start;
  vpi_register_cb(&s);
  e.reason = cbEndOfSimulation;
  e.cb_rtn = on_end;
  vpi_register_cb(&e);
  vpi_register_assertion_cb(NULL, cbAssertionSysStart, on_assert_sys_start, NULL);
  vpi_register_assertion_cb(NULL, cbAssertionSysEnd, on_assert_sys_end, NULL);
}

void (*vlog_startup_routines[])(void) = {register_vpi_track2, NULL};

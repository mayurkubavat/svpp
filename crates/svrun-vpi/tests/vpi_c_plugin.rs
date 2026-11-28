//! End-to-end compiled-C IEEE 1800-2023 VPI plugin integration tests for `svrun-vpi`.

#![deny(unsafe_code)]

use std::path::PathBuf;
use std::process::Command;
use std::sync::atomic::{AtomicU64, Ordering};

use svrun::{SimOptions, StopReason};
use svrun_vpi::{simulate_with_vpi, vpi_include_dir, VpiRunConfig};

static TEST_SEQ: AtomicU64 = AtomicU64::new(1);

struct TempVpiLib {
    dir: PathBuf,
    lib_path: PathBuf,
}

impl Drop for TempVpiLib {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.dir);
    }
}

fn compile_c_vpi_plugin(name: &str, c_src: &str) -> Result<TempVpiLib, String> {
    let seq = TEST_SEQ.fetch_add(1, Ordering::Relaxed);
    let pid = std::process::id();
    let dir = std::env::temp_dir().join(format!("svrun_vpi_test_{name}_{pid}_{seq}"));
    std::fs::create_dir_all(&dir).map_err(|e| format!("mkdir failed: {e}"))?;

    let c_path = dir.join(format!("{name}.c"));
    let ext = if cfg!(target_os = "macos") {
        "dylib"
    } else {
        "so"
    };
    let lib_path = dir.join(format!("lib{name}.{ext}"));
    std::fs::write(&c_path, c_src).map_err(|e| format!("write c failed: {e}"))?;

    let include_dir = vpi_include_dir();
    let compiler = std::env::var("CC").unwrap_or_else(|_| "clang".to_string());
    let mut cmd = Command::new(&compiler);
    cmd.arg("-shared")
        .arg("-fPIC")
        .arg("-std=c11")
        .arg("-Wall")
        .arg("-Wextra")
        .arg("-Werror")
        .arg("-I")
        .arg(&include_dir)
        .arg(&c_path)
        .arg("-o")
        .arg(&lib_path);

    if cfg!(target_os = "macos") {
        cmd.arg("-undefined").arg("dynamic_lookup");
    }

    let output = cmd
        .output()
        .map_err(|e| format!("failed to run compiler '{compiler}': {e}"))?;
    if !output.status.success() {
        return Err(format!(
            "clang failed for {name}:\n{}",
            String::from_utf8_lossy(&output.stderr)
        ));
    }

    Ok(TempVpiLib { dir, lib_path })
}

#[test]
fn vpi_c_plugin_hierarchy_callbacks_four_state_force_release() -> Result<(), String> {
    let c_src = r#"
#include <stdio.h>
#include <string.h>
#include "vpi_user.h"

static vpiHandle g_top = NULL;
static vpiHandle g_clk = NULL;
static vpiHandle g_d = NULL;
static vpiHandle g_q = NULL;
static vpiHandle g_bus4 = NULL;
static vpiHandle g_vc_cb = NULL;
static int g_vc_count = 0;
static int g_rw_seen = 0;
static int g_ro_seen = 0;
static int g_ro_put_rejected = 0;

static PLI_INT32 on_value_change(p_cb_data data) {
    g_vc_count++;
    s_vpi_time now = { vpiSimTime, 0, 0, 0.0 };
    vpi_get_time(NULL, &now);
    vpi_printf("VC#%d t=%u q=%d\n", g_vc_count, now.low, data->value ? data->value->value.integer : -1);
    return 0;
}

static PLI_INT32 on_readonly(p_cb_data data) {
    (void)data;
    g_ro_seen++;
    s_vpi_value v;
    v.format = vpiIntVal;
    vpi_get_value(g_q, &v);
    s_vpi_time now = { vpiSimTime, 0, 0, 0.0 };
    vpi_get_time(NULL, &now);
    vpi_printf("RO t=%u q=%d\n", now.low, v.value.integer);

    /* Attempt illegal vpi_put_value during cbReadOnlySynch; must report error via vpi_chk_error. */
    s_vpi_value illegal;
    illegal.format = vpiIntVal;
    illegal.value.integer = 99;
    vpi_put_value(g_d, &illegal, NULL, vpiNoDelay);
    s_vpi_error_info err;
    if (vpi_chk_error(&err) != 0) {
        g_ro_put_rejected = 1;
    }
    return 0;
}

static PLI_INT32 on_readwrite(p_cb_data data) {
    (void)data;
    g_rw_seen++;
    /* Drive d = 0x2A via vpi_put_value inside ReadWriteSynch at t=0 */
    s_vpi_value v;
    v.format = vpiIntVal;
    v.value.integer = 42;
    vpi_put_value(g_d, &v, NULL, vpiNoDelay);

    /* Schedule cbReadOnlySynch at t=0 */
    s_vpi_time t0 = { vpiSimTime, 0, 0, 0.0 };
    s_cb_data ro = {0};
    ro.reason = cbReadOnlySynch;
    ro.cb_rtn = on_readonly;
    ro.time = &t0;
    vpi_register_cb(&ro);
    return 0;
}

static PLI_INT32 on_delay_finish(p_cb_data data) {
    (void)data;
    /* Release forced q and inspect driven value, then finish */
    vpi_put_value(g_q, NULL, NULL, vpiReleaseFlag);
    s_vpi_value vq;
    vq.format = vpiIntVal;
    vpi_get_value(g_q, &vq);

    /* Inspect 4-state bus4 using vpiVectorVal and vpiBinStrVal */
    s_vpi_value vb;
    vb.format = vpiBinStrVal;
    vpi_get_value(g_bus4, &vb);
    vpi_printf("REL q=%d bus4=%s\n", vq.value.integer, vb.value.str);

    if (g_vc_cb) {
        vpi_remove_cb(g_vc_cb);
        g_vc_cb = NULL;
    }
    vpi_control(vpiFinish);
    return 0;
}

static PLI_INT32 on_delay_force(p_cb_data data) {
    (void)data;
    /* Force q = 0x77 overriding the register */
    s_vpi_value vf;
    vf.format = vpiIntVal;
    vf.value.integer = 0x77;
    vpi_put_value(g_q, &vf, NULL, vpiForceFlag);

    s_vpi_value check;
    check.format = vpiIntVal;
    vpi_get_value(g_q, &check);
    vpi_printf("FORCE q=%d\n", check.value.integer);

    /* Write 4-state value "10xz" via s_vpi_vecval (aval/bval) */
    s_vpi_vecval vec = { 0u, 0u };
    /* bit3=1 (a=1,b=0), bit2=0 (a=0,b=0), bit1=x (a=1,b=1), bit0=z (a=0,b=1) */
    vec.aval = 0xAu; /* 1010 */
    vec.bval = 0x3u; /* 0011 */
    s_vpi_value v4;
    v4.format = vpiVectorVal;
    v4.value.vector = &vec;
    vpi_put_value(g_bus4, &v4, NULL, vpiNoDelay);

    s_vpi_time d10 = { vpiSimTime, 0, 10, 0.0 };
    s_cb_data fin = {0};
    fin.reason = cbAfterDelay;
    fin.cb_rtn = on_delay_finish;
    fin.time = &d10;
    vpi_register_cb(&fin);
    return 0;
}

static PLI_INT32 on_start_of_sim(p_cb_data data) {
    (void)data;
    s_vpi_vlog_info info = {0};
    vpi_get_vlog_info(&info);
    PLI_INT32 prec = vpi_get(vpiTimePrecision, NULL);

    /* Iterate top-level modules */
    vpiHandle mod_it = vpi_iterate(vpiModule, NULL);
    g_top = vpi_scan(mod_it);
    vpi_free_object(mod_it);

    const char *top_name = vpi_get_str(vpiFullName, g_top);
    g_clk = vpi_handle_by_name("clk", g_top);
    g_d = vpi_handle_by_name("d", g_top);
    g_q = vpi_handle_by_name("q", g_top);
    g_bus4 = vpi_handle_by_name("bus4", g_top);

    PLI_INT32 q_size = vpi_get(vpiSize, g_q);
    PLI_INT32 d_dir = vpi_get(vpiDirection, g_d);

    /* Count ports via vpi_iterate(vpiPort, g_top) */
    int port_count = 0;
    vpiHandle pit = vpi_iterate(vpiPort, g_top);
    if (pit) {
        while (vpi_scan(pit) != NULL) {
            port_count++;
        }
    }

    vpi_printf("START prod=%s prec=%d top=%s q_w=%d d_dir=%d ports=%d\n",
        info.product, prec, top_name, q_size, d_dir, port_count);

    /* Register cbValueChange on q */
    s_vpi_time vc_t = { vpiSimTime, 0, 0, 0.0 };
    s_vpi_value vc_v;
    vc_v.format = vpiIntVal;
    s_cb_data vc = {0};
    vc.reason = cbValueChange;
    vc.cb_rtn = on_value_change;
    vc.obj = g_q;
    vc.time = &vc_t;
    vc.value = &vc_v;
    g_vc_cb = vpi_register_cb(&vc);

    /* Register cbReadWriteSynch at t=0 */
    s_vpi_time t0 = { vpiSimTime, 0, 0, 0.0 };
    s_cb_data rw = {0};
    rw.reason = cbReadWriteSynch;
    rw.cb_rtn = on_readwrite;
    rw.time = &t0;
    vpi_register_cb(&rw);

    /* Register cbAfterDelay at t=15 (after first posedge at t=5 and second at t=15) */
    s_vpi_time t12 = { vpiSimTime, 0, 12, 0.0 };
    s_cb_data fcb = {0};
    fcb.reason = cbAfterDelay;
    fcb.cb_rtn = on_delay_force;
    fcb.time = &t12;
    vpi_register_cb(&fcb);

    return 0;
}

static PLI_INT32 on_end_of_sim(p_cb_data data) {
    (void)data;
    vpi_printf("END rw=%d ro=%d ro_rej=%d vc=%d\n",
        g_rw_seen, g_ro_seen, g_ro_put_rejected, g_vc_count);
    return 0;
}

static void register_my_vpi(void) {
    s_cb_data start_cb = {0};
    start_cb.reason = cbStartOfSimulation;
    start_cb.cb_rtn = on_start_of_sim;
    vpi_register_cb(&start_cb);

    s_cb_data end_cb = {0};
    end_cb.reason = cbEndOfSimulation;
    end_cb.cb_rtn = on_end_of_sim;
    vpi_register_cb(&end_cb);
}

void (*vlog_startup_routines[])(void) = {
    register_my_vpi,
    NULL
};
"#;

    let plugin = compile_c_vpi_plugin("full_vpi_test", c_src)?;

    let sv_src = r"
`timescale 1ns/1ps
module dut(
    input  logic [7:0] d,
    output logic [7:0] q
);
    logic clk = 0;
    logic [3:0] bus4 = 4'b0000;
    always #5 clk = ~clk;
    always_ff @(posedge clk) q <= d;
endmodule
";

    let opts = SimOptions::from_source("dut.sv", sv_src, 1000).with_top("dut");
    let cfg = VpiRunConfig {
        max_time: 1000,
        vlog_argv: vec!["svrun-vpi".to_string(), "+TEST_ARG=1".to_string()],
    };
    let out =
        simulate_with_vpi(&opts, &[&plugin.lib_path], &cfg, true).map_err(|e| e.to_string())?;

    assert_eq!(out.stop_reason, StopReason::Finished);
    assert_eq!(out.end_time, 22);
    assert!(
        out.vpi_stdout
            .contains("START prod=svrun prec=-12 top=dut q_w=8 d_dir=1 ports=2"),
        "unexpected VPI output:\n{}",
        out.vpi_stdout
    );
    assert!(
        out.vpi_stdout.contains("VC#1 t=5 q=42"),
        "missing posedge VC:\n{}",
        out.vpi_stdout
    );
    assert!(
        out.vpi_stdout.contains("FORCE q=119"),
        "missing force readback:\n{}",
        out.vpi_stdout
    );
    assert!(
        out.vpi_stdout.contains("REL q=42 bus4=10xz"),
        "missing release / 4-state readback:\n{}",
        out.vpi_stdout
    );
    assert!(
        out.vpi_stdout.contains("END rw=1 ro=1 ro_rej=1 vc=2"),
        "missing end summary:\n{}",
        out.vpi_stdout
    );
    Ok(())
}

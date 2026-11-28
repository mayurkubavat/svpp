//! End-to-end compiled-C IEEE 1800-2023 §35 DPI-C integration tests for `svrun-dpi`.

#![deny(unsafe_code)]

use std::path::PathBuf;
use std::process::Command;
use std::sync::atomic::{AtomicU64, Ordering};

use svrun::{DebugSession, SimOptions, Simulator};
use svrun_dpi::DpiLibraryDispatcher;

static TEST_SEQ: AtomicU64 = AtomicU64::new(1);

struct TempLib {
    dir: PathBuf,
    lib_path: PathBuf,
}

impl Drop for TempLib {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.dir);
    }
}

fn compile_c_shared_lib(name: &str, c_source: &str) -> Result<TempLib, String> {
    let seq = TEST_SEQ.fetch_add(1, Ordering::Relaxed);
    let pid = std::process::id();
    let dir = std::env::temp_dir().join(format!("svrun_dpi_test_{name}_{pid}_{seq}"));
    std::fs::create_dir_all(&dir).map_err(|e| format!("mkdir failed: {e}"))?;

    let c_path = dir.join(format!("{name}.c"));
    let ext = if cfg!(target_os = "macos") {
        "dylib"
    } else {
        "so"
    };
    let lib_path = dir.join(format!("lib{name}.{ext}"));
    std::fs::write(&c_path, c_source).map_err(|e| format!("write c failed: {e}"))?;

    let include_dir = DpiLibraryDispatcher::svdpi_include_dir();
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

    Ok(TempLib { dir, lib_path })
}

#[test]
fn dpi_pure_crc32_scalars_and_real_golden_model() -> Result<(), String> {
    let c_src = r#"
#include <stdint.h>
#include "svdpi.h"

uint32_t c_crc32_byte(uint32_t crc_in, uint8_t data) {
    uint32_t crc = crc_in ^ (uint32_t)data;
    for (int i = 0; i < 8; ++i) {
        if (crc & 1u) {
            crc = (crc >> 1) ^ 0xEDB88320u;
        } else {
            crc >>= 1;
        }
    }
    return crc;
}

int64_t c_mac64(int32_t a, int32_t b, int64_t acc) {
    return acc + (int64_t)a * (int64_t)b;
}

double c_fma_real(double a, double b, double c) {
    return a * b + c;
}
"#;
    let lib = compile_c_shared_lib("crc32_golden", c_src)?;

    let sv_src = r#"
module top;
    import "DPI-C" pure c_crc32_byte = function int unsigned crc32_step(
        input int unsigned crc_in,
        input byte unsigned data
    );
    import "DPI-C" pure function longint c_mac64(
        input int a,
        input int b,
        input longint acc
    );
    import "DPI-C" pure function real c_fma_real(
        input real a,
        input real b,
        input real c
    );

    int unsigned crc;
    longint acc;
    real rval;

    initial begin
        // Standard IEEE 802.3 CRC-32 of ASCII "123456789" == 0xCBF43926
        crc = 32'hFFFF_FFFF;
        crc = crc32_step(crc, 8'h31);
        crc = crc32_step(crc, 8'h32);
        crc = crc32_step(crc, 8'h33);
        crc = crc32_step(crc, 8'h34);
        crc = crc32_step(crc, 8'h35);
        crc = crc32_step(crc, 8'h36);
        crc = crc32_step(crc, 8'h37);
        crc = crc32_step(crc, 8'h38);
        crc = crc32_step(crc, 8'h39);
        crc = crc ^ 32'hFFFF_FFFF;

        acc = c_mac64(-100000, 50000, 64'd1000);
        rval = c_fma_real(2.5, 4.0, 1.25);

        $display("crc=%08h acc=%0d rval=%.2f", crc, acc, rval);
        $finish;
    end
endmodule
"#;

    let opts = SimOptions::from_source("crc32.sv", sv_src, 100);
    let mut sim = Simulator::from_options(&opts).map_err(|e| e.to_string())?;
    let disp = DpiLibraryDispatcher::load_for_design(sim.design(), &[&lib.lib_path])
        .map_err(|e| e.to_string())?;
    sim.set_dpi_dispatcher(Some(disp));

    let out = sim.run(100).map_err(|e| e.to_string())?;
    assert_eq!(out.stdout.trim(), "crc=cbf43926 acc=-4999999000 rval=11.25");
    Ok(())
}

#[test]
fn dpi_four_state_svlogicvecval_string_and_output_inout() -> Result<(), String> {
    let c_src = r#"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "svdpi.h"

/* Round-trips a 4-state logic[67:0] vector, flips known bits, swaps X<->Z on top nibble,
   updates an inout int, and writes a formatted output string. */
void c_transform_4state(
    const svLogicVecVal *in_vec,
    svLogicVecVal *out_vec,
    int32_t *counter_inout,
    const char *tag_in,
    const char **summary_out
) {
    static char buf[128];
    int x_count = 0;
    int z_count = 0;
    for (int i = 0; i < 68; ++i) {
        svLogic b = svGetBitselLogic(in_vec, i);
        if (b == sv_x) {
            x_count++;
            svPutBitselLogic(out_vec, i, sv_z);
        } else if (b == sv_z) {
            z_count++;
            svPutBitselLogic(out_vec, i, sv_x);
        } else if (b == sv_0) {
            svPutBitselLogic(out_vec, i, sv_1);
        } else {
            svPutBitselLogic(out_vec, i, sv_0);
        }
    }
    *counter_inout = (*counter_inout) + x_count * 10 + z_count;
    snprintf(buf, sizeof(buf), "%s:x=%d,z=%d,cnt=%d", tag_in, x_count, z_count, *counter_inout);
    *summary_out = buf;
}

void c_reverse_bitvec(const svBitVecVal *in_b, svBitVecVal *out_b) {
    for (int i = 0; i < 40; ++i) {
        svBit bit = svGetBitselBit(in_b, i);
        svPutBitselBit(out_b, 39 - i, bit);
    }
}
"#;
    let lib = compile_c_shared_lib("four_state_vec", c_src)?;

    let sv_src = r#"
module top;
    import "DPI-C" function void c_transform_4state(
        input  logic [67:0] in_vec,
        output logic [67:0] out_vec,
        inout  int          counter_inout,
        input  string       tag_in,
        output string       summary_out
    );
    import "DPI-C" function void c_reverse_bitvec(
        input  bit [39:0] in_b,
        output bit [39:0] out_b
    );

    logic [67:0] vin;
    logic [67:0] vout;
    bit [39:0] bin;
    bit [39:0] bout;
    int cnt;
    string summary;

    initial begin
        vin = 68'h0_0000_0000_0000_0000;
        // Inject exact 0, 1, X, Z across both lower and upper 32-bit chunks:
        vin[0] = 1'b0;
        vin[1] = 1'b1;
        vin[2] = 1'bx;
        vin[3] = 1'bz;
        vin[33] = 1'bx;
        vin[67] = 1'bz;
        cnt = 5;

        c_transform_4state(vin, vout, cnt, "vec68", summary);

        bin = 40'hA0_0000_0001;
        c_reverse_bitvec(bin, bout);

        $display("b0=%b b1=%b b2=%b b3=%b b33=%b b67=%b cnt=%0d sum=%s bout=%010h",
            vout[0], vout[1], vout[2], vout[3], vout[33], vout[67], cnt, summary, bout);
        $finish;
    end
endmodule
"#;

    let opts = SimOptions::from_source("vec4.sv", sv_src, 100);
    let mut sim = Simulator::from_options(&opts).map_err(|e| e.to_string())?;
    let disp = DpiLibraryDispatcher::load_for_design(sim.design(), &[&lib.lib_path])
        .map_err(|e| e.to_string())?;
    sim.set_dpi_dispatcher(Some(disp));

    let out = sim.run(100).map_err(|e| e.to_string())?;
    // X->Z, Z->X, 0->1, 1->0; x_count=2, z_count=2 => cnt = 5 + 20 + 2 = 27
    // bin = 0xA0_0000_0001 (bits 39,37,0 set) -> reversed bits 0,2,39 = 0x80_0000_0005
    assert_eq!(
        out.stdout.trim(),
        "b0=1 b1=0 b2=z b3=x b33=z b67=x cnt=27 sum=vec68:x=2,z=2,cnt=27 bout=8000000005"
    );
    Ok(())
}

#[test]
fn dpi_context_scope_and_c_to_sv_export_callback() -> Result<(), String> {
    let c_src = r#"
#include <stdint.h>
#include <string.h>
#include "svdpi.h"

/* Exported from SystemVerilog via `export "DPI-C" function sv_accumulate;` */
extern int32_t sv_accumulate(int32_t delta, int32_t *total_out);

int32_t c_drive_sv_callback(int32_t base, const char **scope_name_out) {
    svScope cur = svGetScope();
    const char *name = svGetNameFromScope(cur);
    *scope_name_out = name ? name : "<null>";

    /* Verify round-trip lookup via svGetScopeFromName */
    svScope looked_up = svGetScopeFromName(name);
    if (looked_up != cur) {
        return -999;
    }

    int32_t running_total = 0;
    int32_t r1 = sv_accumulate(base, &running_total);
    int32_t r2 = sv_accumulate(base * 2, &running_total);
    return r1 + r2 + running_total;
}
"#;
    let lib = compile_c_shared_lib("ctx_export_cb", c_src)?;

    let sv_src = r#"
module sub;
    int accum = 100;

    export "DPI-C" function sv_accumulate;
    function int sv_accumulate(input int delta, output int total_out);
        accum = accum + delta;
        total_out = accum;
        return accum;
    endfunction

    import "DPI-C" context function int c_drive_sv_callback(
        input int base,
        output string scope_name_out
    );

    string sc_name;
    int result;

    initial begin
        result = c_drive_sv_callback(10, sc_name);
        $display("scope=%s accum=%0d result=%0d", sc_name, accum, result);
        $finish;
    end
endmodule

module top;
    sub u_sub();
endmodule
"#;

    let opts = SimOptions::from_source("ctx_export.sv", sv_src, 100).with_top("top");
    let mut sim = Simulator::from_options(&opts).map_err(|e| e.to_string())?;
    let disp = DpiLibraryDispatcher::load_for_design(sim.design(), &[&lib.lib_path])
        .map_err(|e| e.to_string())?;
    sim.set_dpi_dispatcher(Some(disp));

    let out = sim.run(100).map_err(|e| e.to_string())?;
    // r1: accum = 100 + 10 = 110; r2: accum = 110 + 20 = 130, total_out = 130; result = 110 + 130 + 130 = 370
    assert_eq!(out.stdout.trim(), "scope=top.u_sub accum=130 result=370");
    Ok(())
}

#[test]
fn dpi_chandle_opaque_c_state_across_calls() -> Result<(), String> {
    let c_src = r#"
#include <stdint.h>
#include <stdlib.h>
#include "svdpi.h"

typedef struct {
    int32_t sum;
    int32_t count;
} AccState;

void *c_state_create(int32_t init_val) {
    AccState *st = (AccState *)malloc(sizeof(AccState));
    if (!st) return NULL;
    st->sum = init_val;
    st->count = 0;
    return (void *)st;
}

int32_t c_state_push(void *h, int32_t x) {
    AccState *st = (AccState *)h;
    if (!st) return -1;
    st->sum += x;
    st->count += 1;
    return st->sum;
}

int32_t c_state_count(void *h) {
    AccState *st = (AccState *)h;
    return st ? st->count : -1;
}

void c_state_destroy(void *h) {
    free(h);
}
"#;
    let lib = compile_c_shared_lib("chandle_state", c_src)?;

    let sv_src = r#"
module top;
    import "DPI-C" function chandle c_state_create(input int init_val);
    import "DPI-C" function int c_state_push(input chandle h, input int x);
    import "DPI-C" function int c_state_count(input chandle h);
    import "DPI-C" function void c_state_destroy(input chandle h);

    chandle h;
    int s1, s2, cnt;
    bit is_null_before, is_null_after;

    initial begin
        is_null_before = (h == null);
        h = c_state_create(10);
        is_null_after = (h == null);
        s1 = c_state_push(h, 7);
        s2 = c_state_push(h, 25);
        cnt = c_state_count(h);
        c_state_destroy(h);
        $display("null0=%0d null1=%0d s1=%0d s2=%0d cnt=%0d", is_null_before, is_null_after, s1, s2, cnt);
        $finish;
    end
endmodule
"#;

    let opts = SimOptions::from_source("chandle.sv", sv_src, 100);
    let mut sim = Simulator::from_options(&opts).map_err(|e| e.to_string())?;
    let disp = DpiLibraryDispatcher::load_for_design(sim.design(), &[&lib.lib_path])
        .map_err(|e| e.to_string())?;
    sim.set_dpi_dispatcher(Some(disp));

    let out = sim.run(100).map_err(|e| e.to_string())?;
    assert_eq!(out.stdout.trim(), "null0=1 null1=0 s1=17 s2=42 cnt=2");
    Ok(())
}

#[test]
fn dpi_cli_binary_runs_compiled_c_library() -> Result<(), String> {
    let c_src = r"
#include <stdint.h>
int32_t c_triple_add(int32_t a, int32_t b, int32_t c) {
    return a + b + c;
}
";
    let lib = compile_c_shared_lib("cli_triple", c_src)?;
    let sv_path = lib.dir.join("cli_top.sv");
    std::fs::write(
        &sv_path,
        r#"
module top;
    import "DPI-C" pure function int c_triple_add(input int a, input int b, input int c);
    initial begin
        $display("cli_sum=%0d", c_triple_add(10, 20, 12));
        $finish;
    end
endmodule
"#,
    )
    .map_err(|e| format!("write sv failed: {e}"))?;

    let bin = env!("CARGO_BIN_EXE_svrun-dpi");
    let output = Command::new(bin)
        .arg("run")
        .arg(&sv_path)
        .arg("--dpi-lib")
        .arg(&lib.lib_path)
        .arg("--max-time")
        .arg("100")
        .output()
        .map_err(|e| format!("failed to run svrun-dpi CLI: {e}"))?;
    if !output.status.success() {
        return Err(format!(
            "svrun-dpi CLI failed:\n{}",
            String::from_utf8_lossy(&output.stderr)
        ));
    }
    assert_eq!(String::from_utf8_lossy(&output.stdout).trim(), "cli_sum=42");
    Ok(())
}

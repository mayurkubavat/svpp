//! Real `cocotb 2.1.0` Python `@cocotb.test()` end-to-end tests driving `svrun` via `svrun-vpi`.

#![deny(unsafe_code)]

use std::path::PathBuf;
use std::process::Command;
use std::sync::atomic::{AtomicU64, Ordering};

static COCOTB_SEQ: AtomicU64 = AtomicU64::new(1);

struct TempDir {
    path: PathBuf,
}

impl TempDir {
    fn new(tag: &str) -> Result<Self, String> {
        let seq = COCOTB_SEQ.fetch_add(1, Ordering::Relaxed);
        let pid = std::process::id();
        let path = std::env::temp_dir().join(format!("svrun_cocotb_{tag}_{pid}_{seq}"));
        std::fs::create_dir_all(&path).map_err(|e| format!("mkdir failed: {e}"))?;
        Ok(Self { path })
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.path);
    }
}

fn run_cocotb_suite(
    tag: &str,
    top: &str,
    sv_code: &str,
    py_module: &str,
    py_code: &str,
) -> Result<(String, String, String), String> {
    let tmp = TempDir::new(tag)?;
    let sv_path = tmp.path.join(format!("{top}.sv"));
    let py_path = tmp.path.join(format!("{py_module}.py"));
    let xml_path = tmp.path.join("results.xml");

    std::fs::write(&sv_path, sv_code).map_err(|e| format!("write sv failed: {e}"))?;
    std::fs::write(&py_path, py_code).map_err(|e| format!("write py failed: {e}"))?;

    let bin = env!("CARGO_BIN_EXE_svrun-vpi");
    let output = Command::new(bin)
        .arg(&sv_path)
        .arg("--top")
        .arg(top)
        .arg("--cocotb-module")
        .arg(py_module)
        .arg("--python-path")
        .arg(&tmp.path)
        .arg("--max-time")
        .arg("100000")
        .env("COCOTB_RESULTS_FILE", &xml_path)
        .output()
        .map_err(|e| format!("failed to invoke svrun-vpi: {e}"))?;

    let stdout = String::from_utf8_lossy(&output.stdout).into_owned();
    let stderr = String::from_utf8_lossy(&output.stderr).into_owned();
    if !output.status.success() {
        return Err(format!(
            "svrun-vpi exited with {:?}\n--- STDOUT ---\n{stdout}\n--- STDERR ---\n{stderr}",
            output.status.code()
        ));
    }
    let xml = std::fs::read_to_string(&xml_path).unwrap_or_default();
    Ok((stdout, stderr, xml))
}

#[test]
fn cocotb_counter_dut_passes() -> Result<(), String> {
    let sv = r"
`timescale 1ns/1ns
module counter(
    input  logic       clk,
    input  logic       rst,
    input  logic       en,
    input  logic       load,
    input  logic [7:0] load_val,
    output logic [7:0] q
);
    always_ff @(posedge clk) begin
        if (rst)
            q <= 8'd0;
        else if (load)
            q <= load_val;
        else if (en)
            q <= q + 8'd1;
    end
endmodule
";

    let py = r#"
import cocotb
from cocotb.clock import Clock
from cocotb.triggers import RisingEdge, ReadOnly, Timer

@cocotb.test()
async def test_counter_reset_load_increment(dut):
    cocotb.start_soon(Clock(dut.clk, 10, unit="ns").start())

    dut.rst.value = 1
    dut.en.value = 0
    dut.load.value = 0
    dut.load_val.value = 0

    await RisingEdge(dut.clk)
    await RisingEdge(dut.clk)
    await ReadOnly()
    assert int(dut.q.value) == 0, f"expected 0 after reset, got {dut.q.value}"

    # Release reset and enable counting for 5 cycles
    await RisingEdge(dut.clk)
    dut.rst.value = 0
    dut.en.value = 1

    for expected in range(1, 6):
        await RisingEdge(dut.clk)
        await ReadOnly()
        assert int(dut.q.value) == expected, f"cycle {expected}: got {int(dut.q.value)}"

    # Load 0xA0 and increment twice
    await RisingEdge(dut.clk)
    dut.load.value = 1
    dut.load_val.value = 0xA0
    await RisingEdge(dut.clk)
    await ReadOnly()
    assert int(dut.q.value) == 0xA0, f"load failed: got {hex(int(dut.q.value))}"

    await RisingEdge(dut.clk)
    dut.load.value = 0
    dut.en.value = 1
    await RisingEdge(dut.clk)
    await ReadOnly()
    assert int(dut.q.value) == 0xA1

    await Timer(5, unit="ns")
"#;

    let (stdout, stderr, xml) = run_cocotb_suite("counter", "counter", sv, "test_counter", py)?;
    let combined = format!("{stdout}\n{stderr}");
    assert!(
        combined.contains("PASS=1 FAIL=0"),
        "expected PASS=1 FAIL=0 in cocotb output:\n{combined}\nXML:\n{xml}"
    );
    assert!(
        xml.contains("test_counter_reset_load_increment") && !xml.contains("<failure"),
        "unexpected results.xml:\n{xml}"
    );
    Ok(())
}

#[test]
fn cocotb_alu_dut_passes() -> Result<(), String> {
    let sv = r"
`timescale 1ns/1ns
module alu(
    input  logic [15:0] a,
    input  logic [15:0] b,
    input  logic [1:0]  op,
    output logic [15:0] y,
    output logic        zero
);
    always_comb begin
        case (op)
            2'd0: y = a + b;
            2'd1: y = a - b;
            2'd2: y = a ^ b;
            2'd3: y = a << (b[3:0]);
            default: y = 16'h0000;
        endcase
        zero = (y == 16'd0);
    end
endmodule
";

    let py = r#"
import cocotb
from cocotb.triggers import Timer, ReadOnly

@cocotb.test()
async def test_alu_operations(dut):
    vectors = [
        (0, 100, 23, 123, 0),
        (1, 50, 50, 0, 1),
        (2, 0xA5A5, 0x0FF0, 0xAA55, 0),
        (3, 0x0003, 4, 0x0030, 0),
    ]
    for op, a, b, exp_y, exp_z in vectors:
        dut.op.value = op
        dut.a.value = a
        dut.b.value = b
        await Timer(2, unit="ns")
        await ReadOnly()
        assert int(dut.y.value) == exp_y, f"op={op}: expected {exp_y}, got {int(dut.y.value)}"
        assert int(dut.zero.value) == exp_z, f"op={op}: expected zero={exp_z}"
        await Timer(1, unit="ns")
"#;

    let (stdout, stderr, xml) = run_cocotb_suite("alu", "alu", sv, "test_alu", py)?;
    let combined = format!("{stdout}\n{stderr}");
    assert!(
        combined.contains("PASS=1 FAIL=0"),
        "expected PASS=1 FAIL=0 in cocotb output:\n{combined}\nXML:\n{xml}"
    );
    assert!(
        xml.contains("test_alu_operations") && !xml.contains("<failure"),
        "unexpected results.xml:\n{xml}"
    );
    Ok(())
}

#[test]
fn cocotb_fifo_dut_passes() -> Result<(), String> {
    let sv = r"
`timescale 1ns/1ns
module sync_fifo(
    input  logic       clk,
    input  logic       rst,
    input  logic       wr_en,
    input  logic [7:0] wr_data,
    input  logic       rd_en,
    output logic [7:0] rd_data,
    output logic [2:0] count,
    output logic       full,
    output logic       empty
);
    logic [7:0] mem [0:3];
    logic [1:0] wptr, rptr;

    assign empty = (count == 3'd0);
    assign full  = (count == 3'd4);
    assign rd_data = mem[rptr];

    always_ff @(posedge clk) begin
        if (rst) begin
            wptr <= 2'd0;
            rptr <= 2'd0;
            count <= 3'd0;
        end else begin
            case ({wr_en && !full, rd_en && !empty})
                2'b10: begin
                    mem[wptr] <= wr_data;
                    wptr <= wptr + 2'd1;
                    count <= count + 3'd1;
                end
                2'b01: begin
                    rptr <= rptr + 2'd1;
                    count <= count - 3'd1;
                end
                2'b11: begin
                    mem[wptr] <= wr_data;
                    wptr <= wptr + 2'd1;
                    rptr <= rptr + 2'd1;
                end
                default: ;
            endcase
        end
    end
endmodule
";

    let py = r#"
import cocotb
from cocotb.clock import Clock
from cocotb.triggers import RisingEdge, ReadOnly

@cocotb.test()
async def test_fifo_push_pop_full_empty(dut):
    cocotb.start_soon(Clock(dut.clk, 10, unit="ns").start())

    dut.rst.value = 1
    dut.wr_en.value = 0
    dut.rd_en.value = 0
    dut.wr_data.value = 0

    await RisingEdge(dut.clk)
    await RisingEdge(dut.clk)
    await ReadOnly()
    assert int(dut.empty.value) == 1
    assert int(dut.full.value) == 0

    # Push 4 bytes to fill FIFO
    payload = [0x11, 0x22, 0x33, 0x44]
    await RisingEdge(dut.clk)
    dut.rst.value = 0
    for byte in payload:
        dut.wr_en.value = 1
        dut.wr_data.value = byte
        await RisingEdge(dut.clk)

    dut.wr_en.value = 0
    await ReadOnly()
    assert int(dut.full.value) == 1
    assert int(dut.count.value) == 4

    # Pop 4 bytes and verify exact FIFO ordering
    for exp in payload:
        assert int(dut.rd_data.value) == exp, f"expected {hex(exp)}, got {hex(int(dut.rd_data.value))}"
        await RisingEdge(dut.clk)
        dut.rd_en.value = 1
        await RisingEdge(dut.clk)
        dut.rd_en.value = 0
        await ReadOnly()

    assert int(dut.empty.value) == 1
    assert int(dut.count.value) == 0
"#;

    let (stdout, stderr, xml) = run_cocotb_suite("fifo", "sync_fifo", sv, "test_fifo", py)?;
    let combined = format!("{stdout}\n{stderr}");
    assert!(
        combined.contains("PASS=1 FAIL=0"),
        "expected PASS=1 FAIL=0 in cocotb output:\n{combined}\nXML:\n{xml}"
    );
    assert!(
        xml.contains("test_fifo_push_pop_full_empty") && !xml.contains("<failure"),
        "unexpected results.xml:\n{xml}"
    );
    Ok(())
}

#[test]
fn cocotb_failing_assertion_reports_failure_cleanly() -> Result<(), String> {
    let sv = r"
`timescale 1ns/1ns
module inv(input logic a, output logic y);
    assign y = ~a;
endmodule
";

    let py = r#"
import cocotb
from cocotb.triggers import Timer, ReadOnly

@cocotb.test()
async def test_intentional_fail(dut):
    dut.a.value = 1
    await Timer(2, unit="ns")
    await ReadOnly()
    assert int(dut.y.value) == 1, "intentional mismatch: ~1 is 0"
"#;

    let (stdout, stderr, xml) = run_cocotb_suite("fail", "inv", sv, "test_fail", py)?;
    let combined = format!("{stdout}\n{stderr}");
    assert!(
        combined.contains("FAIL") && xml.contains("<failure"),
        "expected clean FAIL + <failure> in results.xml:\n{combined}\nXML:\n{xml}"
    );
    Ok(())
}

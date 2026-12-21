#!/usr/bin/env python3
"""M4_IEEE1800_2_Uvm Differential Oracle Gate (mode = 3).

Cross-checks Accellera UVM 1.2 execution across:
  1. `sv++` scalar backend (`--backend scalar`)
  2. `sv++` parallel backend (`--backend parallel --threads 4`)
  3. Independent Rust `svlang check` compiler/elaborator (if installed)
  4. Canonical IEEE 1800.2 / Accellera UVM 1.2 golden transcript oracle

Covers all 4 `M4_IEEE1800_2_Uvm` differential cosim areas:
  - area = 1: UVM phases & objections (build/connect/run/check/report, raise/drop, drain_time)
  - area = 3: `uvm_config_db#(T)::set/get` hierarchical wildcards & parent-wins precedence
  - area = 4: UVM TLM ports, exports, `uvm_tlm_analysis_fifo`, `uvm_analysis_port::write`
  - area = 5: `uvm_sequence` `start_item`/`finish_item` arbitration & `uvm_virtual_sequence`
"""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


@dataclass(frozen=True)
class UvmDiffCase:
    """Single UVM differential test case and its canonical oracle event lines."""

    area: int
    name: str
    sv_src: str
    golden_lines: tuple[str, ...]


CASES: tuple[UvmDiffCase, ...] = (
    UvmDiffCase(
        area=1,
        name="phases_objections_drain_time",
        sv_src=r'''
`include "uvm_macros.svh"
package diff_a1_pkg;
  import uvm_pkg::*;
  class leaf_comp extends uvm_component;
    `uvm_component_utils(leaf_comp)
    function new(string name, uvm_component parent); super.new(name, parent); endfunction
    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      $display("ORACLE:build:%s", get_full_name());
    endfunction
    virtual function void connect_phase(uvm_phase phase);
      super.connect_phase(phase);
      $display("ORACLE:connect:%s", get_full_name());
    endfunction
    virtual task run_phase(uvm_phase phase);
      phase.raise_objection(this);
      #5;
      $display("ORACLE:run_leaf:%s@%0t", get_full_name(), $time);
      phase.drop_objection(this);
    endtask
    virtual function void check_phase(uvm_phase phase);
      super.check_phase(phase);
      $display("ORACLE:check:%s@%0t", get_full_name(), $time);
    endfunction
    virtual function void report_phase(uvm_phase phase);
      super.report_phase(phase);
      $display("ORACLE:report:%s@%0t", get_full_name(), $time);
    endfunction
  endclass
  class phase_test extends uvm_test;
    `uvm_component_utils(phase_test)
    leaf_comp c0;
    function new(string name, uvm_component parent); super.new(name, parent); endfunction
    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      $display("ORACLE:build:%s", get_full_name());
      c0 = leaf_comp::type_id::create("c0", this);
    endfunction
    virtual function void connect_phase(uvm_phase phase);
      super.connect_phase(phase);
      $display("ORACLE:connect:%s", get_full_name());
    endfunction
    virtual task run_phase(uvm_phase phase);
      phase.phase_done.set_drain_time(this, 10);
      phase.raise_objection(this);
      #10;
      $display("ORACLE:run_top:%s@%0t", get_full_name(), $time);
      phase.drop_objection(this);
    endtask
    virtual function void check_phase(uvm_phase phase);
      super.check_phase(phase);
      $display("ORACLE:check:%s@%0t", get_full_name(), $time);
    endfunction
    virtual function void report_phase(uvm_phase phase);
      super.report_phase(phase);
      $display("ORACLE:report:%s@%0t", get_full_name(), $time);
    endfunction
  endclass
endpackage
module top;
  import uvm_pkg::*;
  import diff_a1_pkg::*;
  initial run_test("phase_test");
endmodule
''',
        golden_lines=(
            "ORACLE:build:uvm_test_top",
            "ORACLE:build:uvm_test_top.c0",
            "ORACLE:connect:uvm_test_top.c0",
            "ORACLE:connect:uvm_test_top",
            "ORACLE:run_leaf:uvm_test_top.c0@5",
            "ORACLE:run_top:uvm_test_top@10",
            "ORACLE:check:uvm_test_top.c0@20",
            "ORACLE:check:uvm_test_top@20",
            "ORACLE:report:uvm_test_top.c0@20",
            "ORACLE:report:uvm_test_top@20",
        ),
    ),
    UvmDiffCase(
        area=3,
        name="config_db_wildcards_precedence",
        sv_src=r'''
`include "uvm_macros.svh"
package diff_a3_pkg;
  import uvm_pkg::*;
  class cfg_leaf extends uvm_component;
    `uvm_component_utils(cfg_leaf)
    int width_v = -1, depth_v = -1, miss_ok = -1;
    string tag_v = "none";
    function new(string name, uvm_component parent); super.new(name, parent); endfunction
    virtual function void build_phase(uvm_phase phase);
      int tmp;
      super.build_phase(phase);
      void'(uvm_config_db#(int)::get(this, "", "width", width_v));
      void'(uvm_config_db#(int)::get(this, "", "depth", depth_v));
      void'(uvm_config_db#(string)::get(this, "", "tag", tag_v));
      miss_ok = uvm_config_db#(int)::get(this, "", "absent_key", tmp) ? 1 : 0;
      $display("ORACLE:leaf:%s:w=%0d:d=%0d:tag=%s:miss=%0d",
               get_name(), width_v, depth_v, tag_v, miss_ok);
    endfunction
  endclass
  class cfg_env extends uvm_env;
    `uvm_component_utils(cfg_env)
    cfg_leaf a0, a1;
    function new(string name, uvm_component parent); super.new(name, parent); endfunction
    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      uvm_config_db#(int)::set(this, "*", "width", 16);
      uvm_config_db#(int)::set(this, "a0", "depth", 64);
      uvm_config_db#(int)::set(this, "a1", "depth", 128);
      a0 = cfg_leaf::type_id::create("a0", this);
      a1 = cfg_leaf::type_id::create("a1", this);
    endfunction
  endclass
  class cfg_test extends uvm_test;
    `uvm_component_utils(cfg_test)
    cfg_env env;
    function new(string name, uvm_component parent); super.new(name, parent); endfunction
    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      uvm_config_db#(int)::set(this, "env.a0", "width", 32);
      uvm_config_db#(string)::set(this, "env.*", "tag", "wild_ok");
      uvm_config_db#(string)::set(this, "env.a1", "tag", "exact_a1");
      env = cfg_env::type_id::create("env", this);
    endfunction
  endclass
endpackage
module top;
  import uvm_pkg::*;
  import diff_a3_pkg::*;
  initial run_test("cfg_test");
endmodule
''',
        golden_lines=(
            "ORACLE:leaf:a0:w=32:d=64:tag=wild_ok:miss=0",
            "ORACLE:leaf:a1:w=16:d=128:tag=exact_a1:miss=0",
        ),
    ),
    UvmDiffCase(
        area=4,
        name="tlm_ports_exports_analysis_fifo",
        sv_src=r'''
`include "uvm_macros.svh"
package diff_a4_pkg;
  import uvm_pkg::*;
  class tlm_item extends uvm_object;
    `uvm_object_utils(tlm_item)
    int val;
    function new(string name = "tlm_item"); super.new(name); endfunction
  endclass
  class tlm_producer extends uvm_component;
    `uvm_component_utils(tlm_producer)
    uvm_analysis_port#(tlm_item) ap;
    function new(string name, uvm_component parent); super.new(name, parent); endfunction
    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      ap = new("ap", this);
    endfunction
    function void emit(int v);
      tlm_item it = tlm_item::type_id::create("it");
      it.val = v;
      ap.write(it);
    endfunction
  endclass
  class tlm_sub extends uvm_subscriber#(tlm_item);
    `uvm_component_utils(tlm_sub)
    int sum = 0, cnt = 0;
    function new(string name, uvm_component parent); super.new(name, parent); endfunction
    virtual function void write(tlm_item t); sum += t.val; cnt++; endfunction
  endclass
  class tlm_test extends uvm_test;
    `uvm_component_utils(tlm_test)
    tlm_producer prod;
    tlm_sub sub1, sub2;
    uvm_tlm_analysis_fifo#(tlm_item) fifo;
    function new(string name, uvm_component parent); super.new(name, parent); endfunction
    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      prod = tlm_producer::type_id::create("prod", this);
      sub1 = tlm_sub::type_id::create("sub1", this);
      sub2 = tlm_sub::type_id::create("sub2", this);
      fifo = new("fifo", this);
    endfunction
    virtual function void connect_phase(uvm_phase phase);
      super.connect_phase(phase);
      prod.ap.connect(sub1.analysis_export);
      prod.ap.connect(sub2.analysis_export);
      prod.ap.connect(fifo.analysis_export);
    endfunction
    virtual task run_phase(uvm_phase phase);
      tlm_item got;
      int fifo_sum = 0;
      phase.raise_objection(this);
      prod.emit(10); prod.emit(25); prod.emit(7);
      $display("ORACLE:fifo_used=%0d", fifo.used());
      for (int i = 0; i < 3; i++) begin fifo.get(got); fifo_sum += got.val; end
      $display("ORACLE:sub1=%0d/%0d:sub2=%0d/%0d:fifo_sum=%0d:left=%0d",
               sub1.cnt, sub1.sum, sub2.cnt, sub2.sum, fifo_sum, fifo.used());
      phase.drop_objection(this);
    endtask
  endclass
endpackage
module top;
  import uvm_pkg::*;
  import diff_a4_pkg::*;
  initial run_test("tlm_test");
endmodule
''',
        golden_lines=(
            "ORACLE:fifo_used=3",
            "ORACLE:sub1=3/42:sub2=3/42:fifo_sum=42:left=0",
        ),
    ),
    UvmDiffCase(
        area=5,
        name="sequence_arb_virtual_sequence",
        sv_src=r'''
`include "uvm_macros.svh"
package diff_a5_pkg;
  import uvm_pkg::*;
  class bus_item extends uvm_sequence_item;
    `uvm_object_utils(bus_item)
    int ch, data;
    function new(string name = "bus_item"); super.new(name); endfunction
  endclass
  class bus_seq extends uvm_sequence#(bus_item);
    `uvm_object_utils(bus_seq)
    int ch_id = 0, base_val = 0, count = 2;
    function new(string name = "bus_seq"); super.new(name); endfunction
    virtual task body();
      for (int i = 0; i < count; i++) begin
        bus_item req = bus_item::type_id::create("req");
        start_item(req);
        req.ch = ch_id;
        req.data = base_val + i;
        finish_item(req);
      end
    endtask
  endclass
  class bus_driver extends uvm_driver#(bus_item);
    `uvm_component_utils(bus_driver)
    int rx_count = 0, rx_sum = 0;
    function new(string name, uvm_component parent); super.new(name, parent); endfunction
    virtual task run_phase(uvm_phase phase);
      bus_item req;
      forever begin
        seq_item_port.get_next_item(req);
        #2;
        rx_count++;
        rx_sum += req.data;
        $display("ORACLE:drv:%s:ch=%0d:data=%0d", get_name(), req.ch, req.data);
        seq_item_port.item_done();
      end
    endtask
  endclass
  class vseq_dual extends uvm_sequence#(uvm_sequence_item);
    `uvm_object_utils(vseq_dual)
    uvm_sequencer#(bus_item) sqr_a, sqr_b;
    function new(string name = "vseq_dual"); super.new(name); endfunction
    virtual task body();
      bus_seq sa = bus_seq::type_id::create("sa");
      bus_seq sb = bus_seq::type_id::create("sb");
      sa.ch_id = 0; sa.base_val = 10; sa.count = 2;
      sb.ch_id = 1; sb.base_val = 100; sb.count = 2;
      fork sa.start(sqr_a); sb.start(sqr_b); join
    endtask
  endclass
  class seq_test extends uvm_test;
    `uvm_component_utils(seq_test)
    uvm_sequencer#(bus_item) sqr_a, sqr_b;
    bus_driver drv_a, drv_b;
    function new(string name, uvm_component parent); super.new(name, parent); endfunction
    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      sqr_a = new("sqr_a", this);
      sqr_b = new("sqr_b", this);
      drv_a = bus_driver::type_id::create("drv_a", this);
      drv_b = bus_driver::type_id::create("drv_b", this);
    endfunction
    virtual function void connect_phase(uvm_phase phase);
      super.connect_phase(phase);
      drv_a.seq_item_port.connect(sqr_a.seq_item_export);
      drv_b.seq_item_port.connect(sqr_b.seq_item_export);
    endfunction
    virtual task run_phase(uvm_phase phase);
      vseq_dual vseq = vseq_dual::type_id::create("vseq");
      phase.raise_objection(this);
      vseq.sqr_a = sqr_a; vseq.sqr_b = sqr_b;
      vseq.start(null);
      $display("ORACLE:totals:a=%0d/%0d:b=%0d/%0d",
               drv_a.rx_count, drv_a.rx_sum, drv_b.rx_count, drv_b.rx_sum);
      phase.drop_objection(this);
    endtask
  endclass
endpackage
module top;
  import uvm_pkg::*;
  import diff_a5_pkg::*;
  initial run_test("seq_test");
endmodule
''',
        golden_lines=(
            "ORACLE:drv:drv_a:ch=0:data=10",
            "ORACLE:drv:drv_b:ch=1:data=100",
            "ORACLE:drv:drv_a:ch=0:data=11",
            "ORACLE:drv:drv_b:ch=1:data=101",
            "ORACLE:totals:a=2/21:b=2/201",
        ),
    ),
)


def extract_oracle(stdout: str) -> tuple[str, ...]:
    """Extract canonical ``ORACLE:`` transcript lines from simulator stdout."""
    return tuple(ln.strip() for ln in stdout.splitlines() if ln.startswith("ORACLE:"))


def main() -> int:
    """CLI entry point for the UVM 1.2 differential oracle gate."""
    ap = argparse.ArgumentParser(description="Run M4_IEEE1800_2_Uvm Differential Oracle Gate")
    ap.add_argument("--bin", default=str(ROOT / "out/build/release/apps/svpp/svpp"))
    ap.add_argument("--svlang", default=shutil.which("svlang") or "")
    args = ap.parse_args()

    svpp = Path(args.bin)
    if not svpp.exists():
        print(f"error: svpp binary not found at {svpp}", file=sys.stderr)
        return 2

    svlang_bin = Path(args.svlang) if args.svlang else None
    if svlang_bin is not None and not svlang_bin.exists():
        svlang_bin = None

    with tempfile.TemporaryDirectory(prefix="svpp_uvm_diff_") as td:
        tmp = Path(td)
        for case in CASES:
            t0 = time.monotonic()
            sv_path = tmp / f"uvm_diff_area{case.area}_{case.name}.sv"
            sv_path.write_text(case.sv_src)

            # 1. sv++ scalar
            p_sc = subprocess.run(
                [
                    str(svpp),
                    "-uvm",
                    "--backend",
                    "scalar",
                    "--max-time",
                    "10000",
                    str(sv_path),
                    "+UVM_NO_RELNOTES",
                ],
                cwd=str(ROOT),
                capture_output=True,
                text=True,
                timeout=60,
            )
            if p_sc.returncode != 0 or "UVM_ERROR :    0" not in p_sc.stdout:
                print(
                    f"[FAIL] area={case.area} {case.name} (scalar): rc={p_sc.returncode}\n"
                    f"{p_sc.stdout}\n{p_sc.stderr}",
                    file=sys.stderr,
                )
                return 1
            sc_lines = extract_oracle(p_sc.stdout)
            if sc_lines != case.golden_lines:
                print(
                    f"[FAIL] area={case.area} {case.name} (oracle mismatch):\n"
                    f"  got:  {sc_lines}\n  want: {case.golden_lines}",
                    file=sys.stderr,
                )
                return 1

            # 2. sv++ parallel (4 threads)
            p_par = subprocess.run(
                [
                    str(svpp),
                    "-uvm",
                    "--backend",
                    "parallel",
                    "--threads",
                    "4",
                    "--max-time",
                    "10000",
                    str(sv_path),
                    "+UVM_NO_RELNOTES",
                ],
                cwd=str(ROOT),
                capture_output=True,
                text=True,
                timeout=60,
            )
            if p_par.returncode != 0 or extract_oracle(p_par.stdout) != sc_lines:
                print(
                    f"[FAIL] area={case.area} {case.name} (parallel mismatch): "
                    f"rc={p_par.returncode}",
                    file=sys.stderr,
                )
                return 1

            # 3. Independent Rust svlang check oracle (elaboration & semantic parity)
            svlang_note = "svlang=N/A"
            if svlang_bin is not None:
                p_sl = subprocess.run(
                    [
                        str(svlang_bin),
                        "check",
                        "-I",
                        str(ROOT / "share/uvm"),
                        str(ROOT / "share/uvm/uvm_pkg.sv"),
                        str(sv_path),
                    ],
                    cwd=str(ROOT),
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                if p_sl.returncode != 0:
                    print(
                        f"[FAIL] area={case.area} {case.name} (svlang check): "
                        f"rc={p_sl.returncode}\n{p_sl.stdout}\n{p_sl.stderr}",
                        file=sys.stderr,
                    )
                    return 1
                svlang_note = "svlang=OK"

            dt_ms = (time.monotonic() - t0) * 1000.0
            print(
                f"[PASS] area={case.area} {case.name:<32s} scalar==parallel==golden "
                f"({len(sc_lines)} events, {svlang_note}, {dt_ms:.0f}ms)"
            )

    print(f"\nUVM Differential Oracle Gate Summary: {len(CASES)}/{len(CASES)} passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

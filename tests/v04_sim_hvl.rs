//! End-to-end integration tests for `svrun` v0.4.0 Simulation-Only SV/HVL capabilities.
//!
//! Strictly covers simulation-only HVL (ZERO coverage, ZERO randomization/CRV/constraints):
//! - `interface`, `modport`, `virtual interface`, `clocking` blocks
//! - `fork/join/join_any/join_none`, `wait fork`, `disable fork`, named `event`, `semaphore`, `mailbox`
//! - Queues (`T q[$]`), dynamic arrays (`T arr[]`), associative arrays (`T aa[K]`), `string`
//! - Core `class` OOP runtime (allocation, handles, methods, tasks, `this`, inheritance, `super`,
//!   `virtual` dispatch, `static`, `extern`, parameterized classes, `$cast`)
//! - Full directed-verification E2E testbench + `CpuScalar == CpuParallel` determinism + `what_if`.

use svrun::backend::CpuScalarBackend;
use svrun::debug::DebugSession;
use svrun::error::{SimError, SimResult};
use svrun::frontend::{compile_to_ir, FrontendInputs};
use svrun::partition::PartitionPlan;
use svrun::scheduler::Kernel;
use svrun::session::{SimOptions, Simulator};
use svrun::trace::NullSink;

fn run_sv_scalar(src: &str, max_time: u64) -> SimResult<(Kernel, String)> {
    let inputs = FrontendInputs {
        sources: vec![("hvl_test.sv".to_string(), src.to_string())],
        ..FrontendInputs::default()
    };
    let design = compile_to_ir(&inputs)?;
    let plan = PartitionPlan::build(&design);
    let mut kernel = Kernel::new(design, plan, Box::new(CpuScalarBackend), true);
    let mut sink = NullSink;
    let _ = kernel.run_until(max_time, &mut sink)?;
    let out = kernel.stdout().to_string();
    Ok((kernel, out))
}

#[cfg(feature = "parallel")]
fn run_sv_parallel(src: &str, max_time: u64) -> SimResult<String> {
    let inputs = FrontendInputs {
        sources: vec![("hvl_test.sv".to_string(), src.to_string())],
        ..FrontendInputs::default()
    };
    let design = compile_to_ir(&inputs)?;
    let plan = PartitionPlan::build(&design);
    let backend = svrun::backend::CpuParallelBackend::new(Some(4), 1)?;
    let mut kernel = Kernel::new(design, plan, Box::new(backend), true);
    let mut sink = NullSink;
    let _ = kernel.run_until(max_time, &mut sink)?;
    Ok(kernel.stdout().to_string())
}

#[test]
fn t01_interface_modport_and_subroutines() -> SimResult<()> {
    let src = r#"
interface bus_if;
  logic [7:0] addr;
  logic [15:0] wdata;
  logic [15:0] rdata;
  logic we;

  modport master (output addr, wdata, we, input rdata);
  modport slave  (input addr, wdata, we, output rdata);

  function automatic logic [15:0] mix(input logic [7:0] a, input logic [15:0] d);
    return d ^ {a, a};
  endfunction

  task automatic pulse_write(input logic [7:0] a, input logic [15:0] d);
    addr = a;
    wdata = d;
    we = 1'b1;
    #2;
    we = 1'b0;
  endtask
endinterface

module slave_dut(bus_if.slave s);
  always_comb begin
    if (s.we)
      s.rdata = s.wdata + {8'h00, s.addr};
    else
      s.rdata = 16'h0000;
  end
endmodule

module master_drv(bus_if.master m);
  task automatic run_txn(input logic [7:0] a, input logic [15:0] d);
    m.addr = a;
    m.wdata = d;
    m.we = 1'b1;
    #1;
  endtask
endmodule

module top;
  bus_if u_bus();
  slave_dut u_dut(.s(u_bus.slave));
  master_drv u_drv(.m(u_bus.master));

  initial begin
    u_drv.run_txn(8'h10, 16'h0100);
    $display("m1 rdata=%0h mix=%0h", u_bus.rdata, u_bus.mix(8'h0f, 16'h1234));
    u_bus.pulse_write(8'h05, 16'h0020);
    #1;
    $display("m2 we=%0b rdata=%0h", u_bus.we, u_bus.rdata);
    $finish;
  end
endmodule
"#;
    let (_, out) = run_sv_scalar(src, 50)?;
    let lines: Vec<&str> = out.lines().collect();
    assert_eq!(lines, vec!["m1 rdata=110 mix=1d3b", "m2 we=0 rdata=0"]);
    Ok(())
}

#[test]
fn t02_virtual_interface_handles_and_null_safety() -> SimResult<()> {
    let src = r#"
interface simple_if;
  logic [7:0] x;
  logic [7:0] y;

  function automatic logic [7:0] sum_xy();
    return x + y;
  endfunction

  task automatic set_xy(input logic [7:0] a, input logic [7:0] b);
    #1;
    x = a;
    y = b;
    #1;
  endtask
endinterface

class Acc;
  virtual simple_if vif;

  function new(virtual simple_if v);
    this.vif = v;
  endfunction

  task drive_and_read(input logic [7:0] a, input logic [7:0] b, output logic [7:0] s);
    vif.set_xy(a, b);
    s = vif.sum_xy();
  endtask
endclass

module top;
  simple_if u_if();
  virtual simple_if vif;
  Acc acc;
  logic [7:0] res;

  initial begin
    $display("null0=%0d", (vif == null));
    vif = u_if;
    $display("null1=%0d", (vif != null));
    vif.x = 8'd12;
    vif.y = 8'd30;
    #1;
    $display("direct=%0d fn=%0d", u_if.x + u_if.y, vif.sum_xy());
    acc = new(vif);
    acc.drive_and_read(8'd7, 8'd9, res);
    $display("via_cls=%0d x=%0d y=%0d", res, u_if.x, u_if.y);
    $finish;
  end
endmodule
"#;
    let (_, out) = run_sv_scalar(src, 50)?;
    let lines: Vec<&str> = out.lines().collect();
    assert_eq!(
        lines,
        vec![
            "null0=1",
            "null1=1",
            "direct=42 fn=42",
            "via_cls=16 x=7 y=9",
        ]
    );

    // Null virtual interface dereference must produce a clean runtime error (no panic).
    let null_deref = r"
interface simple_if;
  logic [7:0] x;
endinterface
module top;
  simple_if u_if();
  virtual simple_if vif;
  initial begin
    vif.x = 8'd1;
  end
endmodule
";
    let res = run_sv_scalar(null_deref, 10);
    assert!(
        matches!(res, Err(SimError::Runtime(_))),
        "expected Runtime error on null vif deref"
    );
    Ok(())
}

#[test]
fn t03_clocking_blocks_preponed_sampling_and_skews() -> SimResult<()> {
    let src = r#"
interface pipe_if(input logic clk);
  logic [7:0] d = 8'h00;
  logic [7:0] q = 8'h00;
  logic [7:0] d_skew = 8'h00;

  clocking cb @(posedge clk);
    default input #1step output #0;
    input q;
    output d;
    output #2 d_skew;
  endclocking
endinterface

module top;
  logic clk = 0;
  always #5 clk = ~clk;

  pipe_if u_if(.clk(clk));

  always_ff @(posedge clk) begin
    u_if.q <= u_if.d;
  end

  default clocking top_cb @(posedge clk);
    default input #1step output #0;
    input q = u_if.q;
    output d = u_if.d;
  endclocking

  virtual pipe_if vif;

  initial begin
    vif = u_if;
    @(vif.cb);
    vif.cb.d <= 8'h11;
    vif.cb.d_skew <= 8'haa;
    @(vif.cb);
    // At t=15: `always_ff` updates u_if.q <= 8'h11 in NBA, but Preponed `#1step` sample
    // `vif.cb.q` MUST observe the pre-edge value `00`, and `d_skew` updated at t=7 -> `aa`.
    $display("t=%0t cb_q=%h raw_d=%h skew=%h", $time, vif.cb.q, u_if.d, u_if.d_skew);
    vif.cb.d <= 8'h22;
    ##1;
    $display("t=%0t top_cb_q=%h", $time, top_cb.q);
    ##1;
    $display("t=%0t top_cb_q2=%h", $time, top_cb.q);
    $finish;
  end
endmodule
"#;
    let (_, out) = run_sv_scalar(src, 100)?;
    let lines: Vec<&str> = out.lines().collect();
    assert_eq!(
        lines,
        vec![
            "t=15 cb_q=00 raw_d=11 skew=aa",
            "t=25 top_cb_q=11",
            "t=35 top_cb_q2=22",
        ]
    );
    Ok(())
}

#[test]
fn t04_fork_join_variants_capture_wait_disable() -> SimResult<()> {
    let src = r#"
module top;
  int shared_sum = 0;
  int killed_ran = 0;

  initial begin
    // 1. fork .. join (waits for both) + shared local update
    int x = 1;
    fork
      begin #3; x = x + 10; end
      begin #5; shared_sum = shared_sum + 100; end
    join
    $display("after_join t=%0t x=%0d sum=%0d", $time, x, shared_sum);

    // 2. fork .. join_any (resumes at earliest branch) + disable fork
    fork
      begin #2; $display("fast t=%0t", $time); end
      begin #50; killed_ran = 1; $display("should_not_run"); end
    join_any
    disable fork;
    $display("after_join_any t=%0t", $time);

    // 3. fork .. join_none with per-iteration automatic capture + wait fork
    for (int i = 0; i < 4; i++) begin
      automatic int idx = i;
      fork
        begin
          #(idx + 1);
          $display("cap idx=%0d t=%0t", idx, $time);
        end
      join_none
    end
    wait fork;
    $display("done t=%0t killed=%0d", $time, killed_ran);
    $finish;
  end
endmodule
"#;
    let (_, out) = run_sv_scalar(src, 200)?;
    let lines: Vec<&str> = out.lines().collect();
    assert_eq!(
        lines,
        vec![
            "after_join t=5 x=11 sum=100",
            "fast t=7",
            "after_join_any t=7",
            "cap idx=0 t=8",
            "cap idx=1 t=9",
            "cap idx=2 t=10",
            "cap idx=3 t=11",
            "done t=11 killed=0",
        ]
    );
    Ok(())
}

#[test]
fn t05_named_events_blocking_nonblocking_and_triggered() -> SimResult<()> {
    let src = r#"
module top;
  event ev_a;
  event ev_b;
  event ev_nb;

  initial begin
    fork
      begin
        @(ev_a);
        $display("woke_at t=%0t", $time);
      end
      begin
        wait (ev_a.triggered);
        $display("woke_wait_before t=%0t", $time);
      end
      begin
        #5;
        -> ev_a;
        #0;
        // IEEE 1800-2023 §15.5.3: ev_a.triggered remains 1 throughout the same time slot!
        wait (ev_a.triggered);
        $display("woke_wait_same_slot t=%0t trig=%0d", $time, ev_a.triggered);
        #1;
        // Next time slot: ev_a.triggered is back to 0.
        $display("next_slot t=%0t trig=%0d", $time, ev_a.triggered);
      end
    join

    fork
      begin
        @(ev_nb);
        $display("woke_nb t=%0t", $time);
      end
      begin
        #2;
        ->> #3 ev_nb;
      end
    join

    // Non-blocking zero-delay trigger `->> ev_b;`
    fork
      begin
        @(ev_b);
        $display("woke_nb0 t=%0t", $time);
      end
      begin
        #1;
        ->> ev_b;
      end
    join
    $finish;
  end
endmodule
"#;
    let (_, out) = run_sv_scalar(src, 50)?;
    let lines: Vec<&str> = out.lines().collect();
    assert_eq!(
        lines,
        vec![
            "woke_at t=5",
            "woke_wait_before t=5",
            "woke_wait_same_slot t=5 trig=1",
            "next_slot t=6 trig=0",
            "woke_nb t=11",
            "woke_nb0 t=12",
        ]
    );
    Ok(())
}

#[test]
fn t06_semaphore_keys_blocking_and_try_get() -> SimResult<()> {
    let src = r#"
module top;
  semaphore sem;

  initial begin
    sem = new(2);
    $display("try1=%0d", sem.try_get(1));
    $display("try2=%0d", sem.try_get(2));
    $display("try3=%0d", sem.try_get(1));

    fork
      begin
        sem.get(2);
        $display("w1_got t=%0t", $time);
        #2;
        sem.put(1);
      end
      begin
        #1;
        sem.get(1);
        $display("w2_got t=%0t", $time);
      end
      begin
        #4;
        sem.put(2);
      end
    join
    $finish;
  end
endmodule
"#;
    let (_, out) = run_sv_scalar(src, 50)?;
    let lines: Vec<&str> = out.lines().collect();
    assert_eq!(
        lines,
        vec!["try1=1", "try2=0", "try3=1", "w1_got t=4", "w2_got t=6",]
    );
    Ok(())
}

#[test]
fn t07_mailbox_unbounded_bounded_and_class_handles() -> SimResult<()> {
    let src = r#"
class Item;
  int id;
  string tag;
  function new(int i, string t);
    id = i;
    tag = t;
  endfunction
endclass

module top;
  mailbox #(int) umbx;
  mailbox #(Item) bmbx;

  initial begin
    int v, p;
    Item it1, it2, it3, rx;
    umbx = new();
    umbx.put(10);
    umbx.put(20);
    $display("unum=%0d", umbx.num());
    $display("tpeek=%0d", umbx.try_peek(p));
    $display("peek=%0d num=%0d", p, umbx.num());
    umbx.get(v);
    $display("get1=%0d tget2=%0d", v, umbx.try_get(v));
    $display("get2=%0d empty_tget=%0d", v, umbx.try_get(v));

    bmbx = new(2);
    it1 = new(1, "alpha");
    it2 = new(2, "beta");
    it3 = new(3, "gamma");
    $display("tp1=%0d tp2=%0d tp3=%0d", bmbx.try_put(it1), bmbx.try_put(it2), bmbx.try_put(it3));

    fork
      begin
        // Blocks until consumer frees one slot.
        bmbx.put(it3);
        $display("prod_put3 t=%0t", $time);
      end
      begin
        #3;
        bmbx.get(rx);
        $display("rx1=%0d:%s t=%0t", rx.id, rx.tag, $time);
        #2;
        bmbx.get(rx);
        $display("rx2=%0d:%s t=%0t", rx.id, rx.tag, $time);
        bmbx.get(rx);
        $display("rx3=%0d:%s t=%0t", rx.id, rx.tag, $time);
      end
    join
    $finish;
  end
endmodule
"#;
    let (_, out) = run_sv_scalar(src, 50)?;
    let lines: Vec<&str> = out.lines().collect();
    assert_eq!(
        lines,
        vec![
            "unum=2",
            "tpeek=1",
            "peek=10 num=2",
            "get1=10 tget2=1",
            "get2=20 empty_tget=0",
            "tp1=1 tp2=1 tp3=0",
            "rx1=1:alpha t=3",
            "prod_put3 t=3",
            "rx2=2:beta t=5",
            "rx3=3:gamma t=5",
        ]
    );
    Ok(())
}

#[test]
fn t08_queues_full_api() -> SimResult<()> {
    let src = r#"
module top;
  int q[$] = '{10, 20, 30};
  int sub[$];

  initial begin
    int a, b, sum;
    q.push_back(40);
    q.push_front(5);
    $display("sz=%0d first=%0d last=%0d prev=%0d", q.size(), q[0], q[$], q[$-1]);
    q.insert(2, 15);
    $display("after_ins=%0d,%0d,%0d,%0d,%0d,%0d", q[0], q[1], q[2], q[3], q[4], q[5]);
    q.delete(1);
    a = q.pop_front();
    b = q.pop_back();
    $display("pop=%0d/%0d rem_sz=%0d", a, b, q.size());
    q = {q, 99};
    sub = q[1:$];
    sum = 0;
    foreach (sub[i]) begin
      sum = sum + sub[i];
    end
    $display("sub_sz=%0d sum=%0d", sub.size(), sum);
    q.delete();
    $display("cleared=%0d", q.size());
    $finish;
  end
endmodule
"#;
    let (_, out) = run_sv_scalar(src, 20)?;
    let lines: Vec<&str> = out.lines().collect();
    assert_eq!(
        lines,
        vec![
            "sz=5 first=5 last=40 prev=30",
            "after_ins=5,10,15,20,30,40",
            "pop=5/40 rem_sz=3",
            "sub_sz=3 sum=149",
            "cleared=0",
        ]
    );
    Ok(())
}

#[test]
fn t09_dynamic_arrays_and_oob_safety() -> SimResult<()> {
    let src = r#"
module top;
  int arr[];

  initial begin
    int sum = 0;
    $display("sz0=%0d", arr.size());
    arr = new[3];
    arr[0] = 11;
    arr[1] = 22;
    arr[2] = 33;
    arr = new[5](arr);
    arr[3] = 44;
    $display("sz1=%0d v=%0d,%0d,%0d,%0d,%0d oob=%0d",
      arr.size(), arr[0], arr[1], arr[2], arr[3], arr[4], arr[99]);
    arr = new[2](arr);
    foreach (arr[i]) begin
      sum = sum + arr[i];
    end
    $display("sz2=%0d sum=%0d", arr.size(), sum);
    arr.delete();
    $display("sz3=%0d", arr.size());
    $finish;
  end
endmodule
"#;
    let (_, out) = run_sv_scalar(src, 20)?;
    let lines: Vec<&str> = out.lines().collect();
    assert_eq!(
        lines,
        vec![
            "sz0=0",
            "sz1=5 v=11,22,33,44,0 oob=0",
            "sz2=2 sum=33",
            "sz3=0",
        ]
    );
    Ok(())
}

#[test]
fn t10_associative_arrays_int_and_string_keys() -> SimResult<()> {
    let src = r#"
module top;
  int aa_int[int];
  string aa_str[string];

  initial begin
    int k;
    string sk;
    string fwd = "";
    string rev = "";

    aa_int[30] = 300;
    aa_int[10] = 100;
    aa_int[20] = 200;
    $display("inum=%0d ex20=%0d ex99=%0d", aa_int.num(), aa_int.exists(20), aa_int.exists(99));

    if (aa_int.first(k)) begin
      do begin
        $display("ik=%0d v=%0d", k, aa_int[k]);
      end while (aa_int.next(k));
    end

    aa_int.delete(20);
    $display("after_del=%0d ex20=%0d", aa_int.size(), aa_int.exists(20));

    aa_str["charlie"] = "C";
    aa_str["alpha"] = "A";
    aa_str["bravo"] = "B";
    foreach (aa_str[s]) begin
      fwd = {fwd, s, ":", aa_str[s], ","};
    end
    if (aa_str.last(sk)) begin
      do begin
        rev = {rev, sk, ","};
      end while (aa_str.prev(sk));
    end
    $display("fwd=%s", fwd);
    $display("rev=%s", rev);
    aa_str.delete();
    $display("scleared=%0d", aa_str.num());
    $finish;
  end
endmodule
"#;
    let (_, out) = run_sv_scalar(src, 20)?;
    let lines: Vec<&str> = out.lines().collect();
    assert_eq!(
        lines,
        vec![
            "inum=3 ex20=1 ex99=0",
            "ik=10 v=100",
            "ik=20 v=200",
            "ik=30 v=300",
            "after_del=2 ex20=0",
            "fwd=alpha:A,bravo:B,charlie:C,",
            "rev=charlie,bravo,alpha,",
            "scleared=0",
        ]
    );
    Ok(())
}

#[test]
fn t11_string_operations_and_formatting() -> SimResult<()> {
    let src = r#"
module top;
  string a = "Hello";
  string b = "World";
  string c;
  string num_s;
  string fmt_s;

  initial begin
    c = {a, "_", b};
    $display("cat=%s len=%0d rep=%s", c, c.len(), {3{"ab"}});
    $display("up=%s lo=%s sub=%s", c.toupper(), c.tolower(), c.substr(6, 10));
    $display("cmp=%0d/%0d/%0d icmp=%0d",
      a.compare("Hello"), a.compare("World"), b.compare("Hello"), a.icompare("hELLo"));
    $display("rel eq=%0d ne=%0d lt=%0d", (a == "Hello"), (a != b), (a < b));
    num_s.itoa(-42);
    $display("itoa=%s atoi=%0d atohex=%0d", num_s, num_s.atoi(), "1f".atohex());
    fmt_s = $sformatf("id=%0d name=%s hex=%0h", 7, a, 8'h5a);
    $display("sformatf=%s", fmt_s);
    $sformat(c, "[%s:%0d]", b, 99);
    $strobe("strobe=%s", c);
    #1;
    $finish;
  end
endmodule
"#;
    let (_, out) = run_sv_scalar(src, 20)?;
    let lines: Vec<&str> = out.lines().collect();
    assert_eq!(
        lines,
        vec![
            "cat=Hello_World len=11 rep=ababab",
            "up=HELLO_WORLD lo=hello_world sub=World",
            "cmp=0/-1/1 icmp=0",
            "rel eq=1 ne=1 lt=1",
            "itoa=-42 atoi=-42 atohex=31",
            "sformatf=id=7 name=Hello hex=5a",
            "strobe=[World:99]",
        ]
    );
    Ok(())
}

#[test]
fn t12_class_oop_inheritance_virtual_static_extern_param_cast() -> SimResult<()> {
    let src = r#"
class Base;
  static int count = 0;
  int id;

  function new(int i = 0);
    this.id = i;
    count = count + 1;
  endfunction

  static function int get_count();
    return count;
  endfunction

  virtual function string kind();
    return "Base";
  endfunction

  function string non_virt();
    return "BaseNV";
  endfunction

  extern function int score();

  task delayed_bump(int delta);
    #2;
    this.id = this.id + delta;
  endtask
endclass

function int Base::score();
  return this.id * 10;
endfunction

class Derived extends Base;
  int extra;

  function new(int i, int e);
    super.new(i);
    this.extra = e;
  endfunction

  virtual function string kind();
    return {super.kind(), "+Derived"};
  endfunction

  function string non_virt();
    return "DerivedNV";
  endfunction
endclass

class Box #(type T = int, int TAG = 1);
  T payload;
  function new(T p);
    payload = p;
  endfunction
  function int get_tag();
    return TAG;
  endfunction
endclass

module top;
  Base b, b_alias, b_copy;
  Derived d, d2;
  Box #(int, 7) bi;
  Box #(string, 9) bs;
  int ok1, ok2;

  initial begin
    $display("null_chk=%0d", (b == null));
    d = new(5, 99);
    b = d;
    b_alias = b;
    $display("virt=%s nv=%s score=%0d cnt=%0d", b.kind(), b.non_virt(), b.score(), Base::get_count());

    // Blocking task inside class + aliasing check.
    b.delayed_bump(3);
    $display("bumped t=%0t id=%0d alias_id=%0d", $time, d.id, b_alias.id);

    // Shallow copy `new src` produces distinct object.
    b_copy = new b;
    b_copy.id = 77;
    $display("copy=%0d orig=%0d", b_copy.id, b.id);

    // `$cast` function form (valid & invalid).
    ok1 = $cast(d2, b);
    b_copy = new(1);
    ok2 = $cast(d2, b_copy);
    $display("cast ok1=%0d extra=%0d ok2=%0d", ok1, d2.extra, ok2);

    // Parameterized class specializations.
    bi = new(123);
    bs = new("pkt");
    $display("box_i=%0d/%0d box_s=%s/%0d", bi.payload, bi.get_tag(), bs.payload, bs.get_tag());
    $finish;
  end
endmodule
"#;
    let (_, out) = run_sv_scalar(src, 50)?;
    let lines: Vec<&str> = out.lines().collect();
    assert_eq!(
        lines,
        vec![
            "null_chk=1",
            "virt=Base+Derived nv=BaseNV score=50 cnt=1",
            "bumped t=2 id=8 alias_id=8",
            "copy=77 orig=8",
            "cast ok1=1 extra=99 ok2=0",
            "box_i=123/7 box_s=pkt/9",
        ]
    );

    // Negative test 1: null handle dereference raises Runtime error.
    let null_obj = r"
class C; int x; endclass
module top;
  C c;
  initial begin c.x = 1; end
endmodule
";
    assert!(matches!(
        run_sv_scalar(null_obj, 10),
        Err(SimError::Runtime(_))
    ));

    // Negative test 2: task-form `$cast` failure raises Runtime error.
    let bad_cast = r"
class A; int x; endclass
class B extends A; int y; endclass
module top;
  A a;
  B b;
  initial begin
    a = new();
    $cast(b, a);
  end
endmodule
";
    assert!(matches!(
        run_sv_scalar(bad_cast, 10),
        Err(SimError::Runtime(_))
    ));

    // Negative test 3: randomization / constraints / covergroup explicitly rejected (out of scope).
    let with_rand = r"
class R;
  rand int x;
endclass
module top;
  R r;
  initial begin r = new(); end
endmodule
";
    assert!(matches!(
        run_sv_scalar(with_rand, 10),
        Err(SimError::UnsupportedConstruct(_))
    ));

    let with_randomize = r"
class R;
  int x;
endclass
module top;
  R r;
  initial begin
    r = new();
    void'(r.randomize());
  end
endmodule
";
    assert!(matches!(
        run_sv_scalar(with_randomize, 10),
        Err(SimError::UnsupportedConstruct(_))
    ));
    Ok(())
}

#[test]
fn t13_e2e_directed_tb_dut_interface_clocking_oop_mailbox_semaphore_fork() -> SimResult<()> {
    let src = r#"
interface regbus_if(input logic clk);
  logic       valid = 1'b0;
  logic       we    = 1'b0;
  logic [3:0] addr  = 4'h0;
  logic [15:0] wdata = 16'h0000;
  logic [15:0] rdata;
  logic       rvalid;

  modport dut (input clk, valid, we, addr, wdata, output rdata, rvalid);
  modport tb  (input clk, rdata, rvalid, output valid, we, addr, wdata);

  clocking drv_cb @(posedge clk);
    default input #1step output #0;
    output valid, we, addr, wdata;
  endclocking

  clocking mon_cb @(posedge clk);
    default input #1step output #0;
    input valid, we, addr, wdata, rdata, rvalid;
  endclocking
endinterface

module regfile_dut(regbus_if.dut bus);
  logic [15:0] mem [0:15];
  integer k;
  initial begin
    for (k = 0; k < 16; k = k + 1) mem[k] = 16'h0000;
    bus.rdata = 16'h0000;
    bus.rvalid = 1'b0;
  end

  always_ff @(posedge bus.clk) begin
    bus.rvalid <= 1'b0;
    if (bus.valid) begin
      if (bus.we) begin
        mem[bus.addr] <= bus.wdata;
      end else begin
        bus.rdata <= mem[bus.addr];
        bus.rvalid <= 1'b1;
      end
    end
  end
endmodule

class BaseTx;
  static int created = 0;
  int seq_id;
  function new(int id);
    this.seq_id = id;
    created = created + 1;
  endfunction
  virtual function string describe();
    return $sformatf("seq=%0d", seq_id);
  endfunction
endclass

class BusTx extends BaseTx;
  bit       is_write;
  bit [3:0] addr;
  bit [15:0] data;

  function new(int id, bit w, bit [3:0] a, bit [15:0] d);
    super.new(id);
    this.is_write = w;
    this.addr = a;
    this.data = d;
  endfunction

  virtual function string describe();
    return $sformatf("%s %s a=%0h d=%0h", super.describe(), is_write ? "WR" : "RD", addr, data);
  endfunction
endclass

class Driver;
  virtual regbus_if vif;
  mailbox #(BusTx) mbx;
  semaphore lock;

  function new(virtual regbus_if v, mailbox #(BusTx) m, semaphore s);
    this.vif = v;
    this.mbx = m;
    this.lock = s;
  endfunction

  task run();
    BusTx tx;
    forever begin
      mbx.get(tx);
      lock.get(1);
      @(vif.drv_cb);
      vif.drv_cb.valid <= 1'b1;
      vif.drv_cb.we    <= tx.is_write;
      vif.drv_cb.addr  <= tx.addr;
      vif.drv_cb.wdata <= tx.data;
      @(vif.drv_cb);
      vif.drv_cb.valid <= 1'b0;
      vif.drv_cb.we    <= 1'b0;
      lock.put(1);
    end
  endtask
endclass

class Monitor;
  virtual regbus_if vif;
  mailbox #(BusTx) out_mbx;

  function new(virtual regbus_if v, mailbox #(BusTx) m);
    this.vif = v;
    this.out_mbx = m;
  endfunction

  task run();
    int seen = 0;
    forever begin
      @(vif.mon_cb);
      if (vif.mon_cb.rvalid === 1'b1) begin
        BusTx obs = new(seen, 1'b0, 4'h0, vif.mon_cb.rdata);
        seen = seen + 1;
        out_mbx.put(obs);
      end
    end
  endtask
endclass

class Scoreboard;
  mailbox #(BusTx) mon_mbx;
  bit [15:0] ref_model[int];
  bit [15:0] exp_q[$];
  int checked = 0;
  int mismatches = 0;
  event all_done;

  function new(mailbox #(BusTx) m);
    this.mon_mbx = m;
  endfunction

  function void expect_write(bit [3:0] a, bit [15:0] d);
    ref_model[a] = d;
  endfunction

  function void expect_read(bit [3:0] a);
    bit [15:0] exp = ref_model.exists(a) ? ref_model[a] : 16'h0000;
    exp_q.push_back(exp);
  endfunction

  task run(int target_reads);
    BusTx obs;
    while (checked < target_reads) begin
      mon_mbx.get(obs);
      bit [15:0] exp = exp_q.pop_front();
      if (obs.data !== exp) begin
        mismatches = mismatches + 1;
      end
      checked = checked + 1;
    end
    -> all_done;
  endtask
endclass

module top;
  logic clk = 0;
  always #5 clk = ~clk;

  regbus_if u_if(.clk(clk));
  regfile_dut u_dut(.bus(u_if.dut));

  mailbox #(BusTx) drv_mbx;
  mailbox #(BusTx) mon_mbx;
  semaphore bus_lock;
  Driver drv;
  Monitor mon;
  Scoreboard scb;

  initial begin
    BusTx tx;
    drv_mbx = new(4);
    mon_mbx = new();
    bus_lock = new(1);
    drv = new(u_if, drv_mbx, bus_lock);
    mon = new(u_if, mon_mbx);
    scb = new(mon_mbx);

    fork
      drv.run();
      mon.run();
      scb.run(4);
    join_none

    // Directed stimulus: 4 writes followed by 4 reads.
    for (int i = 0; i < 4; i++) begin
      bit [3:0] a = i + 4'h2;
      bit [15:0] d = 16'h1000 + (i * 16'h0111);
      tx = new(i, 1'b1, a, d);
      scb.expect_write(a, d);
      drv_mbx.put(tx);
    end
    for (int i = 0; i < 4; i++) begin
      bit [3:0] a = i + 4'h2;
      tx = new(10 + i, 1'b0, a, 16'h0000);
      scb.expect_read(a);
      drv_mbx.put(tx);
    end

    wait (scb.all_done.triggered);
    $display("E2E checked=%0d mismatches=%0d created=%0d rem_q=%0d",
      scb.checked, scb.mismatches, BaseTx::created, scb.exp_q.size());
    $finish;
  end
endmodule
"#;
    let (_, scalar_out) = run_sv_scalar(src, 1000)?;
    assert_eq!(
        scalar_out.trim(),
        "E2E checked=4 mismatches=0 created=12 rem_q=0"
    );

    // Verify `CpuScalar == CpuParallel` determinism on combined RTL + HVL testbench.
    #[cfg(feature = "parallel")]
    {
        let par_out = run_sv_parallel(src, 1000)?;
        assert_eq!(scalar_out, par_out, "CpuScalar vs CpuParallel mismatch!");
    }

    // Verify `Simulator::what_if` snapshot/rollback soundness on HVL state.
    let opts = SimOptions {
        frontend: FrontendInputs {
            sources: vec![("e2e_hvl.sv".to_string(), src.to_string())],
            ..FrontendInputs::default()
        },
        ..SimOptions::default()
    };
    let mut sim = Simulator::from_options(&opts)?;
    let _ = sim.run_until(40)?;
    let addr_sig = sim
        .design()
        .signal_by_path("top.u_if.addr")
        .ok_or_else(|| SimError::Runtime("missing top.u_if.addr".to_string()))?;
    let baseline_val = sim.read_signal(addr_sig);
    let probe = sim.what_if(&[], 100)?;
    assert!(probe.end_time >= 40);
    // Baseline simulator must remain rolled back to t=40 with identical state.
    assert_eq!(sim.status().time, 40);
    assert_eq!(sim.read_signal(addr_sig), baseline_val);
    let _ = sim.run_until(1000)?;
    assert_eq!(
        sim.stdout().trim(),
        "E2E checked=4 mismatches=0 created=12 rem_q=0"
    );
    Ok(())
}

#[test]
fn t14_edge_cases_rebind_vif_pkg_class_input_skew_loops_and_descendant_disable() -> SimResult<()> {
    let src = r#"
package tb_pkg;
  class Counter;
    static int total = 0;
    int val;
    function new(int init_v = 0);
      val = init_v;
      total = total + 1;
    endfunction
    function int add(int d);
      val = val + d;
      return val;
    endfunction
    static function int get_total();
      return total;
    endfunction
  endclass
endpackage

interface ch_if(input logic clk);
  logic [7:0] data = 8'h00;

  clocking cb @(posedge clk);
    input #2 data;
  endclocking

  function automatic logic [7:0] tag_val(input logic [7:0] base);
    return data + base;
  endfunction
endinterface

module top;
  import tb_pkg::*;

  logic clk = 0;
  always #5 clk = ~clk;

  ch_if ch0(.clk(clk));
  ch_if ch1(.clk(clk));

  virtual ch_if vif;
  int bv_aa[bit [7:0]];
  string s = "abcd";
  int descendant_ran = 0;

  initial begin
    Counter c;
    string hx, bn;
    int acc = 0;

    // 1. Dynamic rebinding of virtual interface across two distinct interface instances.
    ch0.data = 8'h10;
    ch1.data = 8'h20;
    #1;
    vif = ch0;
    $display("vif0=%h/%h", vif.data, vif.tag_val(8'h01));
    vif = ch1;
    $display("vif1=%h/%h", vif.data, vif.tag_val(8'h02));

    // 2. Positive input skew (`input #2 data`): at t=3 data=0x33, at t=4 data=0x44,
    //    posedge clk at t=5 samples t-2 = t=3 -> MUST observe 0x33!
    #2; // t = 3
    ch0.data = 8'h33;
    #1; // t = 4
    ch0.data = 8'h44;
    @(ch0.cb); // t = 5
    $display("skew_in=%h raw=%h", ch0.cb.data, ch0.data);

    // 3. Package class + static method + bit-vector associative array + string putc/getc/hextoa/bintoa.
    c = new(10);
    $display("pkg=%0d/%0d", c.add(5), tb_pkg::Counter::get_total());
    bv_aa[8'hff] = 255;
    bv_aa[8'h01] = 1;
    $display("bvaa=%0d/%0d/%0d", bv_aa.size(), bv_aa[8'h01], bv_aa[8'hff]);
    s.putc(1, 8'h5A); // 'Z'
    hx.hextoa(255);
    bn.bintoa(10);
    $display("str=%s getc=%0d hx=%s bn=%s", s, s.getc(1), hx, bn);

    // 4. `break` and `continue` in `for` loop.
    for (int i = 0; i < 10; i++) begin
      if (i == 2) continue;
      if (i == 5) break;
      acc = acc + i;
    end
    $display("loop_acc=%0d", acc);

    // 5. Nested `fork` descendant termination via `disable fork`.
    fork
      begin
        #1;
      end
      begin
        fork
          begin
            #20;
            descendant_ran = 1;
          end
        join_none
        #30;
      end
    join_any
    disable fork;
    #40;
    $display("desc=%0d", descendant_ran);
    $finish;
  end
endmodule
"#;
    let (_, out) = run_sv_scalar(src, 200)?;
    let lines: Vec<&str> = out.lines().collect();
    assert_eq!(
        lines,
        vec![
            "vif0=10/11",
            "vif1=20/22",
            "skew_in=33 raw=44",
            "pkg=15/1",
            "bvaa=2/1/255",
            "str=aZcd getc=90 hx=ff bn=1010",
            "loop_acc=8",
            "desc=0",
        ]
    );
    Ok(())
}

// =============================================================================
// share/uvm/uvm_pkg.sv — Clean-Room Pure-SV IEEE 1800.2 / UVM 1.2 Core Package
// =============================================================================
// Self-contained pure SystemVerilog UVM 1.2 execution foundation for `sv++`.
// Auto-discovered via `-uvm` or `-I share/uvm`.

package uvm_pkg;

  typedef enum int {
    UVM_NONE   = 0,
    UVM_LOW    = 100,
    UVM_MEDIUM = 200,
    UVM_HIGH   = 300,
    UVM_FULL   = 400,
    UVM_DEBUG  = 500
  } uvm_verbosity;

  typedef enum bit {
    UVM_PASSIVE = 0,
    UVM_ACTIVE  = 1
  } uvm_active_passive_enum;

  // Forward declarations
  typedef class uvm_object;
  typedef class uvm_object_wrapper;
  typedef class uvm_component;
  typedef class uvm_phase;
  typedef class uvm_factory;
  typedef class uvm_root;

  // ---------------------------------------------------------------------------
  // Reporting Server & Global Reporting Functions
  // ---------------------------------------------------------------------------
  class uvm_report_server;
    static uvm_report_server m_inst;
    int m_info_count;
    int m_warning_count;
    int m_error_count;
    int m_fatal_count;
    int m_max_verbosity;

    function new();
      m_info_count = 0;
      m_warning_count = 0;
      m_error_count = 0;
      m_fatal_count = 0;
      m_max_verbosity = 200;
    endfunction

    static function uvm_report_server get_server();
      if (m_inst == null) begin
        m_inst = new();
      end
      return m_inst;
    endfunction

    function int get_severity_count(int sev);
      if (sev == 0) return m_info_count;
      if (sev == 1) return m_warning_count;
      if (sev == 2) return m_error_count;
      return m_fatal_count;
    endfunction

    function void report_summary();
      $display("--- UVM Report Summary ---");
      $display("UVM_INFO    : %0d", m_info_count);
      $display("UVM_WARNING : %0d", m_warning_count);
      $display("UVM_ERROR   : %0d", m_error_count);
      $display("UVM_FATAL   : %0d", m_fatal_count);
    endfunction
  endclass

  function void uvm_report_info(string id, string message, int verbosity = 200);
    uvm_report_server srv;
    srv = uvm_report_server::get_server();
    if (verbosity <= srv.m_max_verbosity) begin
      srv.m_info_count = srv.m_info_count + 1;
      $display("UVM_INFO @ %0t [%s] %s", $time, id, message);
    end
  endfunction

  function void uvm_report_warning(string id, string message);
    uvm_report_server srv;
    srv = uvm_report_server::get_server();
    srv.m_warning_count = srv.m_warning_count + 1;
    $display("UVM_WARNING @ %0t [%s] %s", $time, id, message);
  endfunction

  function void uvm_report_error(string id, string message);
    uvm_report_server srv;
    srv = uvm_report_server::get_server();
    srv.m_error_count = srv.m_error_count + 1;
    $display("UVM_ERROR @ %0t [%s] %s", $time, id, message);
  endfunction

  function void uvm_report_fatal(string id, string message);
    uvm_report_server srv;
    srv = uvm_report_server::get_server();
    srv.m_fatal_count = srv.m_fatal_count + 1;
    $display("UVM_FATAL @ %0t [%s] %s", $time, id, message);
    $fatal(1, "UVM_FATAL");
  endfunction

  // ---------------------------------------------------------------------------
  // Base Object & Factory Wrapper
  // ---------------------------------------------------------------------------
  class uvm_object;
    string m_leaf_name;

    function new(string name = "");
      m_leaf_name = name;
    endfunction

    virtual function string get_name();
      return m_leaf_name;
    endfunction

    virtual function string get_full_name();
      return m_leaf_name;
    endfunction

    virtual function string get_type_name();
      return "uvm_object";
    endfunction

    virtual function uvm_object_wrapper get_object_type();
      return null;
    endfunction

    virtual function string convert2string();
      return m_leaf_name;
    endfunction
  endclass

  class uvm_object_wrapper;
    virtual function uvm_object create_object(string name = "");
      return null;
    endfunction

    virtual function uvm_component create_component(string name, uvm_component parent);
      return null;
    endfunction

    virtual function string get_type_name();
      return "";
    endfunction
  endclass

  // ---------------------------------------------------------------------------
  // UVM Factory (Registration, Type Overrides, Object & Component Creation)
  // ---------------------------------------------------------------------------
  class uvm_factory;
    static uvm_factory m_inst;
    uvm_object_wrapper m_type_names[string];
    uvm_object_wrapper m_type_overrides[string];

    function new();
    endfunction

    static function uvm_factory get();
      if (m_inst == null) begin
        m_inst = new();
      end
      return m_inst;
    endfunction

    function void register(uvm_object_wrapper obj);
      string tname;
      if (obj == null) return;
      tname = obj.get_type_name();
      if (tname != "") begin
        m_type_names[tname] = obj;
      end
    endfunction

    function void set_type_override_by_type(uvm_object_wrapper original_type,
                                            uvm_object_wrapper override_type,
                                            bit replace = 1);
      string orig_name;
      if (original_type == null || override_type == null) return;
      orig_name = original_type.get_type_name();
      if (replace || !m_type_overrides.exists(orig_name)) begin
        m_type_overrides[orig_name] = override_type;
      end
    endfunction

    function void set_type_override_by_name(string original_type_name,
                                            string override_type_name,
                                            bit replace = 1);
      if (m_type_names.exists(override_type_name)) begin
        if (replace || !m_type_overrides.exists(original_type_name)) begin
          m_type_overrides[original_type_name] = m_type_names[override_type_name];
        end
      end
    endfunction

    function uvm_object_wrapper find_override_by_type(uvm_object_wrapper requested_type);
      string cur_name;
      uvm_object_wrapper cur;
      int guard;
      cur = requested_type;
      for (guard = 0; guard < 16; guard = guard + 1) begin
        if (cur == null) return null;
        cur_name = cur.get_type_name();
        if (m_type_overrides.exists(cur_name)) begin
          cur = m_type_overrides[cur_name];
        end else begin
          return cur;
        end
      end
      return cur;
    endfunction

    function uvm_object create_object_by_type(uvm_object_wrapper requested_type,
                                              string parent_inst_path = "",
                                              string name = "");
      uvm_object_wrapper eff;
      eff = find_override_by_type(requested_type);
      if (eff == null) return null;
      return eff.create_object(name);
    endfunction

    function uvm_component create_component_by_type(uvm_object_wrapper requested_type,
                                                    string parent_inst_path = "",
                                                    string name = "",
                                                    uvm_component parent = null);
      uvm_object_wrapper eff;
      eff = find_override_by_type(requested_type);
      if (eff == null) return null;
      return eff.create_component(name, parent);
    endfunction

    function uvm_component create_component_by_name(string requested_type_name,
                                                    string parent_inst_path = "",
                                                    string name = "",
                                                    uvm_component parent = null);
      uvm_object_wrapper w;
      if (!m_type_names.exists(requested_type_name)) begin
        return null;
      end
      w = m_type_names[requested_type_name];
      return create_component_by_type(w, parent_inst_path, name, parent);
    endfunction
  endclass

  // ---------------------------------------------------------------------------
  // Typed Factory Registries (`uvm_object_registry` & `uvm_component_registry`)
  // ---------------------------------------------------------------------------
  class uvm_object_registry #(type T = uvm_object, string TNAME = "") extends uvm_object_wrapper;
    static uvm_object_registry #(T, TNAME) me = get();

    function new();
    endfunction

    virtual function uvm_object create_object(string name = "");
      T obj;
      obj = new(name);
      return obj;
    endfunction

    virtual function string get_type_name();
      return TNAME;
    endfunction

    static function uvm_object_registry #(T, TNAME) get();
      if (me == null) begin
        me = new();
        if (TNAME != "") begin
          uvm_factory f;
          f = uvm_factory::get();
          f.register(me);
        end
      end
      return me;
    endfunction

    static function T create(string name = "", uvm_component parent = null, string contxt = "");
      uvm_factory f;
      uvm_object obj;
      T res;
      f = uvm_factory::get();
      obj = f.create_object_by_type(get(), contxt, name);
      if (!$cast(res, obj)) begin
        uvm_report_fatal("FCTTYP", "Factory object create type mismatch");
      end
      return res;
    endfunction

    static function void set_type_override(uvm_object_wrapper override_type, bit replace = 1);
      uvm_factory f;
      f = uvm_factory::get();
      f.set_type_override_by_type(get(), override_type, replace);
    endfunction
  endclass

  class uvm_component_registry #(type T = uvm_component, string TNAME = "") extends uvm_object_wrapper;
    static uvm_component_registry #(T, TNAME) me = get();

    function new();
    endfunction

    virtual function uvm_component create_component(string name, uvm_component parent);
      T obj;
      obj = new(name, parent);
      return obj;
    endfunction

    virtual function string get_type_name();
      return TNAME;
    endfunction

    static function uvm_component_registry #(T, TNAME) get();
      if (me == null) begin
        me = new();
        if (TNAME != "") begin
          uvm_factory f;
          f = uvm_factory::get();
          f.register(me);
        end
      end
      return me;
    endfunction

    static function T create(string name, uvm_component parent, string contxt = "");
      uvm_factory f;
      uvm_component comp;
      T res;
      f = uvm_factory::get();
      comp = f.create_component_by_type(get(), contxt, name, parent);
      if (!$cast(res, comp)) begin
        uvm_report_fatal("FCTTYP", "Factory component create type mismatch");
      end
      return res;
    endfunction

    static function void set_type_override(uvm_object_wrapper override_type, bit replace = 1);
      uvm_factory f;
      f = uvm_factory::get();
      f.set_type_override_by_type(get(), override_type, replace);
    endfunction
  endclass

  // ---------------------------------------------------------------------------
  // Phasing & Objection Mechanism
  // ---------------------------------------------------------------------------
  class uvm_phase extends uvm_object;
    int m_objection_count;
    mailbox m_done_mb;

    function new(string name = "uvm_phase");
      super.new(name);
      m_objection_count = 0;
      m_done_mb = new();
    endfunction

    function void raise_objection(uvm_object obj, string description = "", int count = 1);
      int stale;
      if (m_objection_count <= 0) begin
        while (m_done_mb.try_get(stale)) begin
        end
      end
      m_objection_count = m_objection_count + count;
    endfunction

    function void drop_objection(uvm_object obj, string description = "", int count = 1);
      m_objection_count = m_objection_count - count;
      if (m_objection_count <= 0) begin
        m_objection_count = 0;
        void'(m_done_mb.try_put(1));
      end
    endfunction

    function int get_objection_count();
      return m_objection_count;
    endfunction

    task wait_for_done();
      int token;
      while (m_objection_count > 0) begin
        m_done_mb.get(token);
      end
    endtask
  endclass

  // ---------------------------------------------------------------------------
  // Component Base Class & Hierarchy
  // ---------------------------------------------------------------------------
  class uvm_component extends uvm_object;
    uvm_component m_parent;
    uvm_component m_children[$];
    string m_full_name;

    function new(string name, uvm_component parent);
      super.new(name);
      m_parent = parent;
      if (parent == null) begin
        m_full_name = name;
      end else begin
        string pfull;
        pfull = parent.get_full_name();
        if (pfull == "") begin
          m_full_name = name;
        end else begin
          m_full_name = {pfull, ".", name};
        end
        parent.add_child(this);
      end
    endfunction

    function void add_child(uvm_component child);
      m_children.push_back(child);
    endfunction

    virtual function uvm_component get_parent();
      return m_parent;
    endfunction

    virtual function string get_full_name();
      return m_full_name;
    endfunction

    virtual function string get_type_name();
      return "uvm_component";
    endfunction

    // Standard UVM 1.2 phase virtual hooks
    virtual function void build_phase(uvm_phase phase);
    endfunction

    virtual function void connect_phase(uvm_phase phase);
    endfunction

    virtual function void end_of_elaboration_phase(uvm_phase phase);
    endfunction

    virtual function void start_of_simulation_phase(uvm_phase phase);
    endfunction

    virtual task run_phase(uvm_phase phase);
    endtask

    virtual function void extract_phase(uvm_phase phase);
    endfunction

    virtual function void check_phase(uvm_phase phase);
    endfunction

    virtual function void report_phase(uvm_phase phase);
    endfunction

    virtual function void final_phase(uvm_phase phase);
    endfunction

    // Recursive phase traversal helpers
    function void m_do_build(uvm_phase phase);
      build_phase(phase);
      foreach (m_children[i]) begin
        m_children[i].m_do_build(phase);
      end
    endfunction

    function void m_do_connect(uvm_phase phase);
      foreach (m_children[i]) begin
        m_children[i].m_do_connect(phase);
      end
      connect_phase(phase);
    endfunction

    function void m_do_eoe(uvm_phase phase);
      foreach (m_children[i]) begin
        m_children[i].m_do_eoe(phase);
      end
      end_of_elaboration_phase(phase);
    endfunction

    function void m_do_sos(uvm_phase phase);
      foreach (m_children[i]) begin
        m_children[i].m_do_sos(phase);
      end
      start_of_simulation_phase(phase);
    endfunction

    function void m_do_extract(uvm_phase phase);
      foreach (m_children[i]) begin
        m_children[i].m_do_extract(phase);
      end
      extract_phase(phase);
    endfunction

    function void m_do_check(uvm_phase phase);
      foreach (m_children[i]) begin
        m_children[i].m_do_check(phase);
      end
      check_phase(phase);
    endfunction

    function void m_do_report(uvm_phase phase);
      foreach (m_children[i]) begin
        m_children[i].m_do_report(phase);
      end
      report_phase(phase);
    endfunction

    function void m_do_final(uvm_phase phase);
      foreach (m_children[i]) begin
        m_children[i].m_do_final(phase);
      end
      final_phase(phase);
    endfunction

    function void m_collect_subtree(uvm_root root_obj);
      root_obj.m_add_run_comp(this);
      foreach (m_children[i]) begin
        m_children[i].m_collect_subtree(root_obj);
      end
    endfunction
  endclass

  // ---------------------------------------------------------------------------
  // UVM Root & `run_test()` Orchestrator
  // ---------------------------------------------------------------------------
  class uvm_root extends uvm_component;
    static uvm_root m_inst;
    uvm_component m_run_comps[$];
    bit finish_on_completion;

    function new();
      super.new("", null);
      finish_on_completion = 1;
    endfunction

    static function uvm_root get();
      if (m_inst == null) begin
        m_inst = new();
      end
      return m_inst;
    endfunction

    function void m_add_run_comp(uvm_component c);
      m_run_comps.push_back(c);
    endfunction

    task run_test(string test_name = "");
      string tname;
      uvm_factory f;
      uvm_component top_test;
      uvm_phase ph;
      uvm_phase run_ph;
      uvm_report_server srv;

      tname = test_name;
      if ($value$plusargs("UVM_TESTNAME=%s", tname)) begin
        uvm_report_info("RNTST", {"Running test ", tname, " (from +UVM_TESTNAME)"}, UVM_NONE);
      end else if (tname != "") begin
        uvm_report_info("RNTST", {"Running test ", tname}, UVM_NONE);
      end else begin
        uvm_report_fatal("NO_TEST", "No test specified via run_test() or +UVM_TESTNAME=");
      end

      f = uvm_factory::get();
      top_test = f.create_component_by_name(tname, "", "uvm_test_top", this);
      if (top_test == null) begin
        uvm_report_fatal("BAD_TEST", {"Requested test not registered in factory: ", tname});
      end

      // 1. Build (top-down)
      ph = new("build");
      top_test.m_do_build(ph);

      // 2. Connect (bottom-up)
      ph = new("connect");
      top_test.m_do_connect(ph);

      // 3. End of elaboration (bottom-up)
      ph = new("end_of_elaboration");
      top_test.m_do_eoe(ph);

      // 4. Start of simulation (bottom-up)
      ph = new("start_of_simulation");
      top_test.m_do_sos(ph);

      // 5. Run phase (concurrent across all components, gated by objections)
      m_run_comps.delete();
      top_test.m_collect_subtree(this);
      run_ph = new("run");
      fork
        begin
          for (int i = 0; i < m_run_comps.size(); i = i + 1) begin
            uvm_component c;
            c = m_run_comps[i];
            fork
              c.run_phase(run_ph);
            join_none
          end
          // Yield to Inactive so all forked run_phase tasks execute t=0 raise_objection().
          #0;
          run_ph.wait_for_done();
          disable fork;
        end
      join

      // 6. Post-run phases (bottom-up)
      ph = new("extract");
      top_test.m_do_extract(ph);

      ph = new("check");
      top_test.m_do_check(ph);

      ph = new("report");
      top_test.m_do_report(ph);

      ph = new("final");
      top_test.m_do_final(ph);

      srv = uvm_report_server::get_server();
      srv.report_summary();

      if (finish_on_completion) begin
        $finish;
      end
    endtask
  endclass

  task run_test(string test_name = "");
    uvm_root top;
    top = uvm_root::get();
    top.run_test(test_name);
  endtask

  // ---------------------------------------------------------------------------
  // Typed Configuration Database (`uvm_config_db #(T)`)
  // ---------------------------------------------------------------------------
  class uvm_config_db #(type T = int);
    static T m_db[string];

    static function string m_make_key(string scope, string field);
      if (scope == "") return field;
      return {scope, "::", field};
    endfunction

    static function void set(uvm_component cntxt, string inst_name, string field_name, T value);
      string scope;
      string key;
      scope = inst_name;
      if (cntxt != null) begin
        string cfull;
        cfull = cntxt.get_full_name();
        if (cfull != "" && inst_name != "") begin
          scope = {cfull, ".", inst_name};
        end else if (cfull != "") begin
          scope = cfull;
        end
      end
      key = m_make_key(scope, field_name);
      m_db[key] = value;
    endfunction

    static function bit get(uvm_component cntxt, string inst_name, string field_name, inout T value);
      string scope;
      string key;
      scope = inst_name;
      if (cntxt != null) begin
        string cfull;
        cfull = cntxt.get_full_name();
        if (cfull != "" && inst_name != "") begin
          scope = {cfull, ".", inst_name};
        end else if (cfull != "") begin
          scope = cfull;
        end
      end
      // 1. Exact hierarchical scope match
      key = m_make_key(scope, field_name);
      if (m_db.exists(key)) begin
        value = m_db[key];
        return 1'b1;
      end
      // 2. Wildcard "*" global match
      key = m_make_key("*", field_name);
      if (m_db.exists(key)) begin
        value = m_db[key];
        return 1'b1;
      end
      // 3. Bare field-name match
      if (m_db.exists(field_name)) begin
        value = m_db[field_name];
        return 1'b1;
      end
      return 1'b0;
    endfunction
  endclass

  // ---------------------------------------------------------------------------
  // TLM 1.0 Analysis Ports, Imps, and Analysis FIFO
  // ---------------------------------------------------------------------------
  class uvm_tlm_if_base #(type T = int);
    virtual function void write(T t);
    endfunction
  endclass

  class uvm_analysis_imp #(type T = int, type IMP = uvm_component) extends uvm_tlm_if_base #(T);
    IMP m_imp;
    string m_name;

    function new(string name, IMP imp);
      m_name = name;
      m_imp = imp;
    endfunction

    virtual function void write(T t);
      if (m_imp != null) begin
        m_imp.write(t);
      end
    endfunction
  endclass

  class uvm_analysis_port #(type T = int) extends uvm_component;
    uvm_tlm_if_base #(T) m_subscribers[$];

    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction

    function void connect(uvm_tlm_if_base #(T) sub);
      if (sub != null) begin
        m_subscribers.push_back(sub);
      end
    endfunction

    function void write(T t);
      foreach (m_subscribers[i]) begin
        m_subscribers[i].write(t);
      end
    endfunction
  endclass

  class uvm_tlm_analysis_fifo #(type T = int) extends uvm_component;
    uvm_analysis_imp #(T, uvm_tlm_analysis_fifo #(T)) analysis_export;
    mailbox #(T) m_mb;

    function new(string name, uvm_component parent = null);
      super.new(name, parent);
      m_mb = new();
      analysis_export = new("analysis_export", this);
    endfunction

    virtual function void write(T t);
      void'(m_mb.try_put(t));
    endfunction

    task get(output T t);
      m_mb.get(t);
    endtask

    function bit try_get(output T t);
      return m_mb.try_get(t);
    endfunction

    function int used();
      return m_mb.num();
    endfunction
  endclass

  // ---------------------------------------------------------------------------
  // Sequence Item, Sequencer Pull Channel, Sequence & Standard Components
  // ---------------------------------------------------------------------------
  class uvm_sequence_item extends uvm_object;
    function new(string name = "uvm_sequence_item");
      super.new(name);
    endfunction
  endclass

  class uvm_seq_item_pull_imp #(type REQ = uvm_sequence_item, type RSP = REQ);
    mailbox #(REQ) m_req_mb;
    mailbox m_done_mb;

    function new();
      m_req_mb = new();
      m_done_mb = new();
    endfunction

    task send_request(REQ req);
      int ack;
      m_req_mb.put(req);
      m_done_mb.get(ack);
    endtask

    task get_next_item(output REQ req);
      m_req_mb.get(req);
    endtask

    function void item_done();
      void'(m_done_mb.try_put(1));
    endfunction
  endclass

  class uvm_seq_item_pull_port #(type REQ = uvm_sequence_item, type RSP = REQ);
    uvm_seq_item_pull_imp #(REQ, RSP) m_imp;
    string m_name;

    function new(string name = "seq_item_port");
      m_name = name;
      m_imp = null;
    endfunction

    function void connect(uvm_seq_item_pull_imp #(REQ, RSP) imp);
      m_imp = imp;
    endfunction

    task get_next_item(output REQ req);
      if (m_imp != null) begin
        m_imp.get_next_item(req);
      end
    endtask

    function void item_done();
      if (m_imp != null) begin
        m_imp.item_done();
      end
    endfunction
  endclass

  class uvm_sequencer #(type REQ = uvm_sequence_item, type RSP = REQ) extends uvm_component;
    uvm_seq_item_pull_imp #(REQ, RSP) seq_item_export;

    function new(string name, uvm_component parent);
      super.new(name, parent);
      seq_item_export = new();
    endfunction

    virtual function string get_type_name();
      return "uvm_sequencer";
    endfunction
  endclass

  class uvm_sequence #(type REQ = uvm_sequence_item, type RSP = REQ) extends uvm_object;
    uvm_sequencer #(REQ, RSP) m_sequencer;

    function new(string name = "uvm_sequence");
      super.new(name);
    endfunction

    virtual task body();
    endtask

    task start(uvm_sequencer #(REQ, RSP) seqr);
      m_sequencer = seqr;
      body();
    endtask

    task start_item(REQ item);
    endtask

    task finish_item(REQ item);
      if (m_sequencer != null) begin
        m_sequencer.seq_item_export.send_request(item);
      end
    endtask
  endclass

  class uvm_driver #(type REQ = uvm_sequence_item, type RSP = REQ) extends uvm_component;
    uvm_seq_item_pull_port #(REQ, RSP) seq_item_port;
    REQ req;

    function new(string name, uvm_component parent);
      super.new(name, parent);
      seq_item_port = new("seq_item_port");
    endfunction

    virtual function string get_type_name();
      return "uvm_driver";
    endfunction
  endclass

  class uvm_monitor extends uvm_component;
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction

    virtual function string get_type_name();
      return "uvm_monitor";
    endfunction
  endclass

  class uvm_scoreboard extends uvm_component;
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction

    virtual function string get_type_name();
      return "uvm_scoreboard";
    endfunction
  endclass

  class uvm_agent extends uvm_component;
    uvm_active_passive_enum is_active;

    function new(string name, uvm_component parent);
      super.new(name, parent);
      is_active = UVM_ACTIVE;
    endfunction

    virtual function string get_type_name();
      return "uvm_agent";
    endfunction
  endclass

  class uvm_env extends uvm_component;
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction

    virtual function string get_type_name();
      return "uvm_env";
    endfunction
  endclass

  class uvm_test extends uvm_component;
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction

    virtual function string get_type_name();
      return "uvm_test";
    endfunction
  endclass

endpackage

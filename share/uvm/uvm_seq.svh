// =============================================================================
// share/uvm/uvm_seq.svh — UVM 1.2 Sequence / Sequencer Arbitration & Handshake
// =============================================================================
// Included inside `package uvm_pkg;` by `share/uvm/uvm_pkg.sv`.
// Provides:
//   - `uvm_sequencer_arb_mode` (`UVM_SEQ_ARB_FIFO`, `UVM_SEQ_ARB_WEIGHTED`,
//     `UVM_SEQ_ARB_RANDOM`, `UVM_SEQ_ARB_STRICT_FIFO`, `UVM_SEQ_ARB_STRICT_RANDOM`)
//   - `uvm_sequence_item` with transaction/sequence IDs & `set_id_info()`
//   - `uvm_sequencer_base` with multi-sequence arbitration, priorities,
//     `lock()`/`unlock()`, `grab()`/`ungrab()`, and RAL execution hook
//   - `uvm_seq_item_pull_imp`, `uvm_seq_item_pull_port`, `uvm_sequencer #(REQ, RSP)`,
//     `uvm_sequence_base`, `uvm_sequence #(REQ, RSP)`, and `uvm_driver #(REQ, RSP)`
// =============================================================================

  typedef enum int {
    UVM_SEQ_ARB_FIFO          = 0,
    UVM_SEQ_ARB_WEIGHTED      = 1,
    UVM_SEQ_ARB_RANDOM        = 2,
    UVM_SEQ_ARB_STRICT_FIFO   = 3,
    UVM_SEQ_ARB_STRICT_RANDOM = 4,
    UVM_SEQ_ARB_USER          = 5
  } uvm_sequencer_arb_mode;

  typedef class uvm_sequence_base;
  typedef class uvm_sequencer_base;
  typedef class uvm_sequencer;
  typedef class uvm_sequence;

  // ---------------------------------------------------------------------------
  // Sequence Item Base Class
  // ---------------------------------------------------------------------------
  class uvm_sequence_item extends uvm_object;
    int m_transaction_id;
    int m_sequence_id;
    uvm_sequence_base m_parent_sequence;

    function new(string name = "uvm_sequence_item");
      super.new(name);
      m_transaction_id = -1;
      m_sequence_id = -1;
      m_parent_sequence = null;
    endfunction

    function void set_transaction_id(int id);
      m_transaction_id = id;
    endfunction

    function int get_transaction_id();
      return m_transaction_id;
    endfunction

    function void set_sequence_id(int id);
      m_sequence_id = id;
    endfunction

    function int get_sequence_id();
      return m_sequence_id;
    endfunction

    function void set_id_info(uvm_sequence_item item);
      if (item != null) begin
        m_transaction_id = item.get_transaction_id();
        m_sequence_id = item.get_sequence_id();
      end
    endfunction

    function void set_parent_sequence(uvm_sequence_base parent);
      m_parent_sequence = parent;
    endfunction

    function uvm_sequence_base get_parent_sequence();
      return m_parent_sequence;
    endfunction
  endclass

  // ---------------------------------------------------------------------------
  // Internal Arbitration Queue Request Entry
  // ---------------------------------------------------------------------------
  class uvm_arb_request;
    int seq_id;
    int priority_val;
    int req_order;
    mailbox grant_mb;

    function new(int sid, int prio, int order);
      seq_id = sid;
      priority_val = prio;
      req_order = order;
      grant_mb = new();
    endfunction
  endclass

  // ---------------------------------------------------------------------------
  // Internal Lock / Grab Waiter Entry
  // ---------------------------------------------------------------------------
  class uvm_lock_waiter;
    int seq_id;
    bit is_grab;
    mailbox wake_mb;

    function new(int sid, bit grab_flag);
      seq_id = sid;
      is_grab = grab_flag;
      wake_mb = new();
    endfunction
  endclass

  // ---------------------------------------------------------------------------
  // Sequence Base Class (Non-Parameterized Handle for Arbitration / RAL)
  // ---------------------------------------------------------------------------
  class uvm_sequence_base extends uvm_sequence_item;
    int m_priority;
    int m_next_txn_id;
    uvm_sequencer_base m_base_sequencer;

    function new(string name = "uvm_sequence_base");
      super.new(name);
      m_priority = 100;
      m_next_txn_id = 1;
      m_base_sequencer = null;
    endfunction

    function void set_priority(int value);
      m_priority = value;
    endfunction

    function int get_priority();
      return m_priority;
    endfunction

    virtual task body();
    endtask

    virtual task pre_body();
    endtask

    virtual task post_body();
    endtask
  endclass

  // ---------------------------------------------------------------------------
  // Sequencer Base Class (Arbitration, Priorities, Lock/Grab, RAL Hook)
  // ---------------------------------------------------------------------------
  class uvm_sequencer_base extends uvm_component;
    uvm_sequencer_arb_mode m_arb_mode;
    int m_next_seq_id;
    int m_req_counter;
    int m_arb_seed;
    bit m_grant_busy;
    int m_granted_seq_id;

    uvm_arb_request m_arb_q[$];
    int m_lock_list[$];
    uvm_lock_waiter m_lock_waiters[$];
    mailbox m_arb_wake_mb;

    function new(string name, uvm_component parent);
      super.new(name, parent);
      m_arb_mode = UVM_SEQ_ARB_FIFO;
      m_next_seq_id = 1;
      m_req_counter = 0;
      m_arb_seed = 32'h1357_2468;
      m_grant_busy = 1'b0;
      m_granted_seq_id = -1;
      m_arb_wake_mb = new();
    endfunction

    function void set_arbitration(uvm_sequencer_arb_mode val);
      m_arb_mode = val;
    endfunction

    function uvm_sequencer_arb_mode get_arbitration();
      return m_arb_mode;
    endfunction

    function int m_alloc_seq_id();
      int sid;
      sid = m_next_seq_id;
      m_next_seq_id = m_next_seq_id + 1;
      return sid;
    endfunction

    function int m_next_rand_nonneg();
      m_arb_seed = (m_arb_seed * 1103515245 + 12345) & 32'h7fff_ffff;
      return m_arb_seed;
    endfunction

    function bit is_locked_by_other(int seq_id);
      if (m_lock_list.size() == 0) return 1'b0;
      return (m_lock_list[0] != seq_id);
    endfunction

    function bit has_lock(uvm_sequence_base seq);
      if (seq == null || m_lock_list.size() == 0) return 1'b0;
      return (m_lock_list[0] == seq.get_sequence_id());
    endfunction

    function bit is_blocked(uvm_sequence_base seq);
      if (seq == null) return 1'b0;
      return is_locked_by_other(seq.get_sequence_id());
    endfunction

    function void m_promote_lock_waiters();
      if (m_grant_busy || m_lock_list.size() > 0) return;
      if (m_lock_waiters.size() == 0) return;
      // Prefer first grab waiter if any, else first lock waiter (FIFO).
      int pick;
      uvm_lock_waiter w;
      pick = 0;
      for (int i = 0; i < m_lock_waiters.size(); i = i + 1) begin
        if (m_lock_waiters[i].is_grab) begin
          pick = i;
          break;
        end
      end
      w = m_lock_waiters[pick];
      m_lock_waiters.delete(pick);
      if (w.is_grab) begin
        m_lock_list.push_front(w.seq_id);
      end else begin
        m_lock_list.push_back(w.seq_id);
      end
      void'(w.wake_mb.try_put(1));
      void'(m_arb_wake_mb.try_put(1));
    endfunction

    task m_lock_seq(int sid);
      if (sid <= 0) return;
      if (m_lock_list.size() > 0 && m_lock_list[0] == sid) return;
      if (m_lock_list.size() == 0 && !m_grant_busy && m_lock_waiters.size() == 0) begin
        m_lock_list.push_back(sid);
        return;
      end
      begin
        uvm_lock_waiter w;
        int tok;
        w = new(sid, 1'b0);
        m_lock_waiters.push_back(w);
        void'(m_arb_wake_mb.try_put(1));
        w.wake_mb.get(tok);
      end
    endtask

    task m_grab_seq(int sid);
      if (sid <= 0) return;
      if (m_lock_list.size() > 0 && m_lock_list[0] == sid) return;
      if (m_lock_list.size() == 0 && !m_grant_busy) begin
        m_lock_list.push_front(sid);
        return;
      end
      begin
        uvm_lock_waiter w;
        int tok;
        w = new(sid, 1'b1);
        m_lock_waiters.push_front(w);
        void'(m_arb_wake_mb.try_put(1));
        w.wake_mb.get(tok);
      end
    endtask

    function void m_unlock_seq(int sid);
      int idx;
      idx = -1;
      for (int i = 0; i < m_lock_list.size(); i = i + 1) begin
        if (m_lock_list[i] == sid) begin
          idx = i;
          break;
        end
      end
      if (idx >= 0) begin
        m_lock_list.delete(idx);
      end
      m_promote_lock_waiters();
      void'(m_arb_wake_mb.try_put(1));
    endfunction

    task lock(uvm_sequence_base seq);
      if (seq != null) begin
        m_lock_seq(seq.get_sequence_id());
      end
    endtask

    task grab(uvm_sequence_base seq);
      if (seq != null) begin
        m_grab_seq(seq.get_sequence_id());
      end
    endtask

    function void unlock(uvm_sequence_base seq);
      if (seq != null) begin
        m_unlock_seq(seq.get_sequence_id());
      end
    endfunction

    function void ungrab(uvm_sequence_base seq);
      if (seq != null) begin
        m_unlock_seq(seq.get_sequence_id());
      end
    endfunction

    function int m_select_arb_index();
      int eligible[$];
      int best_idx;
      int best_prio;
      int total_w;
      int r;
      int acc;
      int w;
      if (m_arb_q.size() == 0) return -1;
      for (int i = 0; i < m_arb_q.size(); i = i + 1) begin
        if (!is_locked_by_other(m_arb_q[i].seq_id)) begin
          eligible.push_back(i);
        end
      end
      if (eligible.size() == 0) return -1;

      if (m_arb_mode == UVM_SEQ_ARB_FIFO) begin
        return eligible[0];
      end

      if (m_arb_mode == UVM_SEQ_ARB_STRICT_FIFO) begin
        best_idx = eligible[0];
        best_prio = m_arb_q[best_idx].priority_val;
        for (int k = 1; k < eligible.size(); k = k + 1) begin
          int ei;
          ei = eligible[k];
          if (m_arb_q[ei].priority_val > best_prio) begin
            best_prio = m_arb_q[ei].priority_val;
            best_idx = ei;
          end
        end
        return best_idx;
      end

      if (m_arb_mode == UVM_SEQ_ARB_WEIGHTED) begin
        total_w = 0;
        for (int k = 0; k < eligible.size(); k = k + 1) begin
          w = m_arb_q[eligible[k]].priority_val;
          if (w < 1) w = 1;
          total_w = total_w + w;
        end
        r = m_next_rand_nonneg() % total_w;
        acc = 0;
        for (int k = 0; k < eligible.size(); k = k + 1) begin
          w = m_arb_q[eligible[k]].priority_val;
          if (w < 1) w = 1;
          acc = acc + w;
          if (r < acc) begin
            return eligible[k];
          end
        end
        return eligible[eligible.size() - 1];
      end

      if (m_arb_mode == UVM_SEQ_ARB_STRICT_RANDOM) begin
        int top_elig[$];
        best_prio = m_arb_q[eligible[0]].priority_val;
        for (int k = 1; k < eligible.size(); k = k + 1) begin
          if (m_arb_q[eligible[k]].priority_val > best_prio) begin
            best_prio = m_arb_q[eligible[k]].priority_val;
          end
        end
        for (int k = 0; k < eligible.size(); k = k + 1) begin
          if (m_arb_q[eligible[k]].priority_val == best_prio) begin
            top_elig.push_back(eligible[k]);
          end
        end
        return top_elig[m_next_rand_nonneg() % top_elig.size()];
      end

      // UVM_SEQ_ARB_RANDOM / default
      return eligible[m_next_rand_nonneg() % eligible.size()];
    endfunction

    task m_wait_for_grant(int sid, int prio);
      uvm_arb_request req;
      int tok;
      m_req_counter = m_req_counter + 1;
      req = new(sid, prio, m_req_counter);
      m_arb_q.push_back(req);
      void'(m_arb_wake_mb.try_put(1));
      req.grant_mb.get(tok);
    endtask

    function bit m_try_grant_one();
      int pick;
      uvm_arb_request req;
      if (m_grant_busy) return 1'b0;
      m_promote_lock_waiters();
      pick = m_select_arb_index();
      if (pick < 0) return 1'b0;
      req = m_arb_q[pick];
      m_arb_q.delete(pick);
      m_grant_busy = 1'b1;
      m_granted_seq_id = req.seq_id;
      void'(req.grant_mb.try_put(1));
      return 1'b1;
    endfunction

    function void m_on_item_done();
      m_grant_busy = 1'b0;
      m_granted_seq_id = -1;
      m_promote_lock_waiters();
      void'(m_arb_wake_mb.try_put(1));
    endfunction

    // Polymorphic hook overridden by `uvm_sequencer #(REQ, RSP)` for RAL frontdoor access.
    virtual task m_execute_reg_item(uvm_sequence_item item, bit want_rsp,
                                    output uvm_sequence_item rsp_out);
      rsp_out = item;
    endtask
  endclass

  // ---------------------------------------------------------------------------
  // Typed Pull Channel (`uvm_seq_item_pull_imp` & `uvm_seq_item_pull_port`)
  // ---------------------------------------------------------------------------
  class uvm_seq_item_pull_imp #(type REQ = uvm_sequence_item, type RSP = REQ);
    uvm_sequencer_base m_seqr;
    mailbox #(REQ) m_req_mb;
    mailbox m_done_mb;
    mailbox #(RSP) m_rsp_mbs[int];
    int m_active_seq_id;

    function new(uvm_sequencer_base seqr = null);
      m_seqr = seqr;
      m_req_mb = new();
      m_done_mb = new();
      m_active_seq_id = -1;
    endfunction

    function mailbox #(RSP) m_get_rsp_mb(int sid);
      if (!m_rsp_mbs.exists(sid)) begin
        mailbox #(RSP) mb;
        mb = new();
        m_rsp_mbs[sid] = mb;
      end
      return m_rsp_mbs[sid];
    endfunction

    task send_request(REQ req);
      int ack;
      m_req_mb.put(req);
      m_done_mb.get(ack);
    endtask

    task get_next_item(output REQ req);
      int tok;
      if (m_seqr != null) begin
        // Yield once to Inactive so concurrent sequences at the same timestamp
        // all register their `start_item()` / `lock()` / `grab()` calls before arbitration.
        #0;
        while (m_req_mb.num() == 0) begin
          if (m_seqr.m_try_grant_one()) begin
            m_active_seq_id = m_seqr.m_granted_seq_id;
            break;
          end
          m_seqr.m_arb_wake_mb.get(tok);
          #0;
        end
      end
      m_req_mb.get(req);
      if (req != null && req.get_sequence_id() > 0) begin
        m_active_seq_id = req.get_sequence_id();
      end
    endtask

    function void item_done(RSP item = null);
      if (item != null) begin
        int target_sid;
        mailbox #(RSP) rmb;
        target_sid = item.get_sequence_id();
        if (target_sid <= 0) begin
          target_sid = m_active_seq_id;
        end
        if (target_sid > 0) begin
          rmb = m_get_rsp_mb(target_sid);
          void'(rmb.try_put(item));
        end
      end
      m_active_seq_id = -1;
      if (m_seqr != null) begin
        m_seqr.m_on_item_done();
      end
      void'(m_done_mb.try_put(1));
    endfunction

    task get_response(int sid, output RSP rsp);
      mailbox #(RSP) rmb;
      rmb = m_get_rsp_mb(sid);
      rmb.get(rsp);
    endtask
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

    function void item_done(RSP item = null);
      if (m_imp != null) begin
        m_imp.item_done(item);
      end
    endfunction
  endclass

  // ---------------------------------------------------------------------------
  // Parameterized `uvm_sequencer #(REQ, RSP)` & `uvm_sequence #(REQ, RSP)`
  // ---------------------------------------------------------------------------
  class uvm_sequencer #(type REQ = uvm_sequence_item, type RSP = REQ) extends uvm_sequencer_base;
    uvm_seq_item_pull_imp #(REQ, RSP) seq_item_export;

    function new(string name, uvm_component parent);
      super.new(name, parent);
      seq_item_export = new(this);
    endfunction

    virtual function string get_type_name();
      return "uvm_sequencer";
    endfunction

    virtual task m_execute_reg_item(uvm_sequence_item item, bit want_rsp,
                                    output uvm_sequence_item rsp_out);
      REQ req_cast;
      RSP rsp_cast;
      int sid;
      if (!$cast(req_cast, item)) begin
        uvm_report_fatal("RAL_CAST", "uvm_reg_adapter::reg2bus returned incompatible sequence item");
      end
      sid = m_alloc_seq_id();
      req_cast.set_sequence_id(sid);
      m_wait_for_grant(sid, 100);
      seq_item_export.send_request(req_cast);
      if (want_rsp) begin
        seq_item_export.get_response(sid, rsp_cast);
        rsp_out = rsp_cast;
      end else begin
        rsp_out = req_cast;
      end
    endtask
  endclass

  class uvm_sequence #(type REQ = uvm_sequence_item, type RSP = REQ) extends uvm_sequence_base;
    uvm_sequencer #(REQ, RSP) m_sequencer;

    function new(string name = "uvm_sequence");
      super.new(name);
      m_sequencer = null;
    endfunction

    task start(uvm_sequencer #(REQ, RSP) seqr, uvm_sequence_base parent_sequence = null,
               int this_priority = -1);
      m_sequencer = seqr;
      m_base_sequencer = seqr;
      m_parent_sequence = parent_sequence;
      if (this_priority >= 0) begin
        m_priority = this_priority;
      end
      if (m_sequencer != null) begin
        m_sequence_id = m_sequencer.m_alloc_seq_id();
      end
      pre_body();
      body();
      post_body();
    endtask

    task start_item(REQ item, int set_priority = -1);
      int eff_prio;
      if (m_sequencer == null) return;
      if (m_sequence_id <= 0) begin
        m_sequence_id = m_sequencer.m_alloc_seq_id();
      end
      eff_prio = (set_priority >= 0) ? set_priority : m_priority;
      if (item != null) begin
        item.set_sequence_id(m_sequence_id);
        item.set_transaction_id(m_next_txn_id);
        m_next_txn_id = m_next_txn_id + 1;
        item.set_parent_sequence(this);
      end
      m_sequencer.m_wait_for_grant(m_sequence_id, eff_prio);
    endtask

    task finish_item(REQ item, int set_priority = -1);
      if (m_sequencer != null) begin
        m_sequencer.seq_item_export.send_request(item);
      end
    endtask

    task get_response(output RSP response, int transaction_id = -1);
      if (m_sequencer != null) begin
        m_sequencer.seq_item_export.get_response(m_sequence_id, response);
      end
    endtask

    task lock(uvm_sequencer_base seqr = null);
      uvm_sequencer_base target;
      target = (seqr != null) ? seqr : m_base_sequencer;
      if (target != null) begin
        if (m_sequence_id <= 0) m_sequence_id = target.m_alloc_seq_id();
        target.m_lock_seq(m_sequence_id);
      end
    endtask

    function void unlock(uvm_sequencer_base seqr = null);
      uvm_sequencer_base target;
      target = (seqr != null) ? seqr : m_base_sequencer;
      if (target != null) begin
        target.m_unlock_seq(m_sequence_id);
      end
    endfunction

    task grab(uvm_sequencer_base seqr = null);
      uvm_sequencer_base target;
      target = (seqr != null) ? seqr : m_base_sequencer;
      if (target != null) begin
        if (m_sequence_id <= 0) m_sequence_id = target.m_alloc_seq_id();
        target.m_grab_seq(m_sequence_id);
      end
    endtask

    function void ungrab(uvm_sequencer_base seqr = null);
      uvm_sequencer_base target;
      target = (seqr != null) ? seqr : m_base_sequencer;
      if (target != null) begin
        target.m_unlock_seq(m_sequence_id);
      end
    endfunction
  endclass

  class uvm_driver #(type REQ = uvm_sequence_item, type RSP = REQ) extends uvm_component;
    uvm_seq_item_pull_port #(REQ, RSP) seq_item_port;
    REQ req;
    RSP rsp;

    function new(string name, uvm_component parent);
      super.new(name, parent);
      seq_item_port = new("seq_item_port");
    endfunction

    virtual function string get_type_name();
      return "uvm_driver";
    endfunction
  endclass

// =============================================================================
// share/uvm/uvm_reg.svh — UVM 1.2 Register Abstraction Layer (RAL) Core
// =============================================================================
// Included inside `package uvm_pkg;` by `share/uvm/uvm_pkg.sv`.
// Provides:
//   - RAL types (`uvm_reg_data_t`, `uvm_reg_addr_t`, `uvm_reg_byte_en_t`,
//     `uvm_status_e`, `uvm_path_e`, `uvm_check_e`, `uvm_access_e`,
//     `uvm_endianness_e`, `uvm_predict_e`, `uvm_reg_bus_op`)
//   - `uvm_reg_adapter` (abstract base class with `pure virtual` `reg2bus`/`bus2reg`)
//   - `uvm_reg_field`, `uvm_reg`, `uvm_reg_map`, `uvm_reg_block`
// =============================================================================

  typedef bit [63:0] uvm_reg_data_t;
  typedef bit [63:0] uvm_reg_addr_t;
  typedef bit [7:0]  uvm_reg_byte_en_t;

  typedef enum int {
    UVM_IS_OK  = 0,
    UVM_NOT_OK = 1,
    UVM_HAS_X  = 2
  } uvm_status_e;

  typedef enum int {
    UVM_FRONTDOOR    = 0,
    UVM_BACKDOOR     = 1,
    UVM_PREDICT      = 2,
    UVM_DEFAULT_PATH = 3
  } uvm_path_e;

  typedef enum int {
    UVM_NO_CHECK = 0,
    UVM_CHECK    = 1
  } uvm_check_e;

  typedef enum int {
    UVM_READ  = 0,
    UVM_WRITE = 1
  } uvm_access_e;

  typedef enum int {
    UVM_NO_ENDIAN      = 0,
    UVM_LITTLE_ENDIAN  = 1,
    UVM_BIG_ENDIAN     = 2,
    UVM_LITTLE_FIFO    = 3,
    UVM_BIG_FIFO       = 4
  } uvm_endianness_e;

  typedef enum int {
    UVM_PREDICT_DIRECT = 0,
    UVM_PREDICT_READ   = 1,
    UVM_PREDICT_WRITE  = 2
  } uvm_predict_e;

  typedef struct packed {
    uvm_access_e      kind;
    uvm_reg_addr_t    addr;
    uvm_reg_data_t    data;
    int               n_bits;
    uvm_reg_byte_en_t byte_en;
    uvm_status_e      status;
  } uvm_reg_bus_op;

  typedef class uvm_reg_block;
  typedef class uvm_reg_map;
  typedef class uvm_reg;
  typedef class uvm_reg_field;

  // ---------------------------------------------------------------------------
  // Abstract Register Bus Adapter (`uvm_reg_adapter`)
  // ---------------------------------------------------------------------------
  virtual class uvm_reg_adapter extends uvm_object;
    bit supports_byte_enable;
    bit provides_responses;

    function new(string name = "");
      super.new(name);
      supports_byte_enable = 1'b0;
      provides_responses = 1'b0;
    endfunction

    pure virtual function uvm_sequence_item reg2bus(const ref uvm_reg_bus_op rw);
    pure virtual function void bus2reg(uvm_sequence_item bus_item, ref uvm_reg_bus_op rw);
  endclass

  // ---------------------------------------------------------------------------
  // Register Field (`uvm_reg_field`)
  // ---------------------------------------------------------------------------
  class uvm_reg_field extends uvm_object;
    uvm_reg m_parent;
    int m_size;
    int m_lsb_pos;
    string m_access;
    bit m_volatile;
    uvm_reg_data_t m_reset_val;
    bit m_has_reset;
    bit m_is_rand;
    bit m_individually_accessible;
    uvm_reg_data_t m_mirrored;
    uvm_reg_data_t m_desired;

    function new(string name = "uvm_reg_field");
      super.new(name);
      m_parent = null;
      m_size = 1;
      m_lsb_pos = 0;
      m_access = "RW";
      m_volatile = 1'b0;
      m_reset_val = 64'd0;
      m_has_reset = 1'b0;
      m_is_rand = 1'b0;
      m_individually_accessible = 1'b1;
      m_mirrored = 64'd0;
      m_desired = 64'd0;
    endfunction

    function uvm_reg_data_t m_mask();
      if (m_size >= 64) return 64'hFFFF_FFFF_FFFF_FFFF;
      if (m_size <= 0) return 64'd0;
      return (64'd1 << m_size) - 64'd1;
    endfunction

    function void configure(uvm_reg parent, int size, int lsb_pos, string access, bit is_volatile,
                            uvm_reg_data_t reset_val, bit has_reset, bit is_rand,
                            bit individually_accessible);
      m_parent = parent;
      m_size = size;
      m_lsb_pos = lsb_pos;
      m_access = access;
      m_volatile = is_volatile;
      m_reset_val = reset_val & m_mask();
      m_has_reset = has_reset;
      m_is_rand = is_rand;
      m_individually_accessible = individually_accessible;
      if (has_reset) begin
        m_mirrored = m_reset_val;
        m_desired = m_reset_val;
      end
      if (parent != null) begin
        parent.add_field(this);
      end
    endfunction

    function int get_lsb_pos();
      return m_lsb_pos;
    endfunction

    function int get_n_bits();
      return m_size;
    endfunction

    function string get_access();
      return m_access;
    endfunction

    function uvm_reg_data_t get_reset();
      return m_reset_val;
    endfunction

    function void reset(string kind = "HARD");
      if (m_has_reset) begin
        m_mirrored = m_reset_val & m_mask();
        m_desired = m_mirrored;
      end
    endfunction

    function void set(uvm_reg_data_t value);
      m_desired = value & m_mask();
    endfunction

    function uvm_reg_data_t get();
      return m_desired & m_mask();
    endfunction

    function uvm_reg_data_t get_mirrored_value();
      return m_mirrored & m_mask();
    endfunction

    function bit predict(uvm_reg_data_t value, uvm_predict_e kind = UVM_PREDICT_DIRECT);
      uvm_reg_data_t masked;
      masked = value & m_mask();
      if (kind == UVM_PREDICT_WRITE) begin
        if (m_access == "RO") begin
          return 1'b1;
        end else if (m_access == "W1C") begin
          m_mirrored = m_mirrored & (~masked) & m_mask();
          m_desired = m_mirrored;
          return 1'b1;
        end else if (m_access == "W1S") begin
          m_mirrored = (m_mirrored | masked) & m_mask();
          m_desired = m_mirrored;
          return 1'b1;
        end
      end
      m_mirrored = masked;
      m_desired = masked;
      return 1'b1;
    endfunction
  endclass

  // ---------------------------------------------------------------------------
  // Register (`uvm_reg`)
  // ---------------------------------------------------------------------------
  class uvm_reg extends uvm_object;
    uvm_reg_block m_parent;
    uvm_reg_map m_default_map;
    uvm_reg_field m_fields[$];
    int m_n_bits;
    uvm_reg_addr_t m_offset;
    uvm_reg_data_t m_mirrored;
    uvm_reg_data_t m_desired;
    string m_hdl_path;

    function new(string name = "uvm_reg", int n_bits = 32, int has_coverage = 0);
      super.new(name);
      m_parent = null;
      m_default_map = null;
      m_n_bits = n_bits;
      m_offset = 64'd0;
      m_mirrored = 64'd0;
      m_desired = 64'd0;
      m_hdl_path = "";
    endfunction

    function uvm_reg_data_t m_reg_mask();
      if (m_n_bits >= 64) return 64'hFFFF_FFFF_FFFF_FFFF;
      if (m_n_bits <= 0) return 64'd0;
      return (64'd1 << m_n_bits) - 64'd1;
    endfunction

    function void configure(uvm_reg_block blk_parent, uvm_object regfile_parent = null,
                            string hdl_path = "");
      m_parent = blk_parent;
      m_hdl_path = hdl_path;
      if (blk_parent != null) begin
        blk_parent.m_register_reg(this);
      end
    endfunction

    virtual function void build();
    endfunction

    function void add_field(uvm_reg_field field);
      if (field != null) begin
        m_fields.push_back(field);
      end
    endfunction

    function int get_n_bits();
      return m_n_bits;
    endfunction

    function uvm_reg_addr_t get_offset();
      return m_offset;
    endfunction

    function uvm_reg_addr_t get_address(uvm_reg_map map = null);
      uvm_reg_map eff_map;
      eff_map = (map != null) ? map : m_default_map;
      if (eff_map == null && m_parent != null) begin
        eff_map = m_parent.get_default_map();
      end
      if (eff_map != null) begin
        return eff_map.get_base_addr() + m_offset;
      end
      return m_offset;
    endfunction

    function void set(uvm_reg_data_t value);
      m_desired = value & m_reg_mask();
      foreach (m_fields[i]) begin
        m_fields[i].set(value >> m_fields[i].get_lsb_pos());
      end
    endfunction

    function uvm_reg_data_t get();
      if (m_fields.size() == 0) begin
        return m_desired & m_reg_mask();
      end
      begin
        uvm_reg_data_t acc;
        acc = 64'd0;
        foreach (m_fields[i]) begin
          acc = acc | ((m_fields[i].get() & m_fields[i].m_mask()) << m_fields[i].get_lsb_pos());
        end
        return acc & m_reg_mask();
      end
    endfunction

    function uvm_reg_data_t get_mirrored_value();
      if (m_fields.size() == 0) begin
        return m_mirrored & m_reg_mask();
      end
      begin
        uvm_reg_data_t acc;
        acc = 64'd0;
        foreach (m_fields[i]) begin
          acc = acc | ((m_fields[i].get_mirrored_value() & m_fields[i].m_mask()) <<
                       m_fields[i].get_lsb_pos());
        end
        return acc & m_reg_mask();
      end
    endfunction

    function void reset(string kind = "HARD");
      m_mirrored = 64'd0;
      m_desired = 64'd0;
      foreach (m_fields[i]) begin
        m_fields[i].reset(kind);
      end
    endfunction

    function bit predict(uvm_reg_data_t value, uvm_predict_e kind = UVM_PREDICT_DIRECT);
      m_mirrored = value & m_reg_mask();
      m_desired = m_mirrored;
      foreach (m_fields[i]) begin
        void'(m_fields[i].predict(value >> m_fields[i].get_lsb_pos(), kind));
      end
      return 1'b1;
    endfunction

    task write(output uvm_status_e status, input uvm_reg_data_t value,
               input uvm_path_e path = UVM_DEFAULT_PATH, input uvm_reg_map map = null,
               input uvm_sequence_base parent = null);
      uvm_reg_map eff_map;
      uvm_reg_bus_op rw;
      eff_map = (map != null) ? map : m_default_map;
      if (eff_map == null && m_parent != null) begin
        eff_map = m_parent.get_default_map();
      end
      if (eff_map == null) begin
        uvm_report_error("RAL_NOMAP", {"No reg map bound for register ", get_name()});
        status = UVM_NOT_OK;
        return;
      end
      rw.kind = UVM_WRITE;
      rw.addr = get_address(eff_map);
      rw.data = value & m_reg_mask();
      rw.n_bits = m_n_bits;
      rw.byte_en = 8'hFF;
      rw.status = UVM_IS_OK;
      eff_map.do_bus_write(rw);
      status = rw.status;
      if (status == UVM_IS_OK) begin
        void'(predict(value, UVM_PREDICT_WRITE));
      end
    endtask

    task read(output uvm_status_e status, output uvm_reg_data_t value,
              input uvm_path_e path = UVM_DEFAULT_PATH, input uvm_reg_map map = null,
              input uvm_sequence_base parent = null);
      uvm_reg_map eff_map;
      uvm_reg_bus_op rw;
      eff_map = (map != null) ? map : m_default_map;
      if (eff_map == null && m_parent != null) begin
        eff_map = m_parent.get_default_map();
      end
      if (eff_map == null) begin
        uvm_report_error("RAL_NOMAP", {"No reg map bound for register ", get_name()});
        status = UVM_NOT_OK;
        value = 64'd0;
        return;
      end
      rw.kind = UVM_READ;
      rw.addr = get_address(eff_map);
      rw.data = 64'd0;
      rw.n_bits = m_n_bits;
      rw.byte_en = 8'hFF;
      rw.status = UVM_IS_OK;
      eff_map.do_bus_read(rw);
      status = rw.status;
      value = rw.data & m_reg_mask();
      if (status == UVM_IS_OK) begin
        void'(predict(value, UVM_PREDICT_READ));
      end
    endtask

    task mirror(output uvm_status_e status, input uvm_check_e check = UVM_NO_CHECK,
                input uvm_path_e path = UVM_DEFAULT_PATH, input uvm_reg_map map = null,
                input uvm_sequence_base parent = null);
      uvm_reg_data_t exp_val;
      uvm_reg_data_t obs_val;
      exp_val = get_mirrored_value();
      read(status, obs_val, path, map, parent);
      if (status == UVM_IS_OK && check == UVM_CHECK) begin
        if (obs_val != exp_val) begin
          uvm_report_error(
              "REG_MIRROR",
              $sformatf("Register %s mirror mismatch: expected 0x%0h, got 0x%0h", get_name(),
                        exp_val, obs_val));
          status = UVM_NOT_OK;
        end
      end
    endtask

    task update(output uvm_status_e status, input uvm_path_e path = UVM_DEFAULT_PATH,
                input uvm_reg_map map = null, input uvm_sequence_base parent = null);
      if (get() != get_mirrored_value()) begin
        write(status, get(), path, map, parent);
      end else begin
        status = UVM_IS_OK;
      end
    endtask
  endclass

  // ---------------------------------------------------------------------------
  // Register Address Map (`uvm_reg_map`)
  // ---------------------------------------------------------------------------
  class uvm_reg_map extends uvm_object;
    uvm_reg_block m_parent;
    uvm_reg_addr_t m_base_addr;
    int m_n_bytes;
    uvm_endianness_e m_endian;
    bit m_byte_addressing;
    uvm_sequencer_base m_sequencer;
    uvm_reg_adapter m_adapter;
    uvm_reg m_regs[$];
    uvm_reg m_regs_by_offset[int];

    function new(string name = "uvm_reg_map");
      super.new(name);
      m_parent = null;
      m_base_addr = 64'd0;
      m_n_bytes = 4;
      m_endian = UVM_LITTLE_ENDIAN;
      m_byte_addressing = 1'b1;
      m_sequencer = null;
      m_adapter = null;
    endfunction

    function void configure(uvm_reg_block parent, uvm_reg_addr_t base_addr, int n_bytes,
                            uvm_endianness_e endian, bit byte_addressing = 1'b1);
      m_parent = parent;
      m_base_addr = base_addr;
      m_n_bytes = n_bytes;
      m_endian = endian;
      m_byte_addressing = byte_addressing;
    endfunction

    function uvm_reg_addr_t get_base_addr();
      return m_base_addr;
    endfunction

    function void add_reg(uvm_reg rg, uvm_reg_addr_t offset, string rights = "RW");
      if (rg == null) return;
      if (m_parent != null && m_parent.is_locked()) begin
        uvm_report_error("RAL_LOCKED", "Cannot add register after lock_model()");
        return;
      end
      rg.m_offset = offset;
      rg.m_default_map = this;
      m_regs.push_back(rg);
      m_regs_by_offset[offset] = rg;
    endfunction

    function uvm_reg get_reg_by_offset(uvm_reg_addr_t offset);
      if (m_regs_by_offset.exists(offset)) begin
        return m_regs_by_offset[offset];
      end
      return null;
    endfunction

    function void set_sequencer(uvm_sequencer_base sequencer, uvm_reg_adapter adapter = null);
      m_sequencer = sequencer;
      m_adapter = adapter;
    endfunction

    function uvm_sequencer_base get_sequencer();
      return m_sequencer;
    endfunction

    function uvm_reg_adapter get_adapter();
      return m_adapter;
    endfunction

    task do_bus_write(inout uvm_reg_bus_op rw);
      uvm_sequence_item bus_req;
      uvm_sequence_item bus_rsp;
      if (m_sequencer == null || m_adapter == null) begin
        uvm_report_error("RAL_NOSEQR", "uvm_reg_map requires set_sequencer(seqr, adapter)");
        rw.status = UVM_NOT_OK;
        return;
      end
      bus_req = m_adapter.reg2bus(rw);
      if (bus_req == null) begin
        rw.status = UVM_NOT_OK;
        return;
      end
      m_sequencer.m_execute_reg_item(bus_req, m_adapter.provides_responses, bus_rsp);
      m_adapter.bus2reg(bus_rsp, rw);
    endtask

    task do_bus_read(inout uvm_reg_bus_op rw);
      uvm_sequence_item bus_req;
      uvm_sequence_item bus_rsp;
      if (m_sequencer == null || m_adapter == null) begin
        uvm_report_error("RAL_NOSEQR", "uvm_reg_map requires set_sequencer(seqr, adapter)");
        rw.status = UVM_NOT_OK;
        return;
      end
      bus_req = m_adapter.reg2bus(rw);
      if (bus_req == null) begin
        rw.status = UVM_NOT_OK;
        return;
      end
      m_sequencer.m_execute_reg_item(bus_req, m_adapter.provides_responses, bus_rsp);
      m_adapter.bus2reg(bus_rsp, rw);
    endtask
  endclass

  // ---------------------------------------------------------------------------
  // Register Block (`uvm_reg_block`)
  // ---------------------------------------------------------------------------
  class uvm_reg_block extends uvm_object;
    uvm_reg_block m_parent;
    uvm_reg_map default_map;
    uvm_reg m_regs[$];
    bit m_locked;
    string m_hdl_path;

    function new(string name = "uvm_reg_block", int has_coverage = 0);
      super.new(name);
      m_parent = null;
      default_map = null;
      m_locked = 1'b0;
      m_hdl_path = "";
    endfunction

    function void configure(uvm_reg_block parent = null, string hdl_path = "");
      m_parent = parent;
      m_hdl_path = hdl_path;
    endfunction

    function void m_register_reg(uvm_reg rg);
      if (rg != null) begin
        m_regs.push_back(rg);
      end
    endfunction

    function uvm_reg_map create_map(string name, uvm_reg_addr_t base_addr, int n_bytes,
                                    uvm_endianness_e endian, bit byte_addressing = 1'b1);
      uvm_reg_map map;
      map = new(name);
      map.configure(this, base_addr, n_bytes, endian, byte_addressing);
      if (default_map == null) begin
        default_map = map;
      end
      return map;
    endfunction

    function uvm_reg_map get_default_map();
      return default_map;
    endfunction

    function void lock_model();
      m_locked = 1'b1;
    endfunction

    function bit is_locked();
      return m_locked;
    endfunction

    function void reset(string kind = "HARD");
      foreach (m_regs[i]) begin
        m_regs[i].reset(kind);
      end
    endfunction
  endclass

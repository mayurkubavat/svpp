// =============================================================================
// share/uvm/uvm_macros.svh — Built-in Pure-SV UVM 1.2 / IEEE 1800.2 Macros
// =============================================================================

`ifndef SVPP_UVM_MACROS_SVH
`define SVPP_UVM_MACROS_SVH

`define uvm_object_utils(T) \
  typedef uvm_object_registry #(T, `"T`") type_id; \
  static function type_id get_type(); \
    return type_id::get(); \
  endfunction \
  virtual function uvm_object_wrapper get_object_type(); \
    return type_id::get(); \
  endfunction \
  virtual function string get_type_name(); \
    return `"T`"; \
  endfunction

`define uvm_object_param_utils(T) \
  typedef uvm_object_registry #(T) type_id; \
  static function type_id get_type(); \
    return type_id::get(); \
  endfunction \
  virtual function uvm_object_wrapper get_object_type(); \
    return type_id::get(); \
  endfunction

`define uvm_component_utils(T) \
  typedef uvm_component_registry #(T, `"T`") type_id; \
  static function type_id get_type(); \
    return type_id::get(); \
  endfunction \
  virtual function uvm_object_wrapper get_object_type(); \
    return type_id::get(); \
  endfunction \
  virtual function string get_type_name(); \
    return `"T`"; \
  endfunction

`define uvm_component_param_utils(T) \
  typedef uvm_component_registry #(T) type_id; \
  static function type_id get_type(); \
    return type_id::get(); \
  endfunction \
  virtual function uvm_object_wrapper get_object_type(); \
    return type_id::get(); \
  endfunction

// -----------------------------------------------------------------------------
// Field Automation Macros (`uvm_object_utils_begin` / `uvm_field_*` / `_end`)
// -----------------------------------------------------------------------------
`define uvm_object_utils_begin(T) \
  `uvm_object_utils(T) \
  virtual function string m_uvm_format_fields(); \
    string __s; \
    __s = "";

`define uvm_component_utils_begin(T) \
  `uvm_component_utils(T) \
  virtual function string m_uvm_format_fields(); \
    string __s; \
    __s = "";

`define uvm_field_int(ARG, FLAG) \
    if (((FLAG) & UVM_NOPRINT) == 0) begin \
      if (__s != "") __s = {__s, " "}; \
      __s = {__s, `"ARG`", "=", $sformatf("%0d", ARG)}; \
    end

`define uvm_field_string(ARG, FLAG) \
    if (((FLAG) & UVM_NOPRINT) == 0) begin \
      if (__s != "") __s = {__s, " "}; \
      __s = {__s, `"ARG`", "=", ARG}; \
    end

`define uvm_field_enum(T, ARG, FLAG) \
    if (((FLAG) & UVM_NOPRINT) == 0) begin \
      if (__s != "") __s = {__s, " "}; \
      __s = {__s, `"ARG`", "=", $sformatf("%0d", ARG)}; \
    end

`define uvm_field_object(ARG, FLAG) \
    if (((FLAG) & UVM_NOPRINT) == 0) begin \
      if (__s != "") __s = {__s, " "}; \
      if (ARG != null) \
        __s = {__s, `"ARG`", "=", ARG.get_name()}; \
      else \
        __s = {__s, `"ARG`", "=null"}; \
    end

`define uvm_object_utils_end \
    return __s; \
  endfunction

`define uvm_component_utils_end \
    return __s; \
  endfunction

// -----------------------------------------------------------------------------
// Sequence Action Macros (`uvm_create`, `uvm_send`, `uvm_do`, `uvm_do_with`)
// -----------------------------------------------------------------------------
`define uvm_create(SEQ_OR_ITEM) \
  begin \
    SEQ_OR_ITEM = new(`"SEQ_OR_ITEM`"); \
  end

`define uvm_send(SEQ_OR_ITEM) \
  begin \
    start_item(SEQ_OR_ITEM); \
    finish_item(SEQ_OR_ITEM); \
  end

`define uvm_do(SEQ_OR_ITEM) \
  begin \
    `uvm_create(SEQ_OR_ITEM) \
    start_item(SEQ_OR_ITEM); \
    finish_item(SEQ_OR_ITEM); \
  end

`define uvm_do_with(SEQ_OR_ITEM, CONSTRAINTS) \
  begin \
    `uvm_create(SEQ_OR_ITEM) \
    start_item(SEQ_OR_ITEM); \
    if (!SEQ_OR_ITEM.randomize() with CONSTRAINTS) \
      `uvm_warning("RNDFLD", "Randomization failed in uvm_do_with") \
    finish_item(SEQ_OR_ITEM); \
  end

// -----------------------------------------------------------------------------
// Reporting Macros
// -----------------------------------------------------------------------------
`define uvm_info(ID, MSG, VERBOSITY) \
  begin \
    uvm_report_info(ID, MSG, VERBOSITY); \
  end

`define uvm_warning(ID, MSG) \
  begin \
    uvm_report_warning(ID, MSG); \
  end

`define uvm_error(ID, MSG) \
  begin \
    uvm_report_error(ID, MSG); \
  end

`define uvm_fatal(ID, MSG) \
  begin \
    uvm_report_fatal(ID, MSG); \
  end

`endif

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

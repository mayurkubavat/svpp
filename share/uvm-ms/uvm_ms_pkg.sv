// ========================================================================
// Copyright 2024 Accellera Systems Initiative
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at 
//
//     http://www.apache.org/licenses/LICENSE-2.0 
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
// ========================================================================

// ==================================================
// Proxy class to be extended in the MS Bridge module
// It allows UVM components to access proxy API 
// by passing a handle to the proxy instance via
// uvm_config_db. Class is declared virtual so it 
// cannot be instantiated, it must be derived.
// It is possible to derive from uvm_component if UVM
// phase information required in the MS bridge scope
// ==================================================

// =======================================================================
// Template Proxy class for uvm_ms that should be extended for specific
//   use case
// =======================================================================
`ifndef UVM_MS_PKG_SV
`define UVM_MS_PKG_SV
 
`include "uvm_macros.svh"
 
package uvm_ms_pkg;
  import uvm_pkg::*;
 
  /* uvm_ms_proxy provides a communication API between UVC driver/monitor and the bridge. A
   * proxy specific to the bridge should be created inside the bridge by extending
   * uvm_ms_proxy and implementing the API functions accordingly
   */

  virtual class uvm_ms_proxy;
    string name;

    function new (string name = "uvm_ms_proxy"); 
      this.name = name;
    endfunction
    // Example prototype for push function to core
    // This function should be added to a derived class
    // and NOT to the uvm_ms_proxy class
    // virtual function void push(input real ampl, bias, freq, enable);
    //  `uvm_warning("proxy","Function push not implemented")
    //endfunction
  endclass : uvm_ms_proxy

endpackage : uvm_ms_pkg
 
`endif

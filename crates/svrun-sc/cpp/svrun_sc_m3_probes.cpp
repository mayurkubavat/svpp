#include "svrun_sc_ports.hpp"
#include "svrun_sc_tlm.hpp"

#include "../tests/fixtures/axi_lite_regbank/sc/tlm_regbank_ref.hpp"
#include "../tests/fixtures/dma_quantum_tlm/sc/dma_quantum_ref.hpp"
#include "../tests/fixtures/sig_types_probe/sc/sig_types_probe.hpp"
#include "../tests/fixtures/x_leak_guard/sc/x_sink_ref.hpp"

#include <memory>
#include <string>

namespace {

struct ClockEdgeProbe : sc_core::sc_module {
    sc_core::sc_in<bool> clk{"clk"};
    sc_core::sc_out<sc_dt::sc_uint<32>> posedge_count{"posedge_count"};
    sc_core::sc_out<bool> saw_t0_posedge{"saw_t0_posedge"};
    uint32_t count = 0;
    bool init_checked = false;

    explicit ClockEdgeProbe(sc_core::sc_module_name nm) : sc_core::sc_module(nm) {
        SC_METHOD(on_pos);
        sensitive << clk.pos();
        dont_initialize();

        SC_METHOD(on_init_check);
        sensitive << clk;
    }

    void on_pos() {
        ++count;
        posedge_count.write(count);
    }

    void on_init_check() {
        if (!init_checked) {
            init_checked = true;
            saw_t0_posedge.write(clk.posedge());
        }
    }
};

struct OneWriterConflictProbe : sc_core::sc_module {
    sc_core::sc_out<bool> drv_a{"drv_a"};
    sc_core::sc_out<bool> drv_b{"drv_b"};
    svrun_sc::SvrunSignal<bool, sc_core::SC_ONE_WRITER> shared_sig{"shared_sig"};

    explicit OneWriterConflictProbe(sc_core::sc_module_name nm) : sc_core::sc_module(nm) {
        drv_a(shared_sig);
        drv_b(shared_sig);
    }
};

void register_target_aliases(
    SvrunScRuntime* rt,
    const char* instance_name,
    const char* sock_name,
    tlm::tlm_target_socket<32>* sock
) {
    svrun_sc::register_tlm_target_socket(rt, sock_name, sock);
    if (instance_name != nullptr && instance_name[0] != '\0') {
        const std::string qualified = std::string(instance_name) + "." + sock_name;
        svrun_sc::register_tlm_target_socket(rt, qualified.c_str(), sock);
    }
}

void register_initiator_aliases(
    SvrunScRuntime* rt,
    const char* instance_name,
    const char* sock_name,
    tlm::tlm_initiator_socket<32>* sock
) {
    svrun_sc::register_tlm_initiator_socket(rt, sock_name, sock);
    if (instance_name != nullptr && instance_name[0] != '\0') {
        const std::string qualified = std::string(instance_name) + "." + sock_name;
        svrun_sc::register_tlm_initiator_socket(rt, qualified.c_str(), sock);
    }
}

svrun_sc::SvrunScModuleBridge* create_sig_types_probe(
    SvrunScRuntime* rt,
    const char* instance_name,
    SvrunScStatus* out_status
) {
    (void)out_status;
    auto bridge = std::make_unique<svrun_sc::SvrunScModuleBridge>(rt);
    auto* mod = bridge->emplace_module<svrun_sc_fixtures::SigTypesProbe>(instance_name);
    bridge->auto_bind_module(mod);
    return bridge.release();
}

svrun_sc::SvrunScModuleBridge* create_x_sink_ref(
    SvrunScRuntime* rt,
    const char* instance_name,
    SvrunScStatus* out_status
) {
    (void)out_status;
    auto bridge = std::make_unique<svrun_sc::SvrunScModuleBridge>(rt);
    auto* mod = bridge->emplace_module<svrun_sc_fixtures::XSinkRef>(instance_name);
    bridge->auto_bind_module(mod);
    return bridge.release();
}

svrun_sc::SvrunScModuleBridge* create_x_sink_consumer(
    SvrunScRuntime* rt,
    const char* instance_name,
    SvrunScStatus* out_status
) {
    (void)out_status;
    auto bridge = std::make_unique<svrun_sc::SvrunScModuleBridge>(rt);
    auto* mod = bridge->emplace_module<svrun_sc_fixtures::XSinkConsumer>(instance_name);
    bridge->auto_bind_module(mod);
    return bridge.release();
}

svrun_sc::SvrunScModuleBridge* create_tlm_regbank_target(
    SvrunScRuntime* rt,
    const char* instance_name,
    SvrunScStatus* out_status
) {
    (void)out_status;
    auto bridge = std::make_unique<svrun_sc::SvrunScModuleBridge>(rt);
    auto* mod = bridge->emplace_module<svrun_sc_fixtures::TlmRegBankTarget>(instance_name);
    register_target_aliases(rt, instance_name, "target_socket", &mod->target_socket);
    return bridge.release();
}

svrun_sc::SvrunScModuleBridge* create_axilite_pin_to_tlm(
    SvrunScRuntime* rt,
    const char* instance_name,
    SvrunScStatus* out_status
) {
    (void)out_status;
    auto bridge = std::make_unique<svrun_sc::SvrunScModuleBridge>(rt);
    auto* mod = bridge->emplace_module<svrun_sc_fixtures::AxiLitePinToTlmBridge>(instance_name);
    bridge->auto_bind_module(mod);
    register_initiator_aliases(rt, instance_name, "init_socket", &mod->init_socket);
    return bridge.release();
}

svrun_sc::SvrunScModuleBridge* create_sram_tlm_target(
    SvrunScRuntime* rt,
    const char* instance_name,
    SvrunScStatus* out_status
) {
    (void)out_status;
    auto bridge = std::make_unique<svrun_sc::SvrunScModuleBridge>(rt);
    auto* mod = bridge->emplace_module<svrun_sc_fixtures::SramTlmTarget>(instance_name);
    register_target_aliases(rt, instance_name, "target", &mod->target);
    return bridge.release();
}

svrun_sc::SvrunScModuleBridge* create_dma_quantum_master(
    SvrunScRuntime* rt,
    const char* instance_name,
    SvrunScStatus* out_status
) {
    (void)out_status;
    auto bridge = std::make_unique<svrun_sc::SvrunScModuleBridge>(rt);
    auto* mod = bridge->emplace_module<svrun_sc_fixtures::DmaQuantumMaster>(instance_name);
    svrun_sc::mark_has_live_threads(rt);
    bridge->auto_bind_module(mod);
    register_initiator_aliases(rt, instance_name, "initiator", &mod->initiator);
    return bridge.release();
}

svrun_sc::SvrunScModuleBridge* create_dma_quantum_system(
    SvrunScRuntime* rt,
    const char* instance_name,
    SvrunScStatus* out_status
) {
    (void)out_status;
    auto bridge = std::make_unique<svrun_sc::SvrunScModuleBridge>(rt);
    auto* mod = bridge->emplace_module<svrun_sc_fixtures::DmaQuantumSystem>(instance_name);
    svrun_sc::mark_has_live_threads(rt);
    bridge->auto_bind_module(mod);
    return bridge.release();
}

svrun_sc::SvrunScModuleBridge* create_clock_edge_probe(
    SvrunScRuntime* rt,
    const char* instance_name,
    SvrunScStatus* out_status
) {
    (void)out_status;
    auto bridge = std::make_unique<svrun_sc::SvrunScModuleBridge>(rt);
    auto* mod = bridge->emplace_module<ClockEdgeProbe>(instance_name);
    bridge->auto_bind_module(mod);
    return bridge.release();
}

svrun_sc::SvrunScModuleBridge* create_one_writer_conflict_probe(
    SvrunScRuntime* rt,
    const char* instance_name,
    SvrunScStatus* out_status
) {
    (void)out_status;
    auto bridge = std::make_unique<svrun_sc::SvrunScModuleBridge>(rt);
    bridge->emplace_module<OneWriterConflictProbe>(instance_name);
    return bridge.release();
}

} // namespace

namespace svrun_sc {

void register_m3_probe_factories() {
    register_module_factory("SigTypesProbe", &create_sig_types_probe);
    register_module_factory("XSinkRef", &create_x_sink_ref);
    register_module_factory("XSinkConsumer", &create_x_sink_consumer);
    register_module_factory("TlmRegBankTarget", &create_tlm_regbank_target);
    register_module_factory("AxiLitePinToTlmBridge", &create_axilite_pin_to_tlm);
    register_module_factory("SramTlmTarget", &create_sram_tlm_target);
    register_module_factory("DmaQuantumMaster", &create_dma_quantum_master);
    register_module_factory("DmaQuantumSystem", &create_dma_quantum_system);
    register_module_factory("ClockEdgeProbe", &create_clock_edge_probe);
    register_module_factory("OneWriterConflictProbe", &create_one_writer_conflict_probe);
}

} // namespace svrun_sc

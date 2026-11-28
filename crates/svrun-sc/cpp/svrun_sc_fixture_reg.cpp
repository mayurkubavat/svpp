#include "svrun_sc_ports.hpp"

#include "../tests/fixtures/axi_lite_regbank/sc/tlm_regbank_ref.hpp"
#include "../tests/fixtures/cdc_async_rst_multiclk/sc/cdc_pulse_sync_ref.hpp"
#include "../tests/fixtures/comb_alu/sc/comb_alu_ref.hpp"
#include "../tests/fixtures/pipelined_alu/sc/pipelined_alu_ref.hpp"
#include "../tests/fixtures/rr_arbiter/sc/rr_arbiter_ref.hpp"
#include "../tests/fixtures/sync_fifo/sc/sync_fifo_ref.hpp"
#include "../tests/fixtures/wide_crypto_delta/sc/wide_crypto_crc_ref.hpp"

#include <memory>

namespace {

template <typename Mod>
svrun_sc::SvrunScModuleBridge* create_auto_bound_fixture(
    SvrunScRuntime* rt,
    const char* instance_name,
    SvrunScStatus* out_status
) {
    (void)out_status;
    auto bridge = std::make_unique<svrun_sc::SvrunScModuleBridge>(rt);
    auto* mod = bridge->emplace_module<Mod>(instance_name);
    bridge->auto_bind_module(mod);
    return bridge.release();
}

} // namespace

namespace svrun_sc {

void register_e2e_fixture_factories() {
    register_module_factory(
        "AxiLiteRegBankRef",
        &create_auto_bound_fixture<svrun_sc_fixtures::AxiLiteRegBankRef>);
    register_module_factory(
        "CombAluRef",
        &create_auto_bound_fixture<svrun_sc_fixtures::CombAluRef>);
    register_module_factory(
        "SyncFifoRef",
        &create_auto_bound_fixture<svrun_sc_fixtures::SyncFifoRef>);
    register_module_factory(
        "PipelinedAluRef",
        &create_auto_bound_fixture<svrun_sc_fixtures::PipelinedAluRef>);
    register_module_factory(
        "RrArbiterRef",
        &create_auto_bound_fixture<svrun_sc_fixtures::RrArbiterRef>);
    register_module_factory(
        "CdcPulseSyncRef",
        &create_auto_bound_fixture<svrun_sc_fixtures::CdcPulseSyncRef>);
    register_module_factory(
        "WideCryptoCrcRef",
        &create_auto_bound_fixture<svrun_sc_fixtures::WideCryptoCrcRef>);
}

} // namespace svrun_sc

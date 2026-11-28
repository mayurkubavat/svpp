#ifndef SVRUN_SC_TLM_HPP
#define SVRUN_SC_TLM_HPP

#include "svrun_sc_runtime.hpp"

#ifdef __cplusplus
#include <cstddef>
#include <cstdint>

#include <systemc>
#include <tlm>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SvrunScTlmInitiator SvrunScTlmInitiator;
typedef struct SvrunScTlmTarget SvrunScTlmTarget;
typedef struct SvrunScQuantumKeeper SvrunScQuantumKeeper;

enum SvrunScTlmCmd {
    SVRUN_TLM_READ = 0,
    SVRUN_TLM_WRITE = 1,
    SVRUN_TLM_IGNORE = 2
};

enum SvrunScTlmStatus {
    SVRUN_TLM_OK = 1,
    SVRUN_TLM_INCOMPLETE = 0,
    SVRUN_TLM_GENERIC_ERROR = -1,
    SVRUN_TLM_ADDRESS_ERROR = -2,
    SVRUN_TLM_COMMAND_ERROR = -3,
    SVRUN_TLM_BURST_ERROR = -4,
    SVRUN_TLM_BYTE_ENABLE_ERROR = -5
};

typedef struct SvrunScTlmTxn {
    int32_t cmd;
    uint64_t addr;
    uint8_t* data;
    uint32_t data_len;
    const uint8_t* byte_enable;
    uint32_t byte_enable_len;
    uint32_t streaming_width;
    uint64_t delay_ps;
    int32_t status;
    uint8_t dmi_allowed;
} SvrunScTlmTxn;

typedef void (*SvrunScTlmTargetCallback)(
    void* user_data,
    int32_t cmd,
    uint64_t addr,
    uint8_t* data,
    uint32_t data_len,
    const uint8_t* byte_enable,
    uint32_t byte_enable_len,
    uint32_t streaming_width,
    uint64_t* io_delay_ps,
    int32_t* out_status,
    uint8_t* out_panicked,
    char* out_panic_msg,
    size_t panic_msg_cap
);

SvrunScTlmInitiator* svrun_sc_tlm_initiator_attach(
    SvrunScRuntime* rt,
    const char* target_socket_name,
    uint8_t threaded,
    SvrunScStatus* out_status
);

int32_t svrun_sc_tlm_initiator_b_transport(
    SvrunScRuntime* rt,
    SvrunScTlmInitiator* init,
    SvrunScTlmTxn* io_txn,
    SvrunScStatus* out_status
);

int32_t svrun_sc_tlm_initiator_b_transport_threaded(
    SvrunScRuntime* rt,
    SvrunScTlmInitiator* init,
    SvrunScTlmTxn* io_txn,
    SvrunScStatus* out_status
);

int32_t svrun_sc_tlm_initiator_qk_inc_ps(
    SvrunScRuntime* rt,
    SvrunScTlmInitiator* init,
    uint64_t delta_ps,
    SvrunScStatus* out_status
);

int32_t svrun_sc_tlm_initiator_qk_set_ps(
    SvrunScRuntime* rt,
    SvrunScTlmInitiator* init,
    uint64_t local_ps,
    SvrunScStatus* out_status
);

int32_t svrun_sc_tlm_initiator_qk_reset(
    SvrunScRuntime* rt,
    SvrunScTlmInitiator* init,
    SvrunScStatus* out_status
);

uint8_t svrun_sc_tlm_initiator_qk_need_sync(
    const SvrunScRuntime* rt,
    const SvrunScTlmInitiator* init
);

uint64_t svrun_sc_tlm_initiator_qk_local_time_ps(
    const SvrunScRuntime* rt,
    const SvrunScTlmInitiator* init
);

uint64_t svrun_sc_tlm_initiator_qk_current_time_ps(
    const SvrunScRuntime* rt,
    const SvrunScTlmInitiator* init
);

int32_t svrun_sc_tlm_initiator_qk_sync_threaded(
    SvrunScRuntime* rt,
    SvrunScTlmInitiator* init,
    SvrunScStatus* out_status
);

SvrunScTlmTarget* svrun_sc_tlm_target_create(
    SvrunScRuntime* rt,
    const char* socket_name,
    SvrunScTlmTargetCallback cb,
    void* user_data,
    SvrunScStatus* out_status
);

int32_t svrun_sc_tlm_bind_initiator_to_target(
    SvrunScRuntime* rt,
    const char* initiator_socket_name,
    const char* target_socket_name,
    SvrunScStatus* out_status
);

SvrunScQuantumKeeper* svrun_sc_qk_create(
    SvrunScRuntime* rt,
    SvrunScStatus* out_status
);

int32_t svrun_sc_qk_set_global_quantum_ps(
    SvrunScRuntime* rt,
    SvrunScQuantumKeeper* qk,
    uint64_t quantum_ps,
    SvrunScStatus* out_status
);

uint64_t svrun_sc_qk_get_global_quantum_ps(const SvrunScRuntime* rt);

int32_t svrun_sc_qk_inc_ps(
    SvrunScRuntime* rt,
    SvrunScQuantumKeeper* qk,
    uint64_t delta_ps,
    SvrunScStatus* out_status
);

int32_t svrun_sc_qk_set_ps(
    SvrunScRuntime* rt,
    SvrunScQuantumKeeper* qk,
    uint64_t local_ps,
    SvrunScStatus* out_status
);

int32_t svrun_sc_qk_reset(
    SvrunScRuntime* rt,
    SvrunScQuantumKeeper* qk,
    SvrunScStatus* out_status
);

uint8_t svrun_sc_qk_need_sync(
    const SvrunScRuntime* rt,
    const SvrunScQuantumKeeper* qk
);

uint64_t svrun_sc_qk_local_time_ps(
    const SvrunScRuntime* rt,
    const SvrunScQuantumKeeper* qk
);

uint64_t svrun_sc_qk_current_time_ps(
    const SvrunScRuntime* rt,
    const SvrunScQuantumKeeper* qk
);

int32_t svrun_sc_qk_schedule_sync(
    SvrunScRuntime* rt,
    SvrunScQuantumKeeper* qk,
    uint8_t* out_scheduled,
    uint64_t* out_target_ps,
    SvrunScStatus* out_status
);

#ifdef __cplusplus
} // extern "C"

namespace svrun_sc {

void register_tlm_target_socket(
    SvrunScRuntime* rt,
    const char* name,
    tlm::tlm_target_socket<32>* socket
);

void register_tlm_initiator_socket(
    SvrunScRuntime* rt,
    const char* name,
    tlm::tlm_initiator_socket<32>* socket
);

tlm::tlm_target_socket<32>* find_tlm_target_socket(
    const SvrunScRuntime* rt,
    const char* name
);

tlm::tlm_initiator_socket<32>* find_tlm_initiator_socket(
    const SvrunScRuntime* rt,
    const char* name
);

} // namespace svrun_sc
#endif

#endif // SVRUN_SC_TLM_HPP

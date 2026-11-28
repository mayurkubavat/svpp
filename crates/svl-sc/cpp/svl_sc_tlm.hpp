#ifndef SVL_SC_TLM_HPP
#define SVL_SC_TLM_HPP

#include "svl_sc_runtime.hpp"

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

typedef struct SvlScTlmInitiator SvlScTlmInitiator;
typedef struct SvlScTlmTarget SvlScTlmTarget;
typedef struct SvlScQuantumKeeper SvlScQuantumKeeper;

enum SvlScTlmCmd {
    SVL_TLM_READ = 0,
    SVL_TLM_WRITE = 1,
    SVL_TLM_IGNORE = 2
};

enum SvlScTlmStatus {
    SVL_TLM_OK = 1,
    SVL_TLM_INCOMPLETE = 0,
    SVL_TLM_GENERIC_ERROR = -1,
    SVL_TLM_ADDRESS_ERROR = -2,
    SVL_TLM_COMMAND_ERROR = -3,
    SVL_TLM_BURST_ERROR = -4,
    SVL_TLM_BYTE_ENABLE_ERROR = -5
};

typedef struct SvlScTlmTxn {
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
} SvlScTlmTxn;

typedef void (*SvlScTlmTargetCallback)(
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

SvlScTlmInitiator* svl_sc_tlm_initiator_attach(
    SvlScRuntime* rt,
    const char* target_socket_name,
    uint8_t threaded,
    SvlScStatus* out_status
);

int32_t svl_sc_tlm_initiator_b_transport(
    SvlScRuntime* rt,
    SvlScTlmInitiator* init,
    SvlScTlmTxn* io_txn,
    SvlScStatus* out_status
);

int32_t svl_sc_tlm_initiator_b_transport_threaded(
    SvlScRuntime* rt,
    SvlScTlmInitiator* init,
    SvlScTlmTxn* io_txn,
    SvlScStatus* out_status
);

int32_t svl_sc_tlm_initiator_qk_inc_ps(
    SvlScRuntime* rt,
    SvlScTlmInitiator* init,
    uint64_t delta_ps,
    SvlScStatus* out_status
);

int32_t svl_sc_tlm_initiator_qk_set_ps(
    SvlScRuntime* rt,
    SvlScTlmInitiator* init,
    uint64_t local_ps,
    SvlScStatus* out_status
);

int32_t svl_sc_tlm_initiator_qk_reset(
    SvlScRuntime* rt,
    SvlScTlmInitiator* init,
    SvlScStatus* out_status
);

uint8_t svl_sc_tlm_initiator_qk_need_sync(
    const SvlScRuntime* rt,
    const SvlScTlmInitiator* init
);

uint64_t svl_sc_tlm_initiator_qk_local_time_ps(
    const SvlScRuntime* rt,
    const SvlScTlmInitiator* init
);

uint64_t svl_sc_tlm_initiator_qk_current_time_ps(
    const SvlScRuntime* rt,
    const SvlScTlmInitiator* init
);

int32_t svl_sc_tlm_initiator_qk_sync_threaded(
    SvlScRuntime* rt,
    SvlScTlmInitiator* init,
    SvlScStatus* out_status
);

SvlScTlmTarget* svl_sc_tlm_target_create(
    SvlScRuntime* rt,
    const char* socket_name,
    SvlScTlmTargetCallback cb,
    void* user_data,
    SvlScStatus* out_status
);

int32_t svl_sc_tlm_bind_initiator_to_target(
    SvlScRuntime* rt,
    const char* initiator_socket_name,
    const char* target_socket_name,
    SvlScStatus* out_status
);

SvlScQuantumKeeper* svl_sc_qk_create(
    SvlScRuntime* rt,
    SvlScStatus* out_status
);

int32_t svl_sc_qk_set_global_quantum_ps(
    SvlScRuntime* rt,
    SvlScQuantumKeeper* qk,
    uint64_t quantum_ps,
    SvlScStatus* out_status
);

uint64_t svl_sc_qk_get_global_quantum_ps(const SvlScRuntime* rt);

int32_t svl_sc_qk_inc_ps(
    SvlScRuntime* rt,
    SvlScQuantumKeeper* qk,
    uint64_t delta_ps,
    SvlScStatus* out_status
);

int32_t svl_sc_qk_set_ps(
    SvlScRuntime* rt,
    SvlScQuantumKeeper* qk,
    uint64_t local_ps,
    SvlScStatus* out_status
);

int32_t svl_sc_qk_reset(
    SvlScRuntime* rt,
    SvlScQuantumKeeper* qk,
    SvlScStatus* out_status
);

uint8_t svl_sc_qk_need_sync(
    const SvlScRuntime* rt,
    const SvlScQuantumKeeper* qk
);

uint64_t svl_sc_qk_local_time_ps(
    const SvlScRuntime* rt,
    const SvlScQuantumKeeper* qk
);

uint64_t svl_sc_qk_current_time_ps(
    const SvlScRuntime* rt,
    const SvlScQuantumKeeper* qk
);

int32_t svl_sc_qk_schedule_sync(
    SvlScRuntime* rt,
    SvlScQuantumKeeper* qk,
    uint8_t* out_scheduled,
    uint64_t* out_target_ps,
    SvlScStatus* out_status
);

#ifdef __cplusplus
} // extern "C"

namespace svl_sc {

void register_tlm_target_socket(
    SvlScRuntime* rt,
    const char* name,
    tlm::tlm_target_socket<32>* socket
);

void register_tlm_initiator_socket(
    SvlScRuntime* rt,
    const char* name,
    tlm::tlm_initiator_socket<32>* socket
);

tlm::tlm_target_socket<32>* find_tlm_target_socket(
    const SvlScRuntime* rt,
    const char* name
);

tlm::tlm_initiator_socket<32>* find_tlm_initiator_socket(
    const SvlScRuntime* rt,
    const char* name
);

} // namespace svl_sc
#endif

#endif // SVL_SC_TLM_HPP

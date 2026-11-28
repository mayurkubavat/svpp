#ifndef SVRUN_SC_RUNTIME_HPP
#define SVRUN_SC_RUNTIME_HPP

#ifdef __cplusplus
#include <cstddef>
#include <cstdint>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SvrunScRuntime SvrunScRuntime;
typedef struct SvrunScProbe SvrunScProbe;

enum SvrunScStatusCode {
    SVRUN_SC_OK = 0,
    SVRUN_SC_ERR_INVALID_ARG = 1,
    SVRUN_SC_ERR_RUNTIME = 2,
    SVRUN_SC_ERR_STOPPED = 3,
    SVRUN_SC_ERR_FATAL_REPORT = 4,
    SVRUN_SC_ERR_UNKNOWN_CPP = 5,
    SVRUN_SC_ERR_INVALID_TIME = 6,
    SVRUN_SC_ERR_DELTA_LIMIT = 7
};

typedef struct SvrunScStatus {
    int32_t code;
    int32_t severity;
    uint64_t time_ps;
    char id[128];
    char msg[512];
} SvrunScStatus;

typedef struct SvrunScConfig {
    uint64_t timescale_ps_per_tick;
    uint64_t global_quantum_ps;
    uint8_t has_global_quantum;
} SvrunScConfig;

SvrunScRuntime* svrun_sc_runtime_create(const SvrunScConfig* cfg, SvrunScStatus* out_status);
void svrun_sc_runtime_destroy(SvrunScRuntime* rt);

int32_t svrun_sc_runtime_elaborate(SvrunScRuntime* rt, SvrunScStatus* out_status);
int32_t svrun_sc_runtime_step_delta(
    SvrunScRuntime* rt,
    uint8_t* out_more_deltas,
    SvrunScStatus* out_status
);
int32_t svrun_sc_runtime_advance_to(
    SvrunScRuntime* rt,
    uint64_t target_ps,
    SvrunScStatus* out_status
);
int32_t svrun_sc_runtime_set_max_deltas(
    SvrunScRuntime* rt,
    uint64_t max_deltas,
    SvrunScStatus* out_status
);

uint8_t svrun_sc_runtime_has_pending_current(const SvrunScRuntime* rt);
uint8_t svrun_sc_runtime_next_pending_ps(const SvrunScRuntime* rt, uint64_t* out_ps);
uint64_t svrun_sc_runtime_time_ps(const SvrunScRuntime* rt);
uint64_t svrun_sc_runtime_delta_count(const SvrunScRuntime* rt);
uint8_t svrun_sc_runtime_is_stopped(const SvrunScRuntime* rt);
uint8_t svrun_sc_runtime_last_teardown_retired(void);

// Compiled SystemC 3.0 SC_MODULE / SC_THREAD test probes for unit_runtime_multi.rs.
SvrunScProbe* svrun_sc_probe_attach_delta_chain(SvrunScRuntime* rt, SvrunScStatus* out_status);
uint32_t svrun_sc_probe_delta_chain_s3(const SvrunScProbe* probe);
uint32_t svrun_sc_probe_delta_chain_steps(const SvrunScProbe* probe);

SvrunScProbe* svrun_sc_probe_attach_mixed_delta_timed(
    SvrunScRuntime* rt,
    SvrunScStatus* out_status
);
uint32_t svrun_sc_probe_mixed_stage(const SvrunScProbe* probe);
uint32_t svrun_sc_probe_mixed_sig_seen(const SvrunScProbe* probe);

SvrunScProbe* svrun_sc_probe_attach_clean_exit_thread(
    SvrunScRuntime* rt,
    SvrunScStatus* out_status
);
uint32_t svrun_sc_probe_clean_exit_runs(const SvrunScProbe* probe);

SvrunScProbe* svrun_sc_probe_attach_infinite_thread(
    SvrunScRuntime* rt,
    SvrunScStatus* out_status
);
uint32_t svrun_sc_probe_infinite_ticks(const SvrunScProbe* probe);

SvrunScProbe* svrun_sc_probe_attach_fatal_report(
    SvrunScRuntime* rt,
    uint8_t is_fatal,
    uint8_t in_thread,
    SvrunScStatus* out_status
);

SvrunScProbe* svrun_sc_probe_attach_timed_delta_loop(
    SvrunScRuntime* rt,
    uint64_t delay_ps,
    SvrunScStatus* out_status
);

#ifdef __cplusplus
} // extern "C"

namespace svrun_sc {

using CleanupFn = void (*)(void*);

void register_owned_cleanup(SvrunScRuntime* rt, void* ptr, CleanupFn fn);
void fill_status(
    SvrunScStatus* out_status,
    int32_t code,
    int32_t severity,
    uint64_t time_ps,
    const char* id,
    const char* msg
);
void clear_status(SvrunScStatus* out_status);
int32_t ensure_elaborated(SvrunScRuntime* rt, SvrunScStatus* out_status);
uint64_t runtime_time_ps(const SvrunScRuntime* rt);
void mark_has_live_threads(SvrunScRuntime* rt);
void mark_fatal_faulted(SvrunScRuntime* rt);

} // namespace svrun_sc
#endif

#endif // SVRUN_SC_RUNTIME_HPP

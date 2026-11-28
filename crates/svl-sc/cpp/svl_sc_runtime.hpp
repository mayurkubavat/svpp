#ifndef SVL_SC_RUNTIME_HPP
#define SVL_SC_RUNTIME_HPP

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

typedef struct SvlScRuntime SvlScRuntime;
typedef struct SvlScProbe SvlScProbe;

enum SvlScStatusCode {
    SVL_SC_OK = 0,
    SVL_SC_ERR_INVALID_ARG = 1,
    SVL_SC_ERR_RUNTIME = 2,
    SVL_SC_ERR_STOPPED = 3,
    SVL_SC_ERR_FATAL_REPORT = 4,
    SVL_SC_ERR_UNKNOWN_CPP = 5,
    SVL_SC_ERR_INVALID_TIME = 6,
    SVL_SC_ERR_DELTA_LIMIT = 7
};

typedef struct SvlScStatus {
    int32_t code;
    int32_t severity;
    uint64_t time_ps;
    char id[128];
    char msg[512];
} SvlScStatus;

typedef struct SvlScConfig {
    uint64_t timescale_ps_per_tick;
    uint64_t global_quantum_ps;
    uint8_t has_global_quantum;
} SvlScConfig;

SvlScRuntime* svl_sc_runtime_create(const SvlScConfig* cfg, SvlScStatus* out_status);
void svl_sc_runtime_destroy(SvlScRuntime* rt);

int32_t svl_sc_runtime_elaborate(SvlScRuntime* rt, SvlScStatus* out_status);
int32_t svl_sc_runtime_step_delta(
    SvlScRuntime* rt,
    uint8_t* out_more_deltas,
    SvlScStatus* out_status
);
int32_t svl_sc_runtime_advance_to(
    SvlScRuntime* rt,
    uint64_t target_ps,
    SvlScStatus* out_status
);
int32_t svl_sc_runtime_set_max_deltas(
    SvlScRuntime* rt,
    uint64_t max_deltas,
    SvlScStatus* out_status
);

uint8_t svl_sc_runtime_has_pending_current(const SvlScRuntime* rt);
uint8_t svl_sc_runtime_next_pending_ps(const SvlScRuntime* rt, uint64_t* out_ps);
uint64_t svl_sc_runtime_time_ps(const SvlScRuntime* rt);
uint64_t svl_sc_runtime_delta_count(const SvlScRuntime* rt);
uint8_t svl_sc_runtime_is_stopped(const SvlScRuntime* rt);
uint8_t svl_sc_runtime_last_teardown_retired(void);

// Compiled SystemC 3.0 SC_MODULE / SC_THREAD test probes for unit_runtime_multi.rs.
SvlScProbe* svl_sc_probe_attach_delta_chain(SvlScRuntime* rt, SvlScStatus* out_status);
uint32_t svl_sc_probe_delta_chain_s3(const SvlScProbe* probe);
uint32_t svl_sc_probe_delta_chain_steps(const SvlScProbe* probe);

SvlScProbe* svl_sc_probe_attach_mixed_delta_timed(
    SvlScRuntime* rt,
    SvlScStatus* out_status
);
uint32_t svl_sc_probe_mixed_stage(const SvlScProbe* probe);
uint32_t svl_sc_probe_mixed_sig_seen(const SvlScProbe* probe);

SvlScProbe* svl_sc_probe_attach_clean_exit_thread(
    SvlScRuntime* rt,
    SvlScStatus* out_status
);
uint32_t svl_sc_probe_clean_exit_runs(const SvlScProbe* probe);

SvlScProbe* svl_sc_probe_attach_infinite_thread(
    SvlScRuntime* rt,
    SvlScStatus* out_status
);
uint32_t svl_sc_probe_infinite_ticks(const SvlScProbe* probe);

SvlScProbe* svl_sc_probe_attach_fatal_report(
    SvlScRuntime* rt,
    uint8_t is_fatal,
    uint8_t in_thread,
    SvlScStatus* out_status
);

SvlScProbe* svl_sc_probe_attach_timed_delta_loop(
    SvlScRuntime* rt,
    uint64_t delay_ps,
    SvlScStatus* out_status
);

#ifdef __cplusplus
} // extern "C"

namespace svl_sc {

using CleanupFn = void (*)(void*);

void register_owned_cleanup(SvlScRuntime* rt, void* ptr, CleanupFn fn);
void fill_status(
    SvlScStatus* out_status,
    int32_t code,
    int32_t severity,
    uint64_t time_ps,
    const char* id,
    const char* msg
);
void clear_status(SvlScStatus* out_status);
int32_t ensure_elaborated(SvlScRuntime* rt, SvlScStatus* out_status);
uint64_t runtime_time_ps(const SvlScRuntime* rt);
void mark_has_live_threads(SvlScRuntime* rt);
void mark_fatal_faulted(SvlScRuntime* rt);

} // namespace svl_sc
#endif

#endif // SVL_SC_RUNTIME_HPP

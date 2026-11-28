#include "svrun_sc_runtime.hpp"

#include <algorithm>
#include <cstring>
#include <exception>
#include <string>
#include <utility>
#include <vector>

#include <systemc>
#include <tlm>

// Retain _sc_main in this TU so macOS -Wl,-dead_strip never drops it from the static archive.
#if defined(__GNUC__) || defined(__clang__)
extern "C" __attribute__((used)) int sc_main(int, char**) { return 0; }
#else
extern "C" int sc_main(int, char**) { return 0; }
#endif

namespace {

struct SvrunReportCapture {
    bool has_error = false;
    int32_t severity = -1;
    uint64_t time_ps = 0;
    std::string id;
    std::string msg;
};

SvrunReportCapture* g_capture = nullptr;
SvrunScRuntime* g_active_runtime = nullptr;
bool g_last_teardown_retired = false;

class ScopedCapture final {
public:
    explicit ScopedCapture(SvrunReportCapture& next) : prev_(g_capture) {
        g_capture = &next;
    }
    ~ScopedCapture() {
        g_capture = prev_;
    }
    ScopedCapture(const ScopedCapture&) = delete;
    ScopedCapture& operator=(const ScopedCapture&) = delete;

private:
    SvrunReportCapture* prev_;
};

void svrun_report_handler(
    const sc_core::sc_report& rep,
    const sc_core::sc_actions& actions
) {
    if ((actions & sc_core::SC_DO_NOTHING) != 0) {
        return;
    }
    if (rep.get_severity() == sc_core::SC_FATAL) {
        svrun_sc::mark_fatal_faulted(g_active_runtime);
    }
    if (g_capture != nullptr && rep.get_severity() >= sc_core::SC_ERROR) {
        g_capture->has_error = true;
        g_capture->severity = static_cast<int32_t>(rep.get_severity());
        const sc_core::sc_simcontext* simc = sc_core::sc_curr_simcontext;
        g_capture->time_ps = (simc != nullptr) ? simc->time_stamp().value() : 0;
        g_capture->id = (rep.get_msg_type() != nullptr) ? rep.get_msg_type() : "";
        const char* raw_msg = rep.get_msg();
        g_capture->msg = (raw_msg != nullptr && raw_msg[0] != '\0') ? raw_msg : rep.what();
    }
    if ((actions & (sc_core::SC_ABORT | sc_core::SC_THROW)) != 0) {
        throw rep;
    }
    const sc_core::sc_actions filtered = actions & ~sc_core::SC_DISPLAY;
    if (filtered != 0) {
        sc_core::sc_report_handler::default_handler(rep, filtered);
    }
}

void copy_cstr(char* dst, size_t cap, const char* src) {
    if (dst == nullptr || cap == 0) {
        return;
    }
    if (src == nullptr) {
        dst[0] = '\0';
        return;
    }
    const size_t len = std::min(cap - 1, std::strlen(src));
    if (len > 0) {
        std::memcpy(dst, src, len);
    }
    dst[len] = '\0';
}

bool object_tree_has_live_thread(const sc_core::sc_object* obj) {
    if (obj == nullptr) {
        return false;
    }
    // Check handle on current object.
    const sc_core::sc_process_handle h(const_cast<sc_core::sc_object*>(obj));
    if (h.valid()) {
        const sc_core::sc_curr_proc_kind kind = h.proc_kind();
        if ((kind == sc_core::SC_THREAD_PROC_ || kind == sc_core::SC_CTHREAD_PROC_) &&
            !h.terminated()) {
            return true;
        }
    }
    const std::vector<sc_core::sc_object*>& children = obj->get_child_objects();
    for (const sc_core::sc_object* child : children) {
        if (object_tree_has_live_thread(child)) {
            return true;
        }
    }
    return false;
}

bool has_live_threads(const sc_core::sc_simcontext* simc) {
    if (simc == nullptr) {
        return false;
    }
    const std::vector<sc_core::sc_object*>& tops = sc_core::sc_get_top_level_objects(simc);
    for (const sc_core::sc_object* obj : tops) {
        if (object_tree_has_live_thread(obj)) {
            return true;
        }
    }
    return false;
}

bool has_non_process_top_objects(const sc_core::sc_simcontext* simc) {
    if (simc == nullptr) {
        return false;
    }
    // sc_method_process / terminated sc_thread_process are reparented to top-level
    // when ~sc_module() runs and are owned by simc's process table; only non-process
    // top-level objects (e.g., an external sc_module still alive) forbid delete simc.
    const std::vector<sc_core::sc_object*>& tops = sc_core::sc_get_top_level_objects(simc);
    for (const sc_core::sc_object* obj : tops) {
        if (obj == nullptr) {
            continue;
        }
        const sc_core::sc_process_handle h(const_cast<sc_core::sc_object*>(obj));
        if (!h.valid()) {
            return true;
        }
    }
    return false;
}

class SvrunStageCallback final : public sc_core::sc_stage_callback_if {
public:
    sc_core::sc_simcontext* simc = nullptr;
    bool pause_on_update = false;
    uint64_t max_deltas_per_ts = 0;
    uint64_t last_ts_ps = 0;
    uint64_t deltas_at_ts = 0;
    bool delta_limit_hit = false;

    void reset_delta_guard(uint64_t now_ps, uint64_t max_deltas) {
        max_deltas_per_ts = max_deltas;
        last_ts_ps = now_ps;
        deltas_at_ts = 0;
        delta_limit_hit = false;
    }

    void stage_callback(const sc_core::sc_stage& stage) override {
        if (stage == sc_core::SC_POST_UPDATE) {
            if (max_deltas_per_ts > 0 && simc != nullptr) {
                const uint64_t cur_ps = simc->time_stamp().value();
                if (cur_ps != last_ts_ps) {
                    last_ts_ps = cur_ps;
                    deltas_at_ts = 0;
                }
                ++deltas_at_ts;
                if (deltas_at_ts >= max_deltas_per_ts &&
                    sc_core::sc_pending_activity_at_current_time(simc)) {
                    delta_limit_hit = true;
                    sc_core::sc_pause();
                    return;
                }
            }
            if (pause_on_update) {
                sc_core::sc_pause();
            }
        }
    }
};

struct CleanupEntry {
    void* ptr;
    svrun_sc::CleanupFn fn;
};

int32_t report_exception_to_status(
    const sc_core::sc_report& r,
    const sc_core::sc_simcontext* simc,
    SvrunScStatus* out_status
) {
    const int32_t sev = static_cast<int32_t>(r.get_severity());
    const int32_t code = (r.get_severity() == sc_core::SC_FATAL)
        ? SVRUN_SC_ERR_FATAL_REPORT
        : SVRUN_SC_ERR_RUNTIME;
    const uint64_t time_ps = (simc != nullptr) ? simc->time_stamp().value() : 0;
    const char* id = (r.get_msg_type() != nullptr) ? r.get_msg_type() : "SystemC";
    const char* raw_msg = r.get_msg();
    const char* msg = (raw_msg != nullptr && raw_msg[0] != '\0') ? raw_msg : r.what();
    svrun_sc::fill_status(out_status, code, sev, time_ps, id, msg);
    return code;
}

int32_t check_post_step_error(
    const SvrunReportCapture& cap,
    sc_core::sc_simcontext* simc,
    SvrunScStatus* out_status
) {
    if (cap.has_error || simc->sim_status() == sc_core::SC_SIM_ERROR || simc->get_error()) {
        const int32_t sev = cap.has_error ? cap.severity : static_cast<int32_t>(sc_core::SC_ERROR);
        const int32_t code = (sev == static_cast<int32_t>(sc_core::SC_FATAL))
            ? SVRUN_SC_ERR_FATAL_REPORT
            : SVRUN_SC_ERR_RUNTIME;
        svrun_sc::fill_status(
            out_status,
            code,
            sev,
            cap.has_error ? cap.time_ps : simc->time_stamp().value(),
            cap.id.empty() ? "SystemC" : cap.id.c_str(),
            cap.msg.empty() ? "SystemC simulation error" : cap.msg.c_str()
        );
        return code;
    }
    return SVRUN_SC_OK;
}

bool is_context_stopped(const sc_core::sc_simcontext* simc) {
    const sc_core::sc_status st = simc->get_status();
    return st == sc_core::SC_STOPPED || st == sc_core::SC_END_OF_SIMULATION;
}

} // namespace

struct SvrunScRuntime {
    sc_core::sc_simcontext* simc = nullptr;
    sc_core::sc_report_handler_proc prev_handler = nullptr;
    SvrunStageCallback stage_cb;
    bool cb_registered = false;
    bool elaborated = false;
    bool initialized = false;
    bool force_retire = false;
    bool fatal_faulted = false;
    uint64_t max_sc_deltas = 10000;
    std::vector<CleanupEntry> cleanups;
};

namespace {

bool is_runtime_stopped(const SvrunScRuntime* rt) {
    if (rt == nullptr || rt->simc == nullptr) {
        return true;
    }
    return rt->fatal_faulted || is_context_stopped(rt->simc);
}

} // namespace

namespace svrun_sc {

void mark_fatal_faulted(SvrunScRuntime* rt) {
    if (rt != nullptr) {
        rt->fatal_faulted = true;
    }
}

void clear_status(SvrunScStatus* out_status) {
    if (out_status == nullptr) {
        return;
    }
    out_status->code = SVRUN_SC_OK;
    out_status->severity = -1;
    out_status->time_ps = 0;
    out_status->id[0] = '\0';
    out_status->msg[0] = '\0';
}

void fill_status(
    SvrunScStatus* out_status,
    int32_t code,
    int32_t severity,
    uint64_t time_ps,
    const char* id,
    const char* msg
) {
    if (out_status == nullptr) {
        return;
    }
    out_status->code = code;
    out_status->severity = severity;
    out_status->time_ps = time_ps;
    copy_cstr(out_status->id, sizeof(out_status->id), id);
    copy_cstr(out_status->msg, sizeof(out_status->msg), msg);
}

void register_owned_cleanup(SvrunScRuntime* rt, void* ptr, CleanupFn fn) {
    if (rt != nullptr && fn != nullptr) {
        rt->cleanups.push_back(CleanupEntry{ptr, fn});
    }
}

int32_t ensure_elaborated(SvrunScRuntime* rt, SvrunScStatus* out_status) {
    return svrun_sc_runtime_elaborate(rt, out_status);
}

uint64_t runtime_time_ps(const SvrunScRuntime* rt) {
    return svrun_sc_runtime_time_ps(rt);
}

void mark_has_live_threads(SvrunScRuntime* rt) {
    if (rt != nullptr) {
        rt->force_retire = true;
    }
}

} // namespace svrun_sc

extern "C" {

SvrunScRuntime* svrun_sc_runtime_create(const SvrunScConfig* cfg, SvrunScStatus* out_status) {
    svrun_sc::clear_status(out_status);
    if (cfg == nullptr || cfg->timescale_ps_per_tick == 0) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            0,
            "InvalidConfig",
            "timescale_ps_per_tick must be >= 1"
        );
        return nullptr;
    }

    SvrunReportCapture cap;
    ScopedCapture scoped(cap);
    sc_core::sc_report_handler_proc prev_handler =
        sc_core::sc_report_handler::set_handler(&svrun_report_handler);
    SvrunScRuntime* rt = nullptr;
    sc_core::sc_simcontext* ctx = nullptr;

    try {
        if (sc_core::sc_curr_simcontext != nullptr) {
            if (!has_live_threads(sc_core::sc_curr_simcontext) &&
                sc_core::sc_get_top_level_objects(sc_core::sc_curr_simcontext).empty()) {
                delete sc_core::sc_curr_simcontext;
            }
            sc_core::sc_curr_simcontext = nullptr;
            sc_core::sc_default_global_context = nullptr;
        }

        ctx = new sc_core::sc_simcontext();
        sc_core::sc_curr_simcontext = ctx;
        sc_core::sc_default_global_context = ctx;

        // Must be set on the fresh context before any sc_time construction or sc_get_time_resolution().
        sc_core::sc_set_time_resolution(1, sc_core::SC_PS);

        const sc_core::sc_time quantum = (cfg->has_global_quantum != 0)
            ? sc_core::sc_time::from_value(cfg->global_quantum_ps)
            : sc_core::SC_ZERO_TIME;
        tlm::tlm_global_quantum::instance().set(quantum);

        rt = new SvrunScRuntime();
        rt->simc = ctx;
        rt->prev_handler = prev_handler;
        rt->stage_cb.simc = ctx;
        sc_core::sc_register_stage_callback(
            rt->stage_cb,
            sc_core::SC_POST_UPDATE | sc_core::SC_PRE_TIMESTEP | sc_core::SC_PRE_PAUSE
        );
        rt->cb_registered = true;
        g_active_runtime = rt;
        return rt;
    } catch (const sc_core::sc_report& r) {
        const int32_t code = report_exception_to_status(r, ctx, out_status);
        (void)code;
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, 0, "StdException", e.what());
    } catch (...) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_UNKNOWN_CPP,
            -1,
            0,
            "UnknownCpp",
            "unknown C++ exception during SystemC runtime creation"
        );
    }

    if (rt != nullptr) {
        if (rt->cb_registered) {
            try {
                sc_core::sc_unregister_stage_callback(
                    rt->stage_cb,
                    sc_core::SC_POST_UPDATE | sc_core::SC_PRE_TIMESTEP | sc_core::SC_PRE_PAUSE
                );
            } catch (...) {
            }
        }
        delete rt;
    }
    if (ctx != nullptr) {
        if (!has_live_threads(ctx) && sc_core::sc_get_top_level_objects(ctx).empty()) {
            delete ctx;
        }
        sc_core::sc_curr_simcontext = nullptr;
        sc_core::sc_default_global_context = nullptr;
    }
    sc_core::sc_report_handler::set_handler(prev_handler);
    return nullptr;
}

void svrun_sc_runtime_destroy(SvrunScRuntime* rt) {
    if (rt == nullptr) {
        return;
    }
    SvrunReportCapture cap;
    ScopedCapture scoped(cap);

    try {
        if (rt->cb_registered && rt->simc != nullptr) {
            sc_core::sc_curr_simcontext = rt->simc;
            sc_core::sc_default_global_context = rt->simc;
            sc_core::sc_unregister_stage_callback(
                rt->stage_cb,
                sc_core::SC_POST_UPDATE | sc_core::SC_PRE_TIMESTEP | sc_core::SC_PRE_PAUSE
            );
            rt->cb_registered = false;
        }
    } catch (...) {
    }

    try {
        if (rt->simc != nullptr) {
            sc_core::sc_curr_simcontext = rt->simc;
            sc_core::sc_default_global_context = rt->simc;
            const sc_core::sc_status st = rt->simc->get_status();
            if ((st & (sc_core::SC_RUNNING | sc_core::SC_PAUSED | sc_core::SC_SUSPENDED)) != 0) {
                sc_core::sc_stop();
            }
        }
    } catch (...) {
    }

    // Check live threads before owned SC_MODULEs are destroyed, since module teardown
    // removes objects from the top-level object tree.
    bool retire = rt->force_retire || has_live_threads(rt->simc);

    for (auto it = rt->cleanups.rbegin(); it != rt->cleanups.rend(); ++it) {
        try {
            if (it->fn != nullptr) {
                it->fn(it->ptr);
            }
        } catch (...) {
        }
    }
    rt->cleanups.clear();

    try {
        tlm::tlm_global_quantum::instance().set(sc_core::SC_ZERO_TIME);
    } catch (...) {
    }

    if (rt->simc != nullptr) {
        if (!retire && !has_non_process_top_objects(rt->simc)) {
            try {
                delete rt->simc;
                g_last_teardown_retired = false;
            } catch (...) {
                g_last_teardown_retired = true;
            }
        } else {
            // Retire context containing suspended QuickThreads coroutines or external modules
            // to avoid sc_cor_qt::~sc_cor_qt() SIGSEGV.
            g_last_teardown_retired = true;
        }
    }

    if (g_active_runtime == rt) {
        g_active_runtime = nullptr;
    }
    sc_core::sc_curr_simcontext = nullptr;
    sc_core::sc_default_global_context = nullptr;
    sc_core::sc_report_handler::set_handler(rt->prev_handler);
    delete rt;
}

int32_t svrun_sc_runtime_elaborate(SvrunScRuntime* rt, SvrunScStatus* out_status) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || rt->simc == nullptr) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            0,
            "InvalidArg",
            "null SystemC runtime handle"
        );
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    if (is_runtime_stopped(rt)) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_STOPPED,
            -1,
            rt->simc->time_stamp().value(),
            "Stopped",
            "SystemC simulation has already stopped"
        );
        return SVRUN_SC_ERR_STOPPED;
    }
    if (rt->elaborated) {
        return SVRUN_SC_OK;
    }

    SvrunReportCapture cap;
    ScopedCapture scoped(cap);
    try {
        sc_core::sc_curr_simcontext = rt->simc;
        sc_core::sc_default_global_context = rt->simc;
        rt->simc->initialize(true);
        const int32_t err = check_post_step_error(cap, rt->simc, out_status);
        if (err != SVRUN_SC_OK) {
            return err;
        }
        rt->elaborated = true;
        rt->initialized = true;
        return SVRUN_SC_OK;
    } catch (const sc_core::sc_report& r) {
        return report_exception_to_status(r, rt->simc, out_status);
    } catch (const std::exception& e) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_RUNTIME,
            -1,
            rt->simc->time_stamp().value(),
            "StdException",
            e.what()
        );
        return SVRUN_SC_ERR_RUNTIME;
    } catch (...) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_UNKNOWN_CPP,
            -1,
            rt->simc->time_stamp().value(),
            "UnknownCpp",
            "unknown C++ exception during SystemC elaboration"
        );
        return SVRUN_SC_ERR_UNKNOWN_CPP;
    }
}

int32_t svrun_sc_runtime_step_delta(
    SvrunScRuntime* rt,
    uint8_t* out_more_deltas,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (out_more_deltas != nullptr) {
        *out_more_deltas = 0;
    }
    if (rt == nullptr || rt->simc == nullptr || out_more_deltas == nullptr) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            0,
            "InvalidArg",
            "null pointer passed to step_delta"
        );
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    if (is_runtime_stopped(rt)) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_STOPPED,
            -1,
            rt->simc->time_stamp().value(),
            "Stopped",
            "SystemC simulation has already stopped"
        );
        return SVRUN_SC_ERR_STOPPED;
    }

    SvrunReportCapture cap;
    ScopedCapture scoped(cap);
    try {
        sc_core::sc_curr_simcontext = rt->simc;
        sc_core::sc_default_global_context = rt->simc;

        rt->stage_cb.max_deltas_per_ts = 0;
        rt->stage_cb.delta_limit_hit = false;

        if (!rt->initialized) {
            rt->stage_cb.pause_on_update = true;
            sc_core::sc_start(sc_core::SC_ZERO_TIME);
            rt->elaborated = true;
            rt->initialized = true;
        } else if (!sc_core::sc_pending_activity_at_current_time(rt->simc)) {
            // Short-circuit cleanly when current delta queue is empty to avoid W571.
            *out_more_deltas = 0;
            return SVRUN_SC_OK;
        } else {
            rt->stage_cb.pause_on_update = true;
            sc_core::sc_start(sc_core::SC_ZERO_TIME);
        }

        const int32_t err = check_post_step_error(cap, rt->simc, out_status);
        if (err != SVRUN_SC_OK) {
            if (err == SVRUN_SC_ERR_FATAL_REPORT) {
                rt->fatal_faulted = true;
            }
            return err;
        }

        *out_more_deltas = sc_core::sc_pending_activity_at_current_time(rt->simc) ? 1 : 0;
        return SVRUN_SC_OK;
    } catch (const sc_core::sc_report& r) {
        if (r.get_severity() == sc_core::SC_FATAL) {
            rt->fatal_faulted = true;
        }
        return report_exception_to_status(r, rt->simc, out_status);
    } catch (const std::exception& e) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_RUNTIME,
            -1,
            rt->simc->time_stamp().value(),
            "StdException",
            e.what()
        );
        return SVRUN_SC_ERR_RUNTIME;
    } catch (...) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_UNKNOWN_CPP,
            -1,
            rt->simc->time_stamp().value(),
            "UnknownCpp",
            "unknown C++ exception during SystemC step_delta"
        );
        return SVRUN_SC_ERR_UNKNOWN_CPP;
    }
}

int32_t svrun_sc_runtime_advance_to(
    SvrunScRuntime* rt,
    uint64_t target_ps,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || rt->simc == nullptr) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            0,
            "InvalidArg",
            "null SystemC runtime handle"
        );
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    if (is_runtime_stopped(rt)) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_STOPPED,
            -1,
            rt->simc->time_stamp().value(),
            "Stopped",
            "SystemC simulation has already stopped"
        );
        return SVRUN_SC_ERR_STOPPED;
    }

    const uint64_t now_ps = rt->simc->time_stamp().value();
    if (target_ps < now_ps) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_TIME,
            -1,
            now_ps,
            "InvalidTime",
            "cannot advance SystemC simulation backward in time"
        );
        return SVRUN_SC_ERR_INVALID_TIME;
    }
    if (target_ps == now_ps) {
        return SVRUN_SC_OK;
    }

    SvrunReportCapture cap;
    ScopedCapture scoped(cap);
    try {
        sc_core::sc_curr_simcontext = rt->simc;
        sc_core::sc_default_global_context = rt->simc;

        rt->stage_cb.pause_on_update = false;
        rt->stage_cb.reset_delta_guard(now_ps, rt->max_sc_deltas);
        const sc_core::sc_time delta = sc_core::sc_time::from_value(target_ps - now_ps);
        sc_core::sc_start(delta, sc_core::SC_RUN_TO_TIME);
        rt->elaborated = true;
        rt->initialized = true;

        const int32_t err = check_post_step_error(cap, rt->simc, out_status);
        if (err != SVRUN_SC_OK) {
            if (err == SVRUN_SC_ERR_FATAL_REPORT) {
                rt->fatal_faulted = true;
            }
            return err;
        }
        if (rt->stage_cb.delta_limit_hit) {
            svrun_sc::fill_status(
                out_status,
                SVRUN_SC_ERR_DELTA_LIMIT,
                -1,
                rt->simc->time_stamp().value(),
                "DeltaLimit",
                "SystemC delta limit exceeded during advance_to"
            );
            return SVRUN_SC_ERR_DELTA_LIMIT;
        }
        return SVRUN_SC_OK;
    } catch (const sc_core::sc_report& r) {
        if (r.get_severity() == sc_core::SC_FATAL) {
            rt->fatal_faulted = true;
        }
        return report_exception_to_status(r, rt->simc, out_status);
    } catch (const std::exception& e) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_RUNTIME,
            -1,
            rt->simc->time_stamp().value(),
            "StdException",
            e.what()
        );
        return SVRUN_SC_ERR_RUNTIME;
    } catch (...) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_UNKNOWN_CPP,
            -1,
            rt->simc->time_stamp().value(),
            "UnknownCpp",
            "unknown C++ exception during SystemC advance_to"
        );
        return SVRUN_SC_ERR_UNKNOWN_CPP;
    }
}

uint8_t svrun_sc_runtime_has_pending_current(const SvrunScRuntime* rt) {
    if (rt == nullptr || rt->simc == nullptr) {
        return 0;
    }
    try {
        return sc_core::sc_pending_activity_at_current_time(rt->simc) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

uint8_t svrun_sc_runtime_next_pending_ps(const SvrunScRuntime* rt, uint64_t* out_ps) {
    if (rt == nullptr || rt->simc == nullptr || out_ps == nullptr) {
        return 0;
    }
    try {
        sc_core::sc_time nt;
        if (!rt->simc->next_time(nt)) {
            return 0;
        }
        *out_ps = nt.value();
        return 1;
    } catch (...) {
        return 0;
    }
}

uint64_t svrun_sc_runtime_time_ps(const SvrunScRuntime* rt) {
    if (rt == nullptr || rt->simc == nullptr) {
        return 0;
    }
    try {
        return rt->simc->time_stamp().value();
    } catch (...) {
        return 0;
    }
}

uint64_t svrun_sc_runtime_delta_count(const SvrunScRuntime* rt) {
    if (rt == nullptr || rt->simc == nullptr) {
        return 0;
    }
    try {
        return rt->simc->delta_count();
    } catch (...) {
        return 0;
    }
}

int32_t svrun_sc_runtime_set_max_deltas(
    SvrunScRuntime* rt,
    uint64_t max_deltas,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || rt->simc == nullptr) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            0,
            "InvalidArg",
            "null SystemC runtime handle"
        );
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    rt->max_sc_deltas = (max_deltas == 0) ? 10000 : max_deltas;
    return SVRUN_SC_OK;
}

uint8_t svrun_sc_runtime_is_stopped(const SvrunScRuntime* rt) {
    if (rt == nullptr || rt->simc == nullptr) {
        return 1;
    }
    try {
        return is_runtime_stopped(rt) ? 1 : 0;
    } catch (...) {
        return 1;
    }
}

uint8_t svrun_sc_runtime_last_teardown_retired(void) {
    return g_last_teardown_retired ? 1 : 0;
}

} // extern "C"

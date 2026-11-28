#include "svrun_sc_runtime.hpp"

#include <exception>
#include <systemc>

namespace {

SC_MODULE(DeltaChainModule) {
    sc_core::sc_signal<int> s1{"s1"};
    sc_core::sc_signal<int> s2{"s2"};
    sc_core::sc_signal<int> s3{"s3"};
    uint32_t observed_s3 = 0;
    uint32_t observed_steps = 0;

    SC_CTOR(DeltaChainModule) {
        SC_METHOD(init_kick);
        SC_METHOD(prop_1_to_2);
        sensitive << s1;
        dont_initialize();
        SC_METHOD(prop_2_to_3);
        sensitive << s2;
        dont_initialize();
        SC_METHOD(observe_3);
        sensitive << s3;
        dont_initialize();
    }

    void init_kick() {
        s1.write(1);
        ++observed_steps;
    }

    void prop_1_to_2() {
        s2.write(s1.read() + 1);
        ++observed_steps;
    }

    void prop_2_to_3() {
        s3.write(s2.read() + 1);
        ++observed_steps;
    }

    void observe_3() {
        observed_s3 = static_cast<uint32_t>(s3.read());
        ++observed_steps;
    }
};

SC_MODULE(MixedDeltaTimedModule) {
    sc_core::sc_signal<int> sig{"sig"};
    uint32_t stage = 0;
    uint32_t sig_seen = 0;

    SC_CTOR(MixedDeltaTimedModule) {
        SC_THREAD(worker);
        SC_METHOD(on_sig);
        sensitive << sig;
        dont_initialize();
    }

    void worker() {
        stage = 1;
        sig.write(10);
        wait(3, sc_core::SC_NS);
        stage = 2;
        wait(2, sc_core::SC_NS);
        stage = 3;
        wait(5, sc_core::SC_NS);
        stage = 4;
    }

    void on_sig() {
        sig_seen = static_cast<uint32_t>(sig.read());
    }
};

SC_MODULE(CleanExitThreadModule) {
    uint32_t runs = 0;

    SC_CTOR(CleanExitThreadModule) {
        SC_THREAD(worker);
    }

    void worker() {
        ++runs;
        wait(2, sc_core::SC_NS);
        ++runs;
    }
};

SC_MODULE(InfiniteThreadModule) {
    uint32_t ticks = 0;

    SC_CTOR(InfiniteThreadModule) {
        SC_THREAD(worker);
    }

    void worker() {
        while (true) {
            ++ticks;
            wait(1, sc_core::SC_NS);
        }
    }
};

SC_MODULE(FatalReportModule) {
    bool is_fatal = true;
    bool in_thread = false;

    FatalReportModule(sc_core::sc_module_name name, bool fatal_flag, bool thread_flag)
        : sc_core::sc_module(name), is_fatal(fatal_flag), in_thread(thread_flag) {
        if (in_thread) {
            SC_THREAD(run_thread);
        } else {
            SC_METHOD(run_method);
        }
    }

    void emit_report() const {
        if (is_fatal) {
            SC_REPORT_FATAL("SVRUN_PROBE_FATAL", "synthetic fatal report from SC_MODULE");
        } else {
            SC_REPORT_ERROR("SVRUN_PROBE_ERROR", "synthetic error report from SC_MODULE");
        }
    }

    void run_method() {
        emit_report();
    }

    void run_thread() {
        wait(1, sc_core::SC_NS);
        emit_report();
    }
};

SC_MODULE(TimedDeltaLoopModule) {
    sc_core::sc_event kick_ev{"kick_ev"};
    sc_core::sc_event loop_ev{"loop_ev"};
    uint64_t delay_ps = 1000;
    uint64_t loop_count = 0;

    TimedDeltaLoopModule(sc_core::sc_module_name name, uint64_t d_ps)
        : sc_core::sc_module(name), delay_ps(d_ps) {
        SC_METHOD(arm_timer);
        SC_METHOD(on_kick);
        sensitive << kick_ev;
        dont_initialize();
        SC_METHOD(delta_looper);
        sensitive << loop_ev;
        dont_initialize();
    }

    void arm_timer() {
        kick_ev.notify(sc_core::sc_time::from_value(delay_ps));
    }

    void on_kick() {
        loop_ev.notify(sc_core::SC_ZERO_TIME);
    }

    void delta_looper() {
        ++loop_count;
        loop_ev.notify(sc_core::SC_ZERO_TIME);
    }
};

template <typename T>
void delete_module_cleanup(void* ptr) {
    delete static_cast<T*>(ptr);
}

enum class ProbeKind {
    DeltaChain,
    MixedDeltaTimed,
    CleanExitThread,
    InfiniteThread,
    FatalReport,
    TimedDeltaLoop,
};

} // namespace

struct SvrunScProbe {
    ProbeKind kind;
    void* mod;
};

namespace {

template <typename T>
SvrunScProbe* attach_probe_impl(
    SvrunScRuntime* rt,
    ProbeKind kind,
    T* mod,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    auto* probe = new SvrunScProbe{kind, mod};
    svrun_sc::register_owned_cleanup(rt, mod, &delete_module_cleanup<T>);
    svrun_sc::register_owned_cleanup(rt, probe, &delete_module_cleanup<SvrunScProbe>);
    return probe;
}

} // namespace

extern "C" {

SvrunScProbe* svrun_sc_probe_attach_delta_chain(SvrunScRuntime* rt, SvrunScStatus* out_status) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_INVALID_ARG, -1, 0, "InvalidArg", "null runtime");
        return nullptr;
    }
    try {
        auto* mod = new DeltaChainModule("delta_chain_probe");
        return attach_probe_impl(rt, ProbeKind::DeltaChain, mod, out_status);
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, 0, "ProbeAttach", e.what());
        return nullptr;
    } catch (...) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_UNKNOWN_CPP, -1, 0, "ProbeAttach", "unknown error");
        return nullptr;
    }
}

uint32_t svrun_sc_probe_delta_chain_s3(const SvrunScProbe* probe) {
    if (probe == nullptr || probe->kind != ProbeKind::DeltaChain) {
        return 0;
    }
    return static_cast<const DeltaChainModule*>(probe->mod)->observed_s3;
}

uint32_t svrun_sc_probe_delta_chain_steps(const SvrunScProbe* probe) {
    if (probe == nullptr || probe->kind != ProbeKind::DeltaChain) {
        return 0;
    }
    return static_cast<const DeltaChainModule*>(probe->mod)->observed_steps;
}

SvrunScProbe* svrun_sc_probe_attach_mixed_delta_timed(
    SvrunScRuntime* rt,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_INVALID_ARG, -1, 0, "InvalidArg", "null runtime");
        return nullptr;
    }
    try {
        auto* mod = new MixedDeltaTimedModule("mixed_delta_timed_probe");
        return attach_probe_impl(rt, ProbeKind::MixedDeltaTimed, mod, out_status);
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, 0, "ProbeAttach", e.what());
        return nullptr;
    } catch (...) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_UNKNOWN_CPP, -1, 0, "ProbeAttach", "unknown error");
        return nullptr;
    }
}

uint32_t svrun_sc_probe_mixed_stage(const SvrunScProbe* probe) {
    if (probe == nullptr || probe->kind != ProbeKind::MixedDeltaTimed) {
        return 0;
    }
    return static_cast<const MixedDeltaTimedModule*>(probe->mod)->stage;
}

uint32_t svrun_sc_probe_mixed_sig_seen(const SvrunScProbe* probe) {
    if (probe == nullptr || probe->kind != ProbeKind::MixedDeltaTimed) {
        return 0;
    }
    return static_cast<const MixedDeltaTimedModule*>(probe->mod)->sig_seen;
}

SvrunScProbe* svrun_sc_probe_attach_clean_exit_thread(
    SvrunScRuntime* rt,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_INVALID_ARG, -1, 0, "InvalidArg", "null runtime");
        return nullptr;
    }
    try {
        auto* mod = new CleanExitThreadModule("clean_exit_thread_probe");
        return attach_probe_impl(rt, ProbeKind::CleanExitThread, mod, out_status);
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, 0, "ProbeAttach", e.what());
        return nullptr;
    } catch (...) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_UNKNOWN_CPP, -1, 0, "ProbeAttach", "unknown error");
        return nullptr;
    }
}

uint32_t svrun_sc_probe_clean_exit_runs(const SvrunScProbe* probe) {
    if (probe == nullptr || probe->kind != ProbeKind::CleanExitThread) {
        return 0;
    }
    return static_cast<const CleanExitThreadModule*>(probe->mod)->runs;
}

SvrunScProbe* svrun_sc_probe_attach_infinite_thread(
    SvrunScRuntime* rt,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_INVALID_ARG, -1, 0, "InvalidArg", "null runtime");
        return nullptr;
    }
    try {
        auto* mod = new InfiniteThreadModule("infinite_thread_probe");
        return attach_probe_impl(rt, ProbeKind::InfiniteThread, mod, out_status);
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, 0, "ProbeAttach", e.what());
        return nullptr;
    } catch (...) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_UNKNOWN_CPP, -1, 0, "ProbeAttach", "unknown error");
        return nullptr;
    }
}

uint32_t svrun_sc_probe_infinite_ticks(const SvrunScProbe* probe) {
    if (probe == nullptr || probe->kind != ProbeKind::InfiniteThread) {
        return 0;
    }
    return static_cast<const InfiniteThreadModule*>(probe->mod)->ticks;
}

SvrunScProbe* svrun_sc_probe_attach_fatal_report(
    SvrunScRuntime* rt,
    uint8_t is_fatal,
    uint8_t in_thread,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_INVALID_ARG, -1, 0, "InvalidArg", "null runtime");
        return nullptr;
    }
    try {
        auto* mod = new FatalReportModule(
            "fatal_report_probe",
            is_fatal != 0,
            in_thread != 0
        );
        return attach_probe_impl(rt, ProbeKind::FatalReport, mod, out_status);
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, 0, "ProbeAttach", e.what());
        return nullptr;
    } catch (...) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_UNKNOWN_CPP, -1, 0, "ProbeAttach", "unknown error");
        return nullptr;
    }
}

SvrunScProbe* svrun_sc_probe_attach_timed_delta_loop(
    SvrunScRuntime* rt,
    uint64_t delay_ps,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_INVALID_ARG, -1, 0, "InvalidArg", "null runtime");
        return nullptr;
    }
    try {
        auto* mod = new TimedDeltaLoopModule("timed_delta_loop_probe", delay_ps);
        return attach_probe_impl(rt, ProbeKind::TimedDeltaLoop, mod, out_status);
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, 0, "ProbeAttach", e.what());
        return nullptr;
    } catch (...) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_UNKNOWN_CPP, -1, 0, "ProbeAttach", "unknown error");
        return nullptr;
    }
}

} // extern "C"

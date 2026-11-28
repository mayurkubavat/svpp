#include "svrun_sc_tlm.hpp"

#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>
#include <tlm_utils/tlm_quantumkeeper.h>

namespace {

struct TlmRegistry {
    std::unordered_map<std::string, tlm::tlm_target_socket<32>*> targets;
    std::unordered_map<std::string, tlm::tlm_initiator_socket<32>*> initiators;
};

std::mutex& tlm_registry_mutex() {
    static std::mutex mu;
    return mu;
}

std::unordered_map<const SvrunScRuntime*, TlmRegistry>& tlm_registry_map() {
    static std::unordered_map<const SvrunScRuntime*, TlmRegistry> reg;
    return reg;
}

void cleanup_tlm_registry(void* ptr) {
    const auto* rt = static_cast<const SvrunScRuntime*>(ptr);
    std::lock_guard<std::mutex> lock(tlm_registry_mutex());
    tlm_registry_map().erase(rt);
}

TlmRegistry& get_or_init_registry(SvrunScRuntime* rt) {
    std::lock_guard<std::mutex> lock(tlm_registry_mutex());
    auto it = tlm_registry_map().find(rt);
    if (it == tlm_registry_map().end()) {
        auto [inserted, _] = tlm_registry_map().emplace(rt, TlmRegistry{});
        svrun_sc::register_owned_cleanup(rt, rt, &cleanup_tlm_registry);
        return inserted->second;
    }
    return it->second;
}

tlm::tlm_command to_tlm_command(int32_t raw) {
    switch (raw) {
        case SVRUN_TLM_READ:
            return tlm::TLM_READ_COMMAND;
        case SVRUN_TLM_WRITE:
            return tlm::TLM_WRITE_COMMAND;
        default:
            return tlm::TLM_IGNORE_COMMAND;
    }
}

int32_t fill_report_error(
    SvrunScRuntime* rt,
    const sc_core::sc_report& r,
    SvrunScStatus* out_status
) {
    if (r.get_severity() == sc_core::SC_FATAL) {
        svrun_sc::mark_fatal_faulted(rt);
    }
    const int32_t code = (r.get_severity() == sc_core::SC_FATAL)
        ? SVRUN_SC_ERR_FATAL_REPORT
        : SVRUN_SC_ERR_RUNTIME;
    svrun_sc::fill_status(
        out_status,
        code,
        static_cast<int32_t>(r.get_severity()),
        svrun_sc::runtime_time_ps(rt),
        (r.get_msg_type() != nullptr) ? r.get_msg_type() : "SystemC",
        (r.get_msg() != nullptr) ? r.get_msg() : r.what()
    );
    return code;
}

struct SvrunTlmInitiatorMod : sc_core::sc_module {
    tlm_utils::simple_initiator_socket<SvrunTlmInitiatorMod, 32> socket{"socket"};
    tlm_utils::tlm_quantumkeeper qk;
    bool threaded = false;
    sc_core::sc_event req_ev_{"req_ev"};
    bool req_pending_ = false;
    bool req_is_sync_ = false;
    bool req_done_ = false;
    SvrunScTlmTxn* active_txn_ = nullptr;

    SvrunTlmInitiatorMod(sc_core::sc_module_name nm, SvrunScRuntime* rt, bool use_thread)
        : sc_core::sc_module(nm), threaded(use_thread) {
        qk.reset();
        if (threaded) {
            SC_THREAD(worker_thread);
            svrun_sc::mark_has_live_threads(rt);
        }
    }

    void execute_b_transport(SvrunScTlmTxn& io_txn) {
        tlm::tlm_generic_payload gp;
        gp.set_command(to_tlm_command(io_txn.cmd));
        gp.set_address(io_txn.addr);

        unsigned char* data_ptr = (io_txn.data_len > 0) ? io_txn.data : nullptr;
        gp.set_data_ptr(data_ptr);
        gp.set_data_length(io_txn.data_len);
        const uint32_t stream_w = (io_txn.streaming_width > 0)
            ? io_txn.streaming_width
            : io_txn.data_len;
        gp.set_streaming_width(stream_w);

        std::vector<uint8_t> be_copy;
        if (io_txn.byte_enable != nullptr && io_txn.byte_enable_len > 0) {
            be_copy.assign(io_txn.byte_enable, io_txn.byte_enable + io_txn.byte_enable_len);
            gp.set_byte_enable_ptr(be_copy.data());
            gp.set_byte_enable_length(io_txn.byte_enable_len);
        } else {
            gp.set_byte_enable_ptr(nullptr);
            gp.set_byte_enable_length(0);
        }
        gp.set_dmi_allowed(false);
        gp.set_response_status(tlm::TLM_INCOMPLETE_RESPONSE);

        sc_core::sc_time delay = sc_core::sc_time::from_value(io_txn.delay_ps);
        socket->b_transport(gp, delay);

        io_txn.delay_ps = delay.value();
        io_txn.status = static_cast<int32_t>(gp.get_response_status());
        io_txn.dmi_allowed = gp.is_dmi_allowed() ? 1 : 0;
    }

    void worker_thread() {
        while (true) {
            while (!req_pending_) {
                sc_core::wait(req_ev_);
            }
            req_pending_ = false;
            if (req_is_sync_) {
                qk.sync();
                req_done_ = true;
            } else if (active_txn_ != nullptr) {
                execute_b_transport(*active_txn_);
                req_done_ = true;
            }
        }
    }
};

struct SvrunTlmTargetMod : sc_core::sc_module {
    tlm_utils::simple_target_socket<SvrunTlmTargetMod, 32> socket{"socket"};
    SvrunScTlmTargetCallback cb = nullptr;
    void* user_data = nullptr;

    SvrunTlmTargetMod(
        sc_core::sc_module_name nm,
        SvrunScTlmTargetCallback callback,
        void* data
    )
        : sc_core::sc_module(nm), cb(callback), user_data(data) {
        socket.register_b_transport(this, &SvrunTlmTargetMod::on_b_transport);
    }

    void on_b_transport(tlm::tlm_generic_payload& gp, sc_core::sc_time& delay) {
        if (cb == nullptr) {
            gp.set_response_status(tlm::TLM_GENERIC_ERROR_RESPONSE);
            return;
        }
        uint64_t delay_ps = delay.value();
        int32_t resp_status = static_cast<int32_t>(gp.get_response_status());
        uint8_t panicked = 0;
        char panic_msg[512];
        panic_msg[0] = '\0';

        cb(
            user_data,
            static_cast<int32_t>(gp.get_command()),
            gp.get_address(),
            gp.get_data_ptr(),
            gp.get_data_length(),
            gp.get_byte_enable_ptr(),
            gp.get_byte_enable_length(),
            gp.get_streaming_width(),
            &delay_ps,
            &resp_status,
            &panicked,
            panic_msg,
            sizeof(panic_msg)
        );

        delay = sc_core::sc_time::from_value(delay_ps);
        if (panicked != 0) {
            gp.set_response_status(tlm::TLM_GENERIC_ERROR_RESPONSE);
            SC_REPORT_ERROR(
                "SVRUN_RUST_PANIC",
                (panic_msg[0] != '\0') ? panic_msg : "Rust TLM target callback panicked"
            );
            return;
        }
        gp.set_response_status(static_cast<tlm::tlm_response_status>(resp_status));
    }
};

struct SvrunQuantumKeeperMod : sc_core::sc_module {
    struct SyncSlot {
        std::unique_ptr<sc_core::sc_event> ev;
        uint64_t target_ps = 0;
        bool active = false;
    };

    tlm_utils::tlm_quantumkeeper qk;
    std::vector<SyncSlot> sync_slots;
    sc_core::sc_event sync_ev{"sync_ev"};
    uint64_t sync_hits = 0;

    explicit SvrunQuantumKeeperMod(sc_core::sc_module_name nm) : sc_core::sc_module(nm) {
        qk.reset();
        SC_METHOD(on_sync);
        sensitive << sync_ev;
        dont_initialize();
    }

    void schedule_target(uint64_t now_ps, uint64_t local_ps) {
        const uint64_t target_ps = now_ps + local_ps;
        SyncSlot* free_slot = nullptr;
        for (SyncSlot& slot : sync_slots) {
            if (slot.active && slot.target_ps <= now_ps) {
                slot.active = false;
            }
            if (slot.active && slot.target_ps == target_ps) {
                return;
            }
            if (!slot.active && free_slot == nullptr) {
                free_slot = &slot;
            }
        }
        if (free_slot == nullptr) {
            sync_slots.push_back(SyncSlot{std::make_unique<sc_core::sc_event>(), 0, false});
            free_slot = &sync_slots.back();
        }
        free_slot->target_ps = target_ps;
        free_slot->active = true;
        free_slot->ev->notify(sc_core::sc_time::from_value(local_ps));
    }

    void on_sync() {
        ++sync_hits;
    }
};

template <typename T>
void delete_obj_cleanup(void* ptr) {
    delete static_cast<T*>(ptr);
}

int32_t drain_threaded_request(
    SvrunScRuntime* rt,
    SvrunTlmInitiatorMod* mod,
    SvrunScStatus* out_status
) {
    constexpr uint64_t kMaxWaitSteps = 10000;
    for (uint64_t step = 0; step < kMaxWaitSteps && !mod->req_done_; ++step) {
        uint8_t more = 0;
        const int32_t rc = svrun_sc_runtime_step_delta(rt, &more, out_status);
        if (rc != SVRUN_SC_OK) {
            return rc;
        }
        if (mod->req_done_) {
            return SVRUN_SC_OK;
        }
        if (more == 0) {
            uint64_t next_ps = 0;
            if (svrun_sc_runtime_next_pending_ps(rt, &next_ps) == 0) {
                break;
            }
            const int32_t adv_rc = svrun_sc_runtime_advance_to(rt, next_ps, out_status);
            if (adv_rc != SVRUN_SC_OK) {
                return adv_rc;
            }
        }
    }
    if (!mod->req_done_) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_RUNTIME,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "TlmWorkerStalled",
            "threaded TLM worker did not complete request"
        );
        return SVRUN_SC_ERR_RUNTIME;
    }
    return SVRUN_SC_OK;
}

} // namespace

struct SvrunScTlmInitiator {
    SvrunScRuntime* rt = nullptr;
    std::unique_ptr<SvrunTlmInitiatorMod> mod;
};

struct SvrunScTlmTarget {
    SvrunScRuntime* rt = nullptr;
    std::unique_ptr<SvrunTlmTargetMod> mod;
};

struct SvrunScQuantumKeeper {
    SvrunScRuntime* rt = nullptr;
    std::unique_ptr<SvrunQuantumKeeperMod> mod;
};

namespace svrun_sc {

void register_tlm_target_socket(
    SvrunScRuntime* rt,
    const char* name,
    tlm::tlm_target_socket<32>* socket
) {
    if (rt == nullptr || name == nullptr || socket == nullptr) {
        return;
    }
    TlmRegistry& reg = get_or_init_registry(rt);
    std::lock_guard<std::mutex> lock(tlm_registry_mutex());
    reg.targets[name] = socket;
}

void register_tlm_initiator_socket(
    SvrunScRuntime* rt,
    const char* name,
    tlm::tlm_initiator_socket<32>* socket
) {
    if (rt == nullptr || name == nullptr || socket == nullptr) {
        return;
    }
    TlmRegistry& reg = get_or_init_registry(rt);
    std::lock_guard<std::mutex> lock(tlm_registry_mutex());
    reg.initiators[name] = socket;
}

tlm::tlm_target_socket<32>* find_tlm_target_socket(
    const SvrunScRuntime* rt,
    const char* name
) {
    if (rt == nullptr || name == nullptr) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(tlm_registry_mutex());
    auto rt_it = tlm_registry_map().find(rt);
    if (rt_it == tlm_registry_map().end()) {
        return nullptr;
    }
    auto it = rt_it->second.targets.find(name);
    return (it != rt_it->second.targets.end()) ? it->second : nullptr;
}

tlm::tlm_initiator_socket<32>* find_tlm_initiator_socket(
    const SvrunScRuntime* rt,
    const char* name
) {
    if (rt == nullptr || name == nullptr) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(tlm_registry_mutex());
    auto rt_it = tlm_registry_map().find(rt);
    if (rt_it == tlm_registry_map().end()) {
        return nullptr;
    }
    auto it = rt_it->second.initiators.find(name);
    return (it != rt_it->second.initiators.end()) ? it->second : nullptr;
}

} // namespace svrun_sc

extern "C" {

SvrunScTlmInitiator* svrun_sc_tlm_initiator_attach(
    SvrunScRuntime* rt,
    const char* target_socket_name,
    uint8_t threaded,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || target_socket_name == nullptr || target_socket_name[0] == '\0') {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            0,
            "InvalidArg",
            "null runtime or empty target socket name"
        );
        return nullptr;
    }

    tlm::tlm_target_socket<32>* target_sock = svrun_sc::find_tlm_target_socket(rt, target_socket_name);
    if (target_sock == nullptr) {
        const std::string msg = std::string("TLM target socket not found: ") + target_socket_name;
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "TlmSocketNotFound",
            msg.c_str()
        );
        return nullptr;
    }

    try {
        const char* inst_name = sc_core::sc_gen_unique_name("svrun_tlm_init");
        auto mod = std::make_unique<SvrunTlmInitiatorMod>(inst_name, rt, threaded != 0);
        mod->socket.bind(*target_sock);
        auto* init = new SvrunScTlmInitiator{rt, std::move(mod)};
        svrun_sc::register_owned_cleanup(rt, init, &delete_obj_cleanup<SvrunScTlmInitiator>);
        return init;
    } catch (const sc_core::sc_report& r) {
        fill_report_error(rt, r, out_status);
        return nullptr;
    } catch (const std::exception& e) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_RUNTIME,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "StdException",
            e.what()
        );
        return nullptr;
    } catch (...) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_UNKNOWN_CPP,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "UnknownCpp",
            "unknown C++ exception creating TLM initiator"
        );
        return nullptr;
    }
}

int32_t svrun_sc_tlm_initiator_b_transport(
    SvrunScRuntime* rt,
    SvrunScTlmInitiator* init,
    SvrunScTlmTxn* io_txn,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || init == nullptr || init->mod == nullptr || io_txn == nullptr ||
        (io_txn->data_len > 0 && io_txn->data == nullptr) ||
        (io_txn->byte_enable_len > 0 && io_txn->byte_enable == nullptr)) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "InvalidArg",
            "invalid argument passed to b_transport"
        );
        return SVRUN_SC_ERR_INVALID_ARG;
    }

    const int32_t elab_rc = svrun_sc::ensure_elaborated(rt, out_status);
    if (elab_rc != SVRUN_SC_OK) {
        return elab_rc;
    }

    try {
        init->mod->execute_b_transport(*io_txn);
        return SVRUN_SC_OK;
    } catch (const sc_core::sc_report& r) {
        return fill_report_error(rt, r, out_status);
    } catch (const std::exception& e) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_RUNTIME,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "StdException",
            e.what()
        );
        return SVRUN_SC_ERR_RUNTIME;
    } catch (...) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_UNKNOWN_CPP,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "UnknownCpp",
            "unknown C++ exception in b_transport"
        );
        return SVRUN_SC_ERR_UNKNOWN_CPP;
    }
}

int32_t svrun_sc_tlm_initiator_b_transport_threaded(
    SvrunScRuntime* rt,
    SvrunScTlmInitiator* init,
    SvrunScTlmTxn* io_txn,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || init == nullptr || init->mod == nullptr || io_txn == nullptr ||
        !init->mod->threaded ||
        (io_txn->data_len > 0 && io_txn->data == nullptr) ||
        (io_txn->byte_enable_len > 0 && io_txn->byte_enable == nullptr)) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "InvalidArg",
            "invalid argument or non-threaded initiator passed to b_transport_threaded"
        );
        return SVRUN_SC_ERR_INVALID_ARG;
    }

    try {
        init->mod->active_txn_ = io_txn;
        init->mod->req_is_sync_ = false;
        init->mod->req_done_ = false;
        init->mod->req_pending_ = true;

        const int32_t elab_rc = svrun_sc::ensure_elaborated(rt, out_status);
        if (elab_rc != SVRUN_SC_OK) {
            init->mod->req_pending_ = false;
            init->mod->active_txn_ = nullptr;
            return elab_rc;
        }
        if (init->mod->req_done_) {
            return SVRUN_SC_OK;
        }
        init->mod->req_ev_.notify(sc_core::SC_ZERO_TIME);
        return drain_threaded_request(rt, init->mod.get(), out_status);
    } catch (const sc_core::sc_report& r) {
        return fill_report_error(rt, r, out_status);
    } catch (const std::exception& e) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_RUNTIME,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "StdException",
            e.what()
        );
        return SVRUN_SC_ERR_RUNTIME;
    } catch (...) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_UNKNOWN_CPP,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "UnknownCpp",
            "unknown C++ exception in b_transport_threaded"
        );
        return SVRUN_SC_ERR_UNKNOWN_CPP;
    }
}

int32_t svrun_sc_tlm_initiator_qk_inc_ps(
    SvrunScRuntime* rt,
    SvrunScTlmInitiator* init,
    uint64_t delta_ps,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || init == nullptr || init->mod == nullptr) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_INVALID_ARG, -1, 0, "InvalidArg", "null initiator");
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    try {
        init->mod->qk.inc(sc_core::sc_time::from_value(delta_ps));
        return SVRUN_SC_OK;
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, svrun_sc::runtime_time_ps(rt), "StdException", e.what());
        return SVRUN_SC_ERR_RUNTIME;
    }
}

int32_t svrun_sc_tlm_initiator_qk_set_ps(
    SvrunScRuntime* rt,
    SvrunScTlmInitiator* init,
    uint64_t local_ps,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || init == nullptr || init->mod == nullptr) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_INVALID_ARG, -1, 0, "InvalidArg", "null initiator");
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    try {
        init->mod->qk.set(sc_core::sc_time::from_value(local_ps));
        return SVRUN_SC_OK;
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, svrun_sc::runtime_time_ps(rt), "StdException", e.what());
        return SVRUN_SC_ERR_RUNTIME;
    }
}

int32_t svrun_sc_tlm_initiator_qk_reset(
    SvrunScRuntime* rt,
    SvrunScTlmInitiator* init,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || init == nullptr || init->mod == nullptr) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_INVALID_ARG, -1, 0, "InvalidArg", "null initiator");
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    try {
        init->mod->qk.reset();
        return SVRUN_SC_OK;
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, svrun_sc::runtime_time_ps(rt), "StdException", e.what());
        return SVRUN_SC_ERR_RUNTIME;
    }
}

uint8_t svrun_sc_tlm_initiator_qk_need_sync(
    const SvrunScRuntime* rt,
    const SvrunScTlmInitiator* init
) {
    (void)rt;
    if (init == nullptr || init->mod == nullptr) {
        return 0;
    }
    try {
        return init->mod->qk.need_sync() ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

uint64_t svrun_sc_tlm_initiator_qk_local_time_ps(
    const SvrunScRuntime* rt,
    const SvrunScTlmInitiator* init
) {
    (void)rt;
    if (init == nullptr || init->mod == nullptr) {
        return 0;
    }
    try {
        return init->mod->qk.get_local_time().value();
    } catch (...) {
        return 0;
    }
}

uint64_t svrun_sc_tlm_initiator_qk_current_time_ps(
    const SvrunScRuntime* rt,
    const SvrunScTlmInitiator* init
) {
    (void)rt;
    if (init == nullptr || init->mod == nullptr) {
        return 0;
    }
    try {
        return init->mod->qk.get_current_time().value();
    } catch (...) {
        return 0;
    }
}

int32_t svrun_sc_tlm_initiator_qk_sync_threaded(
    SvrunScRuntime* rt,
    SvrunScTlmInitiator* init,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || init == nullptr || init->mod == nullptr || !init->mod->threaded) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "InvalidArg",
            "qk_sync_threaded requires a threaded TLM initiator"
        );
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    try {
        init->mod->active_txn_ = nullptr;
        init->mod->req_is_sync_ = true;
        init->mod->req_done_ = false;
        init->mod->req_pending_ = true;

        const int32_t elab_rc = svrun_sc::ensure_elaborated(rt, out_status);
        if (elab_rc != SVRUN_SC_OK) {
            init->mod->req_pending_ = false;
            init->mod->active_txn_ = nullptr;
            return elab_rc;
        }
        if (init->mod->req_done_) {
            return SVRUN_SC_OK;
        }
        init->mod->req_ev_.notify(sc_core::SC_ZERO_TIME);
        return drain_threaded_request(rt, init->mod.get(), out_status);
    } catch (const sc_core::sc_report& r) {
        return fill_report_error(rt, r, out_status);
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, svrun_sc::runtime_time_ps(rt), "StdException", e.what());
        return SVRUN_SC_ERR_RUNTIME;
    } catch (...) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_UNKNOWN_CPP, -1, svrun_sc::runtime_time_ps(rt), "UnknownCpp", "unknown error");
        return SVRUN_SC_ERR_UNKNOWN_CPP;
    }
}

SvrunScTlmTarget* svrun_sc_tlm_target_create(
    SvrunScRuntime* rt,
    const char* socket_name,
    SvrunScTlmTargetCallback cb,
    void* user_data,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || socket_name == nullptr || socket_name[0] == '\0' || cb == nullptr) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            0,
            "InvalidArg",
            "null runtime, socket_name, or callback"
        );
        return nullptr;
    }
    try {
        const char* mod_name = sc_core::sc_gen_unique_name("svrun_tlm_target");
        auto mod = std::make_unique<SvrunTlmTargetMod>(mod_name, cb, user_data);
        tlm::tlm_target_socket<32>* sock_ptr = &mod->socket;
        auto* target = new SvrunScTlmTarget{rt, std::move(mod)};
        svrun_sc::register_owned_cleanup(rt, target, &delete_obj_cleanup<SvrunScTlmTarget>);
        svrun_sc::register_tlm_target_socket(rt, socket_name, sock_ptr);
        return target;
    } catch (const sc_core::sc_report& r) {
        fill_report_error(rt, r, out_status);
        return nullptr;
    } catch (const std::exception& e) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_RUNTIME,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "StdException",
            e.what()
        );
        return nullptr;
    } catch (...) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_UNKNOWN_CPP,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "UnknownCpp",
            "unknown C++ exception creating TLM target"
        );
        return nullptr;
    }
}

int32_t svrun_sc_tlm_bind_initiator_to_target(
    SvrunScRuntime* rt,
    const char* initiator_socket_name,
    const char* target_socket_name,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || initiator_socket_name == nullptr || target_socket_name == nullptr) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            0,
            "InvalidArg",
            "null runtime or socket name"
        );
        return SVRUN_SC_ERR_INVALID_ARG;
    }

    tlm::tlm_initiator_socket<32>* init_sock =
        svrun_sc::find_tlm_initiator_socket(rt, initiator_socket_name);
    if (init_sock == nullptr) {
        const std::string msg =
            std::string("TLM initiator socket not found: ") + initiator_socket_name;
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "TlmSocketNotFound",
            msg.c_str()
        );
        return SVRUN_SC_ERR_INVALID_ARG;
    }

    tlm::tlm_target_socket<32>* target_sock =
        svrun_sc::find_tlm_target_socket(rt, target_socket_name);
    if (target_sock == nullptr) {
        const std::string msg =
            std::string("TLM target socket not found: ") + target_socket_name;
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "TlmSocketNotFound",
            msg.c_str()
        );
        return SVRUN_SC_ERR_INVALID_ARG;
    }

    try {
        init_sock->bind(*target_sock);
        return SVRUN_SC_OK;
    } catch (const sc_core::sc_report& r) {
        return fill_report_error(rt, r, out_status);
    } catch (const std::exception& e) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_RUNTIME,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "StdException",
            e.what()
        );
        return SVRUN_SC_ERR_RUNTIME;
    } catch (...) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_UNKNOWN_CPP,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "UnknownCpp",
            "unknown C++ exception binding TLM sockets"
        );
        return SVRUN_SC_ERR_UNKNOWN_CPP;
    }
}

SvrunScQuantumKeeper* svrun_sc_qk_create(SvrunScRuntime* rt, SvrunScStatus* out_status) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_INVALID_ARG, -1, 0, "InvalidArg", "null runtime");
        return nullptr;
    }
    try {
        const char* mod_name = sc_core::sc_gen_unique_name("svrun_qk");
        auto mod = std::make_unique<SvrunQuantumKeeperMod>(mod_name);
        auto* qk = new SvrunScQuantumKeeper{rt, std::move(mod)};
        svrun_sc::register_owned_cleanup(rt, qk, &delete_obj_cleanup<SvrunScQuantumKeeper>);
        return qk;
    } catch (const sc_core::sc_report& r) {
        fill_report_error(rt, r, out_status);
        return nullptr;
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, svrun_sc::runtime_time_ps(rt), "StdException", e.what());
        return nullptr;
    } catch (...) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_UNKNOWN_CPP, -1, svrun_sc::runtime_time_ps(rt), "UnknownCpp", "unknown error");
        return nullptr;
    }
}

int32_t svrun_sc_qk_set_global_quantum_ps(
    SvrunScRuntime* rt,
    SvrunScQuantumKeeper* qk,
    uint64_t quantum_ps,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || qk == nullptr || qk->mod == nullptr) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_INVALID_ARG, -1, 0, "InvalidArg", "null quantumkeeper");
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    try {
        tlm_utils::tlm_quantumkeeper::set_global_quantum(sc_core::sc_time::from_value(quantum_ps));
        qk->mod->qk.reset();
        return SVRUN_SC_OK;
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, svrun_sc::runtime_time_ps(rt), "StdException", e.what());
        return SVRUN_SC_ERR_RUNTIME;
    }
}

uint64_t svrun_sc_qk_get_global_quantum_ps(const SvrunScRuntime* rt) {
    (void)rt;
    try {
        return tlm_utils::tlm_quantumkeeper::get_global_quantum().value();
    } catch (...) {
        return 0;
    }
}

int32_t svrun_sc_qk_inc_ps(
    SvrunScRuntime* rt,
    SvrunScQuantumKeeper* qk,
    uint64_t delta_ps,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || qk == nullptr || qk->mod == nullptr) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_INVALID_ARG, -1, 0, "InvalidArg", "null quantumkeeper");
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    try {
        qk->mod->qk.inc(sc_core::sc_time::from_value(delta_ps));
        return SVRUN_SC_OK;
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, svrun_sc::runtime_time_ps(rt), "StdException", e.what());
        return SVRUN_SC_ERR_RUNTIME;
    }
}

int32_t svrun_sc_qk_set_ps(
    SvrunScRuntime* rt,
    SvrunScQuantumKeeper* qk,
    uint64_t local_ps,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || qk == nullptr || qk->mod == nullptr) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_INVALID_ARG, -1, 0, "InvalidArg", "null quantumkeeper");
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    try {
        qk->mod->qk.set(sc_core::sc_time::from_value(local_ps));
        return SVRUN_SC_OK;
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, svrun_sc::runtime_time_ps(rt), "StdException", e.what());
        return SVRUN_SC_ERR_RUNTIME;
    }
}

int32_t svrun_sc_qk_reset(
    SvrunScRuntime* rt,
    SvrunScQuantumKeeper* qk,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || qk == nullptr || qk->mod == nullptr) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_INVALID_ARG, -1, 0, "InvalidArg", "null quantumkeeper");
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    try {
        qk->mod->qk.reset();
        return SVRUN_SC_OK;
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, svrun_sc::runtime_time_ps(rt), "StdException", e.what());
        return SVRUN_SC_ERR_RUNTIME;
    }
}

uint8_t svrun_sc_qk_need_sync(const SvrunScRuntime* rt, const SvrunScQuantumKeeper* qk) {
    (void)rt;
    if (qk == nullptr || qk->mod == nullptr) {
        return 0;
    }
    try {
        return qk->mod->qk.need_sync() ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

uint64_t svrun_sc_qk_local_time_ps(const SvrunScRuntime* rt, const SvrunScQuantumKeeper* qk) {
    (void)rt;
    if (qk == nullptr || qk->mod == nullptr) {
        return 0;
    }
    try {
        return qk->mod->qk.get_local_time().value();
    } catch (...) {
        return 0;
    }
}

uint64_t svrun_sc_qk_current_time_ps(const SvrunScRuntime* rt, const SvrunScQuantumKeeper* qk) {
    (void)rt;
    if (qk == nullptr || qk->mod == nullptr) {
        return 0;
    }
    try {
        return qk->mod->qk.get_current_time().value();
    } catch (...) {
        return 0;
    }
}

int32_t svrun_sc_qk_schedule_sync(
    SvrunScRuntime* rt,
    SvrunScQuantumKeeper* qk,
    uint8_t* out_scheduled,
    uint64_t* out_target_ps,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (out_scheduled != nullptr) {
        *out_scheduled = 0;
    }
    if (out_target_ps != nullptr) {
        *out_target_ps = 0;
    }
    if (rt == nullptr || qk == nullptr || qk->mod == nullptr) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_INVALID_ARG, -1, 0, "InvalidArg", "null quantumkeeper");
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    try {
        const uint64_t local_ps = qk->mod->qk.get_local_time().value();
        const uint64_t now_ps = svrun_sc::runtime_time_ps(rt);
        if (local_ps > 0) {
            if (local_ps > std::numeric_limits<uint64_t>::max() - now_ps) {
                svrun_sc::fill_status(
                    out_status,
                    SVRUN_SC_ERR_INVALID_TIME,
                    -1,
                    now_ps,
                    "InvalidTime",
                    "QuantumKeeper schedule_sync target time overflows u64"
                );
                return SVRUN_SC_ERR_INVALID_TIME;
            }
            const int32_t elab_rc = svrun_sc::ensure_elaborated(rt, out_status);
            if (elab_rc != SVRUN_SC_OK) {
                return elab_rc;
            }
            qk->mod->schedule_target(now_ps, local_ps);
            qk->mod->qk.reset();
            if (out_scheduled != nullptr) {
                *out_scheduled = 1;
            }
            if (out_target_ps != nullptr) {
                *out_target_ps = now_ps + local_ps;
            }
        } else {
            qk->mod->qk.reset();
            if (out_target_ps != nullptr) {
                *out_target_ps = now_ps;
            }
        }
        return SVRUN_SC_OK;
    } catch (const sc_core::sc_report& r) {
        return fill_report_error(rt, r, out_status);
    } catch (const std::exception& e) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_RUNTIME, -1, svrun_sc::runtime_time_ps(rt), "StdException", e.what());
        return SVRUN_SC_ERR_RUNTIME;
    } catch (...) {
        svrun_sc::fill_status(out_status, SVRUN_SC_ERR_UNKNOWN_CPP, -1, svrun_sc::runtime_time_ps(rt), "UnknownCpp", "unknown error");
        return SVRUN_SC_ERR_UNKNOWN_CPP;
    }
}

} // extern "C"

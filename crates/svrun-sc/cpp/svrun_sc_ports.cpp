#include "svrun_sc_ports.hpp"

#include <exception>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>

static_assert(sizeof(sc_dt::sc_digit) == sizeof(uint32_t), "sc_digit must be 32-bit");
static_assert(sc_dt::SC_DIGIT_SIZE == 32, "SC_DIGIT_SIZE must be 32");

struct SvrunScModule {
    SvrunScRuntime* rt = nullptr;
    std::unique_ptr<svrun_sc::SvrunScModuleBridge> bridge;
};

struct SvrunScPort {
    svrun_sc::SvrunPortHandle* handle = nullptr;
    std::unique_ptr<svrun_sc::SvrunPortHandle> owned_handle;
};

namespace {

std::mutex& factory_mutex() {
    static std::mutex mu;
    return mu;
}

std::unordered_map<std::string, svrun_sc::ModuleFactoryFn>& factory_map() {
    static std::unordered_map<std::string, svrun_sc::ModuleFactoryFn> reg;
    return reg;
}

void destroy_module_cleanup(void* ptr) {
    delete static_cast<SvrunScModule*>(ptr);
}

void destroy_port_cleanup(void* ptr) {
    delete static_cast<SvrunScPort*>(ptr);
}

template <int W>
bool try_bind_port_typed(
    svrun_sc::SvrunScModuleBridge* bridge,
    sc_core::sc_object* obj,
    const char* name
) {
    if (auto* p = dynamic_cast<sc_core::sc_in<sc_dt::sc_uint<W>>*>(obj)) {
        bridge->bind_in(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_out<sc_dt::sc_uint<W>>*>(obj)) {
        bridge->bind_out(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_inout<sc_dt::sc_uint<W>>*>(obj)) {
        bridge->bind_inout(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_in<sc_dt::sc_int<W>>*>(obj)) {
        bridge->bind_in(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_out<sc_dt::sc_int<W>>*>(obj)) {
        bridge->bind_out(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_inout<sc_dt::sc_int<W>>*>(obj)) {
        bridge->bind_inout(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_in<sc_dt::sc_bv<W>>*>(obj)) {
        bridge->bind_in(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_out<sc_dt::sc_bv<W>>*>(obj)) {
        bridge->bind_out(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_inout<sc_dt::sc_bv<W>>*>(obj)) {
        bridge->bind_inout(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_in<sc_dt::sc_lv<W>>*>(obj)) {
        bridge->bind_in(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_out<sc_dt::sc_lv<W>>*>(obj)) {
        bridge->bind_out(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_inout<sc_dt::sc_lv<W>>*>(obj)) {
        bridge->bind_inout(name, *p);
        return true;
    }
    return false;
}

template <int W>
bool try_bind_wide_bv_lv(
    svrun_sc::SvrunScModuleBridge* bridge,
    sc_core::sc_object* obj,
    const char* name
) {
    if (auto* p = dynamic_cast<sc_core::sc_in<sc_dt::sc_bv<W>>*>(obj)) {
        bridge->bind_in(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_out<sc_dt::sc_bv<W>>*>(obj)) {
        bridge->bind_out(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_inout<sc_dt::sc_bv<W>>*>(obj)) {
        bridge->bind_inout(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_in<sc_dt::sc_lv<W>>*>(obj)) {
        bridge->bind_in(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_out<sc_dt::sc_lv<W>>*>(obj)) {
        bridge->bind_out(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_inout<sc_dt::sc_lv<W>>*>(obj)) {
        bridge->bind_inout(name, *p);
        return true;
    }
    return false;
}

template <int... Ws>
bool try_bind_widths(
    svrun_sc::SvrunScModuleBridge* bridge,
    sc_core::sc_object* obj,
    const char* name,
    std::integer_sequence<int, Ws...>
) {
    return (try_bind_port_typed<Ws + 1>(bridge, obj, name) || ...);
}

bool try_auto_bind_single(
    svrun_sc::SvrunScModuleBridge* bridge,
    sc_core::sc_object* obj,
    const char* name
) {
    if (auto* p = dynamic_cast<sc_core::sc_in<bool>*>(obj)) {
        bridge->bind_in(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_out<bool>*>(obj)) {
        bridge->bind_out(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_inout<bool>*>(obj)) {
        bridge->bind_inout(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_in<sc_dt::sc_logic>*>(obj)) {
        bridge->bind_in(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_out<sc_dt::sc_logic>*>(obj)) {
        bridge->bind_out(name, *p);
        return true;
    }
    if (auto* p = dynamic_cast<sc_core::sc_inout<sc_dt::sc_logic>*>(obj)) {
        bridge->bind_inout(name, *p);
        return true;
    }
    if (try_bind_widths(bridge, obj, name, std::make_integer_sequence<int, 64>{})) {
        return true;
    }
    return try_bind_wide_bv_lv<65>(bridge, obj, name) ||
           try_bind_wide_bv_lv<66>(bridge, obj, name) ||
           try_bind_wide_bv_lv<72>(bridge, obj, name) ||
           try_bind_wide_bv_lv<80>(bridge, obj, name) ||
           try_bind_wide_bv_lv<96>(bridge, obj, name) ||
           try_bind_wide_bv_lv<127>(bridge, obj, name) ||
           try_bind_wide_bv_lv<128>(bridge, obj, name) ||
           try_bind_wide_bv_lv<129>(bridge, obj, name) ||
           try_bind_wide_bv_lv<160>(bridge, obj, name) ||
           try_bind_wide_bv_lv<192>(bridge, obj, name) ||
           try_bind_wide_bv_lv<255>(bridge, obj, name) ||
           try_bind_wide_bv_lv<256>(bridge, obj, name) ||
           try_bind_wide_bv_lv<257>(bridge, obj, name) ||
           try_bind_wide_bv_lv<320>(bridge, obj, name) ||
           try_bind_wide_bv_lv<384>(bridge, obj, name) ||
           try_bind_wide_bv_lv<512>(bridge, obj, name) ||
           try_bind_wide_bv_lv<513>(bridge, obj, name) ||
           try_bind_wide_bv_lv<768>(bridge, obj, name) ||
           try_bind_wide_bv_lv<1024>(bridge, obj, name);
}

template <int W>
std::unique_ptr<svrun_sc::SvrunPortHandle> make_standalone_bv_or_lv(
    const char* name,
    int32_t kind,
    int32_t dir
) {
    if (kind == SVRUN_PORT_SC_BV) {
        if (dir == SVRUN_DIR_INOUT) {
            return std::make_unique<svrun_sc::SvrunSignalPort<sc_dt::sc_bv<W>, sc_core::SC_MANY_WRITERS>>(
                name,
                std::string("svrun_standalone_") + name,
                dir
            );
        }
        return std::make_unique<svrun_sc::SvrunSignalPort<sc_dt::sc_bv<W>, sc_core::SC_ONE_WRITER>>(
            name,
            std::string("svrun_standalone_") + name,
            dir
        );
    }
    if (dir == SVRUN_DIR_INOUT) {
        return std::make_unique<svrun_sc::SvrunSignalPort<sc_dt::sc_lv<W>, sc_core::SC_MANY_WRITERS>>(
            name,
            std::string("svrun_standalone_") + name,
            dir
        );
    }
    return std::make_unique<svrun_sc::SvrunSignalPort<sc_dt::sc_lv<W>, sc_core::SC_ONE_WRITER>>(
        name,
        std::string("svrun_standalone_") + name,
        dir
    );
}

template <int W>
std::unique_ptr<svrun_sc::SvrunPortHandle> make_standalone_int_or_uint(
    const char* name,
    int32_t kind,
    int32_t dir
) {
    if (kind == SVRUN_PORT_SC_UINT) {
        if (dir == SVRUN_DIR_INOUT) {
            return std::make_unique<svrun_sc::SvrunSignalPort<sc_dt::sc_uint<W>, sc_core::SC_MANY_WRITERS>>(
                name,
                std::string("svrun_standalone_") + name,
                dir
            );
        }
        return std::make_unique<svrun_sc::SvrunSignalPort<sc_dt::sc_uint<W>, sc_core::SC_ONE_WRITER>>(
            name,
            std::string("svrun_standalone_") + name,
            dir
        );
    }
    if (kind == SVRUN_PORT_SC_INT) {
        if (dir == SVRUN_DIR_INOUT) {
            return std::make_unique<svrun_sc::SvrunSignalPort<sc_dt::sc_int<W>, sc_core::SC_MANY_WRITERS>>(
                name,
                std::string("svrun_standalone_") + name,
                dir
            );
        }
        return std::make_unique<svrun_sc::SvrunSignalPort<sc_dt::sc_int<W>, sc_core::SC_ONE_WRITER>>(
            name,
            std::string("svrun_standalone_") + name,
            dir
        );
    }
    return make_standalone_bv_or_lv<W>(name, kind, dir);
}

template <int... Ws>
std::unique_ptr<svrun_sc::SvrunPortHandle> dispatch_standalone_1_to_64(
    const char* name,
    int32_t kind,
    uint32_t width,
    int32_t dir,
    std::integer_sequence<int, Ws...>
) {
    std::unique_ptr<svrun_sc::SvrunPortHandle> out;
    (void)((static_cast<uint32_t>(Ws + 1) == width
             ? (out = make_standalone_int_or_uint<Ws + 1>(name, kind, dir), true)
             : false) || ...);
    return out;
}

std::unique_ptr<svrun_sc::SvrunPortHandle> create_standalone_handle(
    const char* name,
    int32_t kind,
    uint32_t width,
    int32_t dir,
    std::string& out_err
) {
    if (dir != SVRUN_DIR_SV_TO_SC && dir != SVRUN_DIR_SC_TO_SV && dir != SVRUN_DIR_INOUT) {
        out_err = "invalid port direction";
        return nullptr;
    }
    switch (kind) {
        case SVRUN_PORT_BOOL:
            if (width != 1) {
                out_err = "bool port width must be 1";
                return nullptr;
            }
            if (dir == SVRUN_DIR_INOUT) {
                return std::make_unique<svrun_sc::SvrunSignalPort<bool, sc_core::SC_MANY_WRITERS>>(
                    name, std::string("svrun_standalone_") + name, dir);
            }
            return std::make_unique<svrun_sc::SvrunSignalPort<bool, sc_core::SC_ONE_WRITER>>(
                name, std::string("svrun_standalone_") + name, dir);

        case SVRUN_PORT_SC_LOGIC:
            if (width != 1) {
                out_err = "sc_logic port width must be 1";
                return nullptr;
            }
            if (dir == SVRUN_DIR_INOUT) {
                return std::make_unique<svrun_sc::SvrunSignalPort<sc_dt::sc_logic, sc_core::SC_MANY_WRITERS>>(
                    name, std::string("svrun_standalone_") + name, dir);
            }
            return std::make_unique<svrun_sc::SvrunSignalPort<sc_dt::sc_logic, sc_core::SC_ONE_WRITER>>(
                name, std::string("svrun_standalone_") + name, dir);

        case SVRUN_PORT_SC_UINT:
        case SVRUN_PORT_SC_INT:
            if (width == 0 || width > 64) {
                out_err = "sc_uint/sc_int width must be in 1..=64";
                return nullptr;
            }
            return dispatch_standalone_1_to_64(
                name, kind, width, dir, std::make_integer_sequence<int, 64>{});

        case SVRUN_PORT_SC_BV:
        case SVRUN_PORT_SC_LV:
            if (width == 0) {
                out_err = "sc_bv/sc_lv width must be >= 1";
                return nullptr;
            }
            if (width <= 64) {
                return dispatch_standalone_1_to_64(
                    name, kind, width, dir, std::make_integer_sequence<int, 64>{});
            }
            if (width > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
                out_err = "sc_bv/sc_lv width exceeds INT_MAX";
                return nullptr;
            }
            if (kind == SVRUN_PORT_SC_BV) {
                if (dir == SVRUN_DIR_INOUT) {
                    return std::make_unique<svrun_sc::SvrunDynSignalPort<
                        sc_dt::sc_bv_base,
                        SVRUN_PORT_SC_BV,
                        sc_core::SC_MANY_WRITERS>>(
                        name, std::string("svrun_standalone_") + name, width, dir);
                }
                return std::make_unique<svrun_sc::SvrunDynSignalPort<
                    sc_dt::sc_bv_base,
                    SVRUN_PORT_SC_BV,
                    sc_core::SC_ONE_WRITER>>(
                    name, std::string("svrun_standalone_") + name, width, dir);
            }
            if (dir == SVRUN_DIR_INOUT) {
                return std::make_unique<svrun_sc::SvrunDynSignalPort<
                    sc_dt::sc_lv_base,
                    SVRUN_PORT_SC_LV,
                    sc_core::SC_MANY_WRITERS>>(
                    name, std::string("svrun_standalone_") + name, width, dir);
            }
            return std::make_unique<svrun_sc::SvrunDynSignalPort<
                sc_dt::sc_lv_base,
                SVRUN_PORT_SC_LV,
                sc_core::SC_ONE_WRITER>>(
                name, std::string("svrun_standalone_") + name, width, dir);

        default:
            out_err = "unknown port kind";
            return nullptr;
    }
}

} // namespace

namespace svrun_sc {

void register_m3_probe_factories();
void register_e2e_fixture_factories();

bool SvrunScModuleBridge::auto_bind_module(sc_core::sc_module* mod) {
    if (mod == nullptr) {
        return false;
    }
    bool all_ok = true;
    const std::vector<sc_core::sc_object*>& children = mod->get_child_objects();
    for (sc_core::sc_object* child : children) {
        if (child == nullptr) {
            continue;
        }
        if (dynamic_cast<sc_core::sc_port_base*>(child) != nullptr) {
            const char* port_name = child->basename();
            if (find_port(port_name) != nullptr) {
                continue;
            }
            if (!try_auto_bind_single(this, child, port_name)) {
                all_ok = false;
            }
        }
    }
    return all_ok;
}

void register_module_factory(const char* type_name, ModuleFactoryFn fn) {
    if (type_name == nullptr || fn == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(factory_mutex());
    factory_map()[type_name] = fn;
}

} // namespace svrun_sc

extern "C" {

SvrunScModule* svrun_sc_module_attach(
    SvrunScRuntime* rt,
    const char* type_name,
    const char* instance_name,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || type_name == nullptr || type_name[0] == '\0') {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            0,
            "InvalidArg",
            "null runtime or empty module type_name"
        );
        return nullptr;
    }

    static std::once_flag probe_reg_once;
    std::call_once(probe_reg_once, []() {
        svrun_sc::register_m3_probe_factories();
        svrun_sc::register_e2e_fixture_factories();
    });

    svrun_sc::ModuleFactoryFn fn = nullptr;
    {
        std::lock_guard<std::mutex> lock(factory_mutex());
        auto it = factory_map().find(type_name);
        if (it != factory_map().end()) {
            fn = it->second;
        }
    }
    if (fn == nullptr) {
        const std::string msg = std::string("SystemC module factory not registered: ") + type_name;
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "ModuleNotFound",
            msg.c_str()
        );
        return nullptr;
    }

    const char* inst = (instance_name != nullptr && instance_name[0] != '\0')
        ? instance_name
        : type_name;

    try {
        svrun_sc::SvrunScModuleBridge* bridge = fn(rt, inst, out_status);
        if (bridge == nullptr) {
            return nullptr;
        }
        auto* mod = new SvrunScModule{
            rt,
            std::unique_ptr<svrun_sc::SvrunScModuleBridge>(bridge),
        };
        svrun_sc::register_owned_cleanup(rt, mod, &destroy_module_cleanup);
        return mod;
    } catch (const sc_core::sc_report& r) {
        svrun_sc::fill_status(
            out_status,
            (r.get_severity() == sc_core::SC_FATAL) ? SVRUN_SC_ERR_FATAL_REPORT : SVRUN_SC_ERR_RUNTIME,
            static_cast<int32_t>(r.get_severity()),
            svrun_sc::runtime_time_ps(rt),
            (r.get_msg_type() != nullptr) ? r.get_msg_type() : "SystemC",
            (r.get_msg() != nullptr) ? r.get_msg() : r.what()
        );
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
            "unknown C++ exception attaching SystemC module"
        );
        return nullptr;
    }
}

SvrunScPort* svrun_sc_module_find_port(
    SvrunScModule* mod,
    const char* port_name,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (mod == nullptr || mod->bridge == nullptr || port_name == nullptr || port_name[0] == '\0') {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            0,
            "InvalidArg",
            "null module or empty port_name"
        );
        return nullptr;
    }
    svrun_sc::SvrunPortHandle* handle = mod->bridge->find_port(port_name);
    if (handle == nullptr) {
        const std::string msg = std::string("SystemC port not found: ") + port_name;
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            svrun_sc::runtime_time_ps(mod->rt),
            "PortNotFound",
            msg.c_str()
        );
        return nullptr;
    }
    auto* wrapper = new SvrunScPort{handle, nullptr};
    svrun_sc::register_owned_cleanup(mod->rt, wrapper, &destroy_port_cleanup);
    return wrapper;
}

uint32_t svrun_sc_module_port_count(const SvrunScModule* mod) {
    if (mod == nullptr || mod->bridge == nullptr) {
        return 0;
    }
    return mod->bridge->port_count();
}

SvrunScPort* svrun_sc_port_create_standalone(
    SvrunScRuntime* rt,
    const char* name,
    int32_t kind,
    uint32_t width,
    int32_t dir,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || name == nullptr || name[0] == '\0') {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            0,
            "InvalidArg",
            "null runtime or empty standalone signal name"
        );
        return nullptr;
    }

    try {
        std::string err;
        auto handle = create_standalone_handle(name, kind, width, dir, err);
        if (!handle) {
            svrun_sc::fill_status(
                out_status,
                SVRUN_SC_ERR_INVALID_ARG,
                -1,
                svrun_sc::runtime_time_ps(rt),
                "InvalidPortSpec",
                err.c_str()
            );
            return nullptr;
        }
        auto* port = new SvrunScPort{handle.get(), std::move(handle)};
        svrun_sc::register_owned_cleanup(rt, port, &destroy_port_cleanup);
        return port;
    } catch (const sc_core::sc_report& r) {
        svrun_sc::fill_status(
            out_status,
            (r.get_severity() == sc_core::SC_FATAL) ? SVRUN_SC_ERR_FATAL_REPORT : SVRUN_SC_ERR_RUNTIME,
            static_cast<int32_t>(r.get_severity()),
            svrun_sc::runtime_time_ps(rt),
            (r.get_msg_type() != nullptr) ? r.get_msg_type() : "SystemC",
            (r.get_msg() != nullptr) ? r.get_msg() : r.what()
        );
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
            "unknown C++ exception creating standalone signal"
        );
        return nullptr;
    }
}

int32_t svrun_sc_port_meta(
    const SvrunScPort* port,
    int32_t* out_kind,
    uint32_t* out_width,
    int32_t* out_dir
) {
    if (port == nullptr || port->handle == nullptr) {
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    if (out_kind != nullptr) {
        *out_kind = port->handle->kind();
    }
    if (out_width != nullptr) {
        *out_width = port->handle->width();
    }
    if (out_dir != nullptr) {
        *out_dir = port->handle->direction();
    }
    return SVRUN_SC_OK;
}

int32_t svrun_sc_port_write_planar(
    SvrunScRuntime* rt,
    SvrunScPort* port,
    const uint32_t* val_words,
    const uint32_t* xz_words,
    size_t word_len,
    uint8_t init_no_event,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || port == nullptr || port->handle == nullptr ||
        (word_len > 0 && val_words == nullptr)) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "InvalidArg",
            "invalid pointer passed to svrun_sc_port_write_planar"
        );
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    try {
        port->handle->write_planar(val_words, xz_words, word_len, init_no_event != 0);
        return SVRUN_SC_OK;
    } catch (const sc_core::sc_report& r) {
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
            "unknown C++ exception writing SystemC port"
        );
        return SVRUN_SC_ERR_UNKNOWN_CPP;
    }
}

int32_t svrun_sc_port_read_planar(
    const SvrunScRuntime* rt,
    const SvrunScPort* port,
    uint32_t* out_val_words,
    uint32_t* out_xz_words,
    size_t word_len,
    SvrunScStatus* out_status
) {
    svrun_sc::clear_status(out_status);
    if (rt == nullptr || port == nullptr || port->handle == nullptr ||
        (word_len > 0 && out_val_words == nullptr)) {
        svrun_sc::fill_status(
            out_status,
            SVRUN_SC_ERR_INVALID_ARG,
            -1,
            svrun_sc::runtime_time_ps(rt),
            "InvalidArg",
            "invalid pointer passed to svrun_sc_port_read_planar"
        );
        return SVRUN_SC_ERR_INVALID_ARG;
    }
    try {
        port->handle->read_planar(out_val_words, out_xz_words, word_len);
        return SVRUN_SC_OK;
    } catch (const sc_core::sc_report& r) {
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
            "unknown C++ exception reading SystemC port"
        );
        return SVRUN_SC_ERR_UNKNOWN_CPP;
    }
}

} // extern "C"

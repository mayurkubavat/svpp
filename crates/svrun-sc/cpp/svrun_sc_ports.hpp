#ifndef SVRUN_SC_PORTS_HPP
#define SVRUN_SC_PORTS_HPP

#include "svrun_sc_runtime.hpp"

#ifdef __cplusplus
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include <systemc>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SvrunScModule SvrunScModule;
typedef struct SvrunScPort SvrunScPort;

enum SvrunScPortKind {
    SVRUN_PORT_BOOL = 0,
    SVRUN_PORT_SC_UINT = 1,
    SVRUN_PORT_SC_INT = 2,
    SVRUN_PORT_SC_BV = 3,
    SVRUN_PORT_SC_LV = 4,
    SVRUN_PORT_SC_LOGIC = 5
};

enum SvrunScPortDir {
    SVRUN_DIR_SV_TO_SC = 0,
    SVRUN_DIR_SC_TO_SV = 1,
    SVRUN_DIR_INOUT = 2
};

SvrunScModule* svrun_sc_module_attach(
    SvrunScRuntime* rt,
    const char* type_name,
    const char* instance_name,
    SvrunScStatus* out_status
);

SvrunScPort* svrun_sc_module_find_port(
    SvrunScModule* mod,
    const char* port_name,
    SvrunScStatus* out_status
);

uint32_t svrun_sc_module_port_count(const SvrunScModule* mod);

SvrunScPort* svrun_sc_port_create_standalone(
    SvrunScRuntime* rt,
    const char* name,
    int32_t kind,
    uint32_t width,
    int32_t dir,
    SvrunScStatus* out_status
);

int32_t svrun_sc_port_meta(
    const SvrunScPort* port,
    int32_t* out_kind,
    uint32_t* out_width,
    int32_t* out_dir
);

int32_t svrun_sc_port_write_planar(
    SvrunScRuntime* rt,
    SvrunScPort* port,
    const uint32_t* val_words,
    const uint32_t* xz_words,
    size_t word_len,
    uint8_t init_no_event,
    SvrunScStatus* out_status
);

int32_t svrun_sc_port_read_planar(
    const SvrunScRuntime* rt,
    const SvrunScPort* port,
    uint32_t* out_val_words,
    uint32_t* out_xz_words,
    size_t word_len,
    SvrunScStatus* out_status
);

#ifdef __cplusplus
} // extern "C"

namespace svrun_sc {

template <typename T>
struct SvrunPortTraits;

template <>
struct SvrunPortTraits<bool> {
    static constexpr int32_t kind = SVRUN_PORT_BOOL;
    static constexpr uint32_t width = 1;

    static bool from_planar(
        const uint32_t* val_words,
        const uint32_t* xz_words,
        size_t word_len
    ) {
        if (val_words == nullptr || word_len == 0) {
            return false;
        }
        const uint32_t x = (xz_words != nullptr) ? xz_words[0] : 0u;
        return ((val_words[0] & ~x) & 1u) != 0u;
    }

    static void to_planar(
        bool v,
        uint32_t* out_val_words,
        uint32_t* out_xz_words,
        size_t word_len
    ) {
        if (out_val_words != nullptr && word_len > 0) {
            out_val_words[0] = v ? 1u : 0u;
            for (size_t i = 1; i < word_len; ++i) {
                out_val_words[i] = 0u;
            }
        }
        if (out_xz_words != nullptr && word_len > 0) {
            std::memset(out_xz_words, 0, word_len * sizeof(uint32_t));
        }
    }
};

template <>
struct SvrunPortTraits<sc_dt::sc_logic> {
    static constexpr int32_t kind = SVRUN_PORT_SC_LOGIC;
    static constexpr uint32_t width = 1;

    static sc_dt::sc_logic from_planar(
        const uint32_t* val_words,
        const uint32_t* xz_words,
        size_t word_len
    ) {
        if (val_words == nullptr || word_len == 0) {
            return sc_dt::sc_logic(sc_dt::Log_0);
        }
        const uint32_t v = val_words[0] & 1u;
        const uint32_t x = (xz_words != nullptr) ? (xz_words[0] & 1u) : 0u;
        // SV: 0=(0,0), 1=(1,0), X=(0,1), Z=(1,1) -> SC Log_0=0, Log_1=1, Log_Z=2, Log_X=3
        const auto raw = static_cast<sc_dt::sc_logic_value_t>((x << 1u) | (v ^ x));
        return sc_dt::sc_logic(raw);
    }

    static void to_planar(
        const sc_dt::sc_logic& v,
        uint32_t* out_val_words,
        uint32_t* out_xz_words,
        size_t word_len
    ) {
        const uint32_t raw = static_cast<uint32_t>(v.value());
        const uint32_t data_bit = raw & 1u;
        const uint32_t ctrl_bit = (raw >> 1u) & 1u;
        if (out_val_words != nullptr && word_len > 0) {
            out_val_words[0] = data_bit ^ ctrl_bit;
            for (size_t i = 1; i < word_len; ++i) {
                out_val_words[i] = 0u;
            }
        }
        if (out_xz_words != nullptr && word_len > 0) {
            out_xz_words[0] = ctrl_bit;
            for (size_t i = 1; i < word_len; ++i) {
                out_xz_words[i] = 0u;
            }
        }
    }
};

template <int W>
struct SvrunPortTraits<sc_dt::sc_uint<W>> {
    static constexpr int32_t kind = SVRUN_PORT_SC_UINT;
    static constexpr uint32_t width = static_cast<uint32_t>(W);

    static uint64_t width_mask() {
        return (W >= 64) ? ~0ULL : ((1ULL << W) - 1ULL);
    }

    static sc_dt::sc_uint<W> from_planar(
        const uint32_t* val_words,
        const uint32_t* xz_words,
        size_t word_len
    ) {
        if (val_words == nullptr || word_len == 0) {
            return sc_dt::sc_uint<W>(0);
        }
        const uint32_t x0 = (xz_words != nullptr) ? xz_words[0] : 0u;
        const uint32_t w0 = val_words[0] & ~x0;
        uint32_t w1 = 0u;
        if (word_len > 1) {
            const uint32_t x1 = (xz_words != nullptr) ? xz_words[1] : 0u;
            w1 = val_words[1] & ~x1;
        }
        const uint64_t raw =
            (static_cast<uint64_t>(w0) | (static_cast<uint64_t>(w1) << 32u)) & width_mask();
        return sc_dt::sc_uint<W>(raw);
    }

    static void to_planar(
        const sc_dt::sc_uint<W>& v,
        uint32_t* out_val_words,
        uint32_t* out_xz_words,
        size_t word_len
    ) {
        const uint64_t raw = static_cast<uint64_t>(v.to_uint64()) & width_mask();
        if (out_val_words != nullptr && word_len > 0) {
            out_val_words[0] = static_cast<uint32_t>(raw & 0xFFFFFFFFULL);
            if (word_len > 1) {
                out_val_words[1] = static_cast<uint32_t>(raw >> 32u);
            }
            for (size_t i = 2; i < word_len; ++i) {
                out_val_words[i] = 0u;
            }
        }
        if (out_xz_words != nullptr && word_len > 0) {
            std::memset(out_xz_words, 0, word_len * sizeof(uint32_t));
        }
    }
};

template <int W>
struct SvrunPortTraits<sc_dt::sc_int<W>> {
    static constexpr int32_t kind = SVRUN_PORT_SC_INT;
    static constexpr uint32_t width = static_cast<uint32_t>(W);

    static uint64_t width_mask() {
        return (W >= 64) ? ~0ULL : ((1ULL << W) - 1ULL);
    }

    static sc_dt::sc_int<W> from_planar(
        const uint32_t* val_words,
        const uint32_t* xz_words,
        size_t word_len
    ) {
        if (val_words == nullptr || word_len == 0) {
            return sc_dt::sc_int<W>(0);
        }
        const uint32_t x0 = (xz_words != nullptr) ? xz_words[0] : 0u;
        const uint32_t w0 = val_words[0] & ~x0;
        uint32_t w1 = 0u;
        if (word_len > 1) {
            const uint32_t x1 = (xz_words != nullptr) ? xz_words[1] : 0u;
            w1 = val_words[1] & ~x1;
        }
        const uint64_t mask = width_mask();
        uint64_t raw = (static_cast<uint64_t>(w0) | (static_cast<uint64_t>(w1) << 32u)) & mask;
        if constexpr (W < 64) {
            const uint64_t sign_bit = 1ULL << (W - 1);
            if ((raw & sign_bit) != 0ULL) {
                raw |= ~mask;
            }
        }
        int64_t signed_val = 0;
        std::memcpy(&signed_val, &raw, sizeof(signed_val));
        return sc_dt::sc_int<W>(signed_val);
    }

    static void to_planar(
        const sc_dt::sc_int<W>& v,
        uint32_t* out_val_words,
        uint32_t* out_xz_words,
        size_t word_len
    ) {
        const int64_t signed_val = v.to_int64();
        uint64_t raw = 0;
        std::memcpy(&raw, &signed_val, sizeof(raw));
        raw &= width_mask();
        if (out_val_words != nullptr && word_len > 0) {
            out_val_words[0] = static_cast<uint32_t>(raw & 0xFFFFFFFFULL);
            if (word_len > 1) {
                out_val_words[1] = static_cast<uint32_t>(raw >> 32u);
            }
            for (size_t i = 2; i < word_len; ++i) {
                out_val_words[i] = 0u;
            }
        }
        if (out_xz_words != nullptr && word_len > 0) {
            std::memset(out_xz_words, 0, word_len * sizeof(uint32_t));
        }
    }
};

template <int W>
struct SvrunPortTraits<sc_dt::sc_bv<W>> {
    static constexpr int32_t kind = SVRUN_PORT_SC_BV;
    static constexpr uint32_t width = static_cast<uint32_t>(W);

    static uint32_t top_word_mask() {
        const uint32_t rem = static_cast<uint32_t>(W) % 32u;
        return (rem == 0u) ? ~0u : ((1u << rem) - 1u);
    }

    static sc_dt::sc_bv<W> from_planar(
        const uint32_t* val_words,
        const uint32_t* xz_words,
        size_t word_len
    ) {
        sc_dt::sc_bv<W> out;
        const size_t nwords = static_cast<size_t>(out.size());
        for (size_t wi = 0; wi < nwords; ++wi) {
            uint32_t v = 0u;
            if (val_words != nullptr && wi < word_len) {
                const uint32_t x = (xz_words != nullptr) ? xz_words[wi] : 0u;
                v = val_words[wi] & ~x;
            }
            out.set_word(static_cast<int>(wi), static_cast<sc_dt::sc_digit>(v));
        }
        out.clean_tail();
        return out;
    }

    static void to_planar(
        const sc_dt::sc_bv<W>& v,
        uint32_t* out_val_words,
        uint32_t* out_xz_words,
        size_t word_len
    ) {
        const size_t nwords = static_cast<size_t>(v.size());
        const uint32_t mask = top_word_mask();
        if (out_val_words != nullptr) {
            const size_t copy_n = std::min(nwords, word_len);
            for (size_t wi = 0; wi < copy_n; ++wi) {
                uint32_t w = static_cast<uint32_t>(v.get_word(static_cast<int>(wi)));
                if (wi + 1 == nwords) {
                    w &= mask;
                }
                out_val_words[wi] = w;
            }
            for (size_t wi = copy_n; wi < word_len; ++wi) {
                out_val_words[wi] = 0u;
            }
        }
        if (out_xz_words != nullptr && word_len > 0) {
            std::memset(out_xz_words, 0, word_len * sizeof(uint32_t));
        }
    }
};

template <int W>
struct SvrunPortTraits<sc_dt::sc_lv<W>> {
    static constexpr int32_t kind = SVRUN_PORT_SC_LV;
    static constexpr uint32_t width = static_cast<uint32_t>(W);

    static uint32_t top_word_mask() {
        const uint32_t rem = static_cast<uint32_t>(W) % 32u;
        return (rem == 0u) ? ~0u : ((1u << rem) - 1u);
    }

    static sc_dt::sc_lv<W> from_planar(
        const uint32_t* val_words,
        const uint32_t* xz_words,
        size_t word_len
    ) {
        sc_dt::sc_lv<W> out;
        const size_t nwords = static_cast<size_t>(out.size());
        for (size_t wi = 0; wi < nwords; ++wi) {
            const uint32_t v = (val_words != nullptr && wi < word_len) ? val_words[wi] : 0u;
            const uint32_t x = (xz_words != nullptr && wi < word_len) ? xz_words[wi] : 0u;
            out.set_word(static_cast<int>(wi), static_cast<sc_dt::sc_digit>(v ^ x));
            out.set_cword(static_cast<int>(wi), static_cast<sc_dt::sc_digit>(x));
        }
        out.clean_tail();
        return out;
    }

    static void to_planar(
        const sc_dt::sc_lv<W>& v,
        uint32_t* out_val_words,
        uint32_t* out_xz_words,
        size_t word_len
    ) {
        const size_t nwords = static_cast<size_t>(v.size());
        const size_t copy_n = std::min(nwords, word_len);
        const uint32_t mask = top_word_mask();
        for (size_t wi = 0; wi < copy_n; ++wi) {
            uint32_t d = static_cast<uint32_t>(v.get_word(static_cast<int>(wi)));
            uint32_t c = static_cast<uint32_t>(v.get_cword(static_cast<int>(wi)));
            if (wi + 1 == nwords) {
                d &= mask;
                c &= mask;
            }
            if (out_val_words != nullptr) {
                out_val_words[wi] = d ^ c;
            }
            if (out_xz_words != nullptr) {
                out_xz_words[wi] = c;
            }
        }
        for (size_t wi = copy_n; wi < word_len; ++wi) {
            if (out_val_words != nullptr) {
                out_val_words[wi] = 0u;
            }
            if (out_xz_words != nullptr) {
                out_xz_words[wi] = 0u;
            }
        }
    }
};

template <typename T, sc_core::sc_writer_policy POL = sc_core::SC_ONE_WRITER>
class SvrunSignal final : public sc_core::sc_signal<T, POL> {
public:
    explicit SvrunSignal(const char* name) : sc_core::sc_signal<T, POL>(name) {}

    void set_initial_no_event(const T& v) {
        this->m_cur_val = v;
        this->m_new_val = v;
    }

    void write_if_changed(const T& v) {
        if (!(this->m_new_val == v)) {
            this->write(v);
        }
    }
};

class SvrunPortHandle {
public:
    virtual ~SvrunPortHandle() = default;
    virtual const char* name() const = 0;
    virtual int32_t kind() const = 0;
    virtual uint32_t width() const = 0;
    virtual int32_t direction() const = 0;
    virtual void write_planar(
        const uint32_t* val_words,
        const uint32_t* xz_words,
        size_t word_len,
        bool init_no_event
    ) = 0;
    virtual void read_planar(
        uint32_t* out_val_words,
        uint32_t* out_xz_words,
        size_t word_len
    ) const = 0;
};

template <typename T, sc_core::sc_writer_policy POL = sc_core::SC_ONE_WRITER>
class SvrunSignalPort final : public SvrunPortHandle {
public:
    SvrunSignalPort(std::string port_name, std::string sig_name, int32_t dir)
        : name_(std::move(port_name)), dir_(dir), sig_(sig_name.c_str()) {}

    const char* name() const override {
        return name_.c_str();
    }

    int32_t kind() const override {
        return SvrunPortTraits<T>::kind;
    }

    uint32_t width() const override {
        return SvrunPortTraits<T>::width;
    }

    int32_t direction() const override {
        return dir_;
    }

    SvrunSignal<T, POL>& signal() {
        return sig_;
    }

    const SvrunSignal<T, POL>& signal() const {
        return sig_;
    }

    void write_planar(
        const uint32_t* val_words,
        const uint32_t* xz_words,
        size_t word_len,
        bool init_no_event
    ) override {
        const T next = SvrunPortTraits<T>::from_planar(val_words, xz_words, word_len);
        if (init_no_event) {
            sig_.set_initial_no_event(next);
        } else {
            sig_.write_if_changed(next);
        }
    }

    void read_planar(
        uint32_t* out_val_words,
        uint32_t* out_xz_words,
        size_t word_len
    ) const override {
        SvrunPortTraits<T>::to_planar(sig_.read(), out_val_words, out_xz_words, word_len);
    }

private:
    std::string name_;
    int32_t dir_;
    SvrunSignal<T, POL> sig_;
};

inline uint32_t dyn_top_word_mask(uint32_t width) {
    const uint32_t rem = width % 32u;
    return (rem == 0u) ? ~0u : ((1u << rem) - 1u);
}

template <typename T, sc_core::sc_writer_policy POL = sc_core::SC_ONE_WRITER>
class SvrunDynSignal final : public sc_core::sc_signal<T, POL> {
public:
    SvrunDynSignal(const char* name, uint32_t width)
        : sc_core::sc_signal<T, POL>(name, T(static_cast<int>(width))) {}

    void set_initial_no_event(const T& v) {
        this->m_cur_val = v;
        this->m_new_val = v;
    }

    void write_if_changed(const T& v) {
        if (!(this->m_new_val == v)) {
            this->write(v);
        }
    }
};

template <typename T, int32_t Kind, sc_core::sc_writer_policy POL = sc_core::SC_ONE_WRITER>
class SvrunDynSignalPort final : public SvrunPortHandle {
public:
    SvrunDynSignalPort(std::string port_name, std::string sig_name, uint32_t width, int32_t dir)
        : name_(std::move(port_name)),
          width_(width),
          dir_(dir),
          sig_(sig_name.c_str(), width) {}

    const char* name() const override {
        return name_.c_str();
    }

    int32_t kind() const override {
        return Kind;
    }

    uint32_t width() const override {
        return width_;
    }

    int32_t direction() const override {
        return dir_;
    }

    void write_planar(
        const uint32_t* val_words,
        const uint32_t* xz_words,
        size_t word_len,
        bool init_no_event
    ) override {
        T next(static_cast<int>(width_));
        const size_t nwords = static_cast<size_t>(next.size());
        if constexpr (Kind == SVRUN_PORT_SC_BV) {
            for (size_t wi = 0; wi < nwords; ++wi) {
                uint32_t v = 0u;
                if (val_words != nullptr && wi < word_len) {
                    const uint32_t x = (xz_words != nullptr) ? xz_words[wi] : 0u;
                    v = val_words[wi] & ~x;
                }
                next.set_word(static_cast<int>(wi), static_cast<sc_dt::sc_digit>(v));
            }
        } else {
            for (size_t wi = 0; wi < nwords; ++wi) {
                const uint32_t v = (val_words != nullptr && wi < word_len) ? val_words[wi] : 0u;
                const uint32_t x = (xz_words != nullptr && wi < word_len) ? xz_words[wi] : 0u;
                next.set_word(static_cast<int>(wi), static_cast<sc_dt::sc_digit>(v ^ x));
                next.set_cword(static_cast<int>(wi), static_cast<sc_dt::sc_digit>(x));
            }
        }
        next.clean_tail();
        if (init_no_event) {
            sig_.set_initial_no_event(next);
        } else {
            sig_.write_if_changed(next);
        }
    }

    void read_planar(
        uint32_t* out_val_words,
        uint32_t* out_xz_words,
        size_t word_len
    ) const override {
        const T& cur = sig_.read();
        const size_t nwords = static_cast<size_t>(cur.size());
        const size_t copy_n = std::min(nwords, word_len);
        const uint32_t mask = dyn_top_word_mask(width_);
        if constexpr (Kind == SVRUN_PORT_SC_BV) {
            if (out_val_words != nullptr) {
                for (size_t wi = 0; wi < copy_n; ++wi) {
                    uint32_t w = static_cast<uint32_t>(cur.get_word(static_cast<int>(wi)));
                    if (wi + 1 == nwords) {
                        w &= mask;
                    }
                    out_val_words[wi] = w;
                }
                for (size_t wi = copy_n; wi < word_len; ++wi) {
                    out_val_words[wi] = 0u;
                }
            }
            if (out_xz_words != nullptr && word_len > 0) {
                std::memset(out_xz_words, 0, word_len * sizeof(uint32_t));
            }
        } else {
            for (size_t wi = 0; wi < copy_n; ++wi) {
                uint32_t d = static_cast<uint32_t>(cur.get_word(static_cast<int>(wi)));
                uint32_t c = static_cast<uint32_t>(cur.get_cword(static_cast<int>(wi)));
                if (wi + 1 == nwords) {
                    d &= mask;
                    c &= mask;
                }
                if (out_val_words != nullptr) {
                    out_val_words[wi] = d ^ c;
                }
                if (out_xz_words != nullptr) {
                    out_xz_words[wi] = c;
                }
            }
            for (size_t wi = copy_n; wi < word_len; ++wi) {
                if (out_val_words != nullptr) {
                    out_val_words[wi] = 0u;
                }
                if (out_xz_words != nullptr) {
                    out_xz_words[wi] = 0u;
                }
            }
        }
    }

private:
    std::string name_;
    uint32_t width_;
    int32_t dir_;
    SvrunDynSignal<T, POL> sig_;
};

class SvrunScModuleBridge {
public:
    explicit SvrunScModuleBridge(SvrunScRuntime* rt) : rt_(rt) {}
    ~SvrunScModuleBridge() = default;

    SvrunScModuleBridge(const SvrunScModuleBridge&) = delete;
    SvrunScModuleBridge& operator=(const SvrunScModuleBridge&) = delete;

    template <typename ModT, typename... Args>
    ModT* emplace_module(Args&&... args) {
        auto mod = std::make_unique<ModT>(std::forward<Args>(args)...);
        ModT* raw = mod.get();
        mod_ = std::move(mod);
        return raw;
    }

    void adopt_module(std::unique_ptr<sc_core::sc_module> mod) {
        mod_ = std::move(mod);
    }

    template <typename T>
    SvrunPortHandle* bind_in(const char* port_name, sc_core::sc_in<T>& port) {
        const std::string sig_name = std::string("svrun_sig_") + port.name();
        auto handle = std::make_unique<SvrunSignalPort<T, sc_core::SC_ONE_WRITER>>(
            port_name,
            sig_name,
            SVRUN_DIR_SV_TO_SC
        );
        port(handle->signal());
        return register_port_handle(std::move(handle));
    }

    template <typename T>
    SvrunPortHandle* bind_out(const char* port_name, sc_core::sc_out<T>& port) {
        const std::string sig_name = std::string("svrun_sig_") + port.name();
        auto handle = std::make_unique<SvrunSignalPort<T, sc_core::SC_ONE_WRITER>>(
            port_name,
            sig_name,
            SVRUN_DIR_SC_TO_SV
        );
        port(handle->signal());
        return register_port_handle(std::move(handle));
    }

    template <typename T>
    SvrunPortHandle* bind_inout(const char* port_name, sc_core::sc_inout<T>& port) {
        const std::string sig_name = std::string("svrun_sig_") + port.name();
        auto handle = std::make_unique<SvrunSignalPort<T, sc_core::SC_MANY_WRITERS>>(
            port_name,
            sig_name,
            SVRUN_DIR_INOUT
        );
        port(handle->signal());
        return register_port_handle(std::move(handle));
    }

    template <typename T>
    SvrunPortHandle* create_standalone(const char* port_name, int32_t dir) {
        const std::string sig_name = std::string("svrun_standalone_") + port_name;
        if (dir == SVRUN_DIR_INOUT) {
            auto handle = std::make_unique<SvrunSignalPort<T, sc_core::SC_MANY_WRITERS>>(
                port_name,
                sig_name,
                dir
            );
            return register_port_handle(std::move(handle));
        }
        auto handle = std::make_unique<SvrunSignalPort<T, sc_core::SC_ONE_WRITER>>(
            port_name,
            sig_name,
            dir
        );
        return register_port_handle(std::move(handle));
    }

    SvrunPortHandle* register_port_handle(std::unique_ptr<SvrunPortHandle> handle) {
        SvrunPortHandle* raw = handle.get();
        by_name_[raw->name()] = raw;
        ports_.push_back(std::move(handle));
        return raw;
    }

    SvrunPortHandle* find_port(const char* port_name) const {
        if (port_name == nullptr) {
            return nullptr;
        }
        auto it = by_name_.find(port_name);
        return (it != by_name_.end()) ? it->second : nullptr;
    }

    uint32_t port_count() const {
        return static_cast<uint32_t>(ports_.size());
    }

    SvrunScRuntime* runtime() const {
        return rt_;
    }

    bool auto_bind_module(sc_core::sc_module* mod);

private:
    SvrunScRuntime* rt_;
    // Declare ports_ before mod_ so mod_ (holding sc_port bindings) destroys before signals.
    std::vector<std::unique_ptr<SvrunPortHandle>> ports_;
    std::unordered_map<std::string, SvrunPortHandle*> by_name_;
    std::unique_ptr<sc_core::sc_module> mod_;
};

using ModuleFactoryFn = SvrunScModuleBridge* (*)(
    SvrunScRuntime* rt,
    const char* instance_name,
    SvrunScStatus* out_status
);

void register_module_factory(const char* type_name, ModuleFactoryFn fn);

struct ScModuleRegistrar {
    ScModuleRegistrar(const char* type_name, ModuleFactoryFn fn) {
        register_module_factory(type_name, fn);
    }
};

} // namespace svrun_sc
#endif

#endif // SVRUN_SC_PORTS_HPP

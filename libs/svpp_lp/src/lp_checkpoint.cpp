// =============================================================================
// libs/svpp_lp/src/lp_checkpoint.cpp — IEEE 1801 UPF Low-Power Checkpoint Codec
// =============================================================================
//
// Binary checkpoint codec (`UPF2`) for deterministic save/restore of live
// `SvppLpEngine` runtime state (supply nets, domains, signal retention shadows
// and clamp/corrupt flags, SRAM snapshots, power switch acks, isolation latches
// and hazard flags, retention triggers/hazards, PST coverage, and dedup maps).
//
// Hardening Invariants:
//   * Every enum deserialized from untrusted bytes (`supply_state_e`,
//     `simstate_e`) is range-checked before casting.
//   * Every memory snapshot count is validated against `elem_count`, and every
//     collection length is bounded against remaining payload bytes to prevent
//     unbounded allocations on corrupt/malicious checkpoints.
//   * Existing `shared_ptr` identities for `retained_shadow` and
//     `snapshot_words` are preserved in place so bound `ops` closures observe
//     deserialized values immediately.
// =============================================================================

/// @file lp_checkpoint.cpp
/// @brief Binary checkpoint serialization and validated deserialization for
///        `SvppLpEngine`.

#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "lp_internal.hpp"

namespace svpp::lp::detail {

namespace {

constexpr uint32_t kLpCkptMagic = 0x55504632u;  // "UPF2"
constexpr uint32_t kMaxCkptEntries = 1'000'000u;

[[nodiscard]] bool IsValidSupplyState(uint32_t v) noexcept {
  return v <= static_cast<uint32_t>(sc_lp::supply_state_e::FULL_ON);
}

[[nodiscard]] bool IsValidSimstate(uint32_t v) noexcept {
  return v <= static_cast<uint32_t>(sc_lp::simstate_e::CORRUPT_STATE_ON_CHANGE);
}

struct LpWriter {
  std::vector<uint8_t> buf;

  void Bool(bool v) { buf.push_back(v ? 1u : 0u); }
  void U32(uint32_t v) {
    for (size_t i = 0; i < 4u; ++i) {
      buf.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  }
  void I32(int32_t v) { U32(static_cast<uint32_t>(v)); }
  void U64(uint64_t v) {
    for (size_t i = 0; i < 8u; ++i) {
      buf.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  }
  void Str(std::string_view s) {
    U32(static_cast<uint32_t>(s.size()));
    buf.insert(buf.end(), s.begin(), s.end());
  }
  void Logic(const Logic4& lv) {
    U32(lv.Width());
    Bool(lv.IsSigned());
    const auto vw = lv.ValWords();
    const auto xw = lv.XzWords();
    U32(static_cast<uint32_t>(vw.size()));
    for (uint32_t w : vw) {
      U32(w);
    }
    for (uint32_t w : xw) {
      U32(w);
    }
  }
};

struct LpReader {
  std::span<const uint8_t> buf;
  size_t pos = 0;

  [[nodiscard]] bool Need(size_t n) const noexcept { return n <= buf.size() - pos; }
  bool Bool(bool& out) noexcept {
    if (!Need(1u)) {
      return false;
    }
    out = (buf[pos++] != 0u);
    return true;
  }
  bool U32(uint32_t& out) noexcept {
    if (!Need(4u)) {
      return false;
    }
    out = 0;
    for (size_t i = 0; i < 4u; ++i) {
      out |= static_cast<uint32_t>(buf[pos++]) << (i * 8u);
    }
    return true;
  }
  bool I32(int32_t& out) noexcept {
    uint32_t u = 0;
    if (!U32(u)) {
      return false;
    }
    out = static_cast<int32_t>(u);
    return true;
  }
  bool U64(uint64_t& out) noexcept {
    if (!Need(8u)) {
      return false;
    }
    out = 0;
    for (size_t i = 0; i < 8u; ++i) {
      out |= static_cast<uint64_t>(buf[pos++]) << (i * 8u);
    }
    return true;
  }
  bool Str(std::string& out) {
    uint32_t len = 0;
    if (!U32(len) || !Need(len)) {
      return false;
    }
    out.assign(reinterpret_cast<const char*>(buf.data() + pos), len);
    pos += len;
    return true;
  }
  bool Logic(Logic4& out) {
    uint32_t width = 0;
    bool is_signed = false;
    uint32_t nwords = 0;
    if (!U32(width) || !Bool(is_signed) || !U32(nwords)) {
      return false;
    }
    if (width == 0u || width > 1'048'576u || nwords != WordCount(width)) {
      return false;
    }
    if (!Need(static_cast<size_t>(nwords) * 8u)) {
      return false;
    }
    std::vector<uint32_t> vw(nwords);
    std::vector<uint32_t> xw(nwords);
    for (uint32_t& w : vw) {
      if (!U32(w)) {
        return false;
      }
    }
    for (uint32_t& w : xw) {
      if (!U32(w)) {
        return false;
      }
    }
    out = Logic4::FromPlanes(width, is_signed, std::move(vw), std::move(xw));
    return true;
  }
};

}  // namespace

Result<std::vector<uint8_t>> SvppLpEngine::SerializeState() const noexcept {
  try {
    LpWriter w;
    w.U32(kLpCkptMagic);
    w.Bool(enabled_);
    w.Bool(elaborated_);
    w.U64(last_time_);
    w.U32(last_delta_);

    // 1. Supply net states & voltages.
    w.U32(static_cast<uint32_t>(net_values_.size()));
    for (const auto& [name, sn] : net_values_) {
      w.Str(name);
      w.U32(static_cast<uint32_t>(sn.state));
      w.I32(sn.voltage_uv);
    }

    // 2. Runtime power domain states.
    w.U32(static_cast<uint32_t>(domains_.size()));
    for (const auto& [name, dom] : domains_) {
      w.Str(name);
      w.Str(dom.active_power_state);
      w.Str(dom.prev_active_power_state);
      w.U32(static_cast<uint32_t>(dom.simstate));
      w.U64(dom.collapse_epoch);
      w.U64(dom.jitter_step);
      w.Bool(dom.retention_valid);
      w.Bool(dom.awaiting_restore);
      w.Bool(dom.restored_ok);
      w.Bool(dom.iso_asserted);
      w.Bool(dom.simstate_behavior_enabled);
    }

    // 3. Bound signal clamp/corrupt flags, retention shadows & last corrupted values.
    w.U32(static_cast<uint32_t>(bound_signals_.size()));
    for (const BoundSignal& bs : bound_signals_) {
      w.Bool(bs.iso_clamped);
      w.Bool(bs.ls_corrupt_forced);
      w.Bool(bs.retained_shadow != nullptr);
      if (bs.retained_shadow != nullptr) {
        w.Logic(*bs.retained_shadow);
      }
      w.Bool(bs.last_corrupted_val.has_value());
      if (bs.last_corrupted_val.has_value()) {
        w.Logic(*bs.last_corrupted_val);
      }
    }

    // 4. Bound memories.
    w.U32(static_cast<uint32_t>(bound_memories_.size()));
    for (const BoundMemory& bm : bound_memories_) {
      w.Bool(bm.in_retention);
      w.Bool(bm.array_was_off);
      const bool has_snap = bm.snapshot_words != nullptr;
      w.Bool(has_snap);
      if (has_snap) {
        w.U32(static_cast<uint32_t>(bm.snapshot_words->size()));
        for (const Logic4& word : *bm.snapshot_words) {
          w.Logic(word);
        }
      }
    }

    // 5. Power switches & acks.
    w.U32(static_cast<uint32_t>(switches_.size()));
    for (const BoundSwitch& sw : switches_) {
      w.Bool(sw.fault_latched);
      w.U32(static_cast<uint32_t>(sw.acks.size()));
      for (const BoundAck& ack : sw.acks) {
        w.Bool(ack.initialized);
        w.Bool(ack.target_high);
        w.Bool(ack.actual_high);
        w.Bool(ack.pending_rise);
        w.U64(ack.rise_ready_time);
      }
    }

    // 6. Isolations, control-unknown hazard flag & latched clamp values.
    w.U32(static_cast<uint32_t>(isolations_.size()));
    for (const BoundIso& iso : isolations_) {
      w.Bool(iso.last_active);
      w.Bool(iso.ctrl_unknown_viol_fired);
      w.U32(static_cast<uint32_t>(iso.latched_values.size()));
      for (const auto& [sig_raw, lv] : iso.latched_values) {
        w.U32(sig_raw);
        w.Logic(lv);
      }
    }

    // 7. Retentions & hazard flags.
    w.U32(static_cast<uint32_t>(retentions_.size()));
    for (const BoundRet& ret : retentions_) {
      w.Bool(ret.prev_save);
      w.Bool(ret.prev_restore);
      w.Bool(ret.initialized);
      w.Bool(ret.sim_sr_hazard_fired);
      w.Bool(ret.brownout_hazard_fired);
      w.Bool(ret.ret_supply_off_hazard_fired);
      w.Bool(ret.ret_cond_hazard_fired);
    }

    // 8. Power state tables (PSTs).
    w.U32(static_cast<uint32_t>(psts_.size()));
    for (const auto& [name, pst] : psts_) {
      w.Str(name);
      w.Str(pst.active_state);
      w.Str(pst.prev_active_state);
      w.Bool(pst.is_legal);
      w.U32(static_cast<uint32_t>(pst.hit_states.size()));
      for (const std::string& hs : pst.hit_states) {
        w.Str(hs);
      }
      w.U32(static_cast<uint32_t>(pst.hit_transitions.size()));
      for (const std::string& ht : pst.hit_transitions) {
        w.Str(ht);
      }
    }

    // 9. Supply-set active state & violation deduplication maps.
    auto write_map = [&](const std::unordered_map<std::string, std::string>& m) {
      w.U32(static_cast<uint32_t>(m.size()));
      for (const auto& [k, v] : m) {
        w.Str(k);
        w.Str(v);
      }
    };
    write_map(active_ss_states_);
    write_map(prev_ss_states_);
    write_map(last_xdom_violation_);
    write_map(last_illegal_state_);

    return w.buf;
  } catch (const std::exception& e) {
    return std::unexpected(
        MakeSafeErrorObj(ErrorCode::kIo, "UPF checkpoint serialize failed: ", e.what()));
  } catch (...) {
    return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, "UPF checkpoint serialize failed"));
  }
}

Status SvppLpEngine::DeserializeState(std::span<const uint8_t> data, StateBuffer& state) noexcept {
  return GuardStatus([&]() -> Status {
    auto fail = [](std::string_view msg) -> Status {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, msg));
    };
    LpReader r{.buf = data};
    uint32_t magic = 0;
    if (!r.U32(magic) || magic != kLpCkptMagic) {
      return fail("invalid UPF checkpoint blob magic");
    }
    if (!r.Bool(enabled_) || !r.Bool(elaborated_) || !r.U64(last_time_) || !r.U32(last_delta_)) {
      return fail("truncated UPF checkpoint header");
    }
    live_state_ = &state;

    // 1. Supply nets.
    uint32_t nnets = 0;
    if (!r.U32(nnets) || nnets > kMaxCkptEntries || !r.Need(nnets)) {
      return fail("invalid UPF supply net count");
    }
    net_values_.clear();
    for (uint32_t i = 0; i < nnets; ++i) {
      std::string name;
      uint32_t st_u32 = 0;
      int32_t uv = 0;
      if (!r.Str(name) || !r.U32(st_u32) || !r.I32(uv)) {
        return fail("truncated UPF supply net entry");
      }
      if (!IsValidSupplyState(st_u32)) {
        return fail("invalid UPF supply_state_e value in checkpoint");
      }
      net_values_[name] = MakeSupplyNet(static_cast<sc_lp::supply_state_e>(st_u32), uv);
    }

    // 2. Domains.
    uint32_t ndoms = 0;
    if (!r.U32(ndoms) || ndoms > kMaxCkptEntries || !r.Need(ndoms)) {
      return fail("invalid UPF domain count");
    }
    for (uint32_t i = 0; i < ndoms; ++i) {
      std::string name;
      std::string active_ps;
      std::string prev_ps;
      uint32_t simst_u32 = 0;
      uint64_t epoch = 0;
      uint64_t jstep = 0;
      bool ret_val = false;
      bool await_res = false;
      bool res_ok = false;
      bool iso_act = false;
      bool simst_en = true;
      if (!r.Str(name) || !r.Str(active_ps) || !r.Str(prev_ps) || !r.U32(simst_u32) ||
          !r.U64(epoch) || !r.U64(jstep) || !r.Bool(ret_val) || !r.Bool(await_res) ||
          !r.Bool(res_ok) || !r.Bool(iso_act) || !r.Bool(simst_en)) {
        return fail("truncated UPF domain entry");
      }
      if (!IsValidSimstate(simst_u32)) {
        return fail("invalid UPF simstate_e value in checkpoint");
      }
      if (auto it = domains_.find(name); it != domains_.end()) {
        it->second.active_power_state = std::move(active_ps);
        it->second.prev_active_power_state = std::move(prev_ps);
        it->second.simstate = static_cast<sc_lp::simstate_e>(simst_u32);
        it->second.collapse_epoch = epoch;
        it->second.jitter_step = jstep;
        it->second.retention_valid = ret_val;
        it->second.awaiting_restore = await_res;
        it->second.restored_ok = res_ok;
        it->second.iso_asserted = iso_act;
        it->second.simstate_behavior_enabled = simst_en;
      }
    }

    // 3. Bound signals.
    uint32_t nbs = 0;
    if (!r.U32(nbs) || nbs != bound_signals_.size()) {
      return fail("UPF bound_signals count mismatch");
    }
    for (uint32_t i = 0; i < nbs; ++i) {
      bool iso_clamped = false;
      bool ls_corrupt_forced = false;
      bool has_sh = false;
      if (!r.Bool(iso_clamped) || !r.Bool(ls_corrupt_forced) || !r.Bool(has_sh)) {
        return fail("truncated UPF signal state flags");
      }
      bound_signals_[i].iso_clamped = iso_clamped;
      bound_signals_[i].ls_corrupt_forced = ls_corrupt_forced;
      if (has_sh) {
        Logic4 lv;
        if (!r.Logic(lv)) {
          return fail("truncated UPF signal shadow");
        }
        // Preserve the existing shared_ptr identity captured by bound_signals_[i].ops.save_fn /
        // restore_fn so retention restore reads the deserialized value.
        if (bound_signals_[i].retained_shadow != nullptr) {
          *bound_signals_[i].retained_shadow = std::move(lv);
        } else {
          bound_signals_[i].retained_shadow = std::make_shared<Logic4>(std::move(lv));
        }
      } else if (bound_signals_[i].retained_shadow == nullptr) {
        bound_signals_[i].retained_shadow.reset();
      }
      bool has_corr = false;
      if (!r.Bool(has_corr)) {
        return fail("truncated UPF signal corrupt flag");
      }
      if (has_corr) {
        Logic4 lv;
        if (!r.Logic(lv)) {
          return fail("truncated UPF signal corrupt value");
        }
        bound_signals_[i].last_corrupted_val = std::move(lv);
      } else {
        bound_signals_[i].last_corrupted_val.reset();
      }
    }

    // 4. Bound memories.
    uint32_t nbm = 0;
    if (!r.U32(nbm) || nbm != bound_memories_.size()) {
      return fail("UPF bound_memories count mismatch");
    }
    for (uint32_t i = 0; i < nbm; ++i) {
      bool has_snap = false;
      if (!r.Bool(bound_memories_[i].in_retention) || !r.Bool(bound_memories_[i].array_was_off) ||
          !r.Bool(has_snap)) {
        return fail("truncated UPF bound memory");
      }
      if (has_snap) {
        uint32_t nw = 0;
        if (!r.U32(nw) || nw > bound_memories_[i].elem_count || !r.Need(nw)) {
          return fail("invalid UPF memory snapshot count");
        }
        std::vector<Logic4> words(nw);
        for (uint32_t k = 0; k < nw; ++k) {
          if (!r.Logic(words[k])) {
            return fail("truncated UPF memory snapshot word");
          }
        }
        // Preserve the existing shared_ptr identity captured by bound_memories_[i].ops closures.
        if (bound_memories_[i].snapshot_words != nullptr) {
          *bound_memories_[i].snapshot_words = std::move(words);
        } else {
          bound_memories_[i].snapshot_words =
              std::make_shared<std::vector<Logic4>>(std::move(words));
        }
      } else if (bound_memories_[i].snapshot_words != nullptr) {
        bound_memories_[i].snapshot_words->clear();
      }
    }

    // 5. Switches & acks.
    uint32_t nsw = 0;
    if (!r.U32(nsw) || nsw != switches_.size()) {
      return fail("UPF switches count mismatch");
    }
    for (uint32_t i = 0; i < nsw; ++i) {
      uint32_t nack = 0;
      if (!r.Bool(switches_[i].fault_latched) || !r.U32(nack) || nack != switches_[i].acks.size()) {
        return fail("UPF switch ack mismatch");
      }
      for (uint32_t k = 0; k < nack; ++k) {
        BoundAck& ack = switches_[i].acks[k];
        if (!r.Bool(ack.initialized) || !r.Bool(ack.target_high) || !r.Bool(ack.actual_high) ||
            !r.Bool(ack.pending_rise) || !r.U64(ack.rise_ready_time)) {
          return fail("truncated UPF switch ack");
        }
      }
    }

    // 6. Isolations.
    uint32_t niso = 0;
    if (!r.U32(niso) || niso != isolations_.size()) {
      return fail("UPF isolations count mismatch");
    }
    for (uint32_t i = 0; i < niso; ++i) {
      uint32_t nlat = 0;
      if (!r.Bool(isolations_[i].last_active) || !r.Bool(isolations_[i].ctrl_unknown_viol_fired) ||
          !r.U32(nlat) || nlat > kMaxCkptEntries || !r.Need(nlat)) {
        return fail("truncated or invalid UPF isolation state");
      }
      isolations_[i].latched_values.clear();
      for (uint32_t k = 0; k < nlat; ++k) {
        uint32_t sig_raw = 0;
        Logic4 lv;
        if (!r.U32(sig_raw) || !r.Logic(lv)) {
          return fail("truncated UPF isolation latch");
        }
        isolations_[i].latched_values.emplace(sig_raw, std::move(lv));
      }
    }

    // 7. Retentions.
    uint32_t nret = 0;
    if (!r.U32(nret) || nret != retentions_.size()) {
      return fail("UPF retentions count mismatch");
    }
    for (uint32_t i = 0; i < nret; ++i) {
      BoundRet& ret = retentions_[i];
      if (!r.Bool(ret.prev_save) || !r.Bool(ret.prev_restore) || !r.Bool(ret.initialized) ||
          !r.Bool(ret.sim_sr_hazard_fired) || !r.Bool(ret.brownout_hazard_fired) ||
          !r.Bool(ret.ret_supply_off_hazard_fired) || !r.Bool(ret.ret_cond_hazard_fired)) {
        return fail("truncated UPF retention state");
      }
    }

    // 8. PSTs.
    uint32_t npst = 0;
    if (!r.U32(npst) || npst > kMaxCkptEntries || !r.Need(npst)) {
      return fail("invalid UPF PST count");
    }
    for (uint32_t i = 0; i < npst; ++i) {
      std::string name;
      std::string act;
      std::string prev;
      bool legal = true;
      uint32_t nhs = 0;
      if (!r.Str(name) || !r.Str(act) || !r.Str(prev) || !r.Bool(legal) || !r.U32(nhs) ||
          nhs > kMaxCkptEntries || !r.Need(nhs)) {
        return fail("truncated or invalid UPF PST entry");
      }
      std::set<std::string> hit_s;
      for (uint32_t k = 0; k < nhs; ++k) {
        std::string s;
        if (!r.Str(s)) {
          return fail("truncated UPF PST hit state");
        }
        hit_s.insert(std::move(s));
      }
      uint32_t nht = 0;
      if (!r.U32(nht) || nht > kMaxCkptEntries || !r.Need(nht)) {
        return fail("truncated or invalid UPF PST hit transitions");
      }
      std::set<std::string> hit_t;
      for (uint32_t k = 0; k < nht; ++k) {
        std::string s;
        if (!r.Str(s)) {
          return fail("truncated UPF PST hit transition");
        }
        hit_t.insert(std::move(s));
      }
      if (auto it = psts_.find(name); it != psts_.end()) {
        it->second.active_state = std::move(act);
        it->second.prev_active_state = std::move(prev);
        it->second.is_legal = legal;
        it->second.hit_states = std::move(hit_s);
        it->second.hit_transitions = std::move(hit_t);
      }
    }

    // 9. Supply-set & deduplication maps.
    auto read_map = [&](std::unordered_map<std::string, std::string>& m) -> bool {
      uint32_t n = 0;
      if (!r.U32(n) || n > kMaxCkptEntries || !r.Need(n)) {
        return false;
      }
      m.clear();
      for (uint32_t i = 0; i < n; ++i) {
        std::string k;
        std::string v;
        if (!r.Str(k) || !r.Str(v)) {
          return false;
        }
        m.emplace(std::move(k), std::move(v));
      }
      return true;
    };
    if (!read_map(active_ss_states_) || !read_map(prev_ss_states_) ||
        !read_map(last_xdom_violation_) || !read_map(last_illegal_state_)) {
      return fail("truncated or invalid UPF state maps");
    }

    if (r.pos != data.size()) {
      return fail("trailing bytes in UPF checkpoint blob");
    }

    pending_events_.clear();
    pending_pst_transitions_.clear();
    return OkStatus();
  });
}

}  // namespace svpp::lp::detail

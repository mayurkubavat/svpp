// =============================================================================
// libs/svpp_vpi/src/vpi_checkpoint.cpp — VPI Callback & Handle Checkpoint State
// =============================================================================
//
// @file vpi_checkpoint.cpp
// @brief Serializes and restores VPI session metadata and re-synchronizes
//        active `cbValueChange` caches against restored `StateBuffer` values.
// =============================================================================

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vpi_internal.hpp"

namespace svpp::vpi {

namespace {

constexpr uint32_t kVpiCkptMagic = 0x56504931u;  // "VPI1"

}  // namespace

Result<std::vector<uint8_t>> VpiSession::Impl::SerializeMetadata() const {
  std::vector<uint8_t> out;
  auto push_u32 = [&](uint32_t v) {
    for (size_t i = 0; i < 4u; ++i) {
      out.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  };
  auto push_u64 = [&](uint64_t v) {
    for (size_t i = 0; i < 8u; ++i) {
      out.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  };
  auto push_str = [&](std::string_view s) {
    push_u32(static_cast<uint32_t>(s.size()));
    out.insert(out.end(), s.begin(), s.end());
  };

  push_u32(kVpiCkptMagic);
  push_str(product_name);
  push_str(product_version);
  push_u64(static_cast<uint64_t>(active_transient_handles));
  push_u64(static_cast<uint64_t>(active_callbacks));

  uint32_t active_cb_entries = 0u;
  for (const RegisteredCb& cb : callbacks) {
    if (cb.active) {
      ++active_cb_entries;
    }
  }
  push_u32(active_cb_entries);
  for (const RegisteredCb& cb : callbacks) {
    if (!cb.active) {
      continue;
    }
    push_u32(static_cast<uint32_t>(cb.reason));
    push_u32(static_cast<uint32_t>(cb.value_format));
    push_u32(static_cast<uint32_t>(cb.watch_kind));
    push_u32(cb.watch_primary);
    push_u32(cb.watch_secondary);
    std::string target_path;
    if ((cb.watch_kind == HandleKind::kSignal || cb.watch_kind == HandleKind::kBitSelect ||
         cb.watch_kind == HandleKind::kStructMember) &&
        cb.watch_primary < design.signals.size()) {
      target_path = design.signals[cb.watch_primary].full_path;
    } else if ((cb.watch_kind == HandleKind::kArray || cb.watch_kind == HandleKind::kArrayWord) &&
               cb.watch_primary < design.arrays.size()) {
      target_path = design.arrays[cb.watch_primary].full_path;
    }
    push_str(target_path);
  }
  return out;
}

Status VpiSession::Impl::RestoreMetadata(std::span<const uint8_t> data,
                                         uint64_t /*restored_time*/) {
  if (!data.empty()) {
    size_t pos = 0;
    auto read_u32 = [&](uint32_t& out) -> bool {
      if (pos + 4u > data.size()) {
        return false;
      }
      out = 0;
      for (size_t i = 0; i < 4u; ++i) {
        out |= static_cast<uint32_t>(data[pos++]) << (i * 8u);
      }
      return true;
    };
    auto read_u64 = [&](uint64_t& out) -> bool {
      if (pos + 8u > data.size()) {
        return false;
      }
      out = 0;
      for (size_t i = 0; i < 8u; ++i) {
        out |= static_cast<uint64_t>(data[pos++]) << (i * 8u);
      }
      return true;
    };
    auto read_str = [&](std::string& out) -> bool {
      uint32_t len = 0;
      if (!read_u32(len) || len > data.size() - pos) {
        return false;
      }
      out.assign(reinterpret_cast<const char*>(data.data() + pos), len);
      pos += len;
      return true;
    };

    uint32_t magic = 0;
    std::string saved_prod;
    std::string saved_ver;
    uint64_t saved_handles = 0;
    uint64_t saved_cbs = 0;
    uint32_t nentries = 0;
    if (!read_u32(magic) || magic != kVpiCkptMagic || !read_str(saved_prod) ||
        !read_str(saved_ver) || !read_u64(saved_handles) || !read_u64(saved_cbs) ||
        !read_u32(nentries) || nentries > (data.size() - pos) / 24u) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid VPI checkpoint metadata"));
    }
    for (uint32_t i = 0; i < nentries; ++i) {
      uint32_t reason = 0;
      uint32_t vfmt = 0;
      uint32_t wkind = 0;
      uint32_t wpri = 0;
      uint32_t wsec = 0;
      std::string tpath;
      if (!read_u32(reason) || !read_u32(vfmt) || !read_u32(wkind) || !read_u32(wpri) ||
          !read_u32(wsec) || !read_str(tpath)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated VPI callback metadata"));
      }
    }
  }

  // `LoadCheckpoint()` cleared all pending kernel time-wheel and synch callbacks, so deactivate
  // any orphaned timed/synch VPI callback slots and reset inertial write generations.
  inertial_gen.clear();
  for (uint32_t idx = 0; idx < static_cast<uint32_t>(callbacks.size()); ++idx) {
    if (!callbacks[idx].active) {
      continue;
    }
    const PLI_INT32 r = callbacks[idx].reason;
    if (r == cbAfterDelay || r == cbAtStartOfSimTime || r == cbNBASynch || r == cbReadWriteSynch ||
        r == cbReadOnlySynch || r == cbAtEndOfSimTime || r == cbNextSimTime) {
      DeactivateCallback(idx, /*recycle_handle=*/true);
    }
  }

  // Re-synchronize `last_watched_sig_val` and `active_vc_watchers_` against the restored
  // `StateBuffer` so active `cbValueChange` watchers resume cleanly without false edges or drift.
  last_watched_sig_val.clear();
  size_t vc_count = 0u;
  for (uint32_t sig_idx = 0; sig_idx < sig_vc_watchers.size(); ++sig_idx) {
    vc_count += sig_vc_watchers[sig_idx].size();
    if (!sig_vc_watchers[sig_idx].empty()) {
      if (const auto cur = kernel.State().ReadEffective(SignalId(sig_idx)); cur.has_value()) {
        last_watched_sig_val[sig_idx] = *cur;
      }
    }
  }
  for (const auto& [arr_key, vec] : arr_vc_watchers) {
    (void)arr_key;
    vc_count += vec.size();
  }
  active_vc_watchers_ = vc_count;
  return OkStatus();
}

}  // namespace svpp::vpi

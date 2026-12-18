// =============================================================================
// svpp/frontend/ip_protect.hpp — IEEE 1735-2014 In-Memory IP Protection
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements IEEE 1735-2014 `` `pragma protect `` envelope encryption, strictly
// in-memory decryption during `svpp` compilation, key-store resolution, rights-
// block parsing (`error_handling`, `viewport`, `debug`, `waveform`, `vpi`), and
// zero-plaintext-leakage enforcement across diagnostics, `SourceManager`,
// VCD/FST waveforms, WaveDb, VPI, and debug sessions.
// =============================================================================

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::frontend {

struct CompileResult;

/// Key lookup request passed to the user's IEEE 1735 key-store callback.
struct IpKeyRequest {
  std::string key_owner;
  std::string key_name;
  std::string key_method;
  std::string wrapped_key_block;
};

/// Callback resolving an IEEE 1735 envelope key into raw session key bytes in memory.
using IpKeyResolver = std::function<Result<std::vector<uint8_t>>(const IpKeyRequest&)>;

/// Convenience in-memory key store mapping `(key_owner, key_name)` to raw key material.
class IpKeyStore {
 public:
  void AddKey(const std::string& key_owner, const std::string& key_name,
              std::vector<uint8_t> key_bytes);
  void AddKeyString(const std::string& key_owner, const std::string& key_name,
                    std::string_view key_str);
  [[nodiscard]] Result<std::vector<uint8_t>> Resolve(const IpKeyRequest& req) const;
  [[nodiscard]] IpKeyResolver AsResolver() const;
  [[nodiscard]] bool Empty() const noexcept { return keys_.empty(); }

 private:
  std::unordered_map<std::string, std::vector<uint8_t>> keys_;
};

/// Metadata captured for one decrypted IEEE 1735-2014 envelope during compilation.
struct ProtectedEnvelopeMeta {
  std::string file_path;
  uint32_t file_id = 0;
  uint32_t start_line = 0;  ///< 1-based inclusive start line in decrypted buffer.
  uint32_t end_line = 0;    ///< 1-based inclusive end line in decrypted buffer.
  std::string key_owner;
  std::string key_name;
  std::string data_method;
  ir::IpProtectionRights rights{};
  std::vector<std::string> module_names;
  std::vector<std::string> sensitive_tokens;
};

/// Options for generating a standard IEEE 1735-2014 `` `pragma protect `` envelope.
struct IpEncryptOptions {
  std::string key_owner = "svpp_ip_vendor";
  std::string key_name = "ip_key_v1";
  std::string key_method = "rsa";
  std::string data_method = "aes128-cbc";  ///< `"aes128-cbc"`, `"xor-stream"`, or `"raw"`.
  std::vector<uint8_t> key_bytes;
  std::array<uint8_t, 16> iv = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
  ir::IpProtectionRights rights{};
};

/// Result of in-memory IEEE 1735 decryption for a single source buffer.
struct IpDecryptBufferResult {
  std::string decrypted_source;
  std::string redacted_source;
  std::vector<ProtectedEnvelopeMeta> envelopes;
  bool had_protected_envelope = false;
};

/// Encrypts SystemVerilog source into a standards-compliant IEEE 1735-2014 envelope.
[[nodiscard]] Result<std::string> EncryptEnvelope1735(std::string_view plaintext_sv,
                                                      const IpEncryptOptions& options);

/// Decrypts all IEEE 1735-2014 `` `pragma protect `` envelopes in `content` strictly in memory.
[[nodiscard]] Result<IpDecryptBufferResult> DecryptSource1735(std::string_view file_path,
                                                              std::string_view content,
                                                              const IpKeyResolver& resolver);

/// Attaches IEEE 1735 rights metadata to `res.design`, redacts protected diagnostics,
/// and scrubs plaintext from `res.sources` so zero decrypted IP leaks out of compilation.
void FinalizeProtectedCompilation(
    CompileResult& res, const std::vector<ProtectedEnvelopeMeta>& envelopes,
    const std::vector<std::pair<std::string, std::string>>& redacted_buffers);

}  // namespace svpp::frontend

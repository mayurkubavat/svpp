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

/// @file ip_protect.hpp
/// @brief IEEE 1735-2014 `` `pragma protect `` encryption, strictly in-memory
///        decryption, key-store resolution, and diagnostic/source redaction APIs.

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

/// @brief Key lookup request passed to the user's IEEE 1735 key-store callback.
struct IpKeyRequest {
  std::string key_owner;          ///< IEEE 1735 `key_keyowner` identifier.
  std::string key_name;           ///< IEEE 1735 `key_keyname` identifier.
  std::string key_method;         ///< Key wrapping algorithm name (e.g. `"rsa"`).
  std::string wrapped_key_block;  ///< Raw base64 / wrapped key payload from `key_block`.
};

/// @brief Callback resolving an IEEE 1735 envelope key into raw session key bytes in memory.
using IpKeyResolver = std::function<Result<std::vector<uint8_t>>(const IpKeyRequest&)>;

/// @brief Convenience in-memory key store mapping `(key_owner, key_name)` to raw key material.
class IpKeyStore {
 public:
  /// @brief Registers raw symmetric key bytes for `(@p key_owner, @p key_name)`.
  /// @param key_owner Key owner identifier.
  /// @param key_name Key name identifier.
  /// @param key_bytes Raw symmetric key material.
  void AddKey(const std::string& key_owner, const std::string& key_name,
              std::vector<uint8_t> key_bytes);

  /// @brief Registers a string key for `(@p key_owner, @p key_name)`.
  /// @param key_owner Key owner identifier.
  /// @param key_name Key name identifier.
  /// @param key_str Key bytes supplied as a string view.
  void AddKeyString(const std::string& key_owner, const std::string& key_name,
                    std::string_view key_str);

  /// @brief Resolves key material matching @p req.
  /// @param req Envelope key lookup request.
  /// @return Raw session key bytes, or an error if no matching key is registered.
  [[nodiscard]] Result<std::vector<uint8_t>> Resolve(const IpKeyRequest& req) const;

  /// @brief Wraps this store as a callable `IpKeyResolver` capturing a copy of the keys.
  /// @return Standalone `IpKeyResolver` closure.
  [[nodiscard]] IpKeyResolver AsResolver() const;

  /// @brief Returns true if no keys have been registered in this store.
  /// @return True iff the internal key map is empty.
  [[nodiscard]] bool Empty() const noexcept { return keys_.empty(); }

 private:
  std::unordered_map<std::string, std::vector<uint8_t>> keys_;
};

/// @brief Metadata captured for one decrypted IEEE 1735-2014 envelope during compilation.
struct ProtectedEnvelopeMeta {
  std::string file_path;                  ///< Path of the file containing the envelope.
  uint32_t file_id = 0;                   ///< Source file identifier.
  uint32_t start_line = 0;                ///< 1-based inclusive start line in decrypted buffer.
  uint32_t end_line = 0;                  ///< 1-based inclusive end line in decrypted buffer.
  std::string key_owner;                  ///< Envelope `key_keyowner`.
  std::string key_name;                   ///< Envelope `key_keyname`.
  std::string data_method;                ///< Cipher algorithm (`"aes128-cbc"`, `"xor-stream"`).
  ir::IpProtectionRights rights{};        ///< Parsed IEEE 1735 rights block.
  std::vector<std::string> module_names;  ///< Module/interface names declared inside envelope.
  std::vector<std::string> sensitive_tokens;  ///< Internal identifiers redacted from diagnostics.
};

/// @brief Options for generating a standard IEEE 1735-2014 `` `pragma protect `` envelope.
struct IpEncryptOptions {
  std::string key_owner = "svpp_ip_vendor";  ///< Envelope `key_keyowner` string.
  std::string key_name = "ip_key_v1";        ///< Envelope `key_keyname` string.
  std::string key_method = "rsa";            ///< Envelope `key_method` string.
  std::string data_method = "aes128-cbc";    ///< `"aes128-cbc"`, `"xor-stream"`, or `"raw"`.
  std::vector<uint8_t> key_bytes;            ///< Raw session key bytes.
  /// 128-bit initialization vector used for AES-128-CBC encryption.
  std::array<uint8_t, 16> iv = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
  ir::IpProtectionRights rights{};  ///< Rights block serialized into the envelope.
};

/// @brief Result of in-memory IEEE 1735 decryption for a single source buffer.
struct IpDecryptBufferResult {
  std::string decrypted_source;                  ///< In-memory plaintext fed to the parser.
  std::string redacted_source;                   ///< Redacted copy retained in `SourceManager`.
  std::vector<ProtectedEnvelopeMeta> envelopes;  ///< Metadata for each decrypted envelope.
  bool had_protected_envelope = false;           ///< True if any protect envelope was found.
};

/// @brief Encrypts SystemVerilog source into a standards-compliant IEEE 1735-2014 envelope.
/// @param plaintext_sv Plaintext SystemVerilog source to protect.
/// @param options Cipher, key, IV, and rights-block configuration.
/// @return Encoded `` `pragma protect `` envelope text, or an error on invalid options.
[[nodiscard]] Result<std::string> EncryptEnvelope1735(std::string_view plaintext_sv,
                                                      const IpEncryptOptions& options);

/// @brief Decrypts all IEEE 1735-2014 `` `pragma protect `` envelopes in @p content strictly in
///        memory.
/// @param file_path Source file path recorded in envelope metadata and diagnostics.
/// @param content Raw file contents potentially containing protected envelopes.
/// @param resolver Key-resolution callback supplying raw session keys.
/// @return Decrypted + redacted buffers and envelope metadata, or an error if decryption fails.
[[nodiscard]] Result<IpDecryptBufferResult> DecryptSource1735(std::string_view file_path,
                                                              std::string_view content,
                                                              const IpKeyResolver& resolver);

/// @brief Attaches IEEE 1735 rights metadata to `res.design`, redacts protected diagnostics,
///        and scrubs plaintext from `res.sources` so zero decrypted IP leaks out of compilation.
/// @param res Compilation result updated in place.
/// @param envelopes Decrypted envelope metadata gathered across all input files.
/// @param redacted_buffers Pairs of `(file_path, redacted_source)` replacing plaintext buffers.
void FinalizeProtectedCompilation(
    CompileResult& res, const std::vector<ProtectedEnvelopeMeta>& envelopes,
    const std::vector<std::pair<std::string, std::string>>& redacted_buffers);

}  // namespace svpp::frontend

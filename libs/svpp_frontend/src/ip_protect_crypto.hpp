// =============================================================================
// libs/svpp_frontend/src/ip_protect_crypto.hpp — Internal IEEE 1735 Crypto Helpers
// =============================================================================

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"

namespace svpp::frontend::detail {

[[nodiscard]] std::array<uint8_t, 16> DeriveAes128Key(const std::vector<uint8_t>& raw) noexcept;

[[nodiscard]] std::vector<uint8_t> Aes128CbcEncrypt(std::string_view plain,
                                                    const std::vector<uint8_t>& key_raw,
                                                    const std::array<uint8_t, 16>& iv);

[[nodiscard]] Result<std::string> Aes128CbcDecrypt(const std::vector<uint8_t>& cipher,
                                                   const std::vector<uint8_t>& key_raw);

[[nodiscard]] std::string Base64Encode(const std::vector<uint8_t>& bytes, size_t line_len = 76u);

[[nodiscard]] Result<std::vector<uint8_t>> Base64Decode(std::string_view input);

}  // namespace svpp::frontend::detail

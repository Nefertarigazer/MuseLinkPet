#pragma once
#include "muselink/common/status.h"
#include <string_view>

namespace muselink {
std::string Sha256Hex(std::string_view data);
std::string HmacSha256Raw(std::string_view key, std::string_view domain, std::string_view text);
std::string HmacSha256Base64(std::string_view key, std::string_view domain, std::string_view text);
std::string Base64Encode(std::string_view raw);
Result<std::string> Base64DecodeStrict(std::string_view b64, std::optional<size_t> expected_bytes={});
bool ConstantTimeEquals(std::string_view a, std::string_view b) noexcept;
Result<std::string> RandomBytes(size_t n);
Result<std::string> RandomHex(size_t num_bytes);
} // namespace muselink

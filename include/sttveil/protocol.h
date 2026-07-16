#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace sttveil {

std::int64_t unixTimeMilliseconds();
std::string makeOpaqueId(std::string_view prefix = {});
bool isValidClientMessageId(std::string_view value);
bool isAllowedMessageKind(std::string_view kind);
bool isValidEncryptedFileUrl(std::string_view value);
std::size_t clampPageLimit(long requested, std::size_t fallback = 100,
                           std::size_t maximum = 500);
std::int64_t normalizeClientTimestamp(std::int64_t clientTimestamp,
                                      std::int64_t serverNow,
                                      std::int64_t maximumSkewMs = 5 * 60 * 1000);

} // namespace sttveil

#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace sttveil {

bool secureResourcePath(const std::filesystem::path& resourceRoot,
                        std::string_view requestPath,
                        std::string_view requiredPrefix,
                        std::filesystem::path& resolved,
                        std::string* error = nullptr);

std::string redactSecret(std::string_view secret, std::size_t visibleTail = 6);
std::string sanitizeDownloadName(std::string_view name);
bool constantTimeEqual(std::string_view lhs, std::string_view rhs);
std::string sha256Hex(std::string_view bytes);
std::string randomBase64(std::size_t byteCount);
std::string hmacSha256Base64(std::string_view base64Key, std::string_view message);
bool decodeBase64Strict(std::string_view encoded, std::string& decoded,
                        std::size_t maxDecodedBytes = 1024 * 1024);
bool isBase64DecodedSize(std::string_view encoded, std::size_t expectedBytes);
bool isBase64DecodedSizeRange(std::string_view encoded, std::size_t minBytes,
                              std::size_t maxBytes);
bool isValidP256SpkiBase64(std::string_view encoded);

} // namespace sttveil

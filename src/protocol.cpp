#include "sttveil/protocol.h"

#include <array>
#include <chrono>
#include <iomanip>
#include <openssl/rand.h>
#include <sstream>

namespace sttveil {

std::int64_t unixTimeMilliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string makeOpaqueId(std::string_view prefix) {
    std::array<unsigned char, 16> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        const auto fallback = static_cast<std::uint64_t>(unixTimeMilliseconds());
        for (std::size_t i = 0; i < sizeof(fallback); ++i) {
            bytes[i] = static_cast<unsigned char>((fallback >> (i * 8)) & 0xffU);
        }
    }
    std::ostringstream stream;
    stream << prefix;
    stream << std::hex << std::setfill('0');
    for (const auto byte : bytes) stream << std::setw(2) << static_cast<unsigned int>(byte);
    return stream.str();
}

bool isValidClientMessageId(std::string_view value) {
    if (value.size() < 8 || value.size() > 96) return false;
    for (const char c : value) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!ok) return false;
    }
    return true;
}

bool isAllowedMessageKind(std::string_view kind) {
    return kind == "text" || kind == "image" || kind == "file";
}

bool isValidEncryptedFileUrl(std::string_view value) {
    constexpr std::string_view prefix = "/resources/files/";
    if (value.size() <= prefix.size() || value.size() > prefix.size() + 220 ||
        value.substr(0, prefix.size()) != prefix) return false;
    const auto name = value.substr(prefix.size());
    if (name == "." || name == ".." || name.find("..") != std::string_view::npos) return false;
    for (const char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                        c == '.' || c == '+' || c == '=';
        if (!ok) return false;
    }
    return true;
}

std::size_t clampPageLimit(long requested, std::size_t fallback, std::size_t maximum) {
    if (requested <= 0) return fallback;
    const auto value = static_cast<std::size_t>(requested);
    return value > maximum ? maximum : value;
}

std::int64_t normalizeClientTimestamp(std::int64_t clientTimestamp,
                                      std::int64_t serverNow,
                                      std::int64_t maximumSkewMs) {
    if (clientTimestamp <= 0) return serverNow;
    const auto delta = clientTimestamp > serverNow ? clientTimestamp - serverNow
                                                    : serverNow - clientTimestamp;
    return delta > maximumSkewMs ? serverNow : clientTimestamp;
}

} // namespace sttveil

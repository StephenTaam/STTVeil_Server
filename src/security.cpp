#include "sttveil/security.h"

#include <algorithm>
#include <cctype>
#include <system_error>
#include <iomanip>
#include <openssl/evp.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <openssl/hmac.h>
#include <openssl/x509.h>
#include <openssl/ec.h>
#include <openssl/objects.h>
#include <sstream>
#include <vector>

namespace sttveil {
namespace {

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool percentDecode(std::string_view input, std::string& output) {
    output.clear();
    output.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] != '%') {
            output.push_back(input[i]);
            continue;
        }
        if (i + 2 >= input.size()) return false;
        const int high = hexValue(input[i + 1]);
        const int low = hexValue(input[i + 2]);
        if (high < 0 || low < 0) return false;
        const char decoded = static_cast<char>((high << 4) | low);
        if (decoded == '\0') return false;
        output.push_back(decoded);
        i += 2;
    }
    return true;
}

bool pathStartsWith(const std::filesystem::path& candidate,
                    const std::filesystem::path& root) {
    auto candidateIt = candidate.begin();
    auto rootIt = root.begin();
    for (; rootIt != root.end(); ++rootIt, ++candidateIt) {
        if (candidateIt == candidate.end() || *candidateIt != *rootIt) return false;
    }
    return true;
}

} // namespace

bool secureResourcePath(const std::filesystem::path& resourceRoot,
                        std::string_view requestPath,
                        std::string_view requiredPrefix,
                        std::filesystem::path& resolved,
                        std::string* error) {
    auto fail = [&](const char* message) {
        if (error) *error = message;
        return false;
    };

    if (requestPath.size() < requiredPrefix.size() ||
        requestPath.substr(0, requiredPrefix.size()) != requiredPrefix) {
        return fail("path prefix mismatch");
    }

    std::string decoded;
    if (!percentDecode(requestPath, decoded)) return fail("invalid percent encoding");
    if (decoded.find('\\') != std::string::npos || decoded.find('\0') != std::string::npos) {
        return fail("invalid path character");
    }

    const std::string relativeText = decoded.front() == '/' ? decoded.substr(1) : decoded;
    const std::filesystem::path relative(relativeText);
    if (relative.is_absolute()) return fail("absolute path rejected");
    for (const auto& part : relative) {
        if (part == "..") return fail("parent traversal rejected");
    }

    std::error_code ec;
    const auto canonicalRoot = std::filesystem::weakly_canonical(resourceRoot, ec);
    if (ec) return fail("resource root cannot be canonicalized");
    const auto canonicalCandidate = std::filesystem::weakly_canonical(canonicalRoot / relative, ec);
    if (ec) return fail("resource path cannot be canonicalized");
    if (!pathStartsWith(canonicalCandidate, canonicalRoot)) return fail("path escaped resource root");

    resolved = canonicalCandidate;
    return true;
}

std::string redactSecret(std::string_view secret, std::size_t visibleTail) {
    if (secret.empty()) return "<empty>";
    if (secret.size() <= visibleTail) return "***";
    return "***" + std::string(secret.substr(secret.size() - visibleTail));
}

std::string sanitizeDownloadName(std::string_view name) {
    std::string result;
    result.reserve(std::min<std::size_t>(name.size(), 255));
    for (char c : name) {
        if (result.size() >= 255) break;
        const unsigned char uc = static_cast<unsigned char>(c);
        if (c == '/' || c == '\\' || c == '\0' || uc < 0x20 || uc == 0x7f) continue;
        result.push_back(c);
    }
    if (result.empty() || result == "." || result == "..") result = "download.bin";
    return result;
}

std::string sha256Hex(std::string_view bytes) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digestLength = 0;
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    if (!context) return {};
    const bool ok = EVP_DigestInit_ex(context, EVP_sha256(), nullptr) == 1 &&
                    EVP_DigestUpdate(context, bytes.data(), bytes.size()) == 1 &&
                    EVP_DigestFinal_ex(context, digest, &digestLength) == 1;
    EVP_MD_CTX_free(context);
    if (!ok) return {};
    std::ostringstream output;
    output << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < digestLength; ++i)
        output << std::setw(2) << static_cast<unsigned int>(digest[i]);
    return output.str();
}

std::string randomBase64(std::size_t byteCount) {
    if (byteCount == 0 || byteCount > 1024) return {};
    std::vector<unsigned char> bytes(byteCount);
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) return {};
    std::string encoded(4 * ((byteCount + 2) / 3), '\0');
    const int written = EVP_EncodeBlock(
        reinterpret_cast<unsigned char*>(encoded.data()),
        bytes.data(), static_cast<int>(bytes.size()));
    if (written <= 0) return {};
    encoded.resize(static_cast<std::size_t>(written));
    return encoded;
}

std::string hmacSha256Base64(std::string_view base64Key, std::string_view message) {
    if (base64Key.empty() || base64Key.size() > 4096) return {};
    std::vector<unsigned char> key(3 * ((base64Key.size() + 3) / 4));
    const int decoded = EVP_DecodeBlock(
        key.data(),
        reinterpret_cast<const unsigned char*>(base64Key.data()),
        static_cast<int>(base64Key.size()));
    if (decoded < 0) return {};
    std::size_t keySize = static_cast<std::size_t>(decoded);
    if (!base64Key.empty() && base64Key.back() == '=') --keySize;
    if (base64Key.size() > 1 && base64Key[base64Key.size() - 2] == '=') --keySize;
    key.resize(keySize);
    if (key.empty()) return {};

    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digestLength = 0;
    if (!HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
              reinterpret_cast<const unsigned char*>(message.data()), message.size(),
              digest, &digestLength)) {
        OPENSSL_cleanse(key.data(), key.size());
        return {};
    }
    std::string encoded(4 * ((digestLength + 2) / 3), '\0');
    const int written = EVP_EncodeBlock(
        reinterpret_cast<unsigned char*>(encoded.data()), digest,
        static_cast<int>(digestLength));
    OPENSSL_cleanse(key.data(), key.size());
    OPENSSL_cleanse(digest, sizeof(digest));
    if (written <= 0) return {};
    encoded.resize(static_cast<std::size_t>(written));
    return encoded;
}


bool decodeBase64Strict(std::string_view encoded, std::string& decoded,
                        std::size_t maxDecodedBytes) {
    decoded.clear();
    if (encoded.empty() || encoded.size() % 4 != 0) return false;
    if (encoded.size() > 4 * ((maxDecodedBytes + 2) / 3)) return false;

    std::size_t padding = 0;
    if (!encoded.empty() && encoded.back() == '=') ++padding;
    if (encoded.size() > 1 && encoded[encoded.size() - 2] == '=') ++padding;
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(encoded[i]);
        const bool dataChar = std::isalnum(c) || c == '+' || c == '/';
        const bool paddingChar = c == '=' && i >= encoded.size() - padding;
        if (!dataChar && !paddingChar) return false;
    }

    std::vector<unsigned char> buffer(3 * (encoded.size() / 4));
    const int count = EVP_DecodeBlock(
        buffer.data(), reinterpret_cast<const unsigned char*>(encoded.data()),
        static_cast<int>(encoded.size()));
    if (count < 0 || static_cast<std::size_t>(count) < padding) return false;
    const std::size_t decodedSize = static_cast<std::size_t>(count) - padding;
    if (decodedSize > maxDecodedBytes) return false;

    std::string canonical(4 * ((decodedSize + 2) / 3), '\0');
    const int written = EVP_EncodeBlock(
        reinterpret_cast<unsigned char*>(canonical.data()), buffer.data(),
        static_cast<int>(decodedSize));
    if (written <= 0) return false;
    canonical.resize(static_cast<std::size_t>(written));
    if (!constantTimeEqual(canonical, encoded)) return false;

    decoded.assign(reinterpret_cast<const char*>(buffer.data()), decodedSize);
    OPENSSL_cleanse(buffer.data(), buffer.size());
    return true;
}

bool isBase64DecodedSize(std::string_view encoded, std::size_t expectedBytes) {
    std::string decoded;
    const bool ok = decodeBase64Strict(encoded, decoded, expectedBytes) &&
                    decoded.size() == expectedBytes;
    if (!decoded.empty()) OPENSSL_cleanse(decoded.data(), decoded.size());
    return ok;
}

bool isBase64DecodedSizeRange(std::string_view encoded, std::size_t minBytes,
                              std::size_t maxBytes) {
    if (minBytes > maxBytes) return false;
    std::string decoded;
    const bool ok = decodeBase64Strict(encoded, decoded, maxBytes) &&
                    decoded.size() >= minBytes && decoded.size() <= maxBytes;
    if (!decoded.empty()) OPENSSL_cleanse(decoded.data(), decoded.size());
    return ok;
}

bool isValidP256SpkiBase64(std::string_view encoded) {
    std::string der;
    if (!decodeBase64Strict(encoded, der, 1024)) return false;
    const unsigned char* cursor = reinterpret_cast<const unsigned char*>(der.data());
    const unsigned char* const end = cursor + der.size();
    EVP_PKEY* key = d2i_PUBKEY(nullptr, &cursor, static_cast<long>(der.size()));
    bool ok = key != nullptr && cursor == end && EVP_PKEY_base_id(key) == EVP_PKEY_EC;
    if (ok) {
        EC_KEY* ec = EVP_PKEY_get1_EC_KEY(key);
        if (!ec) {
            ok = false;
        } else {
            const EC_GROUP* group = EC_KEY_get0_group(ec);
            const EC_POINT* point = EC_KEY_get0_public_key(ec);
            ok = group && point &&
                 EC_GROUP_get_curve_name(group) == NID_X9_62_prime256v1 &&
                 EC_POINT_is_at_infinity(group, point) == 0 &&
                 EC_KEY_check_key(ec) == 1;
            EC_KEY_free(ec);
        }
    }
    EVP_PKEY_free(key);
    if (!der.empty()) OPENSSL_cleanse(der.data(), der.size());
    return ok;
}

bool constantTimeEqual(std::string_view lhs, std::string_view rhs) {
    const std::size_t maxSize = std::max(lhs.size(), rhs.size());
    unsigned char difference = static_cast<unsigned char>(lhs.size() ^ rhs.size());
    for (std::size_t i = 0; i < maxSize; ++i) {
        const unsigned char a = i < lhs.size() ? static_cast<unsigned char>(lhs[i]) : 0;
        const unsigned char b = i < rhs.size() ? static_cast<unsigned char>(rhs[i]) : 0;
        difference |= static_cast<unsigned char>(a ^ b);
    }
    return difference == 0;
}

} // namespace sttveil

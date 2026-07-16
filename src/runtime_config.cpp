#include "sttveil/runtime_config.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <string>
#include <unordered_map>

namespace sttveil {
namespace {

std::string trimCopy(const std::string& s) {
    std::size_t left = 0;
    std::size_t right = s.size();
    while (left < right && std::isspace(static_cast<unsigned char>(s[left]))) ++left;
    while (right > left && std::isspace(static_cast<unsigned char>(s[right - 1]))) --right;
    return s.substr(left, right - left);
}

bool parseBool(const std::string& value, bool fallback) {
    std::string normalized = trimCopy(value);
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (normalized == "1" || normalized == "true" || normalized == "yes" || normalized == "on") return true;
    if (normalized == "0" || normalized == "false" || normalized == "no" || normalized == "off") return false;
    return fallback;
}

int parseInt(const std::string& value, int fallback) {
    try { return std::stoi(trimCopy(value)); } catch (...) { return fallback; }
}

unsigned long long parseUnsignedLongLong(const std::string& value,
                                         unsigned long long fallback) {
    try { return std::stoull(trimCopy(value)); } catch (...) { return fallback; }
}

std::size_t parseSize(const std::string& value, std::size_t fallback) {
    try { return static_cast<std::size_t>(std::stoull(trimCopy(value))); }
    catch (...) { return fallback; }
}

bool loadKeyValues(const std::string& path,
                   std::unordered_map<std::string, std::string>& values) {
    std::ifstream input(path);
    if (!input.is_open()) return false;

    std::string line;
    while (std::getline(input, line)) {
        const std::string trimmed = trimCopy(line);
        if (trimmed.empty() || trimmed.front() == '#' || trimmed.front() == ';') continue;
        const auto separator = trimmed.find('=');
        if (separator == std::string::npos) continue;
        const std::string key = trimCopy(trimmed.substr(0, separator));
        const std::string value = trimCopy(trimmed.substr(separator + 1));
        if (!key.empty()) values[key] = value;
    }
    return true;
}

template <typename F>
void setIfPresent(const std::unordered_map<std::string, std::string>& values,
                  const char* key,
                  F&& setter) {
    const auto it = values.find(key);
    if (it != values.end()) setter(it->second);
}

} // namespace

ConfigLoadResult loadRuntimeConfig(const std::string& databasePath,
                                   const std::string& servicePath) {
    ConfigLoadResult result;
    std::unordered_map<std::string, std::string> databaseValues;
    std::unordered_map<std::string, std::string> serviceValues;
    result.databaseFileLoaded = loadKeyValues(databasePath, databaseValues);
    result.serviceFileLoaded = loadKeyValues(servicePath, serviceValues);

    auto& db = result.config.db;
    setIfPresent(databaseValues, "db.host", [&](const auto& v) { db.host = v; });
    setIfPresent(databaseValues, "db.port", [&](const auto& v) { db.port = parseInt(v, db.port); });
    setIfPresent(databaseValues, "db.database", [&](const auto& v) { db.database = v; });
    setIfPresent(databaseValues, "db.user", [&](const auto& v) { db.user = v; });
    setIfPresent(databaseValues, "db.password", [&](const auto& v) { db.password = v; });
    setIfPresent(databaseValues, "db.charset", [&](const auto& v) { db.charset = v; });
    setIfPresent(databaseValues, "db.pool_max_connections", [&](const auto& v) { db.pool_max_connections = parseInt(v, db.pool_max_connections); });
    setIfPresent(databaseValues, "db.pool_acquire_timeout_ms", [&](const auto& v) { db.pool_acquire_timeout_ms = parseInt(v, db.pool_acquire_timeout_ms); });
    db.pool_max_connections = std::clamp(db.pool_max_connections, 1, 256);
    db.pool_acquire_timeout_ms = std::clamp(db.pool_acquire_timeout_ms, 100, 30000);

    auto& auth = result.config.auth;
    setIfPresent(serviceValues, "auth.token_ttl_seconds", [&](const auto& v) { auth.token_ttl_seconds = parseInt(v, static_cast<int>(auth.token_ttl_seconds)); });
    setIfPresent(serviceValues, "auth.resume_grace_seconds", [&](const auto& v) { auth.resume_grace_seconds = parseInt(v, static_cast<int>(auth.resume_grace_seconds)); });
    setIfPresent(serviceValues, "auth.max_devices_per_user", [&](const auto& v) { auth.max_devices_per_user = parseInt(v, auth.max_devices_per_user); });
    setIfPresent(serviceValues, "auth.rotate_token_on_resume", [&](const auto& v) { auth.rotate_token_on_resume = parseBool(v, auth.rotate_token_on_resume); });
    setIfPresent(serviceValues, "auth.security_event_retention_days", [&](const auto& v) { auth.security_event_retention_days = parseInt(v, auth.security_event_retention_days); });
    setIfPresent(serviceValues, "auth.revoked_device_retention_days", [&](const auto& v) { auth.revoked_device_retention_days = parseInt(v, auth.revoked_device_retention_days); });
    setIfPresent(serviceValues, "auth.invitation_retention_days", [&](const auto& v) { auth.invitation_retention_days = parseInt(v, auth.invitation_retention_days); });
    auth.token_ttl_seconds = std::clamp<long>(auth.token_ttl_seconds, 300, 30L * 24L * 60L * 60L);
    auth.resume_grace_seconds = std::clamp<long>(auth.resume_grace_seconds, 30, 60L * 60L);
    auth.max_devices_per_user = std::clamp(auth.max_devices_per_user, 1, 64);
    auth.security_event_retention_days = std::clamp(auth.security_event_retention_days, 7, 3650);
    auth.revoked_device_retention_days = std::clamp(auth.revoked_device_retention_days, 1, 3650);
    auth.invitation_retention_days = std::clamp(auth.invitation_retention_days, 1, 365);

    auto& http = result.config.http;
    setIfPresent(serviceValues, "http.max_fd", [&](const auto& v) { http.maxFD = parseUnsignedLongLong(v, http.maxFD); });
    setIfPresent(serviceValues, "http.buffer_size_kb", [&](const auto& v) { http.buffer_size_kb = parseInt(v, http.buffer_size_kb); });
    setIfPresent(serviceValues, "http.finish_queue_cap", [&](const auto& v) { http.finishQueue_cap = parseSize(v, http.finishQueue_cap); });
    setIfPresent(serviceValues, "http.security_open", [&](const auto& v) { http.security_open = parseBool(v, http.security_open); });
    setIfPresent(serviceValues, "http.connection_num_limit", [&](const auto& v) { http.connectionNumLimit = parseInt(v, http.connectionNumLimit); });
    setIfPresent(serviceValues, "http.connection_secs", [&](const auto& v) { http.connectionSecs = parseInt(v, http.connectionSecs); });
    setIfPresent(serviceValues, "http.connection_times", [&](const auto& v) { http.connectionTimes = parseInt(v, http.connectionTimes); });
    setIfPresent(serviceValues, "http.request_secs", [&](const auto& v) { http.requestSecs = parseInt(v, http.requestSecs); });
    setIfPresent(serviceValues, "http.request_times", [&](const auto& v) { http.requestTimes = parseInt(v, http.requestTimes); });
    setIfPresent(serviceValues, "http.check_frequency", [&](const auto& v) { http.checkFrequency = parseInt(v, http.checkFrequency); });
    setIfPresent(serviceValues, "http.connection_timeout", [&](const auto& v) { http.connectionTimeout = parseInt(v, http.connectionTimeout); });
    setIfPresent(serviceValues, "http.listen_port", [&](const auto& v) { http.listen_port = parseInt(v, http.listen_port); });
    setIfPresent(serviceValues, "http.listen_threads", [&](const auto& v) { http.listen_threads = parseInt(v, http.listen_threads); });
    setIfPresent(serviceValues, "http.cors_allow_origin", [&](const auto& v) { http.cors_allow_origin = trimCopy(v); });
    setIfPresent(serviceValues, "http.tls_cert", [&](const auto& v) { http.tls_cert = v; });
    setIfPresent(serviceValues, "http.tls_key", [&](const auto& v) { http.tls_key = v; });
    setIfPresent(serviceValues, "http.tls_password", [&](const auto& v) { http.tls_pwd = v; });
    setIfPresent(serviceValues, "http.tls_ca", [&](const auto& v) { http.tls_ca = v; });
    setIfPresent(serviceValues, "http.max_upload_bytes", [&](const auto& v) { http.max_upload_bytes = parseSize(v, http.max_upload_bytes); });
    setIfPresent(serviceValues, "http.max_avatar_bytes", [&](const auto& v) { http.max_avatar_bytes = parseSize(v, http.max_avatar_bytes); });
    setIfPresent(serviceValues, "http.max_active_uploads_per_user", [&](const auto& v) { http.max_active_uploads_per_user = parseSize(v, http.max_active_uploads_per_user); });
    setIfPresent(serviceValues, "http.max_storage_bytes_per_user", [&](const auto& v) { http.max_storage_bytes_per_user = parseSize(v, http.max_storage_bytes_per_user); });
    setIfPresent(serviceValues, "http.max_files_per_user", [&](const auto& v) { http.max_files_per_user = parseSize(v, http.max_files_per_user); });
    http.maxFD = std::clamp<unsigned long long>(http.maxFD, 128, 1000000);
    http.buffer_size_kb = std::clamp(http.buffer_size_kb, 64, 64 * 1024);
    http.finishQueue_cap = std::clamp<std::size_t>(http.finishQueue_cap, 128, 1000000);
    http.connectionNumLimit = std::clamp(http.connectionNumLimit, 1, 10000);
    http.connectionSecs = std::clamp(http.connectionSecs, 1, 3600);
    http.connectionTimes = std::clamp(http.connectionTimes, 1, 100000);
    http.requestSecs = std::clamp(http.requestSecs, 1, 3600);
    http.requestTimes = std::clamp(http.requestTimes, 1, 100000);
    http.checkFrequency = std::clamp(http.checkFrequency, 1, 3600);
    http.connectionTimeout = std::clamp(http.connectionTimeout, 5, 24 * 60 * 60);
    http.listen_port = std::clamp(http.listen_port, 1, 65535);
    http.listen_threads = std::clamp(http.listen_threads, 1, 128);
    http.max_upload_bytes = std::clamp<std::size_t>(http.max_upload_bytes, 1024, 2ULL * 1024ULL * 1024ULL * 1024ULL);
    http.max_avatar_bytes = std::clamp<std::size_t>(http.max_avatar_bytes, 1024, 32ULL * 1024ULL * 1024ULL);
    http.max_active_uploads_per_user = std::clamp<std::size_t>(http.max_active_uploads_per_user, 1, 64);
    http.max_storage_bytes_per_user = std::clamp<std::size_t>(
        http.max_storage_bytes_per_user, http.max_upload_bytes, 16ULL * 1024ULL * 1024ULL * 1024ULL);
    http.max_files_per_user = std::clamp<std::size_t>(http.max_files_per_user, 1, 100000);

    auto& ws = result.config.ws;
    setIfPresent(serviceValues, "ws.max_fd", [&](const auto& v) { ws.maxFD = parseUnsignedLongLong(v, ws.maxFD); });
    setIfPresent(serviceValues, "ws.buffer_size_kb", [&](const auto& v) { ws.buffer_size_kb = parseInt(v, ws.buffer_size_kb); });
    setIfPresent(serviceValues, "ws.finish_queue_cap", [&](const auto& v) { ws.finishQueue_cap = parseSize(v, ws.finishQueue_cap); });
    setIfPresent(serviceValues, "ws.security_open", [&](const auto& v) { ws.security_open = parseBool(v, ws.security_open); });
    setIfPresent(serviceValues, "ws.connection_num_limit", [&](const auto& v) { ws.connectionNumLimit = parseInt(v, ws.connectionNumLimit); });
    setIfPresent(serviceValues, "ws.connection_secs", [&](const auto& v) { ws.connectionSecs = parseInt(v, ws.connectionSecs); });
    setIfPresent(serviceValues, "ws.connection_times", [&](const auto& v) { ws.connectionTimes = parseInt(v, ws.connectionTimes); });
    setIfPresent(serviceValues, "ws.request_secs", [&](const auto& v) { ws.requestSecs = parseInt(v, ws.requestSecs); });
    setIfPresent(serviceValues, "ws.request_times", [&](const auto& v) { ws.requestTimes = parseInt(v, ws.requestTimes); });
    setIfPresent(serviceValues, "ws.check_frequency", [&](const auto& v) { ws.checkFrequency = parseInt(v, ws.checkFrequency); });
    setIfPresent(serviceValues, "ws.connection_timeout", [&](const auto& v) { ws.connectionTimeout = parseInt(v, ws.connectionTimeout); });
    setIfPresent(serviceValues, "ws.listen_port", [&](const auto& v) { ws.listen_port = parseInt(v, ws.listen_port); });
    setIfPresent(serviceValues, "ws.listen_threads", [&](const auto& v) { ws.listen_threads = parseInt(v, ws.listen_threads); });
    setIfPresent(serviceValues, "ws.tls_cert", [&](const auto& v) { ws.tls_cert = v; });
    setIfPresent(serviceValues, "ws.tls_key", [&](const auto& v) { ws.tls_key = v; });
    setIfPresent(serviceValues, "ws.tls_password", [&](const auto& v) { ws.tls_pwd = v; });
    setIfPresent(serviceValues, "ws.tls_ca", [&](const auto& v) { ws.tls_ca = v; });
    ws.maxFD = std::clamp<unsigned long long>(ws.maxFD, 128, 1000000);
    ws.buffer_size_kb = std::clamp(ws.buffer_size_kb, 16, 64 * 1024);
    ws.finishQueue_cap = std::clamp<std::size_t>(ws.finishQueue_cap, 128, 1000000);
    ws.connectionNumLimit = std::clamp(ws.connectionNumLimit, 1, 10000);
    ws.connectionSecs = std::clamp(ws.connectionSecs, 1, 3600);
    ws.connectionTimes = std::clamp(ws.connectionTimes, 1, 100000);
    ws.requestSecs = std::clamp(ws.requestSecs, 1, 3600);
    ws.requestTimes = std::clamp(ws.requestTimes, 1, 100000);
    ws.checkFrequency = std::clamp(ws.checkFrequency, 1, 3600);
    ws.connectionTimeout = std::clamp(ws.connectionTimeout, 5, 24 * 60 * 60);
    ws.listen_port = std::clamp(ws.listen_port, 1, 65535);
    ws.listen_threads = std::clamp(ws.listen_threads, 1, 128);

    if (db.host.empty() || db.database.empty() || db.user.empty()) {
        result.error = "database host/database/user must not be empty";
    } else if (http.cors_allow_origin.empty()) {
        result.error = "http.cors_allow_origin must not be empty";
    }
    return result;
}

} // namespace sttveil

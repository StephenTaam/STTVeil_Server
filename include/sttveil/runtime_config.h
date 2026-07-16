#pragma once

#include <cstddef>
#include <string>

namespace sttveil {

struct DBConfig {
    std::string host = "127.0.0.1";
    int port = 3306;
    std::string database = "im_db";
    std::string user = "im";
    std::string password;
    std::string charset = "utf8mb4";
    int pool_max_connections = 16;
    int pool_acquire_timeout_ms = 2000;
};

struct HttpRuntimeConfig {
    unsigned long long maxFD = 100000;
    int buffer_size_kb = 1024 * 5;
    std::size_t finishQueue_cap = 65536;
    bool security_open = true;
    int connectionNumLimit = 10;
    int connectionSecs = 1;
    int connectionTimes = 3;
    int requestSecs = 1;
    int requestTimes = 20;
    int checkFrequency = 30;
    int connectionTimeout = 30;
    int listen_port = 8080;
    int listen_threads = 2;
    std::string cors_allow_origin = "https://sttveil.pages.dev";
    std::string tls_cert;
    std::string tls_key;
    std::string tls_pwd;
    std::string tls_ca;
    std::size_t max_upload_bytes = 32ULL * 1024ULL * 1024ULL;
    std::size_t max_avatar_bytes = 2ULL * 1024ULL * 1024ULL;
    std::size_t max_active_uploads_per_user = 8;
    std::size_t max_storage_bytes_per_user = 512ULL * 1024ULL * 1024ULL;
    std::size_t max_files_per_user = 1000;
};

struct WsRuntimeConfig {
    unsigned long long maxFD = 50000;
    int buffer_size_kb = 256;
    std::size_t finishQueue_cap = 65536;
    bool security_open = true;
    int connectionNumLimit = 20;
    int connectionSecs = 5;
    int connectionTimes = 30;
    int requestSecs = 1;
    int requestTimes = 10;
    int checkFrequency = 60;
    int connectionTimeout = 60 * 10;
    int listen_port = 5050;
    int listen_threads = 2;
    std::string tls_cert;
    std::string tls_key;
    std::string tls_pwd;
    std::string tls_ca;
};

struct AuthRuntimeConfig {
    long token_ttl_seconds = 24 * 60 * 60;
    long resume_grace_seconds = 10 * 60;
    int max_devices_per_user = 8;
    bool rotate_token_on_resume = true;
    int security_event_retention_days = 90;
    int revoked_device_retention_days = 30;
    int invitation_retention_days = 30;
};

struct RuntimeConfig {
    DBConfig db;
    AuthRuntimeConfig auth;
    HttpRuntimeConfig http;
    WsRuntimeConfig ws;
};

struct ConfigLoadResult {
    RuntimeConfig config;
    bool databaseFileLoaded = false;
    bool serviceFileLoaded = false;
    std::string error;
};

ConfigLoadResult loadRuntimeConfig(const std::string& databasePath,
                                   const std::string& servicePath);

} // namespace sttveil

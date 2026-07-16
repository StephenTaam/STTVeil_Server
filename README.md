# STTVeil Server 0.9.0

C++17 encrypted-chat backend pinned to STTNet 0.7.0. Version 0.9.0 adds device/session management, one-time HMAC login proofs, purpose-bound reauthentication, complete group administration, exact encrypted-file grants, security auditing, and least-privilege database startup.

## Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DSTTVEIL_BUILD_TESTS=ON -DSTTVEIL_BUILD_STTNET_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Dependencies: CMake 3.16+, C++17, OpenSSL 1.1.1+, Boost 1.75+, MariaDB Connector/C, MariaDB 10.2+ or MySQL 5.7+.

## Database

Fresh install:

```bash
mysql -u root -p < migrations/000_full_schema_v0.9.0.sql
```

Upgrade from 0.8.x:

```bash
mysql -u root -p < migrations/002_upgrade_to_v0.9.0.sql
```

Run migrations with an administrative account. The runtime account needs only `SELECT, INSERT, UPDATE, DELETE` on the application database. Startup verifies schema and never performs DDL.

See `MIGRATION_GUIDE.zh-CN.md`, `STTVeil_Release_Notes_v0.9.0.zh-CN.md`, and `STTVeil_Security_Architecture_v0.9.0.zh-CN.md` for the complete details.

## Security boundary

The current E2EE protocol uses P-256 ECDH, HKDF-SHA256 and AES-256-GCM with contextual AAD. It is not Signal Double Ratchet or MLS, does not provide per-message forward secrecy, and a compromised web-client origin can still serve malicious JavaScript. High-risk deployments require an independently signed client and an externally audited mature messaging protocol.

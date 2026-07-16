# STTVeil Server 0.9.0

STTVeil 的 C++17 加密聊天服务端，固定使用 STTNet 0.7.0。0.9.0 是一次安全架构和产品完整性升级，重点覆盖设备会话、一次性登录证明、敏感操作重认证、群组权限、精确文件授权、数据库最小权限和安全审计。

## 主要能力

- 注册与一次性 HMAC-SHA256 登录证明，挑战绑定用户名、设备 ID 和随机数。
- 修改密码与永久注销使用单次、限时、用途绑定的重认证证明。
- 多设备登记、设备列表、单设备撤销、撤销其他设备和恢复 Token 轮换。
- 好友申请、接受、拒绝、删除、拉黑与解除拉黑。
- 私聊和群聊可靠消息：幂等 ID、服务端时间戳、历史游标和持久化已读。
- 真正的群邀请接受/拒绝、群主转让、解散、管理员、公告和禁言。
- 端到端加密回复/引用；引用摘要仍在密文内。
- 加密分片上传、块哈希、重试、配额、空间统计和主动删除。
- 文件下载使用精确授权表，不再依赖“知道 URL”或模糊搜索消息 JSON。
- 安全事件、设备活动、群管理和文件操作审计。
- `/healthz` 和实际检查数据库的 `/readyz`。
- 启动只验证数据库结构，不执行运行时 DDL。

完整清单见 `STTVeil_Release_Notes_v0.9.0.zh-CN.md`，安全边界见 `STTVeil_Security_Architecture_v0.9.0.zh-CN.md`。

## 目录

```text
include/sttveil/       配置、协议、安全、状态和上传模块头文件
src/                   核心模块实现
third_party/STTNet/    固定 STTNet 0.7.0
third_party/jsoncpp/   项目使用的 JsonCpp 兼容层
migrations/            全量建库及版本升级 SQL
config/*.example.conf  无秘密配置模板
tests/                 单元、静态安全与 STTNet 回归测试
server.cpp             HTTP/WS 业务路由
```

`server.cpp` 仍然较大，这是当前最明显的工程债务；核心安全、状态、配置、协议和上传能力已经拆出。后续应继续把账户、好友、群组、消息和文件路由分模块，降低增量编译和审计成本。

## 依赖

- CMake 3.16+
- C++17 编译器
- OpenSSL 1.1.1+，推荐 OpenSSL 3
- Boost 1.75+
- MariaDB Connector/C（`pkg-config` 名称为 `libmariadb`）
- MariaDB 10.2+ 或 MySQL 5.7+
- pthread、dl（Linux）

Ubuntu / Debian：

```bash
sudo apt update
sudo apt install -y build-essential cmake pkg-config libssl-dev libboost-all-dev libmariadb-dev
```

CentOS 7 默认 GCC、CMake 和 Boost 通常过旧，需要安装较新工具链后再构建。

## 数据库

全新安装：

```bash
mysql -u root -p < migrations/000_full_schema_v0.9.0.sql
```

0.8.x 升级：

```bash
mysql -u root -p < migrations/002_upgrade_to_v0.9.0.sql
```

最初旧版数据库需要先执行 `001_upgrade_to_v0.8.0.sql`，再执行 `002`。详细步骤见 `MIGRATION_GUIDE.zh-CN.md`。

迁移后运行账号只需要：

```text
SELECT, INSERT, UPDATE, DELETE
```

服务不会自动建表或改字段；结构不完整时会拒绝启动。

## 构建

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DSTTVEIL_BUILD_TESTS=ON \
  -DSTTVEIL_BUILD_STTNET_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

运行：

```bash
cp config/database.example.conf config/database.conf
cp config/service.example.conf config/service.conf
chmod 600 config/database.conf config/service.conf
./build/sttveil_server
```

HTTP 与 WebSocket 都应只通过有效 TLS 对外提供。CORS 必须固定为客户端实际 HTTPS 源，不要使用 `*`。

## 密码学与安全边界

客户端消息协议使用 P-256 ECDH、HKDF-SHA256、AES-256-GCM 和上下文 AAD，并提供 TOFU 安全码核验。服务端验证密钥材料长度和真实 P-256 SPKI 结构。

这仍然不是 Signal Double Ratchet 或 MLS：

- 没有逐消息前向保密和入侵后恢复；
- Web 客户端由服务器下发时，服务器失陷仍可下发恶意 JavaScript；
- 登录协议降低重放风险，但不是 PAKE，数据库 verifier 泄露后仍可能被离线猜测；
- 不能隐藏 IP、通信关系、连接时间或流量大小。

高风险使用应采用独立签名客户端、成熟 Signal/MLS 实现、外部安全审计和设备安全码核验。

## 已验证

- 干净 Release 构建与 11 项测试。
- ASan/UBSan 构建与 11 项测试。
- 客户端 JavaScript 语法、静态安全和 WebCrypto 协议测试。

当前环境没有真实 MariaDB、正式 TLS 证书和多浏览器部署，因此数据库迁移、真实网络、证书和跨设备端到端流程仍需在部署环境验收。

## 许可证

见 `LICENSE`，第三方依赖保留各自许可证。

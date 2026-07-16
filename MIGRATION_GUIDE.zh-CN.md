# STTVeil 0.9.0 升级与部署指南

本指南适用于从原始版本、0.8.x 升级到 0.9.0。0.9.0 **修改了数据库结构**，客户端、服务端和数据库必须配套升级。

## 一、升级前备份

先停止旧服务，避免迁移过程中继续写消息：

```bash
systemctl stop sttveil 2>/dev/null || true
```

备份数据库、配置和加密文件目录：

```bash
mkdir -p /root/sttveil-backup
mysqldump -u root -p \
  --single-transaction \
  --routines \
  --triggers \
  --default-character-set=utf8mb4 \
  im_db > /root/sttveil-backup/im_db_before_v0.9.0_$(date +%F_%H%M%S).sql

cp -a config /root/sttveil-backup/config_before_v0.9.0
cp -a STTChat_Resources /root/sttveil-backup/STTChat_Resources_before_v0.9.0
```

确认备份不是空文件：

```bash
ls -lh /root/sttveil-backup
```

## 二、选择迁移路径

### 1. 全新安装

```bash
mysql -u root -p < migrations/000_full_schema_v0.9.0.sql
```

### 2. 已经是 0.8.0、0.8.1 或 0.8.2

```bash
mysql -u root -p < migrations/002_upgrade_to_v0.9.0.sql
```

`002_upgrade_to_v0.9.0.sql` 可重复执行。它会增加：

- `t_user.display_name`
- `t_device`
- `t_security_event`
- `t_group_invitation`
- `t_file_grant`
- 群公告、管理员角色、禁言截止时间
- 设备、邀请、安全事件和文件授权所需索引

迁移还会从现有私聊和群聊文件消息回填精确文件授权。该回填依赖 MariaDB 10.2+ 或 MySQL 5.7+ 的 JSON 函数。

### 3. 仍然是最初旧数据库，从未执行 0.8.0 迁移

按顺序执行：

```bash
mysql -u root -p < migrations/001_upgrade_to_v0.8.0.sql
mysql -u root -p < migrations/002_upgrade_to_v0.9.0.sql
```

不要跳过 `001`，因为 `002` 会使用 0.8.0 加入的消息 ID、服务端时间戳和可靠消息字段。

### 数据库名称不是 `im_db`

迁移脚本开头默认：

```sql
USE im_db;
```

数据库名称不同，就先复制脚本并把这一行改成实际数据库名，再执行副本。

## 三、验证数据库结构

```bash
mysql -u root -p im_db
```

执行：

```sql
SHOW COLUMNS FROM t_user LIKE 'display_name';
SHOW COLUMNS FROM t_group LIKE 'announcement';
SHOW COLUMNS FROM t_group_member LIKE 'muted_until';
SHOW TABLES LIKE 't_device';
SHOW TABLES LIKE 't_security_event';
SHOW TABLES LIKE 't_group_invitation';
SHOW TABLES LIKE 't_file_grant';
SHOW INDEX FROM t_file_grant WHERE Key_name='uk_t_file_grant_scope';
```

全部能查到才启动 0.9.0。服务端不会再自动执行 `CREATE` 或 `ALTER`；结构缺失时会拒绝启动并在日志中列出缺失项。

## 四、数据库最小权限

迁移必须由管理员账号执行。日常运行账号不再需要 DDL 权限。

```sql
CREATE USER IF NOT EXISTS 'im'@'127.0.0.1'
IDENTIFIED BY '换成强随机密码';

GRANT SELECT, INSERT, UPDATE, DELETE
ON im_db.* TO 'im'@'127.0.0.1';

FLUSH PRIVILEGES;
```

如果旧账号曾被授予 `CREATE`、`ALTER`、`INDEX`，迁移完成并验证启动后可以收回：

```sql
REVOKE CREATE, ALTER, INDEX
ON im_db.* FROM 'im'@'127.0.0.1';
FLUSH PRIVILEGES;
```

服务启动时会只读查询 `information_schema` 验证结构；普通 MySQL/MariaDB 用户通常可以查看自己有权限数据库的元数据。

## 五、配置

```bash
cp config/database.example.conf config/database.conf
cp config/service.example.conf config/service.conf
chmod 600 config/database.conf config/service.conf
```

至少修改：

```ini
db.host=127.0.0.1
db.port=3306
db.database=im_db
db.user=im
db.password=强随机密码

http.cors_allow_origin=https://你的客户端域名
http.tls_cert=/实际路径/http-fullchain.pem
http.tls_key=/实际路径/http-private-key.pem

ws.tls_cert=/实际路径/ws-fullchain.pem
ws.tls_key=/实际路径/ws-private-key.pem
```

建议保持或按服务器容量降低：

```ini
auth.token_ttl_seconds=86400
auth.resume_grace_seconds=600
auth.max_devices_per_user=8
auth.rotate_token_on_resume=true
http.max_active_uploads_per_user=8
http.max_storage_bytes_per_user=536870912
http.max_files_per_user=1000
```

不要把真实密码、私钥和证书打进 ZIP 或 Git 仓库。

## 六、构建与测试

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DSTTVEIL_BUILD_TESTS=ON \
  -DSTTVEIL_BUILD_STTNET_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Sanitizer：

```bash
cmake -S . -B build-asan \
  -DCMAKE_BUILD_TYPE=Debug \
  -DSTTVEIL_ENABLE_SANITIZERS=ON \
  -DSTTVEIL_BUILD_TESTS=ON \
  -DSTTVEIL_BUILD_STTNET_TESTS=ON
cmake --build build-asan --parallel
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
ctest --test-dir build-asan --output-on-failure
```

## 七、同步升级客户端

0.9.0 登录、敏感操作重认证、设备管理、真正群邀请和精确文件授权都与旧客户端不同，因此必须同步替换客户端。

客户端应单独部署在 HTTPS 静态站点，并应用包内 `_headers` 或 Nginx 安全头示例。正式固定部署时，建议把 CSP 的：

```text
connect-src https: wss:
```

收紧为实际 API 与 WSS 域名。

## 八、启动后验收

至少验证：

1. `/healthz` 返回进程健康。
2. `/readyz` 在数据库正常时成功，断开数据库时失败。
3. 注册、登录、断线恢复和恢复后的 Token 轮换。
4. 设备列表、单设备下线和下线其他设备。
5. 修改密码后所有旧设备失效。
6. 私聊、回复引用、历史分页、已读和重复消息幂等。
7. 群邀请接受/拒绝、管理员、公告、禁言、群主转让和解散。
8. 拉黑后不能申请或发消息。
9. 文件上传重试、空间统计、主动删除和鉴权下载。
10. 被踢出群后旧群文件链接不可继续下载。
11. 安全码核验与公钥变化警告。
12. 账号永久删除后设备、邀请、安全事件和文件归属被清理。

## 九、回滚

0.9.0 写入新表后，不建议只替换回旧程序继续使用同一数据库。可靠回滚方式是：

1. 停止 0.9.0。
2. 重建空数据库。
3. 恢复升级前数据库备份。
4. 恢复旧程序、旧客户端、配置和资源目录。

正式环境必须先在数据库副本演练升级与回滚。

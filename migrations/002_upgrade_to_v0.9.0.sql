USE im_db;

-- This migration is intentionally rerunnable. Back up the database before use.
DROP PROCEDURE IF EXISTS sttveil_add_column_if_missing;
DROP PROCEDURE IF EXISTS sttveil_add_index_if_missing;
DELIMITER $$
CREATE PROCEDURE sttveil_add_column_if_missing(
  IN p_table VARCHAR(64), IN p_column VARCHAR(64), IN p_ddl TEXT)
BEGIN
  IF NOT EXISTS (
    SELECT 1 FROM information_schema.COLUMNS
    WHERE TABLE_SCHEMA=DATABASE() AND TABLE_NAME=p_table AND COLUMN_NAME=p_column
  ) THEN
    SET @sttveil_ddl=p_ddl;
    PREPARE sttveil_stmt FROM @sttveil_ddl;
    EXECUTE sttveil_stmt;
    DEALLOCATE PREPARE sttveil_stmt;
  END IF;
END$$
CREATE PROCEDURE sttveil_add_index_if_missing(
  IN p_table VARCHAR(64), IN p_index VARCHAR(64), IN p_ddl TEXT)
BEGIN
  IF NOT EXISTS (
    SELECT 1 FROM information_schema.STATISTICS
    WHERE TABLE_SCHEMA=DATABASE() AND TABLE_NAME=p_table AND INDEX_NAME=p_index
  ) THEN
    SET @sttveil_ddl=p_ddl;
    PREPARE sttveil_stmt FROM @sttveil_ddl;
    EXECUTE sttveil_stmt;
    DEALLOCATE PREPARE sttveil_stmt;
  END IF;
END$$
DELIMITER ;

CALL sttveil_add_column_if_missing('t_user','display_name',
  'ALTER TABLE t_user ADD COLUMN display_name VARCHAR(64) NULL AFTER username');
UPDATE t_user SET display_name=username WHERE display_name IS NULL OR display_name='';

CREATE TABLE IF NOT EXISTS t_device (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  user_id BIGINT UNSIGNED NOT NULL,
  device_id VARCHAR(64) NOT NULL,
  device_name VARCHAR(128) NOT NULL,
  user_agent VARCHAR(255) DEFAULT NULL,
  first_seen_at BIGINT UNSIGNED NOT NULL,
  last_seen_at BIGINT UNSIGNED NOT NULL,
  revoked_at BIGINT UNSIGNED DEFAULT NULL,
  PRIMARY KEY (id),
  UNIQUE KEY uk_t_device_user_device (user_id, device_id),
  KEY idx_t_device_user_last_seen (user_id, last_seen_at)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

CREATE TABLE IF NOT EXISTS t_security_event (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  user_id BIGINT UNSIGNED DEFAULT NULL,
  event_type VARCHAR(64) NOT NULL,
  device_id VARCHAR(64) DEFAULT NULL,
  detail_json TEXT DEFAULT NULL,
  created_at BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY (id),
  KEY idx_t_security_event_user_created (user_id, created_at),
  KEY idx_t_security_event_type_created (event_type, created_at)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

CREATE TABLE IF NOT EXISTS t_group_invitation (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  group_id BIGINT UNSIGNED NOT NULL,
  inviter_id BIGINT UNSIGNED NOT NULL,
  invitee_id BIGINT UNSIGNED NOT NULL,
  status ENUM('pending','accepted','rejected','cancelled','expired') NOT NULL DEFAULT 'pending',
  created_at BIGINT UNSIGNED NOT NULL,
  expires_at BIGINT UNSIGNED NOT NULL,
  responded_at BIGINT UNSIGNED DEFAULT NULL,
  PRIMARY KEY (id),
  KEY idx_t_group_invitation_invitee_status (invitee_id, status, expires_at),
  KEY idx_t_group_invitation_group_status (group_id, status),
  KEY idx_t_group_invitation_inviter (inviter_id, created_at)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;


CREATE TABLE IF NOT EXISTS t_file_grant (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  file_url VARCHAR(255) NOT NULL,
  scope_type ENUM('user','group') NOT NULL,
  scope_id BIGINT UNSIGNED NOT NULL,
  created_by BIGINT UNSIGNED NOT NULL,
  created_at BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY (id),
  UNIQUE KEY uk_t_file_grant_scope (file_url, scope_type, scope_id),
  KEY idx_t_file_grant_scope_lookup (scope_type, scope_id, file_url),
  KEY idx_t_file_grant_creator (created_by, created_at)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

-- Backfill exact grants for existing file messages. New messages are validated by the server
-- before these grants are written, so knowing a URL alone no longer creates access.
INSERT IGNORE INTO t_file_grant(file_url,scope_type,scope_id,created_by,created_at)
SELECT JSON_UNQUOTE(JSON_EXTRACT(payload_json,'$.payload.file_url')),'user',from_id,from_id,
       COALESCE(NULLIF(server_ts,0),ts)
FROM t_message
WHERE JSON_VALID(payload_json)
  AND JSON_UNQUOTE(JSON_EXTRACT(payload_json,'$.payload.file_url')) LIKE '/resources/files/%';
INSERT IGNORE INTO t_file_grant(file_url,scope_type,scope_id,created_by,created_at)
SELECT JSON_UNQUOTE(JSON_EXTRACT(payload_json,'$.payload.file_url')),'user',to_id,from_id,
       COALESCE(NULLIF(server_ts,0),ts)
FROM t_message
WHERE JSON_VALID(payload_json)
  AND JSON_UNQUOTE(JSON_EXTRACT(payload_json,'$.payload.file_url')) LIKE '/resources/files/%';
INSERT IGNORE INTO t_file_grant(file_url,scope_type,scope_id,created_by,created_at)
SELECT JSON_UNQUOTE(JSON_EXTRACT(payload_json,'$.payload.file_url')),'group',group_id,from_id,
       COALESCE(NULLIF(server_ts,0),ts)
FROM t_group_message
WHERE JSON_VALID(payload_json)
  AND JSON_UNQUOTE(JSON_EXTRACT(payload_json,'$.payload.file_url')) LIKE '/resources/files/%';

CALL sttveil_add_column_if_missing('t_group','announcement',
  'ALTER TABLE t_group ADD COLUMN announcement VARCHAR(512) NOT NULL DEFAULT \'\' AFTER key_epoch');
ALTER TABLE t_group_member MODIFY COLUMN role ENUM('owner','admin','member') NOT NULL DEFAULT 'member';
CALL sttveil_add_column_if_missing('t_group_member','muted_until',
  'ALTER TABLE t_group_member ADD COLUMN muted_until BIGINT UNSIGNED NOT NULL DEFAULT 0 AFTER role');

CALL sttveil_add_index_if_missing('t_friend','idx_t_friend_blocked_by_status',
  'CREATE INDEX idx_t_friend_blocked_by_status ON t_friend(blocked_by,status)');
CALL sttveil_add_index_if_missing('t_device','idx_t_device_revoked',
  'CREATE INDEX idx_t_device_revoked ON t_device(revoked_at)');
CALL sttveil_add_index_if_missing('t_security_event','idx_t_security_event_created',
  'CREATE INDEX idx_t_security_event_created ON t_security_event(created_at)');
CALL sttveil_add_index_if_missing('t_group_invitation','idx_t_group_invitation_status_responded',
  'CREATE INDEX idx_t_group_invitation_status_responded ON t_group_invitation(status,responded_at)');

DROP PROCEDURE IF EXISTS sttveil_add_index_if_missing;
DROP PROCEDURE IF EXISTS sttveil_add_column_if_missing;

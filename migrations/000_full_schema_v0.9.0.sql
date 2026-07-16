CREATE DATABASE IF NOT EXISTS im_db CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci;
USE im_db;

CREATE TABLE IF NOT EXISTS t_user (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  username VARCHAR(64) NOT NULL,
  display_name VARCHAR(64) DEFAULT NULL,
  password_kdf VARCHAR(32) NOT NULL,
  password_iterations INT NOT NULL,
  password_salt VARCHAR(64) NOT NULL,
  password_hash VARCHAR(64) NOT NULL,
  pubkey_alg VARCHAR(16) NOT NULL,
  pubkey_curve VARCHAR(16) NOT NULL,
  pubkey_spki TEXT NOT NULL,
  prikey_kdf VARCHAR(32) NOT NULL,
  prikey_iterations INT NOT NULL,
  prikey_salt VARCHAR(64) NOT NULL,
  prikey_cipher VARCHAR(32) NOT NULL,
  prikey_iv VARCHAR(32) NOT NULL,
  prikey_ciphertext MEDIUMTEXT NOT NULL,
  avatar_url VARCHAR(255) DEFAULT '/resources/avatars/default.png',
  PRIMARY KEY (id),
  UNIQUE KEY uk_t_user_username (username)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

CREATE TABLE IF NOT EXISTS t_friend (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  user_id BIGINT UNSIGNED NOT NULL,
  peer_id BIGINT UNSIGNED NOT NULL,
  status ENUM('pending_out','pending_in','accepted','blocked','none') NOT NULL DEFAULT 'none',
  blocked_by BIGINT UNSIGNED DEFAULT NULL,
  created_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (id),
  KEY idx_t_friend_user_id (user_id),
  KEY idx_t_friend_peer_id (peer_id),
  KEY idx_t_friend_blocked_by_status (blocked_by, status),
  UNIQUE KEY uk_t_friend_pair (user_id, peer_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

CREATE TABLE IF NOT EXISTS t_message (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  from_id BIGINT UNSIGNED NOT NULL,
  to_id BIGINT UNSIGNED NOT NULL,
  kind ENUM('text','image','file') DEFAULT 'text',
  iv VARCHAR(64) DEFAULT NULL,
  ciphertext MEDIUMTEXT DEFAULT NULL,
  mime VARCHAR(255) DEFAULT NULL,
  name VARCHAR(255) DEFAULT NULL,
  size BIGINT UNSIGNED DEFAULT NULL,
  file_url VARCHAR(1024) DEFAULT NULL,
  payload_json LONGTEXT DEFAULT NULL,
  message_uid VARCHAR(64) DEFAULT NULL,
  client_msg_id VARCHAR(96) DEFAULT NULL,
  server_ts BIGINT UNSIGNED DEFAULT NULL,
  created_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  ts BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY (id),
  UNIQUE KEY uk_t_message_sender_client (from_id, client_msg_id),
  KEY idx_t_message_from_id (from_id),
  KEY idx_t_message_to_ts (to_id, ts),
  KEY idx_t_message_from_to_ts (from_id, to_id, ts),
  KEY idx_t_message_conversation_server_ts (from_id, to_id, server_ts, id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

CREATE TABLE IF NOT EXISTS t_group (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  name VARCHAR(128) NOT NULL,
  owner_id BIGINT UNSIGNED NOT NULL,
  key_epoch BIGINT UNSIGNED NOT NULL DEFAULT 1,
  announcement VARCHAR(512) NOT NULL DEFAULT '',
  created_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (id),
  KEY idx_t_group_owner_id (owner_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

CREATE TABLE IF NOT EXISTS t_group_member (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  group_id BIGINT UNSIGNED NOT NULL,
  user_id BIGINT UNSIGNED NOT NULL,
  role ENUM('owner','admin','member') NOT NULL DEFAULT 'member',
  muted_until BIGINT UNSIGNED NOT NULL DEFAULT 0,
  created_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (id),
  KEY idx_t_group_member_group_id (group_id),
  KEY idx_t_group_member_user_id (user_id),
  UNIQUE KEY uk_t_group_member_group_user (group_id, user_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

CREATE TABLE IF NOT EXISTS t_group_message (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  group_id BIGINT UNSIGNED NOT NULL,
  from_id BIGINT UNSIGNED NOT NULL,
  payload_json LONGTEXT NOT NULL,
  message_uid VARCHAR(64) DEFAULT NULL,
  client_msg_id VARCHAR(96) DEFAULT NULL,
  server_ts BIGINT UNSIGNED DEFAULT NULL,
  ts BIGINT UNSIGNED NOT NULL,
  created_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (id),
  UNIQUE KEY uk_t_group_message_sender_client (group_id, from_id, client_msg_id),
  KEY idx_t_group_message_group_ts (group_id, ts),
  KEY idx_t_group_message_from_id (from_id),
  KEY idx_t_group_message_server_ts (group_id, server_ts, id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

CREATE TABLE IF NOT EXISTS t_read_receipt (
  user_id BIGINT UNSIGNED NOT NULL,
  peer_id BIGINT UNSIGNED NOT NULL,
  last_read_ts BIGINT UNSIGNED NOT NULL DEFAULT 0,
  updated_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (user_id, peer_id),
  KEY idx_t_read_receipt_peer (peer_id, last_read_ts)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

-- 分片上传的状态镜像表。当前恢复的权威来源是 STTChat_Resources/.upload_state 下的原子 manifest；
-- 这两张表保留给审计、后台清理和后续多实例存储适配。
CREATE TABLE IF NOT EXISTS t_file_upload (
  upload_id VARCHAR(64) NOT NULL,
  user_id BIGINT UNSIGNED NOT NULL,
  total_chunks INT UNSIGNED NOT NULL,
  total_size BIGINT UNSIGNED NOT NULL,
  received_chunks INT UNSIGNED NOT NULL DEFAULT 0,
  received_size BIGINT UNSIGNED NOT NULL DEFAULT 0,
  state ENUM('uploading','complete','aborted') NOT NULL DEFAULT 'uploading',
  created_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  updated_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (upload_id),
  KEY idx_t_file_upload_user_state (user_id, state, updated_at)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

CREATE TABLE IF NOT EXISTS t_file_upload_chunk (
  upload_id VARCHAR(64) NOT NULL,
  chunk_index INT UNSIGNED NOT NULL,
  chunk_size INT UNSIGNED NOT NULL,
  chunk_hash VARCHAR(64) NOT NULL,
  created_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (upload_id, chunk_index)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;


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
  KEY idx_t_device_user_last_seen (user_id, last_seen_at),
  KEY idx_t_device_revoked (revoked_at)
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
  KEY idx_t_security_event_type_created (event_type, created_at),
  KEY idx_t_security_event_created (created_at)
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
  KEY idx_t_group_invitation_inviter (inviter_id, created_at),
  KEY idx_t_group_invitation_status_responded (status, responded_at)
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

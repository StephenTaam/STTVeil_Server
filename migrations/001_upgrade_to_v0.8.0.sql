-- STTVeil 0.8.0 upgrade migration.
-- 运行前请完整备份数据库；本文件只应执行一次。
USE im_db;

ALTER TABLE t_message ADD COLUMN message_uid VARCHAR(64) NULL;
ALTER TABLE t_message ADD COLUMN client_msg_id VARCHAR(96) NULL;
ALTER TABLE t_message ADD COLUMN server_ts BIGINT UNSIGNED NULL;
UPDATE t_message SET server_ts=ts WHERE server_ts IS NULL OR server_ts=0;
CREATE UNIQUE INDEX uk_t_message_sender_client ON t_message(from_id, client_msg_id);
CREATE INDEX idx_t_message_conversation_server_ts ON t_message(from_id, to_id, server_ts, id);

ALTER TABLE t_group_message ADD COLUMN message_uid VARCHAR(64) NULL;
ALTER TABLE t_group_message ADD COLUMN client_msg_id VARCHAR(96) NULL;
ALTER TABLE t_group_message ADD COLUMN server_ts BIGINT UNSIGNED NULL;
UPDATE t_group_message SET server_ts=ts WHERE server_ts IS NULL OR server_ts=0;
CREATE UNIQUE INDEX uk_t_group_message_sender_client ON t_group_message(group_id, from_id, client_msg_id);
CREATE INDEX idx_t_group_message_server_ts ON t_group_message(group_id, server_ts, id);

CREATE TABLE IF NOT EXISTS t_read_receipt (
  user_id BIGINT UNSIGNED NOT NULL,
  peer_id BIGINT UNSIGNED NOT NULL,
  last_read_ts BIGINT UNSIGNED NOT NULL DEFAULT 0,
  updated_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (user_id, peer_id),
  KEY idx_t_read_receipt_peer (peer_id, last_read_ts)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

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

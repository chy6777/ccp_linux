-- CCP v2 / MySQL 8.0
-- Import with: mysql -u <user> -p < sql/schema_v2.sql
-- v2_ tables coexist with the legacy schema and never alter old data.

CREATE DATABASE IF NOT EXISTS ccp
  DEFAULT CHARACTER SET utf8mb4
  COLLATE utf8mb4_0900_ai_ci;
USE ccp;

CREATE TABLE IF NOT EXISTS v2_user (
  user_id       BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  account       VARCHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  nickname      VARCHAR(64) NOT NULL DEFAULT '',
  pwd_salt      BINARY(16) NOT NULL,
  pwd_digest    BINARY(32) NOT NULL,
  status        TINYINT UNSIGNED NOT NULL DEFAULT 0,
  last_login_ms BIGINT UNSIGNED NOT NULL DEFAULT 0,
  created_ms    BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY (user_id),
  UNIQUE KEY uk_user_account (account),
  KEY idx_user_status (status)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS v2_session (
  session_id BINARY(32) NOT NULL,
  user_id    BIGINT UNSIGNED NOT NULL,
  device_id  VARCHAR(64) NOT NULL DEFAULT '',
  expire_ms  BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY (session_id),
  UNIQUE KEY uk_session_user (user_id),
  CONSTRAINT fk_session_user FOREIGN KEY (user_id)
    REFERENCES v2_user(user_id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS v2_friend (
  user_id    BIGINT UNSIGNED NOT NULL,
  peer_id    BIGINT UNSIGNED NOT NULL,
  alias      VARCHAR(64) NULL,
  created_ms BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY (user_id, peer_id),
  KEY idx_friend_peer (peer_id),
  CONSTRAINT fk_friend_user FOREIGN KEY (user_id)
    REFERENCES v2_user(user_id) ON DELETE CASCADE,
  CONSTRAINT fk_friend_peer FOREIGN KEY (peer_id)
    REFERENCES v2_user(user_id) ON DELETE CASCADE,
  CONSTRAINT chk_friend_not_self CHECK (user_id <> peer_id)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS v2_friend_request (
  request_id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  from_uid   BIGINT UNSIGNED NOT NULL,
  to_uid     BIGINT UNSIGNED NOT NULL,
  verify_msg VARCHAR(128) NOT NULL DEFAULT '',
  state      TINYINT UNSIGNED NOT NULL DEFAULT 0,
  created_ms BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY (request_id),
  KEY idx_request_to (to_uid, state, request_id),
  KEY idx_request_from (from_uid, state),
  CONSTRAINT fk_request_from FOREIGN KEY (from_uid)
    REFERENCES v2_user(user_id) ON DELETE CASCADE,
  CONSTRAINT fk_request_to FOREIGN KEY (to_uid)
    REFERENCES v2_user(user_id) ON DELETE CASCADE,
  CONSTRAINT chk_request_not_self CHECK (from_uid <> to_uid)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS v2_group (
  group_id     BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  group_name   VARCHAR(64) NOT NULL,
  owner_uid    BIGINT UNSIGNED NOT NULL,
  member_count INT UNSIGNED NOT NULL DEFAULT 0,
  deleted      TINYINT UNSIGNED NOT NULL DEFAULT 0,
  created_ms   BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY (group_id),
  KEY idx_group_owner (owner_uid),
  KEY idx_group_active (deleted, group_id),
  CONSTRAINT fk_group_owner FOREIGN KEY (owner_uid)
    REFERENCES v2_user(user_id) ON DELETE RESTRICT
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS v2_group_member (
  group_id BIGINT UNSIGNED NOT NULL,
  user_id  BIGINT UNSIGNED NOT NULL,
  role     TINYINT UNSIGNED NOT NULL DEFAULT 2,
  join_ms  BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY (group_id, user_id),
  KEY idx_member_user (user_id, group_id),
  CONSTRAINT fk_member_group FOREIGN KEY (group_id)
    REFERENCES v2_group(group_id) ON DELETE CASCADE,
  CONSTRAINT fk_member_user FOREIGN KEY (user_id)
    REFERENCES v2_user(user_id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS v2_group_event (
  event_id     BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  group_id     BIGINT UNSIGNED NOT NULL,
  event_type   TINYINT UNSIGNED NOT NULL,
  operator_uid BIGINT UNSIGNED NULL,
  target_uid   BIGINT UNSIGNED NULL,
  event_ms     BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY (event_id),
  KEY idx_group_event (group_id, event_id),
  CONSTRAINT fk_event_group FOREIGN KEY (group_id)
    REFERENCES v2_group(group_id) ON DELETE CASCADE,
  CONSTRAINT fk_event_operator FOREIGN KEY (operator_uid)
    REFERENCES v2_user(user_id) ON DELETE SET NULL,
  CONSTRAINT fk_event_target FOREIGN KEY (target_uid)
    REFERENCES v2_user(user_id) ON DELETE SET NULL
) ENGINE=InnoDB;

-- 入群邀请：被邀请人同意（state=1）后才写入 v2_group_member。
CREATE TABLE IF NOT EXISTS v2_group_invite (
  invite_id  BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  group_id   BIGINT UNSIGNED NOT NULL,
  from_uid   BIGINT UNSIGNED NOT NULL,
  to_uid     BIGINT UNSIGNED NOT NULL,
  verify_msg VARCHAR(128) NOT NULL DEFAULT '',
  state      TINYINT UNSIGNED NOT NULL DEFAULT 0,
  created_ms BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY (invite_id),
  KEY idx_group_invite_pending (group_id, to_uid, state),
  KEY idx_group_invite_to (to_uid, state, invite_id),
  KEY idx_group_invite_from (from_uid, state),
  CONSTRAINT fk_group_invite_group FOREIGN KEY (group_id)
    REFERENCES v2_group(group_id) ON DELETE CASCADE,
  CONSTRAINT fk_group_invite_from FOREIGN KEY (from_uid)
    REFERENCES v2_user(user_id) ON DELETE CASCADE,
  CONSTRAINT fk_group_invite_to FOREIGN KEY (to_uid)
    REFERENCES v2_user(user_id) ON DELETE CASCADE,
  CONSTRAINT chk_group_invite_not_self CHECK (from_uid <> to_uid),
  CONSTRAINT chk_group_invite_state CHECK (state IN (0, 1, 2))
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS v2_message (
  msg_id        BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  conv_type     TINYINT UNSIGNED NOT NULL,
  conv_id       BIGINT UNSIGNED NOT NULL,
  from_uid      BIGINT UNSIGNED NOT NULL,
  msg_type      TINYINT UNSIGNED NOT NULL,
  content       VARBINARY(8192) NOT NULL,
  client_msg_no BIGINT UNSIGNED NOT NULL,
  send_ms       BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY (msg_id),
  UNIQUE KEY uk_message_idem (from_uid, client_msg_no),
  KEY idx_message_conv (conv_type, conv_id, msg_id),
  KEY idx_message_from (from_uid, msg_id),
  CONSTRAINT fk_message_user FOREIGN KEY (from_uid)
    REFERENCES v2_user(user_id) ON DELETE CASCADE,
  CONSTRAINT chk_message_conv CHECK (conv_type IN (1, 2)),
  CONSTRAINT chk_message_type CHECK (msg_type IN (1, 2, 3, 4)),
  CONSTRAINT chk_message_idem CHECK (client_msg_no <> 0)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS v2_offline (
  user_id   BIGINT UNSIGNED NOT NULL,
  msg_id    BIGINT UNSIGNED NOT NULL,
  expire_ms BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY (user_id, msg_id),
  KEY idx_offline_cursor (user_id, msg_id),
  KEY idx_offline_expire (expire_ms),
  CONSTRAINT fk_offline_user FOREIGN KEY (user_id)
    REFERENCES v2_user(user_id) ON DELETE CASCADE,
  CONSTRAINT fk_offline_message FOREIGN KEY (msg_id)
    REFERENCES v2_message(msg_id) ON DELETE CASCADE
) ENGINE=InnoDB;

-- conv_type=1 单聊（to_uid 必填）；conv_type=2 群文件（to_uid 为 NULL、group_id 必填，
-- 每个成员的下载进度记在 v2_file_member，文件本身一直停在 FS_READY 直到所有成员处理完）。
CREATE TABLE IF NOT EXISTS v2_file (
  file_id         BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  from_uid        BIGINT UNSIGNED NOT NULL,
  to_uid          BIGINT UNSIGNED NULL,
  conv_type       TINYINT UNSIGNED NOT NULL DEFAULT 1,
  group_id        BIGINT UNSIGNED NOT NULL DEFAULT 0,
  file_name       VARCHAR(255) NOT NULL,
  file_size       BIGINT UNSIGNED NOT NULL,
  file_digest     BINARY(32) NOT NULL,
  mode            TINYINT UNSIGNED NOT NULL DEFAULT 1,
  state           TINYINT UNSIGNED NOT NULL DEFAULT 0,
  upload_offset   BIGINT UNSIGNED NOT NULL DEFAULT 0,
  download_offset BIGINT UNSIGNED NOT NULL DEFAULT 0,
  storage_path    VARCHAR(512) NOT NULL DEFAULT '',
  expire_ms       BIGINT UNSIGNED NOT NULL,
  created_ms      BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY (file_id),
  KEY idx_file_receiver (to_uid, state, file_id),
  KEY idx_file_sender (from_uid, state, file_id),
  KEY idx_file_group (group_id, state, file_id),
  KEY idx_file_expire (expire_ms),
  CONSTRAINT fk_file_sender FOREIGN KEY (from_uid)
    REFERENCES v2_user(user_id) ON DELETE CASCADE,
  CONSTRAINT fk_file_receiver FOREIGN KEY (to_uid)
    REFERENCES v2_user(user_id) ON DELETE CASCADE,
  CONSTRAINT chk_file_not_self CHECK (from_uid <> to_uid),
  CONSTRAINT chk_file_conv CHECK (conv_type IN (1, 2)),
  CONSTRAINT chk_file_upload_offset CHECK (upload_offset <= file_size),
  CONSTRAINT chk_file_download_offset CHECK (download_offset <= file_size),
  CONSTRAINT chk_file_state CHECK (state IN (0, 1, 2, 3, 4))
) ENGINE=InnoDB;

-- 群文件成员接收记录：state 取 FMS_*（0 待处理 / 1 已同意或下载中 / 2 已完成 / 3 已拒绝）。
-- 没有行 = 该成员还没对这份群文件做过任何表态；下载进度按 (file_id, user_id) 各自记录。
CREATE TABLE IF NOT EXISTS v2_file_member (
  file_id         BIGINT UNSIGNED NOT NULL,
  user_id         BIGINT UNSIGNED NOT NULL,
  state           TINYINT UNSIGNED NOT NULL DEFAULT 0,
  download_offset BIGINT UNSIGNED NOT NULL DEFAULT 0,
  updated_ms      BIGINT UNSIGNED NOT NULL DEFAULT 0,
  PRIMARY KEY (file_id, user_id),
  KEY idx_file_member_user (user_id, state, file_id),
  CONSTRAINT fk_file_member_file FOREIGN KEY (file_id)
    REFERENCES v2_file(file_id) ON DELETE CASCADE,
  CONSTRAINT fk_file_member_user FOREIGN KEY (user_id)
    REFERENCES v2_user(user_id) ON DELETE CASCADE,
  CONSTRAINT chk_file_member_state CHECK (state IN (0, 1, 2, 3))
) ENGINE=InnoDB;

-- CCP v2 增量迁移：给已有库补上「群聊文件传输」所需的结构。
-- 幂等：可重复执行，不动任何已有数据。全新库直接导入 sql/schema_v2.sql 即可，无需本文件。
-- 用法: mysql -u root -p < sql/migrate_group_file.sql

USE ccp;

-- 1) 群文件没有单一接收方，to_uid 必须允许 NULL（已有的单聊记录保持原值）
ALTER TABLE v2_file MODIFY COLUMN to_uid BIGINT UNSIGNED NULL;

-- 2) 新增 conv_type / group_id。MySQL 8 的 ADD COLUMN 不支持 IF NOT EXISTS，
--    这里查 information_schema 后用 PREPARE 动态执行，已存在就跳过。
SET @sql := IF(
  (SELECT COUNT(*) FROM information_schema.COLUMNS
     WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'v2_file'
       AND COLUMN_NAME = 'conv_type') = 0,
  'ALTER TABLE v2_file ADD COLUMN conv_type TINYINT UNSIGNED NOT NULL DEFAULT 1 AFTER to_uid',
  'DO 0');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;

SET @sql := IF(
  (SELECT COUNT(*) FROM information_schema.COLUMNS
     WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'v2_file'
       AND COLUMN_NAME = 'group_id') = 0,
  'ALTER TABLE v2_file ADD COLUMN group_id BIGINT UNSIGNED NOT NULL DEFAULT 0 AFTER conv_type',
  'DO 0');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;

-- 3) 群文件按群检索的索引
SET @sql := IF(
  (SELECT COUNT(*) FROM information_schema.STATISTICS
     WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'v2_file'
       AND INDEX_NAME = 'idx_file_group') = 0,
  'ALTER TABLE v2_file ADD KEY idx_file_group (group_id, state, file_id)',
  'DO 0');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;

-- 4) conv_type 取值约束
SET @sql := IF(
  (SELECT COUNT(*) FROM information_schema.TABLE_CONSTRAINTS
     WHERE CONSTRAINT_SCHEMA = DATABASE() AND TABLE_NAME = 'v2_file'
       AND CONSTRAINT_NAME = 'chk_file_conv') = 0,
  'ALTER TABLE v2_file ADD CONSTRAINT chk_file_conv CHECK (conv_type IN (1, 2))',
  'DO 0');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;

-- 5) 群成员各自的接收状态与下载进度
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

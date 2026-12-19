-- 空库在 GameDB 启动前执行迁移，历史环境由 PlayerAccountStore 建表。
CREATE TABLE IF NOT EXISTS player_account (
  player_id BIGINT AUTO_INCREMENT PRIMARY KEY,
  device_id VARCHAR(128) NOT NULL DEFAULT '',
  display_name VARCHAR(64) NOT NULL DEFAULT '',
  password_hash VARCHAR(128) NOT NULL DEFAULT '',
  password_salt VARCHAR(64) NOT NULL DEFAULT '',
  password_iters INT NOT NULL DEFAULT 0,
  banned TINYINT NOT NULL DEFAULT 0,
  idempotency_key VARCHAR(128) NOT NULL DEFAULT '',
  created_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,
  KEY idx_player_account_device(device_id),
  UNIQUE KEY uk_player_account_idem(idempotency_key)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

SET @ddl = IF(EXISTS(SELECT 1 FROM information_schema.columns WHERE table_schema=DATABASE()
  AND table_name='player_account' AND column_name='owner_account_id'), 'SELECT 1',
  'ALTER TABLE player_account ADD COLUMN owner_account_id BIGINT NOT NULL DEFAULT 0');
PREPARE stmt FROM @ddl;
EXECUTE stmt;
DEALLOCATE PREPARE stmt;

CREATE TABLE IF NOT EXISTS account_character (
  player_id BIGINT NOT NULL PRIMARY KEY,
  account_id BIGINT NOT NULL,
  slot_no TINYINT UNSIGNED NOT NULL,
  char_name VARCHAR(64) NOT NULL,
  hero_id TINYINT UNSIGNED NOT NULL,
  profession_id TINYINT UNSIGNED NOT NULL,
  create_key VARBINARY(64) DEFAULT NULL,
  created_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,
  deleted_at DATETIME DEFAULT NULL,
  last_login_at DATETIME DEFAULT NULL,
  active_slot TINYINT GENERATED ALWAYS AS (IF(deleted_at IS NULL,slot_no,NULL)) STORED,
  active_name VARCHAR(64) GENERATED ALWAYS AS (IF(deleted_at IS NULL,char_name,NULL)) STORED,
  UNIQUE KEY uk_active_slot(account_id,active_slot),
  UNIQUE KEY uk_active_name(active_name),
  UNIQUE KEY uk_create(account_id,create_key),
  CONSTRAINT ck_slot CHECK (slot_no BETWEEN 1 AND 5)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;

-- 只回填第一次执行时已有的账号。即使首次为空库，重跑也不能给新账号自动建角。
CREATE TABLE IF NOT EXISTS character_migration_boundary (
  migration_id SMALLINT UNSIGNED PRIMARY KEY,
  last_legacy_id BIGINT NOT NULL
) ENGINE=InnoDB;
INSERT INTO character_migration_boundary(migration_id,last_legacy_id)
SELECT 8,COALESCE(MAX(player_id),0) FROM player_account
ON DUPLICATE KEY UPDATE last_legacy_id=character_migration_boundary.last_legacy_id;

-- 旧名可能重复或为空。保留原档案；冲突者在列表中使用带唯一编号的别名。
INSERT INTO account_character(player_id,account_id,slot_no,char_name,hero_id,profession_id)
SELECT id,id,1,
  IF(rn=1 AND CHAR_LENGTH(nm) BETWEEN 2 AND 12 AND nm REGEXP '^[a-zA-Z0-9一-鿿]+$'
     AND nm NOT LIKE '旅人%',nm,CONCAT('旅人',CONV(id,10,36))),hero,profession
FROM (
  SELECT a.player_id id, COALESCE(NULLIF(p.player_name,''),a.display_name) nm,
    COALESCE(p.hero_id,0) hero, COALESCE(p.profession_id,1) profession,
    ROW_NUMBER() OVER (PARTITION BY CONVERT(COALESCE(NULLIF(p.player_name,''),a.display_name)
      USING utf8mb4) COLLATE utf8mb4_unicode_ci ORDER BY a.player_id) rn
  FROM player_account a LEFT JOIN player_profile p ON p.player_id=a.player_id
  WHERE a.owner_account_id=0 AND a.player_id <= (
    SELECT last_legacy_id FROM character_migration_boundary WHERE migration_id=8)
) legacy
WHERE NOT EXISTS (SELECT 1 FROM account_character c WHERE c.account_id=legacy.id);

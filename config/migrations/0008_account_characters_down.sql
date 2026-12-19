-- 新角色或软删记录存在时禁止降级，避免孤儿资产或恢复已删角色。
SET @guard = IF(EXISTS(SELECT 1 FROM player_account WHERE owner_account_id<>0)
 OR EXISTS(SELECT 1 FROM account_character WHERE deleted_at IS NOT NULL),
 'SELECT * FROM rollback_blocked_export_characters_first', 'SELECT 1');
PREPARE stmt FROM @guard;
EXECUTE stmt;
DEALLOCATE PREPARE stmt;
DROP TABLE account_character;
ALTER TABLE player_account DROP COLUMN owner_account_id;
DROP TABLE IF EXISTS character_migration_boundary;

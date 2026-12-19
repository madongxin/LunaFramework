-- 0007: player_profile 增加角色外观/职业/性别字段（历史账号自动默认男勇者/战士）
ALTER TABLE player_profile
  ADD COLUMN hero_id TINYINT UNSIGNED NOT NULL DEFAULT 0 AFTER player_name,
  ADD COLUMN profession_id TINYINT UNSIGNED NOT NULL DEFAULT 1 AFTER hero_id,
  ADD COLUMN gender TINYINT UNSIGNED NOT NULL DEFAULT 0 AFTER profession_id;

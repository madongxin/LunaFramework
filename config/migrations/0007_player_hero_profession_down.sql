-- 0007 回滚：移除角色外观/职业/性别字段
ALTER TABLE player_profile
  DROP COLUMN gender,
  DROP COLUMN profession_id,
  DROP COLUMN hero_id;

-- gm_audit_log: GM 与管理后台写操作不可篡改审计流水
CREATE TABLE IF NOT EXISTS gm_audit_log (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,
  ts_unix_ms BIGINT NOT NULL,
  actor VARCHAR(64) NOT NULL,
  source_ip VARCHAR(64) NOT NULL DEFAULT '',
  action VARCHAR(64) NOT NULL,
  target VARCHAR(128) NOT NULL DEFAULT '',
  detail_json TEXT NOT NULL,
  ok TINYINT(1) NOT NULL DEFAULT 1,
  error_code VARCHAR(64) NOT NULL DEFAULT '',
  trace_id VARCHAR(64) NOT NULL DEFAULT '',
  created_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,
  KEY idx_gm_audit_ts (ts_unix_ms),
  KEY idx_gm_audit_action_ts (action, ts_unix_ms),
  KEY idx_gm_audit_actor (actor)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

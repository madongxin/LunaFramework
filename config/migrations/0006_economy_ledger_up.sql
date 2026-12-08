-- economy_ledger: 只追加的资产/货币产消审计账本（与背包变更同事务提交）
CREATE TABLE IF NOT EXISTS economy_ledger (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,
  ts_unix_ms BIGINT NOT NULL,
  player_id BIGINT UNSIGNED NOT NULL,
  asset_type VARCHAR(16) NOT NULL DEFAULT 'ITEM',
  asset_id INT UNSIGNED NOT NULL,
  delta BIGINT NOT NULL,
  balance_before BIGINT UNSIGNED NOT NULL,
  balance_after BIGINT UNSIGNED NOT NULL,
  asset_version BIGINT UNSIGNED NOT NULL DEFAULT 0,
  source VARCHAR(64) NOT NULL,
  idempotency_key VARCHAR(128) NOT NULL DEFAULT '',
  trace_id VARCHAR(64) NOT NULL DEFAULT '',
  created_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,
  KEY idx_econ_player_ts (player_id, ts_unix_ms),
  KEY idx_econ_source_ts (source, ts_unix_ms),
  KEY idx_econ_idem (idempotency_key)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

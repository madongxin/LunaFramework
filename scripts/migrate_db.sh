#!/usr/bin/env bash
# 应用 config/migrations/*_up.sql。可重复；checksum 变化则失败（不吞错）。
# 用法：./scripts/migrate_db.sh [apply|verify|status|baseline [ver]]
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
CNF="${LUNASERVER_MYSQL_CNF:-$ROOT/config/mysql.cnf}"
[[ -f "$CNF" ]] || { echo "ERROR: missing $CNF" >&2; exit 1; }
command -v mysql >/dev/null 2>&1 || { echo "ERROR: mysql client missing" >&2; exit 1; }
command -v python3 >/dev/null 2>&1 || { echo "ERROR: python3 missing" >&2; exit 1; }

MODE="${1:-apply}"
TARGET_VER="${2:-999999999}"

if [[ "${LUNASERVER_TEST_ISOLATION:-}" == "1" ]]; then
  iso_port="${LUNASERVER_MYSQL_PORT:-}"
  iso_db="${LUNASERVER_MYSQL_DB:-}"
  if [[ -z "$iso_port" || -z "$iso_db" ]]; then
    echo "ERROR: isolation mode requires LUNASERVER_MYSQL_PORT and LUNASERVER_MYSQL_DB" >&2
    exit 1
  fi
  if [[ "$iso_port" == "3306" || "$iso_db" == "lunaserver" || "$iso_db" == "metrics" ]]; then
    echo "ERROR: refusing shared MySQL port=$iso_port db=$iso_db" >&2
    exit 1
  fi
fi

python3 - "$ROOT" "$CNF" "$MODE" "$TARGET_VER" <<'PY'
import glob, hashlib, os, re, subprocess, sys

root, cnf, mode, target_ver_raw = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
target_ver = int(target_ver_raw) if target_ver_raw.isdigit() else 999999999
kv = {}
for line in open(cnf):
    line = line.strip()
    if not line or line.startswith("#") or "=" not in line:
        continue
    k, v = line.split("=", 1)
    kv[k.strip()] = v.strip()
host = os.environ.get("LUNASERVER_MYSQL_HOST", kv.get("ip", "127.0.0.1"))
port = os.environ.get("LUNASERVER_MYSQL_PORT", kv.get("port", "3306"))
user = os.environ.get("LUNASERVER_MYSQL_USER", kv.get("username", kv.get("user", "root")))
pw = os.environ.get("LUNASERVER_MYSQL_PASSWORD", kv.get("password", ""))
db = os.environ.get("LUNASERVER_MYSQL_DB", kv.get("dbname", "metrics"))

def mysql(sql, dbname=db):
    cmd = ["mysql", "-h", host, "-P", str(port), "-u", user, "--batch", "--raw", "-N"]
    if pw:
        cmd.append("-p" + pw)
    if dbname:
        cmd += ["-D", dbname]
    cmd += ["-e", sql]
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True)
    if p.returncode != 0:
        sys.stderr.write(p.stderr or p.stdout or "mysql failed\n")
        sys.exit(1)
    return p.stdout

def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        h.update(f.read())
    return h.hexdigest()

mysql("CREATE DATABASE IF NOT EXISTS `%s`" % db.replace("`", ""), dbname=None)
mysql("""CREATE TABLE IF NOT EXISTS schema_migrations (
  version INT NOT NULL PRIMARY KEY,
  name VARCHAR(128) NOT NULL,
  checksum CHAR(64) NOT NULL,
  applied_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4""")

files = sorted(glob.glob(os.path.join(root, "config/migrations", "*_up.sql")))
applied = {}
raw = mysql("SELECT version, name, checksum FROM schema_migrations")
for line in raw.splitlines():
    if not line.strip():
        continue
    parts = line.split("\t")
    applied[int(parts[0])] = (parts[1], parts[2])

required_profile_cols = [
    "player_id", "player_name", "hero_id", "profession_id", "gender",
    "hp", "max_hp", "mp", "max_mp", "attack", "spell_power",
    "defense", "magic_resistance", "crit_chance", "crit_damage", "move_speed",
    "attack_speed", "stats_version",
]
required_safe_cols = [
    "player_id", "realm_id", "map_template_id", "last_safe_x", "last_safe_y", "last_safe_z",
    "last_safe_yaw", "position_version",
]
required_friend_tables = ["friend_relation", "friend_request", "friend_block", "friend_op_idempotency"]

def verify_profile():
    tables = mysql("SHOW TABLES LIKE 'player_profile'").strip()
    if not tables:
        sys.stderr.write("ERROR: player_profile missing; run ./scripts/migrate_db.sh\n")
        sys.exit(1)
    cols = set()
    for line in mysql("SHOW COLUMNS FROM player_profile").splitlines():
        if line.strip():
            cols.add(line.split("\t")[0])
    missing = [c for c in required_profile_cols if c not in cols]
    if missing:
        sys.stderr.write("ERROR: player_profile missing columns: %s\n" % ",".join(missing))
        sys.exit(1)
    print("verify player_profile ok")

def verify_last_safe():
    tables = mysql("SHOW TABLES LIKE 'player_last_safe_position'").strip()
    if not tables:
        sys.stderr.write("ERROR: player_last_safe_position missing; run ./scripts/migrate_db.sh\n")
        sys.exit(1)
    cols = set()
    for line in mysql("SHOW COLUMNS FROM player_last_safe_position").splitlines():
        if line.strip():
            cols.add(line.split("\t")[0])
    missing = [c for c in required_safe_cols if c not in cols]
    if missing:
        sys.stderr.write("ERROR: player_last_safe_position missing columns: %s\n" % ",".join(missing))
        sys.exit(1)
    print("verify player_last_safe_position ok")

def verify_friend():
    for t in required_friend_tables:
        tables = mysql("SHOW TABLES LIKE '%s'" % t).strip()
        if not tables:
            sys.stderr.write("ERROR: %s missing; run ./scripts/migrate_db.sh\n" % t)
            sys.exit(1)
    cols = set()
    for line in mysql("SHOW COLUMNS FROM friend_op_idempotency").splitlines():
        if line.strip():
            cols.add(line.split("\t")[0])
    if "subject_name" not in cols:
        sys.stderr.write("ERROR: friend_op_idempotency missing subject_name; run ./scripts/migrate_db.sh\n")
        sys.exit(1)
    print("verify friend tables ok")

def verify_gm_audit():
    tables = mysql("SHOW TABLES LIKE 'gm_audit_log'").strip()
    if not tables:
        sys.stderr.write("ERROR: gm_audit_log missing; run ./scripts/migrate_db.sh\n")
        sys.exit(1)
    print("verify gm_audit_log ok")

def verify_economy_ledger():
    tables = mysql("SHOW TABLES LIKE 'economy_ledger'").strip()
    if not tables:
        sys.stderr.write("ERROR: economy_ledger missing; run ./scripts/migrate_db.sh\n")
        sys.exit(1)
    print("verify economy_ledger ok")

def parse_migration(path):
    base = os.path.basename(path)
    m = re.match(r"^(\d+)_([a-z0-9_]+)_up\.sql$", base)
    if not m:
        sys.stderr.write("ERROR: bad migration name %s\n" % base)
        sys.exit(1)
    return base, int(m.group(1)), m.group(2), sha256_file(path)

if mode == "status":
    print("Database: %s@%s:%s/%s" % (user, host, port, db))
    for path in files:
        base, ver, name, checksum = parse_migration(path)
        if ver in applied:
            old_name, old_sum = applied[ver]
            tag = "APPLIED" if old_sum == checksum else "DRIFT!!"
            print("  [%s] %04d  %-32s  %s" % (tag, ver, name, checksum[:12]))
        else:
            print("  [PENDING] %04d  %-32s  %s" % (ver, name, checksum[:12]))
    sys.exit(0)

if mode == "baseline":
    for path in files:
        base, ver, name, checksum = parse_migration(path)
        if ver > target_ver:
            continue
        mysql("INSERT IGNORE INTO schema_migrations(version,name,checksum) VALUES(%d,'%s','%s')" %
              (ver, name.replace("'", ""), checksum))
        print("baselined %s checksum=%s" % (base, checksum))
    sys.exit(0)

if mode == "verify":
    for path in files:
        base, ver, name, checksum = parse_migration(path)
        if ver not in applied:
            sys.stderr.write("ERROR: missing migration %04d (%s); run ./scripts/migrate_db.sh\n" % (ver, name))
            sys.exit(1)
        old_name, old_sum = applied[ver]
        if old_sum != checksum:
            sys.stderr.write("ERROR: migration %d checksum mismatch applied=%s file=%s\n" %
                             (ver, old_sum, checksum))
            sys.exit(1)
    verify_profile()
    verify_last_safe()
    verify_friend()
    verify_gm_audit()
    verify_economy_ledger()
    sys.exit(0)

for path in files:
    base, ver, name, checksum = parse_migration(path)
    if ver in applied:
        old_name, old_sum = applied[ver]
        if old_sum != checksum:
            sys.stderr.write("ERROR: migration %d checksum mismatch applied=%s file=%s\n" %
                             (ver, old_sum, checksum))
            sys.exit(1)
        print("skip %s (already applied)" % base)
        continue
    sql = open(path).read()
    mysql(sql)
    mysql("INSERT INTO schema_migrations(version,name,checksum) VALUES(%d,'%s','%s')" %
          (ver, name.replace("'", ""), checksum))
    print("applied %s checksum=%s" % (base, checksum))

verify_profile()
verify_last_safe()
verify_friend()
verify_gm_audit()
verify_economy_ledger()
print("migrate_db.sh PASS")
PY

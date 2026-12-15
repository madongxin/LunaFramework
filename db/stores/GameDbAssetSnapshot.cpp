/**
 * @file GameDbAssetSnapshot.cpp
 * @brief 保存整包快照，保留版本检查、幂等重放和提交失败处理。
 */

#include "GameDbAssetStore.h"
#include "GameDbAssetInternal.h"

#include "ConnectionPool.h"
#include "GameDbOutbox.h"
#include "ServerStats.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <thread>

using asset_store_internal::NowSec;

namespace {

using asset_store_internal::Fnv1aHex;

std::string SnapshotRequestHash(uint64_t expected_version,
                                const std::map<uint32_t, uint32_t> &bag) {
    std::ostringstream os;
    os << "SAVE_SNAPSHOT|v=" << expected_version;
    for (const auto &kv : bag)
        os << "|" << kv.first << ":" << kv.second;
    return Fnv1aHex(os.str());
}

}  // namespace

bool GameDbAssetStore::SaveSnapshot(uint64_t player_id, uint64_t expected_version,
                                    const std::map<uint32_t, uint32_t> &bag,
                                    const std::string &idempotency_key, SnapshotResult *out) {
    if (!out)
        return false;
    *out = SnapshotResult{};
    if (!EnsureTables() || player_id == 0) {
        out->error_code = "INVALID_ARG";
        out->message = "unavailable";
        return false;
    }
    if (idempotency_key.empty()) {
        out->error_code = "IDEMPOTENCY_REQUIRED";
        out->message = "idempotency_key required";
        return false;
    }
    std::string key_err;
    if (!ValidateIdempotencyKey(idempotency_key, &key_err)) {
        out->error_code = "INVALID_ARGUMENT";
        out->message = key_err;
        return false;
    }
    const std::string req_hash = SnapshotRequestHash(expected_version, bag);
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn) {
        out->error_code = "DB_UNAVAILABLE";
        out->message = "no connection";
        return false;
    }
    const std::string esc_key = conn->EscapeSql(idempotency_key);
    const std::string esc_hash = conn->EscapeSql(req_hash);
    {
        char q[640];
        std::snprintf(q, sizeof(q),
                      "SELECT ok,error_code,message,asset_version,request_hash,player_id FROM "
                      "player_asset_idem WHERE idempotency_key='%s'",
                      esc_key.c_str());
        MYSQL_RES *res = conn->query(q);
        if (res) {
            MYSQL_ROW row = mysql_fetch_row(res);
            if (row && row[0]) {
                const uint64_t pid = row[5] ? std::strtoull(row[5], nullptr, 10) : 0;
                const std::string old_hash = row[4] ? row[4] : "";
                if (pid != 0 && pid != player_id) {
                    out->idempotent_hit = true;
                    ServerStats::gamedb_idempotent_hit.fetch_add(1, std::memory_order_relaxed);
                    out->ok = false;
                    out->error_code = "IDEMPOTENCY_CONFLICT";
                    out->message = "idempotency_key bound to other player";
                    mysql_free_result(res);
                    return false;
                }
                if (!old_hash.empty() && old_hash != req_hash) {
                    out->idempotent_hit = true;
                    ServerStats::gamedb_idempotent_hit.fetch_add(1, std::memory_order_relaxed);
                    out->ok = false;
                    out->error_code = "IDEMPOTENCY_CONFLICT";
                    out->message = "same key different payload";
                    mysql_free_result(res);
                    return false;
                }
                if (std::atoi(row[0]) != 0) {
                    out->idempotent_hit = true;
                    ServerStats::gamedb_idempotent_hit.fetch_add(1, std::memory_order_relaxed);
                    out->ok = true;
                    out->error_code = row[1] ? row[1] : "";
                    out->message = row[2] ? row[2] : "idempotent";
                    out->asset_version = row[3] ? std::strtoull(row[3], nullptr, 10) : 0;
                    mysql_free_result(res);
                    return true;
                }
                // ok=0：进行中，落到下方短等回读
                mysql_free_result(res);
            } else {
                mysql_free_result(res);
            }
        }
    }
    if (!conn->begin()) {
        out->error_code = "TX_BEGIN";
        return false;
    }
    // 先占幂等键，避免并发双写资产
    {
        char claim[768];
        std::snprintf(
            claim, sizeof(claim),
            "INSERT INTO player_asset_idem(idempotency_key,player_id,ok,error_code,message,"
            "asset_version,remain_count,operation_type,request_hash,created_at) "
            "VALUES('%s',%llu,0,'IN_PROGRESS','in progress',0,0,'SAVE_SNAPSHOT','%s',%lld)",
            esc_key.c_str(), (unsigned long long)player_id, esc_hash.c_str(), (long long)NowSec());
        if (!conn->update(claim)) {
            conn->rollback();
            for (int i = 0; i < 40; ++i) {
                char q2[640];
                std::snprintf(q2, sizeof(q2),
                              "SELECT ok,error_code,message,asset_version,request_hash FROM "
                              "player_asset_idem WHERE idempotency_key='%s'",
                              esc_key.c_str());
                MYSQL_RES *res2 = conn->query(q2);
                if (res2) {
                    MYSQL_ROW row2 = mysql_fetch_row(res2);
                    if (row2 && row2[0] && std::atoi(row2[0]) != 0) {
                        const std::string old_hash = row2[4] ? row2[4] : "";
                        if (!old_hash.empty() && old_hash != req_hash) {
                            out->ok = false;
                            out->idempotent_hit = true;
                            ServerStats::gamedb_idempotent_hit.fetch_add(1,
                                                                         std::memory_order_relaxed);
                            out->error_code = "IDEMPOTENCY_CONFLICT";
                            out->message = "same key different payload";
                            mysql_free_result(res2);
                            return false;
                        }
                        out->idempotent_hit = true;
                        ServerStats::gamedb_idempotent_hit.fetch_add(1, std::memory_order_relaxed);
                        out->ok = true;
                        out->error_code = row2[1] ? row2[1] : "";
                        out->message = row2[2] ? row2[2] : "idempotent";
                        out->asset_version = row2[3] ? std::strtoull(row2[3], nullptr, 10) : 0;
                        mysql_free_result(res2);
                        return true;
                    }
                    mysql_free_result(res2);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            out->ok = false;
            out->error_code = "IDEMPOTENCY_BUSY";
            out->message = "idempotency in progress";
            return false;
        }
    }
    auto fail = [&](const char *code, const char *msg) -> bool {
        conn->rollback();
        out->ok = false;
        out->error_code = code;
        out->message = msg;
        return false;
    };
    uint64_t ver = 1;
    char q[256];
    std::snprintf(q, sizeof(q),
                  "SELECT asset_version FROM player_asset_meta WHERE player_id=%llu FOR UPDATE",
                  (unsigned long long)player_id);
    MYSQL_RES *res = conn->query(q);
    if (!res)
        return fail("DB_ERROR", "meta query");
    MYSQL_ROW row = mysql_fetch_row(res);
    if (!row || !row[0]) {
        mysql_free_result(res);
        char ins[256];
        std::snprintf(ins, sizeof(ins),
                      "INSERT INTO player_asset_meta(player_id,asset_version,updated_at) "
                      "VALUES(%llu,1,%lld)",
                      (unsigned long long)player_id, (long long)NowSec());
        if (!conn->update(ins))
            return fail("DB_ERROR", "meta insert");
        ver = 1;
    } else {
        ver = std::strtoull(row[0], nullptr, 10);
        mysql_free_result(res);
    }
    if (expected_version != 0 && expected_version != ver)
        return fail("VERSION_CONFLICT", "expected_version mismatch");
    char del[128];
    std::snprintf(del, sizeof(del), "DELETE FROM player_asset_bag WHERE player_id=%llu",
                  (unsigned long long)player_id);
    if (!conn->update(del))
        return fail("DB_ERROR", "bag clear");
    for (const auto &kv : bag) {
        if (kv.second == 0)
            continue;
        char ups[256];
        std::snprintf(ups, sizeof(ups),
                      "INSERT INTO player_asset_bag(player_id,item_id,count) VALUES(%llu,%u,%u)",
                      (unsigned long long)player_id, kv.first, kv.second);
        if (!conn->update(ups))
            return fail("DB_ERROR", "bag upsert");
    }
    const uint64_t nv = ver + 1;
    char ups[256];
    std::snprintf(ups, sizeof(ups),
                  "UPDATE player_asset_meta SET asset_version=%llu,updated_at=%lld WHERE "
                  "player_id=%llu",
                  (unsigned long long)nv, (long long)NowSec(), (unsigned long long)player_id);
    if (!conn->update(ups))
        return fail("DB_ERROR", "meta bump");
    GameDbOutbox::Instance().EnsureTable();
    if (!GameDbOutbox::Instance().InsertOnConnection(
            conn.get(), "asset.snapshot", "player", std::to_string(player_id), idempotency_key,
            "{\"asset_version\":" + std::to_string(nv) + "}", NowSec()))
        return fail("OUTBOX_FAIL", "outbox insert failed");
    char ups_idem[512];
    std::snprintf(ups_idem, sizeof(ups_idem),
                  "UPDATE player_asset_idem SET ok=1,error_code='',message='ok',"
                  "asset_version=%llu WHERE idempotency_key='%s'",
                  (unsigned long long)nv, esc_key.c_str());
    if (!conn->update(ups_idem))
        return fail("IDEMPOTENCY_FAIL", "idem finalize failed");
    if (!conn->commit())
        return fail("TX_COMMIT", "commit failed");
    out->ok = true;
    out->asset_version = nv;
    out->message = "ok";
    return true;
}

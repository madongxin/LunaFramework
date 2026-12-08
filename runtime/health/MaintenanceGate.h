#pragma once

/**
 * @file MaintenanceGate.h
 * @brief 运行期停服维护开关与白名单准入门禁
 *
 * 开启后拦截普通玩家的 Login（可选拦截 Reconnect），返回 ERR_MAINTENANCE 与维护公告，
 * 白名单内的 QA/运维 player_id 仍可放行验收。读路径采用 shared_lock，低开销支持并发登录。
 */

#include <cstdint>
#include <shared_mutex>
#include <string>
#include <unordered_set>
#include <vector>

struct MaintenanceSnapshot {
    bool enabled = false;
    bool allow_reconnect = false;
    int64_t eta_unix_sec = 0;
    std::string notice;
    std::vector<uint64_t> whitelist_players;
};

class MaintenanceGate {
public:
    static MaintenanceGate &Instance();

    /** 设置维护开关、公告文案、预计恢复时间戳（秒）及是否允许已有会话重连。 */
    void SetMaintenance(bool enabled, const std::string &notice = "", int64_t eta_unix_sec = 0,
                        bool allow_reconnect = false);

    /** 整体替换白名单玩家集合。 */
    void SetWhitelist(const std::unordered_set<uint64_t> &players);
    void AddWhitelistPlayer(uint64_t player_id);
    void RemoveWhitelistPlayer(uint64_t player_id);

    /** 判断指定玩家是否允许新登录；拒绝时填充可读提示到 reject_msg。 */
    bool AllowLogin(uint64_t player_id, std::string *reject_msg = nullptr) const;

    /** 判断指定玩家是否允许断线重连；拒绝时填充可读提示到 reject_msg。 */
    bool AllowReconnect(uint64_t player_id, std::string *reject_msg = nullptr) const;

    bool IsEnabled() const;
    MaintenanceSnapshot Snapshot() const;

    /** 供单元测试重置为关闭状态。 */
    void ResetForTest();

private:
    MaintenanceGate();
    std::string BuildRejectMessageLocked() const;

    mutable std::shared_mutex mu_;
    bool enabled_ = false;
    bool allow_reconnect_ = false;
    int64_t eta_unix_sec_ = 0;
    std::string notice_ = "server under maintenance";
    std::unordered_set<uint64_t> whitelist_;
};

#pragma once

/**
 * @file BrpcGameDbRepository.h
 * @brief 经 brpc 访问远端 GameDB（Logic/Gateway 侧客户端）
 *
 * 多地址 Channel 快照 + ApplySnapshot 热更新；资产/档案/邮件/好友均走 RPC。
 */

#include "IGameDbRepository.h"
#include "game.pb.h"
#include "gamedb.pb.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace brpc {
class Channel;
}

struct GameDbChannelSnapshot {
    std::vector<std::shared_ptr<brpc::Channel>> channels;
    std::vector<std::string> addrs;
    uint64_t version = 0;
};

/** GlobalService/Logic 侧：经 brpc 调用独立 GameDB；支持多地址 + ApplySnapshot */
class BrpcGameDbRepository : public IGameDbRepository {
public:
    /** 进程单例 */
    static BrpcGameDbRepository &Instance();

    bool Init(const std::string &addr, int timeout_ms = 3000);
    /** 多地址初始化；负载在 channels 间轮询/选取 */
    bool Init(const std::vector<std::string> &addrs, int timeout_ms = 3000);
    /** 热更新 Channel 快照；空列表保留现有（不 fail-open 清空） */
    bool ApplySnapshot(const std::vector<std::string> &addrs);
    void Start(int worker_count = 0) override;
    void Stop() override;
    bool started() const override;
    size_t channel_count() const;
    /** 轻量 RPC：LoadPlayer(0) 只要通道可达即成功（无资产写） */
    bool Ping(int timeout_ms = 800);

    void ClaimMailAttachmentsAsync(GameDbMailClaimRequest req, MailClaimDone done) override;
    GameDbMailClaimResult ClaimMailAttachments(GameDbMailClaimRequest req) override;

    struct AssetMutationResult {
        bool ok = false;
        bool idempotent_hit = false;
        bool unknown_result = false;
        std::string error_code;
        std::string message;
        uint64_t asset_version = 0;
        uint32_t remain_count = 0;
    };
    /** 加载玩家资产版本与是否存在 */
    bool LoadPlayer(uint64_t player_id, uint64_t *asset_version, bool *exists, std::string *err);
    /** 加载背包 item_id→count */
    bool LoadInventory(uint64_t player_id, std::map<uint32_t, uint32_t> *bag, uint64_t *version,
                       std::string *err);
    bool LoadPlayerProfile(uint64_t player_id, bool ensure_default, game::PlayerAttributes *out,
                           std::string *err);
    bool SavePlayerProfile(const game::PlayerAttributes &attrs, uint64_t expected_stats_version,
                           uint64_t *out_version, std::string *err_code, std::string *err);
    bool LoadPlayerBrief(uint64_t player_id, const std::string &player_name, game::PlayerBrief *out,
                         std::string *err_code, std::string *err);
    struct LastSafePos {
        uint64_t player_id = 0;
        uint32_t realm_id = 1;
        uint64_t map_template_id = 0;
        float x = 0;
        float y = 0;
        float z = 0;
        float yaw = 0;
        uint64_t position_version = 0;
        bool exists = false;
    };
    bool LoadLastSafePosition(uint64_t player_id, LastSafePos *out, std::string *err);
    bool SaveLastSafePosition(const LastSafePos &pos, uint64_t expected_version,
                              uint64_t *out_version, bool *skipped, std::string *err);
    /** 幂等资产变更（期望版本 + idempotency_key） */
    bool ApplyAssetMutation(uint64_t player_id, const std::string &idempotency_key,
                            uint64_t expected_version, const std::string &mutation_type,
                            uint32_t item_id, uint32_t count, const std::string &trace_id,
                            AssetMutationResult *out);
    bool SavePlayerSnapshot(uint64_t player_id, uint64_t expected_version,
                            const std::map<uint32_t, uint32_t> &bag,
                            const std::string &idempotency_key, uint64_t *new_version,
                            std::string *err);
    bool FlushPlayer(uint64_t player_id, const std::string &reason, uint64_t *version,
                     std::string *err);
    bool QueryOperationResult(uint64_t player_id, const std::string &idempotency_key,
                              const std::string &operation_type, bool *found, bool *completed_ok,
                              bool *idempotent_hit, uint64_t *asset_version, uint32_t *remain_count,
                              std::string *err, std::string *status = nullptr);
    /** Formal GlobalService 邮件：把 GameRequest payload 交给 GameDB MailService */
    bool HandleGameFrame(uint64_t player_id, const std::string &request_payload,
                         std::string *response_frame, std::string *err);
    /** 好友事务 RPC */
    bool FriendOp(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp, std::string *err);

private:
    BrpcGameDbRepository() = default;
    std::shared_ptr<const GameDbChannelSnapshot> Current() const;
    void Publish(std::shared_ptr<GameDbChannelSnapshot> next);
    std::shared_ptr<brpc::Channel> ChannelForPlayer(uint64_t player_id);
    std::shared_ptr<brpc::Channel> ChannelAt(size_t idx);
    bool FillMutationFromQuery(uint64_t player_id, const std::string &idempotency_key,
                               const std::string &mutation_type, AssetMutationResult *out);

    std::shared_ptr<const GameDbChannelSnapshot> snap_{std::make_shared<GameDbChannelSnapshot>()};
    std::atomic<uint64_t> version_{0};
    std::atomic<bool> started_{false};
    int timeout_ms_ = 3000;
};

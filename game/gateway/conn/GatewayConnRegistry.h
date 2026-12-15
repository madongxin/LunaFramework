#pragma once

/**
 * @file GatewayConnRegistry.h
 * @brief Gateway 本机连接表：conn ↔ player/session/fence 与发送回调
 *
 * Push 按 session_id 查找；业务转发按粘性 gamelogic_instance_id。
 * by_conn_ / session_to_conn_ / player_to_conn_ 的增删改都在 mu_ 内完成。
 * 跨线程只拷贝 Bind 回调；碰 TCP 的 send/close 经 queue_on_loop 回到该连接 EventLoop。
 * 顶号用 NotifyAndCloseIfMatch；旧连接 MarkDisconnected 前用 HasNewerBinding 防拆新会话。
 */

#include <cstdint>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>

class GatewayConnRegistry {
public:
    /** 单条已绑定 TCP 连接的完整会话路由与 IO 回调句柄。 */
    struct Bind {
        uint64_t player_id = 0;                 // 玩家唯一 ID
        std::string token;                      // 会话防脑裂 fence_token
        std::string session_id;                 // 当前在线会话 ID
        uint64_t generation = 0;                // 会话单调代次（区分顶号/重连前后）
        uint64_t connection_id = 0;             // 本机 TCP 连接 ID
        std::string gamelogic_instance_id;      // 当前粘性路由的权威 GameLogic 实例 ID
        uint64_t map_instance_id = 0;           // 当前所在场景实例 ID（0 表示未在图中）
        uint64_t map_owner_epoch = 0;           // 场景归属代次
        uint64_t route_version = 0;             // 权威路由版本号（单调递增，防旧路由回写）
        std::string gateway_instance_id;        // 本 Gateway 实例 ID
        /**
         * 1：已进入发送缓冲或合并槽。不是内核写完，也不是客户端已应用。
         * 0：连接还在，这一帧没进去。
         * <0：连接已经没了。
         */
        std::function<int(const std::string &frame)> send_frame;
        /** ENTER/LEAVE 等可靠 AOI：更高软丢水位，仍不关连接。返回值同上。 */
        std::function<int(const std::string &frame)> send_frame_urgent;
        /**
         * 只在该连接的 EventLoop 上调用。丢掉排队的 MOVE 后写这一帧。
         * 不进入可靠待发队列。返回值与 send_frame 相同。
         */
        std::function<int(const std::string &frame)> send_urgent_raw;
        /** 请求关闭底层 TCP 连接（跨线程时一般内部转发至所属 EventLoop）。 */
        std::function<void()> close_conn;
        /** 在连接所属 EventLoop 上延迟 `delay_sec` 秒执行回调（用于顶号宽限关闭）。 */
        std::function<void(double delay_sec, std::function<void()> cb)> run_after;
        /** 把任务投到该连接 EventLoop；缺省则在调用线程同步执行（单测）。 */
        std::function<void(std::function<void()> fn)> queue_on_loop;
    };

    static GatewayConnRegistry &Instance();

    /** 登记或覆盖 connection_id 的绑定；同 player 旧连接会触发 close_previous。 */
    void Remember(uint64_t connection_id, Bind bind);
    /** 连接关闭时摘除索引；仅当索引仍指向本 connection 才删，避免误伤新绑。 */
    void Forget(uint64_t connection_id);
    /**
     * 权威路由 cutover：仅当 connection 仍绑定且新 route_version >= 旧值时更新。
     * 返回 false 表示连接已换人或版本过旧。
     */
    bool ApplyRoute(uint64_t connection_id, const std::string &gamelogic_instance_id,
                    uint64_t map_instance_id, uint64_t map_owner_epoch, uint64_t route_version);
    /** GameLogic 突然宕机时清理仍指向该失联实例的陈旧地图路由，便于客户端立即重进健康节点。 */
    bool ClearDeadLogicRoute(uint64_t connection_id, const std::string &dead_gamelogic_id);
    /**
     * 同一条 TCP 上再次登录时，先把这条连接改到新 session/generation，
     * 随后对旧 generation 的顶号通知就不会打到正在登录的这条连接。
     * 连接不存在或玩家不是这条连接时返回 false。
     */
    bool RetargetSession(uint64_t connection_id, uint64_t player_id, const std::string &session_id,
                         uint64_t generation, const std::string &token);
    /** 按 session_id 查绑定（Push 定向投递主路径；共享锁并发读）。 */
    bool FindBySession(const std::string &session_id, Bind *out);
    /** 按 connection_id 查绑定（Reactor 收包与断线清理主路径）。 */
    bool FindByConnection(uint64_t connection_id, Bind *out);
    /** 按 player_id 查当前权威绑定。 */
    bool FindByPlayer(uint64_t player_id, Bind *out);
    /** 当前绑定的不重复 player_id 数（本机在线玩家）。 */
    int64_t BoundPlayerCount();
    /** 该 player 已由其它 connection 接管（重连/顶号后关旧连接不得拆 Session）。 */
    bool HasNewerBinding(uint64_t connection_id, uint64_t player_id);
    /**
     * 1 已入队，0 没入队，<0 会话还在表里但连接没了，找不到会话时也返回 <0。
     * PushBatch 在调用前已经 FindBySession，这里的 <0 表示发送时连接消失。
     */
    int SendBySession(const std::string &session_id, const std::string &frame, bool urgent = false);
    /** 仅关闭匹配 player_id+session_id+generation 的旧连接；generation=0 时忽略 generation。 */
    bool CloseIfMatch(uint64_t player_id, const std::string &session_id, uint64_t generation);
    /**
     * 先向匹配连接发送 frame（顶号通知），再经 run_after 有界延迟关闭。
     * 发送失败仍关闭。删除索引前校验仍指向旧 connection。
     */
    bool NotifyAndCloseIfMatch(uint64_t player_id, const std::string &session_id,
                               uint64_t generation, const std::string &frame, double grace_sec);

private:
    GatewayConnRegistry() = default;
    /** 读写锁：高频查找/Push 走 shared_lock，绑定/切图/断线走 unique_lock。 */
    std::shared_mutex mu_;
    /** 主表：connection_id -> 完整 Bind 信息与回调句柄。 */
    std::unordered_map<uint64_t, Bind> by_conn_;
    /** 二级索引：session_id -> connection_id（供 PushBatch 快速寻址）。 */
    std::unordered_map<std::string, uint64_t> session_to_conn_;
    /** 二级索引：player_id -> connection_id（检测同玩家顶号/重连接管）。 */
    std::unordered_map<uint64_t, uint64_t> player_to_conn_;
};

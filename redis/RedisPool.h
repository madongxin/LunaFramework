#pragma once

/**
 * @file RedisPool.h
 * @brief hiredis 连接池：Acquire/Lease RAII，供 SessionStore Lua 复用
 *
 * 每个 RedisClient 非线程安全；Lease 保证同时仅一个调用方持有。
 * Shutdown 后旧 Lease 不得把连接放回新池（generation 校验）。
 */

#include "RedisClient.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct RedisPoolState {
    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::unique_ptr<RedisClient>> owned;
    std::vector<RedisClient *> free;
    std::string host;
    std::string password;
    int port = 6379;
    bool ready = false;
    bool closing = false;
    uint64_t generation = 0;
    int active = 0;
};

/** RAII 租约：析构时若 generation 匹配则还池。 */
class RedisLease {
public:
    RedisLease() = default;
    RedisLease(std::shared_ptr<RedisPoolState> st, RedisClient *c, uint64_t generation);
    ~RedisLease();
    RedisLease(const RedisLease &) = delete;
    RedisLease &operator=(const RedisLease &) = delete;
    RedisLease(RedisLease &&o) noexcept;
    RedisLease &operator=(RedisLease &&o) noexcept;

    RedisClient *get() const { return client_; }
    RedisClient *operator->() const { return client_; }
    explicit operator bool() const { return client_ != nullptr; }

private:
    void Release();
    std::shared_ptr<RedisPoolState> state_;
    RedisClient *client_ = nullptr;
    uint64_t generation_ = 0;
};

/** 调用方实际用到的方法。默认对象仍由 Instance 返回。 */
class IRedisPool {
public:
    virtual ~IRedisPool() = default;
    virtual bool Init(const std::string &host, int port, const std::string &password,
                      int pool_size = 8) = 0;
    virtual void Shutdown() = 0;
    virtual void Shutdown(std::chrono::milliseconds deadline) = 0;
    virtual bool ready() const = 0;
    virtual int active_leases() const = 0;
    virtual uint64_t generation() const = 0;
    virtual RedisLease Acquire(int timeout_ms = 3000) = 0;
};

class RedisPool final : public IRedisPool {
public:
    using PoolState = RedisPoolState;
    using Lease = RedisLease;

    /** 进程单例 */
    static RedisPool &Instance();

    bool Init(const std::string &host, int port, const std::string &password,
              int pool_size = 8) override;
    // 仅供测试使用
    /** 测试注入已构造的客户端，不在 Init 里连真实 Redis。调用前应 Shutdown。 */
    bool InitWithClientsForTest(std::vector<std::unique_ptr<RedisClient>> clients);
    /** 立即进入 CLOSING，等待租约归还并 Disconnect */
    void Shutdown() override;
    void Shutdown(std::chrono::milliseconds deadline) override;
    bool ready() const override;
    int active_leases() const override;
    uint64_t generation() const override;

    /** 借出一条连接；超时返回空 Lease */
    Lease Acquire(int timeout_ms = 3000) override;

private:
    friend class RedisLease;
    RedisPool() = default;
    static void ReturnToState(const std::shared_ptr<PoolState> &st, RedisClient *c, uint64_t gen);

    mutable std::mutex life_mu_;
    std::shared_ptr<PoolState> state_;
    uint64_t next_generation_ = 0;
};

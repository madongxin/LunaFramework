#pragma once

/**
 * @file IServiceRegistry.h
 * @brief 转包含发现契约，并保留进程内 StaticServiceRegistry。
 *
 * 抽象接口在 interfaces/IServiceRegistry.h。这里的同名头仍先被搜到，
 * 这样现有 #include "IServiceRegistry.h" 还能看到 StaticServiceRegistry。
 */

#include "../../interfaces/IServiceRegistry.h"

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

/** 静态配置 + 进程内注册（etcd 可选；生产勿走 etcd v2）。 */
class StaticServiceRegistry : public IServiceRegistry {
public:
    static StaticServiceRegistry &Get();

    void SetStatic(const std::string &service, std::vector<ServiceInstance> instances);
    void SetStaticAddrs(const std::string &service, const std::vector<std::string> &addrs,
                        const std::vector<std::string> &instance_ids = {});

    bool RegisterInstance(const ServiceInstance &inst, int ttl_sec = 30) override;
    bool UnregisterInstance(const std::string &service, const std::string &instance_id) override;
    bool SetInstanceStatus(const std::string &service, const std::string &instance_id,
                           const std::string &status) override;
    bool Discover(const std::string &service, std::vector<ServiceInstance> *out) override;
    bool DiscoverAddrs(const std::string &service, std::vector<std::string> *addrs) override;

    /** 续租（进程内 lease）；ttl_sec>0 */
    bool RenewInstance(const std::string &service, const std::string &instance_id, int ttl_sec);

    /** 含 DRAINING，供运维/调试 */
    bool DiscoverAll(const std::string &service, std::vector<ServiceInstance> *out);

private:
    StaticServiceRegistry() = default;
    void PurgeExpiredUnlocked();
    std::mutex mu_;
    std::unordered_map<std::string, std::vector<ServiceInstance>> by_service_;
};

/** 全局入口：静态为主；etcd v2 不得成为生产 Active 实现。 */
class ServiceRegistryFacade {
public:
    static ServiceRegistryFacade &Get();
    IServiceRegistry &Active();
    void UseStaticOnly(bool v) { static_only_ = v; }

private:
    bool static_only_ = true;
};

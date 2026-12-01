#pragma once

/**
 * @file IServiceRegistry.h
 * @brief 服务注册发现接口。Static 实现留在 runtime/discovery。
 *
 * 业务禁止直接依赖硬编码地址列表；etcd 可选，静态 *_addrs 经本接口回落。
 */
#include <cstdint>
#include <string>
#include <vector>

/** 服务发现抽象：业务禁止直接依赖硬编码地址列表。 */
class IServiceRegistry {
public:
    virtual ~IServiceRegistry() = default;

    struct ServiceInstance {
        std::string service;  // service_name
        std::string instance_id;
        std::string address;  // advertise_addr host:port（必须可路由）
        int port = 0;
        std::string protocol = "baidu_std";
        std::string version;
        int capacity = 0;
        std::string status;  // UP / DRAINING / DOWN
        std::string lease_id;
        std::string metadata;
        /** 0 = 永不过期；>0 为绝对毫秒时间戳（RegisterInstance ttl） */
        int64_t expire_at_ms = 0;
    };

    /** 注册实例；ttl_sec>0 时设置绝对过期。 */
    virtual bool RegisterInstance(const ServiceInstance &inst, int ttl_sec = 30) = 0;
    /** 注销实例。 */
    virtual bool UnregisterInstance(const std::string &service, const std::string &instance_id) = 0;
    /** 更新状态：UP / DRAINING / DOWN。 */
    virtual bool SetInstanceStatus(const std::string &service, const std::string &instance_id,
                                   const std::string &status) = 0;
    /** 默认只返回 UP（不含 DRAINING/DOWN） */
    virtual bool Discover(const std::string &service, std::vector<ServiceInstance> *out) = 0;
    virtual bool DiscoverAddrs(const std::string &service, std::vector<std::string> *addrs) = 0;
};

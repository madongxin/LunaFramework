/**
 * @file LogicFailoverGuard.cpp
 * @brief GameLogic 突然宕机熔断隔离、防风暴刷新与故障切换选主实现
 */

#include "LogicFailoverGuard.h"

#include "Logging.h"

#include <algorithm>
#include <chrono>
#include <mutex>

int64_t LogicFailoverGuard::NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

LogicFailoverGuard &LogicFailoverGuard::Instance() {
    static LogicFailoverGuard inst;
    return inst;
}

void LogicFailoverGuard::Configure(uint32_t failure_threshold, int64_t quarantine_ms,
                                   int64_t refresh_cooldown_ms) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    failure_threshold_ = failure_threshold > 0 ? failure_threshold : 1;
    quarantine_ms_ = quarantine_ms > 0 ? quarantine_ms : 1000;
    refresh_cooldown_ms_ = refresh_cooldown_ms >= 0 ? refresh_cooldown_ms : 0;
}

void LogicFailoverGuard::SetOnQuarantineRefreshFn(RefreshCallback cb) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    on_refresh_ = std::move(cb);
}

LogicFailoverReport LogicFailoverGuard::ReportRpcFailure(const std::string &instance_id,
                                                         int32_t error_code, int64_t now_ms) {
    LogicFailoverReport rep;
    if (instance_id.empty())
        return rep;

    const int64_t now = now_ms > 0 ? now_ms : NowMs();
    RefreshCallback cb;
    {
        std::unique_lock<std::shared_mutex> lk(mu_);
        Entry &e = states_[instance_id];
        const bool was_quarantined = e.quarantined_until_ms > now;
        ++e.consecutive_failures;
        ++e.total_failures;
        e.last_error_code = error_code;
        e.last_failure_ms = now;
        rep.consecutive_failures = e.consecutive_failures;

        if (e.consecutive_failures >= failure_threshold_) {
            e.quarantined_until_ms = now + quarantine_ms_;
            rep.quarantined = true;
            rep.newly_quarantined = !was_quarantined;
            if (on_refresh_ && (last_refresh_ms_ == 0 || now - last_refresh_ms_ >= refresh_cooldown_ms_)) {
                last_refresh_ms_ = now;
                cb = on_refresh_;
                rep.triggered_refresh = true;
            }
        }
    }

    if (rep.newly_quarantined) {
        LOG_ERROR << "LogicFailoverGuard quarantined dead gamelogic=" << instance_id
                  << " failures=" << rep.consecutive_failures << " err_code=" << error_code
                  << " quarantine_ms=" << quarantine_ms_;
    }
    if (cb) {
        cb(instance_id);
    }
    return rep;
}

void LogicFailoverGuard::ReportRpcSuccess(const std::string &instance_id) {
    if (instance_id.empty())
        return;
    std::unique_lock<std::shared_mutex> lk(mu_);
    auto it = states_.find(instance_id);
    if (it == states_.end())
        return;
    const bool was_quarantined = it->second.quarantined_until_ms > 0;
    it->second.consecutive_failures = 0;
    it->second.quarantined_until_ms = 0;
    if (was_quarantined) {
        LOG_INFO << "LogicFailoverGuard recovered gamelogic=" << instance_id;
    }
}

bool LogicFailoverGuard::IsQuarantined(const std::string &instance_id, int64_t now_ms) const {
    if (instance_id.empty())
        return false;
    const int64_t now = now_ms > 0 ? now_ms : NowMs();
    std::shared_lock<std::shared_mutex> lk(mu_);
    auto it = states_.find(instance_id);
    if (it == states_.end())
        return false;
    return it->second.quarantined_until_ms > now;
}

std::string LogicFailoverGuard::PickHealthyFallback(const std::string &dead_instance_id,
                                                    const std::vector<std::string> &candidates,
                                                    int64_t now_ms) const {
    const int64_t now = now_ms > 0 ? now_ms : NowMs();
    std::shared_lock<std::shared_mutex> lk(mu_);
    for (const auto &c : candidates) {
        if (c.empty() || c == dead_instance_id)
            continue;
        auto it = states_.find(c);
        if (it != states_.end() && it->second.quarantined_until_ms > now)
            continue;
        return c;
    }
    return {};
}

std::vector<LogicInstanceHealth> LogicFailoverGuard::Snapshot(int64_t now_ms) const {
    const int64_t now = now_ms > 0 ? now_ms : NowMs();
    std::shared_lock<std::shared_mutex> lk(mu_);
    std::vector<LogicInstanceHealth> out;
    out.reserve(states_.size());
    for (const auto &kv : states_) {
        LogicInstanceHealth h;
        h.instance_id = kv.first;
        h.consecutive_failures = kv.second.consecutive_failures;
        h.total_failures = kv.second.total_failures;
        h.last_error_code = kv.second.last_error_code;
        h.last_failure_ms = kv.second.last_failure_ms;
        h.quarantined_until_ms = kv.second.quarantined_until_ms;
        h.quarantined = kv.second.quarantined_until_ms > now;
        out.push_back(std::move(h));
    }
    std::sort(out.begin(), out.end(),
              [](const LogicInstanceHealth &a, const LogicInstanceHealth &b) {
                  return a.instance_id < b.instance_id;
              });
    return out;
}

void LogicFailoverGuard::ResetForTest() {
    std::unique_lock<std::shared_mutex> lk(mu_);
    failure_threshold_ = 3;
    quarantine_ms_ = 5000;
    refresh_cooldown_ms_ = 1000;
    last_refresh_ms_ = 0;
    on_refresh_ = nullptr;
    states_.clear();
}

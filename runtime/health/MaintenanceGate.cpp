/**
 * @file MaintenanceGate.cpp
 * @brief 停服维护模式门禁与白名单实现
 */

#include "MaintenanceGate.h"

#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <sstream>

namespace {

bool EnvTruthy(const char *name) {
    const char *v = std::getenv(name);
    return v && (v[0] == '1' || v[0] == 'y' || v[0] == 'Y' || v[0] == 't' || v[0] == 'T');
}

}  // namespace

MaintenanceGate &MaintenanceGate::Instance() {
    static MaintenanceGate inst;
    return inst;
}

MaintenanceGate::MaintenanceGate() {
    enabled_ = EnvTruthy("LUNASERVER_MAINTENANCE_MODE");
    allow_reconnect_ = EnvTruthy("LUNASERVER_MAINTENANCE_ALLOW_RECONNECT");
    if (const char *n = std::getenv("LUNASERVER_MAINTENANCE_NOTICE")) {
        if (*n)
            notice_ = n;
    }
    if (const char *eta = std::getenv("LUNASERVER_MAINTENANCE_ETA_SEC")) {
        if (*eta)
            eta_unix_sec_ = std::strtoll(eta, nullptr, 10);
    }
    if (const char *wl = std::getenv("LUNASERVER_MAINTENANCE_WHITELIST")) {
        std::istringstream is(wl);
        std::string tok;
        while (std::getline(is, tok, ',')) {
            const uint64_t pid = std::strtoull(tok.c_str(), nullptr, 10);
            if (pid > 0)
                whitelist_.insert(pid);
        }
    }
}

void MaintenanceGate::SetMaintenance(bool enabled, const std::string &notice, int64_t eta_unix_sec,
                                     bool allow_reconnect) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    enabled_ = enabled;
    if (!notice.empty())
        notice_ = notice;
    eta_unix_sec_ = eta_unix_sec;
    allow_reconnect_ = allow_reconnect;
}

void MaintenanceGate::SetWhitelist(const std::unordered_set<uint64_t> &players) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    whitelist_ = players;
}

void MaintenanceGate::AddWhitelistPlayer(uint64_t player_id) {
    if (player_id == 0)
        return;
    std::unique_lock<std::shared_mutex> lk(mu_);
    whitelist_.insert(player_id);
}

void MaintenanceGate::RemoveWhitelistPlayer(uint64_t player_id) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    whitelist_.erase(player_id);
}

std::string MaintenanceGate::BuildRejectMessageLocked() const {
    if (notice_.empty())
        return "server under maintenance";
    return notice_;
}

bool MaintenanceGate::AllowLogin(uint64_t player_id, std::string *reject_msg) const {
    std::shared_lock<std::shared_mutex> lk(mu_);
    if (!enabled_)
        return true;
    if (player_id != 0 && whitelist_.count(player_id) > 0)
        return true;
    if (reject_msg)
        *reject_msg = BuildRejectMessageLocked();
    return false;
}

bool MaintenanceGate::AllowReconnect(uint64_t player_id, std::string *reject_msg) const {
    std::shared_lock<std::shared_mutex> lk(mu_);
    if (!enabled_ || allow_reconnect_)
        return true;
    if (player_id != 0 && whitelist_.count(player_id) > 0)
        return true;
    if (reject_msg)
        *reject_msg = BuildRejectMessageLocked();
    return false;
}

bool MaintenanceGate::IsEnabled() const {
    std::shared_lock<std::shared_mutex> lk(mu_);
    return enabled_;
}

MaintenanceSnapshot MaintenanceGate::Snapshot() const {
    std::shared_lock<std::shared_mutex> lk(mu_);
    MaintenanceSnapshot s;
    s.enabled = enabled_;
    s.allow_reconnect = allow_reconnect_;
    s.eta_unix_sec = eta_unix_sec_;
    s.notice = notice_;
    s.whitelist_players.assign(whitelist_.begin(), whitelist_.end());
    std::sort(s.whitelist_players.begin(), s.whitelist_players.end());
    return s;
}

void MaintenanceGate::ResetForTest() {
    std::unique_lock<std::shared_mutex> lk(mu_);
    enabled_ = false;
    allow_reconnect_ = false;
    eta_unix_sec_ = 0;
    notice_ = "server under maintenance";
    whitelist_.clear();
}

/**
 * @file NodeDrainController.cpp
 * @brief 节点平滑排空状态机实现
 */

#include "NodeDrainController.h"

#include "Logging.h"
#include "ServiceHealth.h"

#include <chrono>
#include <thread>

namespace {

int64_t NowUnixMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

}  // namespace

NodeDrainController &NodeDrainController::Instance() {
    static NodeDrainController inst;
    return inst;
}

void NodeDrainController::SetActiveCountFn(ActiveCountFn fn) {
    std::lock_guard<std::mutex> lk(mu_);
    active_count_fn_ = std::move(fn);
}

void NodeDrainController::SetOnDrainStartFn(OnDrainStartFn fn) {
    std::lock_guard<std::mutex> lk(mu_);
    on_drain_start_fn_ = std::move(fn);
}

void NodeDrainController::BeginDrain(const std::string &reason, int timeout_sec) {
    if (timeout_sec < 0)
        timeout_sec = 0;
    if (timeout_sec > 300)
        timeout_sec = 300;

    OnDrainStartFn hook;
    bool first_transition = false;
    const int64_t now = NowUnixMs();
    const int64_t deadline = now + static_cast<int64_t>(timeout_sec) * 1000;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (state_ == NodeDrainState::Idle) {
            state_ = NodeDrainState::Draining;
            reason_ = reason.empty() ? "manual_drain" : reason;
            started_unix_ms_ = now;
            deadline_unix_ms_ = deadline;
            hook = on_drain_start_fn_;
            first_transition = true;
        } else if (state_ == NodeDrainState::Draining && deadline < deadline_unix_ms_) {
            deadline_unix_ms_ = deadline;
        }
    }

    ServiceHealth::Instance().SetDraining(true);
    ServiceHealth::Instance().SetReady(false);

    if (first_transition) {
        LOG_WARN << "NodeDrainController begin drain reason=" << reason
                 << " timeout_sec=" << timeout_sec;
        if (hook)
            hook(reason);
    }
}

bool NodeDrainController::CancelDrain() {
    std::lock_guard<std::mutex> lk(mu_);
    if (state_ == NodeDrainState::Idle)
        return false;
    state_ = NodeDrainState::Idle;
    reason_.clear();
    started_unix_ms_ = 0;
    deadline_unix_ms_ = 0;
    ServiceHealth::Instance().SetDraining(false);
    ServiceHealth::Instance().SetReady(true);
    LOG_WARN << "NodeDrainController drain cancelled; service marked ready again";
    return true;
}

bool NodeDrainController::WaitUntilDrained(int poll_ms) {
    if (poll_ms < 10)
        poll_ms = 10;
    while (true) {
        ActiveCountFn probe;
        int64_t deadline = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (state_ == NodeDrainState::Drained)
                return true;
            if (state_ == NodeDrainState::Idle)
                return true;
            probe = active_count_fn_;
            deadline = deadline_unix_ms_;
        }

        const size_t active = probe ? probe() : 0;
        if (active == 0) {
            std::lock_guard<std::mutex> lk(mu_);
            state_ = NodeDrainState::Drained;
            LOG_INFO << "NodeDrainController drained cleanly (active=0)";
            return true;
        }
        const int64_t now = NowUnixMs();
        if (now >= deadline) {
            LOG_WARN << "NodeDrainController drain timeout reached with active=" << active;
            return false;
        }
        const int64_t remain = deadline - now;
        const int64_t sleep_ms = remain < poll_ms ? remain : poll_ms;
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
    }
}

NodeDrainSnapshot NodeDrainController::Snapshot() const {
    NodeDrainSnapshot s;
    ActiveCountFn probe;
    {
        std::lock_guard<std::mutex> lk(mu_);
        s.state = state_;
        s.reason = reason_;
        s.started_unix_ms = started_unix_ms_;
        s.deadline_unix_ms = deadline_unix_ms_;
        probe = active_count_fn_;
    }
    s.active_count = probe ? probe() : 0;
    s.drained = (s.state == NodeDrainState::Drained) ||
                (s.state == NodeDrainState::Draining && s.active_count == 0);
    return s;
}

const char *NodeDrainController::StateName(NodeDrainState st) {
    switch (st) {
    case NodeDrainState::Idle:
        return "IDLE";
    case NodeDrainState::Draining:
        return "DRAINING";
    case NodeDrainState::Drained:
        return "DRAINED";
    }
    return "UNKNOWN";
}

void NodeDrainController::ResetForTest() {
    std::lock_guard<std::mutex> lk(mu_);
    state_ = NodeDrainState::Idle;
    reason_.clear();
    started_unix_ms_ = 0;
    deadline_unix_ms_ = 0;
    active_count_fn_ = nullptr;
    on_drain_start_fn_ = nullptr;
}

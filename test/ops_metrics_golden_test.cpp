/**
 * OpsMetrics::PrometheusText 的黄金内容是排序后的 # HELP、# TYPE 和指标名。
 * 数值不参与对比。另锁住 IncTcpConnect 让 lunaserver_tcp_connect_total 加 1。
 */
#include "OpsMetrics.h"
#include "GroupedPushTiming.h"
#include "CombatMetrics.h"
#include "AoiVelocityMetrics.h"
#include "SafeWriteMetrics.h"
#include "AoiPublishMetrics.h"
#include "DispatchTiming.h"
#include "SendPressure.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <string>

namespace {

std::string MetricName(const std::string &line) {
    std::string rest = line;
    if (rest.compare(0, 7, "# HELP ") == 0)
        rest = rest.substr(7);
    else if (rest.compare(0, 7, "# TYPE ") == 0)
        rest = rest.substr(7);
    const std::size_t cut = rest.find_first_of(" {");
    if (cut != std::string::npos)
        rest.resize(cut);
    return rest;
}

std::set<std::string> Keys(const std::string &text) {
    std::set<std::string> keys;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty())
            continue;
        if (line.compare(0, 7, "# HELP ") == 0 || line.compare(0, 7, "# TYPE ") == 0) {
            const std::string name = MetricName(line);
            keys.insert(line.substr(0, line.compare(0, 7, "# HELP ") == 0 ? 7 : 7) + name);
            continue;
        }
        if (line[0] == '#')
            continue;
        keys.insert(MetricName(line));
    }
    return keys;
}

bool ValueOf(const std::string &text, const char *name, uint64_t *out) {
    const std::string key(name);
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (line.compare(0, key.size(), key) != 0)
            continue;
        if (line.size() > key.size() && line[key.size()] != ' ' && line[key.size()] != '{')
            continue;
        const std::size_t sp = line.rfind(' ');
        if (sp == std::string::npos)
            return false;
        *out = std::strtoull(line.c_str() + sp + 1, nullptr, 10);
        return true;
    }
    return false;
}

std::string Join(const std::set<std::string> &keys) {
    std::string out;
    for (const auto &k : keys) {
        out += k;
        out += '\n';
    }
    return out;
}

}  // namespace

int main(int argc, char **argv) {
    ::unsetenv("LUNASERVER_LOCK_WAIT_METRICS");
    OpsMetrics &metrics = OpsMetrics::Instance();
    const std::string before = metrics.PrometheusText();
    uint64_t base = 0;
    if (!ValueOf(before, "lunaserver_tcp_connect_total", &base)) {
        std::printf("FAIL missing lunaserver_tcp_connect_total\n");
        return 1;
    }
    if (send_pressure::Refuse(send_pressure::NormalCap))
        return 1;
    send_pressure::Reject(true, false);
    metrics.IncTcpConnect();
    combat_metrics::skill_requests.fetch_add(2, std::memory_order_relaxed);
    combat_metrics::NoteBuff(true, true, true, 7);
    combat_metrics::NoteBuff(false, false, false, 0);
    dispatch_timing::Begin(0, 8);
    dispatch_timing::Dispatch(dispatch_timing::Skill, 20000);
    dispatch_timing::Begin(0, 1);
    dispatch_timing::Dispatch(dispatch_timing::Move, 20001);
    const auto base_time = dispatch_timing::Clock::time_point{};
    using Ms = std::chrono::milliseconds;
    dispatch_timing::prior_start = base_time;
    dispatch_timing::prior_end = base_time + Ms(40);
    dispatch_timing::NoteOverlap(dispatch_timing::Move, base_time + Ms(15), base_time + Ms(50));
    dispatch_timing::NoteOverlap(dispatch_timing::Move, base_time + Ms(40), base_time + Ms(80));
    if (dispatch_timing::Intersection(base_time, base_time + Ms(40),
                                      base_time + Ms(5), base_time + Ms(20)) != 15000)
        return 1;
    combat_metrics::times[combat_metrics::Resolve].Add(20000);
    combat_metrics::times[combat_metrics::Resolve].Add(20001);
    aoi_publish::Drain(45, true);
    aoi_publish::Drain(151, false);
    safe_write::Attempt("throttle");
    safe_write::Attempt("logout");
    safe_write::Attempt(nullptr);
    safe_write::Result(false, true);
    safe_write::Result(false, false);
    safe_write::Result(true, false);
    aoi_velocity::candidate.fetch_add(2, std::memory_order_relaxed);
    grouped_push::times[grouped_push::Publisher][grouped_push::Rpc].Note(784);
    const std::string after = metrics.PrometheusText();
    if (after.find("overlap_us_total{prior=\"release_skill\",kind=\"move\"} 25000\n") == std::string::npos ||
        after.find("overlap_samples_total{prior=\"release_skill\",kind=\"move\"} 1\n") == std::string::npos)
        return 1;
    if (after.find("grouped_push_ns_total{path=\"publisher\",stage=\"rpc\"} 784\n") == std::string::npos ||
        after.find("grouped_push_samples_total{path=\"publisher\",stage=\"rpc\"} 1\n") == std::string::npos)
        return 1;
    if (after.find("lunaserver_aoi_velocity_candidate_total 2\n") == std::string::npos)
        return 1;
    if (after.find("lunaserver_aoi_velocity_deferred_total 0\n") == std::string::npos)
        return 1;
    if (after.find("lunaserver_safe_write_throttle_total 1\n") == std::string::npos)
        return 1;
    if (after.find("lunaserver_safe_write_logout_total 1\n") == std::string::npos)
        return 1;
    if (after.find("lunaserver_safe_write_other_total 1\n") == std::string::npos)
        return 1;
    if (after.find("lunaserver_safe_write_skipped_total 1\n") == std::string::npos)
        return 1;
    if (after.find("lunaserver_safe_write_ok_total 1\n") == std::string::npos)
        return 1;
    if (after.find("lunaserver_safe_write_failed_total 1\n") == std::string::npos)
        return 1;
    if (after.find("lunaserver_aoi_publish_drains_total 2\n") == std::string::npos)
        return 1;
    if (after.find("lunaserver_aoi_publish_pressure_total 1\n") == std::string::npos)
        return 1;
    if (after.find("lunaserver_aoi_publish_oldest_ms_total 196\n") == std::string::npos)
        return 1;
    if (after.find("combat_stage_samples_total{stage=\"resolve\"} 2\n") == std::string::npos ||
        after.find("combat_stage_us_total{stage=\"resolve\"} 40001\n") == std::string::npos ||
        after.find("combat_stage_over_20ms_total{stage=\"resolve\"} 1\n") == std::string::npos)
        return 1;
    if (after.find("dispatch_prior_total{kind=\"release_skill\"} 1\n") == std::string::npos ||
        after.find("dispatch_over_20ms_total{kind=\"release_skill\",stage=\"queue\"} 0\n") == std::string::npos ||
        after.find("dispatch_depth_peak{shard=\"0\"} 8\n") == std::string::npos)
        return 1;
    if (after.find("buff_recipients_total{target=\"monster\",action=\"refresh\"} 7\n") == std::string::npos ||
        after.find("buff_events_total{target=\"player\",action=\"remove\"} 1\n") == std::string::npos)
        return 1;
    if (after.find("socket_refused_total{reason=\"normal_cap\"} 1\n") == std::string::npos ||
        after.find("gateway_push_rejected_total{reliable=\"1\",aoi=\"0\"} 1\n") == std::string::npos)
        return 1;
    uint64_t requests = 0;
    if (!ValueOf(after, "lunaserver_combat_skill_requests_total", &requests) || requests != 2)
        return 1;
    uint64_t next = 0;
    if (!ValueOf(after, "lunaserver_tcp_connect_total", &next) || next != base + 1) {
        std::printf("FAIL tcp_connect %llu -> %llu\n", static_cast<unsigned long long>(base),
                    static_cast<unsigned long long>(next));
        return 1;
    }
    const std::set<std::string> keys = Keys(after);
    if (keys != Keys(before)) {
        std::printf("FAIL metric names changed after IncTcpConnect\n");
        return 1;
    }
    const std::string body = Join(keys);
    const char *path = "test/data/ops_metrics_prometheus_keys.txt";
    if (argc > 1 && std::string(argv[1]) == "dump") {
        std::printf("%s", body.c_str());
        return 0;
    }
    std::ifstream in(path);
    if (!in) {
        std::printf("FAIL missing %s\n", path);
        return 1;
    }
    std::ostringstream got;
    got << in.rdbuf();
    if (got.str() != body) {
        std::printf("FAIL prometheus keys differ\n");
        return 1;
    }
    std::printf("OK ops_metrics_golden names=%zu\n", keys.size());
    return 0;
}

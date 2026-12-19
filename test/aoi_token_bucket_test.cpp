/**
 * @file aoi_token_bucket_test.cpp
 * @brief P0-02 确定性虚拟时钟单元测试：平滑令牌桶预算守恒、突发上限、跨秒控制帧记账、
 *        精确 wait_ms 重调度与近远层公平性验证。
 */

#include "AoiMoveCoalesceLedger.h"
#include "NearMoveStats.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <set>
#include <vector>

namespace {

int g_fails = 0;

void Expect(bool cond, const char *msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        ++g_fails;
    }
}

void ClearEnv() {
    unsetenv("LUNASERVER_EGRESS_ENFORCE");
    unsetenv("LUNASERVER_EGRESS_RETRANS_RESERVE_PERCENT");
    unsetenv("LUNASERVER_EGRESS_MOVE_FLOOR_PERCENT");
    unsetenv("LUNASERVER_AOI_V2_LAYERS");
    unsetenv("LUNASERVER_AOI_V2_FAR_INTERVAL_MS");
    AoiMoveCoalesceLedger::ResetEgressBudgetCacheForTest();
}

// 1. 预算守恒与瞬时突发上限（60s 虚拟时钟）
void Test1_ConservationAndBurstCap() {
    ClearEnv();
    setenv("LUNASERVER_EGRESS_ENFORCE", "1", 1);
    setenv("LUNASERVER_EGRESS_RETRANS_RESERVE_PERCENT", "5", 1);
    setenv("LUNASERVER_EGRESS_MOVE_FLOOR_PERCENT", "20", 1);

    AoiMoveCoalesceLedger ledger;
    ledger.SetEnforceByteBudget(true);
    const int B = 1381;  // 线上 200 机器人单连接预算口径
    const int ceiling = B * 95 / 100;  // 1311 B/s
    const int64_t t0 = 100000;
    int64_t total_wire = 0;
    int max_single_frame_wire = 0;
    int64_t max_wait_ms = 0;

    for (int step = 0; step < 300; ++step) {  // 60s @ 200ms
        const int64_t now = t0 + step * 200;
        for (uint64_t id = 1; id <= 40; ++id)
            ledger.Offer(id, static_cast<uint64_t>(step + 1), now, 1);
        int64_t wait_ms = 0;
        auto picked = ledger.Pick(now, B, kAoiMoveEventBytes, 40, &wait_ms);
        if (picked.empty()) {
            if (wait_ms > max_wait_ms)
                max_wait_ms = wait_ms;
            continue;
        }
        const int payload = static_cast<int>(picked.size()) * kAoiMoveEventBytes;
        const int wire = payload + kOnWireHeaderBytes;
        if (wire > max_single_frame_wire)
            max_single_frame_wire = wire;
        total_wire += wire;
        ledger.NoteParked(picked);
        ledger.NoteKernelWrite(picked, now, payload);
    }
    // 60s 总线上字节必须严格守恒在 ceiling * 60 + 单次突发上限内
    const int64_t max_expected = static_cast<int64_t>(ceiling) * 60 + ceiling;
    Expect(total_wire <= max_expected, "60s total wire conserves ceiling budget");
    // 单帧突发不得接近整秒 1311B（平滑令牌桶应控制在 ~500ms 突发上限内）
    Expect(max_single_frame_wire <= ceiling * 58 / 100,
           "single-frame burst capped near 500ms half-window");
    // 精确 wait_ms 不得再出现旧 1000ms 窗口的 800ms 长休眠
    Expect(max_wait_ms <= 500, "computed wait_ms never stalls for 800ms tumbling remainder");
}

// 2. 跨秒控制帧记账：消除旧 1000ms 窗口边界清零 control_bytes_ 导致的超支
void Test2_CrossWindowControlAccounting() {
    ClearEnv();
    setenv("LUNASERVER_EGRESS_ENFORCE", "1", 1);
    setenv("LUNASERVER_EGRESS_RETRANS_RESERVE_PERCENT", "5", 1);
    setenv("LUNASERVER_EGRESS_MOVE_FLOOR_PERCENT", "0", 1);  // 关闭保底以严格验证共享池上限

    AoiMoveCoalesceLedger ledger;
    ledger.SetEnforceByteBudget(true);
    const int B = 1400;
    const int ceiling = B * 95 / 100;  // 1330 B/s
    const int64_t t0 = 200000;
    int64_t control_wire = 0;
    int64_t move_wire = 0;

    // 模拟控制帧每 100ms 写入 100B 线上流量（约 1000 B/s），MOVE 每 200ms 尝试发送
    for (int tick = 0; tick < 200; ++tick) {  // 20s @ 100ms
        const int64_t now = t0 + tick * 100;
        const int ctrl_payload = 100 - kOnWireHeaderBytes;
        ledger.NoteControlWire(AoiWriteFrame::MoveReply, ctrl_payload, now);
        control_wire += 100;

        if (tick % 2 == 0) {
            for (uint64_t id = 1; id <= 20; ++id)
                ledger.Offer(id, static_cast<uint64_t>(tick + 1), now, 1);
            int64_t wait_ms = 0;
            auto picked = ledger.Pick(now, B, kAoiMoveEventBytes, 20, &wait_ms);
            if (!picked.empty()) {
                const int payload = static_cast<int>(picked.size()) * kAoiMoveEventBytes;
                ledger.NoteParked(picked);
                ledger.NoteKernelWrite(picked, now, payload);
                move_wire += payload + kOnWireHeaderBytes;
            }
        }
    }
    const int64_t combined = control_wire + move_wire;
    const int64_t budget_20s = static_cast<int64_t>(ceiling) * 20;
    // 允许 <= 1 秒的初始/尾部余量，绝不能出现旧实现 +36% 的长期超支
    Expect(combined <= budget_20s + ceiling,
           "control + move combined wire respects ceiling without cross-window overshoot");
    Expect(move_wire > 0, "remaining headroom after control is still utilized by move");
}

// 3. 精确 wait_ms 与近远层公平轮转
void Test3_PreciseWaitAndNearFarFairness() {
    ClearEnv();
    setenv("LUNASERVER_EGRESS_ENFORCE", "1", 1);
    setenv("LUNASERVER_EGRESS_RETRANS_RESERVE_PERCENT", "5", 1);
    setenv("LUNASERVER_EGRESS_MOVE_FLOOR_PERCENT", "20", 1);

    AoiMoveCoalesceLedger ledger;
    ledger.SetEnforceByteBudget(true);
    const int B = 600;  // 紧预算：ceiling = 570 B/s，每 ~210ms 仅够 1 人
    const int64_t t0 = 300000;

    // 2 个近层 + 2 个远层实体
    ledger.Offer(1, 1, t0, 1);
    ledger.Offer(2, 1, t0, 1);
    ledger.Offer(101, 1, t0, 0);
    ledger.Offer(102, 1, t0, 0);

    int64_t wait_ms = 0;
    auto first = ledger.Pick(t0, B, kAoiMoveEventBytes, 10, &wait_ms);
    Expect(!first.empty(), "initial burst picks at least one entity");
    const int p0 = static_cast<int>(first.size()) * kAoiMoveEventBytes;
    ledger.NoteParked(first);
    ledger.NoteKernelWrite(first, t0, p0);

    // 紧接着消耗完令牌后，再按 200ms 推进，验证 wait_ms 精准且远近层均能获得发送机会
    std::set<uint64_t> sent_near, sent_far;
    for (const auto &s : first) {
        if (s.entity_id < 100)
            sent_near.insert(s.entity_id);
        else
            sent_far.insert(s.entity_id);
    }

    int64_t max_budget_wait = 0;
    for (int step = 1; step <= 40; ++step) {
        const int64_t now = t0 + step * 200;
        for (uint64_t id : {1ULL, 2ULL, 101ULL, 102ULL})
            ledger.Offer(id, static_cast<uint64_t>(step + 1), now, id < 100 ? 1 : 0);
        int64_t w = 0;
        auto p = ledger.Pick(now, B, kAoiMoveEventBytes, 10, &w);
        if (p.empty()) {
            if (w > max_budget_wait)
                max_budget_wait = w;
            continue;
        }
        for (const auto &s : p) {
            if (s.entity_id < 100)
                sent_near.insert(s.entity_id);
            else
                sent_far.insert(s.entity_id);
        }
        ledger.NoteParked(p);
        ledger.NoteKernelWrite(p, now, static_cast<int>(p.size()) * kAoiMoveEventBytes);
    }
    Expect(max_budget_wait <= 500, "budget wait bounded at <= 500ms");
    Expect(sent_near.size() == 2 && sent_far.size() == 2,
           "both near and far entities receive fair send opportunities");
}

}  // namespace

// 4. P0-02 Phase 2: 战斗突发控制帧合并记账 + 避免 1 人/帧微滴发包
void Test4_ControlBurstCoalescingAndMultiEntityBatching() {
    ClearEnv();
    setenv("LUNASERVER_EGRESS_ENFORCE", "1", 1);
    setenv("LUNASERVER_EGRESS_RETRANS_RESERVE_PERCENT", "5", 1);
    setenv("LUNASERVER_EGRESS_MOVE_FLOOR_PERCENT", "20", 1);

    AoiMoveCoalesceLedger ledger;
    ledger.SetEnforceByteBudget(true);
    const int B = 1381;  // 线上 200 机器人单连接口径
    const int64_t t0 = 500000;
    int frames = 0;
    int events = 0;
    // 模拟每 200ms 一次战斗三连推（Cast/Damage/Buff 各 74B，间隔 1ms 合并成同段）+ 15 个近距实体移动
    for (int step = 0; step < 100; ++step) {
        const int64_t now = t0 + step * 200;
        ledger.NoteControlWire(AoiWriteFrame::Reply, 74, now);
        ledger.NoteControlWire(AoiWriteFrame::Reply, 74, now + 1);
        ledger.NoteControlWire(AoiWriteFrame::Reply, 74, now + 2);
        for (uint64_t id = 1; id <= 15; ++id)
            ledger.Offer(id, static_cast<uint64_t>(step + 1), now, 1);
        int64_t wait_ms = 0;
        auto p = ledger.Pick(now + 5, B, kAoiMoveExtrapEventBytes, 40, &wait_ms);
        if (!p.empty()) {
            ++frames;
            events += static_cast<int>(p.size());
            ledger.NoteParked(p);
            ledger.NoteKernelWrite(p, now + 5, static_cast<int>(p.size()) * kAoiMoveExtrapEventBytes);
        }
    }
    const double avg_per_frame = frames > 0 ? static_cast<double>(events) / frames : 0.0;
    Expect(frames > 0 && avg_per_frame >= 2.5,
           "multi-entity batching avoids 1.17 events/frame micro-dripping");
}

int main() {
    Test1_ConservationAndBurstCap();
    Test2_CrossWindowControlAccounting();
    Test3_PreciseWaitAndNearFarFairness();
    Test4_ControlBurstCoalescingAndMultiEntityBatching();
    if (g_fails != 0) {
        std::cerr << g_fails << " failed\n";
        return 1;
    }
    std::cout << "OK aoi_token_bucket_test\n";
    return 0;
}

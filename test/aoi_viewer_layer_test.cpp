/**
 * @file aoi_viewer_layer_test.cpp
 * @brief P0-01 确定性单元测试：AOI V2 观察者权威坐标初始化、近远距分层、重分类与版本/切线/重连隔离。
 */

#include "AoiMoveCoalesceLedger.h"
#include "AoiViewerPose.h"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>

namespace {

int g_fails = 0;

void Expect(bool cond, const char *msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        ++g_fails;
    }
}

AoiViewerPoseUpdate MakePose(AoiViewerPoseSource src, float x, float z, uint64_t map_id,
                             uint64_t seq, bool reset_seq = false, uint64_t route_ver = 0) {
    AoiViewerPoseUpdate u;
    u.source = src;
    u.x = x;
    u.z = z;
    u.map_instance_id = map_id;
    u.state_seq = seq;
    u.reset_seq = reset_seq;
    u.route_version = route_ver;
    return u;
}

// 1. 未知坐标兼容路径 + 首次进图坐标初始化
void Test1_UnknownAndEnterMapInit() {
    AoiViewerPose pose;
    AoiLayerDecision dec = AoiLayerDecision::Near;
    // 坐标未知时，即使远距 50m 也必须安全回退为近层 1，并记录 UnknownViewer
    int layer = pose.ClassifyEntityLayer(1001, 2001, true, 50.0f, 0.0f, true, 32.0f, &dec);
    Expect(layer == 1 && dec == AoiLayerDecision::UnknownViewer,
           "unknown viewer falls back to near layer");

    float moved = 0.0f;
    const bool ok = pose.ApplyAuthoritativePose(
        MakePose(AoiViewerPoseSource::EnterMap, 100.0f, 200.0f, 10001, 1, true, 1), 1, &moved);
    Expect(ok && pose.known && moved < 0.0f, "enter_map initializes viewer pose");
    Expect(pose.x == 100.0f && pose.z == 200.0f && pose.map_instance_id == 10001,
           "enter_map stores authoritative coordinates and map");
}

// 2 & 3 & 4. 近距、远距分类与 32 米边界 + 账本 AppendSilence 远层样本验证
void Test2_NearFarAnd32mBoundary() {
    AoiViewerPose pose;
    pose.ApplyAuthoritativePose(
        MakePose(AoiViewerPoseSource::EnterMap, 0.0f, 0.0f, 10001, 1, true), 1);

    AoiLayerDecision dec = AoiLayerDecision::Near;
    // 近距 10m
    Expect(pose.ClassifyEntityLayer(1001, 2001, true, 10.0f, 0.0f, true, 32.0f, &dec) == 1 &&
               dec == AoiLayerDecision::Near,
           "10m entity classified as near");
    // 恰好 32.0m 边界 -> 近层（<= 32m）
    Expect(pose.ClassifyEntityLayer(1001, 2002, true, 32.0f, 0.0f, true, 32.0f, &dec) == 1 &&
               dec == AoiLayerDecision::Near,
           "exact 32m boundary classified as near");
    // 刚超 32m -> 远层
    Expect(pose.ClassifyEntityLayer(1001, 2003, true, 32.05f, 0.0f, true, 32.0f, &dec) == 0 &&
               dec == AoiLayerDecision::Far,
           "32.05m entity classified as far");
    // 远距 60m -> 远层
    Expect(pose.ClassifyEntityLayer(1001, 2004, true, 60.0f, 0.0f, true, 32.0f, &dec) == 0 &&
               dec == AoiLayerDecision::Far,
           "60m entity classified as far");
    // 观察者本人 -> Self / 近层
    Expect(pose.ClassifyEntityLayer(1001, 1001, true, 999.0f, 999.0f, true, 32.0f, &dec) == 1 &&
               dec == AoiLayerDecision::Self,
           "self entity classified as self/near");

    // 联动 AoiMoveCoalesceLedger：远层实体必须出现在 AppendSilence 的 far 样本中
    AoiMoveCoalesceLedger ledger;
    const int64_t t0 = 10000;
    ledger.Offer(2001, 1, t0, pose.ClassifyEntityLayer(1001, 2001, true, 10.0f, 0.0f, true, 32.0f));
    ledger.Offer(2004, 1, t0, pose.ClassifyEntityLayer(1001, 2004, true, 60.0f, 0.0f, true, 32.0f));
    std::vector<int64_t> near_s, far_s;
    ledger.AppendSilence(t0 + 250, &near_s, &far_s);
    Expect(near_s.size() == 1 && far_s.size() == 1 && far_s[0] == 250,
           "AppendSilence produces valid far-layer silence sample");
}

// 5 & 6. 观察者移动后重新分类 & 同实体跨越近远边界
void Test3_ViewerMoveReclassifyAndEntityCrossBoundary() {
    AoiViewerPose pose;
    pose.ApplyAuthoritativePose(
        MakePose(AoiViewerPoseSource::EnterMap, 0.0f, 0.0f, 10001, 1, true), 1);

    AoiMoveCoalesceLedger ledger;
    const int64_t t0 = 20000;
    // 实体 A 在 (10, 0)（初为近层），实体 B 在 (50, 0)（初为远层）
    ledger.Offer(3001, 1, t0, pose.ClassifyEntityLayer(1001, 3001, true, 10.0f, 0.0f, true, 32.0f));
    ledger.Offer(3002, 1, t0, pose.ClassifyEntityLayer(1001, 3002, true, 50.0f, 0.0f, true, 32.0f));

    // 观察者移动到 (55, 0)：实体 A 变为 45m（远层），实体 B 变为 5m（近层）
    float moved = 0.0f;
    Expect(pose.ApplyAuthoritativePose(
               MakePose(AoiViewerPoseSource::Move, 55.0f, 0.0f, 10001, 2, false), 1, &moved),
           "viewer authoritative move accepted");
    Expect(moved > 3000.0f, "moved_dist_sq reflects displacement");

    ledger.UpdateEntityLayer(3001,
                             pose.ClassifyEntityLayer(1001, 3001, true, 10.0f, 0.0f, true, 32.0f));
    ledger.UpdateEntityLayer(3002,
                             pose.ClassifyEntityLayer(1001, 3002, true, 50.0f, 0.0f, true, 32.0f));

    std::vector<int64_t> near_s, far_s;
    ledger.AppendSilence(t0 + 100, &near_s, &far_s);
    Expect(near_s.size() == 1 && far_s.size() == 1,
           "reclassify swaps near/far counts after viewer move");

    // 同一实体 3002 从 (50,0) 移动到 (10,0)（跨过 32m 边界进入远层）
    ledger.Offer(3002, 2, t0 + 150,
                 pose.ClassifyEntityLayer(1001, 3002, true, 10.0f, 0.0f, true, 32.0f));
    near_s.clear();
    far_s.clear();
    ledger.AppendSilence(t0 + 200, &near_s, &far_s);
    Expect(near_s.empty() && far_s.size() == 2,
           "entity crossing near->far boundary updates ledger layer to far");

    // 实体 3002 再移回 (52,0)（跨回近层）
    ledger.Offer(3002, 3, t0 + 250,
                 pose.ClassifyEntityLayer(1001, 3002, true, 52.0f, 0.0f, true, 32.0f));
    near_s.clear();
    far_s.clear();
    ledger.AppendSilence(t0 + 300, &near_s, &far_s);
    Expect(near_s.size() == 1 && far_s.size() == 1,
           "entity crossing far->near boundary updates ledger layer back to near");
}

// 7 & 8 & 9. 重连隔离、切线清除旧地图坐标、旧异步回包拦截、LeaveMap 清除
void Test4_ReconnectSwitchLineAndStaleAsyncGuards() {
    AoiViewerPose pose;
    Expect(pose.ApplyAuthoritativePose(
               MakePose(AoiViewerPoseSource::EnterMap, 100.0f, 100.0f, 10001, 10, true, 1), 5),
           "initial enter_map accepted");

    // 9. 旧异步 MoveRsp（state_seq = 8 < 10）不得覆盖新位置
    Expect(!pose.ApplyAuthoritativePose(
               MakePose(AoiViewerPoseSource::Move, 0.0f, 0.0f, 10001, 8, false), 5),
           "stale state_seq MoveRsp rejected");
    Expect(pose.x == 100.0f && pose.z == 100.0f && pose.state_seq == 10,
           "position unchanged after stale state_seq reject");

    // 8. 切线：map 10001 -> 10002，旧地图坐标清除
    Expect(pose.ApplyRouteSwitch(10002, 2), "route switch clears old map pose");
    Expect(!pose.known && pose.map_instance_id == 10002,
           "viewer_known false immediately after map switch");
    // 旧地图 10001 的迟到 MoveRsp（reset_seq=false）必须被拦截
    Expect(!pose.ApplyAuthoritativePose(
               MakePose(AoiViewerPoseSource::Move, 105.0f, 105.0f, 10001, 11, false), 5),
           "old-map MoveRsp rejected after line switch");
    // 新地图 10002 的 EnterMap 初始化成功
    Expect(pose.ApplyAuthoritativePose(
               MakePose(AoiViewerPoseSource::EnterMap, 300.0f, 400.0f, 10002, 1, true, 2), 5),
           "new-map EnterMap initializes new pose");

    // 7. 重连 / 复用连接：generation 5 -> 6 隔离旧坐标
    pose.ResetForConnection(6);
    Expect(!pose.known && pose.generation == 6, "reconnect resets pose for new generation");
    // 旧代次 gen=5 的异步回包被拦截
    Expect(!pose.ApplyAuthoritativePose(
               MakePose(AoiViewerPoseSource::Move, 305.0f, 405.0f, 10002, 2, false), 5),
           "stale generation pose update rejected");
    // 新代次 gen=6 的 Snapshot 恢复坐标
    Expect(pose.ApplyAuthoritativePose(
               MakePose(AoiViewerPoseSource::Snapshot, 310.0f, 410.0f, 10002, 3, true), 6),
           "new generation snapshot accepted");

    // LeaveMap 清除坐标
    AoiViewerPoseUpdate leave;
    leave.source = AoiViewerPoseSource::LeaveMap;
    leave.clear_only = true;
    Expect(pose.ApplyAuthoritativePose(leave, 6) && !pose.known, "leave_map clears viewer pose");
}

}  // namespace

int main() {
    aoi_layer_metrics::ResetForTest();
    Test1_UnknownAndEnterMapInit();
    Test2_NearFarAnd32mBoundary();
    Test3_ViewerMoveReclassifyAndEntityCrossBoundary();
    Test4_ReconnectSwitchLineAndStaleAsyncGuards();
    if (g_fails != 0) {
        std::cerr << g_fails << " failed\n";
        return 1;
    }
    std::cout << "OK aoi_viewer_layer_test\n";
    return 0;
}

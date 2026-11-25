#pragma once

/**
 * @file MoveSendConfig.h
 * @brief 移动/AOI 出口发送相关环境变量与默认常量读取
 *
 * 供 AoiMoveCoalesceLedger、AoiOutboundOrder、慢客户端策略共用，避免魔法数散落。
 * 阶段 3：解析辅助在 EnvConfig.h；本文件只保留业务 accessor（名字/默认值不变）。
 */

#include "ControlResponseOutbox.h"
#include "EnvConfig.h"

/**
 * 名字: LUNASERVER_SLOW_DEGRADE_MS
 * 默认: 10000；作用: 慢客户端开始降级发送的阈值；实验性: 否（待压测校准）
 */
inline int SlowDegradeMs() { return MoveEnvInt("LUNASERVER_SLOW_DEGRADE_MS", 10000, 1000, 600000); }
/**
 * 名字: LUNASERVER_SLOW_CLEAR_MS
 * 默认: 30000；作用: 慢客户端恢复后清除降级标记的等待；实验性: 否
 */
inline int SlowClearMs() { return MoveEnvInt("LUNASERVER_SLOW_CLEAR_MS", 30000, 1000, 600000); }
/**
 * 名字: LUNASERVER_SLOW_CLOSE_MS
 * 默认: 90000；作用: 持续过慢则断开连接的阈值；实验性: 否
 */
inline int SlowCloseMs() { return MoveEnvInt("LUNASERVER_SLOW_CLOSE_MS", 90000, 1000, 600000); }
/**
 * 名字: LUNASERVER_NEAR_QUOTA_PERCENT
 * 默认: 60；作用: 近层 MOVE 出口配额占比；实验性: 否
 */
inline int NearQuotaPercent() { return MoveEnvInt("LUNASERVER_NEAR_QUOTA_PERCENT", 60, 0, 100); }
/**
 * 名字: LUNASERVER_NEAR_SILENCE_MS
 * 默认: 3000；作用: 近层硬静默上限；实验性: 否
 */
inline int NearHardSilenceMs() { return MoveEnvInt("LUNASERVER_NEAR_SILENCE_MS", 3000, 200, 120000); }
/**
 * 名字: LUNASERVER_FAR_SILENCE_MS
 * 默认: 15000；作用: 远层硬静默上限；实验性: 否
 */
inline int FarHardSilenceMs() { return MoveEnvInt("LUNASERVER_FAR_SILENCE_MS", 15000, 200, 120000); }
/**
 * 名字: LUNASERVER_FAR_MOVE_INTERVAL_MS
 * 默认: 200；作用: 外推打开时远层速度未变的坐标发送间隔；外推关闭时兴趣内约 200ms
 * 实验性: 否（注意：当前代码路径未直接调用 FarMoveIntervalMs，见 REFACTOR_NOTES）
 */
inline int FarMoveIntervalMs() { return MoveEnvInt("LUNASERVER_FAR_MOVE_INTERVAL_MS", 200, 200, 120000); }

/**
 * 名字: LUNASERVER_AOI_EXTRAPOLATE
 * 默认: 开（未设置/空=开；显式 0 关）
 * 作用: AOI 速度外推（P1g@905）；实验性: 否（已验收默认开）
 */
inline bool AoiExtrapolateEnabled() { return EnvFlagDefaultOn("LUNASERVER_AOI_EXTRAPOLATE"); }

/**
 * 名字: LUNASERVER_AOI_V2_RADIUS_CELLS
 * 默认: 未设置=-1（不覆盖图实例半径）；作用: 覆盖 AOI 半径格数（clamp 0..8）
 * 实验性: 是（AOI V2）
 */
inline int AoiV2RadiusOverride() {
    const char *env = std::getenv("LUNASERVER_AOI_V2_RADIUS_CELLS");
    if (!env || !*env)
        return -1;
    int v = std::atoi(env);
    if (v < 0)
        return -1;
    if (v > 8)
        v = 8;
    return v;
}

/**
 * 名字: LUNASERVER_AOI_V2_LAYERS / VISIBLE_SET / HYSTERESIS
 * 默认: 关（恰好 "1" 才开）；作用: AOI V2 分层/可见集/滞回；实验性: 是
 */
inline bool AoiV2Layers() { return AoiV2Flag("LUNASERVER_AOI_V2_LAYERS"); }
inline bool AoiV2VisibleSet() { return AoiV2Flag("LUNASERVER_AOI_V2_VISIBLE_SET"); }
inline bool AoiV2Hysteresis() { return AoiV2Flag("LUNASERVER_AOI_V2_HYSTERESIS"); }
/** 名字: LUNASERVER_AOI_V2_NEAR_METERS；默认: 32；实验性: 是 */
inline int AoiV2NearMeters() { return MoveEnvInt("LUNASERVER_AOI_V2_NEAR_METERS", 32, 1, 512); }
/** 名字: LUNASERVER_AOI_V2_FAR_INTERVAL_MS；默认: 1000；实验性: 是 */
inline int AoiV2FarIntervalMs() { return MoveEnvInt("LUNASERVER_AOI_V2_FAR_INTERVAL_MS", 1000, 200, 120000); }
/** 名字: LUNASERVER_AOI_V2_CAP_SLACK；默认: 8；实验性: 是 */
inline int AoiV2CapSlack() { return MoveEnvInt("LUNASERVER_AOI_V2_CAP_SLACK", 8, 0, 64); }
/** 名字: LUNASERVER_AOI_V2_LEAVE_EXTRA_CELLS；默认: 1；实验性: 是 */
inline int AoiV2LeaveExtraCells() { return MoveEnvInt("LUNASERVER_AOI_V2_LEAVE_EXTRA_CELLS", 1, 0, 4); }

/**
 * 名字: LUNASERVER_AOI_PRESENT_SLICE_N
 * 默认: 64；作用: 呈现线程一次持锁最多处理实体数；实验性: 否（待压测校准）
 */
inline int AoiPresentSliceEntities() { return MoveEnvInt("LUNASERVER_AOI_PRESENT_SLICE_N", 64, 1, 100000); }
/**
 * 名字: LUNASERVER_AOI_PRESENT_SLICE_US
 * 默认: 2000；作用: 呈现线程一次持锁最长微秒；实验性: 否（待压测校准）
 */
inline int AoiPresentSliceUs() { return MoveEnvInt("LUNASERVER_AOI_PRESENT_SLICE_US", 2000, 200, 50000); }
/**
 * 名字: LUNASERVER_AOI_PRESENT_SLICE_PAUSE_US
 * 默认: 200；作用: 两片之间停顿，让 Move 抢锁；实验性: 否（待压测校准）
 */
inline int AoiPresentSlicePauseUs() { return MoveEnvInt("LUNASERVER_AOI_PRESENT_SLICE_PAUSE_US", 200, 0, 5000); }
/**
 * 名字: LUNASERVER_AOI_LEAVE_RETRY_MAX_MS
 * 默认: 600000；作用: LEAVE 未确认最长补发；实验性: 否
 */
inline int AoiLeaveRetryMaxMs() { return MoveEnvInt("LUNASERVER_AOI_LEAVE_RETRY_MAX_MS", 600000, 1000, 3600000); }
/**
 * 名字: LUNASERVER_EXTRAP_KEYFRAME_MS
 * 默认: 4000；作用: 近处移动实体关键帧间隔；实验性: 否（待压测校准）
 */
inline int ExtrapKeyframeMs() { return MoveEnvInt("LUNASERVER_EXTRAP_KEYFRAME_MS", 4000, 3000, 5000); }
/**
 * 名字: LUNASERVER_AOI_FAR_KEYFRAME_MS
 * 默认: 10000；作用: 远处移动实体关键帧间隔（C1）；实验性: 否
 */
inline int ExtrapFarKeyframeMs() {
    return MoveEnvInt("LUNASERVER_AOI_FAR_KEYFRAME_MS", 10000, 3000, 60000);
}
/**
 * 名字: LUNASERVER_EXTRAP_ERROR_CM
 * 默认: 100；作用: 外推误差超过多少厘米才补发；实验性: 否（待压测校准）
 */
inline int ExtrapErrorCm() { return MoveEnvInt("LUNASERVER_EXTRAP_ERROR_CM", 100, 10, 10000); }
/**
 * 名字: LUNASERVER_MOVE_BATCH_MIN
 * 默认: 8；作用: MOVE 批最小事件数；实验性: 否
 */
inline int MoveBatchMinEvents() { return MoveEnvInt("LUNASERVER_MOVE_BATCH_MIN", 8, 1, 40); }

/**
 * 名字: LUNASERVER_EGRESS_ENFORCE
 * 默认: 开；作用: 独立出口预算强制；实验性: 否（正式默认，不依赖 AOI_V2_*）
 */
inline bool EgressEnforce() { return EnvFlagDefaultOn("LUNASERVER_EGRESS_ENFORCE"); }
/**
 * 名字: LUNASERVER_EGRESS_SHARED_CLASS_KBIT
 * 默认: 未设置=0（回退 LUNASERVER_EGRESS_BUDGET_MBPS）；作用: tc 共用游戏类 ceil（kbit）
 * 实验性: 否
 */
inline int EgressSharedClassKbit() {
    const char *env = std::getenv("LUNASERVER_EGRESS_SHARED_CLASS_KBIT");
    if (!env || !*env)
        return 0;
    return MoveEnvInt("LUNASERVER_EGRESS_SHARED_CLASS_KBIT", 0, 1, 1000000);
}
/** 名字: LUNASERVER_EGRESS_HEADROOM_PERCENT；默认: 85；实验性: 否 */
inline int EgressHeadroomPercent() { return MoveEnvInt("LUNASERVER_EGRESS_HEADROOM_PERCENT", 85, 1, 100); }
/** 名字: LUNASERVER_EGRESS_MOVE_FLOOR_PERCENT；默认: 20；实验性: 否 */
inline int EgressMoveFloorPercent() { return MoveEnvInt("LUNASERVER_EGRESS_MOVE_FLOOR_PERCENT", 20, 0, 100); }
/**
 * 名字: LUNASERVER_EGRESS_RETRANS_RESERVE_PERCENT
 * 默认: 5；作用: 重传预留，可用额度乘 (100-该值)%；实验性: 否
 */
inline int EgressRetransReservePercent() {
    return MoveEnvInt("LUNASERVER_EGRESS_RETRANS_RESERVE_PERCENT", 5, 0, 90);
}
/** 名字: LUNASERVER_GATEWAY_INSTANCES；默认: 2；作用: 出口预算按网关实例均分；实验性: 否 */
inline int EgressGatewayInstances() {
    return MoveEnvInt("LUNASERVER_GATEWAY_INSTANCES", 2, 1, 64);
}
/** 名字: LUNASERVER_FRAME_CAP_PRELOGIN；默认: 16KiB；实验性: 否 */
inline int FrameCapPreLogin() { return MoveEnvInt("LUNASERVER_FRAME_CAP_PRELOGIN", 16 * 1024, 1024, 1024 * 1024); }
/** 名字: LUNASERVER_FRAME_CAP_LOGIN；默认: 64KiB；实验性: 否 */
inline int FrameCapLogin() { return MoveEnvInt("LUNASERVER_FRAME_CAP_LOGIN", 64 * 1024, 1024, 4 * 1024 * 1024); }
/** 名字: LUNASERVER_FRAMES_PER_WAKE；默认: 64；实验性: 否 */
inline int FramesPerWake() { return MoveEnvInt("LUNASERVER_FRAMES_PER_WAKE", 64, 1, 1024); }
/**
 * 名字: LUNASERVER_READ_PAUSE_HIGH_PERCENT
 * 默认: 50；作用: 回包队列高水位（相对 Outbox 上限）；经 ReplyQueueHigh 使用；实验性: 否
 */
inline int ReadPauseHighPercent() { return MoveEnvInt("LUNASERVER_READ_PAUSE_HIGH_PERCENT", 50, 1, 100); }
/**
 * 名字: LUNASERVER_READ_PAUSE_LOW_PERCENT
 * 默认: 25；作用: 回包队列低水位；经 ReplyQueueLow 使用；实验性: 否
 */
inline int ReadPauseLowPercent() { return MoveEnvInt("LUNASERVER_READ_PAUSE_LOW_PERCENT", 25, 0, 99); }
/** 名字: LUNASERVER_READ_PAUSE_MAX_MS；默认: 3000；实验性: 否 */
inline int ReadPauseMaxMs() { return MoveEnvInt("LUNASERVER_READ_PAUSE_MAX_MS", 3000, 100, 60000); }

inline bool ReplyQueueHigh(size_t depth, size_t bytes) {
    const size_t high_frames =
        ControlResponseOutbox::kMaxFrames * static_cast<size_t>(ReadPauseHighPercent()) / 100;
    const size_t high_bytes =
        ControlResponseOutbox::kMaxBytes * static_cast<size_t>(ReadPauseHighPercent()) / 100;
    return depth >= high_frames || bytes >= high_bytes;
}

/** 位置帧已因内核未发送队列超过 16KB 停放时，大的可靠帧和快照先别再写进内核。
 *  心跳和请求回包不走这里。512 字节及以下的小帧仍然放行。 */
inline bool DeferBulkWhileKernelParked(bool parked_over_16kb, int nbytes) {
    return parked_over_16kb && nbytes > 512;
}

inline bool ReplyQueueLow(size_t depth, size_t bytes) {
    const size_t low_frames =
        ControlResponseOutbox::kMaxFrames * static_cast<size_t>(ReadPauseLowPercent()) / 100;
    const size_t low_bytes =
        ControlResponseOutbox::kMaxBytes * static_cast<size_t>(ReadPauseLowPercent()) / 100;
    return depth <= low_frames && bytes <= low_bytes;
}

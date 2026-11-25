#pragma once

/**
 * @file AoiMembership.h
 * @brief 统一兴趣集成员判定开关（进入半径 / 离开半径 + 固定 cap）
 *
 * LUNASERVER_AOI_MEMBERSHIP_UNIFIED=1 时 Move/RefreshViewers/sync_pose/SyncVisibleSubject
 * 共用同一套规则；默认关闭。人数上限 AoiUnifiedCap()=200。
 */

#include "EnvConfig.h"

/**
 * 名字: LUNASERVER_AOI_MEMBERSHIP_UNIFIED
 * 默认: 关；作用: Move/RefreshViewers/sync_pose/SyncVisibleSubject 统一兴趣集判定（进入/离开半径 + cap 200）
 * 实验性: 是
 */
inline bool AoiMembershipUnified() { return EnvFlagExact1("LUNASERVER_AOI_MEMBERSHIP_UNIFIED"); }

inline int AoiUnifiedCap() { return 200; }

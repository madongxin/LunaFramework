#pragma once

/**
 * @file AoiEgressBudget.h
 * @brief 出口预算的每秒字节数。
 *
 * 入口仍是 AoiMoveCoalesceLedger::EgressBudgetBytesPerSec 和
 * LegacyBudgetBytesPerSecWholeHost。只读环境配置并写原子缓存，不加锁。
 * 连接账本里按窗口扣字节的判定仍留在 Pick。
 */

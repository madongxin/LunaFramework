#pragma once

/**
 * @file MapPresent.h
 * @brief AOI 呈现推进。
 *
 * 对外入口仍是 MapRuntime::AdvancePresented。
 * SyncPresentedPose、SyncVisibleSubject、SyncSubjectUnified 在调用方已经持有实例锁时改兴趣，自己不加锁。
 * AdvancePresented 里登记表锁和实例锁的范围不动。
 */

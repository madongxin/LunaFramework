#pragma once

/**
 * @file MapLeavePending.h
 * @brief LEAVE / ENTER 补发。
 *
 * 入口仍是 MapRuntime 上的 RememberLeave、RetryPendingLeaves、RetryPendingEnters、NoteAoiWrite。
 * 补发间隔 LeaveRetryGapMs、ViewerLeaveBackoffMs、EnterRetryGapMs 只做算术，自己不加锁。
 * 调用方原来持有的实例锁不动。
 */

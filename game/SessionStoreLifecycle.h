#pragma once

/**
 * @file SessionStoreLifecycle.h
 * @brief 会话生命周期的方法体。
 *
 * AcquireSession、AcquireSessionUnlocked、Login、Logout、BindConnection、
 * MarkDisconnected、Validate、CheckOnline、LoadSession 的声明仍在 SessionStore。
 * AcquireSessionStatus 留在 SessionStore.cpp，调用 AcquireSession。
 */


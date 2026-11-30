#pragma once

/**
 * @file TimeNow.h
 * @brief 两种毫秒时钟。语义不同，不要混用。
 *
 * SteadyNowMs：steady_clock，适合间隔和超时。
 * WallNowMs：system_clock，适合对外展示的墙上时间。
 */

#include <chrono>
#include <cstdint>

inline int64_t SteadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

inline int64_t WallNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

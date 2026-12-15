#pragma once

// 变更与快照使用同一时钟和摘要算法，各自保留请求串的拼接顺序。
#include <cstdint>
#include <string>

namespace asset_store_internal {

int64_t NowSec();
std::string Fnv1aHex(const std::string &s);

}  // namespace asset_store_internal

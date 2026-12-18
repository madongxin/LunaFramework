#pragma once

#include <cstdlib>
#include <cstring>

namespace move_experiment {
// 实验只接受完整的 1。空值、拼写错误或其他值均回到原路径。
inline bool Enabled(const char *name) {
    const char *value = std::getenv(name);
    return value && std::strcmp(value, "1") == 0;
}

inline bool FarTurn() {
    static const bool enabled = Enabled("LUNASERVER_AOI_FAR_TURN");
    return enabled;
}
inline bool NearPriority() {
    static const bool enabled = Enabled("LUNASERVER_AOI_NEAR_PRIORITY");
    return enabled;
}
inline bool CompactReply() {
    static const bool enabled = Enabled("LUNASERVER_MOVE_COMPACT_REPLY");
    return enabled;
}
}  // namespace move_experiment

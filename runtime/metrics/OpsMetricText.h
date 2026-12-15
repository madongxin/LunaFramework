#pragma once

// 仅用于运维指标的文本输出。计数值在各调用点按原顺序读取。
#include <cstdint>
#include <sstream>

namespace ops_metric_text {

inline void Counter(std::ostringstream &os, const char *name, const char *help, uint64_t v) {
    os << "# HELP " << name << " " << help << "\n# TYPE " << name << " counter\n"
       << name << " " << v << "\n\n";
}

inline void Gauge(std::ostringstream &os, const char *name, const char *help, int64_t v) {
    os << "# HELP " << name << " " << help << "\n# TYPE " << name << " gauge\n"
       << name << " " << v << "\n\n";
}

}  // namespace ops_metric_text

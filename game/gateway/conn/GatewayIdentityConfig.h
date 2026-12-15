#pragma once

#include <fstream>
#include <string>

namespace gateway_identity_config {

/** 去除配置项首尾空白（含行尾 `\r`/`\n`/空格 与行首空格/tab），与 ConfigLineTrim 略有差异。 */
inline std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' '))
        s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
        ++i;
    return s.substr(i);
}

/** 按路径顺序取首个匹配项。显式空值同样终止搜索，只有所有文件都未命中才返回默认值。 */
inline std::string ReadFirst(const char *const *paths, const char *key, const char *fallback) {
    for (int i = 0; paths[i]; ++i) {
        std::ifstream in(paths[i]);
        if (!in)
            continue;
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#')
                continue;
            const auto eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            if (Trim(line.substr(0, eq)) != key)
                continue;
            return Trim(line.substr(eq + 1));
        }
    }
    return fallback;
}

}  // namespace gateway_identity_config

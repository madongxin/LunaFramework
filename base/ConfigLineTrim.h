#pragma once

/**
 * @file ConfigLineTrim.h
 * @brief 配置行裁剪：去掉两端空格以及末尾的 \\r、\\n。
 *
 * 不去掉制表符。行首还要去掉 tab 的读取处不要改用这个函数。
 */

#include <string>

inline std::string ConfigLineTrim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' '))
        s.pop_back();
    std::size_t i = 0;
    while (i < s.size() && s[i] == ' ')
        ++i;
    return s.substr(i);
}

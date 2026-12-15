#pragma once

/**
 * @file DbConfigPath.h
 * @brief mysql.cnf 等 DB 配置路径（按 exe 解析项目 config/）
 */

#include "LunaServerPaths.h"

#include <cstdlib>
#include <string>

namespace DbConfigPath {

/**
 * mysql.cnf 路径。
 * 未设置 LUNASERVER_TEST_MYSQL_CNF 时与原来一样，按可执行文件解析项目 config/mysql.cnf。
 * 集成测试脚本会设置该变量，指向隔离配置；正式进程不要设置它。
 */
inline const std::string &MysqlCnf() {
    static std::string path = "../config/mysql.cnf";
    static bool once = false;
    const char *test_cnf = std::getenv("LUNASERVER_TEST_MYSQL_CNF");
    if (test_cnf && test_cnf[0] != '\0') {
        path = test_cnf;
        once = true;
        return path;
    }
    if (!once) {
        once = true;
        std::string resolved;
        if (LunaServerPaths::ResolveProjectSubdir("config/mysql.cnf", &resolved))
            path = std::move(resolved);
    }
    return path;
}

}  // namespace DbConfigPath

#pragma once

/**
 * @file DbEnvConfig.h
 * @brief DB/MySQL 连接池相关环境变量（避免 db → runtime 反向依赖）
 */

#include <cstdlib>
#include <cstring>

/**
 * 名字: LUNASERVER_FORBID_MYSQL
 * 默认: 关；作用: 禁止本进程初始化 MySQL 连接池；实验性: 否（数据边界）
 */
inline bool ForbidMysqlFromEnv() {
    const char *v = std::getenv("LUNASERVER_FORBID_MYSQL");
    return v && std::strcmp(v, "1") == 0;
}

#pragma once

/**
 * 集成测试入口门禁。未设置隔离环境，或仍指向 3306 / 6379 / lunaserver / metrics /
 * lunaserver:dev: / lunaserver:prod: 时，测试进程必须失败。
 * 生产进程不包含这个头。
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

inline bool TestIsolationConfigured(std::string *why) {
    const char *redis_port = std::getenv("LUNASERVER_TEST_REDIS_PORT");
    const char *mysql_port = std::getenv("LUNASERVER_TEST_MYSQL_PORT");
    const char *db = std::getenv("LUNASERVER_TEST_MYSQL_DB");
    const char *prefix = std::getenv("LUNASERVER_TEST_REDIS_PREFIX");
    const char *redis_cnf = std::getenv("LUNASERVER_TEST_REDIS_CNF");
    const char *mysql_cnf = std::getenv("LUNASERVER_TEST_MYSQL_CNF");
    if (!redis_port || !mysql_port || !db || !prefix || !redis_cnf || !mysql_cnf ||
        redis_port[0] == '\0' || mysql_port[0] == '\0' || db[0] == '\0' || prefix[0] == '\0' ||
        redis_cnf[0] == '\0' || mysql_cnf[0] == '\0') {
        *why = "missing LUNASERVER_TEST_REDIS_PORT, LUNASERVER_TEST_MYSQL_PORT, "
               "LUNASERVER_TEST_MYSQL_DB, LUNASERVER_TEST_REDIS_PREFIX, "
               "LUNASERVER_TEST_REDIS_CNF, or LUNASERVER_TEST_MYSQL_CNF";
        return false;
    }
    if (std::strcmp(redis_port, "6379") == 0 || std::strcmp(mysql_port, "3306") == 0) {
        *why = "refusing shared port 6379 or 3306";
        return false;
    }
    if (std::strcmp(db, "lunaserver") == 0 || std::strcmp(db, "metrics") == 0) {
        *why = "refusing database lunaserver or metrics";
        return false;
    }
    std::string p(prefix);
    if (p.back() != ':')
        p.push_back(':');
    if (p == "lunaserver:dev:" || p == "lunaserver:prod:") {
        *why = "refusing redis prefix lunaserver:dev: or lunaserver:prod:";
        return false;
    }
    return true;
}

inline int RejectUnisolatedTest() {
    std::string why;
    if (TestIsolationConfigured(&why))
        return 0;
    std::fprintf(stderr, "FAIL test isolation: %s\n", why.c_str());
    return 1;
}

inline std::string TestRedisPrefix() {
    const char *prefix = std::getenv("LUNASERVER_TEST_REDIS_PREFIX");
    std::string p = prefix ? prefix : "";
    if (p.empty() || p.back() != ':')
        p.push_back(':');
    return p;
}

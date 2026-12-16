#pragma once

/**
 * @file Connection.h
 * @brief 单条 MySQL 连接：connect / update / query / 预处理
 *
 * 由 ConnectionPool 创建与回收；业务勿长期持有裸指针，用完归还池。
 */

#include <mysql/mysql.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

class Connection {
public:
    Connection();
    ~Connection();

    /** TCP+认证建连；失败时 _conn 不可用 */
    bool connect(const std::string &ip, unsigned short port, const std::string &user,
                 const std::string &password, const std::string &dbname);

    /** 执行写 SQL（INSERT/UPDATE/DELETE）；成功返回 true */
    bool update(const std::string &sql);
    /** 执行读 SQL；调用方负责 mysql_free_result */
    MYSQL_RES *query(const std::string &sql);

    /** 注册/登录等带外部输入的语句走 MYSQL_STMT，参数不拼进 SQL。 */
    bool UpdatePrepared(const char *sql, const std::vector<std::string> &params);
    bool QueryPrepared(const char *sql, const std::vector<std::string> &params,
                       std::vector<std::vector<std::string>> *rows);

    /** mysql_real_escape_string；连接未就绪返回空串 */
    std::string EscapeSql(const std::string &s) const;

    /** 显式事务（Outbox SKIP LOCKED claim 等） */
    bool begin();
    /** 只影响紧接着的一次事务；启动过程失败时这条连接不能再借出。 */
    bool BeginReadCommitted();
    bool Reusable() const { return reusable_; }
    bool commit();
    bool rollback();

    /** 轻量保活探测（mysql_ping）；失效返回 false */
    bool Ping();

    /** 还池时刷新空闲起点，供回收线程判断 maxIdleTime */
    void refreshAliveTime();
    /** 自上次 refreshAliveTime 起的墙钟毫秒，不用 clock() 的进程 CPU 时间。 */
    int64_t getAlieTime() const;

    MYSQL *raw() const { return _conn; }

private:
    MYSQL *_conn = nullptr;
    bool reusable_ = true;
    std::chrono::steady_clock::time_point _alivetime{};
};

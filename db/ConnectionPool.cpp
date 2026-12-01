#include "ConfigLineTrim.h"
#include <utility>
/**
 * @file ConnectionPool.cpp
 * @brief 连接池 Init/借还/生产与回收线程
 */

#include "ConnectionPool.h"

#include "DbConfigPath.h"
#include "Logging.h"
#include "ServerStats.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <thread>
#include "DbEnvConfig.h"

namespace {

std::atomic<bool> g_mysql_forbidden{false};

/** 去掉行首尾空白与 \r\n，便于解析 key=value */
std::string Trim(std::string s) { return ConfigLineTrim(std::move(s)); }

}  // namespace

/** Formal 数据边界：禁止本进程建 MySQL 池 */
void ConnectionPool::ForbidInit(const char *reason) {
    g_mysql_forbidden.store(true);
    LOG_WARN << "ConnectionPool ForbidInit: " << (reason ? reason : "forbidden");
}

bool ConnectionPool::IsForbidden() { return g_mysql_forbidden.load(); }

/** Meyers 单例；首次触发读配置与预建连 */
ConnectionPool *ConnectionPool::getconnectionPool() {
    // C++11 起局部 static 初始化线程安全。堆分配且不 delete：后台 produce/recycle
    // 线程已 detach，进程退出时销毁 condvar 会与 pthread_cond_wait 死锁。
    static ConnectionPool *pool = new ConnectionPool();
    return pool;
}

bool ConnectionPool::loadConfigFile() {
    const std::string &path = DbConfigPath::MysqlCnf();
    FILE *pf = std::fopen(path.c_str(), "r");
    if (!pf) {
        LOG_ERROR << "mysql.cnf not found: " << path;
        return false;
    }
    char line[1024];
    while (std::fgets(line, sizeof(line), pf)) {
        std::string str = Trim(line);
        if (str.empty() || str[0] == '#')
            continue;
        const auto eq = str.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = Trim(str.substr(0, eq));
        const std::string value = Trim(str.substr(eq + 1));
        if (key == "ip")
            _ip = value;
        else if (key == "port")
            _port = static_cast<unsigned short>(std::atoi(value.c_str()));
        else if (key == "username")
            _username = value;
        else if (key == "password")
            _password = value;
        else if (key == "dbname")
            _dbname = value;
        else if (key == "initSize")
            _initSize = std::atoi(value.c_str());
        else if (key == "maxSize")
            _maxSize = std::atoi(value.c_str());
        else if (key == "maxIdleTime")
            _maxIdleTime = std::atoi(value.c_str());
        else if (key == "maxConnectionTimeQue")
            // 配置名历史遗留；语义是「取连接最长等待毫秒数」
            _connectionTimeout = std::atoi(value.c_str());
    }
    std::fclose(pf);
    LOG_INFO << "mysql pool config loaded from " << path << " initSize=" << _initSize
             << " maxSize=" << _maxSize;
    return true;
}

ConnectionPool::ConnectionPool() {
    if (g_mysql_forbidden.load() || ForbidMysqlFromEnv()) {
        LOG_WARN << "ConnectionPool: MySQL init skipped (formal data boundary)";
        return;
    }
    // 无配置或全部建连失败时保持 initialized_=false，业务侧自行降级
    if (!loadConfigFile())
        return;
    for (int i = 0; i < _initSize; ++i)
        addConnection();
    if (_connectionCnt.load() == 0)
        return;
    initialized_ = true;

    producer_ = std::thread([this]() { produceConnectionTask(); });
    recycler_ = std::thread([this]() { recycleConnectionTask(); });
}

ConnectionPool::~ConnectionPool() { Stop(); }

void ConnectionPool::Stop() {
    stop_.store(true, std::memory_order_release);
    cv.notify_all();
    if (producer_.joinable())
        producer_.join();
    if (recycler_.joinable())
        recycler_.join();
    std::lock_guard<std::mutex> lock(_queueMutex);
    while (!_connectionQue.empty()) {
        delete _connectionQue.front();
        _connectionQue.pop();
    }
    _connectionCnt.store(0);
    initialized_ = false;
}

void ConnectionPool::addConnection() {
    // 连接放进裸指针队列，失败路径和析构都是 delete。不改成 unique_ptr，避免和队列所有权两套。
    Connection *conn = new Connection();
    if (!conn->connect(_ip, _port, _username, _password, _dbname)) {
        delete conn;
        LOG_ERROR << "addConnection: connect failed";
        return;
    }
    std::lock_guard<std::mutex> lock(_queueMutex);
    conn->refreshAliveTime();  // 入队时刻起算空闲时间
    _connectionQue.push(conn);
    _connectionCnt.fetch_add(1);
}

void ConnectionPool::produceConnectionTask() {
    // 策略：仅当「空闲队列为空」时扩容，有空闲则复用、不主动建连
    for (;;) {
        std::unique_lock<std::mutex> lock(_queueMutex);
        cv.wait(lock, [this]() {
            return stop_.load(std::memory_order_acquire) || _connectionQue.empty();
        });
        if (stop_.load(std::memory_order_acquire))
            return;
        if (_connectionCnt.load() < _maxSize) {
            // addConnection 内部再次加锁，故先 unlock，避免自死锁
            lock.unlock();
            addConnection();
        }
        // 唤醒 getConnection 等待者（无论是否扩成功）
        cv.notify_all();
    }
}

void ConnectionPool::recycleConnectionTask() {
    // 队列是 FIFO：队首是归还最早、空闲最久的连接；从队首连续回收即可
    const int64_t max_idle_ms = static_cast<int64_t>(_maxIdleTime) * 1000;
    for (;;) {
        {
            std::unique_lock<std::mutex> wait_lock(_queueMutex);
            if (cv.wait_for(wait_lock, std::chrono::milliseconds(500),
                            [this]() { return stop_.load(std::memory_order_acquire); }))
                return;
        }
        std::unique_lock<std::mutex> lock(_queueMutex);
        if (stop_.load(std::memory_order_acquire))
            return;
        while (_connectionCnt.load() > _initSize && !_connectionQue.empty()) {
            Connection *conn = _connectionQue.front();
            if (conn->getAlieTime() >= max_idle_ms) {
                _connectionQue.pop();
                _connectionCnt.fetch_sub(1);
                delete conn;  // ~Connection → mysql_close
            } else {
                // 队首都未超时，后面更新；结束本轮
                break;
            }
        }
    }
}

/** 借出空闲连接；超时返回 nullptr */
std::shared_ptr<Connection> ConnectionPool::getConnection() {
    const auto wait_started = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lock(_queueMutex);
    if (stop_.load(std::memory_order_acquire))
        return nullptr;
    while (_connectionQue.empty()) {
        if (stop_.load(std::memory_order_acquire))
            return nullptr;
        // 等待：业务归还（deleter）或生产者 addConnection 后的 notify。池满时到时返回，不再新建连接。
        if (cv.wait_for(lock, std::chrono::milliseconds(_connectionTimeout)) ==
            std::cv_status::timeout) {
            if (_connectionQue.empty()) {
                const auto ms =
                    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now() - wait_started)
                                              .count());
                ServerStats::ObserveDbWaitMs(ms);
                ServerStats::db_pool_exhausted.fetch_add(1, std::memory_order_relaxed);
                LOG_ERROR << "getConnection: timeout";
                return nullptr;
            }
        }
        // 被虚假唤醒或超时瞬间有人归还：循环再检查 empty
    }
    {
        const auto ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                  std::chrono::steady_clock::now() - wait_started)
                                                  .count());
        ServerStats::ObserveDbWaitMs(ms);
    }

    Connection *raw = _connectionQue.front();
    _connectionQue.pop();
    ServerStats::mysql_pool_idle.store(static_cast<int64_t>(_connectionQue.size()),
                                       std::memory_order_relaxed);
    ServerStats::mysql_pool_in_use.store(
        _connectionCnt.load() - static_cast<int>(_connectionQue.size()), std::memory_order_relaxed);

    // 自定义 deleter：不 delete，而是还回空闲队列（RAII 借还）
    std::shared_ptr<Connection> connptr(raw, [this](Connection *conn) {
        std::lock_guard<std::mutex> locker(_queueMutex);
        conn->refreshAliveTime();
        _connectionQue.push(conn);
        ServerStats::mysql_pool_idle.store(static_cast<int64_t>(_connectionQue.size()),
                                           std::memory_order_relaxed);
        ServerStats::mysql_pool_in_use.store(_connectionCnt.load() -
                                                 static_cast<int>(_connectionQue.size()),
                                             std::memory_order_relaxed);
        cv.notify_all();  // 唤醒等待借连接的线程，以及生产者（若队列曾空）
    });

    // 队列可能因此变空，通知生产者考虑扩容
    cv.notify_all();
    return connptr;
}

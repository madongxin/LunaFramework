#pragma once

// 仅供好友仓储内部共享。调用方持有连接并决定提交、回滚和记录幂等结果的时机。
#include "FriendStore.h"

#include <cstdint>

class Connection;

namespace friend_store_internal {

enum RequestStatus : int {
    kPending = 0,
    kAccepted = 1,
    kRejected = 2,
    kCanceled = 3,
    kExpired = 4,
};

enum class SqlBool { No, Yes, Error };

int64_t NowUnix();
int FriendCap();
int BlockCap();
int PendingCap();
int ExpireDays();
void Fail(gdb::FriendOpRsp *rsp, const char *code, const char *msg);
void RollbackAndFail(Connection *conn, gdb::FriendOpRsp *rsp, const char *code, const char *msg);
void Ok(gdb::FriendOpRsp *rsp);
uint64_t ParseU64(const char *s);
int64_t CountSql(Connection *conn, const std::string &sql);
bool LoadProfile(Connection *conn, uint64_t pid, gdb::FriendBriefDb *out);
bool LoadProfileByName(Connection *conn, const std::string &name, gdb::FriendBriefDb *out,
                       bool *ambiguous);
SqlBool Blocked(Connection *conn, uint64_t a, uint64_t b);
SqlBool IsFriend(Connection *conn, uint64_t a, uint64_t b);
bool ExecSql(Connection *conn, const std::string &sql, bool require_rows);
int64_t PendingId(Connection *conn, uint64_t from, uint64_t to, int64_t now, bool lock);
bool TakeIdempotency(Connection *conn, uint64_t actor, const std::string &key,
                     const std::string &op, uint64_t subject, uint64_t request_id,
                     gdb::FriendOpRsp *rsp, const std::string &subject_name = {});
bool SaveIdempotency(Connection *conn, uint64_t actor, const std::string &key,
                     const std::string &op, const gdb::FriendOpRsp &rsp,
                     const std::string &subject_name = {});
void PersistIdem(Connection *conn, uint64_t actor, const std::string &key, const std::string &op,
                 gdb::FriendOpRsp *rsp, const std::string &subject_name = {});

}  // namespace friend_store_internal

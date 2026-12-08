#pragma once

/**
 * @file PublicError.h
 * @brief 对客户端公开的稳定错误码字符串与填充辅助
 *
 * 内部异常不得原样回传；映射到 ERR_* 常量。与 game.GameResponse.error 字段配合。
 */

#include "game.pb.h"

#include <cstdint>
#include <string>

namespace gameproto {

constexpr const char *kErrOk = "OK";
constexpr const char *kErrInvalidArgument = "ERR_INVALID_ARGUMENT";
constexpr const char *kErrUnauthenticated = "ERR_UNAUTHENTICATED";
constexpr const char *kErrFenceStale = "ERR_FENCE_STALE";
constexpr const char *kErrSessionExpired = "ERR_SESSION_EXPIRED";
constexpr const char *kErrProtocolVersion = "ERR_PROTOCOL_VERSION";
constexpr const char *kErrSchemaMismatch = "ERR_SCHEMA_MISMATCH";
constexpr const char *kErrClientUpgradeRequired = "ERR_CLIENT_UPGRADE_REQUIRED";
constexpr const char *kErrRateLimited = "ERR_RATE_LIMITED";
constexpr const char *kErrOverloaded = "ERR_OVERLOADED";
constexpr const char *kErrDependencyUnavailable = "ERR_DEPENDENCY_UNAVAILABLE";
constexpr const char *kErrMapFull = "ERR_MAP_FULL";
constexpr const char *kErrMapLineFull = "ERR_MAP_LINE_FULL";
constexpr const char *kErrMapNoLine = "ERR_MAP_NO_LINE";
constexpr const char *kErrMapLineLimit = "ERR_MAP_LINE_LIMIT";
constexpr const char *kErrMapNotReady = "ERR_MAP_NOT_READY";
constexpr const char *kErrMapDraining = "ERR_MAP_DRAINING";
constexpr const char *kErrQueueNeeded = "ERR_QUEUE_NEEDED";
constexpr const char *kErrQueueInvalid = "ERR_QUEUE_INVALID";
constexpr const char *kErrQueueNotReady = "ERR_QUEUE_NOT_READY";
constexpr const char *kErrDungeonCreateForbidden = "ERR_DUNGEON_CREATE_FORBIDDEN";
constexpr const char *kErrDungeonNotFound = "ERR_DUNGEON_NOT_FOUND";
constexpr const char *kErrDungeonNotMember = "ERR_DUNGEON_NOT_MEMBER";
constexpr const char *kErrPortalUnknown = "ERR_PORTAL_UNKNOWN";
constexpr const char *kErrPortalTooFar = "ERR_PORTAL_TOO_FAR";
constexpr const char *kErrPortalRequired = "ERR_PORTAL_REQUIRED";
constexpr const char *kErrMapDataMismatch = "ERR_MAP_DATA_MISMATCH";
constexpr const char *kErrNotOnMap = "ERR_NOT_ON_MAP";
constexpr const char *kErrMapNotLoaded = "ERR_MAP_NOT_LOADED";
constexpr const char *kErrStaleSeq = "ERR_STALE_SEQ";
constexpr const char *kErrMoveTooFast = "ERR_MOVE_TOO_FAST";
constexpr const char *kErrAoiResyncRequired = "ERR_AOI_RESYNC_REQUIRED";
constexpr const char *kErrSnapshotTooLarge = "ERR_SNAPSHOT_TOO_LARGE";
constexpr const char *kErrPlayerDead = "ERR_PLAYER_DEAD";
constexpr const char *kErrInternal = "ERR_INTERNAL";
constexpr const char *kErrCommandForbidden = "ERR_COMMAND_FORBIDDEN";
constexpr const char *kErrNameAmbiguous = "ERR_NAME_AMBIGUOUS";
constexpr const char *kErrNotFound = "ERR_NOT_FOUND";
constexpr const char *kErrChannelForbidden = "ERR_CHANNEL_FORBIDDEN";
constexpr const char *kErrBadCredential = "ERR_BAD_CREDENTIAL";
constexpr const char *kErrAccountNotFound = "ERR_ACCOUNT_NOT_FOUND";
constexpr const char *kErrBanned = "ERR_BANNED";
constexpr const char *kErrMaintenance = "ERR_MAINTENANCE";
constexpr const char *kErrLogicUnavailable = "ERR_LOGIC_UNAVAILABLE";

bool ErrorCodeRetryable(const std::string &code);
int64_t PublicNowMs();
std::string NewTraceId(uint64_t conn_id, uint64_t seq);

/** 去掉 MySQL/Redis/brpc 等底层文本。 */
std::string SanitizePublicMessage(const std::string &raw);

void FillPublicError(game::GameResponse *rsp, const char *error_code, const char *safe_message,
                     uint64_t seq = 0, uint64_t conn_id = 0);

/** 从子响应提升 error_code；补齐 retryable/server_time_ms/trace_id；计数。 */
void PromotePublicError(game::GameResponse *rsp, uint64_t conn_id = 0);

bool EncodePublicErrorFrame(const char *error_code, const char *safe_message, uint64_t seq,
                            uint64_t conn_id, std::string *out_frame);

}  // namespace gameproto

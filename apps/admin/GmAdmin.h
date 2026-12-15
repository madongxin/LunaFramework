#pragma once

#include <string>

#include <json/json.h>

#include "HttpRequest.h"
#include "HttpResponse.h"

/**
 * 危险 HTTP GM 控制台与调试触发器。
 * 仅当 LUNASERVER_ENABLE_ADMIN=1 时由 AdminHttpRouter 暴露；Formal 默认关闭。
 */

std::string NewGmSessionId();
bool GmSessionValid(const std::string &sid);
std::string GmSidFromRequest(const HttpRequest &request);
std::string GmConsolePage(const HttpRequest &request, const std::string &sid);
/** 执行一条 GM 文本命令，返回 JSON 结果（勿在公网无鉴权环境开启）。 */
Json::Value GmExecute(const std::string &cmd);

/** 仅调试环境使用，受 LUNASERVER_ENABLE_ADMIN / LUNASERVER_ENABLE_ASAN_CRASH 控制。故意触发 UAF。 */
void CrashUseAfterFree();

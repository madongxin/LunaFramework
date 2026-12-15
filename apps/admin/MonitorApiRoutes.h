#pragma once

#include "HttpRequest.h"
#include "HttpResponse.h"

#include <string>

namespace admin_http {

// 只分派监控与运维 API。未匹配时交给原路由链继续处理健康接口与静态页面。
bool HandleMonitorApiRoutes(const HttpRequest &request, HttpResponse *response, bool head_only,
                            const std::string &url);

// 监控查询未命中时继续检查 GM、维护和节点管理请求。
bool HandleOperations(const HttpRequest &request, HttpResponse *response, const std::string &url);

}  // namespace admin_http

/**
 * @file BuildInfo.cpp
 * @brief 唯一注入 LUNASERVER_GIT_SHA / LUNASERVER_SCHEMA_SHA256 的轻量编译单元
 */

#include "BuildInfo.h"

#ifndef LUNASERVER_GIT_SHA
#define LUNASERVER_GIT_SHA "unknown"
#endif
#ifndef LUNASERVER_SCHEMA_SHA256
#define LUNASERVER_SCHEMA_SHA256 ""
#endif
#ifndef LUNASERVER_BUILD_TIME
#define LUNASERVER_BUILD_TIME __DATE__ " " __TIME__
#endif

const char *LunaBuildGitSha() { return LUNASERVER_GIT_SHA; }
const char *LunaBuildSchemaSha256() { return LUNASERVER_SCHEMA_SHA256; }
const char *LunaBuildTime() { return LUNASERVER_BUILD_TIME; }

/**
 * @file BuildInfo.cpp
 * @brief 唯一包含 build_info_gen.h 的轻量编译单元（隔离 git/schema SHA，避免全仓重编）
 */

#include "BuildInfo.h"
#include "build_info_gen.h"

#ifndef LUNASERVER_BUILD_TIME
#define LUNASERVER_BUILD_TIME __DATE__ " " __TIME__
#endif

const char *LunaBuildGitSha() { return LUNASERVER_GIT_SHA; }
const char *LunaBuildSchemaSha256() { return LUNASERVER_SCHEMA_SHA256; }
const char *LunaBuildTime() { return LUNASERVER_BUILD_TIME; }

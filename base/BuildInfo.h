#pragma once

/**
 * @file BuildInfo.h
 * @brief 构建期版本与协议摘要访问函数
 *
 * 将 LUNASERVER_GIT_SHA / LUNASERVER_SCHEMA_SHA256 隔离到单一编译单元 BuildInfo.cpp，
 * 避免每次 git commit 触发全仓 150+ 源文件重编译。
 */

const char *LunaBuildGitSha();
const char *LunaBuildSchemaSha256();
const char *LunaBuildTime();

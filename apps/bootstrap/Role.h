#pragma once

/**
 * @file Role.h
 * @brief 进程角色的解析与组合判断。日志和 HTTP 仍使用原来的字符串。
 */

#include <initializer_list>
#include <string>

enum class Role {
    Unknown = 0,
    All,
    Gateway,
    Gamelogic,
    GlobalService,
    Session,
    GameDb,
};

inline Role ParseRole(const std::string &role) {
    if (role == "all")
        return Role::All;
    if (role == "gateway")
        return Role::Gateway;
    if (role == "gamelogic")
        return Role::Gamelogic;
    if (role == "globalservice")
        return Role::GlobalService;
    if (role == "session")
        return Role::Session;
    if (role == "gamedb")
        return Role::GameDb;
    return Role::Unknown;
}

inline const char *RoleName(Role role) {
    switch (role) {
    case Role::All:
        return "all";
    case Role::Gateway:
        return "gateway";
    case Role::Gamelogic:
        return "gamelogic";
    case Role::GlobalService:
        return "globalservice";
    case Role::Session:
        return "session";
    case Role::GameDb:
        return "gamedb";
    case Role::Unknown:
        break;
    }
    return "未知";
}

inline bool RoleIn(const std::string &role, std::initializer_list<Role> accepted) {
    const Role parsed = ParseRole(role);
    for (Role one : accepted) {
        if (parsed == one)
            return true;
    }
    return false;
}

/** 玩家 Game TCP：gateway 与单进程 all。 */
inline bool HasGameTcp(const std::string &role) {
    return RoleIn(role, {Role::All, Role::Gateway});
}

/** 独立 brpc 角色。单进程 all 不走这条分支。 */
inline bool HasBrpcServer(const std::string &role) {
    return RoleIn(role, {Role::Gateway, Role::Gamelogic, Role::GlobalService, Role::Session,
                         Role::GameDb});
}

/** 无玩家 Game TCP 的数据面角色。不含 gateway，也不含 all。 */
inline bool IsBackendRole(const std::string &role) {
    return RoleIn(role, {Role::Gamelogic, Role::GlobalService, Role::Session, Role::GameDb});
}

/** Session 清扫安装条件。leader 还要再看 all / 环境变量 / instance_id。 */
inline bool RunsSessionSweep(const std::string &role) {
    return RoleIn(role, {Role::Session, Role::All});
}

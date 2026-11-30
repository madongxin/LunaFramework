/**
 * @file session_main.cpp
 * @brief Session（含同进程 AuthService）入口。
 *
 * 强制 role=session；Auth 发 token，Session 管 fence/ONLINE；Auth 不创建 Session。
 */

#include "ServerBootstrap.h"

int main(int argc, char *argv[]) {
    return RunRoleMain(argc, argv, "session", "session",
                       "usage: %s [http_port] [brpc_port]\n");
}

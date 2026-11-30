/**
 * @file gateway_main.cpp
 * @brief Gateway 进程入口。
 *
 * 强制 role=gateway，解析 HTTP/Game 端口后进入 RunServer。
 * 对外玩家 TCP + 内网 Push；登录编排 Auth→Session→BindPlayer。
 */

#include "ServerBootstrap.h"

int main(int argc, char *argv[]) {
    return RunRoleMain(argc, argv, "gateway", "gateway",
                       "usage: %s [http_port] [game_port]\n");
}

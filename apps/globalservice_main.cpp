/**
 * @file globalservice_main.cpp
 * @brief GlobalService 进程入口（二进制 globalservice）。
 *
 * 邮件等全局能力；经 brpc 对外，不直出玩家 TCP。
 */

#include "ServerBootstrap.h"

int main(int argc, char *argv[]) {
    return RunRoleMain(argc, argv, "globalservice", "globalservice",
                       "usage: %s [http_port]\n");
}

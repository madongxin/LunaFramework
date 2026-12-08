/**
 * @file crash_handler_test.cpp
 * @brief CrashHandler 栈回溯捕获与子进程 SIGABRT 崩溃文件落盘单测
 */

#include "CrashHandler.h"

#include <cassert>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

namespace {

std::string ReadAll(const std::string &path) {
    std::ifstream in(path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

}  // namespace

int main() {
    // 1) 同步栈回溯文本非空
    const std::string bt = luna::CrashHandler::CaptureBacktraceString(16);
    assert(!bt.empty());
    assert(bt.find("#0 ") != std::string::npos);

    // 2) fork 子进程安装 CrashHandler 并触发 SIGABRT，验证崩溃文件完整落盘
    char tmpl[] = "/tmp/lunaserver_crash_test_XXXXXX";
    char *dir_raw = ::mkdtemp(tmpl);
    assert(dir_raw != nullptr);
    const std::string dir(dir_raw);

    const pid_t pid = ::fork();
    assert(pid >= 0);
    if (pid == 0) {
        assert(luna::CrashHandler::Install("unit_crash", dir));
        ::raise(SIGABRT);
        ::_exit(99);
    }

    int status = 0;
    assert(::waitpid(pid, &status, 0) == pid);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);

    const std::string crash_file = dir + "/crash_unit_crash_" + std::to_string(pid) + ".log";
    const std::string content = ReadAll(crash_file);
    assert(content.find("LUNASERVER FATAL CRASH") != std::string::npos);
    assert(content.find("service=unit_crash") != std::string::npos);
    assert(content.find("signal=SIGABRT") != std::string::npos);
    assert(content.find("--- backtrace ---") != std::string::npos);

    ::unlink(crash_file.c_str());
    ::rmdir(dir.c_str());
    std::cout << "crash_handler_test PASS\n";
    return 0;
}

/**
 * LUNASERVER_LOCK_WAIT_METRICS=1 时才出现新的直方图名字。
 * 这个进程在第一次读取环境变量之前打开开关。
 */
#include "LockWaitProbe.h"

#include <cstdlib>
#include <cstdio>
#include <string>

int main() {
    ::setenv("LUNASERVER_LOCK_WAIT_METRICS", "1", 1);
    {
        luna::base::LockWaitProbe probe("lock_wait_probe_test");
    }
    const std::string text = luna::base::LockWaitPrometheusText();
    const std::string count =
        "lunaserver_lock_wait_ms_count{name=\"lock_wait_probe_test\"} 1";
    if (text.find(count) == std::string::npos || text.find("le=\"+Inf\"") == std::string::npos ||
        text.find("# TYPE lunaserver_lock_wait_ms histogram") == std::string::npos) {
        std::printf("FAIL lock_wait_probe\n%s\n", text.c_str());
        return 1;
    }
    std::printf("OK lock_wait_probe\n");
    return 0;
}

#pragma once

/**
 * @file CrashHandler.h
 * @brief 致命崩溃信号捕获（SIGSEGV/SIGABRT/SIGFPE/SIGBUS/SIGILL）与异步信号安全栈回溯落盘
 *
 * 信号处理器内部严格遵守 async-signal-safe（无堆分配、无锁、无 stdio）：
 * 写出头部与 backtrace_symbols_fd 到 stderr 及 <crash_dir>/crash_<service>_<pid>.log，
 * 随后以 SA_RESETHAND 重新抛出原信号，保留操作系统 core dump 能力。
 */

#include <string>

namespace luna {

class CrashHandler {
public:
    /** 安装致命信号处理器；可重复调用以更新 service 名或落盘目录。 */
    static bool Install(const std::string &service_name,
                        const std::string &crash_log_dir = "./log");

    /** 诊断用：同步捕获当前线程栈回溯文本（不触发崩溃，供单测/诊断接口使用）。 */
    static std::string CaptureBacktraceString(int max_frames = 64);

    /** 返回最近一次 Install 预拼好的崩溃日志目标路径。 */
    static std::string ConfiguredCrashLogPath();
};

}  // namespace luna

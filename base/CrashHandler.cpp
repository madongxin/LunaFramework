/**
 * @file CrashHandler.cpp
 * @brief 异步信号安全的崩溃栈回溯落盘实现
 */

#include "CrashHandler.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <execinfo.h>
#include <fcntl.h>
#include <sstream>
#include <unistd.h>

namespace luna {
namespace {

constexpr size_t kPathCap = 512;
constexpr size_t kNameCap = 64;
constexpr int kMaxFrames = 64;

char g_service_name[kNameCap] = "lunaserver";
char g_crash_path[kPathCap] = "./log/crash_lunaserver.log";

const char *SignalName(int sig) {
    switch (sig) {
    case SIGSEGV:
        return "SIGSEGV";
    case SIGABRT:
        return "SIGABRT";
    case SIGFPE:
        return "SIGFPE";
    case SIGBUS:
        return "SIGBUS";
    case SIGILL:
        return "SIGILL";
    default:
        return "UNKNOWN";
    }
}

void WriteAllFd(int fd, const char *buf, size_t len) {
    if (fd < 0 || !buf || len == 0)
        return;
    size_t off = 0;
    while (off < len) {
        const ssize_t n = ::write(fd, buf + off, len - off);
        if (n <= 0)
            break;
        off += static_cast<size_t>(n);
    }
}

void WriteCStrFd(int fd, const char *s) {
    if (!s)
        return;
    WriteAllFd(fd, s, std::strlen(s));
}

void WriteInt64Fd(int fd, long long v) {
    char buf[32];
    size_t pos = sizeof(buf);
    bool neg = v < 0;
    unsigned long long u =
        neg ? static_cast<unsigned long long>(-(v + 1)) + 1ull : static_cast<unsigned long long>(v);
    do {
        buf[--pos] = static_cast<char>('0' + (u % 10));
        u /= 10;
    } while (u > 0 && pos > 1);
    if (neg && pos > 0)
        buf[--pos] = '-';
    WriteAllFd(fd, buf + pos, sizeof(buf) - pos);
}

void EmitCrashReportToFd(int fd, int sig, void *const *frames, int nframes) {
    WriteCStrFd(fd, "\n=== LUNASERVER FATAL CRASH ===\nservice=");
    WriteCStrFd(fd, g_service_name);
    WriteCStrFd(fd, " signal=");
    WriteCStrFd(fd, SignalName(sig));
    WriteCStrFd(fd, "(");
    WriteInt64Fd(fd, sig);
    WriteCStrFd(fd, ") pid=");
    WriteInt64Fd(fd, static_cast<long long>(::getpid()));
    WriteCStrFd(fd, " unix_sec=");
    WriteInt64Fd(fd, static_cast<long long>(::time(nullptr)));
    WriteCStrFd(fd, "\n--- backtrace ---\n");
    if (nframes > 0) {
        ::backtrace_symbols_fd(frames, nframes, fd);
    } else {
        WriteCStrFd(fd, "(no frames)\n");
    }
    WriteCStrFd(fd, "=== END CRASH REPORT ===\n");
}

void FatalSignalHandler(int sig) {
    void *frames[kMaxFrames];
    const int nframes = ::backtrace(frames, kMaxFrames);

    EmitCrashReportToFd(STDERR_FILENO, sig, frames, nframes);

    const int fd = ::open(g_crash_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        EmitCrashReportToFd(fd, sig, frames, nframes);
        ::fsync(fd);
        ::close(fd);
    }

    // SA_RESETHAND 已恢复默认信号处理，重新抛出以便内核生成 core dump 并返回正确退出码。
    ::raise(sig);
}

}  // namespace

bool CrashHandler::Install(const std::string &service_name, const std::string &crash_log_dir) {
    const std::string svc = service_name.empty() ? "lunaserver" : service_name;
    const std::string dir = crash_log_dir.empty() ? "./log" : crash_log_dir;
    std::snprintf(g_service_name, sizeof(g_service_name), "%s", svc.c_str());
    std::snprintf(g_crash_path, sizeof(g_crash_path), "%s/crash_%s_%d.log", dir.c_str(),
                  g_service_name, static_cast<int>(::getpid()));

    struct sigaction sa {};
    sa.sa_handler = FatalSignalHandler;
    ::sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESETHAND;

    const int sigs[] = {SIGSEGV, SIGABRT, SIGFPE, SIGBUS, SIGILL};
    bool ok = true;
    for (int s : sigs) {
        if (::sigaction(s, &sa, nullptr) != 0)
            ok = false;
    }
    return ok;
}

std::string CrashHandler::CaptureBacktraceString(int max_frames) {
    if (max_frames <= 0)
        return {};
    if (max_frames > kMaxFrames)
        max_frames = kMaxFrames;
    void *frames[kMaxFrames];
    const int n = ::backtrace(frames, max_frames);
    if (n <= 0)
        return {};
    char **syms = ::backtrace_symbols(frames, n);
    if (!syms)
        return {};
    std::ostringstream os;
    for (int i = 0; i < n; ++i) {
        os << "#" << i << " " << (syms[i] ? syms[i] : "?") << "\n";
    }
    std::free(syms);
    return os.str();
}

std::string CrashHandler::ConfiguredCrashLogPath() { return std::string(g_crash_path); }

}  // namespace luna

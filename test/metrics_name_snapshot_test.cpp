/**
 * 对比正在跑的 gateway /metrics 指标名和 test/data/gateway_metric_names.txt。
 * 只比名字，不比数值。连不上 127.0.0.1:8080 时失败。
 */
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <string>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

bool ReadNames(const char *path, std::set<std::string> *out) {
    std::ifstream in(path);
    if (!in)
        return false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty())
            out->insert(line);
    }
    return !out->empty();
}

bool HttpGetMetrics(std::string *body) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(8080);
    addr.sin_addr.s_addr = htonl(0x7f000001);
    timeval tv{};
    tv.tv_sec = 2;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return false;
    }
    const char req[] = "GET /metrics HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
    if (::send(fd, req, sizeof(req) - 1, 0) < 0) {
        ::close(fd);
        return false;
    }
    char buf[4096];
    std::string raw;
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0)
            break;
        raw.append(buf, buf + n);
    }
    ::close(fd);
    const auto pos = raw.find("\r\n\r\n");
    if (pos == std::string::npos)
        return false;
    *body = raw.substr(pos + 4);
    return !body->empty();
}

std::string MetricName(const std::string &line) {
    const auto sp = line.find_first_of(" {");
    if (sp == std::string::npos)
        return line;
    return line.substr(0, sp);
}

}  // namespace

int main(int argc, char **argv) {
    const char *golden = argc >= 2 ? argv[1] : "test/data/gateway_metric_names.txt";
    std::set<std::string> expect;
    if (!ReadNames(golden, &expect)) {
        std::printf("FAIL cannot read %s\n", golden);
        return 1;
    }
    std::string body;
    if (!HttpGetMetrics(&body)) {
        std::printf("FAIL metrics endpoint unreachable\n");
        return 1;
    }
    std::set<std::string> got;
    std::istringstream in(body);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        got.insert(MetricName(line));
    }
    int diff = 0;
    for (const auto &n : expect) {
        if (!got.count(n)) {
            std::printf("FAIL missing %s\n", n.c_str());
            ++diff;
        }
    }
    for (const auto &n : got) {
        if (!expect.count(n)) {
            std::printf("FAIL extra %s\n", n.c_str());
            ++diff;
        }
    }
    if (diff) {
        std::printf("FAIL metrics names expect=%zu got=%zu\n", expect.size(), got.size());
        return 1;
    }
    std::printf("OK metrics names %zu\n", got.size());
    return 0;
}

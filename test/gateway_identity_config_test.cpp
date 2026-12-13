#include "GatewayIdentityConfig.h"

#include <cstdio>
#include <cstdlib>
#include <unistd.h>

int main() {
    char path[] = "/tmp/luna-identity-XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0)
        return 1;
    close(fd);
    {
        std::ofstream out(path);
        out << "#comment\ninvalid\n blank = \r\n id = gw-0 \r\nid=gw-1\n";
    }
    const char *paths[] = {"/dev/null", path, nullptr};
    using gateway_identity_config::ReadFirst;
    const bool ok = ReadFirst(paths, "id", "") == "gw-0" &&
                    ReadFirst(paths, "blank", "default").empty() &&
                    ReadFirst(paths, "absent", "default") == "default";
    std::remove(path);
    if (!ok)
        return 2;
    std::puts("gateway_identity_config_test PASS");
    return 0;
}

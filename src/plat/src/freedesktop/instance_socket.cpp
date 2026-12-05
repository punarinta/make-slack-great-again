#include "freedesktop/instance_socket.h"
#include "core/hash.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

namespace plat::linux_instance {
// The uid of the process at the other end of a Unix socket, or false.
// getpeereid is the BSDs' (and musl's); glibc has only SO_PEERCRED.
bool peerUid(int fd, uid_t *uid) {
#if defined(SO_PEERCRED) && defined(__linux__)
    ucred     cr{};
    socklen_t len = sizeof cr;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) != 0 || len != sizeof cr)
        return false;
    *uid = cr.uid;
    return true;
#else
    gid_t gid;
    return getpeereid(fd, uid, &gid) == 0;
#endif
}

static bool isOurDir(const char *dir) {
    struct stat st{};
    return dir && dir[0] == '/' && stat(dir, &st) == 0 && S_ISDIR(st.st_mode) &&
           st.st_uid == getuid();
}

std::string runtimeSocketDir(const char *rt) {
    if (isOurDir(rt)) {
        if (const char *fp = std::getenv("FLATPAK_ID"); fp && *fp) {
            const std::string app = std::string(rt) + "/app/" + fp;
            if (isOurDir(app.c_str()))
                return app;
        }
        return rt;
    }
    return {};
}

std::string fallbackDir() {
    return "/tmp/plat-" + std::to_string(getuid());
}

// Key → file name: safe characters only, and short enough for sun_path
// (108 bytes) even under a long runtime dir; long keys keep a hash suffix so
// two of them never collide by truncation.
std::string socketName(std::string_view key) {
    std::string s;
    for (char c : key)
        s += (std::isalnum(uint8_t(c)) || c == '.' || c == '-' || c == '_') ? c : '_';
    if (s.size() > 40) {
        const uint64_t h = core::fnv1a(key);
        char           hex[17];
        std::snprintf(hex, sizeof hex, "%016llx", (unsigned long long)h);
        s = s.substr(0, 23) + "-" + hex;
    }
    return "plat-" + s;
}

bool makeAddr(const std::string &path, sockaddr_un *a) {
    std::memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    if (path.size() >= sizeof a->sun_path)
        return false;
    std::memcpy(a->sun_path, path.c_str(), path.size());
    return true;
}

int connectExisting(std::string_view key) {
    // No socket here: try another conventional directory. A connected but wrong-uid
    // peer is a definitive failure and must never receive a frame.
    auto connectIn = [&](const std::string &dir) -> std::optional<int> {
        sockaddr_un addr{};
        if (dir.empty() || !makeAddr(dir + "/" + socketName(key) + ".sock", &addr))
            return std::nullopt;
        const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0)
            return -1;
        const timeval tv{kSecondaryMs / 1000, (kSecondaryMs % 1000) * 1000};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        if (connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
            close(fd);
            return std::nullopt;
        }
        uid_t uid = 0;
        if (peerUid(fd, &uid) && uid == getuid())
            return fd;
        close(fd);
        return -1;
    };
    if (auto dir = runtimeSocketDir(std::getenv("XDG_RUNTIME_DIR")); !dir.empty())
        return connectIn(dir).value_or(-1);
#ifdef __linux__
    // SSH sessions may lack the desktop's XDG_RUNTIME_DIR.
    const auto runtime = "/run/user/" + std::to_string(getuid());
    if (auto fd = connectIn(runtimeSocketDir(runtime.c_str())))
        return *fd;
#endif
    const auto fallback = fallbackDir();
    return isOurDir(fallback.c_str()) ? connectIn(fallback).value_or(-1) : -1;
}
} // namespace plat::linux_instance

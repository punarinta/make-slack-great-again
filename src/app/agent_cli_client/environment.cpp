#include "app/agent_cli_client/environment.h"
#include "app/agent_cli_client/client.h"

#include "base/file.h"
#include "base/process.h"

#include "app/agent_cli_client/mode.h"
#include "app/identity.h"
#include "plat/instance.h"

#ifdef __linux__
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace cli {

std::string cacheDirectory() {
    if (auto override = base::env("MSGA_CACHE_DIR"); !override.empty())
        return override;
#if defined(__APPLE__)
    return file::join(base::homeDir(), "Library/Caches/msga/MSGA");
#elif defined(_WIN32)
    return file::join(base::env("LOCALAPPDATA"), "msga/MSGA/cache");
#else
    const auto xdg = base::env("XDG_CACHE_HOME");
    return file::join(xdg.empty() ? file::join(base::homeDir(), ".cache") : xdg, "msga/MSGA");
#endif
}

std::string configDirectory() {
#if defined(__APPLE__)
    return file::join(base::homeDir(), "Library/Application Support/msga/MSGA");
#elif defined(_WIN32)
    return file::join(base::env("APPDATA"), "msga/MSGA");
#else
    const auto xdg = base::env("XDG_CONFIG_HOME");
    return file::join(xdg.empty() ? file::join(base::homeDir(), ".config") : xdg, "msga");
#endif
}

std::string desktopExecutable() {
    // This program is the desktop. MSGA_EXECUTABLE names another one.
    auto exe = base::env("MSGA_EXECUTABLE");
    return exe.empty() ? base::executablePath() : exe;
}

bool desktopRunning() {
    if (plat::instanceRunning(identity::instanceKey()))
        return true;
#ifdef __linux__
    // A desktop whose socket this login cannot reach (another runtime
    // directory). Command-line processes of the same program do not count.
    std::vector<file::DirEntry> processes;
    file::listDir("/proc", &processes);
    for (const auto &proc : processes) {
        if (proc.name.empty() ||
            !std::ranges::all_of(proc.name, [](char c) { return c >= '0' && c <= '9'; }))
            continue;
        const auto  path = "/proc/" + proc.name;
        struct stat info{};
        if (::stat(path.c_str(), &info) != 0 || info.st_uid != getuid())
            continue;
        char       target[4096];
        const auto size = readlink((path + "/exe").c_str(), target, sizeof target);
        if (size <= 0 || size == sizeof target)
            continue;
        auto name      = file::baseName(std::string_view(target, size_t(size)));
        bool isDesktop = name == "msga";
        if (name.starts_with("msga-customized-")) {
            name.remove_prefix(16);
            isDesktop = !name.empty() && std::ranges::all_of(name, [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            });
        } else if (name.starts_with("msga-")) {
            name.remove_prefix(5);
            isDesktop = !name.empty() && std::ranges::all_of(name, [](char c) {
                return (c >= '0' && c <= '9') || c == '.' || c == '-';
            });
        }
        std::string words;
        if (!isDesktop || !file::readRange(path + "/cmdline", 0, 4096, &words))
            continue;
        const char *argv[2] = {words.c_str(), ""};
        if (const auto second = std::strlen(argv[0]) + 1; second < words.size())
            argv[1] = words.c_str() + second;
        if (!commandLineStart(2, argv))
            return true;
    }
#endif
    return false;
}

} // namespace cli

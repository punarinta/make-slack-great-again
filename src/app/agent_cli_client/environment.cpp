#include "app/agent_cli_client/environment.h"
#include "app/agent_cli_client/client.h"

#include "base/file.h"
#include "base/process.h"

#ifdef __linux__
#include "base/host.h"
#include "freedesktop/instance_socket.h"
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <vector>
#if !defined(_WIN32) && !defined(__linux__)
#include <unistd.h>
#endif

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
    auto exe = base::env("MSGA_EXECUTABLE");
    if (exe.empty())
        exe = base::findExecutable("msga");
#ifdef __APPLE__
    if (exe.empty()) {
        constexpr std::string_view relative = "Applications/MSGA.app/Contents/MacOS/msga";
        for (const auto &path :
             {file::join(base::homeDir(), relative), "/" + std::string(relative)})
            if (base::isExecutable(path))
                return path;
    }
#endif
    return exe;
}

bool desktopRunning() {
#ifdef __linux__
    const Fd socket(
        plat::linux_instance::connectExisting(base::host::inFlatpak() ? "com.nisdos.msga" : "msga")
    );
    if (socket)
        return true;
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
        auto name = file::baseName(std::string_view(target, size_t(size)));
        if (name == "msga")
            return true;
        if (name.starts_with("msga-customized-")) {
            name.remove_prefix(16);
            if (!name.empty() && std::ranges::all_of(name, [](char c) {
                    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                }))
                return true;
        } else if (name.starts_with("msga-")) {
            name.remove_prefix(5);
            if (!name.empty() && std::ranges::all_of(name, [](char c) {
                    return (c >= '0' && c <= '9') || c == '.' || c == '-';
                }))
                return true;
        }
    }
    return false;
#elif !defined(_WIN32)
    const auto exe = base::findExecutable("pgrep");
    return !exe.empty() && base::run(
                               exe,
                               {"-u", std::to_string(getuid()), "-ix", "msga"},
                               {.timeoutMs = 1000, .here = true}
                           )
                                   .code == 0;
#else
    const auto exe = base::findExecutable("tasklist");
    if (exe.empty())
        return false;
    const auto run = base::run(
        exe,
        {"/FI", "IMAGENAME eq msga.exe", "/FO", "CSV", "/NH"},
        {.timeoutMs = 1000, .here = true}
    );
    return run.code == 0 && run.output.find("\"msga.exe\"") != std::string::npos;
#endif
}

} // namespace cli

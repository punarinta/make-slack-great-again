#include "app/agent_cli_client/client.h"
#include "app/agent_cli_client/file_access.h"

#include "base/file.h"
#include "base/process.h"

#include <algorithm>
#include <cstdlib>

namespace cli {

std::optional<Reply> desktopHost(std::string &host) {
    if (std::getenv("MSGA_SSH_HOST"))
        host = base::env("MSGA_SSH_HOST");
    else {
        auto root = base::env("XDG_CONFIG_HOME");
        if (root.empty())
            root = file::join(base::homeDir(), ".config");
        const auto path = file::join(root, "msga-slack/ssh-host");
        if (file::exists(path)) {
            auto handle = openPrivateFile(path);
            if (!handle)
                return error(10, "invalid-ssh-host-file");
            auto contents = privateSnapshot(handle.get(), 256);
            if (!contents)
                return error(10, "invalid-ssh-host-file");
            const auto first = contents->find_first_not_of(" \r\n\t");
            if (first != std::string::npos)
                host = contents->substr(first, contents->find_last_not_of(" \r\n\t") - first + 1);
        }
    }
    const auto alnum = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
               c == '_';
    };
    if (!host.empty() && (!alnum(host.front()) || !std::ranges::all_of(host, [&](char c) {
            return alnum(c) || c == '-' || c == '.' || c == '@';
        })))
        return error(2, "invalid-ssh-alias");
    return {};
}

Remote::~Remote() = default;

std::optional<Reply> Remote::run(const std::string &, const Command &, Deadline) {
    return {}; // one-shot SSH transport below the common command layer
}

int serveRemote() {
    return 2;
}

} // namespace cli

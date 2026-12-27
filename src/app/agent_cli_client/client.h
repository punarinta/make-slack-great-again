// Commands and replies of the Slack command line, and its way to the running desktop.
#pragma once

#include "base/json.h"
#include "prim/fn.h"

#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace cli {

using Args     = std::vector<std::string>;
using Clock    = std::chrono::steady_clock;
using Deadline = Clock::time_point;

struct Command {
    enum Kind { Workspaces, Status, Read, Catalog } kind;
    std::string                workspace;
    int                        timeout = 120;
    Args                       arguments;
    std::optional<std::string> input = {}; // stands in for standard input
};
// The arguments from argv[first], and standard streams ready for a
// command-line caller (startup_posix.cpp, startup_win.cpp).
Args                   startCommandLine(int argc, char **argv, int first);
std::optional<Command> fastCommand(const Args &args);
bool                   validId(std::string_view id, std::string_view prefixes);

struct Reply {
    Reply(int exitCode, std::string json) : code(exitCode), result(std::move(json)) {}
    int         code;
    std::string result;
    bool        raw = false;
};
Reply       error(int code, std::string_view message, std::string_view hint = {});
Reply       commandError(int code, json::Value data);
// A desktop query can also return an already-formed CLI error.
Reply       desktopError(int code, json::Value data);
std::string envelope(const Reply &reply);
// Double embedded quotes in a quoted field. CSV also quotes commas and line breaks.
void        appendQuoted(std::string &out, std::string_view text);
void        appendCsvField(std::string &out, std::string_view text, bool forceQuotes = false);

// Has the running desktop do one request. Codes 0 and up are the desktop's own answer;
// 31 says that a change may have reached Slack.
// `takeFile` makes the reply of a download from its details and the file, while it is there.
using TakeFile = prim::Fn<Reply(json::Value details, const std::string &path)>;
Reply askDesktop(
    std::string_view request, Deadline deadline, bool change = false, const TakeFile &takeFile = {}
);
// A new directory only this user can enter, in <cache>/`under`. Older ones there are removed.
std::string newPrivateDirectory(std::string_view under, int64_t maxAge);
Reply       runDesktop(const Command &command, Deadline deadline);

// An error that lists what the caller could have meant.
Reply candidates(int code, std::string_view reason, const auto &rows) {
    json::Writer w;
    w.beginObject().key("error").value(reason).key("candidates").beginArray();
    for (const auto &row : rows)
        if constexpr (requires { row->write(w); })
            row->write(w);
        else
            w.value(row);
    return {code, w.endArray().endObject().take()};
}

} // namespace cli

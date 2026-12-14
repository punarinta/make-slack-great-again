// Native caller for MSGA's same-user desktop command channel.
#pragma once

#include "base/json.h"

#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace cli {

using Args                                      = std::vector<std::string>;
using Clock                                     = std::chrono::steady_clock;
using Deadline                                  = Clock::time_point;
constexpr size_t                  maxRequest    = 96 * 1024;
constexpr size_t                  maxReply      = 10 * 1024 * 1024;
constexpr int64_t                 maxAttachment = int64_t(1) << 30; // spooled; grants set the limit
constexpr int64_t                 maxInlineFile = 5 * 1024 * 1024;  // a base64 reply
inline constexpr std::string_view sshFileEnd    = "MEND";

class Fd {
public:
    explicit Fd(int value = -1) : _value(value) {}
    ~Fd();
    Fd(Fd &&other) noexcept;
    Fd &operator=(Fd &&other) noexcept;
    Fd(const Fd &)                 = delete;
    Fd      &operator=(const Fd &) = delete;
    int      get() const { return _value; }
    explicit operator bool() const { return _value >= 0; }
    void     reset(int value = -1);

private:
    int _value;
};

// A download without --timeout: a 1 GiB attachment at 1 MiB/s, with room to spare.
constexpr int downloadTimeout = 1200;

struct Command {
    enum Kind { Workspaces, Status, Download, Cached, Catalog } kind;
    std::string                workspace, file, out;
    int                        timeout = 120;
    Args                       arguments;
    bool                       mutation = false;
    std::optional<std::string> input;
};
// The arguments from argv[first], and standard streams ready for a
// command-line caller (startup_posix.cpp, startup_win.cpp).
Args                   startCommandLine(int argc, char **argv, int first);
void                   setNonBlocking(int fd);
std::optional<Command> fastCommand(const Args &args);
bool                   privateFd(int fd, bool directory);
bool                   validId(std::string_view id, std::string_view prefixes);

struct Reply {
    Reply(int exitCode, std::string json) : code(exitCode), result(std::move(json)) {}
    int         code;
    std::string result;
    bool        raw          = false;
    bool        remoteResult = false; // Preserve remote command results on stdout.
    // A verified private spool, open before the request directory is removed.
    Fd          attachment;
};
Reply       error(int code, std::string_view message);
Reply       commandError(int code, json::Value data);
// A desktop query can also return an already-formed CLI error.
Reply       desktopError(int code, json::Value data);
bool        decodeEnvelope(std::string bytes, json::Document &doc);
std::string envelope(const Reply &reply, bool wire = false);
// Double embedded quotes in a quoted field. CSV also quotes commas and line breaks.
void appendQuoted(std::string &out, std::string_view text);
void appendCsvField(std::string &out, std::string_view text, bool forceQuotes = false);

bool  readExact(int fd, void *data, size_t bytes, Deadline deadline);
bool  idlePeerClosed(int fd);
bool  writeExact(int fd, const void *data, size_t bytes, Deadline deadline);
bool  readFrame(int fd, const char *magic, size_t limit, std::string &payload, Deadline deadline);
bool  writeFrame(int fd, const char *magic, std::string_view payload, Deadline deadline);
bool  validDownload(json::Value result, std::string_view file, std::string_view workspace);
Reply saveDownload(
    Reply reply, int input, const std::string &output, Deadline deadline, bool expectEof
);
Reply saveLegacyDownload(json::Value result, const Command &command, Deadline deadline);
bool  streamBytes(int input, int output, size_t size, Deadline deadline);

class Desktop {
public:
    std::optional<Reply> run(const Command &command, Deadline deadline);
    std::optional<Reply> query(std::string_view request, Deadline deadline, bool canReplay = true);

    bool hasSocket() const { return bool(_socket); }
    // The desktop's own request channel; false where the platform has none.
    static bool streams();

private:
    Fd _socket;
};
std::optional<Reply> fetchDownload(
    Desktop &desktop, const std::string &workspace, const Command &command, Deadline deadline
);

std::optional<Reply> submitJob(
    Desktop    &desktop,
    std::string request,
    Deadline    deadline,
    bool        change   = false,
    bool        notifier = false
);

class Remote {
public:
    ~Remote();
    std::optional<Reply> run(const std::string &host, const Command &command, Deadline deadline);

private:
    bool connect(const std::string &host);
    void close();
    int  _pid         = -1;
    bool _unsupported = false;
    bool _supported   = false;
    Fd   _input, _output;
};
std::optional<Reply>
remoteCommand(const std::string &host, const Command &command, Deadline deadline);
int                  serveRemote();
std::optional<Reply> desktopHost(std::string &host);
} // namespace cli

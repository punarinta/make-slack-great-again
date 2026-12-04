// Linux caller for MSGA's same-user desktop command channel. Only reads use
// the native transport. The portable CLI remains authoritative for other commands.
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
constexpr int64_t                 maxAttachment = 5 * 1024 * 1024;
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

struct Command {
    enum Kind { Workspaces, Status, Download } kind;
    std::string workspace, file, out;
    int         timeout = 120;
};
std::optional<Command> fastCommand(const Args &args);
bool                   privateFd(int fd, bool directory);
bool                   validId(std::string_view id, std::string_view prefixes);

struct Reply {
    Reply(int exitCode, std::string json) : code(exitCode), result(std::move(json)) {}
    int         code;
    std::string result;
    bool        remoteResult = false; // The portable SSH client emits remote results on stdout.
    // A verified private spool, open before the request directory is removed.
    Fd          attachment;
};
Reply       error(int code, std::string_view message);
bool        decodeEnvelope(std::string bytes, json::Document &doc);
std::string envelope(const Reply &reply, bool wire = false);

bool  readExact(int fd, void *data, size_t bytes, Deadline deadline);
bool  idlePeerClosed(int fd);
bool  writeExact(int fd, const void *data, size_t bytes, Deadline deadline);
bool  readFrame(int fd, const char *magic, size_t limit, std::string &payload, Deadline deadline);
bool  writeFrame(int fd, const char *magic, std::string_view payload, Deadline deadline);
bool  validDownload(json::Value result, std::string_view file, std::string_view workspace);
Reply saveDownload(
    Reply reply, int input, const std::string &output, Deadline deadline, bool expectEof
);
bool streamBytes(int input, int output, size_t size, Deadline deadline);

class Desktop {
public:
    std::optional<Reply> run(const Command &command, Deadline deadline);
    std::optional<Reply> query(std::string_view request, Deadline deadline, bool canReplay = true);

private:
    Fd _socket;
};
std::optional<Reply> fetchDownload(
    Desktop &desktop, const std::string &workspace, const Command &command, Deadline deadline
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
int                  serveRemote();
std::optional<Reply> desktopHost(std::string &host);
} // namespace cli

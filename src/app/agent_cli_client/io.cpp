#include "app/agent_cli_client/client.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include "base/crypto.h"
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace cli {
Fd::~Fd() {
    reset();
}
Fd::Fd(Fd &&other) noexcept : _value(std::exchange(other._value, -1)) {}
Fd &Fd::operator=(Fd &&other) noexcept {
    reset(std::exchange(other._value, -1));
    return *this;
}
void Fd::reset(int value) {
    if (_value >= 0)
        ::close(_value);
    _value = value;
}
bool privateFd(int fd, bool directory) {
    struct stat info{};
    return fd >= 0 && fstat(fd, &info) == 0 && info.st_uid == geteuid() && !(info.st_mode & 0077) &&
           (directory ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode));
}
bool validId(std::string_view id, std::string_view prefixes) {
    return id.size() >= 2 && prefixes.find(id.front()) != std::string_view::npos &&
           std::all_of(id.begin() + 1, id.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z');
           });
}
Reply error(int code, std::string_view message) {
    return {code, json::Writer().beginObject().key("error").value(message).endObject().take()};
}
bool decodeEnvelope(std::string bytes, json::Document &doc) {
    if (!doc.parse(std::move(bytes)))
        return false;
    const auto root = doc.root();
    return root["v"].isInt() && root["v"].exactInteger() == 1 && root["code"].isInt() &&
           root["code"].exactInteger() >= 0 && root["code"].exactInteger() <= 255 &&
           root["result"].isObject();
}
std::string envelope(const Reply &reply, bool wire) {
    std::string out = wire ? "{\"v\":1,\"code\":" : "{\"code\":";
    return out + std::to_string(reply.code) + ",\"result\":" + reply.result + "}";
}
namespace {
bool ready(int fd, short events, Deadline deadline) {
    for (;;) {
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (remaining < 0)
            return false;
        pollfd    desc{fd, events, 0};
        const int n = poll(&desc, 1, int(std::min<int64_t>(remaining + 1, INT_MAX)));
        if (n < 0 && errno == EINTR)
            continue;
        return n > 0 && (desc.revents & (events | POLLHUP | POLLERR));
    }
}
bool transfer(int fd, char *data, size_t bytes, Deadline deadline, bool reading) {
    while (bytes) {
        if (!ready(fd, reading ? POLLIN : POLLOUT, deadline))
            return false;
        const ssize_t count = reading ? ::read(fd, data, bytes) : ::write(fd, data, bytes);
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (count <= 0)
            return false;
        data += count;
        bytes -= size_t(count);
    }
    return true;
}
uint32_t decode32(const unsigned char *data) {
    return uint32_t(data[0]) | uint32_t(data[1]) << 8 | uint32_t(data[2]) << 16 |
           uint32_t(data[3]) << 24;
}
} // namespace
bool readExact(int fd, void *data, size_t bytes, Deadline deadline) {
    return transfer(fd, static_cast<char *>(data), bytes, deadline, true);
}
bool idlePeerClosed(int fd) {
    // A sequential idle peer has no unsolicited bytes. Readability means EOF or a bad peer.
    pollfd p{fd, POLLIN, 0};
    return poll(&p, 1, 0) == 1 && (p.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL));
}
bool writeExact(int fd, const void *data, size_t bytes, Deadline deadline) {
    return transfer(fd, static_cast<char *>(const_cast<void *>(data)), bytes, deadline, false);
}
bool readFrame(int fd, const char *magic, size_t limit, std::string &payload, Deadline deadline) {
    unsigned char header[12];
    if (!readExact(fd, header, sizeof header, deadline) || memcmp(header, magic, 4) ||
        decode32(header + 4) != 1)
        return false;
    const auto length = decode32(header + 8);
    if (!length || length > limit)
        return false;
    payload.resize(length);
    return readExact(fd, payload.data(), length, deadline);
}
bool writeFrame(int fd, const char *magic, std::string_view payload, Deadline deadline) {
    if (payload.empty() || payload.size() > maxReply)
        return false;
    unsigned char header[12]{};
    memcpy(header, magic, 4);
    header[4] = 1;
    for (int i = 0; i < 4; ++i)
        header[8 + i] = (payload.size() >> (8 * i)) & 255;
    // The small command and its header travel in one write/SSH packet.
    std::string frame(reinterpret_cast<const char *>(header), sizeof header);
    frame.append(payload);
    return writeExact(fd, frame.data(), frame.size(), deadline);
}
bool validDownload(json::Value result, std::string_view file, std::string_view workspace) {
    return result["id"].str() == file && validId(result["workspace"].str(), "TE") &&
           (workspace.empty() || result["workspace"].str() == workspace) &&
           result["status"].str() == "done" && result["transfer"].str() == "spool" &&
           !result.has("data_base64") && result["size"].isInt() &&
           result["size"].exactInteger() >= 0 && result["size"].exactInteger() <= maxAttachment;
}
bool streamBytes(int input, int output, size_t size, Deadline deadline) {
    std::array<char, 65536> buffer;
    while (size) {
        const size_t n = std::min(size, buffer.size());
        if (!readExact(input, buffer.data(), n, deadline) ||
            !writeExact(output, buffer.data(), n, deadline))
            return false;
        size -= n;
    }
    return true;
}
Reply saveDownload(
    Reply reply, int input, const std::string &output, Deadline deadline, bool expectEof
) {
    json::Document meta;
    if (!meta.parse(std::move(reply.result)))
        return error(16, "invalid-file-response");
    const auto    obj       = meta.root();
    const int64_t size      = obj["size"].exactInteger();
    auto          slash     = output.rfind('/');
    const auto    directory = slash == std::string::npos ? "."
                              : slash == 0               ? "/"
                                                         : output.substr(0, slash);
    const auto    name      = output.substr(slash == std::string::npos ? 0 : slash + 1);
    Fd            dir(open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    const auto    id = crypto::randomHex(16);
    if (!dir || id.empty() || name.empty())
        return error(16, "attachment-copy-failed");
    const std::string staging = ".msga-download-" + id;
    Fd                stage(openat(
        dir.get(), staging.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600
    ));
    if (!stage)
        return error(16, "attachment-copy-failed");
    char extra;
    bool copied = streamBytes(input, stage.get(), size_t(size), deadline);
    if (copied && expectEof)
        copied = ::read(input, &extra, 1) == 0;
    if (copied && !expectEof) {
        // The SSH peer confirms it read exactly the advertised bytes before publication.
        char end[sshFileEnd.size()];
        copied = readExact(input, end, sizeof end, deadline) &&
                 std::string_view(end, sizeof end) == sshFileEnd;
    }
    const bool saved =
        copied && linkat(dir.get(), staging.c_str(), dir.get(), name.c_str(), 0) == 0;
    const int err = errno;
    unlinkat(dir.get(), staging.c_str(), 0);
    if (!saved)
        return copied && err == EEXIST ? error(2, "output-already-exists")
                                       : error(16, "attachment-copy-failed");
    json::Writer out;
    out.beginObject();
    for (const auto field : obj)
        if (field.key() != "transfer" && field.key() != "path" && field.key() != "bytes" &&
            field.key() != "untrusted_slack_content")
            out.key(field.key()).value(field);
    out.key("path")
        .value(output)
        .key("bytes")
        .value(size)
        .key("untrusted_slack_content")
        .value(true);
    return {0, out.endObject().take()};
}
} // namespace cli

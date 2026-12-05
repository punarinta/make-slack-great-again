#include "app/agent_cli_client/client.h"
#include "app/agent_cli_client/environment.h"
#include "app/agent_cli_client/file_access.h"
#include "base/file.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <vector>
#include <ctime>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include "base/crypto.h"
#include <sys/stat.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <poll.h>
#include <unistd.h>
#endif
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
    if (_value >= 0) {
#ifdef _WIN32
        ::_close(_value);
#else
        ::close(_value);
#endif
    }
    _value = value;
}
void setNonBlocking(int fd) {
#ifdef _WIN32
    (void)fd; // no stream channel on Windows
#else
    fcntl(fd, F_SETFL, O_NONBLOCK);
#endif
}
bool privateFd(int fd, bool directory) {
#ifdef _WIN32
    if (fd < 0)
        return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const auto                 handle = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
    return GetFileType(handle) == FILE_TYPE_DISK && GetFileInformationByHandle(handle, &info) &&
           !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
           bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == directory;
#else
    struct stat info{};
    return fd >= 0 && fstat(fd, &info) == 0 && info.st_uid == geteuid() && !(info.st_mode & 0077) &&
           (directory ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode));
#endif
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
void appendQuoted(std::string &out, std::string_view text) {
    out += '"';
    for (const char c : text) {
        if (c == '"')
            out += '"';
        out += c;
    }
    out += '"';
}
void appendCsvField(std::string &out, std::string_view text, bool forceQuotes) {
    if (forceQuotes || text.find_first_of(",\"\r\n") != text.npos)
        appendQuoted(out, text);
    else
        out += text;
}
namespace {
#ifndef _WIN32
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
#endif
bool transfer(int fd, char *data, size_t bytes, Deadline deadline, bool reading) {
    while (bytes) {
#ifdef _WIN32
        if (Clock::now() >= deadline)
            return false;
        const auto chunk = unsigned(std::min<size_t>(bytes, 65536));
        const int  count = reading ? ::_read(fd, data, chunk) : ::_write(fd, data, chunk);
#else
        if (!ready(fd, reading ? POLLIN : POLLOUT, deadline))
            return false;
        const ssize_t count = reading ? ::read(fd, data, bytes) : ::write(fd, data, bytes);
#endif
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
#ifdef _WIN32
    (void)fd;
    return true; // The Windows client uses one-shot SSH.
#else
    // A sequential idle peer has no unsolicited bytes. Readability means EOF or a bad peer.
    pollfd p{fd, POLLIN, 0};
    return poll(&p, 1, 0) == 1 && (p.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL));
#endif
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
namespace {
// Where a download without --out goes: a new private directory in MSGA's cache, removed
// after a day. The name is the file ID and a plain extension, never Slack's file name.
std::string ownDownloadPath(json::Value file) {
    const auto parent = file::join(cacheDirectory(), "agent-cli");
    const auto root   = file::join(parent, "downloads");
    const auto id     = crypto::randomHex(16);
    const auto plain  = [](std::string_view text, size_t limit) {
        return !text.empty() && text.size() <= limit &&
               std::ranges::all_of(text, [](unsigned char c) { return std::isalnum(c); });
    };
    if (id.empty() || !plain(file["id"].str(), 32) || !file::makeDirs(cacheDirectory()))
        return {};
#ifdef _WIN32
    if (!file::makeDirs(root) || !privateDirectory(parent))
        return {};
#else
    if ((mkdir(parent.c_str(), 0700) && errno != EEXIST) ||
        (mkdir(root.c_str(), 0700) && errno != EEXIST) || !privateDirectory(root))
        return {};
#endif
    std::vector<file::DirEntry> old;
    file::listDir(root, &old);
    for (const auto &entry : old) {
        if (!entry.isDir || entry.mtime >= int64_t(time(nullptr)) - 86400 ||
            entry.name.size() != 32 ||
            entry.name.find_first_not_of("0123456789abcdef") != std::string::npos)
            continue;
        std::vector<file::DirEntry> parts;
        const auto                  path = file::join(root, entry.name);
        if (!file::listDir(path, &parts) || parts.size() > 1 ||
            std::ranges::any_of(parts, [](const auto &part) { return part.isDir; }))
            continue; // not as we left it
        for (const auto &part : parts)
            file::remove(file::join(path, part.name));
        file::remove(path);
    }
    const auto directory = file::join(root, id);
#ifdef _WIN32
    if (!file::makeDirs(directory))
        return {};
#else
    if (mkdir(directory.c_str(), 0700))
        return {};
#endif
    const auto  name = file["name"].str();
    const auto  dot  = name.rfind('.');
    std::string type(dot == name.npos ? file["filetype"].str() : name.substr(dot + 1));
    for (auto &c : type)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return file::join(directory, std::string(file["id"].str()) + "." + (plain(type, 8) ? type : "bin"));
}
} // namespace

Reply saveDownload(
    Reply reply, int input, const std::string &requested, Deadline deadline, bool expectEof
) {
    json::Document meta;
    if (!meta.parse(std::move(reply.result)))
        return error(16, "invalid-file-response");
    const auto    obj  = meta.root();
    const int64_t size = obj["size"].exactInteger();
    const auto    output = requested.empty() ? ownDownloadPath(obj) : requested;
    if (output.empty())
        return error(16, "attachment-copy-failed");
#ifdef _WIN32
    const auto directory = file::dirName(output);
    const auto id        = crypto::randomHex(16);
    if (output.empty() || id.empty())
        return error(16, "attachment-copy-failed");
    const auto staging = file::join(directory.empty() ? "." : directory, ".msga-download-" + id);
    Fd         stage   = openNewFile(staging);
    if (!stage)
        return error(16, "attachment-copy-failed");
    char       extra;
    const bool copied = streamBytes(input, stage.get(), size_t(size), deadline) && expectEof &&
                        ::_read(input, &extra, 1) == 0;
    stage.reset();
    bool       exists = false;
    const bool saved  = copied && publishNewFile(staging, output, exists);
    if (!saved) {
        file::remove(staging);
        return exists ? error(2, "output-already-exists") : error(16, "attachment-copy-failed");
    }
#else
    auto       slash     = output.rfind('/');
    const auto directory = slash == std::string::npos ? "."
                           : slash == 0               ? "/"
                                                      : output.substr(0, slash);
    const auto name      = output.substr(slash == std::string::npos ? 0 : slash + 1);
    Fd         dir(open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    const auto id = crypto::randomHex(16);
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
#endif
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
Reply saveLegacyDownload(json::Value result, const Command &command, Deadline until) {
    const auto encoded = result["data_base64"].str();
    if (result["id"].str() != command.file || !validId(result["workspace"].str(), "TE") ||
        (validId(command.workspace, "TE") && result["workspace"].str() != command.workspace) ||
        result["status"].str() != "done" || !result["data_base64"].isString())
        return error(16, "invalid-file-response");
    const auto end  = encoded.find('=');
    const auto data = encoded.substr(0, end);
    if (encoded.size() % 4 || encoded.size() > (size_t(maxAttachment) + 2) / 3 * 4 ||
        (end != std::string_view::npos &&
         (encoded.size() - end > 2 ||
          encoded.substr(end).find_first_not_of('=') != std::string_view::npos)) ||
        !std::ranges::all_of(data, [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                   c == '+' || c == '/';
        }))
        return error(16, "invalid-file-contents");
    std::string bytes;
    if (!crypto::base64Decode(encoded, &bytes))
        return error(16, "invalid-file-contents");
    if (bytes.size() > size_t(maxAttachment))
        return error(16, "file-too-large");
    if (result["size"].exists() &&
        (!result["size"].isInt() || result["size"].exactInteger() != int64_t(bytes.size())))
        return error(16, "invalid-file-size");
    const auto random = crypto::randomHex(16);
    if (random.empty() || command.out.empty() || file::baseName(command.out).empty())
        return error(16, "attachment-copy-failed");
    const auto dir   = file::dirName(command.out);
    const auto stage = file::join(dir.empty() ? "." : dir, ".msga-download-" + random);
#ifdef _WIN32
    auto output = openNewFile(stage);
#else
    Fd output(open(stage.c_str(), O_WRONLY | O_NOFOLLOW | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
#endif
    if (!output)
        return error(16, "attachment-copy-failed");
    const bool copied = writeExact(output.get(), bytes.data(), bytes.size(), until);
    output.reset();
    bool exists = false, published = false;
    if (copied) {
#ifdef _WIN32
        published = publishNewFile(stage, command.out, exists);
#else
        published = ::link(stage.c_str(), command.out.c_str()) == 0;
        exists    = !published && errno == EEXIST;
#endif
    }
    file::remove(stage);
    if (!published)
        return exists ? error(2, "output-already-exists") : error(16, "attachment-copy-failed");
    json::Writer w;
    w.beginObject();
    for (const auto field : result)
        if (field.key() != "data_base64" && field.key() != "path" && field.key() != "bytes" &&
            field.key() != "untrusted_slack_content")
            w.key(field.key()).value(field);
    w.key("path")
        .value(command.out)
        .key("bytes")
        .value(int64_t(bytes.size()))
        .key("untrusted_slack_content")
        .value(true)
        .endObject();
    return Reply(0, w.take());
}

} // namespace cli

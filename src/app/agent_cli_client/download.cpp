#include "app/agent_cli_client/download.h"

#include "app/agent_cli/notify.h"
#include "app/agent_cli_client/catalog.h"
#include "app/agent_cli_client/input.h"
#include "base/crypto.h"
#include "base/file.h"
#include "base/str.h"

#include <algorithm>
#ifdef _WIN32
#include "base/winstr.h"
#include <windows.h>
#else
#include <cerrno>
#include <unistd.h>
#endif

namespace cli {
namespace {
constexpr int64_t maxInline = 5 * 1024 * 1024;

// The file ID and a plain extension, never Slack's file name.
std::string ownPath(json::Value file) {
    const auto dir  = newPrivateDirectory("agent-cli/downloads", 86400);
    const auto name = file["name"].str();
    const auto dot  = name.rfind('.');
    auto type = str::asciiLower(dot == name.npos ? file["filetype"].str() : name.substr(dot + 1));
    if (type.empty() || type.size() > 8 ||
        type.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") != type.npos)
        type = "bin";
    return dir.empty() ? dir : file::join(dir, std::string(file["id"].str()) + "." + type);
}

// Gives the finished copy its name unless something has that name.
bool publish(const std::string &staging, const std::string &path, bool &exists) {
#ifdef _WIN32
    const bool done = MoveFileW(base::widePath(staging).c_str(), base::widePath(path).c_str());
    exists          = !done && file::exists(path);
#else
    const bool done = ::link(staging.c_str(), path.c_str()) == 0;
    exists          = !done && errno == EEXIST;
    file::remove(staging);
#endif
    return done;
}

} // namespace

Reply saveFile(json::Value details, const std::string &from, const std::string &out) {
    const auto size = details["size"].integer(-1);
    if (!agent_cli::privatePath(from, false) || file::size(from) != size)
        return error(16, "invalid-file-response");
    json::Writer w;
    w.beginObject();
    for (const auto field : details)
        if (!oneOf(field.key(), "path bytes untrusted_slack_content"))
            w.key(field.key()).value(field);
    w.key("untrusted_slack_content").value(true);
    if (out == "-") {
        std::string bytes;
        if (size > maxInline)
            return error(16, "file-too-large");
        if (!file::readAll(from, &bytes))
            return error(16, "attachment-copy-failed");
        w.key("data_base64").value(crypto::base64(bytes));
        return {0, w.endObject().take()};
    }
    const auto path    = out.empty() ? ownPath(details) : out;
    const auto staging = file::join(
        file::dirName(path).empty() ? "." : file::dirName(path),
        ".msga-download-" + crypto::randomHex(16)
    );
    file::PartWriter copy(staging, 0600);
    std::string      chunk;
    bool             copied = !path.empty() && !file::baseName(path).empty();
    for (int64_t at = 0; copied && at < size; at += int64_t(chunk.size()))
        copied = file::readRange(from, at, 1 << 20, &chunk) && !chunk.empty() &&
                 copy.write(chunk.data(), chunk.size());
    bool exists = false;
    if (!copied || !copy.commit() || !publish(staging, path, exists)) {
        file::remove(staging);
        return exists ? error(2, "output-already-exists") : error(16, "attachment-copy-failed");
    }
    w.key("path").value(path).key("bytes").value(size);
    return {0, w.endObject().take()};
}

Reply download(
    std::string_view team, std::string_view file, const std::string &out, Deadline until
) {
    json::Writer request;
    request.beginObject()
        .key("workspace")
        .value(team)
        .key("action")
        .value("files download")
        .key("file")
        .value(file)
        .endObject();
    auto reply =
        askDesktop(request.take(), until, false, [&](json::Value details, const auto &path) {
            return details["id"].str() == file && details["workspace"].str() == team
                       ? saveFile(details, path, out)
                       : error(16, "invalid-file-response");
        });
    json::Document failure;
    if (reply.code && failure.parse(reply.result))
        return desktopError(reply.code, failure.root());
    return reply;
}

} // namespace cli

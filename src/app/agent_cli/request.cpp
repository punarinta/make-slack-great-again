#include "app/agent_cli/request.h"
#include "app/agent_cli/notify.h"

#include "base/file.h"
#include "base/time.h"

#ifdef _WIN32
#include "base/winstr.h"
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace agent_cli {
namespace {
bool claim(const std::string &from, const std::string &to) {
#ifdef _WIN32
    return MoveFileW(base::widePath(from).c_str(), base::widePath(to).c_str()) != 0;
#else
    return ::rename(from.c_str(), to.c_str()) == 0;
#endif
}

} // namespace

std::shared_ptr<Request> takeRequest(const std::string &cacheDir, std::string_view id) {
    if (cacheDir.empty() || !validRequestId(id))
        return {};
    const auto root  = file::join(cacheDir, "agent-cli");
    const auto dir   = file::join(root, id);
    const auto inbox = file::join(dir, "request.json");
    const auto taken = file::join(dir, "processing.json");
    if (!privatePath(root, true) || !privatePath(dir, true) || !privatePath(inbox, false) ||
        !claim(inbox, taken))
        return {};
    auto req       = std::make_shared<Request>();
    req->directory = dir;
    std::string body;
    if (!file::readRange(taken, 0, kMaxRequest + 1, &body) || body.size() > kMaxRequest ||
        !req->document.parse(std::move(body)) || req->document.root()["v"].integer() != 1 ||
        !req->document.root()["args"].isObject())
        return {};
    // The in-flight marker contains no message text after the desktop has read it.
    if (!file::overwrite(taken, ""))
        return {};
#ifndef _WIN32
    req->lock = ::open(taken.c_str(), O_RDONLY | O_CLOEXEC);
#endif
    req->deadline = req->document.root()["expires"].integer();
    return req->active() ? req : nullptr;
}

Request::~Request() {
#ifndef _WIN32
    if (lock >= 0)
        ::close(lock);
#endif
}

bool Request::active() const {
#ifndef _WIN32
    if (::flock(lock, LOCK_SH | LOCK_NB) == 0)
        return false; // the caller's own lock went with it
#endif
    const auto now = base::nowSecs();
    return deadline >= now && deadline <= now + 3601 && privatePath(directory, true) &&
           privatePath(file::join(directory, "processing.json"), false);
}

bool Request::finish(const Result &result) const {
    if (!active())
        return false;
    json::Document parsed;
    if (!parsed.parse(result.json))
        return false;
    if (result.code)
        file::remove(attachment());
    json::Writer out;
    out.beginObject();
    detail::putInt(out, "v", 1);
    detail::putInt(out, "code", result.code);
    out.key("result").value(parsed.root()).endObject();
    const auto part = file::join(directory, "response.part");
    return privatePath(part, false) && file::overwrite(part, out.take()) && active() &&
           claim(part, file::join(directory, "response.json"));
}

} // namespace agent_cli

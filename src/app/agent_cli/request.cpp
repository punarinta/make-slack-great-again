#include "app/agent_cli/request.h"
#include "app/agent_cli/notify.h"
#include "app/agent_cli/catalog.h"

#include "base/file.h"
#include "base/str.h"
#include "base/time.h"

#include <cstdio>
#include <fcntl.h>
#include <mutex>
#ifdef _WIN32
#include "base/winstr.h"
#include <windows.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace agent_cli {
namespace {
using detail::flag;
using detail::text;

bool privatePath(const std::string &path, bool directory) {
#ifdef _WIN32
    // The account's LocalAppData/profile ACL protects the request and config.
    const DWORD attrs = GetFileAttributesW(base::widePath(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_REPARSE_POINT) &&
           bool(attrs & FILE_ATTRIBUTE_DIRECTORY) == directory;
#else
    struct stat s{};
    return ::lstat(path.c_str(), &s) == 0 && s.st_uid == ::geteuid() && !(s.st_mode & 0077) &&
           (directory ? S_ISDIR(s.st_mode) : S_ISREG(s.st_mode));
#endif
}

bool claim(const std::string &from, const std::string &to) {
#ifdef _WIN32
    return MoveFileW(base::widePath(from).c_str(), base::widePath(to).c_str()) != 0;
#else
    return ::rename(from.c_str(), to.c_str()) == 0;
#endif
}

} // namespace

class Request::Attachment final : public AttachmentSpool {
public:
    // Exclusive creation protects pre-existing entries, including symbolic links.
    static std::shared_ptr<Attachment> create(const std::string &directory) {
        auto result = std::shared_ptr<Attachment>(new Attachment(directory));
#ifdef _WIN32
        int fd = ::_wopen(
            base::widePath(result->_part).c_str(),
            _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY | _O_NOINHERIT,
            _S_IREAD | _S_IWRITE
        );
#else
        result->_dir = ::open(directory.c_str(), O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
        struct stat dir{};
        if (result->_dir < 0 || ::fstat(result->_dir, &dir) || dir.st_uid != ::geteuid() ||
            (dir.st_mode & 0077))
            return {};
        int fd = ::openat(
            result->_dir,
            "attachment.part",
            O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
            0600
        );
#endif
        if (fd < 0)
            return {};
        result->_ownsPart = true;
#ifdef _WIN32
        result->_stream = ::_fdopen(fd, "wb");
        if (!result->_stream)
            ::_close(fd);
#else
        result->_stream = ::fdopen(fd, "wb");
        if (!result->_stream)
            ::close(fd);
#endif
        return result->_stream ? result : nullptr;
    }

    ~Attachment() override {
        discard();
#ifndef _WIN32
        if (_dir >= 0)
            ::close(_dir);
#endif
    }

    bool write(const char *bytes, size_t count) override {
        std::lock_guard lock(_mutex);
        if (!_stream || (count && std::fwrite(bytes, 1, count, _stream) != count))
            return false;
        _bytes += count;
        return true;
    }

    // The GET is complete. The response and its authorization still need to
    // reach the active request before a client can see a finished file.
    bool commit() override {
        std::lock_guard lock(_mutex);
        if (!_stream)
            return false;
#ifndef _WIN32
        const bool valid = ::fstat(::fileno(_stream), &_identity) == 0 &&
                           S_ISREG(_identity.st_mode) && _identity.st_nlink == 1;
#else
        const bool valid = true;
#endif
        _sealed = std::fclose(_stream) == 0 && valid;
        _stream = nullptr;
        return _sealed;
    }

    bool publish(int64_t size) {
        std::lock_guard lock(_mutex);
        if (!_sealed || size < 0 || uint64_t(size) != _bytes)
            return false;
#ifdef _WIN32
        if (!MoveFileW(base::widePath(_part).c_str(), base::widePath(_final).c_str()))
            return false;
#else
        if (::linkat(_dir, "attachment.part", _dir, "attachment.bin", 0))
            return false;
        struct stat published{};
        if (::fstatat(_dir, "attachment.bin", &published, AT_SYMLINK_NOFOLLOW) ||
            !S_ISREG(published.st_mode) || published.st_uid != ::geteuid() ||
            (published.st_mode & 0077) || published.st_dev != _identity.st_dev ||
            published.st_ino != _identity.st_ino || published.st_size != size ||
            ::unlinkat(_dir, "attachment.part", 0)) {
            ::unlinkat(_dir, "attachment.bin", 0);
            return false;
        }
#endif
        _ownsPart  = false;
        _published = true;
        return true;
    }

    // Ownership of the completed file passes to the CLI with response.json.
    void delivered() {
        std::lock_guard lock(_mutex);
        _published = false;
    }

    void discard() {
        std::lock_guard lock(_mutex);
        if (_stream) {
            std::fclose(_stream);
            _stream = nullptr;
        }
        if (_ownsPart) {
#ifdef _WIN32
            file::remove(_part);
#else
            ::unlinkat(_dir, "attachment.part", 0);
#endif
            _ownsPart = false;
        }
        if (_published) {
#ifdef _WIN32
            file::remove(_final);
#else
            ::unlinkat(_dir, "attachment.bin", 0);
#endif
            _published = false;
        }
        _sealed = false;
    }

private:
#ifdef _WIN32
    explicit Attachment(const std::string &directory)
        : _part(file::join(directory, "attachment.part")),
          _final(file::join(directory, "attachment.bin")) {}
    std::string _part, _final;
#else
    explicit Attachment(const std::string &) {}
    int         _dir = -1;
    struct stat _identity{};
#endif
    std::FILE *_stream = nullptr;
    std::mutex _mutex;
    uint64_t   _bytes    = 0;
    bool       _ownsPart = false, _sealed = false, _published = false;
};

namespace {

// `item` is one of the '|'-separated entries.
bool inList(const char *list, std::string_view item) {
    str::Splitter entries(list, '|');
    for (std::string_view entry; entries.next(&entry);)
        if (entry == item)
            return true;
    return false;
}

// Scope real writes by the resource whose state they change. Whole-workspace
// operations need the literal "workspace" entry. Unknown actions fail closed.
std::string_view writeTarget(json::Value r) {
    const auto action = text(r, "action");
    if (inList(
            "send|edit|draft create|draft update|draft delete|reaction add|reaction remove|"
            "channel mark|channel join|channel leave",
            action
        ))
        return text(r, "channel");
    if (inList("groups join|groups leave|groups update|groups members", action))
        return text(r, "group");
    if (action == "saved update")
        return text(r, "item");
    if (inList("groups create|saved clear-completed", action))
        return "workspace";
    return {};
}

// The rules of the request's workspace; false when the grants file is unusable.
bool readRules(const std::string &configDir, json::Document &doc) {
    const auto path = file::join(configDir, "agent-cli-permissions.json");
    if (configDir.empty() || !file::exists(path))
        return true; // The default permits reads and previews.
    std::string text;
    return privatePath(path, false) && file::readRange(path, 0, 65537, &text) &&
           text.size() <= 65536 && doc.parse(std::move(text)) && doc.root()["v"].integer() == 1 &&
           doc.root()["workspaces"].isObject();
}

bool actionEnabled(json::Value workspace, std::string_view action) {
    const auto actions = workspace["enabled_actions"];
    if (!actions.exists())
        return true;
    if (actions.isArray())
        for (const auto item : actions)
            if (item.isString() && item.str() == action)
                return true;
    return false;
}

// A downloaded file is in scope through its own ID and everywhere Slack shares it.
bool fileShared(json::Value file, std::string_view id) {
    for (const char *key : {"channels", "groups", "ims"})
        for (const auto channel : file[key])
            if (channel.str() == id)
                return true;
    for (const char *key : {"public", "private"})
        for (const auto share : file["shares"][key])
            if (share.key() == id)
                return true;
    return false;
}

bool scopeAllowed(json::Value rule, std::string_view target, json::Value file) {
    if (rule.isBool())
        return rule.boolean();
    const bool deny    = rule.isObject() && rule.size() == 1 && rule["deny"].isArray();
    const auto entries = deny ? rule["deny"] : rule;
    if (!entries.isArray())
        return false;
    bool match = false;
    for (const auto id : entries) {
        if (!id.isString() || id.str().empty())
            return false;
        if (id.str() == target || fileShared(file, id.str()))
            match = true;
    }
    return deny ? !match : match;
}
} // namespace

namespace {
bool binaryDownload(json::Value args) {
    return text(args, "action") == "files download" && flag(args, "binary");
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
    if (!file::readRange(taken, 0, 96 * 1024 + 1, &body) || body.size() > 96 * 1024 ||
        !req->document.parse(std::move(body)) || req->document.root()["v"].integer() != 1 ||
        !req->document.root()["args"].isObject())
        return {};
    // The in-flight marker contains no message text after the desktop has read it.
    if (!file::overwrite(taken, ""))
        return {};
    req->deadline = req->document.root()["expires"].integer();
    return req->active() ? req : nullptr;
}

bool Request::active() const {
    const auto now = base::nowSecs();
    return deadline >= now && deadline <= now + 3601 && privatePath(directory, true) &&
           privatePath(file::join(directory, "processing.json"), false);
}

std::shared_ptr<AttachmentSpool> Request::openAttachment() const {
    const auto args = document.root()["args"];
    if (!active() || !binaryDownload(args))
        return {};
    if (_attachment)
        return {};
    _attachment = Attachment::create(directory);
    return _attachment;
}

bool Request::finish(const Result &result) const {
    auto       attachment = std::move(_attachment);
    const auto failed     = [&] {
        if (attachment)
            attachment->discard();
        return false;
    };
    if (!active())
        return failed();
    json::Document parsed;
    if (!parsed.parse(result.json))
        return failed();
    const auto args = document.root()["args"], reply = parsed.root();
    const bool binary = !result.code && binaryDownload(args);
    if (binary && (!attachment || text(reply, "transfer") != "spool" ||
                   text(reply, "id") != text(args, "file") ||
                   text(reply, "workspace") != text(args, "workspace") ||
                   text(reply, "status") != "done" || !reply["size"].isInt()))
        return failed();
    if (!binary && attachment)
        attachment->discard();
    json::Writer out;
    out.beginObject();
    detail::putInt(out, "v", 1);
    detail::putInt(out, "code", result.code);
    out.key("result").value(reply).endObject();
    const auto part = file::join(directory, "response.part");
    if (!privatePath(part, false) || !file::overwrite(part, out.take()) || !active())
        return failed();
    if (binary && !attachment->publish(reply["size"].integer()))
        return failed();
    if (!claim(part, file::join(directory, "response.json")))
        return failed();
    if (binary)
        attachment->delivered();
    return true;
}

bool permitted(const std::string &configDir, json::Value request) {
    json::Document rules;
    if (!readRules(configDir, rules))
        return false;
    const auto workspace = rules.root()["workspaces"][text(request, "workspace")];
    const auto action    = text(request, "action");
    if (!actionEnabled(workspace, action))
        return false;
    if (!flag(request, "apply") && !flag(request, "send"))
        return true;
    const auto target = writeTarget(request);
    return !target.empty() && scopeAllowed(workspace[action], target, {});
}

bool permittedFile(const std::string &configDir, json::Value request, json::Value file) {
    const auto     id = text(request, "file");
    json::Document rules;
    if (text(request, "action") != "files download" || id.empty() || id != text(file, "id") ||
        !readRules(configDir, rules))
        return false;
    const auto workspace = rules.root()["workspaces"][text(request, "workspace")];
    if (!actionEnabled(workspace, "files download"))
        return false;
    const auto specific = workspace["files download"];
    const auto rule =
        specific.exists() ? specific : rules.root()["workspaces"]["*"]["files download"];
    return scopeAllowed(rule, id, file);
}

size_t downloadLimit(const std::string &configDir, json::Value request) {
    json::Document rules;
    if (!readRules(configDir, rules))
        return defaultDownloadLimit;
    const auto workspaces = rules.root()["workspaces"];
    auto       value      = workspaces[text(request, "workspace")]["download_limit_mib"];
    if (!value.exists())
        value = workspaces["*"]["download_limit_mib"];
    constexpr int64_t mib = 1024 * 1024;
    if (!value.isInt() || value.exactInteger() < 1 ||
        value.exactInteger() > int64_t(maxDownloadLimit) / mib)
        return defaultDownloadLimit;
    return size_t(value.exactInteger() * mib);
}
} // namespace agent_cli

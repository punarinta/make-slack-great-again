#include "app/screens/common/downloads.h"

#include "app/identity.h"
#include "app/model/jobs.h"
#include "app/screens/common/file_dialogs.h"
#include "app/screens/common/message_text.h"
#include "app/screens/common/remote_images.h"
#include "base/crypto.h"
#include "base/file.h"
#include "base/i18n.h"
#include "base/mime.h"
#include "base/str.h"
#include "net/net.h"
#include "plat/plat.h"

#include <algorithm>
#include <memory>
#include <set>
#include <vector>

namespace screens {

namespace {

bool slackHost(const net::Url &url) {
    std::string_view host = url.host;
    if (host.ends_with('.'))
        host.remove_suffix(1);
    return host == "slack.com" || host.ends_with(".slack.com");
}

bool slackAddress(std::string_view address) {
    net::Url url;
    return (url.parse(address) && slackHost(url)) || str::iequals(address.substr(0, 8), "slack://");
}

void fileOpenError(Context &ctx) {
    if (ctx.backend.onError)
        ctx.backend.onError(i18n::tr("Couldn't open the Slack file."));
}

} // namespace

std::string openedFilePath(Context &ctx, const model::File &f, std::string_view ext) {
    const std::string cache = identity::cacheDir(ctx.app.platform());
    if (cache.empty())
        return {};
    const auto hash = crypto::sha256(str::concat({ctx.store().workspaceId, "\n", f.source()}));
    return file::join(cache, str::concat({"files/", crypto::hex(crypto::bytes(hash)), ".", ext}));
}

void openFileContent(
    Context &ctx, const model::File &f, std::weak_ptr<void> owner, bool fromSlackLink
) {
    net::Url provider;
    if (provider.parse(f.external) && (provider.scheme == "https" || provider.scheme == "http") &&
        !slackHost(provider)) {
        if (ctx.openUrl)
            ctx.openUrl(f.external);
        return;
    }

    net::Url   source;
    const bool remote = source.parse(f.source());
    const bool slack  = fromSlackLink || slackAddress(f.permalink) || slackAddress(f.external) ||
                        slackAddress(f.source()) ||
                        ((remote || (f.source().empty() && !f.id.empty())) &&
                         slackAddress(ctx.store().workspaceUrl));
    if (slack) {
        // Slack Connect and older cached messages may carry only the file ID.
        // Resolve it once in the originating workspace, as for a desktop link.
        if (!fromSlackLink && f.source().empty() && !f.id.empty() && ctx.openLink &&
            !ctx.store().workspaceId.empty() &&
            ctx.openLink(
                str::concat(
                    {"slack://file?team=",
                     net::percentEncode(ctx.store().workspaceId),
                     "&id=",
                     net::percentEncode(f.id)}
                )
            ))
            return;
        // A workspace file page can hand the same file back as slack://file.
        // Only Slack's HTTPS upload endpoint receives the workspace credentials.
        if (!remote || source.scheme != "https" || source.port != 443 ||
            source.host != "files.slack.com" || !source.target.starts_with("/files-pri/")) {
            fileOpenError(ctx);
            return;
        }
    } else if (!f.isHtml() || !remote) {
        const std::string &url = f.isHtml() && !f.path.empty() ? f.path : f.webUrl();
        if (ctx.openUrl && !url.empty())
            ctx.openUrl(fileUrl(url));
        return;
    }

    std::string_view type = f.mime;
    if (type.empty() || type == "application/octet-stream")
        type = mime::fromName(f.name);
    std::string_view ext;
    if (f.isHtml())
        ext = "html";
    else if (type.starts_with("video/") || type.starts_with("audio/") || type == "application/pdf")
        ext = mime::extension(type);

    // A server-provided filename is only a suggestion for a Save dialog.
    // Files opened automatically get the extension of the selected media type.
    std::string name = f.name.substr(f.name.find_last_of("/\\") + 1);
    if (name.empty() || name == "." || name == "..")
        name = i18n::tr("file");
    const std::string cached = ext.empty() ? std::string() : openedFilePath(ctx, f, ext);
    const bool        open   = !cached.empty();
    auto download            = [&ctx,
                                owner,
                                backend = &ctx.backend(),
                                source  = f.source(),
                                name,
                                open,
                                fallback = slack ? std::string() : f.permalink](std::string path) {
        if (path.empty() || owner.expired() || &ctx.backend() != backend)
            return;
        if (open && file::size(path) > 0) {
            if (ctx.openUrl)
                ctx.openUrl(file::toFileUrl(path));
            return;
        }
        // The streaming writer uses <path>.part. Repeated clicks share the first transfer.
        static std::set<std::string> pending;
        if (!pending.insert(path).second)
            return;
        fetchShared(
            ctx.app.platform(),
            *backend,
            source,
            path,
            name,
            [&ctx, owner, backend, path, open, fallback](bool ok, const std::string &error) {
                pending.erase(path);
                if (owner.expired())
                    return;
                if (ok && open && ctx.remote)
                    ctx.remote->noteWritten(path);
                if (&ctx.backend() != backend || error == "cancelled")
                    return;
                if (!ok && !fallback.empty() && ctx.openUrl)
                    ctx.openUrl(fallback);
                else if (!ok)
                    fileOpenError(ctx);
                else if (open && ctx.openUrl)
                    ctx.openUrl(file::toFileUrl(path));
            }
        );
    };
    if (!open) {
        saveFile(ctx, name, std::move(download));
        return;
    }

    download(cached);
}

void fetchFile(
    plat::App           &app,
    model::Backend      &backend,
    const std::string   &source,
    std::string          toPath,
    model::Backend::Done done
) {
    if (RemoteImages::isRemote(source)) {
        backend.downloadFile(source, std::move(toPath), std::move(done));
        return;
    }
    auto ok = std::make_shared<bool>(false);
    model::runInBackground(
        app,
        [ok, from = source, toPath = std::move(toPath)] {
            *ok = from == toPath || file::copy(from, toPath);
        },
        [ok, done = std::move(done)] {
            if (done)
                done(*ok, *ok ? std::string() : std::string("copy_failed"));
        }
    );
}

void fetchShared(
    plat::App           &app,
    model::Backend      &backend,
    const std::string   &source,
    const std::string   &toPath,
    const std::string   &name,
    model::Backend::Done done
) {
    struct Transfer {
        std::string                       path;
        std::vector<model::Backend::Done> waiting;
    };
    static std::vector<Transfer> transfers;
    const auto                   at = [](const std::string &path) {
        return std::find_if(transfers.begin(), transfers.end(), [&](const Transfer &t) {
            return t.path == path;
        });
    };
    if (const auto it = at(toPath); it != transfers.end()) {
        it->waiting.push_back(std::move(done));
        return;
    }
    transfers.push_back({toPath, {}});
    transfers.back().waiting.push_back(std::move(done));
    const int job = model::jobs().begin(i18n::arg(i18n::tr("Downloading %1"), name));
    fetchFile(app, backend, source, toPath, [at, toPath, job](bool ok, const std::string &error) {
        const auto it      = at(toPath);
        const auto waiting = std::move(it->waiting);
        transfers.erase(it);
        model::jobs().end(job);
        for (const model::Backend::Done &d : waiting)
            d(ok, error);
    });
}

std::string tempDownloadPath(plat::App &app, std::string_view name) {
    const std::string tmp = app.standardDir(plat::StandardDir::Temp);
    if (tmp.empty())
        return {};
    const std::string rnd = crypto::randomHex(8);
    if (rnd.empty())
        return {};
    const std::string dir = file::join(file::join(tmp, "msga/downloads"), rnd);
    if (!file::makeDirs(dir))
        return {};
    // Only the last path component, and never "" / "." / "..".
    std::string base(file::baseName(name));
    if (base.empty() || base == "." || base == "..")
        base = "file";
    return file::join(dir, base);
}

void removeTempDownload(const std::string &path) {
    file::remove(path);
    file::remove(file::dirName(path));
}

} // namespace screens

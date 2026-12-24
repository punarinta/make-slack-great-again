// Files the screens fetch for the user: the
// file bar's Download, "Copy full image", the CSV preview, Forward.
//
//   fetchFile(ctx, file.source(), path, [](bool ok, const std::string &err) {…});
//
// A local path (a pending upload, the demo, a Claude Code file) is copied on
// a worker thread; an http(s) URL goes to the backend, which downloads it
// with the service's credentials and writes it off the UI thread too. done
// runs on the UI thread, never inside the call. Register the wait with
// model::jobs() (app/model/jobs.h) around it.
#pragma once

#include "app/model/backend.h"

#include <memory>
#include <string>
#include <string_view>

namespace plat {
class App;
}

namespace screens {

struct Context;

// Open an attachment that wasn't handled by an inline viewer. Slack uploads
// are opened from their content or saved. A native Slack link can have only
// partial file metadata. Keep deferred actions tied to their original view.
void openFileContent(
    Context &ctx, const model::File &file, std::weak_ptr<void> owner, bool fromSlackLink = false
);

// Where the cache keeps such an upload, by its address, with the extension
// `ext`; "" without a cache.
std::string openedFilePath(Context &ctx, const model::File &file, std::string_view ext);

void fetchFile(
    plat::App           &app,
    model::Backend      &backend,
    const std::string   &source,
    std::string          toPath,
    model::Backend::Done done
);

// The same as a background job, "Downloading <name>"; a call for a `toPath`
// already on its way joins that transfer.
void fetchShared(
    plat::App           &app,
    model::Backend      &backend,
    const std::string   &source,
    const std::string   &toPath,
    const std::string   &name,
    model::Backend::Done done
);

// A fresh path for a downloaded copy of `name` under the OS temp directory
// (<Temp>/msga/downloads/<random>/<name>, the directory created), so
// a viewer or an upload can open it under its own name; "" if none.
std::string tempDownloadPath(plat::App &app, std::string_view name);
// Removes such a copy and the directory made for it.
void        removeTempDownload(const std::string &path);

} // namespace screens

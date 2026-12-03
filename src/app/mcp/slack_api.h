// The Slack Web API calls the MCP tools make that msga's own backend does
// not already expose (saved.*, usergroups writes), plus thin wrappers over
// the calls it does (client.counts, users.prefs.get, files.info and an
// authenticated file download). Everything goes through `call`, which retries
// a 429 the way the backend does.
#pragma once

#include "app/slack/web_api.h"
#include "base/json.h"
#include "net/net.h"

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace plat {
class App;
}

namespace mcp::slack_api {

using ApiDone = slack::ApiDone;

// The body of an authenticated file GET and an error ("" on a 2xx).
using DownloadDone = std::function<void(std::string body, const std::string &error)>;

// Runs `method` (form already built) and retries a 429 ("ratelimited") up to
// kMaxAttempts times, waiting out Retry-After (or slack::retryBackoffMs) via
// an app timer so the loop thread is never blocked. `done` runs on the loop
// thread like any other net::Client answer. The wrappers below all use it.
//
// `alive` (optional) is the caller's liveness guard: checked before every
// attempt and before `done`, so a workspace dropped or a server torn down
// while a call (or its retry timer) is in flight never reaches a dangling
// `store`/`auth`/`client`. Empty means always alive (the default, so existing
// call sites are unchanged).
void call(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    std::string_view      method,
    std::string           form,
    ApiDone               done,
    std::function<bool()> alive = {}
);

// saved.list: the "Save for later" items. An empty `cursor` is omitted;
// include_tombstones=true so deleted items come back too (the tools diff).
void savedList(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    std::string           filter,
    int                   limit,
    std::string           cursor,
    ApiDone               done,
    std::function<bool()> alive = {}
);

// saved.update: mark a saved message completed or set its reminder. An empty
// `mark` is left out. `dateDue` absent leaves the field out (a plain
// bookmark/removal); a present value is always sent, including 0, which Slack
// takes as "clear the reminder".
void savedUpdate(
    plat::App             &app,
    net::Client           &client,
    const slack::Auth     &auth,
    std::string            itemId,
    std::string            ts,
    std::string            mark,
    std::optional<int64_t> dateDue,
    ApiDone                done,
    std::function<bool()>  alive = {}
);

// saved.clearCompleted: drop the completed items from the list.
void savedClearCompleted(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    ApiDone               done,
    std::function<bool()> alive = {}
);

// usergroups.create. Empty optionals are left out of the form.
void usergroupsCreate(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    std::string           name,
    std::string           handle,
    std::string           description,
    std::string           channels,
    ApiDone               done,
    std::function<bool()> alive = {}
);

// usergroups.update. `usergroup` is required; the rest are optional.
void usergroupsUpdate(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    std::string           usergroup,
    std::string           name,
    std::string           handle,
    std::string           description,
    std::string           channels,
    ApiDone               done,
    std::function<bool()> alive = {}
);

// usergroups.users.update: replace a group's members (`users` is a
// comma-separated list of user ids).
void usergroupsUsersUpdate(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    std::string           usergroup,
    std::string           users,
    ApiDone               done,
    std::function<bool()> alive = {}
);

// users.prefs.get: the unreads/mute tools read its prefs (muted_channels).
void usersPrefsGet(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    ApiDone               done,
    std::function<bool()> alive = {}
);

// client.counts: the activity snapshot (threads, per-channel unreads).
void clientCounts(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    ApiDone               done,
    std::function<bool()> alive = {}
);

// files.info: metadata for one file (its url_private, name, ...).
void filesInfo(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    std::string           fileId,
    ApiDone               done,
    std::function<bool()> alive = {}
);

// An authenticated GET of a Slack file URL (files.info's url_private); the
// auth is the file's own workspace when the caller resolved one
// (slack::downloadAuth). Retries a 429 like `call`.
void downloadFile(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    std::string           url,
    DownloadDone          done,
    std::function<bool()> alive = {}
);

} // namespace mcp::slack_api

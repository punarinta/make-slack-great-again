#include "app/mcp/slack_api.h"

#include "base/str.h"
#include "plat/plat.h"

#include <cstdlib>
#include <memory>
#include <utility>

namespace mcp::slack_api {
namespace {

// One throttle retry beyond the first send, the way the backend does it:
// enough for a hiccup, not enough to pin a tool call.
constexpr int kMaxAttempts = 3;

// The wait before retrying `attempt` (0-based): Slack's Retry-After seconds
// when it sent one (apiCall folds the header into the document), else the
// shared backoff. MSGA_SLACK_TEST_SPEEDUP compresses it so tests don't sleep.
int retryDelayMs(int64_t retryAfterSecs, int attempt) {
    const int64_t ms = retryAfterSecs > 0 ? retryAfterSecs * 1000 : slack::retryBackoffMs(attempt);
    const int64_t speed = slack::testSpeedup();
    return int(ms / speed);
}

// State a JSON retry keeps between attempts. The auth is copied so a caller's
// temporary cannot dangle across an app-timer hop; `alive` (optional) is the
// caller's liveness guard, checked before every send and before `done`.
struct JsonRetry {
    plat::App            &app;
    net::Client          &client;
    slack::Auth           auth;
    std::string           method, form;
    slack::ApiDone        done;
    std::function<bool()> alive;
    int                   attempt = 0;
};

void jsonSend(const std::shared_ptr<JsonRetry> &st) {
    if (st->alive && !st->alive())
        return;
    slack::apiCall(
        st->client,
        st->auth,
        st->method,
        st->form,
        [st](const json::Document &doc, const std::string &err) {
            if (st->alive && !st->alive())
                return;
            if (err == "ratelimited" && st->attempt + 1 < kMaxAttempts) {
                const int ms = retryDelayMs(doc.root()["retry_after"].integer(), st->attempt++);
                st->app.addTimer(ms, false, [st] {
                    if (st->alive && !st->alive())
                        return;
                    jsonSend(st);
                });
                return;
            }
            st->done(doc, err);
        }
    );
}

// The same for an authenticated file GET, whose 429 is an HTTP status (no
// parsed document to read Retry-After from).
struct FileRetry {
    plat::App            &app;
    net::Client          &client;
    slack::Auth           auth;
    std::string           url;
    DownloadDone          done;
    std::function<bool()> alive;
    int                   attempt = 0;
};

void fileSend(const std::shared_ptr<FileRetry> &st) {
    if (st->alive && !st->alive())
        return;
    net::Request req;
    req.method = "GET";
    req.url    = st->url;
    slack::addAuthHeaders(req.headers, st->auth);
    st->client.send(std::move(req), [st](net::Response r) {
        if (st->alive && !st->alive())
            return;
        if (r.status == 429 && st->attempt + 1 < kMaxAttempts) {
            const int64_t secs = std::atoll(std::string(r.header("Retry-After")).c_str());
            const int     ms   = retryDelayMs(secs, st->attempt++);
            st->app.addTimer(ms, false, [st] {
                if (st->alive && !st->alive())
                    return;
                fileSend(st);
            });
            return;
        }
        std::string err = r.error;
        if (err.empty() && !r.ok())
            err = str::concat({"http ", str::number(r.status)});
        st->done(err.empty() ? std::move(r.body) : std::string(), err);
    });
}

} // namespace

void call(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    std::string_view      method,
    std::string           form,
    ApiDone               done,
    std::function<bool()> alive
) {
    auto st = std::make_shared<JsonRetry>(JsonRetry{
        app, client, auth, std::string(method), std::move(form), std::move(done), std::move(alive)
    });
    jsonSend(st);
}

void savedList(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    std::string           filter,
    int                   limit,
    std::string           cursor,
    ApiDone               done,
    std::function<bool()> alive
) {
    std::string form;
    slack::addParam(form, "filter", filter);
    slack::addParam(form, "limit", std::to_string(limit));
    if (!cursor.empty())
        slack::addParam(form, "cursor", cursor);
    slack::addParam(form, "include_tombstones", "true");
    call(app, client, auth, "saved.list", std::move(form), std::move(done), std::move(alive));
}

void savedUpdate(
    plat::App             &app,
    net::Client           &client,
    const slack::Auth     &auth,
    std::string            itemId,
    std::string            ts,
    std::string            mark,
    std::optional<int64_t> dateDue,
    ApiDone                done,
    std::function<bool()>  alive
) {
    std::string form;
    slack::addParam(form, "item_type", "message");
    slack::addParam(form, "item_id", itemId);
    slack::addParam(form, "ts", ts);
    if (!mark.empty())
        slack::addParam(form, "mark", mark);
    // A present 0 is sent too: Slack reads it as "clear the reminder".
    if (dateDue.has_value())
        slack::addParam(form, "date_due", std::to_string(*dateDue));
    call(app, client, auth, "saved.update", std::move(form), std::move(done), std::move(alive));
}

void savedClearCompleted(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    ApiDone               done,
    std::function<bool()> alive
) {
    call(app, client, auth, "saved.clearCompleted", {}, std::move(done), std::move(alive));
}

void usergroupsCreate(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    std::string           name,
    std::string           handle,
    std::string           description,
    std::string           channels,
    ApiDone               done,
    std::function<bool()> alive
) {
    std::string form;
    slack::addParam(form, "name", name);
    if (!handle.empty())
        slack::addParam(form, "handle", handle);
    if (!description.empty())
        slack::addParam(form, "description", description);
    if (!channels.empty())
        slack::addParam(form, "channels", channels);
    call(
        app, client, auth, "usergroups.create", std::move(form), std::move(done), std::move(alive)
    );
}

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
    std::function<bool()> alive
) {
    std::string form;
    slack::addParam(form, "usergroup", usergroup);
    if (!name.empty())
        slack::addParam(form, "name", name);
    if (!handle.empty())
        slack::addParam(form, "handle", handle);
    if (!description.empty())
        slack::addParam(form, "description", description);
    if (!channels.empty())
        slack::addParam(form, "channels", channels);
    call(
        app, client, auth, "usergroups.update", std::move(form), std::move(done), std::move(alive)
    );
}

void usergroupsUsersUpdate(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    std::string           usergroup,
    std::string           users,
    ApiDone               done,
    std::function<bool()> alive
) {
    std::string form;
    slack::addParam(form, "usergroup", usergroup);
    slack::addParam(form, "users", users);
    call(
        app,
        client,
        auth,
        "usergroups.users.update",
        std::move(form),
        std::move(done),
        std::move(alive)
    );
}

void usersPrefsGet(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    ApiDone               done,
    std::function<bool()> alive
) {
    call(app, client, auth, "users.prefs.get", {}, std::move(done), std::move(alive));
}

void clientCounts(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    ApiDone               done,
    std::function<bool()> alive
) {
    call(app, client, auth, "client.counts", {}, std::move(done), std::move(alive));
}

void filesInfo(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    std::string           fileId,
    ApiDone               done,
    std::function<bool()> alive
) {
    std::string form;
    slack::addParam(form, "file", fileId);
    call(app, client, auth, "files.info", std::move(form), std::move(done), std::move(alive));
}

void downloadFile(
    plat::App            &app,
    net::Client          &client,
    const slack::Auth    &auth,
    std::string           url,
    DownloadDone          done,
    std::function<bool()> alive
) {
    auto st = std::make_shared<FileRetry>(
        FileRetry{app, client, auth, std::move(url), std::move(done), std::move(alive)}
    );
    fileSend(st);
}

} // namespace mcp::slack_api

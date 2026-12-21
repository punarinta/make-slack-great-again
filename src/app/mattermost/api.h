// Mattermost: credentials, the REST v4 calls, sign-in.
//
// A workspace is one team on a server. Its record (auth::WorkspaceRecord):
// service "mattermost", id = the team id (26 random characters, unique across
// servers in practice), auth = {"server", "token", "user", "dms"}.
// Direct and group messages belong to no team in Mattermost; the account's
// first team on a server carries them (`dms`), so with two teams a DM shows
// and notifies once.
//
// Calls send `Authorization: Bearer <token>`: a session token from a
// password sign-in, or a personal access token. An HTTP 401 is reported as
// "invalid_auth" (what the accounts controller treats as signed out).
#pragma once

#include "app/auth/workspaces.h"
#include "base/json.h"
#include "net/net.h"

#include "prim/fn.h"
#include <string>
#include <string_view>
#include <vector>

namespace mattermost {

inline constexpr const char *kService = "mattermost";

struct Credentials {
    std::string server;      // "https://chat.example.com" (no trailing slash; may hold a path)
    std::string token;       // session or personal access token
    std::string userId;      // me
    std::string teamId;      // the record id
    std::string teamName;    // the record's displayName
    bool        dms = false; // this workspace lists the direct and group messages
};

auth::WorkspaceRecord toRecord(const Credentials &c);
Credentials           fromRecord(const auth::WorkspaceRecord &r);

// A server's direct and group messages list in one of its teams (`dms`):
// the others would only count and announce them again. Of `records`, the
// key of the team that lists them for `of`'s server and user ("": none;
// `of` itself when it does).
std::string dmTeam(const std::vector<auth::WorkspaceRecord> &records, const Credentials &of);
// The team that takes the DMs over when `leaving` (the one listing them)
// goes: the first other team of the same server and user ("": none, or
// `leaving` doesn't list them).
std::string dmHeir(const std::vector<auth::WorkspaceRecord> &records, const Credentials &leaving);

// What the user typed as the server's address, as a base URL: a scheme
// added when missing (https), a page's path cut off ("/team/channels/…",
// "/login"), no trailing slash. "" when it isn't an address.
std::string normalizeServer(std::string_view typed);

// "invalid_auth" for 401, the server's error id ("api.…") or "http_<status>"
// for another failure, the transport's error with no answer; "" on success.
std::string errorOf(const net::Response &r, const json::Document &doc);

// `doc` is the parsed answer; a callback that keeps it may move it out.
using JsonDone = prim::Fn<void(json::Document &doc, const std::string &error)>;

// One REST call: `path` under <server>/api/v4, an optional JSON body. The
// answer is parsed on the net worker; `done` on the UI thread (never after
// the client is gone).
net::RequestId call(
    net::Client       &client,
    const std::string &server,
    const std::string &token,
    std::string_view   method,
    std::string_view   path,
    std::string        body,
    JsonDone           done
);

// Signing in: the server checked (system/ping), then either a password
// sign-in (users/login; `mfa` only when the account asks for one) or the
// given token, then users/me and the account's teams. One record per team,
// the first carrying the direct messages. error: "mfa_required",
// "invalid_login", "no_server", "no_teams", or the server's own.
struct SignIn {
    std::string server, login, password, mfa, token;
};
void signIn(
    net::Client &client, SignIn in, prim::Fn<void(std::vector<Credentials>, std::string error)> done
);

} // namespace mattermost

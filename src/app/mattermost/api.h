// Mattermost: credentials, the REST v4 calls, sign-in.
//
// A workspace is one team on a server. Its record (auth::WorkspaceRecord):
// service "mattermost", id = the team id (26 random characters, unique across
// servers in practice), auth = {"server", "token", "user"}.
// Direct and group messages belong to no team in Mattermost: every team
// lists them, one announces them (session.h).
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
#include <unordered_set>
#include <utility>
#include <vector>

namespace mattermost {

inline constexpr const char *kService = "mattermost";

struct Credentials {
    std::string server;   // "https://chat.example.com" (no trailing slash; may hold a path)
    std::string token;    // session or personal access token
    std::string userId;   // me
    std::string teamId;   // the record id
    std::string teamName; // the record's displayName
};

auth::WorkspaceRecord toRecord(const Credentials &c);
// What the teams of one account on a server share their DMs under
// (Store::directScope): the server and the account.
std::string           directScope(const Credentials &c);
Credentials           fromRecord(const auth::WorkspaceRecord &r);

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

// Calls an owner keeps track of (a team's backend, the account's session):
// each one in flight is cancelled with it, so no answer comes after. A
// failure is logged; a refused token goes to onAuthLost before the answer.
class Calls {
public:
    Calls(net::Client &client, std::string server, std::string token)
        : _client(client), _server(std::move(server)), _token(std::move(token)) {}
    ~Calls() { cancelAll(); }
    Calls(const Calls &)            = delete;
    Calls &operator=(const Calls &) = delete;

    void run(std::string_view method, std::string path, std::string body, JsonDone done);
    void cancelAll();

    prim::Fn<void()> onAuthLost;

private:
    net::Client                       &_client;
    const std::string                  _server, _token;
    std::unordered_set<net::RequestId> _inflight;
};

// Signing in: the server checked (system/ping), then either a password
// sign-in (users/login; `mfa` only when the account asks for one) or the
// given token, then users/me and the account's teams. One record per team. error: "mfa_required",
// "invalid_login", "no_server", "no_teams", or the server's own.
struct SignIn {
    std::string server, login, password, mfa, token;
};
void signIn(
    net::Client &client, SignIn in, prim::Fn<void(std::vector<Credentials>, std::string error)> done
);

} // namespace mattermost

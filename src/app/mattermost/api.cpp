#include "app/mattermost/api.h"

#include "base/log.h"
#include "base/str.h"

#include <memory>
#include "prim/fn.h"

namespace mattermost {

auth::WorkspaceRecord toRecord(const Credentials &c) {
    json::Writer w;
    w.beginObject();
    w.key("server").value(c.server);
    w.key("token").value(c.token);
    w.key("user").value(c.userId);
    w.endObject();
    auth::WorkspaceRecord r;
    r.service     = kService;
    r.id          = c.teamId;
    r.displayName = c.teamName;
    r.auth        = w.take();
    return r;
}

std::string directScope(const Credentials &c) {
    return str::concat({"mattermost:", c.server, "|", c.userId});
}

Credentials fromRecord(const auth::WorkspaceRecord &r) {
    Credentials    c;
    json::Document doc;
    doc.parse(r.auth, nullptr);
    const json::Value o = doc.root();
    c.server            = std::string(o["server"].str());
    c.token             = std::string(o["token"].str());
    c.userId            = std::string(o["user"].str());
    c.teamId            = r.id;
    c.teamName          = r.displayName;
    return c;
}

std::string normalizeServer(std::string_view typed) {
    std::string s(str::trim(typed));
    if (s.empty())
        return {};
    if (s.find("://") == std::string::npos)
        s = "https://" + s;
    net::Url u;
    if (!u.parse(s) || u.host.empty() || (u.scheme != "http" && u.scheme != "https"))
        return {};
    std::string path = u.target;
    if (const size_t q = path.find_first_of("?#"); q != std::string::npos)
        path.resize(q);
    // A page of the web app pasted: its team / channel part goes.
    for (const char *cut : {"/channels/", "/messages/", "/pl/", "/threads", "/login", "/signup"})
        if (const size_t at = path.find(cut); at != std::string::npos) {
            path.resize(at);
            // "/<team>" before "/channels/…" is the team, not a subpath.
            if (std::string_view(cut) != "/login" && std::string_view(cut) != "/signup")
                if (const size_t slash = path.rfind('/'); slash != std::string::npos)
                    path.resize(slash);
            break;
        }
    while (!path.empty() && path.back() == '/')
        path.pop_back();
    return str::concat({u.scheme, "://", u.authority(), path});
}

std::string errorOf(const net::Response &r, const json::Document &doc) {
    if (r.status == 0)
        return r.error.empty() ? std::string("connect") : r.error;
    if (r.ok())
        return {};
    if (r.status == 401)
        return "invalid_auth";
    const std::string_view id = doc.root()["id"].str();
    return id.empty() ? "http_" + str::number(r.status) : std::string(id);
}

namespace {

// The answer parsed on the net worker (a channel list or a page of users
// is hundreds of KB of JSON); the UI thread gets the Document ready.
class Answer final : public net::Handler {
public:
    void finished(net::Response &r) override {
        if (!r.body.empty())
            doc.parse(std::move(r.body), nullptr);
        error  = errorOf(r, doc);
        parsed = true;
    }
    json::Document doc;
    std::string    error;
    bool           parsed = false; // false: cancelled (finished never ran)
};

} // namespace

net::RequestId call(
    net::Client       &client,
    const std::string &server,
    const std::string &token,
    std::string_view   method,
    std::string_view   path,
    std::string        body,
    JsonDone           done
) {
    net::Request req;
    req.method = std::string(method);
    req.url    = str::concat({server, "/api/v4", path});
    if (!token.empty())
        req.headers.push_back({"Authorization", "Bearer " + token});
    req.headers.push_back({"X-Requested-With", "XMLHttpRequest"});
    if (!body.empty() || method == "POST" || method == "PUT") {
        req.headers.push_back({"Content-Type", "application/json"});
        req.body = std::move(body);
    }
    auto answer = std::make_shared<Answer>();
    req.handler = answer;
    return client.send(std::move(req), [answer, done = std::move(done)](net::Response r) {
        if (!answer->parsed)
            answer->error = errorOf(r, answer->doc);
        if (done)
            done(answer->doc, answer->error);
    });
}

void Calls::run(std::string_view method, std::string path, std::string body, JsonDone done) {
    auto              slot = std::make_shared<net::RequestId>(0);
    const std::string m(method);
    *slot = call(
        _client,
        _server,
        _token,
        method,
        path,
        std::move(body),
        [this, slot, m, path, done = std::move(done)](json::Document &doc, const std::string &err) {
            _inflight.erase(*slot);
            if (err == "invalid_auth") {
                if (onAuthLost)
                    onAuthLost();
            } else if (!err.empty() && err != "cancelled")
                LOG_INFO("mattermost", "%s %s: %s", m.c_str(), path.c_str(), err.c_str());
            if (done)
                done(doc, err);
        }
    );
    _inflight.insert(*slot);
}

void Calls::cancelAll() {
    // A cancelled call's captures go with it, and may cancel more.
    for (net::RequestId id : std::exchange(_inflight, {}))
        _client.cancel(id);
}

namespace {

struct SignInRun {
    net::Client                                                *client = nullptr;
    SignIn                                                      in;
    std::string                                                 server, token, userId;
    prim::Fn<void(std::vector<Credentials>, std::string error)> done;
};
using RunPtr = std::shared_ptr<SignInRun>;

void finish(const RunPtr &run, std::vector<Credentials> creds, std::string error) {
    if (auto fn = std::move(run->done))
        fn(std::move(creds), std::move(error));
}

void loadTeams(const RunPtr &run) {
    call(
        *run->client,
        run->server,
        run->token,
        "GET",
        "/users/me/teams",
        {},
        [run](const json::Document &doc, const std::string &err) {
            if (!err.empty())
                return finish(run, {}, err);
            std::vector<Credentials> out;
            for (json::Value t : doc.root()) {
                if (t["delete_at"].integer() != 0)
                    continue;
                Credentials c;
                c.server   = run->server;
                c.token    = run->token;
                c.userId   = run->userId;
                c.teamId   = std::string(t["id"].str());
                c.teamName = std::string(t["display_name"].str());
                if (c.teamName.empty())
                    c.teamName = std::string(t["name"].str());
                if (!c.teamId.empty())
                    out.push_back(std::move(c));
            }
            if (out.empty())
                return finish(run, {}, "no_teams");
            finish(run, std::move(out), {});
        }
    );
}

void loadMe(const RunPtr &run) {
    call(
        *run->client,
        run->server,
        run->token,
        "GET",
        "/users/me",
        {},
        [run](const json::Document &doc, const std::string &err) {
            if (!err.empty())
                return finish(run, {}, err);
            run->userId = std::string(doc.root()["id"].str());
            if (run->userId.empty())
                return finish(run, {}, "invalid_auth");
            loadTeams(run);
        }
    );
}

void login(const RunPtr &run) {
    json::Writer w;
    w.beginObject();
    w.key("login_id").value(run->in.login);
    w.key("password").value(run->in.password);
    if (!run->in.mfa.empty())
        w.key("token").value(run->in.mfa);
    w.endObject();
    net::Request req;
    req.method = "POST";
    req.url    = run->server + "/api/v4/users/login";
    req.headers.push_back({"Content-Type", "application/json"});
    req.headers.push_back({"X-Requested-With", "XMLHttpRequest"});
    req.body = w.take();
    run->client->send(std::move(req), [run](net::Response r) {
        json::Document doc;
        if (!r.body.empty())
            doc.parse(std::string(r.body), nullptr);
        std::string err = errorOf(r, doc);
        if (!err.empty()) {
            const std::string_view id = doc.root()["id"].str();
            if (id.find("mfa") != std::string_view::npos)
                err = "mfa_required";
            else if (r.status == 401 || id.find("login") != std::string_view::npos)
                err = "invalid_login";
            return finish(run, {}, err);
        }
        run->token = std::string(r.header("Token"));
        if (run->token.empty())
            return finish(run, {}, "invalid_login");
        loadMe(run);
    });
}

} // namespace

void signIn(
    net::Client &client, SignIn in, prim::Fn<void(std::vector<Credentials>, std::string error)> done
) {
    auto run    = std::make_shared<SignInRun>();
    run->client = &client;
    run->server = normalizeServer(in.server);
    run->in     = std::move(in);
    run->done   = std::move(done);
    if (run->server.empty())
        return client.send({}, [run](net::Response) { finish(run, {}, "no_server"); }), void();
    call(
        client,
        run->server,
        {},
        "GET",
        "/system/ping",
        {},
        [run](const json::Document &doc, const std::string &err) {
            if (!err.empty() || doc.root()["status"].str() != "OK")
                return finish(run, {}, "no_server");
            if (!run->in.token.empty()) {
                run->token = std::string(str::trim(run->in.token));
                return loadMe(run);
            }
            login(run);
        }
    );
}

} // namespace mattermost

#include "app/mattermost/session.h"

#include "base/log.h"
#include "base/str.h"
#include "base/time.h"

#include <algorithm>
#include <utility>

namespace mattermost {

namespace {

constexpr int     kStatusPollMs   = 60000; // others' statuses (the web app's STATUS_INTERVAL)
constexpr int     kMaxReconnectMs = 60000;
constexpr int     kAliveMs        = 30000; // checkAlive's round (the web app's ping interval)
constexpr int64_t kActivityGapUs  = 60'000'000;
constexpr int64_t kHeldUs         = 60'000'000; // a connection that held this long was fine

} // namespace

Session::Session(plat::App &app, net::Client &client, const Credentials &account)
    : _app(app), _server(account.server), _token(account.token), _userId(account.userId),
      _calls(client, account.server, account.token) {
    _calls.onAuthLost = [this] { // the teams' token too: each signs out
        each([](Sink &s) {
            if (s.authLost)
                s.authLost();
        });
    };
}

Session::~Session() {
    *_alive = false;
    _calls.cancelAll();
    for (plat::TimerId t : {_wsTimer, _statusTimer, _aliveTimer})
        if (t)
            _app.cancelTimer(t);
    _ws.reset();
}

std::shared_ptr<Session> Session::forAccount(
    std::vector<std::weak_ptr<Session>> &pool,
    plat::App                           &app,
    net::Client                         &client,
    const Credentials                   &c
) {
    std::erase_if(pool, [](const std::weak_ptr<Session> &w) { return w.expired(); });
    for (const auto &w : pool)
        if (auto s = w.lock();
            s && s->_server == c.server && s->_userId == c.userId && s->_token == c.token)
            return s;
    auto s = std::make_shared<Session>(app, client, c);
    pool.push_back(s);
    return s;
}

Session::Entry *Session::entry(SinkId id) {
    for (const auto &e : _sinks)
        if (e->id == id && !e->gone)
            return e.get();
    return nullptr;
}

template <class F>
void Session::each(F f) {
    ++_dispatching;
    for (size_t i = 0, n = _sinks.size(); i < n; ++i) // not those added meanwhile
        if (Entry *e = _sinks[i].get(); !e->gone)
            f(e->sink);
    if (--_dispatching == 0)
        std::erase_if(_sinks, [](const auto &e) { return e->gone; });
}

Session::SinkId Session::add(Sink sink) {
    const SinkId id = _nextId++;
    _sinks.push_back(std::make_unique<Entry>(Entry{id, std::move(sink)}));
    if (!_announcer)
        setAnnouncer(id);
    else if (Entry *e = entry(id); e && e->sink.announcer)
        e->sink.announcer(false);
    return id;
}

void Session::remove(SinkId id) {
    Entry *e = entry(id);
    if (!e)
        return;
    e->gone = true;
    if (!_dispatching)
        std::erase_if(_sinks, [](const auto &x) { return x->gone; });
    if (_announcer == id) {
        _announcer = 0;
        for (const auto &x : _sinks)
            if (!x->gone) {
                setAnnouncer(x->id);
                break;
            }
    }
    armPoll();
}

void Session::claim(SinkId id) {
    if (id != _announcer && entry(id))
        setAnnouncer(id);
}

void Session::setAnnouncer(SinkId id) {
    const SinkId old = std::exchange(_announcer, id);
    if (Entry *e = entry(old); e && e->sink.announcer)
        e->sink.announcer(false);
    if (Entry *e = entry(id); e && e->sink.announcer)
        e->sink.announcer(true);
}

// ── The socket ──────────────────────────────────────────────────────────────
void Session::start() {
    _statusAt = base::nowMicros(); // the team that connected asks for its statuses itself
    if (!std::exchange(_started, true)) {
        loadMine();
        openSocket();
        _aliveTimer = _app.addTimer(kAliveMs, true, [this] { checkAlive(); });
    }
    armPoll();
}

void Session::reconnect() {
    if (!_started || _dead)
        return;
    LOG_INFO("mattermost", "reconnecting now");
    _backoff       = 1000;
    const bool was = std::exchange(_ready, false);
    openSocket();
    if (was)
        each([](Sink &s) {
            if (s.down)
                s.down();
        });
}

void Session::networkChanged(bool online) {
    if (!online)
        return;
    if (!_ready)
        return reconnect();
    // Not a round of its own: these come in bursts. The next one hears.
    _heard = false;
    send("ping", [](json::Writer &) {});
}

void Session::checkAlive() {
    if (!_ready)
        return; // its close, or the next try, sees to it
    if (!std::exchange(_heard, false)) {
        LOG_WARN("mattermost", "the socket went silent");
        reconnect();
        return;
    }
    send("ping", [](json::Writer &) {});
}

void Session::tokenDead() {
    _dead = true;
    if (_wsTimer)
        _app.cancelTimer(_wsTimer), _wsTimer = 0;
    armPoll();
}

void Session::openSocket() {
    if (_wsTimer)
        _app.cancelTimer(_wsTimer), _wsTimer = 0;
    const uint32_t socket = ++_socket;
    _ws                   = std::make_unique<net::WebSocket>(_app);
    std::string url       = _server + "/api/v4/websocket";
    if (str::startsWith(url, "https://"))
        url = "wss://" + url.substr(8);
    else if (str::startsWith(url, "http://"))
        url = "ws://" + url.substr(7);
    // Signed in by the upgrade's Authorization header: the server says
    // "hello" then (an authentication_challenge would go unanswered).
    _ws->onText   = [this](std::string text) { frame(std::move(text)); };
    _ws->onClosed = [this, socket](int code, std::string reason) {
        LOG_INFO("mattermost", "socket closed (%d %s)", code, reason.c_str());
        if (_ready && base::nowMicros() - _readyAt > kHeldUs)
            _backoff = 1000;
        _ready = false;
        // Not from inside the socket's own callback. Meanwhile each team
        // polls its counts and open chat.
        _app.post([this, socket, a = std::weak_ptr<bool>(_alive)] {
            if (a.expired() || _dead || socket != _socket) // replaced already
                return;
            _ws.reset();
            each([](Sink &s) {
                if (s.down)
                    s.down();
            });
            _wsTimer = _app.addTimer(_backoff, false, [this] {
                _wsTimer = 0;
                openSocket();
            });
            _backoff = std::min(_backoff * 2, kMaxReconnectMs);
        });
    };
    std::vector<net::Header> h;
    h.push_back({"Authorization", "Bearer " + _token});
    _ws->open(std::move(url), std::move(h));
}

void Session::frameForTest(std::string text) {
    ++_socket;
    _ws.reset();
    if (_wsTimer)
        _app.cancelTimer(_wsTimer), _wsTimer = 0;
    frame(std::move(text));
}

void Session::frame(std::string text) {
    _heard = true;
    json::Document doc;
    if (!doc.parse(std::move(text), nullptr))
        return;
    const json::Value root = doc.root();
    if (root.has("seq_reply")) // answers to my own actions (typing, a ping)
        return;
    const std::string_view ev = root["event"].str();
    if (ev == "hello") {
        if (!_ready) {
            const bool again = _ever;
            _ready = _ever = true;
            _readyAt       = base::nowMicros();
            if (again) // the gap may have hidden a change of my status
                loadMine();
            each([again](Sink &s) {
                if (s.ready)
                    s.ready(again);
            });
        }
        return;
    }
    if (ev == "status_change" && root["data"]["user_id"].str() == _userId)
        noteMine(root["data"]["status"].str());
    each([&root](Sink &s) {
        if (s.event)
            s.event(root);
    });
}

void Session::send(std::string_view action, prim::Fn<void(json::Writer &)> data) {
    if (!_ready || !_ws)
        return;
    json::Writer w;
    w.beginObject();
    w.key("seq").value(int64_t(_seq++));
    w.key("action").value(action);
    w.key("data").beginObject();
    data(w);
    w.endObject();
    w.endObject();
    _ws->sendText(w.str());
}

// ── Statuses ────────────────────────────────────────────────────────────────
void Session::setStatusesOn(bool on) {
    if (on != std::exchange(_statusesOn, on))
        armPoll();
}

bool Session::visible() const {
    return std::any_of(_sinks.begin(), _sinks.end(), [](const auto &e) {
        return !e->gone && e->visible;
    });
}

void Session::setVisible(SinkId id, bool visible) {
    Entry *e = entry(id);
    if (!e || e->visible == visible)
        return;
    e->visible = visible;
    // Statuses: none while hidden; shown again after a while, fresh at once.
    if (visible && base::nowMicros() - _statusAt >= int64_t(kStatusPollMs) * 1000)
        pollStatuses();
    armPoll();
}

void Session::armPoll() {
    if (_statusTimer)
        _app.cancelTimer(_statusTimer), _statusTimer = 0;
    if (_started && !_dead && _statusesOn && visible())
        _statusTimer = _app.addTimer(kStatusPollMs, true, [this] { pollStatuses(); });
}

void Session::pollStatuses() {
    if (_dead || !_statusesOn)
        return;
    _statusAt = base::nowMicros();
    std::vector<std::string> ids;
    each([&ids](Sink &s) {
        if (s.shown)
            s.shown(ids);
    });
    // Unique, in the teams' order (a DM peer is every team's). The views
    // point into `ids`, which stays as it is.
    std::unordered_set<std::string_view> seen;
    std::vector<std::string>             unique;
    for (const std::string &id : ids)
        if (seen.insert(id).second)
            unique.push_back(id);
    fetchStatuses(unique);
}

void Session::fetchStatuses(const std::vector<std::string> &ids, size_t batch) {
    for (size_t i = 0; i < ids.size(); i += batch) {
        json::Writer w;
        w.beginArray();
        for (size_t j = i, n = std::min(ids.size(), i + batch); j < n; ++j)
            w.value(ids[j]);
        w.endArray();
        _calls.run(
            "POST",
            "/users/status/ids",
            w.take(),
            [this](const json::Document &doc, const std::string &err) {
                if (!err.empty())
                    return;
                const json::Value list = doc.root();
                for (json::Value s : list) // the poll may see mine before the socket does
                    if (s["user_id"].str() == _userId)
                        noteMine(s["status"].str());
                each([&list](Sink &s) {
                    if (s.statuses)
                        s.statuses(list);
                });
            }
        );
    }
}

// ── Me ──────────────────────────────────────────────────────────────────────
void Session::mineChanged() {
    each([](Sink &s) {
        if (s.mineChanged)
            s.mineChanged();
    });
}

void Session::loadMine() {
    _calls.run(
        "GET", "/users/me/status", {}, [this](const json::Document &doc, const std::string &err) {
            if (!err.empty())
                return;
            _mine = {std::string(doc.root()["status"].str()), doc.root()["manual"].boolean(), true};
            mineChanged();
        }
    );
}

void Session::noteMine(std::string_view status) {
    if (status == _mine.status)
        return;
    _mine.status = std::string(status);
    mineChanged();
    if (_mine.known) // set by hand or not: users/me/status says (unknown yet: on its way)
        loadMine();
}

void Session::setMine(std::string status, bool manual) {
    _mine = {std::move(status), manual, true};
    mineChanged();
    loadMine();
}

void Session::noteActivity() {
    const int64_t now = base::nowMicros();
    if (!_ready || now - _activitySent < kActivityGapUs)
        return;
    _activitySent = now;
    send("user_update_active_status", [](json::Writer &w) {
        w.key("user_is_active").value(true);
        w.key("manual").value(false);
    });
}

} // namespace mattermost

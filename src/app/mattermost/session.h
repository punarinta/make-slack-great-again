// One Mattermost account on one server, shared by the workspaces of its
// teams (each a Backend with its own Store).
//
// Mattermost keeps one WebSocket per user, not per team, and direct and
// group messages belong to no team. Its own apps keep one connection to a
// server and show the same DMs in every team; msga does the same:
//   - one WebSocket: every frame goes to every team, which takes what is
//     its own (its channels, and the DMs, which every team lists). A
//     connection can die without a word (the computer slept, the network
//     changed), so it is asked every half minute, as Mattermost's apps do;
//   - one status poll: others' statuses every minute while the window
//     shows, for what any team shows (one users/status/ids per 200), the
//     answer to every team;
//   - my own status (users/me/status, and the activity that keeps an
//     automatic one online);
//   - which team announces the DMs: the one shown last. Every team lists
//     and marks them; only that one notifies and counts them toward the app
//     badge, so a DM alerts and counts once (Store::directElsewhere).
#pragma once

#include "app/mattermost/api.h"
#include "app/mattermost/status_poll.h"
#include "base/json.h"
#include "net/net.h"
#include "plat/plat.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>
#include "prim/fn.h"

namespace mattermost {

class Session {
public:
    Session(plat::App &app, net::Client &client, const Credentials &account);
    ~Session(); // closes; no sink callback runs afterwards
    Session(const Session &)            = delete;
    Session &operator=(const Session &) = delete;

    // The live session in `pool` of `c`'s server and account (its token),
    // or a new one, put there. Expired entries are dropped.
    static std::shared_ptr<Session> forAccount(
        std::vector<std::weak_ptr<Session>> &pool,
        plat::App                           &app,
        net::Client                         &client,
        const Credentials                   &c
    );

    // A team's side. Everything runs on the UI thread; a sink may remove
    // itself or another from inside a callback.
    struct Sink {
        prim::Fn<void(const json::Value &frame)> event; // a socket frame (not "hello")
        prim::Fn<void(bool again)>               ready; // signed in; `again`: after a gap (resync)
        prim::Fn<void()>                         down;  // the socket closed (poll meanwhile)
        // The ids of the users whose status the team shows now (appended).
        prim::Fn<void(std::vector<std::string> &ids)> shown;
        prim::Fn<void(const json::Value &statuses)>   statuses;    // a users/status/ids answer
        prim::Fn<void()>                              mineChanged; // my own status
        prim::Fn<void(bool announces)>                announcer;   // its DM role changed
        prim::Fn<void()>                              authLost;    // the token was refused
    };
    using SinkId = uint32_t;
    // The first team announces the DMs until another is shown.
    SinkId add(Sink sink);
    void   remove(SinkId id);

    // ── The socket ──────────────────────────────────────────────────────────
    void start(); // idempotent: the first call opens it
    bool live() const { return _ready; }
    // A message to the server ({"seq", "action", "data"}); dropped while
    // the socket is down. `data` writes the data object's members.
    void send(std::string_view action, prim::Fn<void(json::Writer &)> data);
    // A new connection now, whatever this one looks like (woken from sleep).
    void reconnect();
    // The network came back: up again now, not after the backoff; a
    // connection that seems up is asked at once.
    void networkChanged(bool online);
    // One round of asking whether it is still there: silent since the last
    // round, it is replaced.
    void checkAlive();
    // The token was refused: no more reconnecting.
    void tokenDead();

    // ── Statuses ────────────────────────────────────────────────────────────
    void setStatusesOn(bool on); // the server's EnableUserStatuses
    // Whether the team's window shows. The poll runs while one does; shown
    // again after a minute or more, it runs at once.
    void setVisible(SinkId id, bool visible);
    // users/status/ids for `ids`, `batch` to a request; every team hears.
    void fetchStatuses(const std::vector<std::string> &ids, size_t batch = kStatusBatch);
    void pollStatuses(); // one round of the poll now

    // ── Me ──────────────────────────────────────────────────────────────────
    // "online", "away", "offline" or "dnd", and whether I set it by hand
    // (an automatic one follows activity). known: loaded once.
    struct Mine {
        std::string status;
        bool        manual = false, known = false;
    };
    const Mine &mine() const { return _mine; }
    void        loadMine();
    // Set here (setPresence): shown at once, then the server's settles it.
    void        setMine(std::string status, bool manual);
    // Real input in the app: Mattermost keeps an automatic status online
    // while a client says so (at most once a minute).
    void        noteActivity();

    // ── DMs ─────────────────────────────────────────────────────────────────
    void claim(SinkId id); // the team was shown: it announces the DMs now
    bool announces(SinkId id) const { return id == _announcer; }

    // As if the socket brought it (instead of it: tests have no server for one).
    void frameForTest(std::string text);

private:
    struct Entry {
        SinkId id;
        Sink   sink;
        bool   visible = true, gone = false; // gone: removed while dispatching
    };
    Entry *entry(SinkId id);
    // Each live sink's callback, by id (one removed meanwhile is skipped).
    template <class F>
    void each(F f);
    void openSocket();
    void frame(std::string text);
    void armPoll();
    bool visible() const;
    void setAnnouncer(SinkId id);
    // My status as the server tells it (status_change, users/status/ids).
    void noteMine(std::string_view status);
    void mineChanged(); // tells every team

    plat::App                          &_app;
    const std::string                   _server, _token, _userId;
    std::shared_ptr<bool>               _alive = std::make_shared<bool>(true);
    Calls                               _calls;
    // Owned one by one: a sink added or removed while another's callback
    // runs leaves that one where it is (removal waits for the dispatch).
    std::vector<std::unique_ptr<Entry>> _sinks;
    int                                 _dispatching = 0;
    SinkId                              _nextId = 1, _announcer = 0;

    std::unique_ptr<net::WebSocket> _ws;
    bool                            _started = false, _ready = false, _ever = false, _dead = false;
    int64_t                         _readyAt = 0; // µs; a connection that held resets the backoff
    bool                            _heard   = false; // a frame since the last checkAlive
    uint32_t                        _socket  = 0;     // counts them: a late word of an old one
    int                             _seq = 1, _backoff = 1000;
    plat::TimerId                   _wsTimer = 0, _statusTimer = 0, _aliveTimer = 0;

    bool    _statusesOn = true;
    int64_t _statusAt   = 0; // µs: the last poll

    Mine    _mine;
    int64_t _activitySent = 0; // µs
};

} // namespace mattermost

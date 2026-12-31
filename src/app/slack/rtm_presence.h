// The presence link: an RTM WebSocket on a session
// (xoxc) workspace's own token, held only so Slack counts this app as a
// connected client. Slack reports a user active only while one of its
// clients holds a connection (users.getPresence's `online`); the public
// users.setPresence can force "away" but never "active", so a Web-API-only
// client is away to everyone unless the official app happens to run.
//
// rtm.connect works for a session token (not a granular OAuth one), and the
// wss URL it returns carries no auth: the handshake MUST send the `d` cookie,
// or Slack answers {"type":"error",…invalid_auth} and drops the socket ~5 s
// later. Frames on the socket (every conversation's events) are not applied —
// delivery stays with the polling, which a message frame only brings
// forward (onMessage); hello, pong, error and presence_change are read
// for themselves.
//
// Presence of people users.getPresence won't answer for (Slack Connect: it
// says user_not_found) comes only over a socket: `presence_sub` with the full
// set of ids (as the web client sends it; re-sent after every hello) makes
// Slack stream their presence_change.
// Slack pongs RTM pings (unlike Socket Mode), so two missed pongs are a real
// liveness signal (it also catches a laptop-sleep gap). Input is forwarded
// as `tickle` frames, the official client's way of resetting auto-away.
//
// The socket is also the only way a form reaches a client: a workflow started
// with workflows.triggers.trip (or an app) opens its modal as a
// `view_opened` frame, nowhere else. A start holds the link (hold/release)
// for as long as it waits — up whatever the mode, even Native or idle —
// and onWorkflow hears the frame (and how the run goes on).
#pragma once

#include "app/model/backend.h"
#include "app/slack/web_api.h"

#include <cstdint>
#include "prim/fn.h"
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace plat {
class App;
}

namespace slack {

class RtmPresence {
public:
    using Mode    = model::Backend::PresenceMode;
    using Link    = model::Backend::PresenceLink;
    // `connect` performs rtm.connect with the workspace's token, cookie and
    // host (the backend's api()); `cookie` rides the WebSocket handshake.
    using Connect = prim::Fn<void(std::string form, ApiDone done)>;
    RtmPresence(plat::App &app, Connect connect, std::string cookie);
    ~RtmPresence(); // closes; onStateChanged never runs afterwards
    RtmPresence(const RtmPresence &)            = delete;
    RtmPresence &operator=(const RtmPresence &) = delete;

    // Native drops the link; either holding mode establishes it (WhileUsing
    // counts the change itself as activity). Idempotent.
    void setMode(Mode mode);
    Mode mode() const { return _mode; }
    Link state() const { return _state; }
    // Real input: WhileUsing re-arms the idle clock and brings an idle link
    // back; both holding modes send a (throttled) tickle.
    void noteActivity();
    // Who to stream presence_change for (user ids; the whole set, replacing
    // the last). Sent at once while active, and again after each reconnect.
    void setPresenceSubs(std::vector<std::string> ids);

    // Holds the link up while any hold is out, whatever the mode (Native,
    // an idle WhileUsing); releasing the last one goes back to what the mode
    // says. No tickles while only a hold keeps it.
    void hold();
    void release();
    int  holds() const { return _holds; }
    // done(true) once the link is up (hello came), now if it is; false when
    // it can't be (unavailable, nothing holds it) or not within timeoutMs.
    // Never after the destructor.
    void whenActive(int timeoutMs, prim::Fn<void(bool up)> done);

    prim::Fn<void(Link)>                             onStateChanged;
    // A presence_change for a subscribed user (or any Slack volunteers).
    prim::Fn<void(const std::string &, bool active)> onPresence;
    // A view_opened frame (a form a workflow or app opened) or a
    // workflow_execution_outcome_changed one (how a run stands), whole.
    prim::Fn<void(const json::Value &frame)>         onWorkflow;
    // A user_change or user_status_changed frame, whole: a profile or
    // status edited anywhere (the only push a session workspace gets for it).
    prim::Fn<void(const json::Value &frame)>         onUser;
    // My preferences changed on some client (pref_change): this one's name.
    prim::Fn<void(std::string_view name)>            onPref;
    // A message event arrived on this channel id: not applied here — the
    // backend polls the conversation at once instead of waiting for the
    // next tick (delivery stays with the polling).
    prim::Fn<void(std::string_view channel)>         onMessage;

    // ── Test seams ──────────────────────────────────────────────────────────
    struct Timing {
        int pingMs         = 30'000;      // json ping cadence (Slack pongs each)
        int tickleGapMs    = 60'000;      // min spacing of activity tickles
        int alwaysTickleMs = 5 * 60'000;  // WhileRunning: unconditional tickles
        int idleMs         = 30 * 60'000; // WhileUsing: no input this long drops it
        int reconnectMinMs = 2'000, reconnectMaxMs = 60'000;
        int stableMs = 30'000; // a connection this long resets the backoff
    };
    void setTimingForTest(const Timing &t) { _t = t; }
    bool connected() const;

private:
    bool holding() const { return _mode != Mode::Native || _holds > 0; }
    void settleWaiters(bool up);
    void ensureHolding();
    void openAndConnect();
    void connectWs(const std::string &url);
    void teardown(); // the socket, the handshake, the link timers; state untouched
    void scheduleReconnect();
    void onOpen();
    void onClosed(int code, const std::string &reason);
    void onText(const std::string &text);
    void sendPing();
    void sendTickle(bool force);
    void sendPresenceSub();
    void onPresenceChange(const json::Value &frame);
    void onIdle();
    void setState(Link s);
    void stopTimer(uint64_t &id);

    plat::App                      &_app;
    Connect                         _connect;
    std::string                     _cookie;
    std::vector<std::string>        _subs; // sorted, unique
    Timing                          _t;
    Mode                            _mode  = Mode::Native;
    Link                            _state = Link::Off;
    std::unique_ptr<net::WebSocket> _ws;
    // One rtm.connect or socket open at a time (rtm.connect is Tier 1).
    bool                            _connecting     = false;
    // rtm.connect refused the token outright: given up until the mode changes.
    bool                            _unavailable    = false;
    int                             _generation     = 0; // bumps per teardown
    int                             _reconnectMs    = 0;
    int64_t                         _connectedSince = 0; // monotonic ms; 0 = down
    int                             _pingId = 0, _awaitingPongs = 0;
    int64_t                         _lastTickle = 0;
    uint64_t                        _pingTimer = 0, _tickleTimer = 0, _idleTimer = 0;
    uint64_t                        _reconnectTimer = 0;
    int                             _holds          = 0;
    struct Waiter {
        uint64_t             key = 0, timer = 0; // key: its timer finds it by
        prim::Fn<void(bool)> done;
    };
    std::vector<Waiter>   _waiters; // whenActive's
    uint64_t              _nextWaiter = 0;
    std::shared_ptr<bool> _alive;
};

} // namespace slack

#include "screens/shell/accounts.h"

#include "app/cache/workspace_cache.h"
#include "app/identity.h"
#include "app/model/jobs.h"
#include "app/claude/backend.h"
#include "app/claude/cli.h"
#include "app/claude/common.h"
#include "app/claude/links.h"
#include "app/claude/roles.h"
#include "app/slack/oauth.h"
#include "app/slack/session.h"
#include "app/slack/slack_backend.h"
#include "app/slack/socket_mode.h"
#include "app/slack/web_api.h"
#ifdef MSGA_MULTIBACKEND
#include "app/mattermost/backend.h"
#include "app/mattermost/session.h"
#endif
#include "base/crypto.h"
#include "base/file.h"
#include "base/log.h"
#include "base/i18n.h"
#include "base/str.h"
#include "net/net.h"
#include "screens/common/message_text.h"
#include "screens/common/remote_images.h"
#include "screens/shell/settings.h"
#include "screens/shell/shell.h"
#include "screens/shell/shell_dialogs.h"
#include "screens/shell/signin_dialogs.h"
#include "screens/shell/slack_deep_link.h"
#include "screens/shell/windows_model.h"
#include "ui/controls.h"

#include <algorithm>
#include <cstdlib>
#include <utility>
#include "prim/fn.h"

namespace shell {

using i18n::tr;

namespace {

constexpr int kRetryMs   = 15000; // offline at start: try again
// The background workspaces start one at a time after the open one, spaced
// wide enough that each one's first sync (users, conversations, unreads) is
// not a burst on top of the others'.
constexpr int kStaggerMs = 1500;

enum : int { kAddSlack = 1, kAddClaudeCode, kAddMattermost };

// The services this build runs (a Standard build keeps the records of a
// Multibackend one's other services, but can't open them).
bool knownService(const std::string &service) {
    if (service == slack::kService || service == claude::kService)
        return true;
#ifdef MSGA_MULTIBACKEND
    if (service == mattermost::kService)
        return true;
#endif
    return false;
}

// The server's workspace icon, downloaded once: named by its URL, so a new
// icon is a new file (and never a stale decoded copy).
std::string iconCachePath(plat::App &app, const std::string &url) {
    const std::string dir = identity::cacheDir(app);
    if (dir.empty() || url.empty())
        return {};
    const auto digest = crypto::sha256(url);
    return file::join(
        dir,
        str::concat({"workspace-icons/", crypto::hex(crypto::bytes(digest)).substr(0, 24), ".img"})
    );
}

// A signed-out workspace: its Store and cached messages, no requests.
class CachedWorkspaceBackend final : public model::NullBackend {
public:
    CachedWorkspaceBackend(plat::App &app, model::Store &store, const std::string &key)
        : NullBackend(store), _cache(app, store, cache::WorkspaceCache::dirFor(app, key)) {}

    // Nothing tells who is online now, and a status can't be set.
    Capabilities capabilities() const override {
        Capabilities c;
        c.presence = c.selfStatus = false;
        return c;
    }

    void setActiveConversation(model::ConvRef conv, model::Ts) override {
        _cache.loadMessages(conv);
    }

    void loadHistory(model::ConvRef conv, model::Ts, Done done) override {
        _store.updateConversation(conv, [](model::Conversation &c) { c.hasMoreBefore = false; });
        if (done)
            done(true, {});
    }

    void loadThread(model::ConvRef, model::Ts, Done done) override {
        if (done)
            done(true, {});
    }

private:
    cache::WorkspaceCache _cache;
};

} // namespace

struct Accounts::Running {
    uint64_t                        serial = 0;
    std::string                     key;
    model::Store                    store; // before backend: it outlives it
    std::unique_ptr<model::Backend> backend;
    slack::SlackBackend            *slack          = nullptr; // backend, a Slack workspace
    claude::Backend                *claude         = nullptr; // backend, a Claude Code workspace
    plat::TimerId                   retryTimer     = 0;
    net::RequestId                  iconReq        = 0;
    model::ConvRef                  lastOpen       = model::kNoConv; // shown when it was left
    bool                            live           = false;          // connected once
    bool                            connectionLost = false;
    bool                            needsSignIn    = false; // signed out: the cache only
#ifdef MSGA_MULTIBACKEND
    mattermost::Backend *mattermost = nullptr; // backend, a Mattermost team
#endif
};

Accounts::Accounts(
    screens::Context &ctx,
    Shell            &shell,
    ui::Window       &win,
    Settings         &settings,
    prim::Fn<void()>  saveSettings,
    model::Backend   &none,
    net::Client      &client,
    std::string       storePath
)
    : _ctx(ctx), _shell(shell), _win(win), _settings(settings),
      _saveSettings(std::move(saveSettings)), _client(client), _store(std::move(storePath)),
      _none(none), _blank(ctx.store()) {
    _views.push_back({0, &shell, &ctx, &win});
    loadHomes();
    imageAuth();
    // The links live in the Claude Code workspace's files (links.json) and
    // fetch the askers' files into its cache.
    plat::App        &pa    = ctx.app.platform();
    const std::string data  = identity::dataDir(pa);
    const std::string cache = identity::cacheDir(pa);
    _links                  = std::make_unique<claude::Links>(
        pa,
        data.empty() ? std::string() : file::join(data, "claude-code/links.json"),
        cache.empty() ? std::string() : file::join(cache, "claude-code")
    );
    _links->plainText = [](const model::Store &st, std::string_view text) {
        return screens::plainText(st, text, true);
    };
    _shell.setAgentLinks(_links.get());
}

template <class T>
void Accounts::releaseLater(std::unique_ptr<T> &p) {
    if (!p)
        return;
    _dying->push_back(std::shared_ptr<T>(std::move(p)));
    _ctx.app.platform().post([weak = std::weak_ptr(_dying)] {
        if (const auto dying = weak.lock())
            std::exchange(*dying, {}).clear(); // moved out first: one's end may add another
    });
}

Accounts::~Accounts() {
    if (_signinPrompt)
        _win.closePopup(_signinPrompt);
    plat::App &pa = _ctx.app.platform();
    // The screens let go first (their observers move to the blank Store):
    // as on every switch, nothing may point into the old Store when the slot
    // wakes them, or the open chat rebuilds from refs the blank one lacks.
    if (_ctx.remote)
        _ctx.remote->setAuth({}); // it captured a backend
    for (View &v : _views) {
        if (v.active)
            v.shell->leaveWorkspace(); // drafts stashed, the open chat and thread closed
        v.ctx->backend.setTarget(_none);
        v.ctx->store.setTarget(_blank);
        v.active = nullptr;
    }
    _shell.setAgentLinks(nullptr);
    for (const auto &r : _running)
        shutdown(*r, true);  // quitting: what changed in the last second too
    model::stopBackground(); // the work still under way reports to nobody
    if (_staggerTimer)
        pa.cancelTimer(_staggerTimer);
    if (_migration && _migration->req)
        _client.cancel(_migration->req);
    _running.clear();
    std::exchange(*_dying, {}).clear();
    _links.reset();
}

void Accounts::start() {
    // The other windows first (made empty), then the main one's workspace.
    for (uint32_t id : windowsInUse(_homes))
        if (!openWindow(id)) // can't: back in the main window
            std::erase_if(_homes, [id](const auto &h) { return h.second == id; });
    std::string first = _store.active();
    if (!first.empty() && home(first).id != 0)
        first = firstIn(mainView());
    if (first.empty())
        showSignedOut(mainView());
    else
        activate(first);
    for (View &v : _views)
        if (v.id != 0)
            if (const std::string k = firstIn(v); !k.empty())
                activate(k);
    // The rest still connect — badges and notifications must not
    // depend on clicking each one — one at a time after the open ones.
    for (const auth::WorkspaceRecord &r : _store.all())
        if (!find(r.key()))
            _pending.push_back(r.key());
    startNext();
}

// ── Multi-window (EXPERIMENTAL POC) ─────────────────────────────────────────

Accounts::View *Accounts::viewById(uint32_t id) {
    for (View &v : _views)
        if (v.id == id)
            return &v;
    return nullptr;
}

Accounts::View &Accounts::home(const std::string &key) {
    const auto it = _homes.find(key);
    View      *v  = it == _homes.end() ? nullptr : viewById(it->second);
    return v ? *v : mainView();
}

Accounts::View *Accounts::showing(const Running *r) {
    for (View &v : _views)
        if (r && v.active == r)
            return &v;
    return nullptr;
}

std::string Accounts::firstIn(const View &v, const std::string &except) const {
    return firstInWindow(
        _store.all(),
        _homes,
        v.id,
        [](const auth::WorkspaceRecord &r) { return knownService(r.service); },
        except
    );
}

std::string Accounts::namesIn(const View &v) const {
    return namesInWindow(_store.all(), _homes, v.id);
}

void Accounts::loadHomes() {
    _homes = parseWindowHomes(_settings.windowWorkspaces, [this](const std::string &key) {
        return _store.find(key) != nullptr;
    });
}

void Accounts::saveHomes() {
    _settings.windowWorkspaces = formatWindowHomes(_homes);
    if (_saveSettings)
        _saveSettings();
}

Accounts::View *Accounts::openWindow(uint32_t id) {
    if (!makeWindow)
        return nullptr;
    const Window w = makeWindow(id);
    if (!w.shell || !w.ctx || !w.win)
        return nullptr;
    _views.push_back({id, w.shell, w.ctx, w.win});
    // Its workspaces' attention (the rail dots) and unsent messages.
    for (const auto &r : _running)
        if (home(r->key).id == id)
            w.shell->attachWorkspace(r->key, r->store, *r->backend);
    return &_views.back();
}

void Accounts::dropView(uint32_t id) {
    View *v = viewById(id);
    if (!v || id == 0)
        return;
    leaveView(*v);
    for (const auto &r : _running)
        v->shell->detachWorkspace(r->key);
    std::erase_if(_views, [id](const View &x) { return x.id == id; });
    // Often from inside its own window's callback: freed once that returns
    // (not at all once Accounts is gone: main frees what is left).
    if (destroyWindow)
        _ctx.app.platform().post([this, id, alive = std::weak_ptr<char>(_life)] {
            if (!alive.expired())
                destroyWindow(id);
        });
}

void Accounts::moveWorkspace(const std::string &key, int window) {
    if (!_store.find(key))
        return;
    View          &from     = home(key);
    const uint32_t fromId   = from.id;
    const bool     wasShown = from.activeKey == key;
    uint32_t       to       = window > 0 ? uint32_t(window) : 0;
    if (window > 0 && !viewById(to))
        return; // closed meanwhile
    if (to == fromId && window >= 0)
        return;
    if (window < 0) {
        std::vector<uint32_t> open;
        for (const View &v : _views)
            open.push_back(v.id);
        to = lowestFreeWindow(open);
        if (!openWindow(to))
            return;
    }
    // The old window lets go first (another of its workspaces, or none).
    if (wasShown) {
        View &f = *viewById(fromId);
        leaveView(f);
    }
    if (fromId != 0)
        viewById(fromId)->shell->detachWorkspace(key);
    if (to == 0)
        _homes.erase(key);
    else
        _homes[key] = to;
    saveHomes();
    if (Running *r = find(key)) {
        if (to != 0)
            viewById(to)->shell->attachWorkspace(key, r->store, *r->backend);
        // Polls as its new window shows (hidden or minimised: slowly).
        r->backend->setWindowVisible(home(key).shell->windowVisible());
    }
    // What the old window shows now: another of its own, else it closes
    // (the main one shows the signed-out page).
    if (wasShown) {
        View &f = *viewById(fromId);
        if (const std::string next = firstIn(f); !next.empty())
            activate(next);
        else if (fromId != 0)
            dropView(fromId);
        else
            showSignedOut(f);
    }
    activate(key);
    if (View *t = viewById(to))
        t->shell->restore();
}

std::vector<std::pair<uint32_t, std::string>> Accounts::windowList() {
    std::vector<std::pair<uint32_t, std::string>> out;
    for (const View &v : _views)
        if (v.id != 0)
            out.push_back({v.id, windowMenuLabel(v.id, namesIn(v))});
    return out;
}

void Accounts::retitle() {
    // One window: "MSGA" as ever. Several: each names what it holds.
    // The native title only when it changed: this runs on every rail refresh.
    for (View &v : _views) {
        std::string title =
            windowTitle(_views.size() > 1 ? namesIn(v) : std::string(), _views.size());
        if (title != v.title) {
            v.win->native().setTitle(title);
            v.title = std::move(title);
        }
    }
}

void Accounts::closeWindow(uint32_t id) {
    if (id == 0 || !viewById(id))
        return;
    std::erase_if(_homes, [id](const auto &h) { return h.second == id; });
    saveHomes();
    dropView(id);
    refreshRail();
    // Back in the main window: they poll as it shows.
    for (const auto &r : _running)
        if (home(r->key).id == 0)
            r->backend->setWindowVisible(_shell.windowVisible());
}

void Accounts::startNext() {
    if (_staggerTimer || _pending.empty())
        return;
    _staggerTimer = _ctx.app.platform().addTimer(kStaggerMs, false, [this] {
        _staggerTimer = 0;
        // Gone, or opened by hand meanwhile: ensure() is a no-op then.
        while (!_pending.empty()) {
            const std::string key = _pending.front();
            _pending.erase(_pending.begin());
            if (!find(key) && ensure(key))
                break;
        }
        startNext();
    });
}

std::vector<ui::MenuItem> Accounts::addChoices() const {
    // Slack, and Claude Code (a single-workspace service, greyed out once
    // added). Teams and IMAP are not part of this app.
    std::vector<ui::MenuItem> items;
    items.push_back({kAddSlack, "Slack"});
    ui::MenuItem cc{kAddClaudeCode, "Claude Code"};
    for (const auto &r : _store.all())
        cc.enabled = cc.enabled && r.service != claude::kService; // one per machine
    items.push_back(cc);
#ifdef MSGA_MULTIBACKEND
    items.push_back({kAddMattermost, "Mattermost"});
#endif
    return items;
}

void Accounts::add(int id, uint32_t to) {
    // After the menu has gone, before a browser opens.
    _ctx.app.platform().post([this, id, to] {
        if (id == kAddSlack)
            connectSlack(to);
        else if (id == kAddClaudeCode)
            connectClaudeCode(to);
#ifdef MSGA_MULTIBACKEND
        else if (id == kAddMattermost)
            connectMattermost(to);
#endif
    });
}

Accounts::View *Accounts::viewOf(const Shell *s) {
    for (View &v : _views)
        if (s && v.shell == s)
            return &v;
    return nullptr;
}

void Accounts::promptAdd(ui::PointF anchor, Shell *from) {
    const View *v = viewOf(from);
    ui::Menu::popupAt(v ? *v->win : _win, anchor, addChoices(), [this, from](int id) {
        addFrom(id, from);
    });
}

void Accounts::addFrom(int id, Shell *from) {
    const View *v = viewOf(from);
    add(id, v ? v->id : 0);
}

void Accounts::reconnectSlack(Shell *from) {
    const View *v = viewOf(from);
    connectSlack(v ? v->id : 0);
}

ui::Window &Accounts::windowFor(uint32_t to) {
    const View *v = viewById(to);
    return v ? *v->win : _win;
}

std::string Accounts::saveNew(auth::WorkspaceRecord rec, uint32_t to) {
    std::string key     = rec.key();
    const bool  existed = _store.find(key) != nullptr;
    _store.save(std::move(rec));
    if (!existed && to != 0 && viewById(to) && !_homes.count(key)) {
        _homes[key] = to;
        saveHomes();
    }
    return key;
}

void Accounts::connectClaudeCode(uint32_t to) {
    // Accounts lives as long as the app: the answer always finds it.
    claude::checkSetup(
        _ctx.app.platform(), [this, to](claude::Credentials creds, std::string error) {
            if (!error.empty()) {
                showMessage(windowFor(to), tr("Login failed"), error);
                return;
            }
            adoptRecord(claude::toRecord(creds), to);
        }
    );
}

#ifdef MSGA_MULTIBACKEND
void Accounts::connectMattermost(uint32_t to) {
    showMattermostSignInDialog(
        _ctx, windowFor(to), _client, [this, to](std::vector<mattermost::Credentials> creds) {
            if (creds.empty())
                return;
            std::vector<std::string> keys;
            for (const auto &c : creds)
                keys.push_back(saveNew(mattermost::toRecord(c), to));
            _store.setActive(keys.front());
            for (const auto &k : keys)
                restart(k); // signed in again: a running one starts over on its new token
            activate(keys.front());
            for (size_t i = 1; i < keys.size(); ++i) // the other teams run in the background
                ensure(keys[i]);
        }
    );
}
#endif

void Accounts::connectSlack(uint32_t to) {
    // A session is the default way in; the dialog's link falls back to OAuth.
    sessionDialog(true, to);
}

void Accounts::sessionDialog(bool appKeysLink, uint32_t to) {
    SessionImportHooks h;
    h.imported = [this, to](std::vector<slack::Credentials> c) {
        addSessionWorkspaces(std::move(c), to);
    };
    if (appKeysLink)
        h.useAppKeys = [this, to] { loginWithAppKeys(to); };
    showSessionImportDialog(_ctx, windowFor(to), _client, std::move(h));
}

void Accounts::addSessionWorkspaces(std::vector<slack::Credentials> creds, uint32_t to) {
    if (creds.empty())
        return;
    // Connecting with a session puts the app in session mode (the mode
    // follows how you connect).
    if (!_settings.slackSession) {
        _settings.slackSession = true;
        if (_saveSettings)
            _saveSettings();
    }
    std::vector<std::string> added;
    for (const auto &c : creds)
        added.push_back(saveNew(slack::toRecord(c), to));
    const std::string first = added.front();
    _store.setActive(first);

    // The account's `d` cookie rotates on every browser sign-in, which stales
    // the other session workspaces' token + cookie. Re-mint theirs from the
    // stored URL with the new cookie (a workspace stored without a URL has to
    // be imported again once).
    const std::string               cookie = creds.front().cookie;
    std::vector<slack::TeamSession> stale;
    for (const auto &r : _store.all()) {
        if (r.service != slack::kService)
            continue;
        bool justAdded = false;
        for (const auto &k : added)
            justAdded = justAdded || r.hasKey(k);
        const slack::Credentials c = slack::fromRecord(r);
        if (justAdded || c.cookie.empty() || c.workspaceUrl.empty() || c.cookie == cookie)
            continue;
        slack::TeamSession t;
        t.workspaceUrl = c.workspaceUrl;
        t.teamId       = c.teamId;
        t.teamName     = c.teamName;
        t.iconUrl      = c.iconUrl;
        stale.push_back(std::move(t));
    }
    // Signed in again: a running one starts over on its new credentials.
    for (const auto &k : added)
        restart(k);
    if (stale.empty()) {
        activate(first);
        return;
    }
    _remint = std::make_unique<slack::TokenDeriver>(_client);
    _remint->run(
        cookie,
        std::move(stale),
        [this, first](std::vector<slack::Credentials> valid, std::string) {
            // Re-minted: workspaces already here, each staying where it is.
            for (const auto &c : valid)
                restart(saveNew(slack::toRecord(c), 0));
            releaseLater(_remint);
            activate(first);
        }
    );
}

void Accounts::loginWithAppKeys(uint32_t to) {
    const slack::AppConfig cfg = slack::appConfig(
        _settings.slackClientId, _settings.slackClientSecret, _settings.slackAppToken
    );
    releaseLater(_oauth);
    _oauth = std::make_unique<slack::OAuthFlow>(_ctx.app.platform(), _client, cfg);
    _oauth->start([this, to](slack::Credentials c, std::string error) {
        releaseLater(_oauth);
        if (!error.empty()) {
            // A user's cancel is not an error.
            if (error != "cancelled")
                showMessage(windowFor(to), tr("Login failed"), error);
            return;
        }
        // OAuth sign-in ⇒ app-keys mode (live push), the mode following how
        // you connect.
        if (_settings.slackSession) {
            _settings.slackSession = false;
            if (_saveSettings)
                _saveSettings();
        }
        adoptRecord(slack::toRecord(c), to);
    });
}

void Accounts::adoptRecord(auth::WorkspaceRecord rec, uint32_t to) {
    const std::string key = saveNew(std::move(rec), to);
    _store.setActive(key);
    restart(key);
    activate(key);
}

void Accounts::updateLoadingConnection() {
    for (View &v : _views)
        updateLoadingConnection(v);
}

void Accounts::updateLoadingConnection(View &v) {
    if (v.active)
        v.shell->setWorkspaceConnectionLost(
            !v.active->claude && (_networkOffline || v.active->connectionLost)
        );
}

void Accounts::networkChanged(bool online) {
    _networkOffline = !online;
    updateLoadingConnection();
    if (auto sock = _socketMode.lock())
        sock->networkChanged(online);
}

bool Accounts::handleUrl(std::string_view url) {
    if (_oauth && _oauth->handleCallback(url))
        return true;
    const std::string host = slackSigninWorkspace(url);
    if (host.empty())
        return false;

    if (_signinPrompt) {
        if (host == _signinHost)
            return true;
        _win.closePopup(_signinPrompt); // it names another workspace
    }
    _signinHost = host;
    resolveSignin();
    return true;
}

void Accounts::resolveSignin() {
    if (_signinHost.empty())
        return;
    bool connecting = false;
    for (const auto &rec : _store.all()) {
        if (rec.service != slack::kService)
            continue;
        const std::string key = rec.key();
        const Running    *r   = find(key);
        // Signed out, or neither running nor about to: its credentials are
        // dead, sign in again.
        if (r ? r->needsSignIn : std::find(_pending.begin(), _pending.end(), key) == _pending.end())
            continue;
        // The server's own once auth.test has answered, what sign-in stored until then.
        const std::string url = r && !r->store.workspaceUrl.empty()
                                    ? r->store.workspaceUrl
                                    : slack::fromRecord(rec).workspaceUrl;
        net::Url          workspace;
        if (workspace.parse(url) && workspace.host == _signinHost) {
            _signinHost.clear();
            _win.closePopup(_signinPrompt); // signed in while it was up
            switchTo(key);
            return;
        }
        // An OAuth workspace's record has no address: only the server's.
        connecting = connecting || (url.empty() && !(r && r->live));
    }
    if (connecting || _signinPrompt)
        return; // asked again as each one connects or goes away
    // A browser sign-in can be cancelled or belong to another workspace.
    // Keep the active workspace until Slack completes our own OAuth flow. One
    // already under way may have been abandoned in the browser: offer a new one.
    auto d = ui::Dialog::confirm(
        tr("Sign in to Slack"),
        i18n::arg(tr("Choose %1 when Slack asks which workspace to authorize."), _signinHost),
        tr("Continue to Slack"),
        ui::Button::Kind::Primary,
        ui::themed(ui::C::FormText)
    );
    d->onAccepted = [this] { loginWithAppKeys(); };
    d->onClosed   = [this] {
        _signinPrompt = nullptr;
        _signinHost.clear();
    };
    _signinPrompt = _win.showPopup(std::move(d));
}

namespace {

// The Claude Code workspace's own files: <dataDir>/claude-code (the team,
// known sessions, your profile) and <cacheDir>/claude-code — the folders
// earlier versions used, whose files keep their format (app/identity.h).
void setClaudeDirs(plat::App &app) {
    const std::string data  = identity::dataDir(app);
    const std::string cache = identity::cacheDir(app);
    claude::Dirs      d;
    d.data  = data.empty() ? std::string() : file::join(data, "claude-code");
    d.cache = cache.empty() ? std::string() : file::join(cache, "claude-code");
    claude::setDirs(std::move(d));
}

} // namespace

Accounts::Running *Accounts::find(const std::string &key) const {
    for (const auto &r : _running)
        if (r->key == key)
            return r.get();
    return nullptr;
}

Accounts::Running *Accounts::bySerial(uint64_t serial) const {
    for (const auto &r : _running)
        if (r->serial == serial)
            return r.get();
    return nullptr;
}

// The workspace's backend over a Store of its own,
// watched by the shell from now on; what its cache kept shows before the
// network answers (badges before the first poll), then connect merges.
Accounts::Running *Accounts::ensure(const std::string &key) {
    if (Running *r = find(key))
        return r;
    const auth::WorkspaceRecord *rec = _store.find(key);
    if (!rec || !knownService(rec->service))
        return nullptr;
    plat::App &pa          = _ctx.app.platform();
    auto       r           = std::make_unique<Running>();
    r->serial              = ++_serial;
    r->key                 = key;
    model::Store &st       = r->store;
    // What the record knows shows at once; connect() fills in the rest.
    st.workspaceId         = rec->id;
    st.workspaceName       = rec->displayName;
    st.workspaceMuted      = rec->muted;
    const uint64_t serial  = r->serial;
    // The error banner shows for the active workspace only.
    auto           onError = [this, serial](const std::string &message) {
        if (View *v = showing(bySerial(serial)))
            v->shell->showError(message);
    };
    if (rec->service == claude::kService) {
        setClaudeDirs(pa);
        auto backend      = std::make_unique<claude::Backend>(st, pa, claude::fromRecord(*rec));
        backend->onError  = onError;
        // A message it never sent: back in its composer, whichever workspace is shown.
        backend->onUnsent = [this, serial](
                                model::ConvRef                  conv,
                                model::Ts                       thread,
                                const std::string              &text,
                                const std::vector<std::string> &files
                            ) {
            if (Running *x = bySerial(serial))
                home(x->key).shell->giveBackUnsent(x->key, x->store, conv, thread, text, files);
        };
        backend->onCommandsChanged = [this, serial] {
            if (Running *x = bySerial(serial))
                for (View &v : _views)
                    v.shell->commandsChanged(x->key);
        };
        backend->setZenMode(_settings.zenMode(key));
        backend->setWindowVisible(home(key).shell->windowVisible());
        r->claude  = backend.get();
        r->backend = std::move(backend);
        _links->setAgents(&st, r->claude);
    }
#ifdef MSGA_MULTIBACKEND
    else if (rec->service == mattermost::kService) {
        const mattermost::Credentials creds   = mattermost::fromRecord(*rec);
        auto                          backend = std::make_unique<mattermost::Backend>(
            st,
            pa,
            _client,
            creds,
            mattermost::Session::forAccount(_mattermostSessions, pa, _client, creds)
        );
        const std::string cached = iconCachePath(pa, rec->iconUrl);
        st.workspaceIcon         = !cached.empty() && file::exists(cached) ? cached : std::string();
        backend->onAuthLost = [this, serial](const std::string &error) { authLost(serial, error); };
        backend->onError    = onError;
        backend->setWindowVisible(home(key).shell->windowVisible());
        r->mattermost = backend.get();
        r->backend    = std::move(backend);
    }
#endif
    else {
        const std::string cached = iconCachePath(pa, rec->iconUrl);
        st.workspaceIcon         = !cached.empty() && file::exists(cached) ? cached : std::string();
        auto backend =
            std::make_unique<slack::SlackBackend>(st, pa, _client, slack::fromRecord(*rec));
        backend->onConnectionLostChanged = [this, serial](bool lost) {
            if (Running *x = bySerial(serial)) {
                x->connectionLost = lost;
                if (View *v = showing(x))
                    updateLoadingConnection(*v);
            }
        };
        // Dead credentials found by any later call: the same as at connect().
        backend->onAuthLost = [this, serial](const std::string &error) { authLost(serial, error); };
        // A refresh rotated the token: this workspace's record keeps the new one.
        backend->onCredentialsChanged = [this, key](const slack::Credentials &c) {
            if (const auth::WorkspaceRecord *x = _store.find(key)) {
                auth::WorkspaceRecord rec = *x;
                rec.auth                  = slack::toRecord(c).auth;
                _store.save(std::move(rec));
            }
        };
        backend->setAppConfig(
            slack::appConfig(
                _settings.slackClientId, _settings.slackClientSecret, _settings.slackAppToken
            )
        );
        // Like the error banner, it shows for the active workspace only.
        backend->onParallelUsage = [this, serial] {
            if (View *v = showing(bySerial(serial)))
                v->shell->showParallelUsage();
        };
        backend->onError       = onError;
        backend->onReminderDue = [this, serial](model::ConvRef conv, model::Ts ts) {
            if (Running *x = bySerial(serial))
                _shell.notifyReminderDue(x->key, x->store, conv, ts);
        };
        // Every OAuth workspace on these app keys shares the one socket.
        if (!backend->credentials().sessionAuth())
            backend->setRealtime(socketMode());
        backend->setPresenceMode(model::Backend::PresenceMode(_settings.presence));
        backend->setNamesMode(model::Backend::NamesMode(_settings.names));
        backend->setWindowVisible(
            home(key).shell->windowVisible()
        ); // started while hidden: polls slowly
        r->slack   = backend.get();
        r->backend = std::move(backend);
        _links->attach(st, *r->slack);
    }
    Running *raw = r.get();
    _running.push_back(std::move(r));
    imageAuth(); // a workspace signing in is the usual cure for a failed picture
    _shell.attachWorkspace(key, raw->store, *raw->backend); // the main window counts them all
    if (View &h = home(key); h.id != 0)                     // and its own window's rail
        h.shell->attachWorkspace(key, raw->store, *raw->backend);
    if (raw->slack)
        raw->slack->openCache(cache::WorkspaceCache::dirFor(pa, key));
#ifdef MSGA_MULTIBACKEND
    if (raw->mattermost)
        raw->mattermost->openCache(cache::WorkspaceCache::dirFor(pa, key));
#endif
    connect(serial);
    return raw;
}

// The app's one Socket Mode socket, shared by every
// workspace on these app keys (Slack spreads events over all of an app's
// sockets) and closed with the last of them. None in session mode — the
// hard off switch that keeps a build's app keys off the shared pool. The
// token: Settings, then SLACK_XAPP_TOKEN (dev), then the build's.
std::shared_ptr<slack::SocketMode> Accounts::socketMode() {
    if (_settings.slackSession)
        return nullptr;
    if (auto live = _socketMode.lock())
        return live;
    std::string xapp(str::trim(_settings.slackAppToken));
    if (xapp.empty())
        if (const char *env = std::getenv("SLACK_XAPP_TOKEN"))
            xapp = std::string(str::trim(env));
    if (xapp.empty())
        xapp = slack::appConfig({}, {}, {}).appToken;
    LOG_INFO(
        "accounts",
        "Socket Mode: xapp token prefix = %s",
        xapp.empty() ? "(empty)" : (xapp.substr(0, 12) + "\xE2\x80\xA6").c_str()
    );
    if (xapp.empty())
        return nullptr;
    auto sock   = std::make_shared<slack::SocketMode>(_ctx.app.platform(), _client, xapp);
    _socketMode = sock;
    return sock;
}

void Accounts::shutdown(Running &r, bool keepCache) {
    for (View &v : _views)
        v.shell->detachWorkspace(r.key);
    if (r.retryTimer)
        _ctx.app.platform().cancelTimer(r.retryTimer);
    if (r.iconReq)
        _client.cancel(r.iconReq);
    if (r.slack)
        r.slack->closeCache(keepCache);
#ifdef MSGA_MULTIBACKEND
    if (r.mattermost)
        r.mattermost->closeCache(keepCache);
#endif
    if (r.claude)
        r.claude->close(); // nothing more goes into the Store it is about to lose
    if (r.claude)
        _links->setAgents(nullptr, nullptr);
    else if (r.slack)
        _links->detach(r.store);
}

void Accounts::drop(Running *r, bool keepCache) {
    if (!r)
        return;
    if (View *v = showing(r))
        showSignedOut(*v); // the screens let go of it first
    shutdown(*r, keepCache);
    for (auto it = _running.begin(); it != _running.end(); ++it)
        if (it->get() == r) {
            std::unique_ptr<Running> dying = std::move(*it);
            _running.erase(it);
            releaseLater(dying); // often from inside one of its own callbacks
            return;
        }
}

void Accounts::restart(const std::string &key) {
    Running *r = find(key);
    if (!r)
        return;
    const bool open = showing(r) != nullptr;
    drop(r, true);
    if (open)
        activate(key);
    else
        ensure(key);
}

// The open workspace leaves the screens (it keeps
// running in the background), `key`'s takes its place — started first if
// it wasn't — and its last chat opens again.
void Accounts::activate(const std::string &key) {
    View    &v = home(key); // the window it lives in
    Running *r = ensure(key);
    if (!r) {
        // A workspace that can't be opened never leaves the window without
        // one: stay in the open one, else the signed-out page.
        if (!v.active)
            showSignedOut(v);
        // One of a service this build lacks (added by msga Multibackend).
        if (const auth::WorkspaceRecord *rec = _store.find(key); rec && !knownService(rec->service))
            showMessage(
                _win,
                rec->displayName,
                tr("This workspace needs msga Multibackend, the build with more services. "
                   "Download it from msga.app to open it.")
            );
        return;
    }
    if (v.id == 0)
        _store.setActive(key); // the main window's, at the next start
    if (r == v.active) {
        refreshRail();
        return;
    }
    if (v.active) {
        v.active->lastOpen = v.shell->current();
        v.active->backend->setActiveConversation(model::kNoConv, 0); // no foreground poll
        v.shell->leaveWorkspace(); // drafts stashed, nothing points into its Store
    }
    // The backend first: the views the Store's slot wakes ask it what it can do.
    v.ctx->backend.setTarget(*r->backend);
    // Before the slot wakes the views: their downloads go out with r's
    // credentials, and failures from before it was on screen are retried.
    v.active = r;
    imageAuth();
    v.ctx->store.setTarget(r->store);
    v.activeKey = key;
    refreshRail();
    v.shell->setWorkspaceNeedsSignIn(r->needsSignIn);
    v.shell->setSignedIn(true);
    v.shell->setLive(r->live);
    updateLoadingConnection(v);
    v.shell->workspaceChanged();
    restoreLast(*r, v);
}

bool Accounts::restoreLast(Running &r, View &v) {
    if constexpr (ui::kMobile)
        return false; // a phone starts on the channel list
    model::ConvRef last = r.lastOpen;
    if (last == model::kNoConv) {
        if (r.slack)
            last = r.slack->lastConversation();
        else if (r.claude)
            last = r.claude->lastConversation();
#ifdef MSGA_MULTIBACKEND
        else if (r.mattermost)
            last = r.mattermost->lastConversation();
#endif
    }
    if (last >= r.store.conversationCount() || !r.store.conversation(last).member)
        return false;
    v.shell->open(last);
    return true;
}

void Accounts::connect(uint64_t serial) {
    Running *r = bySerial(serial);
    if (!r)
        return;
    r->backend->connect([this, serial](bool ok, const std::string &error) {
        Running *r = bySerial(serial);
        if (!r)
            return;
        if (ok) {
            // Keep the record's name and icon in step with the server's.
            if (const auth::WorkspaceRecord *rec = _store.find(r->key)) {
                const std::string &icon = r->store.workspaceIcon;
                // None at all: the server's picture was removed.
                if (rec->displayName != r->store.workspaceName ||
                    (screens::RemoteImages::isRemote(icon) && rec->iconUrl != icon) ||
                    (icon.empty() && !rec->iconUrl.empty())) {
                    auth::WorkspaceRecord x = *rec;
                    x.displayName           = r->store.workspaceName;
                    if (screens::RemoteImages::isRemote(icon) || icon.empty())
                        x.iconUrl = icon;
                    _store.save(std::move(x));
                    refreshRail();
                }
            }
            fetchIcon(*r);
            // Its links watched (again), turns a restart cut short taken up.
            if (r->claude)
                _links->agentsReady();
            else if (r->slack)
                _links->ready(r->store);
            const bool first = !r->live;
            r->live          = true;
            for (View &v : _views)
                v.shell->setWorkspaceLive(r->key, true);
            if (View *v = showing(r)) {
                v->shell->workspaceChanged();
                v->shell->setLive(true);
                // A backend that lists its chats only once connected (Claude
                // Code's first scan runs on a worker) had nothing to restore
                // when the workspace opened; nothing open yet means do it now.
                if (first && v->shell->current() == model::kNoConv)
                    restoreLast(*r, *v);
            }
            resolveSignin();
            return;
        }
        if (slack::SlackBackend::authError(error)) {
            authLost(serial, error);
            return;
        }
        if (!r->slack && !r->claude) {
            r->connectionLost = slack::isConnectionError(error);
            if (View *v = showing(r))
                updateLoadingConnection(*v);
        }
        // Offline or Slack unreachable: keep the workspace, try again.
        LOG_INFO("accounts", "%s: connect failed (%s), retrying", r->key.c_str(), error.c_str());
        r->retryTimer = _ctx.app.platform().addTimer(kRetryMs, false, [this, serial] {
            if (Running *x = bySerial(serial)) {
                x->retryTimer = 0;
                connect(serial);
            }
        });
    });
}

// The credentials are dead (signed out by the server): the record stays
// (signing in again replaces it), and so does a Slack workspace, read-only
// from its cache.
void Accounts::authLost(uint64_t serial, const std::string &error) {
    Running *r = bySerial(serial);
    if (!r)
        return;
    LOG_WARN("accounts", "%s: signed out (%s)", r->key.c_str(), error.c_str());
    _shell.notifySessionExpired(r->store.workspaceName);
    if (!r->slack) {
        drop(r, true);
        resolveSignin();
        return;
    }
    // The open one leaves the screens and comes back on its cache: they wait
    // for answers of the old backend that never come now.
    View *const v = showing(r);
    if (v)
        showSignedOut(*v);
    if (r->lastOpen == model::kNoConv)
        r->lastOpen = r->slack->lastConversation();
    shutdown(*r, true);
    releaseLater(r->backend);
    r->slack       = nullptr;
    r->retryTimer  = 0;
    r->iconReq     = 0;
    r->serial      = ++_serial; // ignore callbacks from the retired backend
    r->live        = false;
    r->needsSignIn = true;
    r->backend = std::make_unique<CachedWorkspaceBackend>(_ctx.app.platform(), r->store, r->key);
    imageAuth();
    if (v)
        activate(r->key);
    resolveSignin();
}

void Accounts::fetchIcon(Running &r) {
    plat::App        &pa  = _ctx.app.platform();
    const std::string url = r.store.workspaceIcon;
    if (!screens::RemoteImages::isRemote(url))
        return;
    const std::string path = iconCachePath(pa, url);
    if (path.empty())
        return;
    if (file::exists(path)) {
        r.store.workspaceIcon = path;
        if (View *v = showing(&r))
            v->shell->workspaceChanged();
        return;
    }
    net::Request req;
    req.url = url;
#ifdef MSGA_MULTIBACKEND
    // A Mattermost team's picture is behind its server's token.
    if (r.mattermost && r.mattermost->ownsUrl(url))
        r.mattermost->addAuthHeader(req.headers);
#endif
    if (r.iconReq)
        _client.cancel(r.iconReq);
    const uint64_t serial = r.serial;
    r.iconReq = _client.send(std::move(req), [this, serial, url, path](net::Response resp) {
        Running *x = bySerial(serial);
        if (!x)
            return;
        x->iconReq = 0;
        if (!resp.ok() || resp.body.empty() || !file::writeAtomic(path, resp.body))
            return;
        if (x->store.workspaceIcon == url) {
            x->store.workspaceIcon = path;
            refreshRail(); // its tile, open or not
            if (View *v = showing(x))
                v->shell->workspaceChanged();
        }
    });
}

// Downloads of Slack's files carry their workspace's token (and d cookie),
// per workspace: the team in a file URL's path
// picks the running workspace, the one on screen answers for the rest of
// Slack's hosts — background workspaces' notification pictures and files
// shown across workspaces included.
void Accounts::imageAuth() {
    if (!_ctx.remote)
        return;
    _ctx.remote->setAuth([this](const std::string &url, std::vector<net::Header> &h) {
        std::vector<slack::TeamAuth> signedIn;
        for (const auto &r : _running)
            if (r->slack)
                signedIn.push_back(
                    {r->slack->credentials().teamId,
                     &r->slack->auth(),
                     r->slack->credentials().workspaceUrl}
                );
        // No team or host in the URL: the main window's (the URL can't say
        // which window asked).
        const Running             *shown = mainView().active;
        const slack::SlackBackend *open  = shown ? shown->slack : nullptr;
        if (const slack::Auth *a =
                slack::downloadAuth(url, signedIn, open ? &open->auth() : nullptr))
            slack::addAuthHeaders(h, *a);
#ifdef MSGA_MULTIBACKEND
        for (const auto &r : _running) // a Mattermost server's pictures need its token
            if (r->mattermost && r->mattermost->ownsUrl(url)) {
                r->mattermost->addAuthHeader(h);
                break;
            }
#endif
    });
}

// The screens show no workspace: the rail stays,
// nothing selected; the background workspaces keep running.
// The window lets go of the workspace it shows: its chat remembered, no
// foreground poll, drafts stashed, its screens on nothing.
void Accounts::leaveView(View &v) {
    if (v.active) {
        v.active->lastOpen = v.shell->current();
        v.active->backend->setActiveConversation(model::kNoConv, 0);
    }
    v.shell->leaveWorkspace();
    v.ctx->backend.setTarget(_none);
    v.ctx->store.setTarget(_blank);
    v.active = nullptr;
    v.activeKey.clear();
}

void Accounts::showSignedOut(View &v) {
    leaveView(v);
    refreshRail();
    v.shell->setWorkspaceNeedsSignIn(false);
    v.shell->setSignedIn(false);
}

void Accounts::importSession() {
    sessionDialog(false, 0); // Settings': the main window
}

int Accounts::oauthSlackWorkspaces() const {
    int n = 0;
    for (const auto &r : _store.all())
        n += r.service == slack::kService && slack::fromRecord(r).cookie.empty();
    return n;
}

bool Accounts::claudeHost(std::string *destination, std::string *msga) const {
    for (const auto &r : _store.all())
        if (r.service == claude::kService) {
            const claude::Credentials c = claude::fromRecord(r);
            *destination                = c.sshDestination;
            *msga                       = c.remoteMsga;
            return true;
        }
    return false;
}

void Accounts::setClaudeHost(const std::string &destination, const std::string &msga) {
    for (const auto &r : _store.all()) {
        if (r.service != claude::kService)
            continue;
        claude::Credentials c = claude::fromRecord(r);
        c.sshDestination      = destination;
        c.remoteMsga          = destination.empty() ? std::string() : msga;
        if (destination.empty())
            c.claudePath = claude::findClaudeExecutable(); // this computer's again
        auth::WorkspaceRecord rec = r;
        rec.auth                  = claude::toRecord(c).auth;
        const std::string key     = rec.key();
        _store.save(std::move(rec));
        restart(key); // the backend starts over on its new host
        return;
    }
}

void Accounts::convertToSession() {
    if (_migration)
        return;
    // The `d` cookie is per account: any session workspace's will do.
    auto m = std::make_unique<Migration>();
    for (const auto &r : _store.all()) {
        if (r.service != slack::kService)
            continue;
        slack::Credentials c = slack::fromRecord(r);
        if (!c.cookie.empty()) {
            if (m->cookie.empty())
                m->cookie = c.cookie;
        } else {
            m->items.push_back(std::move(c));
        }
    }
    if (m->cookie.empty()) {
        showMessage(
            _win,
            tr("Convert to session"),
            tr("Add one workspace with your Slack session first \xE2\x80\x94 its cookie is "
               "reused for the rest.")
        );
        return;
    }
    if (m->items.empty()) {
        showMessage(
            _win, tr("Convert to session"), tr("All Slack workspaces already use your session.")
        );
        return;
    }
    _migration = std::move(m);
    migrateNext();
}

void Accounts::migrateNext() {
    Migration &m = *_migration;
    if (m.index >= m.items.size()) {
        if (m.resolved.empty()) {
            migrateDone({}, m.lastError.empty() ? "no_workspaces" : m.lastError);
            return;
        }
        _remint = std::make_unique<slack::TokenDeriver>(_client);
        _remint->run(
            m.cookie,
            std::move(m.resolved),
            [this](std::vector<slack::Credentials> valid, std::string error) {
                releaseLater(_remint);
                migrateDone(std::move(valid), error);
            }
        );
        return;
    }
    const slack::Credentials item = m.items[m.index];
    // team.info with the workspace's current token gives its domain.
    m.req                         = slack::apiCall(
        _client,
        {item.token, {}},
        "team.info",
        {},
        [this, item](const json::Document &doc, const std::string &err) {
            Migration &mm = *_migration;
            mm.req        = 0;
            if (err.empty()) {
                const std::string_view domain = doc.root()["team"]["domain"].str();
                if (!domain.empty()) {
                    slack::TeamSession t;
                    t.workspaceUrl = str::concat({"https://", domain, ".slack.com"});
                    t.teamId       = item.teamId;
                    t.teamName     = item.teamName;
                    t.iconUrl      = item.iconUrl;
                    mm.resolved.push_back(std::move(t));
                } else {
                    mm.lastError = "no_domain";
                }
            } else {
                mm.lastError = err;
            }
            ++mm.index;
            migrateNext();
        }
    );
}

void Accounts::migrateDone(std::vector<slack::Credentials> converted, const std::string &error) {
    _migration.reset();
    if (converted.empty()) {
        showMessage(
            _win,
            tr("Convert to session"),
            i18n::arg(tr("Couldn't convert your workspaces: %1"), error)
        );
        return;
    }
    for (const auto &c : converted)
        _store.save(slack::toRecord(c));
    if (!_settings.slackSession) {
        _settings.slackSession = true;
        if (_saveSettings)
            _saveSettings();
    }
    // No restart: each running Slack workspace starts over in session mode
    // on its new credentials.
    std::vector<std::string> keys;
    for (const auto &r : _running)
        if (r->slack)
            keys.push_back(r->key);
    for (const std::string &k : keys)
        restart(k);
}

void Accounts::refreshRail() {
    plat::App                    &pa = _ctx.app.platform();
    std::vector<Shell::Workspace> list;
    for (const auth::WorkspaceRecord &r : _store.all()) {
        Shell::Workspace w;
        w.key   = r.key();
        w.id    = r.id;
        w.name  = r.displayName;
        w.muted = r.muted;
        if (r.service == claude::kService) {
            setClaudeDirs(pa); // the picture is one of its files
            w.icon = claude::agentAvatarPath();
        } else if (
            const std::string cached = iconCachePath(pa, r.iconUrl);
            !cached.empty() && file::exists(cached)
        ) {
            w.icon = cached; // downloaded while it was open
        }
        list.push_back(std::move(w));
    }
    // Every window the whole list, each leaving the others' off its rail
    // (the main window's tray menu still lists them all).
    for (View &v : _views) {
        for (Shell::Workspace &w : list)
            w.elsewhere = home(w.key).id != v.id;
        v.shell->setWorkspaces(list, v.activeKey);
    }
    retitle();
}

void Accounts::switchTo(const std::string &key) {
    if (!_store.find(key))
        return;
    View &v = home(key);
    if (key != v.activeKey)
        activate(key);
    if (v.id != 0) // the tray or another window asked: that window comes forward
        v.shell->restore();
}

void Accounts::reorder(const std::vector<std::string> &keys) {
    // One window's rail: its workspaces take their new order in the
    // places they held among all of them.
    std::vector<std::string> all;
    for (const auth::WorkspaceRecord &r : _store.all())
        all.push_back(r.key());
    _store.setOrder(mergeWindowOrder(std::move(all), keys));
    refreshRail();
}

void Accounts::setMuted(const std::string &key, bool muted) {
    const std::string k = key.empty() ? mainView().activeKey : key;
    if (!_store.find(k))
        return;
    _store.setMuted(k, muted);
    if (Running *r = find(k))
        r->store.workspaceMuted = muted;
    refreshRail();
}

// The workspace stops, its record, custom icon,
// cache and drafts go; the open one hands the screens to the next.
void Accounts::signOut(const std::string &key) {
    const std::string            k   = key.empty() ? mainView().activeKey : key;
    const auth::WorkspaceRecord *rec = k.empty() ? nullptr : _store.find(k);
    if (!rec)
        return;
    const uint32_t homeId = home(k).id;
    const bool     open   = home(k).activeKey == k;
    removeCustomWorkspaceIcon(_ctx.app.platform(), rec->id);
    drop(find(k), false);
    cache::WorkspaceCache::remove(_ctx.app.platform(), k); // its drafts go with it
    _shell.purgeHistory(k);
    _shell.forgetSidebarPrefs(k);
#ifdef MSGA_MULTIBACKEND
    // The account's last team on its server: the DMs' shared prefs go too.
    if (rec->service == mattermost::kService) {
        const std::string scope = mattermost::directScope(mattermost::fromRecord(*rec));
        if (std::none_of(_store.all().begin(), _store.all().end(), [&](const auto &r) {
                return r.key() != k && r.service == mattermost::kService &&
                       mattermost::directScope(mattermost::fromRecord(r)) == scope;
            }))
            _shell.forgetSidebarPrefs(scope);
    }
#endif
    _store.remove(k);
    std::erase(_pending, k);
    if (_homes.erase(k))
        saveHomes();
    // Its window shows another of its own; an emptied other window closes.
    const std::string next =
        open ? (homeId == 0 ? _store.active() : firstIn(*viewById(homeId))) : std::string();
    if (open && !next.empty() && home(next).id == homeId)
        activate(next);
    else if (open && homeId != 0)
        dropView(homeId);
    else
        refreshRail();
    resolveSignin();
}

void Accounts::signOut() {
    signOut(std::string());
}

} // namespace shell

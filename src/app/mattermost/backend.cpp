#include "app/mattermost/backend.h"
#include "app/mattermost/session.h"
#include "app/mattermost/status_poll.h"

#include "app/cache/workspace_cache.h"
#include "app/claude/render.h"
#include "app/identity.h"
#include "app/model/download.h"
#include "app/model/image_size.h"
#include "app/mrkdwn/mrkdwn.h"
#include "app/model/jobs.h"
#include "app/model/upload_jobs.h"
#include "base/file.h"
#include "base/i18n.h"
#include "base/log.h"
#include "base/mime.h"
#include "base/str.h"
#include "base/time.h"
#include "net/net.h"
#include "plat/plat.h"

#include <optional>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <utility>
#include "prim/fn.h"
#include "prim/sort.h"

namespace mattermost {

using model::ConvRef;
using model::kNoConv;
using model::kNoUser;
using model::Ts;
using model::UserRef;

namespace {

// A server URL's host ("https://chat.example.com/mm" → "chat.example.com"):
// a message link chip's host (it only needs one, and no '/': the chip's
// token is '/'-joined).
std::string serverHost(std::string_view server) {
    if (const size_t at = server.find("://"); at != std::string_view::npos)
        server.remove_prefix(at + 3);
    return std::string(server.substr(0, server.find('/')));
}

// The link to post `id` in mrkdwn `text` (<url>, <url|label> or a bare URL)
// made `chip`'s, its label kept; the first one outside code, as the server
// quoted it.
void chipPostLink(std::string &text, std::string_view id, const std::string &chip) {
    const std::string needle = str::concat({"/pl/", id});
    const auto        word   = [](char c) { return std::isalnum(static_cast<unsigned char>(c)); };
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) {
        size_t end = at + needle.size();
        // Another, longer id; or inside `code` or a ``` block (an odd count
        // of backticks before it).
        if ((end < text.size() && word(text[end])) ||
            std::count(text.begin(), text.begin() + std::ptrdiff_t(at), '`') % 2)
            continue;
        // The URL's own start: back to the space or '<' before it.
        size_t start = at;
        while (start > 0 && !std::isspace(static_cast<unsigned char>(text[start - 1])) &&
               text[start - 1] != '<')
            --start;
        if (text.compare(start, 7, "http://") != 0 && text.compare(start, 8, "https://") != 0)
            continue;
        if (start > 0 && text[start - 1] == '<') {
            // <url> or <url|label>: the whole construct (a query string too).
            end = text.find_first_of("|>", end);
            if (end == std::string::npos)
                continue;
            const size_t close = text.find('>', end);
            if (close == std::string::npos)
                continue;
            const std::string label = text[end] == '|' ? text.substr(end + 1, close - end - 1)
                                                       : text.substr(start, end - start);
            text.replace(start - 1, close + 2 - start, str::concat({"<", chip, "|", label, ">"}));
        } else {
            // A bare URL ends at the id: what follows ("." or ")") is text.
            const std::string url = text.substr(start, end - start);
            text.replace(start, end - start, str::concat({"<", chip, "|", url, ">"}));
        }
        return;
    }
}

constexpr int     kPollMs               = 30000;  // the socket down: counts and the open chat
constexpr int     kPollHiddenMs         = 120000; // the same while the window is hidden
// History no view shows is cut back (Store::trimIdleHistory) this often;
// threads go once quiet this long.
constexpr int     kTrimMs               = 10 * 60'000;
constexpr int64_t kTrimQuietUs          = 60 * 60'000'000ll;
constexpr int     kTypingMs             = 6000; // someone typing shows this long without a repeat
constexpr int     kTypingSendMs         = 3000; // my typing goes out at most this often
constexpr int     kReadDelayMs          = 800;  // read marks gathered this long
constexpr int     kPageSize             = 60;
// Catching up after a gap: at most this many pages back to what was held,
// and a failed round tried again after this long, doubling.
constexpr int     kCatchUpPages         = 20;
constexpr int     kResyncMs             = 2000;
constexpr int     kMaxResyncMs          = 60000;
constexpr int     kUserPage             = 200;
// The full user and emoji lists: one under a day old stands in (as Slack's
// users.list does); a running app fetches them again after a day.
constexpr int     kListsRefreshGapMs    = 24 * 60 * 60'000;
constexpr int     kUploadTimeoutMs      = 300000;
// The Threads page: threads per page, the replies each card shows, and how
// long thread changes are gathered before the unread total is asked again.
constexpr int     kThreadsPageSize      = 10;
constexpr int     kThreadCardReplies    = 2;
constexpr int     kThreadsTotalsDelayMs = 500;
// A view arriving this soon after "Mark unread" here is our own from
// before it, echoed back.
constexpr int64_t kUnreadEchoMs         = 5000;
// A command's dialog: how long its open_dialog can take to arrive (its
// trigger_id is good for about 3s server-side) before it's given up on.
constexpr int     kDialogWaitMs         = 5000;

std::string own(json::Value v) {
    return std::string(v.str());
}

// A JSON body from key/value strings.
std::string body(std::initializer_list<std::pair<std::string_view, std::string_view>> kv) {
    json::Writer w;
    w.beginObject();
    for (const auto &[k, v] : kv)
        w.key(k).value(v);
    w.endObject();
    return w.take();
}

// "2026-11-29T10:00:00Z" for epoch secs.
std::string isoUtc(int64_t secs) {
    const int64_t day = ((secs % 86400) + 86400) % 86400;
    char          buf[16];
    snprintf(
        buf, sizeof buf, "T%02d:%02d:%02dZ", int(day / 3600), int(day / 60 % 60), int(day % 60)
    );
    return base::isoDate(secs) + buf;
}

model::NotifyLevel notifyOf(std::string_view desktop) {
    if (desktop == "all")
        return model::NotifyLevel::All;
    if (desktop == "mention")
        return model::NotifyLevel::Mentions;
    if (desktop == "none")
        return model::NotifyLevel::Nothing;
    return model::NotifyLevel::Default;
}

const char *desktopOf(model::NotifyLevel l) {
    switch (l) {
    case model::NotifyLevel::All:
        return "all";
    case model::NotifyLevel::Mentions:
        return "mention";
    case model::NotifyLevel::Nothing:
        return "none";
    default:
        return "default";
    }
}

// ── A dialog (actions/dialogs/open's socket event, data.dialog) into a Form
// ── the same idea as a Slack app's view: a field per element, dialog-flat
// (no blocks), one submit step (no next-form chain). Stays up here, ahead of
// Backend::Impl (below), since Impl::resolveDialog calls it inline; the
// answers-back-out half (writeDialogSubmission, dialogErrors) has no such
// ordering need and sits by Backend::submitForm instead.
using Field = model::FormField;
using FKind = Field::Kind;

Field readDialogElement(const json::Value &el) {
    Field                  f;
    const std::string_view type    = el["type"].str();
    const std::string_view subtype = el["subtype"].str();
    f.label                        = own(el["display_name"]);
    f.actionId                     = own(el["name"]);
    f.type                         = std::string(type);
    f.hint                         = own(el["help_text"]);
    f.placeholder                  = own(el["placeholder"]);
    f.optional                     = el["optional"].boolean();
    f.minLength                    = int32_t(el["min_length"].integer());
    f.maxLength                    = int32_t(el["max_length"].integer());
    const std::string def(el["default"].str());
    if (type == "textarea") {
        f.kind         = FKind::Paragraph;
        f.initial.text = def;
    } else if (type == "bool") {
        f.kind = FKind::Checkboxes;
        // Its box's own text is the placeholder (the label already heads it).
        f.options.push_back({f.placeholder, "true"});
        if (def == "true")
            f.initial.chosen = {0};
    } else if (type == "select" || type == "radio") {
        const std::string_view source = el["data_source"].str();
        if (type == "select" && source == "users") {
            f.kind = FKind::People;
            if (!def.empty())
                f.initial.ids = {def};
        } else if (type == "select" && source == "channels") {
            f.kind = FKind::Channels;
            if (!def.empty())
                f.initial.ids = {def};
        } else {
            f.kind = type == "radio" ? FKind::Radio : FKind::Select;
            for (const json::Value o : el["options"])
                f.options.push_back({own(o["text"]), own(o["value"])});
            if (!def.empty())
                for (size_t i = 0; i < f.options.size(); ++i)
                    if (f.options[i].raw == def) {
                        f.initial.chosen = {uint32_t(i)};
                        break;
                    }
        }
    } else { // "text", any subtype (email/tel/url/password lose their kind)
        f.kind         = subtype == "number" ? FKind::Number : FKind::Text;
        f.decimal      = true; // the web app takes any number, fractions too
        f.initial.text = def;
    }
    return f;
}

model::Form toDialogForm(const json::Value &dialog) {
    model::Form form;
    form.title  = own(dialog["title"]);
    form.submit = own(dialog["submit_label"]);
    if (const std::string intro(dialog["introduction_text"].str()); !intro.empty()) {
        Field note;
        note.kind  = FKind::Note;
        note.label = intro;
        form.fields.push_back(std::move(note));
    }
    for (const json::Value el : dialog["elements"])
        form.fields.push_back(readDialogElement(el));
    return form;
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────

struct Backend::Impl {
    using FollowedThread  = model::Backend::FollowedThread;
    using ThreadsView     = model::Backend::ThreadsView;
    using ThreadsViewDone = model::Backend::ThreadsViewDone;

    Backend              &b;
    model::Store         &store;
    plat::App            &app;
    net::Client          &client;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);

    Calls                              calls;     // the REST calls in flight
    std::unique_ptr<net::Client>       transfers; // uploads and downloads, own workers
    // downloadFile's callers, until answered: a sign-out or switch that cuts
    // a download short still answers it (the caller's job list ends it).
    std::vector<std::shared_ptr<Done>> downloads;
    bool                               authLost = false;

    // Posts: id ↔ Ts (one Ts per id, unique across the workspace).
    std::unordered_map<std::string, Ts>      tsOf;
    std::unordered_map<Ts, std::string>      idOf;
    // Where each ephemeral post is (its deletion doesn't say).
    std::unordered_map<std::string, ConvRef> ephemeralConv;
    // Conversations: the URL name (~mentions), by ref; users by username.
    std::unordered_map<ConvRef, std::string> slug;
    std::unordered_map<std::string, UserRef> byName;
    std::unordered_set<std::string>          favorites, hiddenDms;
    Names                                    names;
    std::string                              teamName; // the team's URL name

    // The server's account (its socket, statuses, my status), shared with
    // the other teams signed in on it.
    std::shared_ptr<Session> session;
    Session::SinkId          sink      = 0;
    plat::TimerId            pollTimer = 0, readTimer = 0, trimTimer = 0;
    bool                     connected = false;

    // Collapsed threads (the sidebar's Threads page): the roots I follow, by
    // post id (from the feed, root posts' is_following and the socket), the
    // read marks sent per root, and the timer that asks the server for the
    // unread-thread total again.
    std::unordered_set<std::string>          followed;
    std::unordered_map<std::string, int64_t> threadReadSent; // root id → ms
    plat::TimerId                            threadsTimer = 0;
    // Whether collapsed threads are on for me: the server's mode
    // (CollapsedThreads: "always_on", "default_on", "default_off",
    // "disabled"; "" = it didn't say) and, where the mode leaves it to me,
    // my "Threaded Discussions" preference ("on", "off", "" = unset). What
    // the sidebar was last told (crtSync).
    std::string                              crtMode, crtPref;
    // The server lets people add custom emoji (EnableCustomEmoji).
    bool                                     customEmoji = false;
    bool                                     crtShown    = true;

    ConvRef     active       = kNoConv;
    Ts          activeThread = 0;
    std::string lastId; // the last conversation shown (its file's content)

    // What the socket may have missed. Its gaps are counted: a conversation
    // whose newest page was asked for before the last one (headOf; never:
    // the first) lacks what came in it, until it is shown and caught up.
    // What a gap asks for is owed until it comes: a computer woken for a few
    // seconds in its sleep gets the socket up and little else.
    uint32_t                              gaps = 1;
    std::unordered_map<ConvRef, uint32_t> headOf;
    std::unordered_set<ConvRef>           catching;             // under way
    ConvRef                               heldRead   = kNoConv; // read once it has caught up
    bool                                  countsOwed = false, threadOwed = false;
    plat::TimerId                         resyncTimer = 0;
    int                                   resyncMs    = kResyncMs;

    // The disk cache (openCache), and when the full user and emoji lists
    // last came (unix secs, kept in it): under a day old they stand in at
    // a boot, and a timer brings them again a day after.
    std::unique_ptr<cache::WorkspaceCache> cache;
    int64_t                                usersAt = 0, emojiAt = 0;
    bool                                   usersLoading = false, emojiLoading = false;
    plat::TimerId                          listsTimer = 0;
    void                                   extrasChanged() {
        if (cache)
            cache->extrasChanged();
    }
    static bool fresh(int64_t at) {
        return at > 0 && base::nowSecs() - at < kListsRefreshGapMs / 1000;
    }
    // The daily refresh of both lists, due a day after the older one (a
    // list loading now, or never loaded, counts from now: a failed load
    // waits a day, or the next boot).
    void armListsRefresh() {
        if (listsTimer)
            app.cancelTimer(listsTimer);
        const int64_t now   = base::nowSecs();
        const auto    since = [now](int64_t at, bool loading) { return loading || !at ? now : at; };
        const int64_t older = std::min(since(usersAt, usersLoading), since(emojiAt, emojiLoading));
        const int64_t gap   = kListsRefreshGapMs / 1000;
        const int64_t left  = std::clamp<int64_t>(older + gap - now, 60, gap);
        listsTimer          = app.addTimer(int(left * 1000), false, [this] {
            listsTimer = 0;
            if (!usersLoading && !fresh(usersAt))
                loadUsers(0);
            if (!emojiLoading && !fresh(emojiAt))
                loadEmoji(0);
            armListsRefresh();
        });
    }

    std::string lastFile() const {
        const std::string dir = identity::cacheDir(app);
        return dir.empty() ? std::string()
                           : file::join(dir, str::concat({"mattermost/", creds().teamId, ".last"}));
    }
    void rememberLast(ConvRef c) {
        const std::string &id   = convId(c);
        const std::string  path = lastFile();
        if (id.empty() || id == lastId || path.empty())
            return;
        lastId = id;
        model::runInBackground(
            app,
            [path, id] {
                file::makeDirs(file::dirName(path));
                file::writeAtomic(path, id);
            },
            nullptr
        );
    }

    // Sends in flight (a pending copy each).
    struct Send {
        ConvRef               conv  = kNoConv;
        Ts                    local = 0, thread = 0;
        std::string           pendingId;
        Done                  done;
        bool                  settled = false;
        model::UploadJobs::Id job     = 0; // its files going up (the header's job)
    };
    std::vector<std::shared_ptr<Send>> sends;
    model::UploadJobs                  uploads{store};
    int64_t                            lastPendingMs = 0;

    // Typing: who shows (cleared by a timer), and my last signal per conv.
    struct TypingMark {
        ConvRef       conv;
        UserRef       user;
        Ts            thread;
        plat::TimerId timer;
    };
    std::vector<TypingMark>              typing;
    std::unordered_map<ConvRef, int64_t> typingSent;
    std::unordered_map<ConvRef, bool>    readPending; // conv → a view to send
    // conv → when (monotonic ms) it was marked unread here: the server's
    // echo of a view sent before that must not read it again (viewedElsewhere).
    std::unordered_map<ConvRef, int64_t> markedUnreadAt;

    Impl(Backend &owner, model::Store &st, plat::App &a, net::Client &c, std::shared_ptr<Session> s)
        : b(owner), store(st), app(a), client(c), calls(c, owner._creds.server, owner._creds.token),
          session(std::move(s)) {
        calls.onAuthLost = [this] { loseAuth(); };
        Session::Sink k;
        k.event = [this](const json::Value &frame) { event(frame); };
        k.ready = [this](bool again) { socketReady(again); };
        k.down  = [this] {
            if (!pollTimer)
                armPoll();
        };
        k.shown = [this](std::vector<std::string> &ids) {
            if (connected && !authLost)
                for (UserRef u : statusPollUsers(store, active, kStatusRecentPosts))
                    ids.push_back(store.user(u).id);
        };
        k.statuses    = [this](const json::Value &list) { applyStatuses(list); };
        k.mineChanged = [this] {
            if (store.me != kNoUser)
                store.usersChanged(store.me);
        };
        k.announcer = [this](bool on) {
            store.setDirectElsewhere(!on);
            if (connected)
                refreshUnreadThreads(); // its total counts the DMs' threads or not
        };
        k.authLost   = [this] { loseAuth(); };
        sink         = session->add(std::move(k));
        names.userId = [this](std::string_view u) -> std::string {
            const auto it = byName.find(std::string(u));
            return it == byName.end() ? std::string() : store.user(it->second).id;
        };
        names.channel = [this](std::string_view s) -> std::string {
            for (const auto &[ref, name] : slug)
                if (name == s)
                    return store.conversation(ref).id + "|" + name;
            return {};
        };
        names.username = [this](std::string_view id) -> std::string {
            const UserRef u = store.findUser(id);
            return u == kNoUser ? std::string() : store.user(u).name;
        };
        names.channelSlug = [this](std::string_view id) -> std::string {
            const ConvRef c  = store.findConversation(id);
            const auto    it = slug.find(c);
            return it == slug.end() ? std::string() : it->second;
        };
    }

    ~Impl() {
        session->remove(sink);
        *alive = false;
        calls.cancelAll();
        for (plat::TimerId t :
             {pollTimer, readTimer, trimTimer, listsTimer, threadsTimer, resyncTimer})
            if (t)
                app.cancelTimer(t);
        for (const TypingMark &m : typing)
            app.cancelTimer(m.timer);
        for (const PendingDialog &p : pendingDialogs) {
            if (p.timer)
                app.cancelTimer(p.timer);
            if (p.done)
                p.done({}, {});
        }
        transfers.reset();
        for (const auto &d : downloads)
            if (Done done = std::exchange(*d, nullptr))
                done(false, "cancelled");
    }

    const Credentials &creds() const { return b._creds; }

    // ── REST ────────────────────────────────────────────────────────────────
    void api(std::string_view method, std::string path, std::string json, JsonDone done) {
        calls.run(method, std::move(path), std::move(json), std::move(done));
    }
    // A write whose answer only matters when it fails.
    void fire(std::string_view method, std::string path, std::string json = {}) {
        api(method, std::move(path), std::move(json), nullptr);
    }

    void loseAuth() {
        if (authLost)
            return;
        authLost = true;
        session->tokenDead(); // the teams share the token
        if (b.onAuthLost)
            app.post([fn = b.onAuthLost, a = std::weak_ptr<bool>(alive)] {
                if (!a.expired())
                    fn("invalid_auth");
            });
    }

    net::Client &transferClient() {
        if (!transfers)
            transfers = std::make_unique<net::Client>(app);
        return *transfers;
    }

    // ── Ids ─────────────────────────────────────────────────────────────────
    Ts tsFor(const std::string &id, int64_t createAtMs) {
        if (id.empty())
            return 0;
        if (const auto it = tsOf.find(id); it != tsOf.end())
            return it->second;
        Ts ts = createAtMs * 1000;
        while (idOf.count(ts) || pendingAt(ts))
            ++ts;
        tsOf.emplace(id, ts);
        idOf.emplace(ts, id);
        return ts;
    }
    bool pendingAt(Ts ts) const {
        for (const auto &s : sends)
            if (s->local == ts)
                return true;
        return false;
    }
    Ts knownTs(std::string_view id) const {
        const auto it = tsOf.find(std::string(id));
        return it == tsOf.end() ? 0 : it->second;
    }
    const std::string &postId(Ts ts) const {
        static const std::string none;
        const auto               it = idOf.find(ts);
        return it == idOf.end() ? none : it->second;
    }
    const std::string &convId(ConvRef c) const { return store.conversation(c).id; }
    // `done` on a later loop turn (never inside the call that was given it).
    void               later(Done done, bool ok, std::string error) {
        if (done)
            app.post([done = std::move(done),
                      ok,
                      error = std::move(error),
                      a     = std::weak_ptr<bool>(alive)] {
                if (!a.expired())
                    done(ok, error);
            });
    }
    // The roots of these posts known (fetched when not), then `then`: a
    // reply found alone (search, loadMessage) gets its thread's Ts. Bounded.
    void ensureRoots(std::vector<std::string> roots, prim::Fn<void()> then) {
        std::erase_if(roots, [this](const std::string &r) { return r.empty() || knownTs(r); });
        prim::sort(roots.begin(), roots.end());
        roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
        if (roots.size() > 20)
            roots.resize(20);
        if (roots.empty())
            return then();
        auto left = std::make_shared<size_t>(roots.size());
        for (const std::string &r : roots)
            api("GET",
                "/posts/" + r,
                {},
                [this, left, then](const json::Document &d, const std::string &err) {
                    if (err.empty())
                        tsFor(own(d.root()["id"]), d.root()["create_at"].integer());
                    if (--*left == 0)
                        then();
                });
    }
    const std::string &meId() const { return creds().userId; }

    // ── JSON → model ────────────────────────────────────────────────────────
    UserRef mergeUser(json::Value u) {
        model::User x;
        x.id = own(u["id"]);
        if (x.id.empty())
            return kNoUser;
        x.name = own(u["username"]);
        const std::string first(u["first_name"].str()), last(u["last_name"].str());
        x.realName    = std::string(str::trim(str::concat({first, " ", last})));
        x.profileName = own(u["nickname"]);
        if (x.profileName.empty())
            x.profileName = x.name;
        x.title                      = own(u["position"]);
        x.email                      = own(u["email"]);
        x.bot                        = u["is_bot"].boolean();
        x.deleted                    = u["delete_at"].integer() != 0;
        const std::string_view roles = u["roles"].str();
        x.admin                      = roles.find("system_admin") != std::string_view::npos;
        x.avatar                     = str::concat(
            {creds().server,
             "/api/v4/users/",
             x.id,
             "/image?_=",
             str::number(u["last_picture_update"].integer())}
        );
        // The custom status: a JSON string in props.
        if (const std::string_view cs = u["props"]["customStatus"].str(); !cs.empty()) {
            json::Document d;
            if (d.parse(std::string(cs), nullptr)) {
                x.statusEmoji = own(d.root()["emoji"]);
                x.statusText  = own(d.root()["text"]);
                if (const std::string_view exp = d.root()["expires_at"].str(); !exp.empty())
                    x.statusExpiry = base::parseIsoMicros(exp) / 1000000;
            }
        }
        const UserRef prev = store.findUser(x.id);
        if (prev != kNoUser) { // presence comes separately: keep it
            const model::User &p = store.user(prev);
            x.active             = p.active;
            x.dnd                = p.dnd;
        }
        x.resolveName(store.realNames());
        const UserRef ref            = store.addUser(std::move(x));
        byName[store.user(ref).name] = ref;
        return ref;
    }

    model::Message toMessage(json::Value p, Ts *rootOut = nullptr) {
        model::Message m;
        m.ts                        = tsFor(own(p["id"]), p["create_at"].integer());
        m.user                      = store.internUser(p["user_id"].str());
        const std::string_view root = p["root_id"].str();
        if (!root.empty()) {
            m.threadTs = knownTs(root);
            if (rootOut)
                *rootOut = m.threadTs;
        }
        m.edited = p["edit_at"].integer() != 0;
        m.pinned = p["is_pinned"].boolean();
        // Every post of a thread carries the thread's count: a root's only.
        if (root.empty()) {
            // With collapsed threads a root says whether I follow it.
            if (p.has("is_following"))
                noteFollowing(p["id"].str(), p["is_following"].boolean());
            m.replyCount  = uint32_t(std::max<int64_t>(0, p["reply_count"].integer()));
            m.latestReply = p["last_reply_at"].integer() * 1000;
            for (json::Value u : p["participants"])
                if (const std::string_view id = u.isString() ? u.str() : u["id"].str();
                    !id.empty() && m.replyUsers.size() < 5)
                    m.replyUsers.push_back(store.internUser(id));
        }
        m.text = toMrkdwn(p["message"].str(), names);
        if (const auto blocks = claude::markdownBlocks(p["message"].str()); !blocks.empty())
            m.extras().blocks = blocks;

        const std::string_view type = p["type"].str();
        if (type == "system_join_channel" || type == "system_join_team")
            m.extras().subtype = "channel_join";
        else if (type == "system_leave_channel" || type == "system_leave_team")
            m.extras().subtype = "channel_leave";
        const json::Value props = p["props"];
        if (props["from_webhook"].str() == "true" || props["from_bot"].str() == "true") {
            m.extras().subtype   = "bot_message";
            m.extras().botName   = own(props["override_username"]);
            m.extras().botAvatar = own(props["override_icon_url"]);
        }
        // Slack-style attachments (webhooks and integrations post these).
        for (json::Value a : props["attachments"]) {
            model::Attachment at;
            at.color   = own(a["color"]);
            at.pretext = toMrkdwn(a["pretext"].str(), names);
            at.author  = own(a["author_name"]);
            at.title   = own(a["title"]);
            at.link    = own(a["title_link"]);
            at.text    = toMrkdwn(a["text"].str(), names);
            at.footer  = own(a["footer"]);
            at.image   = own(a["image_url"]);
            for (json::Value f : a["fields"])
                at.fields.push_back({own(f["title"]), toMrkdwn(f["value"].str(), names)});
            m.extras().attachments.push_back(std::move(at));
            // Its buttons (interactive message actions), drawn in its card.
            // Menus aren't: their options can't be shown yet.
            const int32_t index = int32_t(m.extra->attachments.size());
            for (json::Value act : a["actions"]) {
                const std::string_view type = act["type"].str(), id = act["id"].str();
                // Only ids the server routes: the id goes into the action's
                // path, so another would reach a different endpoint.
                if ((!type.empty() && type != "button") || id.empty() ||
                    id.find_first_not_of(
                        "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_-"
                    ) != id.npos)
                    continue;
                model::Button bt;
                bt.id                        = std::string(id);
                bt.label                     = own(act["name"]);
                bt.value                     = own(act["cookie"]); // an ephemeral post's
                bt.attachment                = index;
                const std::string_view style = act["style"].str();
                if (style == "primary" || style == "good" || style == "success")
                    bt.style = model::Button::Style::Primary;
                else if (style == "danger")
                    bt.style = model::Button::Style::Danger;
                m.extras().buttons.push_back(std::move(bt));
            }
        }
        const json::Value meta = p["metadata"];
        // Reactions, grouped by emoji in arrival order.
        for (json::Value r : meta["reactions"]) {
            const std::string name = emojiToMsga(r["emoji_name"].str());
            const UserRef     u    = store.internUser(r["user_id"].str());
            auto it = std::find_if(m.reactions.begin(), m.reactions.end(), [&](const auto &x) {
                return x.name == name;
            });
            if (it == m.reactions.end()) {
                m.reactions.push_back({name, 0, {}});
                it = m.reactions.end() - 1;
            }
            it->users.push_back(u);
            it->count = uint32_t(it->users.size());
        }
        for (json::Value f : meta["files"]) {
            model::File file;
            file.id                = own(f["id"]);
            file.name              = own(f["name"]);
            file.mime              = own(f["mime_type"]);
            file.size              = f["size"].integer();
            file.width             = int32_t(f["width"].integer());
            file.height            = int32_t(f["height"].integer());
            file.prettyType        = str::asciiUpper(f["extension"].str());
            const std::string base = str::concat({creds().server, "/api/v4/files/", file.id});
            file.path              = base;
            if (f["has_preview_image"].boolean() && str::startsWith(file.mime, "image/")) {
                file.path     = base + "/preview";
                file.original = base;
            }
            m.extras().files.push_back(std::move(file));
        }
        // Link previews (OpenGraph), and links to an image: the image itself,
        // as Slack's unfurl of one (its size in metadata.images, by URL).
        for (json::Value e : meta["embeds"]) {
            if (e["type"].str() == "image") {
                model::Attachment at;
                at.linkPreview         = true;
                at.link                = own(e["url"]);
                at.image               = at.link;
                const json::Value size = meta["images"][e["url"].str()];
                at.imageWidth          = int32_t(size["width"].integer());
                at.imageHeight         = int32_t(size["height"].integer());
                if (!at.image.empty())
                    m.extras().attachments.push_back(std::move(at));
                continue;
            }
            if (e["type"].str() == "permalink") {
                // A link to another post of this team: the server quotes it
                // (data.post), drawn as Slack's shared-message card.
                const json::Value      d   = e["data"];
                const json::Value      q   = d["post"];
                const std::string_view qid = d["post_id"].str();
                if (!q.exists() || qid.empty())
                    continue;
                model::Attachment at;
                at.linkPreview = true;
                at.msgUnfurl   = true;
                at.channel     = own(d["channel_id"]);
                const std::string team =
                    d["team_name"].str().empty() ? teamName : own(d["team_name"]);
                at.link                    = str::concat({creds().server, "/", team, "/pl/", qid});
                at.ts                      = tsFor(std::string(qid), q["create_at"].integer());
                const std::string_view who = q["user_id"].str();
                if (const model::UserRef u = store.findUser(who); u != kNoUser) {
                    const model::User &x = store.user(u);
                    at.author            = x.displayName.empty() ? x.name : x.displayName;
                    at.authorIcon        = x.avatar;
                    at.app               = x.bot;
                }
                if (at.authorIcon.empty() && !who.empty())
                    at.authorIcon = str::concat({creds().server, "/api/v4/users/", who, "/image"});
                at.text                      = toMrkdwn(q["message"].str(), names);
                // Where it lives, as the server names it: what "Posted in"
                // and the chip say for a channel of another team (this
                // team's Store doesn't have it). A DM or group by its name.
                const std::string_view shown = d["channel_display_name"].str();
                const std::string_view type  = d["channel_type"].str();
                if (!shown.empty())
                    at.place =
                        type == "D" || type == "G" ? std::string(shown) : str::concat({"#", shown});
                // The link itself: a chip ("#channel") like a Slack
                // permalink's, which opens the post by its own link.
                mrkdwn::MessageRef ref;
                ref.host = serverHost(creds().server);
                ref.conv = at.channel;
                ref.ts   = model::formatTs(at.ts);
                if (const Ts root = knownTs(q["root_id"].str()))
                    ref.threadTs = model::formatTs(root);
                ref.url   = at.link;
                ref.place = at.place;
                chipPostLink(m.text, qid, mrkdwn::serviceMessageLink(ref));
                m.extras().attachments.push_back(std::move(at));
                continue;
            }
            if (e["type"].str() != "opengraph")
                continue;
            const json::Value d = e["data"];
            model::Attachment at;
            at.linkPreview        = true;
            at.title              = own(d["title"]);
            at.text               = mrkdwn::escapeEntities(d["description"].str());
            at.link               = own(e["url"]);
            at.service            = own(d["site_name"]);
            const json::Value img = d["images"][0];
            if (img.exists()) {
                at.image = own(img["secure_url"]);
                if (at.image.empty())
                    at.image = own(img["url"]);
                at.imageWidth  = int32_t(img["width"].integer());
                at.imageHeight = int32_t(img["height"].integer());
            }
            if (!at.title.empty() || !at.text.empty())
                m.extras().attachments.push_back(std::move(at));
        }
        return m;
    }

    static bool skipPost(json::Value p) {
        if (p["delete_at"].integer() != 0)
            return true;
        const std::string_view t = p["type"].str();
        return t == "system_ephemeral" || t == "system_combined_user_activity";
    }

    // A channel (+ my membership, when given) as a Conversation.
    model::Conversation toConversation(json::Value ch, json::Value member) {
        model::Conversation c;
        c.id                        = own(ch["id"]);
        const std::string_view type = ch["type"].str();
        c.name                      = own(ch["display_name"]);
        if (c.name.empty())
            c.name = own(ch["name"]);
        c.topic = own(ch["purpose"]);
        if (c.topic.empty())
            c.topic = own(ch["header"]);
        c.kind = type == "P"   ? model::ConvKind::Private
                 : type == "D" ? model::ConvKind::Dm
                 : type == "G" ? model::ConvKind::Group
                               : model::ConvKind::Channel;
        if (c.kind == model::ConvKind::Dm) {
            // "<a>__<b>": the other one (a DM with myself names me twice).
            const std::string_view n     = ch["name"].str();
            const size_t           s     = n.find("__");
            std::string_view       other = n;
            if (s != std::string_view::npos)
                other = n.substr(0, s) == meId() ? n.substr(s + 2) : n.substr(0, s);
            c.dmUser = store.internUser(other);
            c.name   = std::string(other);
            c.member = !hiddenDms.count(std::string(other)); // by user id (direct_channel_show)
        } else if (c.kind == model::ConvKind::Group) {
            c.member = !hiddenDms.count(c.id);
        }
        c.memberCount = uint32_t(std::max<int64_t>(0, ch["member_count"].integer()));
        c.latest      = ch["last_root_post_at"].integer(ch["last_post_at"].integer()) * 1000;
        c.starred     = favorites.count(c.id) > 0;
        if (member.exists()) {
            const json::Value np = member["notify_props"];
            c.muted              = np["mark_unread"].str() == "mention";
            c.notify             = notifyOf(np["desktop"].str());
            c.lastRead           = member["last_viewed_at"].integer() * 1000 + 999;
            const int64_t total =
                ch["total_msg_count_root"].integer(ch["total_msg_count"].integer());
            const int64_t seen = member["msg_count_root"].integer(member["msg_count"].integer());
            c.unread           = uint32_t(std::max<int64_t>(0, total - seen));
            c.mentions         = uint32_t(
                std::max<int64_t>(
                    0, member["mention_count_root"].integer(member["mention_count"].integer())
                )
            );
        }
        return c;
    }

    // A channel of the answer as a Conversation, merged with what the
    // Store already knows of it; false for one this workspace doesn't list.
    bool channelOf(json::Value ch, json::Value member, model::Conversation *out) {
        const std::string_view type = ch["type"].str();
        if (type != "D" && type != "G" && ch["team_id"].str() != creds().teamId)
            return false;
        if (ch["delete_at"].integer() != 0)
            return false;
        model::Conversation c   = toConversation(ch, member);
        const ConvRef       old = store.findConversation(c.id);
        if (old != kNoConv && c.members.empty()) // loaded on their own (loadGroupMembers)
            c.members = store.conversation(old).members;
        if (old != kNoConv && !member.exists()) { // keep what only the membership says
            const model::Conversation &o = store.conversation(old);
            c.muted                      = o.muted;
            c.notify                     = o.notify;
            c.lastRead                   = o.lastRead;
            c.unread                     = o.unread;
            c.mentions                   = o.mentions;
            c.members                    = o.members;
        }
        *out = std::move(c);
        return true;
    }

    // After a channel went into the Store: its URL name, a group DM's members.
    void channelAdded(ConvRef ref, json::Value ch) {
        slug[ref] = own(ch["name"]);
        if (ch["type"].str() == "G" && store.conversation(ref).members.empty())
            loadGroupMembers(ref);
    }

    ConvRef addChannel(json::Value ch, json::Value member) {
        model::Conversation c;
        if (!channelOf(ch, member, &c))
            return kNoConv;
        const ConvRef ref = store.addConversation(std::move(c));
        channelAdded(ref, ch);
        return ref;
    }

    // A public channel of this team I'm not in (a link led there): in the
    // Store as not joined, as the channel browser lists it, so opening a
    // message there joins it first. kNoConv for any other channel.
    ConvRef addUnjoined(json::Value ch) {
        if (const ConvRef known = store.findConversation(ch["id"].str()); known != kNoConv)
            return known;
        model::Conversation c;
        if (ch["type"].str() != "O" || !channelOf(ch, json::Value(), &c))
            return kNoConv;
        c.member          = false;
        const ConvRef ref = store.addConversation(std::move(c));
        channelAdded(ref, ch);
        return ref;
    }

    // ── Links into this team (Backend::resolveLink) ─────────────────────────
    using LinkTarget = model::Backend::LinkTarget;
    using LinkDone   = model::Backend::LinkDone;

    // Channel `id`: the Store's, else fetched and added when I may read it.
    void linkChannel(const std::string &id, prim::Fn<void(ConvRef, const std::string &)> done) {
        if (const ConvRef c = store.findConversation(id); c != kNoConv)
            return done(c, {});
        api("GET",
            "/channels/" + id,
            {},
            [this, done](json::Document &doc, const std::string &err) {
                if (!err.empty())
                    return done(kNoConv, err);
                const ConvRef c = addUnjoined(doc.root());
                done(c, c == kNoConv ? "channel_not_found" : "");
            });
    }
    // Post `p` of channel `c`: its time, and its thread's root's when a reply.
    void linkPostIn(ConvRef c, json::Value p, LinkDone done) {
        LinkTarget t;
        t.conv                 = c;
        t.ts                   = tsFor(own(p["id"]), p["create_at"].integer());
        const std::string root = own(p["root_id"]);
        if (root.empty())
            return done(t, {});
        if ((t.thread = knownTs(root)))
            return done(t, {});
        api("GET",
            "/posts/" + root,
            {},
            [this, root, t, done](json::Document &r, const std::string &e) {
                if (!e.empty())
                    return done({}, e);
                LinkTarget at = t;
                at.thread     = tsFor(root, r.root()["create_at"].integer());
                done(at, {});
            });
    }
    // Post `id`: where it is.
    void linkPost(const std::string &id, LinkDone done) {
        api("GET", "/posts/" + id, {}, [this, done](json::Document &doc, const std::string &err) {
            if (!err.empty())
                return done({}, err);
            auto post = std::make_shared<json::Document>(std::move(doc));
            linkChannel(
                own(post->root()["channel_id"]),
                [this, post, done](ConvRef c, const std::string &e) {
                    if (c == kNoConv)
                        return done({}, e);
                    linkPostIn(c, post->root(), done);
                }
            );
        });
    }
    // The post of channel `chan` msga's older links named by its time `ts`
    // (Store ts: create_at in µs, a same-millisecond one a µs later): the
    // channel's posts read back from the newest, a page at a time, to it.
    void linkPostAt(const std::string &chan, Ts ts, const std::string &before, LinkDone done) {
        std::string path = str::concat({"/channels/", chan, "/posts?per_page=200"});
        if (!before.empty())
            path += "&before=" + before;
        api("GET", path, {}, [this, chan, ts, done](json::Document &doc, const std::string &err) {
            if (!err.empty())
                return done({}, err);
            const int64_t     ms    = ts / 1000;
            const json::Value posts = doc.root()["posts"];
            std::string       hit, oldest;
            int64_t           oldestAt = 0;
            for (json::Value id : doc.root()["order"]) { // newest first
                const int64_t at = posts[id.str()]["create_at"].integer();
                if (at == ms && (tsFor(own(id), at) == ts || hit.empty()))
                    hit = own(id);
                oldest   = own(id);
                oldestAt = at;
            }
            if (!hit.empty())
                return linkPost(hit, done); // its thread's root too
            if (oldest.empty() || oldestAt < ms)
                return done({}, "message_not_found");
            linkPostAt(chan, ts, oldest, done);
        });
    }

    // The channel list joined with the memberships, into the Store at once:
    // one Roster emit, not one per channel (each one a sidebar rebuild).
    // `membersOnly`: skip channels without a membership.
    void addChannels(json::Value channels, json::Value members, bool membersOnly) {
        std::unordered_map<std::string_view, json::Value> memberOf;
        for (json::Value m : members)
            memberOf.emplace(m["channel_id"].str(), m);
        std::vector<model::Conversation> add;
        std::vector<json::Value>         added;
        for (json::Value ch : channels) {
            const auto it = memberOf.find(ch["id"].str());
            if (membersOnly && it == memberOf.end())
                continue;
            model::Conversation c;
            if (!channelOf(ch, it == memberOf.end() ? json::Value() : it->second, &c))
                continue;
            add.push_back(std::move(c));
            added.push_back(ch);
        }
        store.addConversations(std::move(add));
        for (json::Value ch : added)
            if (const ConvRef ref = store.findConversation(ch["id"].str()); ref != kNoConv)
                channelAdded(ref, ch);
    }

    void loadGroupMembers(ConvRef ref) {
        api("GET",
            str::concat({"/channels/", convId(ref), "/members?per_page=50"}),
            {},
            [this, ref](const json::Document &doc, const std::string &err) {
                if (!err.empty())
                    return;
                std::vector<UserRef> users;
                for (json::Value m : doc.root())
                    users.push_back(store.internUser(m["user_id"].str()));
                store.updateConversation(ref, [&](model::Conversation &c) {
                    c.members = std::move(users);
                });
                fetchMissingUsers();
            });
    }

    // The words that mention me without an @ (Settings → Notifications →
    // Keywords that trigger notifications): mention_keys, comma-separated —
    // my username among them by default, its "@name" form a real mention
    // already — and, when first_name is on, my first name as written.
    void applyMentionKeys(json::Value user) {
        const json::Value        np = user["notify_props"];
        std::vector<std::string> anyCase, exact;
        const std::string_view   keys = np["mention_keys"].str();
        size_t                   at   = 0;
        while (at <= keys.size()) {
            const size_t           comma = std::min(keys.find(',', at), keys.size());
            const std::string_view k     = str::trim(keys.substr(at, comma - at));
            if (!k.empty() && k.front() != '@')
                anyCase.emplace_back(k);
            at = comma + 1;
        }
        if (np["first_name"].str() == "true" && !user["first_name"].str().empty())
            exact.emplace_back(user["first_name"].str());
        store.setMentionKeywords(std::move(anyCase), std::move(exact));
    }

    // ── Connect ─────────────────────────────────────────────────────────────
    void connect(Done done) {
        api("GET",
            "/users/me",
            {},
            [this, done](const json::Document &doc, const std::string &err) {
                if (!err.empty())
                    return done ? done(false, err) : void();
                const UserRef me = mergeUser(doc.root());
                store.me         = me;
                applyMentionKeys(doc.root());
                loadWorkspace(done);
            });
    }

    struct Boot {
        json::Document team, channels, members, prefs, config;
        int            left = 5;
        std::string    error;
        Done           done;
    };

    void loadWorkspace(Done done) {
        auto boot              = std::make_shared<Boot>();
        boot->done             = std::move(done);
        const std::string t    = creds().teamId;
        // Each answer is kept (moved out of the call); the workspace is
        // built once all four are in.
        const auto        keep = [this, boot](json::Document Boot::*field) {
            return [this, boot, field](json::Document &doc, const std::string &err) {
                if (!err.empty()) {
                    if (boot->error.empty())
                        boot->error = err;
                } else {
                    (*boot).*field = std::move(doc);
                }
                if (--boot->left == 0)
                    booted(*boot);
            };
        };
        api("GET", "/teams/" + t, {}, keep(&Boot::team));
        api("GET", str::concat({"/users/me/teams/", t, "/channels"}), {}, keep(&Boot::channels));
        api("GET",
            str::concat({"/users/me/teams/", t, "/channels/members"}),
            {},
            keep(&Boot::members));
        api("GET", "/users/me/preferences", {}, keep(&Boot::prefs));
        // The server's settings for clients (the collapsed-threads mode). A
        // failure is no failed boot: the mode then counts as unsaid.
        api("GET",
            "/config/client?format=old",
            {},
            [this, boot](json::Document &doc, const std::string &err) {
                if (err.empty())
                    boot->config = std::move(doc);
                if (--boot->left == 0)
                    booted(*boot);
            });
    }

    void applyPrefs(json::Value list) {
        for (json::Value p : list) {
            const std::string_view cat = p["category"].str();
            const std::string      name(p["name"].str());
            const bool             on = p["value"].str() == "true";
            if (cat == "favorite_channel")
                on ? (void)favorites.insert(name) : (void)favorites.erase(name);
            else if (cat == "direct_channel_show" || cat == "group_channel_show")
                on ? (void)hiddenDms.erase(name) : (void)hiddenDms.insert(name);
            else if (cat == "display_settings" && name == "collapsed_reply_threads")
                crtPref = own(p["value"]);
        }
    }

    void booted(Boot &boot) {
        Done done = std::move(boot.done);
        if (!boot.error.empty()) {
            if (done)
                done(false, boot.error);
            return;
        }
        const json::Value team = boot.team.root();
        store.workspaceId      = creds().teamId;
        store.workspaceName    = own(team["display_name"]);
        teamName               = own(team["name"]);
        store.workspaceUrl     = str::concat({creds().server, "/", teamName, "/"});
        crtMode                = own(boot.config.root()["CollapsedThreads"]);
        customEmoji            = boot.config.root()["EnableCustomEmoji"].str() == "true";
        // The team's picture, when it has one: its update time in the URL, so
        // a new picture is a new download (Accounts caches it by URL). A
        // removed one (0) drops the cached copy shown before connecting.
        if (const int64_t at = team["last_team_icon_update"].integer(); at > 0)
            store.workspaceIcon = str::concat(
                {creds().server, "/api/v4/teams/", creds().teamId, "/image?_=", str::number(at)}
            );
        else
            store.workspaceIcon.clear();
        applyPrefs(boot.prefs.root());
        crtSync();

        addChannels(boot.channels.root(), boot.members.root(), false);
        dropUnlisted(boot.channels.root());
        connected = true;
        session->setStatusesOn(boot.config.root()["EnableUserStatuses"].str() != "false");
        if (done)
            done(true, {});
        // Lists under a day old (the cache's) stand in: only the people
        // they lack, and everyone's status, which is never cached.
        if (fresh(usersAt)) {
            fetchMissingUsers();
            loadStatuses();
        } else if (!usersLoading) { // a reconnect while it still pages: it ends that
            loadUsers(0);
        }
        if (!fresh(emojiAt) && !emojiLoading)
            loadEmoji(0);
        armListsRefresh();
        loadCommands();
        refreshUnreadThreads();
        session->start();    // its statuses come now or once the users page in
        if (session->live()) // another team's socket, up already
            stopPoll();
        if (!trimTimer)
            trimTimer = app.addTimer(kTrimMs, true, [this] { trimHistory(); });
    }

    // Channels I'm in that my list no longer has (left or removed while
    // msga was closed or the socket down: a cached sidebar would keep them).
    void dropUnlisted(json::Value channels) {
        std::unordered_set<std::string_view> listed;
        for (json::Value ch : channels)
            if (ch["delete_at"].integer() == 0)
                listed.insert(ch["id"].str());
        for (ConvRef c = 0; c < store.conversationCount(); ++c) {
            const model::Conversation &x = store.conversation(c);
            if (x.member && !listed.count(x.id))
                store.updateConversation(c, [](model::Conversation &y) { y.member = false; });
        }
    }

    // A run of days would keep every post that arrived for every channel:
    // what no view shows goes back to the newest page, and so do the ids of
    // the posts that went (a post seen again is mapped anew).
    void trimHistory() {
        std::vector<std::pair<ConvRef, Ts>> dropped;
        store.trimIdleHistory(base::nowMicros() - kTrimQuietUs, &dropped);
        for (const auto &d : dropped)
            if (const auto it = idOf.find(d.second); it != idOf.end()) {
                tsOf.erase(it->second);
                idOf.erase(it);
            }
    }

    void loadUsers(int page) {
        usersLoading = true;
        api("GET",
            str::concat(
                {"/users?in_team=",
                 creds().teamId,
                 "&per_page=",
                 str::number(kUserPage),
                 "&page=",
                 str::number(page)}
            ),
            {},
            [this, page](const json::Document &doc, const std::string &err) {
                if (!err.empty()) {
                    usersLoading = false;
                    return;
                }
                size_t n = 0;
                for (json::Value u : doc.root()) {
                    mergeUser(u);
                    ++n;
                }
                store.usersTouched();
                if (n == size_t(kUserPage) && page < 50)
                    return loadUsers(page + 1);
                usersLoading = false;
                usersAt      = base::nowSecs();
                extrasChanged();
                fetchMissingUsers();
                loadStatuses();
            });
    }

    // Placeholders (DM partners from other teams, reactors…): users/ids,
    // one request at a time, each id asked once (one the server won't show
    // stays a placeholder rather than being asked for again and again).
    std::unordered_set<std::string> usersAsked;
    bool                            usersInFlight = false, usersAgain = false;
    void                            fetchMissingUsers() {
        if (usersInFlight) {
            usersAgain = true;
            return;
        }
        json::Writer w;
        w.beginArray();
        int n = 0;
        for (UserRef u = 0; u < store.userCount() && n < 200; ++u) {
            const model::User &x = store.user(u);
            if (x.placeholder && !x.id.empty() && usersAsked.insert(x.id).second) {
                w.value(x.id);
                ++n;
            }
        }
        w.endArray();
        if (!n)
            return;
        usersInFlight = true;
        api("POST",
            "/users/ids",
            w.take(),
            [this](const json::Document &doc, const std::string &err) {
                usersInFlight = false;
                if (err.empty()) {
                    for (json::Value u : doc.root())
                        mergeUser(u);
                    store.usersTouched();
                }
                if (std::exchange(usersAgain, false))
                    fetchMissingUsers();
            });
    }

    // Everyone's status (a connect: never cached), in one request: the
    // server takes any number.
    void loadStatuses() {
        std::vector<std::string> all;
        for (UserRef u = 0; u < store.userCount(); ++u)
            if (!store.user(u).id.empty())
                all.push_back(store.user(u).id);
        session->fetchStatuses(all, all.size());
    }
    // A users/status/ids answer (any team's: the session's): one Users emit
    // for one that changed any.
    void applyStatuses(const json::Value &list) {
        bool changed = false;
        for (json::Value s : list)
            changed |= setStatus(s["user_id"].str(), s["status"].str(), false);
        if (changed)
            store.usersChanged();
    }

    // Whether the user's dot changed; `notify`: emit Users for it then.
    bool setStatus(std::string_view userId, std::string_view status, bool notify) {
        const UserRef u = store.findUser(userId);
        if (u == kNoUser)
            return false;
        model::User &x      = store.user(u);
        const bool   active = status == "online" || status == "dnd", dnd = status == "dnd";
        if (x.active == active && x.dnd == dnd)
            return false;
        x.active = active;
        x.dnd    = dnd;
        if (notify)
            store.usersChanged(u);
        return true;
    }

    void loadEmoji(int page) {
        emojiLoading = true;
        api("GET",
            str::concat({"/emoji?per_page=200&sort=name&page=", str::number(page)}),
            {},
            [this, page](const json::Document &doc, const std::string &err) {
                if (!err.empty()) {
                    emojiLoading = false;
                    return;
                }
                size_t n = 0;
                for (json::Value e : doc.root()) {
                    addEmoji(e);
                    ++n;
                }
                if (cache)
                    cache->emojiChanged();
                if (n == 200 && page < 20)
                    return loadEmoji(page + 1);
                emojiLoading = false;
                emojiAt      = base::nowSecs();
                extrasChanged();
            });
    }
    void addEmoji(json::Value e) {
        const std::string name(e["name"].str()), id(e["id"].str());
        if (!name.empty() && !id.empty())
            store.setCustomEmoji(
                name, str::concat({creds().server, "/api/v4/emoji/", id, "/image"})
            );
    }

    // ── Slash commands ──────────────────────────────────────────────────────
    // The team's commands as the server lists them (its built-ins and the
    // integrations'), all run by the server (commands/execute). Until the
    // list is in, the built-ins people type most.
    std::vector<Command> serverCmds;
    uint64_t             cmdRev = 1;

    // ── A command's dialog ───────────────────────────────────────────────
    // commands/execute's trigger_id, until its open_dialog (or the timeout).
    struct PendingDialog {
        std::string              triggerId;
        model::Backend::FormDone done;
        plat::TimerId            timer = 0;
        ConvRef                  conv  = kNoConv;
    };
    std::vector<PendingDialog> pendingDialogs;
    // An open_dialog that raced ahead of the commands/execute answer naming
    // its trigger_id — kept in case that answer is still in flight, as
    // Mattermost's own web app does. Only the latest is worth keeping: two
    // commands racing their own dialogs at once isn't a real scenario, and
    // overwriting instead of queuing means a dialog nothing ever claims
    // can't build up here.
    struct EarlyDialog {
        std::string triggerId, url, dialogJson;
    };
    std::optional<EarlyDialog> earlyDialog;
    // What its submit (or close) needs, by the synthetic Form::id handed to
    // the Shell (a dialog carries no id of its own): one entry per open
    // dialog, erased once submitted or closed.
    struct DialogInfo {
        std::string url, callbackId, state, channelId, teamId;
        bool        notifyOnCancel = false;
    };
    std::unordered_map<std::string, DialogInfo> openDialogs;
    uint64_t                                    dialogSeq = 0;

    // actions/dialogs/submit's shared fields: a real submit and a
    // notify_on_cancel close both send these, only "submission" or
    // "cancelled" differs.
    static void writeDialogEnvelope(json::Writer &w, const DialogInfo &info) {
        w.key("url").value(info.url);
        w.key("channel_id").value(info.channelId);
        w.key("team_id").value(info.teamId);
        w.key("callback_id").value(info.callbackId);
        w.key("state").value(info.state);
    }

    // Resolves a pending dialog wait once its open_dialog is in hand (from
    // onOpenDialog, or an EarlyDialog that beat commands/execute's answer).
    void resolveDialog(
        model::Backend::FormDone done,
        ConvRef                  conv,
        const std::string       &url,
        const std::string       &dialogJson
    ) {
        json::Document doc;
        if (!doc.parse(dialogJson, nullptr)) {
            LOG_WARN("mattermost", "open_dialog: its dialog didn't parse as JSON");
            if (done)
                done({}, {});
            return;
        }
        const json::Value root = doc.root();
        model::Form       form = toDialogForm(root);
        form.id                = str::concat({"mm-dialog-", str::number(int64_t(++dialogSeq))});
        DialogInfo info;
        info.url            = url;
        info.callbackId     = own(root["callback_id"]);
        info.state          = own(root["state"]);
        info.notifyOnCancel = root["notify_on_cancel"].boolean();
        info.teamId         = creds().teamId;
        if (conv < store.conversationCount())
            info.channelId = store.conversation(conv).id;
        openDialogs[form.id] = std::move(info);
        if (done)
            done(std::move(form), {});
    }
    // Finds and removes a pending wait by its trigger_id — shared by
    // onOpenDialog and the wait's own timeout. cancelTimer: false from
    // inside that very timer's own firing (it's already gone; cancelling
    // it here would be a pointless self-cancel), true from onOpenDialog,
    // which found the wait still armed and must stop it from firing late.
    std::optional<PendingDialog>
    takePendingDialog(const std::string &triggerId, bool cancelTimer = true) {
        for (size_t i = 0; i < pendingDialogs.size(); ++i) {
            if (pendingDialogs[i].triggerId != triggerId)
                continue;
            PendingDialog p = std::move(pendingDialogs[i]);
            pendingDialogs.erase(pendingDialogs.begin() + long(i));
            if (cancelTimer && p.timer)
                app.cancelTimer(p.timer);
            return p;
        }
        return std::nullopt;
    }
    void onOpenDialog(const json::Value &data) {
        const std::string triggerId(data["trigger_id"].str());
        std::string       dialogJson(data["dialog"].str());
        const std::string url(data["url"].str());
        if (triggerId.empty() || dialogJson.empty())
            return;
        if (auto p = takePendingDialog(triggerId)) {
            resolveDialog(std::move(p->done), p->conv, url, dialogJson);
            return;
        }
        earlyDialog = EarlyDialog{triggerId, url, std::move(dialogJson)};
    }
    // runLocalCommand's chat.command-equivalent answer names a trigger_id:
    // waits for its dialog (already caught in earlyDialog, or still to
    // come as open_dialog within kDialogWaitMs) and answers `done` either
    // way, exactly once.
    void awaitDialog(const std::string &triggerId, ConvRef conv, model::Backend::FormDone done) {
        if (earlyDialog && earlyDialog->triggerId == triggerId) {
            EarlyDialog e = std::move(*earlyDialog);
            earlyDialog.reset();
            resolveDialog(std::move(done), conv, e.url, e.dialogJson);
            return;
        }
        PendingDialog p;
        p.triggerId = triggerId;
        p.done      = std::move(done);
        p.conv      = conv;
        p.timer     = app.addTimer(kDialogWaitMs, false, [this, triggerId] {
            if (auto x = takePendingDialog(triggerId, false); x && x->done)
                x->done({}, {});
        });
        pendingDialogs.push_back(std::move(p));
    }
    // Built-ins that only the web app can do something with.
    static bool webOnly(std::string_view t) {
        for (const char *w :
             {"settings",
              "shortcuts",
              "logout",
              "marketplace",
              "expand",
              "collapse",
              "mobile-logs",
              "call",
              "search"})
            if (t == w)
                return true;
        return false;
    }
    void loadCommands() {
        api("GET",
            str::concat({"/teams/", creds().teamId, "/commands/autocomplete"}),
            {},
            [this](const json::Document &doc, const std::string &err) {
                if (!err.empty())
                    return;
                std::vector<Command> list;
                for (json::Value c : doc.root()) {
                    const std::string_view trigger = c["trigger"].str();
                    if (trigger.empty() || webOnly(trigger) || c["delete_at"].integer() != 0)
                        continue;
                    Command x;
                    x.name   = std::string(trigger);
                    x.desc   = own(c["auto_complete_desc"]);
                    x.usage  = own(c["auto_complete_hint"]);
                    x.local  = true; // runLocalCommand hands it to the server
                    x.source = c["creator_id"].str().empty() ? std::string("Mattermost")
                                                             : own(c["display_name"]);
                    list.push_back(std::move(x));
                }
                prim::sort(list.begin(), list.end(), [](const Command &x, const Command &y) {
                    return x.name < y.name;
                });
                serverCmds = std::move(list);
                ++cmdRev;
                if (b.onCommandsChanged)
                    b.onCommandsChanged();
            });
    }
    std::vector<Command> commands() const {
        if (!serverCmds.empty())
            return serverCmds;
        std::vector<Command> fallback;
        for (const char *n :
             {"away",
              "dnd",
              "echo",
              "groupmsg",
              "header",
              "invite",
              "join",
              "kick",
              "leave",
              "me",
              "msg",
              "mute",
              "offline",
              "online",
              "purpose",
              "rename",
              "shrug",
              "status"}) {
            Command x;
            x.name   = n;
            x.local  = true;
            x.source = "Mattermost";
            fallback.push_back(std::move(x));
        }
        return fallback;
    }

    // What the server says only to me (a command's answer, a plugin's
    // prompt): an "ephemeral" post, shown in the conversation and kept
    // nowhere (gone after a restart, as in Mattermost's own apps). Its id is
    // kept: a button on it is pressed by it, and the plugin edits or deletes
    // it by it (post_edited, post_deleted).
    static bool isEphemeral(json::Value p) { return p["type"].str() == "system_ephemeral"; }
    void        showEphemeral(json::Value p) {
        const ConvRef c = convOfPost(p);
        if (c == kNoConv)
            return;
        const std::string id = own(p["id"]);
        const Ts          ts = knownTs(id);
        if (ts && store.findMessage(c, ts)) // sent again: as an edit
            return updateEphemeral(c, ts, p);
        if (!id.empty()) {
            if (!ts) {
                const Ts local = nextLocalTs(c);
                tsOf.emplace(id, local);
                idOf.emplace(local, id);
            }
            ephemeralConv[id] = c;
        }
        model::Message m = ephemeralMessage(p);
        if (m.ts == 0)
            m.ts = nextLocalTs(c);
        if (blank(m))
            return;
        const bool reply = m.isReply();
        const Ts   at    = m.ts;
        store.addMessage(c, std::move(m));
        if (!reply) // seen as it appears: no unread badge for it
            store.markRead(c, at);
    }
    // An ephemeral post as a message from the app (or from Mattermost, when
    // the server says it as me or as no one).
    model::Message ephemeralMessage(json::Value p) {
        model::Message         m    = toMessage(p);
        const std::string_view user = p["user_id"].str();
        if (user.empty() || user == meId())
            m.user = model::kNoUser;
        m.edited           = false;
        m.extras().subtype = "bot_message";
        if (m.extra->botName.empty() && m.user == model::kNoUser)
            m.extra->botName = "Mattermost";
        return m;
    }
    void updateEphemeral(ConvRef c, Ts ts, json::Value p) {
        model::Message m = ephemeralMessage(p);
        if (blank(m)) {
            store.removeMessage(c, ts);
            ephemeralConv.erase(std::string(p["id"].str()));
            return;
        }
        store.updateMessage(c, ts, [&](model::Message &x) {
            m.ts       = x.ts;
            m.threadTs = x.threadTs;
            x          = std::move(m);
        });
    }
    static bool blank(const model::Message &m) {
        return str::trim(m.text).empty() &&
               (!m.extra || (m.extra->attachments.empty() && m.extra->files.empty()));
    }

    // ── History ─────────────────────────────────────────────────────────────
    // A page answer: roots only (CRT); replies of a server without
    // collapsed threads are left to their threads.
    std::vector<model::Message> pageOf(const json::Document &doc, bool rootsOnly) {
        std::vector<model::Message>                       page;
        // Indexed once: Value's [i] and [key] walk from the first element.
        std::unordered_map<std::string_view, json::Value> posts;
        for (json::Value p : doc.root()["posts"])
            posts.emplace(p.key(), p);
        std::vector<json::Value> order;
        for (json::Value id : doc.root()["order"])
            order.push_back(id);
        // Oldest first, so a thread's root has its ts before its replies.
        for (size_t i = order.size(); i-- > 0;) {
            const auto it = posts.find(order[i].str());
            if (it == posts.end())
                continue;
            const json::Value p = it->second;
            if (skipPost(p))
                continue;
            if (rootsOnly && !p["root_id"].str().empty())
                continue;
            page.push_back(toMessage(p));
        }
        return page;
    }

    void loadHistory(ConvRef conv, Ts before, Done done) {
        fetchPage(conv, before, [done = std::move(done)](bool ok, const std::string &err, Ts) {
            if (done)
                done(ok, err);
        });
    }

    // A page of the channel: the newest, or the one before `before`. `done`
    // hears its oldest post's time when there may be more behind it, else 0.
    using PageDone = prim::Fn<void(bool ok, const std::string &err, Ts oldest)>;
    void fetchPage(ConvRef conv, Ts before, PageDone done) {
        const auto refuse = [&](bool ok, const char *why) {
            later(
                [done = std::move(done)](bool ok, const std::string &e) { done(ok, e, 0); }, ok, why
            );
        };
        if (conv >= store.conversationCount())
            return refuse(false, "channel_not_found");
        std::string path = str::concat(
            {"/channels/",
             convId(conv),
             "/posts?per_page=",
             str::number(kPageSize),
             "&collapsedThreads=true&collapsedThreadsExtended=false"}
        );
        if (before) {
            const std::string &id = postId(before);
            if (id.empty()) { // not a post of the server's: nothing older to ask for
                store.updateConversation(conv, [](model::Conversation &c) {
                    c.hasMoreBefore = false;
                });
                return refuse(true, "");
            }
            path += "&before=" + id;
        }
        // The newest page of one that held nothing leaves no hole behind it.
        const bool     whole = !before && store.conversation(conv).messages.empty();
        const uint32_t asked = gaps;
        api("GET",
            std::move(path),
            {},
            [this, conv, before, whole, asked, done = std::move(done)](
                const json::Document &doc, const std::string &err
            ) {
                if (!err.empty())
                    return done(false, err, 0);
                std::vector<model::Message> page = pageOf(doc, true);
                const bool more   = before ? !doc.root()["prev_post_id"].str().empty() ||
                                                 doc.root()["order"].size() >= size_t(kPageSize)
                                           : doc.root()["order"].size() >= size_t(kPageSize);
                Ts         oldest = 0;
                if (more)
                    for (const model::Message &m : page)
                        oldest = oldest ? std::min(oldest, m.ts) : m.ts;
                store.addPage(conv, std::move(page));
                if (whole)
                    headOf[conv] = asked;
                store.updateConversation(conv, [more](model::Conversation &c) {
                    c.hasMoreBefore = more;
                });
                fetchMissingUsers();
                done(true, {}, oldest);
            });
    }

    void loadThread(ConvRef conv, Ts root, Done done) {
        const std::string &id = postId(root);
        if (id.empty())
            return later(std::move(done), false, "thread_not_found");
        api("GET",
            str::concat({"/posts/", id, "/thread?collapsedThreads=true"}),
            {},
            [this, conv, root, done](const json::Document &doc, const std::string &err) {
                if (!err.empty())
                    return done ? done(false, err) : void();
                std::vector<model::Message> all = pageOf(doc, false), replies;
                for (model::Message &m : all) {
                    if (m.ts == root)
                        store.setThreadRoot(conv, std::move(m));
                    else {
                        m.threadTs = root;
                        replies.push_back(std::move(m));
                    }
                }
                store.addPage(conv, std::move(replies));
                fetchMissingUsers();
                if (done)
                    done(true, {});
            });
    }

    // ── Threads (collapsed reply threads) ───────────────────────────────────
    // The server keeps which threads I follow and my read mark in each, per
    // team; the team that carries DMs counts their threads too.
    std::string threadsPath() const {
        return str::concat({"/users/me/teams/", creds().teamId, "/threads"});
    }
    std::string threadPath(std::string_view rootId) const {
        return str::concat({threadsPath(), "/", rootId});
    }
    // The unread-thread total: the DMs' threads count where they're announced.
    const char *dmFilter() const { return store.directElsewhere() ? "&excludeDirect=true" : ""; }

    // Collapsed threads on for me, as Mattermost's own clients decide it.
    // Off, the workspace works as it did before the Threads page: no
    // Threads entry, no thread read marks, following or unread total, and
    // no call to the threads API. Replies still stay under their root (the
    // channel's history is always asked for collapsed): Mattermost's off
    // mode shows every reply in the channel too, which msga's Store, filing
    // a reply only under its thread, doesn't do.
    bool crtOn() const {
        if (crtMode == "always_on")
            return true;
        if (crtMode == "disabled")
            return false;
        if (crtMode == "default_off")
            return crtPref == "on";
        return crtPref != "off"; // default_on, or a server that didn't say
    }
    // After the mode or my preference may have changed: the sidebar is
    // rebuilt when it flips (its Threads entry comes or goes).
    void crtSync() {
        const bool on = crtOn();
        if (on == crtShown)
            return;
        crtShown = on;
        store.capabilitiesChanged();
        if (on)
            refreshUnreadThreads();
        else {
            store.setUnreadThreads(0);
            store.setUnreadThreadMentions(0);
        }
    }

    void noteFollowing(std::string_view rootId, bool on) {
        if (rootId.empty())
            return;
        on ? (void)followed.emplace(rootId) : (void)followed.erase(std::string(rootId));
    }
    bool following(Ts root) const {
        const std::string &id = postId(root);
        return crtOn() && !id.empty() && followed.count(id);
    }

    // The Threads entry's unread state: the server's count of followed
    // threads with unread replies, asked for again shortly after anything
    // that may change it (several changes, one request). totalsOnly alone:
    // with threadsOnly too the server answers 400 ("mutually exclusive").
    void refreshUnreadThreads() {
        if (threadsTimer || !crtOn())
            return;
        threadsTimer = app.addTimer(kThreadsTotalsDelayMs, false, [this] {
            threadsTimer = 0;
            api("GET",
                str::concat({threadsPath(), "?totalsOnly=true", dmFilter()}),
                {},
                [this](const json::Document &doc, const std::string &err) {
                    if (!err.empty() || !crtOn()) // still on when it answered
                        return;
                    // Mentions in threads: not in the channels' counts
                    // (mention_count_root), so counted here.
                    const int threads  = int(doc.root()["total_unread_threads"].integer());
                    const int mentions = int(doc.root()["total_unread_mentions"].integer());
                    if (threads != store.unreadThreads() ||
                        mentions != store.unreadThreadMentions())
                        LOG_INFO(
                            "mattermost", "threads: %d unread, %d mentions", threads, mentions
                        );
                    store.setUnreadThreads(threads);
                    store.setUnreadThreadMentions(mentions);
                });
        });
    }

    // The socket's thread events (sent only to me, about my threads).
    void onThreadEvent(std::string_view ev, json::Value data, std::string_view chId) {
        if (ev == "thread_follow_changed") {
            noteFollowing(data["thread_id"].str(), data["state"].boolean());
        } else if (ev == "thread_read_changed") {
            // Read elsewhere (another client): the panel and page follow.
            const std::string_view id   = data["thread_id"].str();
            const Ts               root = knownTs(id);
            const int64_t          at   = data["timestamp"].integer();
            LOG_INFO(
                "mattermost",
                "thread %.*s read elsewhere to %lld (%lld unread, %lld mentions)",
                int(id.size()),
                id.data(),
                (long long)at,
                (long long)data["unread_replies"].integer(),
                (long long)data["unread_mentions"].integer()
            );
            // The server's mark, also one moved back ("Mark unread"
            // elsewhere): a later read here is sent again.
            if (!id.empty() && at > 0)
                threadReadSent[std::string(id)] = at;
            std::string_view ch = data["channel_id"].str();
            if (ch.empty())
                ch = chId;
            const ConvRef c = store.findConversation(ch);
            if (root && at > 0 && c != kNoConv)
                store.threadRead(c, root, at * 1000 + 999);
        } else if (ev == "thread_updated") {
            json::Document t;
            if (t.parse(std::string(data["thread"].str()), nullptr) && t.root().has("is_following"))
                noteFollowing(t.root()["id"].str(), t.root()["is_following"].boolean());
        }
        refreshUnreadThreads();
    }

    // One page of the Threads page: the followed threads, newest activity
    // first, then each one's last replies (a call per thread; the feed has
    // none), in the feed's order.
    void loadThreadsView(std::string cursor, ThreadsViewDone done) {
        if (!crtOn()) { // no Threads entry then; a page left open gets nothing
            app.post([done = std::move(done), a = std::weak_ptr<bool>(alive)] {
                if (!a.expired() && done)
                    done(false, {});
            });
            return;
        }
        std::string path = str::concat(
            {threadsPath(), "?per_page=", str::number(kThreadsPageSize), "&deleted=false"}
        );
        if (!cursor.empty())
            path += "&before=" + cursor;
        api("GET",
            std::move(path),
            {},
            [this, done = std::move(done)](const json::Document &doc, const std::string &err) {
                if (!err.empty()) {
                    ThreadsView failed;
                    failed.error = err;
                    if (done)
                        done(false, std::move(failed));
                    return;
                }
                struct Acc {
                    ThreadsView     page;
                    size_t          pending = 0;
                    ThreadsViewDone done;
                };
                auto              acc  = std::make_shared<Acc>();
                const json::Value list = doc.root()["threads"];
                acc->done              = std::move(done);
                acc->page.hasMore      = list.size() >= size_t(kThreadsPageSize);
                std::vector<std::pair<std::string, int64_t>> wanted; // root id, last reply (ms)
                for (json::Value t : list) {
                    const std::string id(t["id"].str());
                    acc->page.nextCursor = id;
                    noteFollowing(id, true);
                    const json::Value post = t["post"];
                    const ConvRef     conv = convOfPost(post);
                    if (conv == kNoConv || skipPost(post))
                        continue;
                    FollowedThread f;
                    f.conv             = conv;
                    f.root             = toMessage(post);
                    // The thread's own counts are the live ones.
                    f.root.replyCount  = uint32_t(std::max<int64_t>(0, t["reply_count"].integer()));
                    f.root.latestReply = t["last_reply_at"].integer() * 1000;
                    f.root.replyUsers.clear();
                    for (json::Value u : t["participants"])
                        if (const std::string_view uid = u.isString() ? u.str() : u["id"].str();
                            !uid.empty() && f.root.replyUsers.size() < 5)
                            f.root.replyUsers.push_back(store.internUser(uid));
                    const int64_t viewed = t["last_viewed_at"].integer();
                    f.lastRead           = viewed > 0 ? viewed * 1000 + 999 : 0;
                    acc->page.totalUnreadReplies += int(t["unread_replies"].integer());
                    acc->page.threads.push_back(std::move(f));
                    wanted.emplace_back(id, t["last_reply_at"].integer());
                }
                if (wanted.empty()) {
                    if (acc->done)
                        acc->done(true, std::move(acc->page));
                    return;
                }
                acc->pending = wanted.size();
                for (size_t i = 0; i < wanted.size(); ++i)
                    loadLatestReplies(
                        wanted[i].first,
                        wanted[i].second,
                        [this, acc, i](auto replies, model::Message *full) {
                            FollowedThread &f = acc->page.threads[i];
                            f.latestReplies   = std::move(replies);
                            // The thread call's root has its metadata (the
                            // threads list's doesn't): link previews and
                            // permalink chips. The list's counts stay.
                            if (full) {
                                full->replyCount  = f.root.replyCount;
                                full->latestReply = f.root.latestReply;
                                full->replyUsers  = std::move(f.root.replyUsers);
                                f.root            = std::move(*full);
                            }
                            if (--acc->pending)
                                return;
                            fetchMissingUsers();
                            if (acc->done)
                                acc->done(true, std::move(acc->page));
                        }
                    );
            });
    }

    // A thread's last few replies, oldest first (none if the call fails),
    // and its root as that call sends it (null: not among them).
    // Asked as the newest page before the last reply; a server that ignores
    // the paging sends the whole thread, cut here the same way.
    void loadLatestReplies(
        const std::string                                            &rootId,
        int64_t                                                       lastReplyMs,
        prim::Fn<void(std::vector<model::Message>, model::Message *)> done
    ) {
        api("GET",
            str::concat(
                {"/posts/",
                 rootId,
                 "/thread?collapsedThreads=true&direction=up&perPage=",
                 str::number(kThreadCardReplies),
                 "&fromCreateAt=",
                 str::number(lastReplyMs + 1)}
            ),
            {},
            [this,
             rootId,
             done = std::move(done)](const json::Document &doc, const std::string &err) {
                std::vector<model::Message>   replies;
                std::optional<model::Message> full;
                if (err.empty()) {
                    const Ts root = knownTs(rootId);
                    for (model::Message &m : pageOf(doc, false))
                        if (m.ts != root) {
                            m.threadTs = root;
                            replies.push_back(std::move(m));
                        } else {
                            full = std::move(m);
                        }
                    prim::sort(replies.begin(), replies.end(), [](const auto &a, const auto &b) {
                        return a.ts < b.ts;
                    });
                    if (replies.size() > size_t(kThreadCardReplies))
                        replies.erase(replies.begin(), replies.end() - kThreadCardReplies);
                }
                done(std::move(replies), full ? &*full : nullptr);
            });
    }

    // My read mark in a thread moves up to ts (never back: that is
    // markThreadUnread), and the server is told once per new mark.
    void markThreadRead(ConvRef conv, Ts root, Ts ts) {
        if (conv >= store.conversationCount() || !root || ts <= 0)
            return;
        store.threadRead(conv, root, ts);
        const std::string &id = postId(root);
        // Just past the message read: the server counts a mention at the
        // mark itself as still unread (replies there as read), so a mark at
        // the last reply's own time left its mention on the badge for good.
        // Mattermost's clients mark with the time now, always later.
        const int64_t      ms = ts / 1000 + 1;
        if (!crtOn() || id.empty())
            return;
        if (threadReadSent[id] >= ms) {
            LOG_INFO(
                "mattermost",
                "thread %s read to %lld: already sent (%lld)",
                id.c_str(),
                (long long)ms,
                (long long)threadReadSent[id]
            );
            return;
        }
        threadReadSent[id] = ms;
        LOG_INFO("mattermost", "thread %s read to %lld", id.c_str(), (long long)ms);
        api("PUT",
            str::concat({threadPath(id), "/read/", str::number(ms)}),
            {},
            [this, id = std::string(id)](const json::Document &, const std::string &err) {
                if (!err.empty()) {
                    // Not sent after all: a later look sends it again.
                    LOG_WARN("mattermost", "thread %s read: %s", id.c_str(), err.c_str());
                    threadReadSent.erase(id);
                    return;
                }
                refreshUnreadThreads();
            });
    }

    // One call for all of them; the Threads entry and its mentions go dark
    // before the answer, and the server's totals settle it after.
    void markAllThreadsRead(prim::Fn<void(bool ok)> done) {
        if (!crtOn()) {
            if (done)
                done(false);
            return;
        }
        store.setUnreadThreads(0);
        store.setUnreadThreadMentions(0);
        api("PUT",
            str::concat({threadsPath(), "/read"}),
            {},
            [this, done = std::move(done)](const json::Document &, const std::string &err) {
                refreshUnreadThreads();
                if (done)
                    done(err.empty());
            });
    }

    void markThreadUnread(ConvRef conv, Ts root, Ts ts) {
        const std::string &rootId = postId(root), &replyId = postId(ts);
        if (conv >= store.conversationCount() || ts <= root || rootId.empty() || replyId.empty()) {
            LOG_WARN(
                "mattermost",
                "thread mark unread: not sent (root id '%s', reply id '%s')",
                rootId.c_str(),
                replyId.c_str()
            );
            return;
        }
        threadReadSent.erase(rootId);
        LOG_INFO("mattermost", "thread %s unread from %s", rootId.c_str(), replyId.c_str());
        // The Threads entry at once, as Slack's does; the server's totals
        // settle it after.
        store.setUnreadThreads(std::max(store.unreadThreads(), 1));
        // POST (a PUT here is a 404, which went unnoticed).
        api("POST",
            str::concat({threadPath(rootId), "/set_unread/", replyId}),
            {},
            [this, rootId = std::string(rootId)](const json::Document &, const std::string &err) {
                if (!err.empty()) {
                    LOG_WARN("mattermost", "thread %s unread: %s", rootId.c_str(), err.c_str());
                    return;
                }
                refreshUnreadThreads();
            });
    }

    // At once here, then on the server; a refusal puts it back.
    void setThreadFollowed(Ts root, bool follow) {
        const std::string id = postId(root);
        if (id.empty() || following(root) == follow)
            return;
        noteFollowing(id, follow);
        api(follow ? "PUT" : "DELETE",
            threadPath(id) + "/following",
            {},
            [this, id, follow](const json::Document &, const std::string &err) {
                if (err.empty())
                    refreshUnreadThreads();
                else if (err != "cancelled")
                    noteFollowing(id, !follow);
            });
    }

    // ── Catching up after a gap ─────────────────────────────────────────────
    bool behind(ConvRef conv) const {
        const auto it = headOf.find(conv);
        return (it == headOf.end() ? 1 : it->second) != gaps;
    }

    // The newest messages of `conv`, back to those it held.
    void catchUp(ConvRef conv) {
        if (conv >= store.conversationCount() || !catching.insert(conv).second)
            return;
        Ts          held = 0;
        const auto &list = store.conversation(conv).messages;
        for (auto it = list.rbegin(); it != list.rend() && !held; ++it)
            if (!it->pending)
                held = it->ts;
        catchUpPage(conv, 0, held, gaps, kCatchUpPages);
    }
    void catchUpPage(ConvRef conv, Ts before, Ts held, uint32_t asked, int pages) {
        fetchPage(
            conv,
            before,
            [this, conv, held, asked, pages](bool ok, const std::string &err, Ts oldest) {
                if (ok && held && oldest > held && pages > 1)
                    return catchUpPage(conv, oldest, held, asked, pages - 1);
                catching.erase(conv);
                if (!ok) {
                    if (err != "cancelled" && conv == active)
                        resyncLater();
                    return;
                }
                headOf[conv] = asked;
                if (behind(conv)) { // another gap meanwhile
                    if (conv == active)
                        catchUp(conv);
                    return;
                }
                // New messages are marked read as they are seen; with none,
                // nobody would ask again.
                if (std::exchange(heldRead, kNoConv) == conv) {
                    const auto &list = store.conversation(conv).messages;
                    if (!list.empty() && list.back().ts == held)
                        b.markRead(conv, held);
                }
            }
        );
    }

    void refreshThread() {
        threadOwed = active != kNoConv && activeThread;
        if (threadOwed)
            loadThread(active, activeThread, [this](bool ok, const std::string &err) {
                if (ok)
                    threadOwed = false;
                else if (err != "cancelled")
                    resyncLater();
            });
    }

    // What the last gap still owes, again.
    void resync() {
        if (countsOwed)
            refreshCounts();
        if (active != kNoConv && behind(active))
            catchUp(active);
        if (threadOwed)
            refreshThread();
    }
    void resyncLater() {
        if (resyncTimer || !session->live()) // down: the poll asks for it all
            return;
        resyncTimer = app.addTimer(resyncMs, false, [this] {
            resyncTimer = 0;
            resync();
        });
        resyncMs    = std::min(resyncMs * 2, kMaxResyncMs);
    }

    // Counts and read cursors of every channel (a reconnect, a poll).
    void refreshCounts() {
        const std::string t     = creds().teamId;
        auto              chans = std::make_shared<json::Document>();
        api("GET",
            str::concat({"/users/me/teams/", t, "/channels"}),
            {},
            [this, t, chans](json::Document &doc, const std::string &err) {
                if (!err.empty())
                    return resyncLater();
                *chans = std::move(doc);
                api("GET",
                    str::concat({"/users/me/teams/", t, "/channels/members"}),
                    {},
                    [this, chans](const json::Document &doc, const std::string &err) {
                        if (!err.empty())
                            return resyncLater();
                        countsOwed = false;
                        addChannels(chans->root(), doc.root(), true);
                    });
            });
    }

    void poll() {
        if (session->live() || !connected)
            return;
        refreshCounts();
        catchUp(active);
        refreshThread();
    }

    // The poll runs only while the socket is down (armed on its close,
    // stopped by "hello"), slower while the window is hidden.
    void armPoll() {
        stopPoll();
        if (!session->live() && !authLost)
            pollTimer =
                app.addTimer(b._visible ? kPollMs : kPollHiddenMs, true, [this] { poll(); });
    }
    void stopPoll() {
        if (pollTimer)
            app.cancelTimer(pollTimer), pollTimer = 0;
    }

    // ── The socket (the session's) ──────────────────────────────────────────
    // Signed in: the poll stops; after a gap, what it may have missed again.
    void socketReady(bool again) {
        stopPoll();
        if (!again)
            return;
        ++gaps;
        resyncMs = kResyncMs;
        if (connected) {
            countsOwed = true;
            threadOwed = activeThread != 0;
            resync();
            refreshUnreadThreads();
        }
    }

    // A frame: what is this team's (its channels, the DMs, the account's).
    void event(const json::Value &root) {
        if (!connected) // booting: what it loads is newer
            return;
        const std::string_view ev   = root["event"].str();
        const json::Value      data = root["data"];
        const std::string_view chId = root["broadcast"]["channel_id"].str();
        if (ev == "posted")
            onPosted(data);
        else if (
            ev == "thread_updated" || ev == "thread_follow_changed" || ev == "thread_read_changed"
        )
            onThreadEvent(ev, data, chId);
        else if (ev == "post_edited")
            onEdited(data);
        else if (ev == "post_deleted")
            onDeleted(data);
        else if (ev == "reaction_added" || ev == "reaction_removed")
            onReaction(data, ev == "reaction_added");
        else if (ev == "typing")
            onTyping(chId, data["user_id"].str(), data["parent_id"].str());
        else if (ev == "status_change")
            setStatus(data["user_id"].str(), data["status"].str(), true);
        else if (ev == "channel_viewed")
            viewedElsewhere(data["channel_id"].str(), 0);
        else if (ev == "post_unread")
            unreadElsewhere(
                chId.empty() ? data["channel_id"].str() : chId, data["last_viewed_at"].integer()
            );
        else if (ev == "multiple_channels_viewed") {
            for (json::Value t : data["channel_times"])
                viewedElsewhere(t.key(), t.integer());
        } else if (ev == "user_updated") {
            store.usersChanged(mergeUser(data["user"]));
            if (data["user"]["id"].str() == meId()) // my notification settings may have changed
                applyMentionKeys(data["user"]);
        } else if (ev == "preferences_changed" || ev == "preferences_deleted") {
            json::Document p;
            if (p.parse(std::string(data["preferences"].str()), nullptr)) {
                if (ev == "preferences_deleted")
                    for (json::Value x : p.root()) { // a deleted favorite: off
                        if (x["category"].str() == "favorite_channel")
                            favorites.erase(std::string(x["name"].str()));
                        else if (
                            x["category"].str() == "display_settings" &&
                            x["name"].str() == "collapsed_reply_threads"
                        )
                            crtPref.clear(); // back to the server's default
                    }
                if (ev == "preferences_changed")
                    applyPrefs(p.root());
                crtSync();
                for (ConvRef c = 0; c < store.conversationCount(); ++c) {
                    const model::Conversation &now  = store.conversation(c);
                    const bool                 star = favorites.count(now.id) > 0;
                    const bool                 hide = hiddenDms.count(showKey(c)) > 0;
                    if (now.starred == star && (!now.isDirect() || now.member == !hide))
                        continue; // unchanged: no copy of its meta
                    store.updateConversation(c, [&](model::Conversation &x) {
                        x.starred = star;
                        if (x.isDirect())
                            x.member = !hide;
                    });
                }
            }
        } else if (
            ev == "channel_created" || ev == "channel_updated" || ev == "direct_added" ||
            ev == "group_added" || ev == "channel_restored"
        ) {
            std::string id(data["channel_id"].str());
            if (id.empty())
                id = std::string(chId);
            if (id.empty()) { // channel_updated carries the channel itself
                json::Document c;
                if (c.parse(std::string(data["channel"].str()), nullptr))
                    id = own(c.root()["id"]);
            }
            reloadChannel(id);
        } else if (ev == "user_added" && data["user_id"].str() == meId()) {
            reloadChannel(std::string(chId));
        } else if (
            (ev == "user_removed" && data["user_id"].str() == meId()) || ev == "channel_deleted"
        ) {
            const std::string id(chId.empty() ? data["channel_id"].str() : chId);
            if (const ConvRef c = store.findConversation(id); c != kNoConv)
                store.updateConversation(c, [](model::Conversation &x) { x.member = false; });
        } else if (ev == "emoji_added") {
            json::Document e;
            if (e.parse(std::string(data["emoji"].str()), nullptr))
                addEmoji(e.root());
        } else if (ev == "ephemeral_message") { // a post only I see (a bot's, a plugin's)
            json::Document e;
            if (e.parse(std::string(data["post"].str()), nullptr))
                showEphemeral(e.root());
        } else if (ev == "open_dialog") { // a command's modal (actions/dialogs/open)
            onOpenDialog(data);
        }
    }

    void reloadChannel(const std::string &id, prim::Fn<void(ConvRef)> then = nullptr) {
        if (id.empty())
            return then ? then(kNoConv) : void();
        api("GET",
            "/channels/" + id,
            {},
            [this, id, then](json::Document &doc, const std::string &err) {
                if (!err.empty())
                    return then ? then(kNoConv) : void();
                auto chan = std::make_shared<json::Document>(std::move(doc));
                api("GET",
                    str::concat({"/channels/", id, "/members/me"}),
                    {},
                    [this, chan, then](const json::Document &m, const std::string &err) {
                        const ConvRef c =
                            addChannel(chan->root(), err.empty() ? m.root() : json::Value());
                        fetchMissingUsers();
                        if (then)
                            then(c);
                    });
            });
    }

    // Read on another client: the cursor moves (to the newest when `ms` is 0).
    void viewedElsewhere(std::string_view id, int64_t ms) {
        const ConvRef c = store.findConversation(id);
        if (c == kNoConv)
            return;
        // Marked unread here just now: a view arriving this soon is our own
        // from before the mark, echoed back (by arrival, not the server's
        // time: its clock isn't ours), and doesn't undo it.
        if (const auto it = markedUnreadAt.find(c); it != markedUnreadAt.end()) {
            if (base::monotonicMs() - it->second < kUnreadEchoMs) {
                LOG_INFO("mattermost", "ignored a view of a channel marked unread here");
                return;
            }
            markedUnreadAt.erase(it);
        }
        const Ts upTo =
            ms ? ms * 1000 + 999 : std::max(store.conversation(c).latest, base::nowMicros());
        if (upTo > store.conversation(c).lastRead)
            store.markRead(c, upTo);
    }

    // Marked unread on the server (here, or another client): the cursor
    // goes back to just after `ms`.
    void unreadElsewhere(std::string_view id, int64_t ms) {
        const ConvRef c = store.findConversation(id);
        if (c != kNoConv && ms > 0 && ms * 1000 + 999 < store.conversation(c).lastRead)
            store.markUnread(c, (ms + 1) * 1000);
    }

    // "Mark unread": the cursor goes back here at once, then on the server.
    // A view still waiting to go out would read it again: it's dropped.
    void markUnread(ConvRef c, Ts ts) {
        readPending.erase(c);
        markedUnreadAt[c]     = base::monotonicMs();
        const std::string &id = postId(ts);
        if (!id.empty()) // a failure is logged with the others (api)
            fire("POST", str::concat({"/users/", meId(), "/posts/", id, "/set_unread"}));
        else
            LOG_WARN("mattermost", "mark unread: no post id for the message, only marked here");
        store.markUnread(c, ts);
    }

    // A live post: parsed from its JSON string, its channel loaded first
    // when it is a DM the roster lacks, its root when it is a reply to a
    // thread not seen yet.
    void onPosted(json::Value data) {
        auto doc = std::make_shared<json::Document>();
        if (!doc->parse(std::string(data["post"].str()), nullptr))
            return;
        const json::Value p = doc->root();
        if (skipPost(p))
            return;
        const std::string ch(p["channel_id"].str());
        const ConvRef     c = store.findConversation(ch);
        if (c == kNoConv) {
            const std::string_view t = data["channel_type"].str();
            if (t == "D" || t == "G")
                reloadChannel(ch, [this, doc](ConvRef c2) {
                    if (c2 != kNoConv)
                        deliver(c2, doc);
                });
            return;
        }
        deliver(c, doc);
    }

    void deliver(ConvRef c, const std::shared_ptr<json::Document> &doc) {
        const json::Value      p    = doc->root();
        const std::string_view root = p["root_id"].str();
        if (!root.empty() && !knownTs(root)) {
            api("GET",
                str::concat({"/posts/", root}),
                {},
                [this, c, doc](const json::Document &r, const std::string &err) {
                    if (!err.empty())
                        return;
                    store.setThreadRoot(c, toMessage(r.root()));
                    if (knownTs(doc->root()["root_id"].str()))
                        deliver(c, doc);
                });
            return;
        }
        // My own send's echo: the send settles through it.
        if (const std::string_view pend = p["pending_post_id"].str(); !pend.empty())
            for (const auto &s : sends)
                if (s->pendingId == pend) {
                    confirm(s, p);
                    return;
                }
        model::Message m  = toMessage(p);
        const Ts       ts = m.ts;
        if (store.findMessage(c, ts)) {
            store.updateMessage(c, ts, [&](model::Message &x) { x = std::move(m); });
            return;
        }
        const model::Conversation &conv = store.conversation(c);
        if (!conv.member && conv.isDirect()) { // the server shows it again itself
            hiddenDms.erase(showKey(c));
            store.updateConversation(c, [](model::Conversation &x) { x.member = true; });
        }
        store.addMessage(c, std::move(m));
        if (store.user(store.findUser(p["user_id"].str())).placeholder)
            fetchMissingUsers();
    }

    ConvRef convOfPost(json::Value p) const {
        return store.findConversation(p["channel_id"].str());
    }

    void onEdited(json::Value data) {
        json::Document doc;
        if (!doc.parse(std::string(data["post"].str()), nullptr))
            return;
        const json::Value p  = doc.root();
        const ConvRef     c  = convOfPost(p);
        const Ts          ts = knownTs(p["id"].str());
        if (c == kNoConv || !ts)
            return;
        if (isEphemeral(p))
            return updateEphemeral(c, ts, p);
        model::Message m = toMessage(p);
        store.updateMessage(c, ts, [&](model::Message &x) {
            m.threadTs = x.threadTs;
            m.saved    = x.saved;
            x          = std::move(m);
        });
    }

    void onDeleted(json::Value data) {
        json::Document doc;
        if (!doc.parse(std::string(data["post"].str()), nullptr))
            return;
        const std::string id = own(doc.root()["id"]);
        ConvRef           c  = convOfPost(doc.root());
        // An ephemeral post's deletion names no channel.
        if (const auto it = ephemeralConv.find(id); it != ephemeralConv.end()) {
            if (c == kNoConv)
                c = it->second;
            ephemeralConv.erase(it);
        }
        const Ts ts = knownTs(id);
        if (c != kNoConv && ts)
            store.removeMessage(c, ts);
    }

    void onReaction(json::Value data, bool on) {
        json::Document doc;
        if (!doc.parse(std::string(data["reaction"].str()), nullptr))
            return;
        const json::Value r  = doc.root();
        const ConvRef     c  = store.findConversation(r["channel_id"].str());
        const Ts          ts = knownTs(r["post_id"].str());
        if (c == kNoConv || !ts)
            return;
        const UserRef u = store.internUser(r["user_id"].str());
        // Mine is in the Store already (react() put it there).
        store.setReaction(c, ts, emojiToMsga(r["emoji_name"].str()), u, on);
    }

    void onTyping(std::string_view chId, std::string_view userId, std::string_view parent) {
        const ConvRef c = store.findConversation(chId);
        if (c == kNoConv || userId == meId())
            return;
        const UserRef u      = store.internUser(userId);
        const Ts      thread = parent.empty() ? 0 : knownTs(parent);
        for (auto it = typing.begin(); it != typing.end(); ++it)
            if (it->conv == c && it->user == u) {
                app.cancelTimer(it->timer);
                typing.erase(it);
                break;
            }
        store.setTyping(c, u, thread, true);
        const plat::TimerId t = app.addTimer(kTypingMs, false, [this, c, u, thread] {
            for (auto it = typing.begin(); it != typing.end(); ++it)
                if (it->conv == c && it->user == u) {
                    typing.erase(it);
                    break;
                }
            store.setTyping(c, u, thread, false);
        });
        typing.push_back({c, u, thread, t});
    }

    // ── Sending ─────────────────────────────────────────────────────────────
    Ts nextLocalTs(ConvRef c) const {
        Ts ts = std::max(base::nowMicros(), store.conversation(c).latest + 1);
        while (idOf.count(ts) || store.findMessage(c, ts))
            ++ts;
        return ts;
    }

    void send(ConvRef c, std::string text, Ts thread, std::vector<std::string> files, Done done) {
        if (c >= store.conversationCount())
            return app.post([done] {
                if (done)
                    done(false, "channel_not_found");
            });
        auto s        = std::make_shared<Send>();
        s->conv       = c;
        s->thread     = thread;
        s->done       = std::move(done);
        s->local      = nextLocalTs(c);
        // "<user>:<ms>", unique per send (the server dedups by it).
        lastPendingMs = std::max(lastPendingMs + 1, base::nowMicros() / 1000);
        s->pendingId  = str::concat({meId(), ":", str::number(lastPendingMs)});
        model::Message m;
        m.ts       = s->local;
        m.threadTs = thread;
        m.user     = store.me;
        m.text     = text;
        m.pending  = true;
        for (const std::string &f : files)
            m.extras().files.push_back(model::fileFromPath(f));
        store.addMessage(c, std::move(m));
        sends.push_back(s);
        const std::string markdown = toMarkdown(text, names);
        if (files.empty())
            return post(s, markdown, {});
        upload(s, markdown, std::move(files));
    }

    // A multipart POST to /api/v4`path`: `build` adds the parts off the UI
    // thread (reading files there, each held once, in the body) and says
    // whether there is anything to send. `then` hears the answer, or
    // "file_unreadable" when there was nothing; `sent` (may be null) the
    // body going up.
    using FormDone = prim::Fn<void(const json::Document &, const std::string &err)>;
    using Sent     = prim::Fn<void(int64_t sent, int64_t total)>;
    void postForm(
        std::string_view                 path,
        prim::Fn<bool(net::Multipart &)> build,
        FormDone                         then,
        Sent                             sent = nullptr
    ) {
        struct Form {
            std::string boundary = "msga-" + str::number(base::nowMicros()), body, type;
            bool        any      = false;
        };
        auto form = std::make_shared<Form>();
        model::runInBackground(
            app,
            [form, build = std::move(build)] {
                net::Multipart mp(form->boundary);
                form->any  = build(mp);
                form->type = mp.contentType();
                form->body = mp.body();
            },
            [this,
             a   = std::weak_ptr<bool>(alive),
             url = str::concat({creds().server, "/api/v4", path}),
             form,
             then = std::move(then),
             sent = std::move(sent)] {
                if (a.expired())
                    return;
                if (!form->any)
                    return then(json::Document{}, "file_unreadable");
                net::Request req;
                req.method = "POST";
                req.url    = url;
                req.headers.push_back({"Authorization", "Bearer " + creds().token});
                req.headers.push_back({"X-Requested-With", "XMLHttpRequest"});
                req.headers.push_back({"Content-Type", form->type});
                req.body           = std::move(form->body);
                req.timeoutMs      = kUploadTimeoutMs;
                req.onSendProgress = std::move(sent);
                transferClient().send(std::move(req), [a, then](net::Response r) {
                    if (a.expired())
                        return;
                    json::Document doc;
                    doc.parse(std::string(r.body), nullptr);
                    then(doc, errorOf(r, doc));
                });
            }
        );
    }

    void upload(std::shared_ptr<Send> s, std::string markdown, std::vector<std::string> files) {
        s->job = uploads.begin(s->conv, files);
        postForm(
            "/files",
            [files, channel = std::string(convId(s->conv))](net::Multipart &mp) {
                mp.field("channel_id", channel);
                bool any = false;
                for (const std::string &f : files) {
                    std::string data;
                    if (!file::readAll(f, &data))
                        continue;
                    const std::string_view name = file::baseName(f);
                    mp.file("files", name, mime::fromNameOr(name), data);
                    any = true;
                }
                return any;
            },
            [this, s, markdown](const json::Document &doc, const std::string &err) {
                if (!err.empty())
                    return fail(s, err);
                std::vector<std::string> ids;
                for (json::Value f : doc.root()["file_infos"])
                    ids.push_back(own(f["id"]));
                post(s, markdown, std::move(ids));
            },
            [this, job = s->job](int64_t sent, int64_t total) {
                uploads.progress(job, sent, total);
            }
        );
    }

    void
    post(std::shared_ptr<Send> s, const std::string &markdown, std::vector<std::string> fileIds) {
        json::Writer w;
        w.beginObject();
        w.key("channel_id").value(convId(s->conv));
        w.key("message").value(markdown);
        w.key("pending_post_id").value(s->pendingId);
        if (s->thread)
            w.key("root_id").value(postId(s->thread));
        if (!fileIds.empty()) {
            w.key("file_ids").beginArray();
            for (const auto &id : fileIds)
                w.value(id);
            w.endArray();
        }
        w.endObject();
        api("POST",
            "/posts",
            w.take(),
            [this, s](const json::Document &doc, const std::string &err) {
                if (s->settled)
                    return;
                if (!err.empty())
                    return fail(s, err);
                confirm(s, doc.root());
            });
    }

    void confirm(const std::shared_ptr<Send> &s, json::Value p) {
        if (s->settled)
            return;
        s->settled = true;
        std::erase(sends, s);
        model::Message m = toMessage(p);
        m.pending        = false;
        if (!m.threadTs)
            m.threadTs = s->thread;
        uploads.done(s->job);
        // A reply of mine: the server follows its thread for me (until I
        // unfollow it); the socket confirms it later.
        if (m.threadTs)
            noteFollowing(postId(m.threadTs), true);
        const Ts ts = m.ts;
        store.removeMessage(s->conv, s->local);
        if (!store.findMessage(s->conv, ts)) {
            const bool reply = m.isReply();
            store.addMessage(s->conv, std::move(m));
            if (!reply)
                store.markRead(s->conv, ts);
        }
        if (s->done)
            s->done(true, {});
    }

    void fail(const std::shared_ptr<Send> &s, const std::string &err) {
        if (s->settled)
            return;
        s->settled = true;
        std::erase(sends, s);
        store.removeMessage(s->conv, s->local);
        uploads.failed(s->job, err);
        if (b.onError)
            b.onError(
                i18n::arg(
                    s->job ? i18n::tr("Upload failed: %1") : i18n::tr("Couldn't send message: %1"),
                    err
                )
            );
        if (s->done)
            s->done(false, err);
    }

    // ── Read marks ──────────────────────────────────────────────────────────
    void markRead(ConvRef c) {
        readPending[c] = true;
        markedUnreadAt.erase(c); // read here again: views count once more
        if (readTimer)
            return;
        readTimer = app.addTimer(kReadDelayMs, false, [this] {
            readTimer = 0;
            for (const auto &[conv, on] : readPending)
                if (on && conv < store.conversationCount())
                    fire("POST", "/channels/members/me/view", body({{"channel_id", convId(conv)}}));
            readPending.clear();
        });
    }

    void setPref(const char *category, const std::string &name, bool on) {
        json::Writer w;
        w.beginArray().beginObject();
        w.key("user_id").value(meId());
        w.key("category").value(category);
        w.key("name").value(name);
        w.key("value").value(on ? "true" : "false");
        w.endObject().endArray();
        fire("PUT", str::concat({"/users/", meId(), "/preferences"}), w.take());
    }

    void patchNotify(ConvRef c, std::string_view key, std::string_view value) {
        fire(
            "PUT",
            str::concat({"/channels/", convId(c), "/members/", meId(), "/notify_props"}),
            body({{"channel_id", convId(c)}, {"user_id", meId()}, {key, value}})
        );
    }

    // What a DM's or group's show preference is named by: the other user's
    // id (direct_channel_show), the channel's (group_channel_show).
    std::string showKey(ConvRef c) const {
        const model::Conversation &x = store.conversation(c);
        if (x.kind == model::ConvKind::Dm)
            return store.user(x.dmUser).id;
        return x.id;
    }
    void setShown(ConvRef c, bool shown) {
        const std::string key = showKey(c);
        shown ? (void)hiddenDms.erase(key) : (void)hiddenDms.insert(key);
        setPref(
            store.conversation(c).kind == model::ConvKind::Group ? "group_channel_show"
                                                                 : "direct_channel_show",
            key,
            shown
        );
    }

    // A DM or group channel the server answered: in the Store, shown.
    ConvRef adoptDirect(json::Value ch) {
        const ConvRef c = addChannel(ch, json::Value());
        if (c != kNoConv) {
            store.updateConversation(c, [](model::Conversation &x) { x.member = true; });
            setShown(c, true);
        }
        return c;
    }
};

// ─────────────────────────────────────────────────────────────────────────────

Backend::Backend(
    model::Store            &store,
    plat::App               &app,
    net::Client             &client,
    Credentials              creds,
    std::shared_ptr<Session> session
)
    : model::Backend(store), _creds(std::move(creds)) {
    if (!session)
        session = std::make_shared<Session>(app, client, _creds);
    store.directScope = directScope(_creds);
    _impl             = std::make_unique<Impl>(*this, store, app, client, std::move(session));
    // A few bytes: read here, before the workspace opens.
    if (const std::string path = _impl->lastFile(); !path.empty())
        file::readAll(path, &_impl->lastId);
}

model::ConvRef Backend::lastConversation() const {
    return _impl->lastId.empty() ? kNoConv : _store.findConversation(_impl->lastId);
}

Backend::~Backend() = default;

bool Backend::openCache(std::string dir) {
    Impl &m = *_impl;
    if (m.cache)
        return false;
    m.cache             = std::make_unique<cache::WorkspaceCache>(m.app, _store, std::move(dir));
    m.cache->saveExtras = [&m](json::Writer &w) {
        w.key("users").value(m.usersAt);
        w.key("emoji").value(m.emojiAt);
    };
    json::Document meta;
    const bool     warm = m.cache->load(&meta);
    if (warm) {
        const json::Value x = meta.root()["x"];
        m.usersAt           = x["users"].integer();
        m.emojiAt           = x["emoji"].integer();
        // @username → user: mergeUser keeps it for what the network brings.
        for (model::UserRef u = 0; u < _store.userCount(); ++u)
            if (const model::User &usr = _store.user(u); !usr.placeholder && !usr.name.empty())
                m.byName[usr.name] = u;
    }
    return warm;
}

void Backend::closeCache(bool keep) {
    if (_impl->cache)
        _impl->cache->close(keep);
}

bool Backend::ownsUrl(std::string_view url) const {
    return !_creds.server.empty() && str::startsWith(url, _creds.server + "/api/v4/");
}

void Backend::addAuthHeader(std::vector<net::Header> &h) const {
    h.push_back({"Authorization", "Bearer " + _creds.token});
}

void Backend::connect(Done done) {
    _impl->connect(std::move(done));
}

void Backend::loadHistory(model::ConvRef conv, model::Ts before, Done done) {
    _impl->loadHistory(conv, before, std::move(done));
}

void Backend::loadThread(model::ConvRef conv, model::Ts root, Done done) {
    _impl->loadThread(conv, root, std::move(done));
}

void Backend::setActiveConversation(model::ConvRef conv, model::Ts thread) {
    const bool shown    = conv != std::exchange(_impl->active, conv);
    _impl->activeThread = thread;
    // One with nothing yet is loaded by the list that shows it.
    if (shown && conv < _store.conversationCount() && !_store.conversation(conv).messages.empty() &&
        (_impl->behind(conv) || !_impl->session->live()))
        _impl->catchUp(conv);
    if (conv != kNoConv) {
        _impl->rememberLast(conv);
        _impl->session->claim(_impl->sink); // shown: the DMs notify from here
    }
}

Backend::Capabilities Backend::capabilities() const {
    Capabilities c;
    c.memberList     = true;
    c.fileUpload     = true;
    c.groupDms       = true;
    c.profileContact = false;
    c.slashCommands  = true;
    c.threadsView    = _impl->crtOn(); // collapsed threads on for me
    return c;
}

void Backend::loadThreadsView(std::string cursor, ThreadsViewDone done) {
    _impl->loadThreadsView(std::move(cursor), std::move(done));
}

void Backend::markThreadRead(model::ConvRef conv, model::Ts root, model::Ts ts) {
    _impl->markThreadRead(conv, root, ts);
}

void Backend::markAllThreadsRead(prim::Fn<void(bool ok)> done) {
    _impl->markAllThreadsRead(std::move(done));
}

bool Backend::canMarkThreadUnread(model::ConvRef conv, model::Ts root) const {
    return conv < _store.conversationCount() && _impl->following(root);
}

void Backend::markThreadUnread(model::ConvRef conv, model::Ts root, model::Ts ts) {
    if (canMarkThreadUnread(conv, root))
        _impl->markThreadUnread(conv, root, ts);
}

bool Backend::threadFollowed(model::ConvRef conv, model::Ts root) const {
    return conv < _store.conversationCount() && _impl->following(root);
}

bool Backend::canFollowThread(model::ConvRef conv, model::Ts root) const {
    return conv < _store.conversationCount() && _impl->crtOn() && !_impl->postId(root).empty();
}

void Backend::setThreadFollowed(model::ConvRef conv, model::Ts root, bool follow) {
    if (canFollowThread(conv, root))
        _impl->setThreadFollowed(root, follow);
}

Backend::SelfPresence Backend::selfPresence() const {
    const Session::Mine &m = _impl->session->mine();
    SelfPresence         p;
    if (!m.known)
        return p;
    p.loaded     = true;
    p.active     = m.status == "online" || m.status == "dnd";
    p.online     = m.status != "offline";
    // Away or offline by my own choice: the footer's toggle shows "hidden".
    p.manualAway = m.manual && (m.status == "away" || m.status == "offline");
    return p;
}

// Real input in the app (the shell sends it at most every 20 s): Mattermost
// keeps an automatic status online while a client says so, as its own apps
// do, and turns it away after a while without.
void Backend::noteUserActivity() {
    _impl->session->noteActivity();
}

std::vector<Backend::Command> Backend::commands(model::ConvRef) {
    return _impl->commands();
}

uint64_t Backend::commandsRevision(model::ConvRef) {
    return _impl->cmdRev;
}

// Every command runs on the server (commands/execute), which posts what it
// posts (/shrug, /me, /msg's message), changes what it changes (/away,
// /dnd, /join) and answers what only I should see.
Backend::LocalResult Backend::runLocalCommand(
    model::ConvRef     conv,
    model::Ts          thread,
    const std::string &name,
    const std::string &args,
    FormDone           formDone
) {
    LocalResult r;
    if (conv >= _store.conversationCount()) {
        if (formDone)
            formDone({}, {});
        return r;
    }
    // "/msg @bob …" goes to Bob's DM at once when it is listed (a new one
    // arrives with the server's direct_added).
    if (name == "msg") {
        std::string_view who = str::trim(args);
        who                  = who.substr(0, who.find(' '));
        if (!who.empty() && who.front() == '@')
            who.remove_prefix(1);
        const auto it = _impl->byName.find(std::string(who));
        if (it != _impl->byName.end())
            for (model::ConvRef c = 0; c < _store.conversationCount() && r.open == kNoConv; ++c)
                if (_store.conversation(c).kind == model::ConvKind::Dm &&
                    _store.conversation(c).dmUser == it->second)
                    r.open = c;
    }
    json::Writer w;
    w.beginObject();
    w.key("channel_id").value(_store.conversation(conv).id);
    w.key("team_id").value(_creds.teamId);
    w.key("command").value(args.empty() ? "/" + name : str::concat({"/", name, " ", args}));
    if (thread) {
        const std::string &root = _impl->postId(thread);
        w.key("root_id").value(root);
        w.key("parent_id").value(root);
    }
    w.endObject();
    _impl->api(
        "POST",
        "/commands/execute",
        w.take(),
        // Its answer only to me ("You are now away", /help) comes over the
        // socket as an ephemeral_message too: shown from there, once.
        [this, conv, name, formDone = std::move(formDone)](
            const json::Document &doc, const std::string &err
        ) mutable {
            if (!err.empty()) {
                const std::string_view why = doc.root()["message"].str();
                if (onError)
                    onError(
                        str::concat({"/", name, ": ", why.empty() ? std::string_view(err) : why})
                    );
                if (formDone)
                    formDone({}, {}); // the banner already said it
                return;
            }
            const std::string triggerId(doc.root()["trigger_id"].str());
            if (triggerId.empty() || !formDone) {
                if (formDone)
                    formDone({}, {}); // this command never opens a dialog
                return;
            }
            _impl->awaitDialog(triggerId, conv, std::move(formDone));
        }
    );
    return r;
}

namespace {

// The submission object a dialog's answers write to (POST
// actions/dialogs/submit's "submission": {name: value}, one native-typed
// value per element — not Slack's nested block_id/action_id shape). Writes
// straight into the envelope's own Writer: no separate string/Document to
// build and re-walk just to nest one object.
void writeDialogSubmission(
    json::Writer &w, const model::Form &form, const std::vector<model::FormAnswer> &answers
) {
    static const model::FormAnswer kNone;
    w.beginObject();
    for (size_t i = 0; i < form.fields.size(); ++i) {
        const model::FormField &f = form.fields[i];
        if (f.kind == model::FormField::Kind::Note ||
            f.kind == model::FormField::Kind::Unsupported || f.actionId.empty())
            continue;
        const model::FormAnswer &a = i < answers.size() ? answers[i] : kNone;
        w.key(f.actionId);
        if (f.kind == model::FormField::Kind::Checkboxes) {
            w.value(!a.chosen.empty());
        } else if (
            f.kind == model::FormField::Kind::Radio || f.kind == model::FormField::Kind::Select
        ) {
            if (a.chosen.empty() || a.chosen.front() >= f.options.size())
                w.value(std::string_view());
            else
                w.value(f.options[a.chosen.front()].raw);
        } else if (
            f.kind == model::FormField::Kind::People || f.kind == model::FormField::Kind::Channels
        ) {
            w.value(a.ids.empty() ? std::string_view() : std::string_view(a.ids.front()));
        } else if (f.kind == model::FormField::Kind::Number) {
            // A JSON number, as the web app sends it (Number(value)); text
            // that doesn't read as one goes as it is.
            std::string_view t = str::trim(a.text);
            if (!t.empty() && t.front() == '+')
                t.remove_prefix(1);
            json::Document n;
            if (!t.empty() && n.parse(t, nullptr) && n.root().isNumber())
                w.value(n.root());
            else
                w.value(a.text);
        } else {
            w.value(a.text);
        }
    }
    w.endObject();
}

// Its validation failure answer ("errors": {name: msg}), by field index as
// Form::fields orders them (FormResult::fieldErrors' contract).
std::vector<std::string> dialogErrors(const model::Form &form, const json::Value &errors) {
    std::vector<std::string> out(form.fields.size());
    for (size_t i = 0; i < form.fields.size(); ++i)
        if (!form.fields[i].actionId.empty())
            out[i] = own(errors[form.fields[i].actionId]);
    return out;
}

} // namespace

void Backend::submitForm(
    const model::Form &form, std::vector<model::FormAnswer> answers, prim::Fn<void(FormResult)> done
) {
    const auto it = _impl->openDialogs.find(form.id);
    if (form.id.empty() || it == _impl->openDialogs.end()) {
        if (done)
            done({{}, {}, "no_form"});
        return;
    }
    const Impl::DialogInfo info = std::move(it->second); // moved out: erased right after
    _impl->openDialogs.erase(it);
    json::Writer w;
    w.beginObject();
    Impl::writeDialogEnvelope(w, info);
    w.key("submission");
    writeDialogSubmission(w, form, answers);
    w.endObject();
    _impl->api(
        "POST",
        "/actions/dialogs/submit",
        w.take(),
        [form, done = std::move(done)](const json::Document &doc, const std::string &err) {
            FormResult r;
            if (!err.empty() && err != "cancelled") {
                r.error = err;
            } else if (err.empty()) {
                const json::Value root = doc.root();
                r.error                = own(root["error"]);
                if (root["errors"].isObject())
                    r.fieldErrors = dialogErrors(form, root["errors"]);
            }
            if (done)
                done(std::move(r));
        }
    );
}

void Backend::closeForm(const model::Form &form) {
    const auto it = _impl->openDialogs.find(form.id);
    if (form.id.empty() || it == _impl->openDialogs.end())
        return;
    const Impl::DialogInfo info = std::move(it->second);
    _impl->openDialogs.erase(it);
    if (!info.notifyOnCancel)
        return;
    json::Writer w;
    w.beginObject();
    Impl::writeDialogEnvelope(w, info);
    w.key("cancelled").value(true);
    w.endObject();
    _impl->api(
        "POST",
        "/actions/dialogs/submit",
        w.take(),
        [](const json::Document &, const std::string &err) {
            if (!err.empty() && err != "cancelled")
                LOG_INFO("mattermost", "actions/dialogs/submit (cancel): %s", err.c_str());
        }
    );
}

void Backend::send(model::ConvRef conv, std::string text, model::Ts threadTs, Done done) {
    _impl->send(conv, std::move(text), threadTs, {}, std::move(done));
}

void Backend::sendWithFiles(
    model::ConvRef           conv,
    std::string              text,
    model::Ts                threadTs,
    std::vector<std::string> files,
    Done                     done
) {
    _impl->send(conv, std::move(text), threadTs, std::move(files), std::move(done));
}

void Backend::sendBlocks(
    model::ConvRef conv,
    std::string    text,
    std::string    blocks,
    model::Ts      threadTs,
    bool           broadcast,
    Done           done
) {
    (void)blocks, (void)broadcast; // Markdown carries lists; no "also to channel"
    _impl->send(conv, std::move(text), threadTs, {}, std::move(done));
}

void Backend::edit(model::ConvRef conv, model::Ts ts, std::string text) {
    const std::string &id = _impl->postId(ts);
    if (id.empty())
        return;
    _impl->fire(
        "PUT",
        str::concat({"/posts/", id, "/patch"}),
        body({{"message", toMarkdown(text, _impl->names)}})
    );
    _store.updateMessage(conv, ts, [&](model::Message &m) {
        m.text   = std::move(text);
        m.edited = true;
    });
}

void Backend::remove(model::ConvRef conv, model::Ts ts) {
    const std::string &id = _impl->postId(ts);
    if (!id.empty())
        _impl->fire("DELETE", "/posts/" + id);
    _store.removeMessage(conv, ts);
}

void Backend::react(model::ConvRef conv, model::Ts ts, std::string_view name, bool add) {
    const std::string &id = _impl->postId(ts);
    if (id.empty())
        return;
    const std::string &me     = _creds.userId;
    const std::string  mmName = emojiToMattermost(name); // a skin tone as Mattermost names it
    if (add)
        _impl->fire(
            "POST", "/reactions", body({{"user_id", me}, {"post_id", id}, {"emoji_name", mmName}})
        );
    else
        _impl->fire(
            "DELETE",
            str::concat({"/users/", me, "/posts/", id, "/reactions/", net::percentEncode(mmName)})
        );
    _store.setReaction(conv, ts, name, _store.me, add);
}

void Backend::markRead(model::ConvRef conv, model::Ts ts) {
    // The server reads the whole channel, what isn't here yet too: the one
    // shown waits until that has come (catchUp).
    if (conv == _impl->active && _impl->behind(conv)) {
        _impl->heldRead = conv;
        return;
    }
    _store.markRead(conv, ts);
    _impl->markRead(conv);
}

void Backend::markUnread(model::ConvRef conv, model::Ts ts) {
    _impl->markUnread(conv, ts);
}

void Backend::setStarred(model::ConvRef conv, bool starred) {
    if (starred)
        leaveSection(conv);
    const std::string id = _store.conversation(conv).id;
    starred ? (void)_impl->favorites.insert(id) : (void)_impl->favorites.erase(id);
    _impl->setPref("favorite_channel", id, starred);
    _store.updateConversation(conv, [starred](model::Conversation &c) { c.starred = starred; });
}

void Backend::setMuted(model::ConvRef conv, bool muted) {
    _impl->patchNotify(conv, "mark_unread", muted ? "mention" : "all");
    _store.updateConversation(conv, [muted](model::Conversation &c) { c.muted = muted; });
}

void Backend::setNotifyLevel(model::ConvRef conv, model::NotifyLevel level) {
    _impl->patchNotify(conv, "desktop", desktopOf(level));
    _store.updateConversation(conv, [level](model::Conversation &c) { c.notify = level; });
}

void Backend::leave(model::ConvRef conv) {
    const model::Conversation &c = _store.conversation(conv);
    if (c.isDirect()) {
        _impl->setShown(conv, false);
    } else {
        _impl->fire("DELETE", str::concat({"/channels/", c.id, "/members/", _creds.userId}));
    }
    _store.updateConversation(conv, [](model::Conversation &x) { x.member = false; });
}

void Backend::openDm(model::UserRef user, prim::Fn<void(model::ConvRef)> done) {
    openDmGroup({user}, std::move(done));
}

void Backend::openDmGroup(
    const std::vector<model::UserRef> &users, prim::Fn<void(model::ConvRef)> done
) {
    json::Writer w;
    w.beginArray();
    w.value(_creds.userId);
    int others = 0;
    for (model::UserRef u : users)
        if (_store.user(u).id != _creds.userId) {
            w.value(_store.user(u).id);
            ++others;
        }
    if (others == 0) // the DM with myself names me twice
        w.value(_creds.userId);
    w.endArray();
    const bool group = others > 1;
    _impl->api(
        "POST",
        group ? "/channels/group" : "/channels/direct",
        w.take(),
        [this, done](const json::Document &doc, const std::string &err) {
            const ConvRef c = err.empty() ? _impl->adoptDirect(doc.root()) : kNoConv;
            if (!err.empty() && onError)
                onError(i18n::arg(i18n::tr("Couldn't open the conversation: %1"), err));
            if (done)
                done(c);
        }
    );
}

void Backend::setPinned(model::ConvRef conv, model::Ts ts, bool pinned) {
    const std::string &id = _impl->postId(ts);
    if (id.empty())
        return;
    _impl->fire("POST", str::concat({"/posts/", id, pinned ? "/pin" : "/unpin"}));
    _store.updateMessage(conv, ts, [&](model::Message &m) {
        m.pinned   = pinned;
        m.pinnedBy = pinned ? _store.me : kNoUser;
    });
}

void Backend::socketFrameForTest(std::string text) {
    _impl->session->frameForTest(std::move(text));
}

// An interactive message's button: the server asks its integration (a
// plugin's URL) and passes on what it answers (an edit of the post, a
// message only to me) over the socket. An ephemeral post's button carries
// its cookie: the server has no copy of that post to look the button up in.
void Backend::pressButton(
    model::ConvRef conv, model::Ts ts, const std::string &buttonId, Done done
) {
    const model::Message *m  = _store.findMessage(conv, ts);
    const model::Button  *bt = nullptr;
    if (m && m->extra)
        for (const model::Button &x : m->extra->buttons)
            if (x.id == buttonId) {
                bt = &x;
                break;
            }
    const std::string &post = _impl->postId(ts);
    if (!bt || buttonId.empty() || post.empty()) {
        _impl->later(std::move(done), false, "message_not_found");
        return;
    }
    json::Writer w;
    w.beginObject();
    if (!bt->value.empty())
        w.key("cookie").value(bt->value);
    w.endObject();
    _impl->api(
        "POST",
        str::concat({"/posts/", post, "/actions/", buttonId}),
        w.take(),
        [done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (!done)
                return;
            const std::string_view why = doc.root()["message"].str();
            done(err.empty(), err.empty() || why.empty() ? err : std::string(why));
        }
    );
}

void Backend::deleteFile(model::ConvRef conv, model::Ts ts, const std::string &fileId) {
    // Mattermost has no deleting one file of a post: the post keeps the rest.
    const std::string    &id = _impl->postId(ts);
    const model::Message *m  = _store.findMessage(conv, ts);
    if (id.empty() || !m)
        return;
    json::Writer w;
    w.beginObject().key("file_ids").beginArray();
    for (const model::File &f : m->files())
        if (f.id != fileId)
            w.value(f.id);
    w.endArray().endObject();
    _impl->fire("PUT", str::concat({"/posts/", id, "/patch"}), w.take());
    _store.updateMessage(conv, ts, [&](model::Message &x) {
        std::erase_if(x.extras().files, [&](const model::File &f) { return f.id == fileId; });
    });
}

void Backend::downloadFile(const std::string &url, std::string toPath, Done done) {
    net::Request req;
    req.url       = url;
    req.timeoutMs = kUploadTimeoutMs;
    if (ownsUrl(url))
        addAuthHeader(req.headers);
    model::downloadToFile(
        _impl->transferClient(),
        std::move(req),
        std::move(toPath),
        _impl->downloads,
        std::move(done)
    );
}

void Backend::joinChannel(model::ConvRef conv, ConvDone done) {
    const std::string id = _store.conversation(conv).id;
    _impl->api(
        "POST",
        str::concat({"/channels/", id, "/members"}),
        body({{"user_id", _creds.userId}}),
        [this, id, done](const json::Document &, const std::string &err) {
            if (!err.empty())
                return done ? done(kNoConv, err) : void();
            _impl->reloadChannel(id, [done](ConvRef c) {
                if (done)
                    done(c, c == kNoConv ? "channel_not_found" : "");
            });
        }
    );
}

void Backend::createChannel(std::string name, bool isPrivate, ConvDone done) {
    _impl->api(
        "POST",
        "/channels",
        body(
            {{"team_id", _creds.teamId},
             {"name", name},
             {"display_name", name},
             {"type", isPrivate ? "P" : "O"}}
        ),
        [this, done](const json::Document &doc, const std::string &err) {
            if (!err.empty())
                return done ? done(kNoConv, err) : void();
            _impl->reloadChannel(std::string(doc.root()["id"].str()), [done](ConvRef c) {
                if (done)
                    done(c, c == kNoConv ? "channel_not_found" : "");
            });
        }
    );
}

void Backend::loadChannelDirectory() {
    _impl->api(
        "GET",
        str::concat({"/teams/", _creds.teamId, "/channels?per_page=200"}),
        {},
        [this](const json::Document &doc, const std::string &err) {
            if (!err.empty())
                return;
            std::vector<model::Conversation> add;
            for (json::Value ch : doc.root()) {
                if (_store.findConversation(ch["id"].str()) != kNoConv)
                    continue;
                model::Conversation c = _impl->toConversation(ch, json::Value());
                c.member              = false;
                add.push_back(std::move(c));
            }
            _store.addConversations(std::move(add));
            for (json::Value ch : doc.root())
                if (const ConvRef c = _store.findConversation(ch["id"].str()); c != kNoConv)
                    _impl->slug[c] = std::string(ch["name"].str());
        }
    );
}

void Backend::userTyping(model::ConvRef conv, model::Ts threadTs) {
    Impl &d = *_impl;
    if (!d.session->live() || conv >= _store.conversationCount())
        return;
    const int64_t now = base::nowMicros() / 1000;
    if (now - d.typingSent[conv] < kTypingSendMs)
        return;
    d.typingSent[conv] = now;
    d.session->send("user_typing", [&](json::Writer &w) {
        w.key("channel_id").value(_store.conversation(conv).id);
        w.key("parent_id").value(threadTs ? d.postId(threadTs) : std::string());
    });
}

void Backend::setPresence(bool away, Done done) {
    _impl->api(
        "PUT",
        str::concat({"/users/", _creds.userId, "/status"}),
        body({{"user_id", _creds.userId}, {"status", away ? "away" : "online"}}),
        [this, away, done](const json::Document &, const std::string &err) {
            if (err.empty()) {
                // Set by hand either way; users/me/status settles it.
                if (_store.me != kNoUser)
                    _store.user(_store.me).active = !away;
                _impl->session->setMine(away ? "away" : "online", away);
            }
            if (done)
                done(err.empty(), err);
        }
    );
}

void Backend::setStatus(std::string emoji, std::string text, int64_t expiry, Done done) {
    const bool   clear = emoji.empty() && text.empty();
    json::Writer w;
    if (!clear) {
        w.beginObject();
        w.key("emoji").value(emoji.empty() ? std::string("speech_balloon") : emoji);
        w.key("text").value(text);
        if (expiry > 0) {
            w.key("duration").value("date_and_time");
            w.key("expires_at").value(isoUtc(expiry));
        }
        w.endObject();
    }
    _impl->api(
        clear ? "DELETE" : "PUT",
        "/users/me/status/custom",
        w.take(),
        [this, emoji, text, expiry, done](const json::Document &, const std::string &err) {
            if (err.empty() && _store.me != kNoUser) {
                model::User &me = _store.user(_store.me);
                me.statusEmoji  = emoji;
                me.statusText   = text;
                me.statusExpiry = expiry;
                _store.usersChanged(_store.me);
            }
            if (done)
                done(err.empty(), err);
        }
    );
}

void Backend::loadMembers(model::ConvRef conv, MembersDone done) {
    _impl->api(
        "GET",
        str::concat({"/users?in_channel=", _store.conversation(conv).id, "&per_page=200"}),
        {},
        [this, done](const json::Document &doc, const std::string &err) {
            std::vector<model::UserRef> out;
            if (err.empty())
                for (json::Value u : doc.root())
                    if (const UserRef r = _impl->mergeUser(u); r != kNoUser)
                        out.push_back(r);
            if (err.empty())
                _store.usersTouched();
            if (done)
                done(std::move(out), err);
        }
    );
}

void Backend::search(
    std::string query, prim::Fn<void(std::vector<SearchHit>)> done, ConvRef onlyIn
) {
    // Scoped to one conversation: the hits are filtered to it below. No
    // in: term, as the server matches that to the channel's handle (name),
    // which the store doesn't keep: its display name would match nothing.
    json::Writer w;
    w.beginObject();
    w.key("terms").value(query);
    w.key("is_or_search").value(false);
    w.key("page").value(0);
    w.key("per_page").value(60);
    w.endObject();
    _impl->api(
        "POST",
        str::concat({"/teams/", _creds.teamId, "/posts/search"}),
        w.take(),
        [this, done, onlyIn](json::Document &doc, const std::string &err) {
            if (!err.empty()) {
                if (done)
                    done({});
                return;
            }
            // Replies name their roots by id: those are looked up first, so
            // a hit opens in its thread.
            auto                     kept = std::make_shared<json::Document>(std::move(doc));
            std::vector<std::string> roots;
            for (json::Value p : kept->root()["posts"])
                if (onlyIn == kNoConv || _impl->convOfPost(p) == onlyIn)
                    roots.emplace_back(p["root_id"].str());
            _impl->ensureRoots(std::move(roots), [this, kept, done, onlyIn] {
                std::vector<SearchHit> hits;
                const json::Value      posts = kept->root()["posts"];
                for (json::Value id : kept->root()["order"]) {
                    const json::Value p = posts[id.str()];
                    const ConvRef     c = _impl->convOfPost(p);
                    if (c == kNoConv || Impl::skipPost(p) || (onlyIn != kNoConv && c != onlyIn))
                        continue;
                    SearchHit h;
                    h.conv   = c;
                    h.ts     = _impl->tsFor(std::string(p["id"].str()), p["create_at"].integer());
                    h.thread = _impl->knownTs(p["root_id"].str());
                    h.text   = toMrkdwn(p["message"].str(), _impl->names);
                    hits.push_back(std::move(h));
                }
                if (done)
                    done(std::move(hits));
            });
        }
    );
}

std::string Backend::messageLink(model::ConvRef conv, model::Ts ts, model::Ts thread) const {
    // A reply's own post: Mattermost opens it in its thread.
    const std::string &id = _impl->postId(ts);
    if (id.empty() || _impl->teamName.empty())
        return model::Backend::messageLink(conv, ts, thread);
    return str::concat({_impl->creds().server, "/", _impl->teamName, "/pl/", id});
}

namespace {

// A Mattermost id: 26 lower-case letters and digits.
bool postIdLike(std::string_view s) {
    return s.size() == 26 && std::all_of(s.begin(), s.end(), [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
           });
}

} // namespace

bool Backend::resolveLink(const std::string &url, LinkDone done) {
    Impl &d = *_impl;
    if (d.teamName.empty())
        return false;
    // This server (scheme, host and port) and this team's path.
    net::Url link, server;
    if (!link.parse(url) || !server.parse(d.creds().server) || link.host != server.host ||
        link.port != server.port || (link.port == 0 && link.scheme != server.scheme))
        return false;
    std::string_view path   = link.target;
    path                    = path.substr(0, path.find_first_of("?#"));
    // A server under a path prefix: its own path first.
    std::string_view prefix = server.target;
    if (prefix.ends_with('/'))
        prefix.remove_suffix(1);
    if (!path.starts_with(prefix))
        return false;
    path.remove_prefix(prefix.size());
    const std::string team = str::concat({"/", d.teamName, "/"});
    if (!path.starts_with(team))
        return false;
    path.remove_prefix(team.size());
    if (path.ends_with('/'))
        path.remove_suffix(1);
    // Answered on a later loop turn, never inside this call, and not once
    // this backend is gone.
    LinkDone answer = [this, done](LinkTarget t, const std::string &error) {
        _impl->app.post([done, t, error, a = std::weak_ptr<bool>(_impl->alive)] {
            if (!a.expired() && done)
                done(t, error);
        });
    };
    // …/archives/<channel id>/p<16 digits>[?thread_ts=…]: msga's own older
    // links (Slack's shape, a post's time as its ts).
    if (path.starts_with("archives/")) {
        path.remove_prefix(9);
        const size_t           slash = path.find('/');
        const std::string_view chan  = path.substr(0, slash);
        const std::string_view p =
            slash == std::string_view::npos ? std::string_view() : path.substr(slash + 1);
        if (!postIdLike(chan))
            return false;
        Ts ts = 0;
        if (p.size() == 17 && p.front() == 'p' &&
            std::all_of(p.begin() + 1, p.end(), [](char c) { return c >= '0' && c <= '9'; }))
            ts = model::Ts(std::stoll(std::string(p.substr(1))));
        d.linkChannel(std::string(chan), [this, ts, answer](ConvRef c, const std::string &err) {
            if (c == kNoConv)
                return answer({}, err);
            if (!ts) {
                LinkTarget t;
                t.conv = c;
                return answer(t, {});
            }
            if (const model::Message *m = _store.findMessage(c, ts)) { // loaded: no request
                LinkTarget t;
                t.conv   = c;
                t.ts     = ts;
                t.thread = m->isReply() ? m->threadTs : 0;
                return answer(t, {});
            }
            if (const std::string &id = _impl->postId(ts); !id.empty())
                return _impl->linkPost(id, answer); // its thread's root too
            _impl->linkPostAt(_store.conversation(c).id, ts, {}, answer);
        });
        return true;
    }
    // …/channels/<name>: the channel by its URL name (a-z, 0-9, '-', '_').
    if (path.starts_with("channels/")) {
        const std::string name(path.substr(9));
        if (name.empty() || !std::all_of(name.begin(), name.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
            }))
            return false;
        d.api(
            "GET",
            str::concat({"/teams/", _store.workspaceId, "/channels/name/", name}),
            {},
            [this, answer](json::Document &doc, const std::string &err) {
                LinkTarget t;
                if (err.empty())
                    t.conv = _impl->addUnjoined(doc.root());
                answer(t, t.conv == kNoConv ? (err.empty() ? "channel_not_found" : err) : "");
            }
        );
        return true;
    }
    // …/pl/<post id>: the post, and its thread's root when it is a reply.
    if (!path.starts_with("pl/") || !postIdLike(path.substr(3)))
        return false;
    d.linkPost(std::string(path.substr(3)), answer);
    return true;
}

model::Backend::EmojiUpload Backend::emojiUpload() const {
    EmojiUpload u;
    u.shown = true;
    if (!_impl->customEmoji)
        u.blocked = i18n::tr("Custom emoji are turned off on this server.");
    return u;
}

void Backend::addEmoji(std::string name, std::string path, Done done) {
    // POST /emoji: the picture as "image", {name, creator_id} as "emoji".
    // The answer is the new emoji, added to the Store at once (emoji_added
    // follows, for everyone else).
    json::Writer w;
    w.beginObject();
    w.key("name").value(name);
    w.key("creator_id").value(_impl->creds().userId);
    w.endObject();
    _impl->postForm(
        "/emoji",
        [path = std::move(path), meta = w.str()](net::Multipart &mp) {
            std::string data;
            if (!file::readAll(path, &data))
                return false;
            const std::string_view file = file::baseName(path);
            mp.field("emoji", meta);
            mp.file("image", file, mime::fromNameOr(file), data);
            return true;
        },
        [this, done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (err.empty())
                _impl->addEmoji(doc.root());
            else
                LOG_INFO("mattermost", "POST /emoji: %s", err.c_str());
            if (done)
                done(err.empty(), err);
        }
    );
}

void Backend::loadMessage(model::ConvRef conv, model::Ts ts, MessageDone done) {
    if (const model::Message *m = _store.findMessage(conv, ts))
        return _impl->app.post([done, copy = std::make_shared<model::Message>(m->clone())] {
            if (done)
                done(true, std::move(*copy));
        });
    const std::string &id = _impl->postId(ts);
    if (id.empty())
        return _impl->app.post([done] {
            if (done)
                done(false, {});
        });
    _impl->api(
        "GET", "/posts/" + id, {}, [this, done](json::Document &doc, const std::string &err) {
            if (!err.empty()) {
                if (done)
                    done(false, {});
                return;
            }
            // A reply: its root's Ts first (threadTs), fetched when not known.
            auto kept = std::make_shared<json::Document>(std::move(doc));
            _impl->ensureRoots({std::string(kept->root()["root_id"].str())}, [this, kept, done] {
                if (done)
                    done(true, _impl->toMessage(kept->root()));
            });
        }
    );
}

void Backend::setWindowVisible(bool visible) {
    if (visible == _visible)
        return;
    _visible = visible;
    if (_impl->pollTimer) // the socket is down: the poll at the new pace
        _impl->armPoll();
    _impl->session->setVisible(_impl->sink, visible);
}

void Backend::reconnectForTest() {
    _impl->session->reconnect();
}

void Backend::checkAliveForTest() {
    _impl->session->checkAlive();
}

void Backend::pollStatusesForTest() {
    _impl->session->pollStatuses();
}

void Backend::resolveUser(model::UserRef u) {
    if (u < _store.userCount() && _store.user(u).placeholder)
        _impl->fetchMissingUsers();
}

void Backend::requestPresence(model::UserRef u) {
    if (u >= _store.userCount())
        return;
    if (!_store.user(u).id.empty())
        _impl->session->fetchStatuses({_store.user(u).id});
}

} // namespace mattermost

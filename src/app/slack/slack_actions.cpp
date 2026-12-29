// SlackBackend's write side (see slack_backend.h): the Web API write calls
// together with their optimistic Store updates.
//
// Every change lands in the Store first and the Web API call follows; a
// definitive rejection puts the old state back. A transport failure says
// nothing about whether a write landed, so it never rolls back — except for
// a send, which reconciles: Slack has no idempotency key, so a post that may
// or may not have arrived is looked for in recent history before it is ever
// posted again (a blind retransmit would duplicate the message).
#include "app/model/download.h"
#include "app/model/image_size.h"
#include "app/model/jobs.h"
#include "app/model/timers.h"
#include "app/model/upload_jobs.h"
#include "app/slack/slack_backend.h"
#include "app/mrkdwn/markdown.h"
#include "app/mrkdwn/mrkdwn.h"
#include "app/slack/slack_json.h"
#include "base/crypto.h"
#include "base/file.h"
#include "base/i18n.h"
#include "base/log.h"
#include "base/mime.h"
#include "base/str.h"
#include "base/time.h"
#include "plat/plat.h"

#include <algorithm>
#include <utility>
#include "prim/fn.h"
#include "prim/sort.h"

namespace slack {

using model::ConvRef;
using model::Ts;

namespace {

constexpr int kUploadScans     = 6; // history scans for a finished upload
constexpr int kUploadTimeoutMs = 300000;

// The request may have reached Slack or not: a transport failure or a rate
// limit. Anything else is Slack's own verdict.
bool transient(const std::string &e) {
    return isTransportError(e) || e == "ratelimited";
}

// Slack entity-escapes bare & < > in stored text; unescape both sides so a
// sent text compares equal to its stored form.
std::string unescaped(std::string_view t) {
    const std::string out = mrkdwn::decodeEntities(t);
    return std::string(str::trim(out));
}

// Slack's code in words where there are some.
std::string friendlySendError(const std::string &e) {
    static const struct {
        const char *code, *text;
    } kText[] = {
        {"cannot_reply_to_message", N_("You can't reply to this message.")},
        {"not_in_channel", N_("You're not a member of this channel.")},
        {"is_archived", N_("This conversation is archived.")},
        {"msg_too_long", N_("The message is too long.")},
        {"channel_not_found", N_("This conversation no longer exists.")},
        {"restricted_action", N_("You don't have permission to post here.")},
        {"no_permission", N_("You don't have permission to post here.")},
        // chat.scheduleMessage's and drafts.create's own
        {"time_in_past", N_("That time has already passed.")},
        {"time_too_far", N_("Messages can be scheduled up to 120 days ahead.")},
        {"attached_draft_exists",
         N_("Slack has an unsent draft in this conversation. Send or clear it first.")},
    };
    for (const auto &t : kText)
        if (e == t.code)
            return i18n::tr(t.text);
    return e;
}

// Why a file's bytes didn't go up, in words (the upload job's error).
std::string uploadError(const net::Response &r) {
    if (r.error == "timeout")
        return i18n::tr("timed out");
    if (!r.error.empty())
        return i18n::tr("couldn't reach Slack");
    if (r.status == 413)
        return i18n::tr("the file is too large");
    return i18n::arg(i18n::tr("HTTP %1"), str::number(int64_t(r.status)));
}

// A missing scope is fixed by signing in again.
std::string withReauthHint(std::string message, const std::string &err) {
    if (err == "missing_scope")
        message +=
            i18n::tr(" \xE2\x80\x94 sign in to this workspace again to grant the new permission");
    return message;
}

// "30", "45m", "2h", "1h 30m", "1 hour" → minutes;
// "off" / "end" / "resume" → 0; anything else (an empty argument too) → -1.
int parseDndMinutes(std::string_view args) {
    const std::string a = str::asciiLower(str::trim(args));
    if (a == "off" || a == "end" || a == "resume")
        return 0;
    // ^(?:(\d+)\s*h[a-z]*)?\s*(?:(\d+)\s*(?:m[a-z]*)?)?$
    size_t i     = 0;
    auto   space = [&] {
        while (i < a.size() && (a[i] == ' ' || a[i] == '\t'))
            ++i;
    };
    auto digits = [&](int64_t *v) {
        const size_t from = i;
        while (i < a.size() && a[i] >= '0' && a[i] <= '9' && i - from < 9)
            *v = *v * 10 + (a[i++] - '0');
        return i > from && !(i < a.size() && a[i] >= '0' && a[i] <= '9');
    };
    auto word = [&] {
        while (i < a.size() && a[i] >= 'a' && a[i] <= 'z')
            ++i;
    };
    int64_t      h = 0, m = 0;
    bool         haveH = false, haveM = false;
    const size_t start = i;
    if (digits(&h)) {
        space();
        if (i < a.size() && a[i] == 'h') {
            haveH = true;
            word();
        } else { // no "h": these digits are the minutes
            i = start;
            h = 0;
        }
    }
    space();
    if (i < a.size()) {
        if (!digits(&m))
            return -1;
        haveM = true;
        space();
        if (i < a.size() && a[i] == 'm')
            word();
    }
    if (i != a.size() || (!haveH && !haveM))
        return -1;
    const int64_t minutes = h * 60 + m;
    return minutes > 0 && minutes < 1000000 ? int(minutes) : -1;
}

} // namespace

// The answer-or-error call most writes are: a cancel is silent (the backend
// is going), a failure is logged and `done` hears it; on ok, onOk(doc) runs
// first, then done(true).
void SlackBackend::api(
    std::string_view                       method,
    std::string                            form,
    prim::Fn<void(const json::Document &)> onOk,
    Done                                   done
) {
    api(method,
        std::move(form),
        [m    = std::string(method),
         onOk = std::move(onOk),
         done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            if (!err.empty())
                LOG_WARN("slack", "%s: %s", m.c_str(), err.c_str());
            else if (onOk)
                onOk(doc);
            if (done)
                done(err.empty(), err);
        });
}

struct SlackBackend::Write {
    explicit Write(SlackBackend &b) : b(b) {}

    struct Batch;
    // One send from the pending copy to the confirmed message.
    struct Send {
        ConvRef                  conv  = model::kNoConv;
        Ts                       local = 0, thread = 0;
        std::string              text;     // exactly what chat.postMessage is given
        std::string              blocks;   // its Block Kit blocks (JSON), "" = none
        std::string              metadata; // message metadata (JSON), "" = none
        std::string              oldest;   // the reconcile scan's exclusive lower bound
        std::vector<std::string> fileIds;  // uploads: what the shared message carries
        bool                     broadcast  = false;
        bool                     withFiles  = false; // an upload (msga: "Upload failed")
        bool                     awaitShare = false; // an upload's done waits for its ts
        bool                     undone     = false; // taken back while in flight (undo send)
        int                      attempts   = 0;
        model::UploadJobs::Id    job        = 0; // an upload's background job
        std::weak_ptr<Batch>     batch;          // an upload's files going up
        Ts                       server = 0;     // the confirmed message's ts
        Done                     done;
        void                     finish(bool ok, const std::string &err) {
            if (auto cb = std::exchange(done, nullptr))
                cb(ok, err);
        }
    };
    using SendPtr = std::shared_ptr<Send>;

    SlackBackend        &b;
    std::vector<SendPtr> sends; // in flight
    // Confirmed sends, local ts → server ts: an undo (or edit) that names the
    // pending copy after it turned into the real message. Recent ones only.
    struct Confirmed {
        ConvRef conv;
        Ts      local, server;
    };
    std::vector<Confirmed> confirmed;
    model::OneShotTimers   timers{b._app}; // cancelled with the Write
    model::UploadJobs      uploads{b._store};
    Ts                     lastLocal        = 0;
    bool                   savedUnavailable = false, threadMarkUnavailable = false;
    // The token refused message metadata: agent posts go without the marker.
    bool                   metadataRefused = false;
    MyProfile              profile; // the last users.profile.get (updateProfile diffs it)
    bool                   profileLoaded = false;

    model::Store      &store() { return b._store; }
    const std::string &meId() { return store().user(store().me).id; }

    void later(int ms, prim::Fn<void()> fn) { timers.after(ms, std::move(fn)); }
    // `done` later, never from inside the call (the Backend contract).
    void post(prim::Fn<void()> fn) { model::postWhileAlive(b._app, b._alive, std::move(fn)); }
    // `done` answered later with `args`, without a call (nothing to do, or
    // refused here); a null one is never called.
    template <class Fn, class... Args>
    void answer(Fn done, Args... args) {
        if (done)
            post([done = std::move(done), ... args = std::move(args)] { done(args...); });
    }

    // A request outside the form-encoded Web API (an upload's bytes, a
    // multipart photo, a file's bytes), on the transfer pool: the backend's
    // destructor cancels it.
    void raw(net::Request req, prim::Fn<void(net::Response)> done) {
        b.transfers().send(std::move(req), std::move(done));
    }

    // A best-effort write: `undo` reverts its optimistic Store change when
    // Slack rejects it outright; `fine` is the error that means "already so".
    // Only for writes that are safe to repeat (reactions, pins, stars, mark,
    // leave, files.delete — "already so" is fine): they ride the read path,
    // so a lost connection, a gateway page or a 429 is retried with backoff
    // instead of landing only locally.
    void write(
        std::string_view method, std::string form, prim::Fn<void()> undo, const char *fine = nullptr
    ) {
        b.readCall(
            std::string(method),
            std::move(form),
            [m    = std::string(method),
             undo = std::move(undo),
             fine](const json::Document &, const std::string &err) {
                if (err.empty() || err == "cancelled" || (fine && err == fine))
                    return;
                LOG_WARN("slack", "%s: %s", m.c_str(), err.c_str());
                if (!transient(err) && undo)
                    undo();
            }
        );
    }

    // Mute sync: users.prefs.set can only write the whole muted_channels
    // list, so every change is a read-modify-write, one cycle at a time: a
    // fresh users.prefs.get, the wishes applied to the list it returns (its
    // order kept, nothing else touched), and users.prefs.set only when that
    // changes it. A mute or unmute made in Slack since the last read survives;
    // only one made inside the get-to-set round trip can still be lost, as
    // the API offers no compare-and-set. The set is never re-sent as is: a
    // failed one is checked by another read (it may have landed with its
    // answer lost), and a passing fault (a 5xx, a lost connection, a rate
    // limit) starts the whole cycle again later, from a fresh list. A refusal
    // puts the wishes back to what Slack holds; when even the read fails, to
    // what they were. Wishes made meanwhile wait for the next cycle. Any
    // error counts, "cancelled" too: a transport's own cancel can reach here,
    // while the backend's teardown runs no callback at all.
    struct MuteWish {
        bool want;   // muted or not, as asked
        bool before; // the flag before the first wish: what a failure restores
    };
    static constexpr int kMuteRetries = 5; // cycles again after a passing fault
    std::unordered_map<std::string, MuteWish> muteWaiting, muteSending;
    bool                                      muteBusy    = false;
    int                                       muteRetries = 0; // passing faults in a row

    void mute(const std::string &id, bool want, bool before) {
        if (const auto it = muteWaiting.find(id); it != muteWaiting.end()) {
            it->second.want = want;
        } else {
            // Over a wish still out: a failure restores what that one would.
            if (const auto out = muteSending.find(id); out != muteSending.end())
                before = out->second.before;
            muteWaiting.emplace(id, MuteWish{want, before});
        }
        if (!muteBusy)
            muteCycle();
    }

    // The newest wish for id that Slack has not confirmed yet (null: none).
    const MuteWish *muteWish(const std::string &id) const {
        if (const auto it = muteWaiting.find(id); it != muteWaiting.end())
            return &it->second;
        if (const auto it = muteSending.find(id); it != muteSending.end())
            return &it->second;
        return nullptr;
    }

    void muteCycle() {
        if (muteWaiting.empty()) {
            muteBusy    = false;
            muteRetries = 0;
            return;
        }
        muteBusy    = true;
        muteSending = std::move(muteWaiting);
        muteWaiting.clear();
        b.readCall(
            "users.prefs.get", {}, [this](const json::Document &doc, const std::string &err) {
                std::vector<std::string> list;
                if (!err.empty()) {
                    LOG_WARN("slack", "users.prefs.get (mute): %s", err.c_str());
                    muteFailed();
                    return;
                }
                if (!mapjson::mutedChannels(doc.root()["prefs"], list)) {
                    // No such pref for this account: mutes stay local, as
                    // they were before Slack's list was read.
                    for (const auto &[id, w] : muteSending)
                        if (w.want)
                            b._mutedOffline.insert(id);
                        else
                            b._mutedOffline.erase(id);
                    b._muteLocalOnly = true;
                    muteSending.clear();
                    muteCycle();
                    return;
                }
                std::unordered_set<std::string> now(list.begin(), list.end());
                std::vector<std::string>        next;
                for (std::string &id : list) {
                    const auto it = muteSending.find(id);
                    if (it == muteSending.end() || it->second.want)
                        next.push_back(std::move(id));
                }
                bool changed = next.size() != list.size();
                for (const auto &[id, w] : muteSending)
                    if (w.want && !now.count(id)) {
                        next.push_back(id);
                        changed = true;
                    }
                if (!changed) {
                    muteConfirmed(std::move(next), true);
                    return;
                }
                muteSet(std::move(next));
            }
        );
    }

    void muteSet(std::vector<std::string> next) {
        std::string channels;
        for (const std::string &id : next) {
            if (!channels.empty())
                channels += ',';
            channels += id;
        }
        json::Writer w;
        w.beginObject().key("muted_channels").value(channels).endObject();
        // Once, no automatic retry: a re-send later would carry this list
        // over changes Slack has had since.
        b.api(
            "users.prefs.set",
            net::formEncode({{"prefs", w.str()}, {"reason", "update-muted-channels"}}),
            [this, next = std::move(next)](const json::Document &, const std::string &err) mutable {
                if (err.empty()) {
                    muteConfirmed(std::move(next), true);
                    return;
                }
                LOG_WARN("slack", "users.prefs.set (mute): %s", err.c_str());
                muteCheck(
                    (isTransientSlackError(err) || isTransportError(err) || err == "ratelimited" ||
                     err == "cancelled") &&
                    muteRetries < kMuteRetries
                );
            }
        );
    }

    // After a failed set: what Slack holds now decides. All the wishes are
    // in it (the set landed): done. Else a passing fault cycles again later,
    // from a fresh read; a refusal leaves Slack's list standing.
    void muteCheck(bool again) {
        b.readCall(
            "users.prefs.get",
            {},
            [this, again](const json::Document &doc, const std::string &err) {
                std::vector<std::string> list;
                if (!err.empty() || !mapjson::mutedChannels(doc.root()["prefs"], list)) {
                    muteFailed();
                    return;
                }
                const std::unordered_set<std::string> now(list.begin(), list.end());
                bool                                  landed = true;
                for (const auto &[id, w] : muteSending)
                    landed = landed && w.want == (now.count(id) != 0);
                if (landed || !again) {
                    muteConfirmed(std::move(list), landed);
                    return;
                }
                b.adoptMuted(std::unordered_set<std::string>(now));
                for (auto &[id, w] : muteSending) // a newer wish stays newer
                    if (const auto it = muteWaiting.find(id); it == muteWaiting.end())
                        muteWaiting.emplace(id, w);
                    else
                        it->second.before = w.before;
                muteSending.clear();
                ++b._muteEpoch;
                b.restyleMutes(); // Slack's own changes show while this waits
                const int64_t speed = testSpeedup();
                later(int(retryBackoffMs(muteRetries++) / speed), [this] {
                    muteBusy = false;
                    muteCycle();
                });
            }
        );
    }

    // Slack's list as it now stands. applied: it holds the sent wishes, so
    // they also retire the matching local-only mutes. An unmute of a
    // local-only mute retires it either way: it never needed Slack.
    void muteConfirmed(std::vector<std::string> list, bool applied) {
        b.adoptMuted(
            std::unordered_set<std::string>(
                std::make_move_iterator(list.begin()), std::make_move_iterator(list.end())
            )
        );
        retireLocal(applied);
        muteSending.clear();
        muteRetries = 0;
        ++b._muteEpoch;
        b.restyleMutes();
        muteCycle();
    }

    void retireLocal(bool applied) {
        bool dropped = false;
        for (const auto &[id, w] : muteSending)
            if (applied || !w.want)
                dropped = b._mutedLocal.erase(id) != 0 || dropped;
        if (dropped)
            b.mutesSaved();
    }

    // Nothing is known of Slack's list: each sent wish not overtaken by a
    // newer one goes back to what Slack last said (else to its old flag).
    // With no list read yet, one is asked for, so Slack's mutes still show.
    void muteFailed() {
        retireLocal(false);
        const std::unordered_map<std::string, MuteWish> sent = std::move(muteSending);
        muteSending.clear();
        muteRetries = 0;
        ++b._muteEpoch;
        model::Store &s = b._store;
        for (const auto &[id, w] : sent) {
            if (muteWaiting.count(id))
                continue;
            const ConvRef r = s.findConversation(id);
            if (r == model::kNoConv)
                continue;
            const bool muted = b._mutedKnown ? b.mutedNow(id, w.before) : w.before;
            if (s.conversation(r).muted != muted)
                s.updateConversation(r, [muted](model::Conversation &c) { c.muted = muted; });
        }
        if (!b._mutedKnown && muteWaiting.empty())
            b.rereadMutes();
        muteCycle();
    }

    // Read cursors (conversations.mark per conversation,
    // subscriptions.thread.mark per thread), one at a time per cursor: two
    // in flight may land in either order, and the cursor must end where the
    // user last put it (read, then "Mark unread"). While one is out, only
    // the newest waiting form is kept and sent once it answers.
    struct Mark {
        std::string key, waiting; // waiting: the next form to send ("" none)
        bool        inFlight = false;
    };
    std::vector<Mark> marks;

    void mark(const std::string &channel, std::string ts) {
        markCursor(
            "conversations.mark", channel, net::formEncode({{"channel", channel}, {"ts", ts}})
        );
    }
    void markThread(const std::string &channel, Ts root, std::string form) {
        markCursor(
            "subscriptions.thread.mark", channel + "/" + model::formatTs(root), std::move(form)
        );
    }

    void markCursor(const char *method, const std::string &key, std::string form) {
        Mark *m = nullptr;
        for (auto &x : marks)
            if (x.key == key)
                m = &x;
        if (!m) {
            marks.push_back({key, {}, false});
            m = &marks.back();
        }
        if (m->inFlight) {
            m->waiting = std::move(form);
            return;
        }
        m->inFlight = true;
        // Retried like a read: a lost mark leaves the chat unread elsewhere.
        b.readCall(
            method,
            std::move(form),
            [this, method, key](const json::Document &, const std::string &err) {
                if (!err.empty() && err != "cancelled") {
                    LOG_WARN("slack", "%s: %s", method, err.c_str());
                    // The thread cursor is an internal method: off for good
                    // where the token can't call it.
                    if (std::string_view(method) == "subscriptions.thread.mark" &&
                        isMethodUnavailable(err))
                        threadMarkUnavailable = true;
                }
                for (size_t i = 0; i < marks.size(); ++i) {
                    if (marks[i].key != key)
                        continue;
                    marks[i].inFlight = false;
                    std::string next  = std::move(marks[i].waiting);
                    marks.erase(marks.begin() + i);
                    if (!next.empty())
                        markCursor(method, key, std::move(next));
                    return;
                }
            }
        );
    }

    // My reaction on one message and emoji, one call at a time, in order: a
    // retried add must never land after the remove that followed it. While one is out, only the
    // latest wanted state is kept and sent once it answers, if it differs.
    struct Reaction {
        ConvRef     conv;
        Ts          ts;
        std::string name;
        int         want = -1; // the state wanted next (-1 none)
    };
    std::vector<Reaction> reactions; // in flight

    // Following a thread, the same way: one call at a time per thread, in
    // order, the latest wish sent once it answers. A refusal puts the
    // follow state back; any answer lets the feed rule on it again.
    struct Follow {
        ConvRef conv;
        Ts      root;
        int     want = -1; // the state wanted next (-1 none)
    };
    std::vector<Follow> follows; // in flight

    void follow(ConvRef conv, Ts root, bool on) {
        for (Follow &f : follows)
            if (f.conv == conv && f.root == root) {
                f.want = on;
                return;
            }
        follows.push_back({conv, root, -1});
        const char *method = on ? "subscriptions.thread.add" : "subscriptions.thread.remove";
        b.readCall(
            method,
            b.threadSubForm(conv, root),
            [this, conv, root, on, method](const json::Document &, const std::string &err) {
                int want = -1;
                for (size_t i = 0; i < follows.size(); ++i)
                    if (follows[i].conv == conv && follows[i].root == root) {
                        want = follows[i].want;
                        follows.erase(follows.begin() + long(i));
                        break;
                    }
                if (err == "cancelled")
                    return; // the backend is going away
                const bool fine = err.empty();
                if (!fine)
                    LOG_WARN("slack", "%s: %s", method, err.c_str());
                if (want >= 0 && bool(want) != on) {
                    follow(conv, root, bool(want)); // the newer wish goes out now
                    return;
                }
                if (!fine && !transient(err)) {
                    // Off for good only where the token can't call the
                    // method at all (not a refusal of this one thread).
                    if (err == "unknown_method" || err == "method_deprecated" ||
                        err == "not_allowed_token_type" || err == "missing_scope")
                        b._followUnavailable = true;
                    b.setFollowLocal(conv, root, !on); // refused: back as it was
                }
                b.followSettled(conv, root);
            }
        );
    }

    void react(ConvRef conv, Ts ts, const std::string &name, bool add) {
        for (Reaction &r : reactions)
            if (r.conv == conv && r.ts == ts && r.name == name) {
                r.want = add;
                return;
            }
        reactions.push_back({conv, ts, name, -1});
        b.readCall(
            add ? "reactions.add" : "reactions.remove",
            net::formEncode(
                {{"channel", b.convId(conv)}, {"timestamp", model::formatTs(ts)}, {"name", name}}
            ),
            [this, conv, ts, name, add](const json::Document &, const std::string &err) {
                int want = -1;
                for (size_t i = 0; i < reactions.size(); ++i)
                    if (reactions[i].conv == conv && reactions[i].ts == ts &&
                        reactions[i].name == name) {
                        want = reactions[i].want;
                        reactions.erase(reactions.begin() + long(i));
                        break;
                    }
                const bool fine = err.empty() || err == "cancelled" ||
                                  err == (add ? "already_reacted" : "no_reaction");
                if (!fine)
                    LOG_WARN("slack", "reactions.%s: %s", add ? "add" : "remove", err.c_str());
                if (want >= 0 && bool(want) != add) {
                    react(conv, ts, name, bool(want)); // the newer wish goes out now
                    return;
                }
                // Refused outright, nothing newer: the Store goes back.
                if (!fine && !transient(err))
                    b._store.setReaction(conv, ts, name, b._store.me, !add);
            }
        );
    }

    Ts nextLocalTs(ConvRef conv) {
        Ts ts = std::max(base::nowMicros(), lastLocal + 1);
        while (store().findMessage(conv, ts))
            ++ts;
        return lastLocal = ts;
    }
    Ts serverTs(ConvRef conv, Ts ts) const {
        for (const Confirmed &c : confirmed)
            if (c.conv == conv && c.local == ts)
                return c.server;
        return ts;
    }

    // ── Sending ─────────────────────────────────────────────────────────────
    SendPtr begin(ConvRef conv, std::string text, Ts thread, bool broadcast, Done done) {
        auto st       = std::make_shared<Send>();
        st->conv      = conv;
        st->thread    = thread;
        st->broadcast = broadcast && thread;
        st->done      = std::move(done);
        if (conv >= store().conversationCount()) {
            post([st] { st->finish(false, "channel_not_found"); });
            return nullptr;
        }
        if (thread)
            b.followThread(conv, thread); // replying follows the thread
        // Only messages newer than the newest the server gave us can be this
        // one; a fresh conversation falls back to the clock.
        const Ts latest = store().conversation(conv).latest;
        st->oldest      = latest ? model::formatTs(latest) : str::number(base::nowSecs() - 60);
        model::Message m;
        m.ts = st->local = nextLocalTs(conv);
        m.threadTs       = thread;
        m.user           = store().me;
        m.text           = text;
        m.pending        = true;
        st->text         = std::move(text);
        if (st->broadcast) // the channel shows it at once too
            store().addBroadcast(conv, std::move(m));
        else
            store().addMessage(conv, std::move(m));
        sends.push_back(st);
        return st;
    }

    void postAttempt(SendPtr st) {
        std::string form;
        addParam(form, "channel", b.convId(st->conv));
        addParam(form, "text", st->text);
        if (!st->blocks.empty())
            addParam(form, "blocks", st->blocks);
        if (st->thread)
            addParam(form, "thread_ts", model::formatTs(st->thread));
        if (st->broadcast)
            addParam(form, "reply_broadcast", "true");
        if (!st->metadata.empty())
            addParam(form, "metadata", st->metadata);
        b.api(
            "chat.postMessage",
            std::move(form),
            [this, st](const json::Document &doc, const std::string &err) {
                if (!st->metadata.empty() && metadataError(err)) {
                    // Refused outright, so nothing was posted: again, unmarked.
                    LOG_INFO(
                        "slack", "chat.postMessage: %s, posting without metadata", err.c_str()
                    );
                    metadataRefused = true;
                    st->metadata.clear();
                    return postAttempt(st);
                }
                if (err.empty()) {
                    // Confirmed from the answer itself, not a later echo.
                    const json::Value r = doc.root();
                    model::Message    m = mapjson::toMessage(r["message"], store());
                    if (!m.ts)
                        m.ts = model::parseTs(r["ts"].str());
                    confirm(st, std::move(m));
                } else if (err != "cancelled") {
                    retryOrFail(st, err);
                }
            }
        );
    }

    void retryOrFail(SendPtr st, const std::string &err) {
        if (!transient(err))
            return fail(st, err);
        const int delay = retryBackoffMs(st->attempts++);
        LOG_INFO("slack", "send: %s, reconciling in %d ms", err.c_str(), delay);
        later(delay, [this, st] { reconcile(st); });
    }

    // Was the lost post delivered after all? Own author + same text after
    // the anchor: confirm it; absent: safe to post again.
    void reconcile(SendPtr st) {
        scanRecent(
            st, st->oldest, "100", [this, st](const json::Document &doc, const std::string &err) {
                if (err == "cancelled")
                    return;
                if (!err.empty())
                    return retryOrFail(st, err);
                const std::string want = unescaped(st->text);
                for (json::Value o : doc.root()["messages"]) {
                    const Ts ts = model::parseTs(o["ts"].str());
                    if (st->thread && ts == st->thread)
                        continue; // the root, not a reply
                    if (o["user"].str() != meId() || unescaped(o["text"].str()) != want)
                        continue;
                    LOG_INFO(
                        "slack", "send: %s was delivered after all", model::formatTs(ts).c_str()
                    );
                    return confirm(st, mapjson::toMessage(o, store()));
                }
                postAttempt(st);
            }
        );
    }

    // sendWithFiles / sendFilesBroadcast.
    void sendFiles(
        ConvRef                  conv,
        std::string              text,
        Ts                       thread,
        bool                     broadcast,
        std::vector<std::string> files,
        Done                     done
    ) {
        auto st = begin(conv, std::move(text), thread, broadcast, std::move(done));
        if (!st)
            return;
        if (files.empty())
            return postAttempt(std::move(st));
        st->withFiles = true;
        // The pending copy shows the files at once (local previews).
        store().updateMessage(conv, st->local, [&files](model::Message &m) {
            for (const std::string &p : files)
                m.extras().files.push_back(model::fileFromPath(p));
        });
        upload(std::move(st), files);
    }

    // The recent messages a send is looked for in: the conversation's (or
    // the thread's) after `oldest`, up to `limit`.
    void scanRecent(const SendPtr &st, std::string_view oldest, const char *limit, ApiDone done) {
        std::string form;
        addParam(form, "channel", b.convId(st->conv));
        addParam(form, "oldest", oldest);
        addParam(form, "limit", limit);
        if (st->thread)
            addParam(form, "ts", model::formatTs(st->thread));
        b.api(
            st->thread ? "conversations.replies" : "conversations.history",
            std::move(form),
            std::move(done)
        );
    }

    void    forget(const SendPtr &st) { std::erase(sends, st); }
    // The upload in flight whose job is `jobId`, or null.
    SendPtr uploadOf(ConvRef conv, const std::string &jobId) const {
        for (const SendPtr &st : sends)
            if (st->conv == conv && st->job && model::UploadJobs::key(st->job) == jobId)
                return st;
        return nullptr;
    }

    // The server's copy replaces the pending one.
    void confirm(SendPtr st, model::Message m) {
        forget(st);
        if (m.user == model::kNoUser)
            m.user = store().me;
        if (!m.threadTs && st->thread)
            m.threadTs = st->thread;
        m.pending = false;
        if (st->undone) { // undo send while in flight: the server copy goes too
            if (m.ts)
                deleteMessage(st->conv, m.ts, nullptr);
            return st->finish(false, "message_deleted");
        }
        const Ts   ts    = m.ts;
        const bool reply = m.isReply();
        st->server       = ts;
        store().removeMessage(st->conv, st->local);
        if (ts) {
            if (st->broadcast)
                store().addBroadcast(st->conv, std::move(m));
            else
                store().addMessage(st->conv, std::move(m));
            if (confirmed.size() >= 16)
                confirmed.erase(confirmed.begin());
            confirmed.push_back({st->conv, st->local, ts});
            if (!reply) // my own message reads the conversation up to it
                store().markRead(st->conv, ts);
            if (st->broadcast && st->withFiles && !b._creds.sessionAuth())
                broadcastShared(st);
        }
        st->finish(true, {});
    }

    void fail(SendPtr st, const std::string &err) {
        forget(st);
        LOG_WARN("slack", "send failed: %s", err.c_str());
        if (st->undone) {
            uploads.stopped(st->job);
        } else {
            store().removeMessage(st->conv, st->local);
            // A failed send: the ghost goes and the banner says why (the text
            // is not put back in the composer); an upload's job too.
            const std::string why = friendlySendError(err);
            uploads.failed(st->job, why);
            if (b.onError)
                b.onError(
                    st->withFiles ? i18n::arg(i18n::tr("Upload failed: %1"), why)
                                  : i18n::arg(i18n::tr("Couldn't send message: %1"), why)
                );
        }
        st->finish(false, err);
    }

    // ── Agent posts (Backend::postAgentReply) ───────────────────────────────
    // The marker, unless this token refused it.
    std::string agentMetadata() const {
        if (metadataRefused)
            return {};
        json::Writer w;
        w.beginObject().key("event_type").value(model::Backend::kAgentReplyEvent);
        w.key("event_payload").beginObject().endObject().endObject();
        return w.str();
    }
    // chat.postMessage's / chat.update's metadata codes
    // (metadata_must_be_sent_from_app, invalid_metadata_format …).
    static bool metadataError(const std::string &err) {
        return str::startsWith(err, "metadata_") || str::startsWith(err, "invalid_metadata");
    }
    // chat.update of an agent post: safe to repeat, so it rides the read
    // path (lost connections and 429s waited out).
    void updateAgent(
        ConvRef conv, Ts ts, std::string text, std::string blocks, std::string metadata, Done done
    ) {
        std::string form;
        addParam(form, "channel", b.convId(conv));
        addParam(form, "ts", model::formatTs(ts));
        addParam(form, "text", text);
        addParam(form, "parse", "none"); // as edit(): mrkdwn, not "client"
        if (!blocks.empty())
            addParam(form, "blocks", blocks);
        if (!metadata.empty())
            addParam(form, "metadata", metadata);
        b.readCall(
            "chat.update",
            std::move(form),
            [this, conv, ts, text, blocks, metadata, done = std::move(done)](
                const json::Document &doc, const std::string &err
            ) mutable {
                if (err == "cancelled")
                    return;
                if (!metadata.empty() && metadataError(err)) {
                    metadataRefused = true;
                    return updateAgent(
                        conv, ts, std::move(text), std::move(blocks), {}, std::move(done)
                    );
                }
                if (!err.empty()) {
                    LOG_WARN("slack", "chat.update: %s", err.c_str());
                } else {
                    // Slack's copy (links, mentions normalised; the blocks).
                    model::Message fresh = mapjson::toMessage(doc.root()["message"], store());
                    store().updateMessage(conv, ts, [&](model::Message &x) {
                        x.text   = fresh.text.empty() ? text : std::move(fresh.text);
                        x.edited = true;
                        if (fresh.extra)
                            x.extras().blocks = std::move(fresh.extra->blocks);
                        else if (x.extra)
                            x.extra->blocks.clear();
                    });
                }
                if (done)
                    done(err.empty(), err);
            }
        );
    }

    // ── Uploads (files.getUploadURLExternal → bytes → completeUploadExternal)
    // Each file goes up on its own; the share waits for the last one. The
    // send's background job (uploads) shows the bytes going up and ends with
    // the share, its failure, or Stop / undo.
    struct Batch {
        SendPtr                     st;
        int                         pending = 0;
        std::vector<std::string>    titles;          // parallel to st->fileIds
        std::string                 failures;        // "name: why; …" for those that didn't go up
        std::vector<int64_t>        sent, size;      // per readable file, for the bar
        std::vector<net::RequestId> posts;           // per readable file: its bytes going up, or 0
        bool                        sharing = false; // completeUploadExternal sent: past Stop
        void                        addFailure(std::string_view name, const std::string &why) {
            failures = str::concat({failures, failures.empty() ? "" : "; ", name, ": ", why});
        }
    };

    // The files are read on a worker (they may be large), then each goes
    // up in the order given; the pending copy already shows them.
    void upload(SendPtr st, const std::vector<std::string> &paths) {
        struct Read {
            std::string                  path;
            std::shared_ptr<std::string> data = std::make_shared<std::string>();
            bool                         ok   = false;
        };
        st->job    = uploads.begin(st->conv, paths);
        auto reads = std::make_shared<std::vector<Read>>();
        for (const std::string &path : paths)
            reads->push_back({path});
        model::runInBackground(
            b._app,
            [reads] {
                for (Read &r : *reads)
                    r.ok = file::readAll(r.path, r.data.get());
            },
            [this, alive = b._alive, st, reads] {
                if (!*alive)
                    return;
                if (st->undone) { // undo send while the files were read: nothing went up
                    forget(st);
                    uploads.stopped(st->job);
                    return st->finish(false, "message_deleted");
                }
                auto batch = std::make_shared<Batch>();
                batch->st  = st;
                st->batch  = batch;
                for (Read &r : *reads) {
                    if (!r.ok) {
                        LOG_WARN("slack", "upload: cannot read %s", r.path.c_str());
                        batch->addFailure(file::baseName(r.path), i18n::tr("couldn't read it"));
                        continue;
                    }
                    batch->sent.push_back(0);
                    batch->size.push_back(int64_t(r.data->size()));
                    batch->posts.push_back(0);
                }
                for (Read &r : *reads)
                    if (r.ok)
                        sendFile(
                            batch,
                            batch->pending++,
                            std::string(file::baseName(r.path)),
                            std::move(r.data)
                        );
                if (!batch->pending) // nothing readable: no callback will ever settle it
                    fail(st, batch->failures);
            }
        );
    }

    // File `i` of the batch (its index in sent / size).
    void sendFile(
        const std::shared_ptr<Batch> &batch,
        int                           i,
        std::string                   name,
        std::shared_ptr<std::string>  data
    ) {
        b.api(
            "files.getUploadURLExternal",
            net::formEncode({{"filename", name}, {"length", str::number(int64_t(data->size()))}}),
            [this, batch, i, data, name](const json::Document &doc, const std::string &err) {
                if (err == "cancelled")
                    return;
                if (batch->st->undone) // Stop / undo meanwhile: no bytes go up
                    return uploaded(batch);
                const std::string url(doc.root()["upload_url"].str());
                const std::string id(doc.root()["file_id"].str());
                if (!err.empty() || url.empty() || id.empty()) {
                    LOG_WARN("slack", "getUploadURLExternal: %s", err.c_str());
                    batch->addFailure(name, friendlySendError(err.empty() ? "no upload_url" : err));
                    return uploaded(batch);
                }
                net::Request req; // the upload URL is pre-signed: no auth
                req.method         = "POST";
                req.url            = url;
                req.timeoutMs      = kUploadTimeoutMs;
                req.body           = std::move(*data);
                req.onSendProgress = [this, batch, i](int64_t sent, int64_t) {
                    batch->sent[size_t(i)] = sent;
                    reportUpload(*batch);
                };
                req.headers.push_back({"Content-Type", "application/octet-stream"});
                const net::RequestId rid =
                    b.transfers().send(std::move(req), [this, batch, i, id, name](net::Response r) {
                        batch->posts[size_t(i)] = 0;
                        if (r.ok()) {
                            batch->st->fileIds.push_back(id);
                            batch->titles.push_back(name);
                            batch->sent[size_t(i)] = batch->size[size_t(i)];
                            reportUpload(*batch);
                        } else {
                            LOG_WARN("slack", "upload POST: %d %s", r.status, r.error.c_str());
                            batch->addFailure(name, uploadError(r));
                        }
                        uploaded(batch);
                    });
                batch->posts[size_t(i)] = rid; // answered later, never inside send()
            }
        );
    }

    void reportUpload(const Batch &batch) {
        int64_t sent = 0, total = 0;
        for (size_t k = 0; k < batch.size.size(); ++k) {
            sent += batch.sent[k];
            total += batch.size[k];
        }
        uploads.progress(batch.st->job, sent, total);
    }

    // Stop / undo of an upload before its share: the bytes going up stop
    // (a cancelled request never answers, so each counts as settled here);
    // false once it is being shared, which only the share's answer ends.
    bool stopUpload(const SendPtr &st) {
        const std::shared_ptr<Batch> batch = st->batch.lock();
        if (batch && batch->sharing)
            return false;
        st->undone = true;
        if (!batch)
            return true; // the files are still being read: upload() ends it
        for (net::RequestId &rid : batch->posts)
            if (const net::RequestId going = std::exchange(rid, 0)) {
                b.transfers().cancel(going);
                uploaded(batch);
            }
        return true;
    }

    void uploaded(const std::shared_ptr<Batch> &batch) {
        if (--batch->pending > 0)
            return;
        SendPtr st = batch->st;
        if (st->undone) { // taken back: nothing is shared
            forget(st);
            uploads.stopped(st->job);
            return st->finish(false, "message_deleted");
        }
        if (st->fileIds.empty())
            return fail(st, batch->failures);
        batch->sharing = true;
        json::Writer files;
        files.beginArray();
        for (size_t i = 0; i < st->fileIds.size(); ++i)
            files.beginObject()
                .key("id")
                .value(st->fileIds[i])
                .key("title")
                .value(batch->titles[i])
                .endObject();
        files.endArray();
        std::string form;
        addParam(form, "files", files.str());
        // No channel: the files stay mine alone until shareBroadcast posts them.
        const bool shareNext = st->broadcast && b._creds.sessionAuth();
        if (!shareNext) {
            addParam(form, "channel_id", b.convId(st->conv));
            if (!st->text.empty())
                addParam(form, "initial_comment", st->text);
            if (st->thread)
                addParam(form, "thread_ts", model::formatTs(st->thread));
        }
        // One share for all files: a retransmit would post them twice, so a
        // failure here is reported, not retried.
        b.api(
            "files.completeUploadExternal",
            std::move(form),
            [this, st, shareNext, failures = batch->failures](
                const json::Document &, const std::string &err
            ) {
                if (shareNext && err.empty())
                    shareBroadcast(st, failures);
                else
                    shared(st, failures, err);
            }
        );
    }

    // The answer to the call that shares an upload's files.
    void shared(const SendPtr &st, const std::string &failures, const std::string &err) {
        if (err == "cancelled")
            return;
        if (!err.empty())
            return fail(st, err);
        // Shared. Files that didn't go up are said, here and in the job.
        if (st->undone) { // taken back while shared: confirm() deletes it
            uploads.stopped(st->job);
        } else if (failures.empty()) {
            uploads.done(st->job);
        } else {
            const std::string why = i18n::arg(i18n::tr("Some files weren't sent: %1"), failures);
            uploads.failed(st->job, why);
            if (b.onError)
                b.onError(why);
        }
        // The answer has no message ts: find the share in history.
        if (!st->awaitShare)
            st->finish(true, {});
        scanUpload(st);
    }

    // A thread reply with files, also sent to the channel. The public share
    // (files.completeUploadExternal) can't broadcast; the web client's own
    // can (session tokens only). Not retried either: it would post twice.
    void shareBroadcast(const SendPtr &st, const std::string &failures) {
        if (st->undone) { // taken back: nothing is shared
            forget(st);
            uploads.stopped(st->job);
            return st->finish(false, "message_deleted");
        }
        std::string ids;
        for (const std::string &id : st->fileIds)
            ids.append(ids.empty() ? "" : ",").append(id);
        std::string form;
        addParam(form, "files", ids);
        addParam(form, "channel", b.convId(st->conv));
        addParam(form, "thread_ts", model::formatTs(st->thread));
        addParam(form, "broadcast", "true");
        if (!st->text.empty())
            addParam(form, "blocks", mrkdwn::compose(st->text, true).blocks);
        addParam(form, "client_msg_id", crypto::uuid4());
        addParam(form, "resharing_aware", "true");
        b.api(
            "files.share",
            std::move(form),
            [this, st, failures](const json::Document &, const std::string &err) {
                shared(st, failures, err);
            }
        );
    }

    // The same with an app's token, which has no files.share: the reply is in
    // its thread, and an update sends that very message to the channel too.
    // Without the text: Slack won't change a reply's content while it
    // broadcasts it (no_dual_broadcast_content_update), and there may be no
    // text at all. With it only if Slack asks for one (no_text). Refused, the
    // channel's copy goes and the reply stays.
    void broadcastShared(const SendPtr &st, bool withText = false) {
        std::string form;
        addParam(form, "channel", b.convId(st->conv));
        addParam(form, "ts", model::formatTs(st->server));
        addParam(form, "reply_broadcast", "true");
        if (withText) {
            addParam(form, "text", st->text);
            addParam(form, "parse", "none"); // as edit(): mrkdwn, not "client"
        }
        b.api(
            "chat.update",
            std::move(form),
            [this, st, withText](const json::Document &, const std::string &err) {
                if (err.empty() || err == "cancelled" || transient(err))
                    return; // an ambiguous write may have landed: no rollback
                if (err == "no_text" && !withText && !st->text.empty())
                    return broadcastShared(st, true);
                LOG_WARN("slack", "chat.update (broadcast): %s", err.c_str());
                const model::Message *m = store().findMessage(st->conv, st->server);
                if (!m)
                    return; // deleted meanwhile
                if (!m->isReply())
                    store().removeMessage(st->conv, st->server, false);
                store().updateMessage(st->conv, st->server, [](model::Message &x) {
                    x.extras().subtype.clear();
                });
                if (b.onError)
                    b.onError(
                        i18n::arg(
                            i18n::tr("Couldn't also send to the channel: %1"),
                            friendlySendError(err)
                        )
                    );
            }
        );
    }

    // My newest message carrying one of the file ids
    // replaces the pending copy; a share lags history, hence the retries.
    void scanUpload(SendPtr st) {
        const std::string oldest = str::number(base::nowSecs() - 120);
        scanRecent(st, oldest, "30", [this, st](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            if (err.empty())
                for (json::Value o : doc.root()["messages"]) {
                    if (o["user"].str() != meId())
                        continue;
                    for (json::Value f : o["files"])
                        if (std::find(st->fileIds.begin(), st->fileIds.end(), f["id"].str()) !=
                            st->fileIds.end())
                            return confirm(st, mapjson::toMessage(o, store()));
                }
            if (st->attempts < kUploadScans) {
                later(retryBackoffMs(st->attempts++), [this, st] { scanUpload(st); });
                return;
            }
            // Never seen: drop the ghost; history brings the real one.
            LOG_WARN("slack", "upload: shared message not found in history");
            st->finish(false, "share_not_found"); // shared, its ts unknown
            forget(st);
            if (!st->undone)
                store().removeMessage(st->conv, st->local);
        });
    }

    // ── Deleting ────────────────────────────────────────────────────────────
    // chat.delete is idempotent (a repeat answers message_not_found), so it
    // goes as a read does: an ambiguous failure is sent again, a bounded
    // number of times. `restore` is the removed copy, put back if Slack
    // refuses.
    void deleteMessage(ConvRef conv, Ts ts, std::shared_ptr<model::Message> restore) {
        b.readCall(
            "chat.delete",
            net::formEncode({{"channel", b.convId(conv)}, {"ts", model::formatTs(ts)}}),
            [this, conv, restore](const json::Document &, const std::string &err) {
                if (err.empty() || err == "cancelled" || err == "message_not_found")
                    return;
                LOG_WARN("slack", "chat.delete: %s", err.c_str());
                if (!transient(err) && restore)
                    putBack(conv, std::move(*restore));
            }
        );
    }

    void putBack(ConvRef conv, model::Message m) {
        if (const Ts thread = m.extra ? m.extra->broadcastRoot : 0;
            thread && store().replies(conv, thread)) { // in both lists again
            m.threadTs             = thread;
            m.extra->broadcastRoot = 0;
            return store().addBroadcast(conv, std::move(m));
        }
        const Ts                    root = m.isReply() ? m.threadTs : 0;
        std::vector<model::Message> page;
        page.push_back(std::move(m));
        store().addPage(conv, std::move(page)); // a page: no unread bump
        if (root)                               // addPage leaves the root's counter alone
            store().updateMessage(conv, root, [](model::Message &r) { ++r.replyCount; });
    }

    // ── Saved items (saved.*: "Save for later" and "Remind me") ─────────────
    // A reminder is a saved item with a due date; removing either removes
    // the whole item. Session tokens only (an internal API).
    void saved(ConvRef conv, Ts ts, bool on, int64_t due) {
        if (!b._creds.sessionAuth() || savedUnavailable)
            return;
        model::Message                *m         = store().findMessage(conv, ts);
        const bool                     wasSaved  = m && m->saved;
        const int64_t                  wasDue    = store().reminderAt(conv, ts);
        const model::Store::SavedItem *item      = store().findSaved(conv, ts);
        const bool                     wasListed = item != nullptr;
        const int64_t wasAt = item ? item->savedAt : 0, wasItemDue = item ? item->due : 0;
        store().setSaved(conv, ts, on, due);
        std::string form = net::formEncode(
            {{"item_type", "message"}, {"item_id", b.convId(conv)}, {"ts", model::formatTs(ts)}}
        );
        if (on && due > 0)
            addParam(form, "date_due", str::number(due));
        b.api(
            on ? "saved.add" : "saved.delete",
            std::move(form),
            [this, conv, ts, on, due, wasSaved, wasDue, wasListed, wasAt, wasItemDue](
                const json::Document &, const std::string &err
            ) {
                if (err.empty() || err == "cancelled" || transient(err))
                    return; // an ambiguous write may have landed: no rollback
                LOG_WARN("slack", "saved.%s: %s", on ? "add" : "delete", err.c_str());
                if (isMethodUnavailable(err))
                    savedUnavailable = true;
                // The banner says why the tint (or the Saved row) just changed back.
                if (b.onError) {
                    const bool  reminder = on ? due > 0 : (wasItemDue > 0 || wasDue > 0);
                    const char *what =
                        on ? (reminder ? N_("Couldn't set the reminder: %1")
                                       : N_("Couldn't save the message: %1"))
                           : (reminder ? N_("Couldn't remove the reminder: %1")
                                       : N_("Couldn't remove the saved message: %1"));
                    b.onError(i18n::arg(i18n::tr(what), err));
                }
                // Unless the user changed it again meanwhile.
                if ((store().findSaved(conv, ts) != nullptr) != on ||
                    store().reminderAt(conv, ts) != (on ? due : 0))
                    return;
                store().setSavedItem(conv, ts, wasListed, wasItemDue, wasAt);
                const model::Message *x = store().findMessage(conv, ts);
                if (!x || x->saved != on)
                    return;
                store().updateMessage(conv, ts, [wasSaved](model::Message &y) {
                    y.saved = wasSaved;
                });
                store().setReminderAt(conv, ts, wasDue);
            }
        );
    }

    // ── Members (conversations.members, paged on the read lane) ─────────────
    struct Members {
        ConvRef                     conv;
        std::vector<model::UserRef> users;
        model::Backend::MembersDone done;
    };
    void members(std::shared_ptr<Members> ms) {
        std::string form;
        addParam(form, "channel", b.convId(ms->conv));
        addParam(form, "limit", "1000");
        b.readPages(
            "conversations.members",
            std::move(form),
            "members",
            [this, ms](const json::Value &arr) {
                for (json::Value u : arr)
                    ms->users.push_back(store().internUser(u.str()));
            },
            [this, ms](const std::string &err) {
                if (err == "cancelled")
                    return;
                if (!err.empty()) {
                    LOG_WARN("slack", "conversations.members: %s", err.c_str());
                    if (ms->done)
                        ms->done({}, err);
                    return;
                }
                // The full list is a channel's count too (msga sized the next
                // popup by it): where the roster had no num_members (Grid's
                // client.userBoot, an old cache) the header's count was blank.
                const model::Conversation &c     = store().conversation(ms->conv);
                const bool                 group = c.kind == model::ConvKind::Group;
                const auto                 n     = uint32_t(ms->users.size());
                if (group ? c.members != ms->users : !c.isDirect() && c.memberCount != n)
                    store().updateConversation(ms->conv, [&](model::Conversation &x) {
                        if (group)
                            x.members = ms->users;
                        else
                            x.memberCount = n;
                    });
                if (ms->done)
                    ms->done(std::move(ms->users), {});
            }
        );
    }

    // A Web API method that takes a picture from disk as multipart "image",
    // after `fields` (users.setPhoto, emoji.add): the file is read and the
    // body built on a worker, then the call. `then` hears the answer (not a
    // cancel), "file_unreadable" when the file can't be read.
    using Fields = std::vector<std::pair<std::string, std::string>>;
    void postImage(
        const char                                                    *method,
        std::string                                                    path,
        Fields                                                         fields,
        prim::Fn<void(const json::Document &, const std::string &err)> then
    ) {
        static constexpr std::string_view kBoundary = "msga-image-7d4a19c2e8b3";
        auto                              body      = std::make_shared<std::string>();
        auto                              ok        = std::make_shared<bool>(false);
        model::runInBackground(
            b._app,
            [path = std::move(path), fields = std::move(fields), body, ok] {
                std::string data;
                if (!file::readAll(path, &data))
                    return;
                const std::string_view name = file::baseName(path);
                net::Multipart         form{std::string(kBoundary)};
                form.reserve(data.size() + 512);
                for (const auto &[k, v] : fields)
                    form.field(k, v);
                form.file("image", name, mime::fromNameOr(name), data);
                *body = form.body();
                *ok   = true;
            },
            [this, alive = b._alive, method, body, ok, then = std::move(then)] {
                if (!*alive)
                    return;
                if (!*ok)
                    return then(json::Document{}, "file_unreadable");
                net::Request req;
                req.method    = "POST";
                req.url       = apiBase(b._auth).append(method);
                req.timeoutMs = kUploadTimeoutMs;
                req.body      = std::move(*body);
                req.headers.push_back(
                    {"Content-Type", net::Multipart(std::string(kBoundary)).contentType()}
                );
                addAuthHeaders(req.headers, b._auth);
                raw(std::move(req), [method, then](net::Response r) {
                    json::Document    doc;
                    const std::string err = parseApiResponse(std::move(r), &doc);
                    if (err == "cancelled")
                        return;
                    if (!err.empty())
                        LOG_WARN("slack", "%s: %s", method, err.c_str());
                    then(doc, err);
                });
            }
        );
    }

    // users.profile.set with a JSON profile; `apply` patches my User on success.
    void setProfile(const json::Writer &profile, prim::Fn<void(model::User &)> apply, Done done) {
        b.api(
            "users.profile.set",
            net::formEncode({{"profile", profile.str()}}),
            [this, apply = std::move(apply)](const json::Document &) {
                if (store().me != model::kNoUser) {
                    apply(store().user(store().me));
                    store().usersChanged(store().me);
                }
            },
            std::move(done)
        );
    }
};

SlackBackend::Write *SlackBackend::newWrite(SlackBackend &b) {
    return new Write(b);
}

void SlackBackend::deleteWrite(Write *w) {
    delete w;
}

// ── Messages ────────────────────────────────────────────────────────────────

void SlackBackend::send(ConvRef conv, std::string text, Ts threadTs, Done done) {
    if (auto st = _write->begin(conv, std::move(text), threadTs, false, std::move(done)))
        _write->postAttempt(std::move(st));
}

void SlackBackend::sendBroadcast(ConvRef conv, std::string text, Ts threadTs, Done done) {
    if (auto st = _write->begin(conv, std::move(text), threadTs, true, std::move(done)))
        _write->postAttempt(std::move(st));
}

void SlackBackend::sendBlocks(
    ConvRef conv, std::string text, std::string blocks, Ts threadTs, bool broadcast, Done done
) {
    if (auto st = _write->begin(conv, std::move(text), threadTs, broadcast, std::move(done))) {
        st->blocks = std::move(blocks);
        _write->postAttempt(std::move(st));
    }
}

void SlackBackend::sendWithFiles(
    ConvRef conv, std::string text, Ts threadTs, std::vector<std::string> files, Done done
) {
    _write->sendFiles(conv, std::move(text), threadTs, false, std::move(files), std::move(done));
}

void SlackBackend::sendFilesBroadcast(
    ConvRef conv, std::string text, Ts threadTs, std::vector<std::string> files, Done done
) {
    _write->sendFiles(conv, std::move(text), threadTs, true, std::move(files), std::move(done));
}

void SlackBackend::edit(ConvRef conv, Ts ts, std::string text) {
    editBlocks(conv, ts, std::move(text), {});
}

void SlackBackend::editBlocks(ConvRef conv, Ts ts, std::string text, std::string blocks) {
    ts                      = _write->serverTs(conv, ts);
    const model::Message *m = _store.findMessage(conv, ts);
    if (!m || m->pending)
        return;
    auto before = std::make_shared<std::pair<std::string, bool>>(m->text, m->edited);
    _store.updateMessage(conv, ts, [&text](model::Message &x) {
        x.text   = text;
        x.edited = true;
    });
    std::string form;
    addParam(form, "channel", convId(conv));
    addParam(form, "ts", model::formatTs(ts));
    addParam(form, "text", text);
    // chat.update parses as "client" unless told otherwise, unlike
    // chat.postMessage: <url|label> would come back escaped, brackets and
    // all, as typed text (issue #173).
    addParam(form, "parse", "none");
    // Text without blocks makes chat.update drop the message's blocks, which
    // is right for a plain edit and why a list travels again here.
    if (!blocks.empty())
        addParam(form, "blocks", blocks);
    api("chat.update",
        std::move(form),
        [this, conv, ts, text, before](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            if (err.empty()) {
                // Slack may normalise the text (links, mentions): keep its copy.
                const std::string_view t = doc.root()["message"]["text"].str();
                if (!t.empty() && t != text)
                    _store.updateMessage(conv, ts, [t](model::Message &x) {
                        x.text = std::string(t);
                    });
                return;
            }
            LOG_WARN("slack", "chat.update: %s", err.c_str());
            if (transient(err))
                return;
            _store.updateMessage(conv, ts, [&](model::Message &x) {
                if (x.text == text) { // unless edited again meanwhile
                    x.text   = before->first;
                    x.edited = before->second;
                }
            });
        });
}

void SlackBackend::remove(ConvRef conv, Ts ts) {
    // Still in flight (undo send): the copy goes now, the server's copy when
    // the confirmation names its ts. An upload's bytes stop going up.
    const auto it = std::find_if(_write->sends.begin(), _write->sends.end(), [&](const auto &st) {
        return st->conv == conv && st->local == ts;
    });
    if (it != _write->sends.end()) {
        const Write::SendPtr st = *it; // stopUpload may end it (sends changes)
        if (!st->undone) {
            if (!st->withFiles || !_write->stopUpload(st))
                st->undone = true;
            _store.removeMessage(conv, ts);
        }
        return;
    }
    ts = _write->serverTs(conv, ts);
    std::erase_if(_write->confirmed, [&](const Write::Confirmed &c) {
        return c.conv == conv && c.server == ts;
    });
    std::shared_ptr<model::Message> restore;
    if (const model::Message *m = _store.findMessage(conv, ts))
        restore = std::make_shared<model::Message>(m->clone());
    _store.removeMessage(conv, ts);
    _write->deleteMessage(conv, ts, std::move(restore));
}

// An upload can be stopped until it is being shared (as undo send does).
bool SlackBackend::canStopJob(ConvRef conv, const std::string &jobId) const {
    const Write::SendPtr st = _write->uploadOf(conv, jobId);
    if (!st || st->undone)
        return false;
    const auto batch = st->batch.lock();
    return !batch || !batch->sharing;
}

void SlackBackend::stopJob(ConvRef conv, const std::string &jobId) {
    if (canStopJob(conv, jobId))
        remove(conv, _write->uploadOf(conv, jobId)->local);
}

// ── Agent thread links ──────────────────────────────────────────────────────

void SlackBackend::postAgentReply(
    ConvRef conv, Ts root, std::string text, std::string blocks, PostDone done
) {
    auto st = _write->begin(conv, std::move(text), root, false, nullptr);
    if (!st) {
        _write->answer(std::move(done), Ts(0), "channel_not_found");
        return;
    }
    // Answered from inside finish(), while st is alive.
    st->done = [raw = st.get(), done = std::move(done)](bool ok, const std::string &err) {
        if (done)
            done(ok ? raw->server : 0, err);
    };
    st->blocks   = std::move(blocks);
    st->metadata = _write->agentMetadata();
    _write->postAttempt(std::move(st));
}

void SlackBackend::editAgentReply(
    ConvRef conv, Ts ts, std::string text, std::string blocks, Done done
) {
    ts = _write->serverTs(conv, ts);
    _write->updateAgent(
        conv, ts, std::move(text), std::move(blocks), _write->agentMetadata(), std::move(done)
    );
}

void SlackBackend::postAgentFiles(
    ConvRef conv, Ts root, std::string text, std::vector<std::string> files, PostDone done
) {
    auto st = files.empty() ? nullptr : _write->begin(conv, std::move(text), root, false, nullptr);
    if (!st) {
        _write->answer(std::move(done), Ts(0), files.empty() ? "no_files" : "channel_not_found");
        return;
    }
    // Answered from inside finish(), while st is alive.
    st->done = [raw = st.get(), done = std::move(done)](bool ok, const std::string &err) {
        if (done)
            done(ok ? raw->server : 0, err);
    };
    st->withFiles  = true;
    st->awaitShare = true;
    _store.updateMessage(conv, st->local, [&files](model::Message &m) {
        for (const std::string &p : files)
            m.extras().files.push_back(model::fileFromPath(p));
    });
    _write->upload(std::move(st), files);
}

// chat.delete is idempotent: retried like a read, "already gone" is done.
void SlackBackend::deleteAgentReply(ConvRef conv, Ts ts, Done done) {
    ts = _write->serverTs(conv, ts);
    readCall(
        "chat.delete",
        net::formEncode({{"channel", convId(conv)}, {"ts", model::formatTs(ts)}}),
        [this, conv, ts, done = std::move(done)](const json::Document &, const std::string &err) {
            if (err == "cancelled")
                return;
            const bool ok = err.empty() || err == "message_not_found";
            if (ok)
                _store.removeMessage(conv, ts);
            else
                LOG_WARN("slack", "chat.delete: %s", err.c_str());
            if (done)
                done(ok, ok ? std::string() : err);
        }
    );
}

void SlackBackend::react(ConvRef conv, Ts ts, std::string_view name, bool add) {
    if (!_store.setReaction(conv, ts, name, _store.me, add))
        return;
    _write->react(conv, ts, std::string(name), add);
}

namespace {

// Slack answers a file request it doesn't accept with its sign-in page
// (HTML, 200): that is a failure, not the file.
std::string signInPage(const net::Response &r, std::string_view head) {
    return str::startsWith(r.header("Content-Type"), "text/html") &&
                   head.find("<html") != std::string_view::npos &&
                   r.url.find("files.slack.com") != std::string::npos
               ? std::string("not_authed")
               : std::string();
}

} // namespace

// The bytes, on Slack's hosts with the workspace's token (and, for session
// auth, its d cookie), streamed to disk (model::downloadToFile).
void SlackBackend::downloadFile(const std::string &url, std::string toPath, Done done) {
    net::Request req;
    req.url       = url;
    req.timeoutMs = kUploadTimeoutMs;
    addFileAuthHeaders(req.headers, _auth, url);
    model::downloadToFile(
        transfers(),
        std::move(req),
        std::move(toPath),
        _downloads,
        [done = std::move(done)](bool ok, const std::string &err) {
            if (!ok && err != "cancelled")
                LOG_WARN("slack", "download: %s", err.c_str());
            if (done)
                done(ok, err);
        },
        signInPage
    );
}

void SlackBackend::deleteFile(ConvRef conv, Ts ts, const std::string &fileId) {
    auto   removed = std::make_shared<model::File>();
    size_t at      = SIZE_MAX;
    _store.updateMessage(conv, ts, [&](model::Message &m) {
        if (!m.extra)
            return;
        auto &fs = m.extra->files;
        for (size_t i = 0; i < fs.size(); ++i)
            if (fs[i].id == fileId) {
                *removed = std::move(fs[i]);
                fs.erase(fs.begin() + long(i));
                at = i;
                break;
            }
    });
    if (at == SIZE_MAX)
        return;
    _write->write(
        "files.delete", net::formEncode({{"file", fileId}}), [this, conv, ts, removed, at] {
            _store.updateMessage(conv, ts, [&](model::Message &m) {
                auto &fs = m.extras().files;
                fs.insert(fs.begin() + long(std::min(at, fs.size())), *removed);
            });
        }
    );
}

void SlackBackend::deleteAttachment(ConvRef conv, Ts ts, int attachmentId, Done done) {
    // The official client's "Remove preview": the internal chat.deleteAttachment
    // (channel, ts, attachment = the 1-based positional id; Slack renumbers
    // the rest). Own messages only, a session token only. No retry: a lost
    // answer is ambiguous and a re-send could hit a renumbered id.
    if (conv >= _store.conversationCount() || attachmentId <= 0) {
        _write->answer(std::move(done), false, "invalid_attachment");
        return;
    }
    api(
        "chat.deleteAttachment",
        net::formEncode(
            {{"channel", convId(conv)},
             {"ts", model::formatTs(ts)},
             {"attachment", str::number(attachmentId)}}
        ),
        [this, conv, ts, attachmentId](const json::Document &) {
            // Gone for good: the rest keep their order and are renumbered.
            _store.updateMessage(conv, ts, [attachmentId](model::Message &m) {
                if (!m.extra)
                    return;
                auto &as = m.extra->attachments;
                for (size_t i = 0; i < as.size(); ++i)
                    if ((as[i].id ? as[i].id : int(i) + 1) == attachmentId) {
                        as.erase(as.begin() + long(i));
                        break;
                    }
                for (size_t i = 0; i < as.size(); ++i)
                    if (as[i].id)
                        as[i].id = int32_t(i) + 1;
            });
        },
        std::move(done)
    );
}

void SlackBackend::setPinned(ConvRef conv, Ts ts, bool pinned) {
    const model::UserRef me  = _store.me;
    auto                 set = [this, conv, ts, me](bool on) {
        _store.updateMessage(conv, ts, [on, me](model::Message &m) {
            m.pinned   = on;
            m.pinnedBy = on ? me : model::kNoUser;
        });
    };
    if (!_store.findMessage(conv, ts))
        return;
    set(pinned);
    _write->write(
        pinned ? "pins.add" : "pins.remove",
        net::formEncode({{"channel", convId(conv)}, {"timestamp", model::formatTs(ts)}}),
        [set, pinned] { set(!pinned); },
        pinned ? "already_pinned" : "no_pin"
    );
}

void SlackBackend::setSaved(ConvRef conv, Ts ts, bool saved) {
    _write->saved(conv, ts, saved, 0);
}

void SlackBackend::setReminder(ConvRef conv, Ts ts, int64_t dueSecs) {
    _write->saved(conv, ts, dueSecs > 0, dueSecs);
    rearmReminders();
}

void SlackBackend::scheduleMessage(
    ConvRef conv, std::string text, Ts thread, int64_t postAt, Done done
) {
    scheduleBlocks(conv, std::move(text), {}, thread, postAt, std::move(done));
}

void SlackBackend::scheduleBlocks(
    ConvRef conv, std::string text, std::string blocks, Ts thread, int64_t postAt, Done done
) {
    std::string form;
    const char *method = "chat.scheduleMessage";
    if (_creds.sessionAuth()) {
        // chat.scheduleMessage refuses session tokens (not_allowed_token_type).
        // The web client schedules a draft with a date instead; its body is
        // rich_text only.
        method = "drafts.create";
        if (blocks.empty())
            blocks = mrkdwn::compose(text, true).blocks;
        json::Writer dest;
        dest.beginArray().beginObject().key("channel_id").value(convId(conv));
        if (thread)
            dest.key("thread_ts").value(model::formatTs(thread));
        dest.endObject().endArray();
        addParam(form, "blocks", blocks);
        addParam(form, "destinations", dest.take());
        // The web client's lowercase UUIDv4 (drafts.create requires one); ""
        // if the OS's random source refused (Slack's own error then).
        addParam(form, "client_msg_id", crypto::uuid4());
        addParam(form, "file_ids", "[]");
        addParam(form, "is_from_composer", "true");
        addParam(form, "date_scheduled", str::number(postAt));
    } else {
        addParam(form, "channel", convId(conv));
        addParam(form, "text", text);
        if (!blocks.empty())
            addParam(form, "blocks", blocks);
        if (thread)
            addParam(form, "thread_ts", model::formatTs(thread));
        addParam(form, "post_at", str::number(postAt));
    }
    api(method,
        std::move(form),
        [this, method, done = std::move(done)](const json::Document &, const std::string &err) {
            if (err == "cancelled")
                return;
            if (!err.empty()) {
                LOG_WARN("slack", "%s: %s", method, err.c_str());
                // Nothing on screen stands for it: the banner says why.
                if (onError)
                    onError(
                        i18n::arg(i18n::tr("Couldn't schedule message: %1"), friendlySendError(err))
                    );
            } else {
                refreshScheduled(); // the sidebar's "Scheduled messages" lists it
            }
            if (done)
                done(err.empty(), err);
        });
}

namespace {
// A draft's last_updated_ts as drafts.delete wants it: 7 decimals.
std::string draftTs(std::string ts) {
    const size_t dot = ts.find('.');
    if (dot == std::string::npos)
        return ts;
    while (ts.size() - dot - 1 < 7)
        ts += '0';
    return ts;
}
} // namespace

void SlackBackend::cancelScheduled(const std::string &id, Done done) {
    const model::Store::ScheduledItem *found = nullptr;
    for (const auto &it : _store.scheduled())
        if (it.id == id)
            found = &it;
    if (!found) {
        if (done)
            done(false, "not_found");
        return;
    }
    // A session's are the web client's dated drafts; a token's, Slack's
    // scheduled messages.
    const bool drafts = _creds.sessionAuth();
    if (drafts)
        deleteDraft(id, draftTs(found->version), true, std::move(done));
    else
        deleteScheduled(id, convId(found->conv), "chat.deleteScheduledMessage", std::move(done));
}

void SlackBackend::deleteDraft(const std::string &id, std::string version, bool retry, Done done) {
    std::string form;
    addParam(form, "draft_id", id);
    addParam(form, "client_last_updated_ts", version);
    api("drafts.delete",
        std::move(form),
        [this, id, retry, done = std::move(done)](
            const json::Document &, const std::string &err
        ) mutable {
            // The version moved on (an edit elsewhere): once more with now,
            // which is newer than any.
            if (err == "draft_has_conflict" && retry) {
                deleteDraft(id, model::formatTs(base::nowMicros()) + "0", false, std::move(done));
                return;
            }
            scheduledGone(id, "drafts.delete", err, std::move(done));
        });
}

void SlackBackend::deleteScheduled(
    const std::string &id, const std::string &channel, const char *method, Done done
) {
    std::string form;
    addParam(form, "channel", channel);
    addParam(form, "scheduled_message_id", id);
    api(method,
        std::move(form),
        [this, id, method, done = std::move(done)](
            const json::Document &, const std::string &err
        ) mutable { scheduledGone(id, method, err, std::move(done)); });
}

void SlackBackend::scheduledGone(
    const std::string &id, const char *method, const std::string &err, Done done
) {
    if (err == "cancelled")
        return;
    // Already sent or cancelled elsewhere: gone either way.
    const bool gone = err == "invalid_scheduled_message_id" || err == "draft_not_found" ||
                      err == "draft_deleted" || err == "draft_sent";
    if (err.empty() || gone) {
        _store.removeScheduled(id);
    } else {
        LOG_WARN("slack", "%s: %s", method, err.c_str());
        if (onError)
            onError(
                i18n::arg(
                    i18n::tr("Couldn't cancel the scheduled message: %1"), friendlySendError(err)
                )
            );
    }
    refreshScheduled();
    if (done)
        done(err.empty(), err);
}

void SlackBackend::userTyping(ConvRef, Ts) {
    // users.typing is gone from the Web API, so this is a no-op; official
    // clients send typing over their RTM socket.
}

// ── Read cursors ────────────────────────────────────────────────────────────

void SlackBackend::markRead(ConvRef conv, Ts ts) {
    if (conv >= _store.conversationCount() || ts <= 0)
        return;
    const model::Message *m = _store.findMessage(conv, ts);
    if (m && m->isReply()) {
        markThreadRead(conv, m->threadTs, ts);
        return;
    }
    const model::Conversation &c = _store.conversation(conv);
    if (ts <= c.lastRead) {
        // Read already: nothing to tell Slack. Badges left from thread
        // replies or a stale count go once the newest message is seen.
        if ((c.unread || c.mentions) && !c.messages.empty() && c.messages.back().ts == ts)
            _store.markRead(conv, ts);
        return;
    }
    _store.markRead(conv, ts);
    _write->mark(convId(conv), model::formatTs(ts));
}

void SlackBackend::markThreadRead(ConvRef conv, Ts root, Ts ts) {
    // A thread's own read cursor: an internal
    // method, session tokens only; best effort.
    if (conv >= _store.conversationCount() || !root || ts <= 0)
        return;
    threadRead(conv, root, ts); // the Threads entry
    if (!_creds.sessionAuth() || _write->threadMarkUnavailable)
        return;
    _write->markThread(convId(conv), root, threadMarkForm(conv, root, ts, true));
}

std::string SlackBackend::threadMarkForm(ConvRef conv, Ts root, Ts ts, bool read) const {
    std::string form = net::formEncode(
        {{"channel", convId(conv)},
         {"thread_ts", model::formatTs(root)},
         {"ts", model::formatTs(ts)}}
    );
    // The official client's "Mark unread" on a reply: read=0.
    if (!read)
        form += "&read=0";
    // On Grid, as the feed found it needs: with team_id.
    if (_threadsTeamId)
        addParam(form, "team_id", _store.workspaceId.empty() ? _creds.teamId : _store.workspaceId);
    return form;
}

// Only where the thread's cursor is mine to move: a followed thread, on a
// session token (the method is internal), while Slack takes it.
bool SlackBackend::canMarkThreadUnread(ConvRef conv, Ts root) const {
    return conv < _store.conversationCount() && root && _creds.sessionAuth() &&
           !_write->threadMarkUnavailable && threadFollowed(conv, root);
}

void SlackBackend::markThreadUnread(ConvRef conv, Ts root, Ts ts) {
    // The thread's cursor goes back to just before the reply (as the
    // channel's does in markUnread); the channel's stays where it is.
    if (!canMarkThreadUnread(conv, root) || ts <= root)
        return;
    threadUnread(conv, root, ts - 1); // the Threads entry
    _write->markThread(convId(conv), root, threadMarkForm(conv, root, ts - 1, false));
}

// The thread's subscription, as the official client sets it from the
// message menu; on Grid, as the feed found it needs, with team_id.
std::string SlackBackend::threadSubForm(ConvRef conv, Ts root) const {
    std::string form =
        net::formEncode({{"channel", convId(conv)}, {"thread_ts", model::formatTs(root)}});
    if (_threadsTeamId)
        addParam(form, "team_id", _store.workspaceId.empty() ? _creds.teamId : _store.workspaceId);
    return form;
}

void SlackBackend::setThreadFollowed(ConvRef conv, Ts root, bool follow) {
    if (!canFollowThread(conv, root) || threadFollowed(conv, root) == follow)
        return;
    setFollowLocal(conv, root, follow);
    _write->follow(conv, root, follow);
}

void SlackBackend::markUnread(ConvRef conv, Ts ts) {
    // The official client's "Mark unread": the cursor moves to just before
    // the message (conversations.mark takes any ts).
    if (conv >= _store.conversationCount() || ts <= 0)
        return;
    _store.markUnread(conv, ts);
    _write->mark(convId(conv), model::formatTs(ts - 1));
}

// ── Conversations ───────────────────────────────────────────────────────────

void SlackBackend::setStarred(ConvRef conv, bool starred) {
    if (conv >= _store.conversationCount())
        return;
    if (starred)
        leaveSection(conv);
    auto set = [this, conv](bool on) {
        _store.updateConversation(conv, [on](model::Conversation &c) { c.starred = on; });
    };
    set(starred);
    _write->write(
        starred ? "stars.add" : "stars.remove",
        net::formEncode({{"channel", convId(conv)}}),
        [set, starred] { set(!starred); },
        starred ? "already_starred" : "not_starred"
    );
}

// Mute is the web client's muted_channels pref (users.prefs.get), written
// back through Write's read-modify-write so Slack and this app agree; shown
// at once, put back if Slack refuses. App-key workspaces, and accounts
// without the pref, keep it local. The notification level is not synced: it
// stays local.
void SlackBackend::setMuted(ConvRef conv, bool muted) {
    if (conv >= _store.conversationCount())
        return;
    const std::string id     = _store.conversation(conv).id;
    const bool        before = _store.conversation(conv).muted;
    if (before != muted)
        _store.updateConversation(conv, [muted](model::Conversation &c) { c.muted = muted; });
    if (!_creds.sessionAuth())
        return;
    if (_muteLocalOnly) { // kept apart: a list that shows up later can't wipe it
        if (muted)
            _mutedOffline.insert(id);
        else
            _mutedOffline.erase(id);
        return;
    }
    ++_muteEpoch; // a users.prefs.get already out predates this
    _write->mute(id, muted, before);
}

const bool *SlackBackend::muteWish(const std::string &id) const {
    const Write::MuteWish *w = _write->muteWish(id);
    return w ? &w->want : nullptr;
}

bool SlackBackend::muteWriting() const {
    return _write->muteBusy;
}

void SlackBackend::setNotifyLevel(ConvRef conv, model::NotifyLevel level) {
    if (conv < _store.conversationCount())
        _store.updateConversation(conv, [level](model::Conversation &c) { c.notify = level; });
}

void SlackBackend::leave(ConvRef conv) {
    if (conv >= _store.conversationCount())
        return;
    const bool wasStarred = _store.conversation(conv).starred;
    _store.updateConversation(conv, [](model::Conversation &c) {
        c.member  = false;
        c.starred = false; // Slack drops a left channel from Starred too
    });
    // A DM or group DM is closed, not left (conversations.leave refuses IMs).
    const bool direct = _store.conversation(conv).isDirect();
    if (direct)
        closedHere(conv, true);
    _write->write(
        direct ? "conversations.close" : "conversations.leave",
        net::formEncode({{"channel", convId(conv)}}),
        [this, conv, wasStarred, direct] {
            if (direct)
                closedHere(conv, false);
            _store.updateConversation(conv, [wasStarred](model::Conversation &c) {
                c.member  = true;
                c.starred = wasStarred;
            });
        }
    );
}

void SlackBackend::openDm(model::UserRef user, prim::Fn<void(ConvRef)> done) {
    if (user >= _store.userCount()) {
        _write->answer(std::move(done), model::kNoConv);
        return;
    }
    for (ConvRef c = 0; c < _store.conversationCount(); ++c) {
        const model::Conversation &cv = _store.conversation(c);
        if (cv.kind == model::ConvKind::Dm && cv.dmUser == user && cv.member) {
            _write->answer(std::move(done), c);
            return;
        }
    }
    // conversations.open creates the DM or reopens a closed one.
    model::Conversation c; // the roster refresh fills in the rest
    c.name        = _store.user(user).name;
    c.kind        = model::ConvKind::Dm;
    c.dmUser      = user;
    c.memberCount = 2;
    openConversation(_store.user(user).id, std::move(c), std::move(done));
}

void SlackBackend::openConversation(
    std::string users, model::Conversation fresh, prim::Fn<void(ConvRef)> done
) {
    api("conversations.open",
        net::formEncode({{"users", users}}),
        // Shared: the callback is copyable and a Conversation is not.
        [this,
         fresh = std::make_shared<model::Conversation>(std::move(fresh)),
         done  = std::move(done)](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            const std::string id(doc.root()["channel"]["id"].str());
            ConvRef           found = model::kNoConv;
            if (err.empty() && !id.empty()) {
                markAlive(id);
                found = _store.findConversation(id);
                if (found == model::kNoConv) {
                    fresh->id = id;
                    found     = _store.addConversation(std::move(*fresh));
                } else {
                    _store.updateConversation(found, [](model::Conversation &c) {
                        c.member = true;
                    });
                }
            } else {
                LOG_WARN("slack", "conversations.open: %s", err.c_str());
                // People, "Message", /dm, the group DM picker — the banner
                // says why (the raw error).
                if (onError && !err.empty())
                    onError(err);
            }
            if (done)
                done(found);
        });
}

// A group DM: conversations.open with the whole list of people creates the
// mpdm, or answers the one that already exists (Slack keeps one per set).
// Me is never in the list; a single person is a DM.
void SlackBackend::openDmGroup(
    const std::vector<model::UserRef> &users, prim::Fn<void(ConvRef)> done
) {
    std::vector<model::UserRef> members;
    for (model::UserRef u : users)
        if (u < _store.userCount() && u != _store.me &&
            std::find(members.begin(), members.end(), u) == members.end())
            members.push_back(u);
    if (members.empty()) {
        _write->answer(std::move(done), model::kNoConv);
        return;
    }
    if (members.size() == 1) {
        openDm(members.front(), std::move(done));
        return;
    }
    // The group of exactly these people, if the roster already knows it open:
    // no round trip, and its history is here rather than up on the server. A
    // closed one goes to conversations.open, which reopens it.
    for (ConvRef c = 0; c < _store.conversationCount(); ++c) {
        const model::Conversation &cv = _store.conversation(c);
        if (cv.kind != model::ConvKind::Group || !cv.member ||
            cv.members.size() != members.size() + 1)
            continue;
        bool all = true;
        for (model::UserRef u : members)
            all = all && std::find(cv.members.begin(), cv.members.end(), u) != cv.members.end();
        if (all) {
            _write->answer(std::move(done), c);
            return;
        }
    }
    std::string ids;
    for (model::UserRef u : members) {
        if (!ids.empty())
            ids += ',';
        ids += _store.user(u).id;
    }
    model::Conversation c; // the roster refresh fills in the rest
    c.kind    = model::ConvKind::Group;
    // Slack names an mpdm "mpdm-a--b-1"; the members are what the UI shows,
    // so the name is left to the roster too.
    c.members = std::move(members);
    c.members.push_back(_store.me);
    c.memberCount = uint32_t(c.members.size());
    openConversation(std::move(ids), std::move(c), std::move(done));
}

// conversations.join, then the channel is a member one (only the
// membership changes; the roster is not reloaded).
void SlackBackend::joinChannel(ConvRef conv, ConvDone done) {
    if (conv >= _store.conversationCount()) {
        _write->answer(std::move(done), model::kNoConv, "channel_not_found");
        return;
    }
    api("conversations.join",
        net::formEncode({{"channel", convId(conv)}}),
        [this, conv, done](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            if (!err.empty()) {
                LOG_WARN("slack", "conversations.join: %s", err.c_str());
                if (done)
                    done(model::kNoConv, err);
                return;
            }
            const auto n = uint32_t(doc.root()["channel"]["num_members"].integer());
            markAlive(convId(conv));
            _store.updateConversation(conv, [n](model::Conversation &c) {
                c.member      = true;
                c.memberCount = std::max(n, c.memberCount);
            });
            if (done)
                done(conv, {});
        });
}

// Topic and purpose (Slack's app calls that one the description): a
// channel's; DMs have none worth showing.
model::Backend::About SlackBackend::about(ConvRef conv) const {
    if (conv >= _store.conversationCount() || _store.conversation(conv).isDirect())
        return {};
    return {{N_("Name"), 80}, {N_("Topic"), 250}, {N_("Description"), 250}};
}

// They come as mrkdwn: entities escaped, URLs and mentions as <…> tokens.
// Slack makes those itself, of the plain text it is given.
std::string SlackBackend::aboutText(std::string_view raw, bool toEdit) const {
    if (!toEdit)
        return std::string(raw);
    std::string out;
    while (!raw.empty()) {
        const size_t from = raw.find('<'), to = raw.find('>', from);
        out += mrkdwn::decodeEntities(raw.substr(0, to == raw.npos ? to : from));
        if (to == raw.npos)
            break;
        const std::string_view token = raw.substr(from + 1, to - from - 1);
        const std::string_view id    = token.substr(0, token.find('|'));
        const std::string_view label = id.size() < token.size() ? token.substr(id.size() + 1) : "";
        if (token.starts_with('#') && !label.empty())
            out += str::concat({"#", label});
        else if (
            const model::UserRef u =
                token.starts_with('@') ? _store.findUser(id.substr(1)) : model::kNoUser;
            u != model::kNoUser
        )
            out += str::concat({"@", _store.user(u).label()});
        else
            out += mrkdwn::decodeEntities(id);
        raw.remove_prefix(to + 1);
    }
    return out;
}

// A call each (conversations.rename, setTopic, setPurpose), one after the
// other: a refused one leaves the rest alone.
void SlackBackend::setAbout(ConvRef conv, AboutEdit edit, Done done) {
    using Field = std::string model::Conversation::*;
    static const struct {
        std::optional<std::string> AboutEdit::*what;
        const char                            *method, *key;
        Field                                  field;
    } kCalls[] = {
        {&AboutEdit::name, "conversations.rename", "name", &model::Conversation::name},
        {&AboutEdit::topic, "conversations.setTopic", "topic", &model::Conversation::topic},
        {&AboutEdit::purpose, "conversations.setPurpose", "purpose", &model::Conversation::purpose},
    };
    const auto *call = std::find_if(std::begin(kCalls), std::end(kCalls), [&](const auto &c) {
        return (edit.*c.what).has_value();
    });
    if (call == std::end(kCalls))
        return done ? done(true, {}) : void();
    const std::string text = std::move(*(edit.*call->what));
    (edit.*call->what).reset();
    api(
        call->method,
        net::formEncode({{"channel", convId(conv)}, {call->key, text}}),
        [this, conv, text, field = call->field](const json::Document &doc) {
            // Slack has the last word on a name.
            const std::string_view named = doc.root()["channel"]["name"].str();
            _store.updateConversation(conv, [&](model::Conversation &c) {
                c.*field = field == &model::Conversation::name && !named.empty()
                               ? std::string(named)
                               : mrkdwn::escapeEntities(str::trim(text));
            });
        },
        [this, conv, edit = std::move(edit), done = std::move(done)](
            bool ok, const std::string &err
        ) mutable {
            if (ok)
                return setAbout(conv, std::move(edit), std::move(done));
            if (!done)
                return;
            const auto is = [&err](std::initializer_list<const char *> codes) {
                return std::find(codes.begin(), codes.end(), err) != codes.end();
            };
            if (is({"restricted_action",
                    "user_is_restricted",
                    "no_permission",
                    "not_allowed",
                    "not_authorized"}))
                done(false, i18n::tr("You don't have permission to change this."));
            else if (err == "name_taken")
                done(false, i18n::tr("That name is already taken."));
            else if (err.starts_with("invalid_name"))
                done(false, i18n::tr("Use lowercase letters, numbers, \"-\" and \"_\" only."));
            else
                done(false, withReauthHint(friendlySendError(err), err));
        }
    );
}

// conversations.create; the answer is the new channel.
void SlackBackend::createChannel(std::string name, bool isPrivate, ConvDone done) {
    api("conversations.create",
        net::formEncode({{"name", name}, {"is_private", isPrivate ? "true" : "false"}}),
        [this, done](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            model::Conversation c;
            if (err.empty())
                c = mapjson::toConversation(doc.root()["channel"], _store);
            if (c.id.empty()) {
                LOG_WARN("slack", "conversations.create: %s", err.c_str());
                if (done)
                    done(model::kNoConv, err.empty() ? std::string("invalid_response") : err);
                return;
            }
            c.member        = true;
            c.hasMoreBefore = false;                                // nothing posted yet
            c.memberCount   = std::max<uint32_t>(c.memberCount, 1); // just me
            const ConvRef r = _store.addConversation(std::move(c));
            if (done)
                done(r, {});
        });
}

void SlackBackend::loadMembers(ConvRef conv, MembersDone done) {
    if (conv >= _store.conversationCount()) {
        _write->answer(std::move(done), std::vector<model::UserRef>(), std::string());
        return;
    }
    auto ms  = std::make_shared<Write::Members>();
    ms->conv = conv;
    ms->done = std::move(done);
    _write->members(std::move(ms));
}

// ── Me: presence, status, profile ──────────────────────────────────────────

void SlackBackend::setPresence(bool away, Done done) {
    // "auto" lets Slack decide — which, for a session workspace with no
    // official client connected, is away. msga held an rtm.connect socket
    // (RtmPresence) to look active; that is not ported yet.
    api("users.setPresence",
        net::formEncode({{"presence", away ? "away" : "auto"}}),
        [this, away, done = std::move(done)](const json::Document &, const std::string &err) {
            if (err == "cancelled")
                return;
            if (!err.empty()) {
                LOG_WARN("slack", "users.setPresence: %s", err.c_str());
                if (done)
                    done(false, err);
                return;
            }
            if (_store.me != model::kNoUser) {
                _store.user(_store.me).active = !away;
                _store.usersChanged(_store.me);
            }
            // The rich snapshot (manual_away…)
            // only comes from the server — re-poll instead of guessing, and
            // answer once it is in, so the footer settles on the new state.
            refreshSelfPresence([done] {
                if (done)
                    done(true, {});
            });
        });
}

void SlackBackend::setStatus(std::string emoji, std::string text, int64_t expiry, Done done) {
    // The model keeps the bare name; Slack wants ":name:".
    json::Writer p;
    p.beginObject()
        .key("status_text")
        .value(text)
        .key("status_emoji")
        .value(emoji.empty() ? std::string() : str::concat({":", emoji, ":"}))
        .key("status_expiration")
        .value(expiry)
        .endObject();
    _write->setProfile(
        p,
        [emoji = std::move(emoji), text = std::move(text), expiry](model::User &u) {
            u.statusEmoji  = emoji;
            u.statusText   = text;
            u.statusExpiry = text.empty() && emoji.empty() ? 0 : expiry;
        },
        std::move(done)
    );
}

void SlackBackend::loadMyProfile(prim::Fn<void(MyProfile)> done) {
    api("users.profile.get",
        {},
        [this, done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            if (!err.empty()) { // what the Store knows, rather than an empty form
                LOG_WARN("slack", "users.profile.get: %s", err.c_str());
                return Backend::loadMyProfile(done);
            }
            const json::Value p = doc.root()["profile"];
            MyProfile         mp;
            mp.displayName        = std::string(p["display_name"].str());
            mp.realName           = std::string(p["real_name"].str());
            mp.email              = std::string(p["email"].str());
            mp.phone              = std::string(p["phone"].str());
            mp.avatar             = std::string(p["image_512"].str(p["image_192"].str()));
            _write->profile       = mp;
            _write->profileLoaded = true;
            if (done)
                done(std::move(mp));
        });
}

void SlackBackend::updateProfile(
    std::string name, std::string email, std::string phone, Done done
) {
    // Only the fields that changed: an unchanged
    // email would still need the admin rights to set it.
    const MyProfile &was = _write->profile;
    const bool       all = !_write->profileLoaded;
    const struct {
        const char        *key;
        const std::string &now, &before;
    } fields[] = {
        {"display_name", name, was.displayName},
        {"email", email, was.email},
        {"phone", phone, was.phone},
    };
    json::Writer p;
    p.beginObject();
    bool any = false;
    for (const auto &f : fields)
        if (all || f.now != f.before) {
            p.key(f.key).value(f.now);
            any = true;
        }
    p.endObject();
    if (!any) {
        _write->answer(std::move(done), true, "");
        return;
    }
    _write->setProfile(
        p,
        [this, name, email, phone](model::User &u) {
            u.email                     = email;
            _write->profile.displayName = name;
            _write->profile.email       = email;
            _write->profile.phone       = phone;
            u.profileName               = name; // what Slack calls the display name
            u.resolveName(_store.realNames());
        },
        bannerOnFailure(N_("Could not update profile: %1"), std::move(done))
    );
}

// A failed profile or photo change also reaches the error
// banner, with the re-auth hint for a missing scope; `done` hears it as well.
SlackBackend::Done SlackBackend::bannerOnFailure(const char *what, Done done) {
    return [this, alive = _alive, what, done = std::move(done)](bool ok, const std::string &err) {
        if (!ok && *alive && onError)
            onError(withReauthHint(i18n::arg(i18n::tr(what), err), err));
        if (done)
            done(ok, err);
    };
}

void SlackBackend::setPhoto(std::string path, Done done) {
    done = bannerOnFailure(N_("Could not update avatar: %1"), std::move(done));
    _write->postImage(
        "users.setPhoto",
        std::move(path),
        {},
        [this, done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (err.empty()) {
                const json::Value p = doc.root()["profile"];
                std::string       url(p["image_512"].str(p["image_192"].str()));
                if (!url.empty() && _store.me != model::kNoUser) {
                    _store.user(_store.me).avatar = std::move(url);
                    _store.usersChanged(_store.me);
                }
            }
            if (done)
                done(err.empty(), err);
        }
    );
}

// ── Custom emoji ────────────────────────────────────────────────────────────

model::Backend::EmojiUpload SlackBackend::emojiUpload() const {
    EmojiUpload u;
    u.shown = true;
    if (!_creds.sessionAuth())
        u.blocked = i18n::tr(
            "Slack doesn't let apps add emoji. Sign in to this workspace with "
            "your browser to add one here."
        );
    return u;
}

void SlackBackend::addEmoji(std::string name, std::string path, Done done) {
    // mode=data: the picture itself. Slack sends no event for it on the
    // connections msga keeps, so the list is read again, and done waits for
    // it: the picker that comes back finds the emoji.
    _write->postImage(
        "emoji.add",
        std::move(path),
        {{"mode", "data"}, {"name", std::move(name)}},
        [this, done = std::move(done)](const json::Document &, const std::string &err) {
            if (!err.empty())
                return done ? done(false, err) : void();
            reloadEmoji([done] {
                if (done)
                    done(true, {});
            });
        }
    );
}

// ── Search ──────────────────────────────────────────────────────────────────

void SlackBackend::search(
    std::string query, prim::Fn<void(std::vector<SearchHit>)> done, ConvRef onlyIn
) {
    // The contract is newest first, hence the timestamp sort (msga took
    // Slack's default "score" order). Scoped to one conversation: a channel
    // narrows server-side with in:#name; a DM or group has no such modifier,
    // so the net widens (count 100) — and the hits are filtered to the
    // conversation either way.
    const bool scoped = onlyIn != model::kNoConv && onlyIn < _store.conversationCount();
    if (scoped && !_store.conversation(onlyIn).isDirect() &&
        !_store.conversation(onlyIn).name.empty())
        query += " in:#" + _store.conversation(onlyIn).name;
    api("search.messages",
        net::formEncode(
            {{"query", query},
             {"count", scoped ? "100" : "20"},
             {"sort", "timestamp"},
             {"sort_dir", "desc"}}
        ),
        [this, done = std::move(done), onlyIn](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            std::vector<SearchHit> hits;
            if (!err.empty())
                LOG_WARN("slack", "search.messages: %s", err.c_str());
            for (json::Value m : doc.root()["messages"]["matches"]) {
                SearchHit h;
                h.conv = _store.findConversation(m["channel"]["id"].str());
                h.ts   = model::parseTs(m["ts"].str());
                if (h.conv == model::kNoConv || !h.ts ||
                    (onlyIn != model::kNoConv && h.conv != onlyIn))
                    continue; // a conversation the roster doesn't have (or not this chat)
                // A reply names its thread in thread_ts, or only in the
                // permalink's query ("…?thread_ts=…&cid=…").
                h.thread = model::parseTs(m["thread_ts"].str());
                if (!h.thread) {
                    const std::string_view link = m["permalink"].str();
                    const size_t           q    = link.find('?');
                    if (q != std::string_view::npos)
                        h.thread = model::parseTs(net::queryValue(link.substr(q + 1), "thread_ts"));
                }
                if (h.thread == h.ts)
                    h.thread = 0; // a root is a top-level hit
                h.text = m["text"].str();
                hits.push_back(h);
            }
            if (done)
                done(std::move(hits));
        });
}

// ── Bookmarks and files ─────────────────────────────────────────────────────

void SlackBackend::loadBookmarks(ConvRef conv, BookmarksDone done) {
    const std::string &id = convId(conv);
    if (id.empty()) {
        if (done)
            done(false, {});
        return;
    }
    api("bookmarks.list",
        net::formEncode({{"channel_id", id}}),
        [done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            if (!err.empty()) {
                // missing_scope: an OAuth token from before bookmarks:read.
                LOG_WARN("slack", "bookmarks.list: %s", err.c_str());
                if (done)
                    done(false, {});
                return;
            }
            if (done)
                done(true, mapjson::toBookmarks(doc.root()["bookmarks"]));
        });
}

void SlackBackend::loadFile(const std::string &id, FileDone done) {
    api("files.info",
        net::formEncode({{"file", id}}),
        [this, done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (!done || err == "cancelled")
                return;
            model::File file;
            if (err.empty())
                file = mapjson::toSharedFile(doc.root()["file"], _store).file;
            done(std::move(file), err);
        });
}

void SlackBackend::findFileMessage(
    ConvRef conv, const std::string &id, prim::Fn<void(Ts, Ts)> done
) {
    api("files.info",
        net::formEncode({{"file", id}}),
        [channel = convId(conv),
         done    = std::move(done)](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            Ts first = 0, thread = 0;
            for (const char *kind : {"public", "private"})
                for (const json::Value share : doc.root()["file"]["shares"][kind][channel]) {
                    const Ts ts = model::parseTs(share["ts"].str());
                    if (ts && (!first || ts < first)) {
                        first  = ts;
                        thread = model::parseTs(share["thread_ts"].str());
                    }
                }
            done(first, thread == first ? 0 : thread);
        });
}

void SlackBackend::loadConversationFiles(ConvRef conv, int page, prim::Fn<void(FilesPage)> done) {
    const std::string &id = convId(conv);
    if (id.empty()) {
        if (done)
            done({{}, 0, "channel_not_found"});
        return;
    }
    page = std::max(page, 1);
    api("files.list",
        net::formEncode({{"channel", id}, {"count", "50"}, {"page", str::number(page)}}),
        [this, page, done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            FilesPage out;
            if (!err.empty()) {
                LOG_WARN("slack", "files.list: %s", err.c_str());
                out.error = err;
            } else {
                for (json::Value f : doc.root()["files"])
                    out.files.push_back(mapjson::toSharedFile(f, _store));
                // Newest first: the pages are, the files within one not always.
                prim::sort(
                    out.files.begin(),
                    out.files.end(),
                    [](const model::SharedFile &a, const model::SharedFile &b) {
                        return a.created > b.created;
                    }
                );
                const json::Value paging = doc.root()["paging"];
                if (page < paging["pages"].integer())
                    out.nextPage = page + 1;
            }
            if (done)
                done(std::move(out));
        });
}

// ── Channel canvases ────────────────────────────────────────────────────────
// The canvas calls. The Store follows each answer: the
// conversation's canvasId / canvasTitle, which the header's tab shows.

namespace {

ConvRef canvasConv(const model::Store &s, std::string_view fileId) {
    for (ConvRef r = 0; r < s.conversationCount(); ++r)
        if (s.conversation(r).canvasId == fileId)
            return r;
    return model::kNoConv;
}

// fileId "" drops the canvas; title "" keeps the one known.
void setCanvas(model::Store &s, ConvRef conv, std::string fileId, std::string title) {
    if (conv == model::kNoConv)
        return;
    const model::Conversation &c = s.conversation(conv);
    if (fileId.empty())
        title.clear();
    else if (title.empty())
        title = c.canvasTitle.empty() ? std::string("Canvas") : c.canvasTitle;
    if (c.canvasId == fileId && c.canvasTitle == title)
        return;
    s.updateConversation(conv, [&](model::Conversation &x) {
        x.canvasId    = std::move(fileId);
        x.canvasTitle = std::move(title);
    });
}

std::string markdownContent(std::string_view markdown) {
    json::Writer w;
    w.beginObject().key("type").value("markdown").key("markdown").value(markdown).endObject();
    return w.take();
}

} // namespace

void SlackBackend::loadChannelCanvas(ConvRef conv, prim::Fn<void(std::string)> done) {
    const std::string &id = convId(conv);
    if (id.empty()) {
        _write->answer(std::move(done), std::string());
        return;
    }
    api("conversations.info",
        net::formEncode({{"channel", id}}),
        [this, conv, done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            std::string fileId;
            if (err.empty()) {
                model::Conversation info = mapjson::toConversation(doc.root()["channel"], _store);
                fileId                   = info.canvasId;
                setCanvas(_store, conv, fileId, {});
                // The featured workflows as they are now: this answer decides
                // (the roster's merges keep the last ones; they can't tell).
                // So are the topic, the purpose and a channel's name, which
                // change unheard.
                _store.updateConversation(conv, [&](model::Conversation &x) {
                    if (!x.isDirect() && !info.name.empty())
                        x.name = std::move(info.name);
                    x.featuredWorkflows = std::move(info.featuredWorkflows);
                    x.topic             = std::move(info.topic);
                    x.purpose           = std::move(info.purpose);
                });
            } else {
                // Unknown: keep what the Store has.
                LOG_WARN("slack", "conversations.info (canvas): %s", err.c_str());
                fileId = _store.conversation(conv).canvasId;
            }
            if (done)
                done(std::move(fileId));
        });
}

void SlackBackend::loadCanvasMeta(const std::string &fileId, CanvasMetaDone done) {
    api("files.info",
        net::formEncode({{"file", fileId}}),
        [this, fileId, done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            if (err.empty()) {
                const json::Value f = doc.root()["file"];
                std::string       title(f["title"].str());
                setCanvas(_store, canvasConv(_store, fileId), fileId, title);
                if (done)
                    done(std::move(title), std::string(f["permalink"].str()), CanvasState::Ok);
                return;
            }
            // Gone / NoAccess are routine (deleted elsewhere while
            // conversations.info still names it; a channel not joined).
            CanvasState state = CanvasState::Ok;
            if (err == "file_deleted" || err == "file_not_found")
                state = CanvasState::Gone;
            else if (err == "not_visible")
                state = CanvasState::NoAccess;
            else
                LOG_WARN("slack", "files.info (canvas): %s", err.c_str());
            if (state == CanvasState::Gone)
                setCanvas(_store, canvasConv(_store, fileId), {}, {});
            if (done)
                done({}, {}, state);
        });
}

void SlackBackend::loadCanvasContent(const std::string &fileId, CanvasHtmlDone done) {
    // files.info → url_private → an authed GET: canvases come back as HTML
    // (<div class="quip-canvas-content">…, blocks carrying section ids).
    api("files.info",
        net::formEncode({{"file", fileId}}),
        [this, done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            const std::string url(doc.root()["file"]["url_private"].str());
            if (!err.empty() || url.empty()) {
                if (done)
                    done({}, err.empty() ? std::string("no_url") : err);
                return;
            }
            net::Request req;
            req.url = url;
            addFileAuthHeaders(req.headers, _auth, url);
            _write->raw(std::move(req), [done](net::Response r) {
                if (r.error == "cancelled")
                    return;
                std::string e = r.error;
                if (e.empty() && !r.ok())
                    e = str::concat({"http ", str::number(r.status)});
                if (!e.empty())
                    LOG_WARN("slack", "canvas download: %s", e.c_str());
                if (done)
                    done(e.empty() ? std::move(r.body) : std::string(), e);
            });
        });
}

void SlackBackend::createChannelCanvas(ConvRef conv, std::string markdown, CanvasCreated done) {
    std::string form;
    addParam(form, "channel_id", convId(conv));
    if (!markdown.empty())
        addParam(form, "document_content", markdownContent(markdown));
    api("conversations.canvases.create",
        std::move(form),
        [this, conv, done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            std::string fileId(doc.root()["canvas_id"].str());
            if (!err.empty())
                LOG_WARN("slack", "conversations.canvases.create: %s", err.c_str());
            else
                setCanvas(_store, conv, fileId, "Untitled");
            if (done)
                done(err.empty() ? std::move(fileId) : std::string(), err);
        });
}

void SlackBackend::editCanvas(
    const std::string &fileId, std::vector<CanvasChange> changes, Done done
) {
    // canvases.edit takes one change per call ("no more than 1 items
    // allowed", verified by msga): sent one by one, in order.
    if (changes.empty()) {
        _write->answer(std::move(done), true, "");
        return;
    }
    const CanvasChange c = std::move(changes.front());
    changes.erase(changes.begin());
    using Op                        = CanvasChange::Op;
    const bool               rename = c.op == Op::Rename;
    static const char *const kOps[] = {
        "rename", "replace", "replace", "delete", "insert_before", "insert_after"
    };
    json::Writer w;
    w.beginArray().beginObject().key("operation").value(kOps[int(c.op)]);
    if (!c.sectionId.empty())
        w.key("section_id").value(c.sectionId);
    if (c.op != Op::DeleteSection) {
        w.key(rename ? "title_content" : "document_content").beginObject();
        w.key("type").value("markdown").key("markdown").value(c.markdown);
        w.endObject();
    }
    w.endObject().endArray();
    std::string form;
    addParam(form, "canvas_id", fileId);
    addParam(form, "changes", w.str());
    api("canvases.edit",
        std::move(form),
        [this,
         fileId,
         title   = rename ? c.markdown : std::string(),
         changes = std::move(changes),
         done    = std::move(done)](const json::Document &, const std::string &err) mutable {
            if (err == "cancelled")
                return;
            if (!err.empty()) {
                LOG_WARN("slack", "canvases.edit: %s", err.c_str());
                if (done)
                    done(false, err);
                return;
            }
            if (!title.empty())
                setCanvas(_store, canvasConv(_store, fileId), fileId, title);
            editCanvas(fileId, std::move(changes), std::move(done));
        });
}

void SlackBackend::deleteCanvas(const std::string &fileId, Done done) {
    api(
        "canvases.delete",
        net::formEncode({{"canvas_id", fileId}}),
        [this, fileId](const json::Document &) {
            setCanvas(_store, canvasConv(_store, fileId), {}, {});
        },
        std::move(done)
    );
}

// ── Slash commands ──────────────────────────────────────────────────────────

namespace {

// The built-in commands for Slack, in menu order.
const struct {
    const char *name, *desc, *usage;
} kNativeCommands[] = {
    {"shrug", N_("Appends \xC2\xAF\\_(\xE3\x83\x84)_/\xC2\xAF to your message"), N_("[message]")},
    {"mute", N_("Mute or unmute a channel"), ""},
    {"active", N_("Set yourself to active"), ""},
    {"away", N_("Toggle your away status"), ""},
    {"dnd", N_("Pause or resume notifications"), N_("[duration, e.g. 30m or 2h] or off")},
    {"status", N_("Set or clear your status"), N_("[:emoji:] [text] or clear")},
    {"msg", N_("Send a direct message"), N_("@user [message]")},
    {"dm", N_("Send a direct message"), N_("@user [message]")},
    {"leave", N_("Leave a channel or conversation"), ""},
};

} // namespace

// The workspace's own commands (commands.list) first, then the built-ins it
// doesn't already have. Every one runs here: none is
// posted as a message.
std::vector<model::Backend::Command> SlackBackend::commands(ConvRef) {
    std::vector<Command> out = serverCommands();
    for (const auto &n : kNativeCommands) {
        const bool dup = std::any_of(out.begin(), out.end(), [&](const Command &c) {
            return str::asciiLower(c.name) == n.name;
        });
        if (dup)
            continue;
        Command c;
        c.name   = n.name;
        c.desc   = i18n::tr(n.desc);
        c.usage  = *n.usage ? i18n::tr(n.usage) : "";
        c.local  = true;
        c.source = "Slack";
        out.push_back(std::move(c));
    }
    return out;
}

// The built-ins never change: only commands.list's answer moves it.
uint64_t SlackBackend::commandsRevision(ConvRef) {
    return commandsRev();
}

model::Backend::LocalResult SlackBackend::runLocalCommand(
    ConvRef conv, Ts thread, const std::string &name, const std::string &args, FormDone formDone
) {
    LocalResult       r;
    const std::string cmd    = str::asciiLower(name);
    // Every answer that isn't immediate reaches the error banner; success
    // says nothing.
    auto              failed = [this](std::string message) {
        if (onError)
            onError(message);
    };
    if (cmd == "shrug") {
        static constexpr std::string_view kShrug = "\xC2\xAF\\_(\xE3\x83\x84)_/\xC2\xAF";
        // Typed in a thread: the reply goes there.
        send(
            conv,
            args.empty() ? std::string(kShrug) : str::concat({args, " ", kShrug}),
            thread,
            nullptr
        );
    } else if (cmd == "msg" || cmd == "dm") {
        std::string_view  a   = str::trim(args);
        const size_t      sp  = a.find(' ');
        std::string_view  who = a.substr(0, sp);
        const std::string rest(
            sp == std::string_view::npos ? std::string_view() : str::trim(a.substr(sp + 1))
        );
        model::UserRef target = model::kNoUser;
        if (str::startsWith(who, "<@") && who.size() > 3 && who.back() == '>') {
            std::string_view id = who.substr(2, who.size() - 3);
            id                  = id.substr(0, id.find('|'));
            target              = _store.findUser(id);
        } else {
            const std::string want =
                str::asciiLower(str::startsWith(who, "@") ? who.substr(1) : who);
            for (size_t i = 0; i < _store.userCount() && target == model::kNoUser && !want.empty();
                 ++i) {
                const model::User &u = _store.user(model::UserRef(i));
                if (str::asciiLower(u.name) == want || str::asciiLower(u.displayName) == want ||
                    str::asciiLower(u.profileName) == want || str::asciiLower(u.realName) == want)
                    target = model::UserRef(i);
            }
        }
        if (target == model::kNoUser) {
            r.error = i18n::arg(i18n::tr("No such user: %1"), who);
            if (formDone)
                formDone({}, {});
            return r;
        }
        openDm(target, [this, rest](ConvRef dm) {
            if (dm != model::kNoConv && !rest.empty())
                send(dm, rest, 0, nullptr);
        });
    } else if (cmd == "leave") {
        leave(conv);
    } else if (cmd == "mute") {
        if (conv < _store.conversationCount())
            setMuted(conv, !_store.conversation(conv).muted);
    } else if (cmd == "away" || cmd == "active") {
        // /away toggles like the official client; /active is never away.
        const bool away = cmd == "away" && !selfPresence().manualAway;
        setPresence(away, [failed](bool ok, const std::string &err) {
            if (!ok)
                failed(
                    withReauthHint(i18n::arg(i18n::tr("Could not change presence: %1"), err), err)
                );
        });
    } else if (cmd == "status") {
        const std::string a(str::trim(args));
        std::string       emoji, text = a;
        if (str::asciiLower(a) == "clear") {
            text.clear();
        } else if (!a.empty() && a[0] == ':') {
            if (const size_t end = a.find(':', 1); end != std::string::npos && end > 1) {
                emoji = a.substr(1, end - 1);
                text  = std::string(str::trim(std::string_view(a).substr(end + 1)));
            }
        }
        setStatus(emoji, text, 0, [failed](bool ok, const std::string &err) {
            if (!ok)
                failed(withReauthHint(i18n::arg(i18n::tr("Could not set status: %1"), err), err));
        });
    } else if (cmd == "dnd") {
        const int minutes = parseDndMinutes(args);
        if (minutes < 0) {
            r.error = i18n::tr(
                "Usage: /dnd [duration, e.g. 30m or 2h] \xE2\x80\x94 or /dnd off to resume"
            );
            if (formDone)
                formDone({}, {});
            return r;
        }
        setDndSnooze(minutes, [failed](bool ok, const std::string &err) {
            if (!ok)
                failed(withReauthHint(
                    i18n::arg(i18n::tr("Could not update notifications: %1"), err), err
                ));
        });
    } else {
        runServiceCommand(conv, thread, cmd, args, std::move(formDone));
        return r;
    }
    if (formDone)
        formDone({}, {});
    return r;
}

// dnd.setSnooze for a number of minutes, dnd.endSnooze
// for 0; my User shows it at once (the dnd_updated_user echo agrees).
void SlackBackend::setDndSnooze(int minutes, Done done) {
    api(
        minutes > 0 ? "dnd.setSnooze" : "dnd.endSnooze",
        minutes > 0 ? net::formEncode({{"num_minutes", str::number(int64_t(minutes))}})
                    : std::string(),
        [this, minutes](const json::Document &) {
            if (_store.me != model::kNoUser) {
                _store.user(_store.me).dnd = minutes > 0;
                _store.usersChanged(_store.me);
            }
        },
        std::move(done)
    );
}

// ── Bot buttons (slack-bot-button-press.md) ─────────────────────────────────
// blocks.actions — internal, session tokens only — as the web client sends
// it: the app's bot id as service_id, the button, the message as container.
// Never retried (a press is not idempotent).
void SlackBackend::pressButton(ConvRef conv, Ts ts, const std::string &buttonId, Done done) {
    const model::Message *m  = _store.findMessage(conv, ts);
    const model::Button  *bt = nullptr;
    if (m && m->extra)
        for (const model::Button &x : m->extra->buttons)
            if (!buttonId.empty() && x.id == buttonId && !bt)
                bt = &x;
    if (!bt || !_creds.sessionAuth() || m->extra->botId.empty()) {
        _write->answer(std::move(done), false, kUnpressableButton);
        return;
    }
    const int64_t ms = base::nowMicros() / 1000;
    json::Writer  a;
    a.beginArray().beginObject();
    a.key("action_id").value(bt->id).key("block_id").value(bt->blockId).key("type").value("button");
    a.key("text").beginObject().key("type").value("plain_text").key("text").value(bt->label);
    a.endObject();
    a.key("action_ts").value(model::formatTs(ms * 1000));
    if (!bt->value.empty())
        a.key("value").value(bt->value);
    if (bt->style != model::Button::Style::Default)
        a.key("style").value(bt->style == model::Button::Style::Primary ? "primary" : "danger");
    a.endObject().endArray();
    json::Writer c;
    c.beginObject().key("type").value("message").key("message_ts").value(model::formatTs(ts));
    c.key("channel_id").value(convId(conv)).key("is_ephemeral").value(false);
    if (m->isReply())
        c.key("thread_ts").value(model::formatTs(m->threadTs));
    c.endObject();
    std::string form;
    addParam(form, "service_id", m->extra->botId);
    addParam(form, "client_token", "msga-" + str::number(ms));
    addParam(form, "actions", a.str());
    addParam(form, "container", c.str());
    api("blocks.actions", std::move(form), nullptr, std::move(done));
}

// ── The account's Slack theme ───────────────────────────────────────────────

void SlackBackend::loadSidebarTheme(prim::Fn<void(SidebarTheme, std::string)> done) {
    if (!_creds.sessionAuth()) {
        _write->answer(std::move(done), SidebarTheme(), "not_supported");
        return;
    }
    api("users.prefs.get",
        {},
        [done = std::move(done)](const json::Document &doc, const std::string &err) {
            if (err == "cancelled")
                return;
            if (!err.empty()) {
                LOG_WARN("slack", "users.prefs.get: %s", err.c_str());
                if (done)
                    done({}, err);
                return;
            }
            const json::Value p = doc.root()["prefs"];
            SidebarTheme      t;
            t.iaTheme = std::string(p["ia_theme"].str());
            // The legacy slots, a JSON object (often sent as a string).
            json::Document inner;
            json::Value    legacy = p["sidebar_theme_custom_values"];
            if (legacy.isString() && inner.parse(std::string(legacy.str()), nullptr))
                legacy = inner.root();
            static const char *const kSlots[] = {
                "column_bg",
                "menu_bg",
                "active_item",
                "active_item_text",
                "hover_item",
                "text_color",
                "active_presence",
                "badge",
            };
            std::string values;
            bool        complete = legacy.isObject();
            for (const char *k : kSlots) {
                const std::string_view v = legacy[k].str();
                complete                 = complete && !v.empty();
                values += (values.empty() ? "" : ",") + std::string(v);
            }
            if (complete && legacy.has("top_nav_bg") && legacy.has("top_nav_text"))
                values += str::concat(
                    {",", legacy["top_nav_bg"].str(), ",", legacy["top_nav_text"].str()}
                );
            if (complete)
                t.legacyValues = std::move(values);
            if (done)
                done(std::move(t), {});
        });
}

} // namespace slack

#include "app/agent_cli/live.h"
#include "app/agent_cli/catalog.h"

#include "app/model/jobs.h"
#include "app/model/store.h"
#include "app/slack/slack_backend.h"
#include "base/thread.h"
#include "base/time.h"
#include "plat/plat.h"
#include "prim/fn.h"

#include <algorithm>
#include <map>

namespace agent_cli {
namespace {

struct DraftTarget {
    std::string workspace, channel, thread;
    bool        operator==(const DraftTarget &) const = default;
};

// Atomically reserve one composer for list, guarded change and read-back on
// this desktop. Slack also checks the last edit version for other clients.
std::shared_ptr<DraftTarget> reserveDraft(DraftTarget target) {
    static std::vector<std::weak_ptr<DraftTarget>> active; // UI loop only
    std::erase_if(active, [](const auto &entry) { return entry.expired(); });
    for (const auto &entry : active)
        if (const auto current = entry.lock(); current && *current == target)
            return {};
    auto slot = std::make_shared<DraftTarget>(std::move(target));
    active.push_back(slot);
    return slot;
}

// What Slack's auth.test said about an account's sign-in, kept while that account
// lives. A read reuses it in place of one more auth.test; status and every change
// ask Slack again, and a read that Slack refuses as signed out forgets it.
struct SignIn {
    std::weak_ptr<bool> account;
    std::string         answer;
};
std::map<std::string, SignIn, std::less<>> &signIns() {
    static std::map<std::string, SignIn, std::less<>> known; // UI loop only
    return known;
}

// Everything one request owns. The worker sequences operations; only the UI
// loop dispatches on the account, reads the store and delivers the result.
struct Session {
    plat::App                              *app;
    slack::SlackBackend                    *backend;
    std::shared_ptr<bool>                   alive;
    std::string                             team;
    prim::Fn<bool()>                        requestActive;
    prim::Fn<bool(json::Value)>             fileAllowed;
    OpenAttachment                          openAttachment;
    size_t                                  downloadLimit = defaultDownloadLimit;
    prim::Fn<void(Result)>                  done;
    std::shared_ptr<DraftTarget>            slot; // holds the composer through read-back and delivery
    std::shared_ptr<const CatalogDirectory> directory;
    DmChannels                              dmChannels;
    std::string                             args;
    std::string                             signIn, checkedSignIn; // auth.test: reused, fresh
    Result                                  result{};
    // Only the metadata for this one file is kept until the response is
    // published. Re-evaluate the user's current grant at delivery time.
    json::Document                          downloadMetadata;
    bool                                    binary           = false;
    bool                                    messages         = false;
    bool                                    dispatchedChange = false; // UI loop only

    bool accountCurrent() const {
        if (!*alive)
            return false;
        const auto &id = backend->store().workspaceId;
        return id.empty() || id == team;
    }
    bool   current() const { return accountCurrent() && (!requestActive || requestActive()); }
    Result closed() const {
        if (!accountCurrent())
            return error(dispatchedChange ? 31 : 12, "workspace_closed");
        return error(dispatchedChange ? 31 : 30, "request_cancelled");
    }
};
using SessionRef = std::shared_ptr<Session>;

// One question the worker puts to the UI loop, and its answer.
struct Exchange {
    base::Mutex    mutex;
    base::CondVar  ready;
    bool           finished = false;
    std::string    subject, form; // a Slack method and its form, or a file ID
    bool           binary = false;
    json::Document document;
    Result         result{};
    std::string    error;

    void finish(std::string why) {
        base::Lock lock(mutex);
        error    = std::move(why);
        finished = true;
        ready.notifyOne();
    }
};
using ExchangeRef = std::shared_ptr<Exchange>;
using Start       = void (*)(const SessionRef &, int left, const ExchangeRef &);

enum Wait { Finished, Cancelled, TimedOut };

// The worker sequences operations. Only the UI loop can dispatch a request
// on the account, after checking its lifetime and the caller's deadline.
Wait onAccount(const SessionRef &session, int timeoutMs, const ExchangeRef &state, Start start) {
    const int64_t until  = base::monotonicMs() + timeoutMs;
    const bool    posted = model::postFromBackground(session->app, [session, state, until, start] {
        const auto left = until - base::monotonicMs();
        if (left <= 0 || !session->current()) {
            state->finish("cancelled");
            return;
        }
        start(session, static_cast<int>(left), state);
    });
    if (!posted)
        return Cancelled;
    base::Lock lock(state->mutex);
    while (!state->finished) {
        const auto left = until - base::monotonicMs();
        if (left <= 0)
            return TimedOut;
        state->ready.waitFor(lock, static_cast<int>(left));
    }
    return Finished;
}

void startExchange(const SessionRef &session, int left, const ExchangeRef &state) {
    const auto &method = state->subject;
    if (detail::hasWord("chat.postMessage chat.update drafts.create drafts.update drafts.delete", method) ||
        isCatalogWriteMethod(method))
        session->dispatchedChange = true;
    session->backend->apiOnce(
        method,
        std::move(state->form),
        left,
        [state](json::Document reply, std::string error) {
            state->document = std::move(reply);
            state->finish(std::move(error));
        }
    );
}

std::string exchange(
    const SessionRef &session,
    std::string_view  method,
    std::string       form,
    json::Document   &output,
    int               timeoutMs
) {
    const auto state = std::make_shared<Exchange>();
    state->subject   = method;
    state->form      = std::move(form);
    const Wait wait  = onAccount(session, timeoutMs, state, startExchange);
    if (wait != Finished)
        return wait == Cancelled ? "cancelled" : "timeout";
    output = std::move(state->document);
    return std::move(state->error);
}

void startDownload(const SessionRef &session, int left, const ExchangeRef &state) {
    const auto until = base::monotonicMs() + left;
    startCatalogDownload(
        *session->backend,
        state->subject,
        left,
        [session, until] { return base::monotonicMs() < until && session->current(); },
        [session](json::Value file) {
            if (!session->fileAllowed || !session->fileAllowed(file))
                return false;
            // The file and its sharing channels came from files.info.
            if (session->binary && !session->downloadMetadata.root().isObject())
                return session->downloadMetadata.parse(json::write(file));
            return true;
        },
        [state](Result response) {
            state->result = std::move(response);
            state->finish({});
        },
        state->binary ? session->openAttachment : OpenAttachment{},
        session->downloadLimit
    );
}

Result download(const SessionRef &session, const std::string &fileId, int timeoutMs, bool binary) {
    if (!session->fileAllowed)
        return error(30, "local_file_permission_required");
    if (binary && !session->openAttachment)
        return error(16, "file_spool_unavailable");
    const auto state = std::make_shared<Exchange>();
    state->subject   = fileId;
    state->binary    = binary;
    const Wait wait  = onAccount(
        session,
        std::clamp(timeoutMs, 1, binary ? spoolDownloadMs : inlineDownloadMs),
        state,
        startDownload
    );
    if (wait == Finished && state->error.empty())
        return std::move(state->result);
    return error(wait == TimedOut ? 15 : 16, "file_read_unavailable");
}

void work(const SessionRef &session) {
    json::Document argsDoc;
    argsDoc.parse(std::move(session->args));
    CatalogAccess catalog;
    catalog.directory    = session->directory;
    catalog.downloadFile = [session](const std::string &fileId, int timeoutMs, bool binary) {
        return download(session, fileId, timeoutMs, binary);
    };
    session->result = execute(
        argsDoc.root(),
        session->team,
        [&](std::string_view method, std::string form, json::Document &doc, int timeoutMs) {
            if (method != "auth.test")
                return exchange(session, method, std::move(form), doc, timeoutMs);
            if (!session->signIn.empty() && doc.parse(std::string(session->signIn)))
                return std::string();
            auto why = exchange(session, method, std::move(form), doc, timeoutMs);
            if (why.empty())
                session->checkedSignIn = json::write(doc.root());
            return why;
        },
        session->dmChannels,
        &catalog
    );
}

void deliver(Session &session) {
    auto      &result   = session.result;
    const auto metadata = session.downloadMetadata.root();
    if (session.accountCurrent() && !session.checkedSignIn.empty())
        signIns()[session.team] = {session.alive, std::move(session.checkedSignIn)};
    else if (result.code == 12 && !session.signIn.empty())
        signIns().erase(session.team);
    if (!session.current())
        result = session.closed();
    else if (
        !result.code && session.binary &&
        (!session.fileAllowed || !metadata.isObject() || !session.fileAllowed(metadata))
    )
        result = error(30, "local_file_permission_required");
    else if (session.messages)
        resolveMessageAuthors(result, session.backend->store());
    session.done(std::move(result));
    // Nothing of the request outlives its delivery, whoever still holds the session.
    session.slot.reset();
    session.done = nullptr;
}
} // namespace

void runLive(
    slack::SlackBackend        &backend,
    std::string_view            exactTeam,
    json::Value                 request,
    prim::Fn<void(Result)>      done,
    prim::Fn<bool()>            requestActive,
    prim::Fn<bool(json::Value)> fileAllowed,
    OpenAttachment              openAttachment,
    size_t                      downloadLimit
) {
    using detail::flag;
    using detail::text;
    const auto &store = backend.store();
    if (text(request, "workspace") != exactTeam || exactTeam.empty() ||
        (!store.workspaceId.empty() && store.workspaceId != exactTeam))
        return detail::reply(done, 12, "workspace_sign_in_mismatch");
    const auto session     = std::make_shared<Session>();
    session->app           = &backend.app();
    session->backend       = &backend;
    session->alive         = backend.alive();
    session->team          = exactTeam;
    session->requestActive = std::move(requestActive);
    if (!session->current()) {
        done(session->closed());
        return;
    }
    const auto action = text(request, "action");
    const bool drafts = action.starts_with("draft ");
    if (flag(request, "apply") && drafts &&
        detail::hasWord("create update delete", action.substr(6))) {
        session->slot = reserveDraft(
            {session->team, json::owned(request["channel"]), json::owned(request["thread"])}
        );
        if (!session->slot)
            return detail::reply(done, 30, "draft_change_in_progress");
    }
    if (drafts) {
        for (size_t i = 0; i < store.conversationCount(); ++i) {
            const auto &conversation = store.conversation(model::ConvRef(i));
            if (conversation.kind == model::ConvKind::Dm && conversation.dmUser < store.userCount())
                detail::addPair(
                    session->dmChannels, store.user(conversation.dmUser).id, conversation.id
                );
        }
    }
    if (needsCatalogDirectory(request))
        session->directory = snapshotCatalogDirectory(store);
    if (action == "read" || (isCatalogAction(action) && !isCatalogMutation(action))) {
        const auto known = signIns().find(session->team);
        if (known != signIns().end() && known->second.account.lock() == session->alive)
            session->signIn = known->second.answer;
    }
    session->binary         = flag(request, "binary");
    session->messages       = action == "read" || action == "search" ||
                              ((action == "unreads" || action == "saved list") &&
                               flag(request, "include_messages"));
    session->fileAllowed    = std::move(fileAllowed);
    session->openAttachment = std::move(openAttachment);
    session->downloadLimit  = downloadLimit;
    session->args           = json::write(request);
    session->done           = std::move(done);
    model::runInBackground(
        backend.app(), [session] { work(session); }, [session] { deliver(*session); }
    );
}
} // namespace agent_cli

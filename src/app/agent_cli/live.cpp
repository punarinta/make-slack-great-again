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

struct Session {
    plat::App            *app;
    slack::SlackBackend  *backend;
    std::shared_ptr<bool> alive;
    std::string           team;
    prim::Fn<bool()>      requestActive;
    bool                  dispatchedChange = false; // UI loop only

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

template <class Reply>
struct Exchange {
    base::Mutex   mutex;
    base::CondVar ready;
    bool          finished = false;
    Reply         reply;
    std::string   error;
};

// The worker sequences operations. Only the UI loop can dispatch a request
// on the account, after checking its lifetime and the caller's deadline.
template <class Reply, class Start>
std::string
onAccount(const std::shared_ptr<Session> &session, int timeoutMs, Reply &output, Start start) {
    const int64_t until  = base::monotonicMs() + timeoutMs;
    auto          state  = std::make_shared<Exchange<Reply>>();
    const bool    posted = model::postFromBackground(
        session->app, [session, state, until, start = std::move(start)]() mutable {
            const auto finish = [state](Reply reply, std::string error) {
                base::Lock lock(state->mutex);
                state->reply    = std::move(reply);
                state->error    = std::move(error);
                state->finished = true;
                state->ready.notifyOne();
            };
            const auto left = until - base::monotonicMs();
            if (left <= 0 || !session->current()) {
                finish({}, "cancelled");
                return;
            }
            start(static_cast<int>(left), finish);
        }
    );
    if (!posted)
        return "cancelled";
    base::Lock lock(state->mutex);
    while (!state->finished) {
        const auto left = until - base::monotonicMs();
        if (left <= 0)
            return "timeout";
        state->ready.waitFor(lock, static_cast<int>(left));
    }
    output = std::move(state->reply);
    return state->error;
}

std::string exchange(
    const std::shared_ptr<Session> &session,
    std::string_view                method,
    std::string                     form,
    json::Document                 &output,
    int                             timeoutMs
) {
    return onAccount(
        session,
        timeoutMs,
        output,
        [session,
         method = std::string(method),
         form   = std::move(form)](int left, slack::OwnedApiDone finish) mutable {
            if (method == "chat.postMessage" || method == "drafts.create" ||
                method == "drafts.update" || method == "drafts.delete" ||
                isCatalogWriteMethod(method))
                session->dispatchedChange = true;
            session->backend->apiOnce(method, std::move(form), left, std::move(finish));
        }
    );
}
} // namespace

void runLive(
    slack::SlackBackend        &backend,
    std::string_view            exactTeam,
    json::Value                 request,
    prim::Fn<void(Result)>      done,
    prim::Fn<bool()>            requestActive,
    prim::Fn<bool(json::Value)> fileAllowed,
    OpenAttachment              openAttachment
) {
    if (request["workspace"].str() != exactTeam || exactTeam.empty() ||
        (!backend.store().workspaceId.empty() && backend.store().workspaceId != exactTeam)) {
        done(error(12, "workspace_sign_in_mismatch"));
        return;
    }
    const auto session = std::make_shared<Session>(Session{
        &backend.app(), &backend, backend.alive(), std::string(exactTeam), std::move(requestActive)
    });
    if (!session->current()) {
        done(session->closed());
        return;
    }
    std::shared_ptr<DraftTarget> slot;
    const auto                   action = request["action"].str();
    if (request["apply"].boolean() &&
        (action == "draft create" || action == "draft update" || action == "draft delete")) {
        slot = reserveDraft(
            {session->team, json::owned(request["channel"]), json::owned(request["thread"])}
        );
        if (!slot) {
            done(error(30, "draft_change_in_progress"));
            return;
        }
    }
    DmChannels dmChannels;
    if (action.starts_with("draft ")) {
        const auto &store = backend.store();
        for (size_t i = 0; i < store.conversationCount(); ++i) {
            const auto &conversation = store.conversation(model::ConvRef(i));
            if (conversation.kind == model::ConvKind::Dm && conversation.dmUser < store.userCount())
                dmChannels.emplace(store.user(conversation.dmUser).id, conversation.id);
        }
    }
    CatalogAccess catalog;
    if (needsCatalogDirectory(request))
        catalog.directory = snapshotCatalogDirectory(backend.store());
    // Only the metadata for this one file is kept until the response is
    // published. Re-evaluate the user's current grant at delivery time.
    auto downloadMetadata =
        request["binary"].boolean() ? std::make_shared<json::Document>() : nullptr;
    catalog.downloadFile = [session,
                            downloadMetadata,
                            openAttachment = std::move(openAttachment),
                            fileAllowed](const std::string &fileId, int timeoutMs, bool binary) {
        if (!fileAllowed)
            return error(30, "local_file_permission_required");
        if (binary && !openAttachment)
            return error(16, "file_spool_unavailable");
        Result result{};
        auto   err = onAccount(
            session,
            std::clamp(timeoutMs, 1, 15000),
            result,
            [session,
             fileId,
             fileAllowed,
             downloadMetadata,
             spool = binary ? openAttachment : OpenAttachment{}](int left, auto finish) {
                const auto until = base::monotonicMs() + left;
                startCatalogDownload(
                    *session->backend,
                    fileId,
                    left,
                    [session, until] { return base::monotonicMs() < until && session->current(); },
                    [fileAllowed, downloadMetadata](json::Value file) {
                        if (!fileAllowed || !fileAllowed(file))
                            return false;
                        // The file and its sharing channels came from files.info.
                        if (downloadMetadata && !downloadMetadata->root().isObject())
                            return downloadMetadata->parse(json::write(file));
                        return true;
                    },
                    [finish = std::move(finish)](Result response) {
                        finish(std::move(response), {});
                    },
                    spool
                );
            }
        );
        return err.empty() ? std::move(result)
                           : error(err == "timeout" ? 15 : 16, "file_read_unavailable");
    };
    auto result = std::make_shared<Result>();
    model::runInBackground(
        backend.app(),
        [session,
         args = json::write(request),
         result,
         catalog    = std::move(catalog),
         dmChannels = std::move(dmChannels)]() mutable {
            json::Document argsDoc;
            argsDoc.parse(std::move(args));
            *result = execute(
                argsDoc.root(),
                session->team,
                [&](std::string_view method, std::string form, json::Document &doc, int timeoutMs) {
                    return exchange(session, method, std::move(form), doc, timeoutMs);
                },
                dmChannels,
                &catalog
            );
        },
        [session,
         slot,
         result,
         downloadMetadata,
         fileAllowed = std::move(fileAllowed),
         messages    = action == "read" || action == "search" ||
                       ((action == "unreads" || action == "saved list") &&
                        request["include_messages"].boolean()),
         done        = std::move(done)]() mutable {
            (void)slot; // holds the composer through read-back and delivery
            if (!session->current())
                done(session->closed());
            else if (
                !result->code && downloadMetadata &&
                (!fileAllowed || !downloadMetadata->root().isObject() ||
                 !fileAllowed(downloadMetadata->root()))
            )
                done(error(30, "local_file_permission_required"));
            else {
                if (messages)
                    resolveMessageAuthors(*result, session->backend->store());
                done(std::move(*result));
            }
        }
    );
}
} // namespace agent_cli

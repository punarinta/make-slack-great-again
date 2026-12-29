// The Mattermost workspace backend: one team of a Mattermost server (REST
// API v4 + the account's WebSocket), written into the Store. The teams of
// one account on a server share a Session (session.h): one socket, one
// status poll, and the direct messages listed in every team, announced by
// one.
//
// Connect: users/me, the team, its channels with my membership (unread
// counts, read cursor, notify props) and my preferences (favorites, hidden
// DMs); then the team's users, statuses and custom emoji, and the WebSocket.
// Events (posted, edited, deleted, reactions, typing, statuses, channels
// read elsewhere…) arrive over the socket; while it is down a poll every
// 30 s (2 min while the window is hidden) keeps the counts and the open
// conversation fresh, and every
// reconnect resyncs both.
//
// Ids: Mattermost names a post by a random id and gives it a millisecond
// time; the Store's Ts is that time in microseconds plus a small counter
// that keeps two posts of the same millisecond apart, mapped both ways here.
// Threads are collapsed (CRT): the channel lists roots, a thread is loaded
// on its own.
#pragma once

#include "app/mattermost/api.h"
#include "app/mattermost/convert.h"
#include "app/model/backend.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "prim/fn.h"

namespace plat {
class App;
}

namespace mattermost {

class Session;

class Backend final : public model::Backend {
public:
    // `session`: the account's on that server, shared with its other teams
    // (Session::forAccount); null: one of its own.
    Backend(
        model::Store            &store,
        plat::App               &app,
        net::Client             &client,
        Credentials              creds,
        std::shared_ptr<Session> session = nullptr
    );
    ~Backend() override; // cancels everything; no callback runs afterwards

    const Credentials                       &credentials() const { return _creds; }
    // Fired (UI thread) when a later call finds the token dead.
    prim::Fn<void(const std::string &error)> onAuthLost;
    // A URL of this server, which needs this workspace's token.
    bool                                     ownsUrl(std::string_view url) const;
    void                                     addAuthHeader(std::vector<net::Header> &h) const;

    void         connect(Done done) override;
    void         loadHistory(model::ConvRef conv, model::Ts before, Done done) override;
    void         loadThread(model::ConvRef conv, model::Ts root, Done done) override;
    void         setActiveConversation(model::ConvRef conv, model::Ts thread) override;
    Capabilities capabilities() const override;
    Service      service() const override { return Service::Mattermost; }
    // A WebSocket frame, as if the server sent it to the session (every team
    // sharing it hears; tests: the fake server has no socket).
    void         socketFrameForTest(std::string text);
    // One round of the regular status refresh now (tests: not a minute on).
    void         pollStatusesForTest();

    // Collapsed threads: the sidebar's Threads page and entry, read marks
    // and following, all kept by the server per team.
    void loadThreadsView(std::string cursor, ThreadsViewDone done) override;
    void markThreadRead(model::ConvRef conv, model::Ts root, model::Ts ts) override;
    void markAllThreadsRead(prim::Fn<void(bool ok)> done) override;
    bool canMarkThreadUnread(model::ConvRef conv, model::Ts root) const override;
    void markThreadUnread(model::ConvRef conv, model::Ts root, model::Ts ts) override;
    bool threadFollowed(model::ConvRef conv, model::Ts root) const override;
    bool canFollowThread(model::ConvRef conv, model::Ts root) const override;
    void setThreadFollowed(model::ConvRef conv, model::Ts root, bool follow) override;

    void send(model::ConvRef conv, std::string text, model::Ts threadTs, Done done) override;
    void sendWithFiles(
        model::ConvRef           conv,
        std::string              text,
        model::Ts                threadTs,
        std::vector<std::string> files,
        Done                     done
    ) override;
    void sendBlocks(
        model::ConvRef conv,
        std::string    text,
        std::string    blocks,
        model::Ts      threadTs,
        bool           broadcast,
        Done           done
    ) override;
    void edit(model::ConvRef conv, model::Ts ts, std::string text) override;
    void remove(model::ConvRef conv, model::Ts ts) override;
    void react(model::ConvRef conv, model::Ts ts, std::string_view name, bool add) override;
    void markRead(model::ConvRef conv, model::Ts ts) override;
    void markUnread(model::ConvRef conv, model::Ts ts) override;
    void
    pressButton(model::ConvRef conv, model::Ts ts, const std::string &buttonId, Done done) override;
    void setStarred(model::ConvRef conv, bool starred) override;
    void setMuted(model::ConvRef conv, bool muted) override;
    void setNotifyLevel(model::ConvRef conv, model::NotifyLevel level) override;
    void leave(model::ConvRef conv) override;
    void openDm(model::UserRef user, prim::Fn<void(model::ConvRef)> done) override;
    void openDmGroup(
        const std::vector<model::UserRef> &users, prim::Fn<void(model::ConvRef)> done
    ) override;
    void        setPinned(model::ConvRef conv, model::Ts ts, bool pinned) override;
    void        deleteFile(model::ConvRef conv, model::Ts ts, const std::string &fileId) override;
    void        downloadFile(const std::string &url, std::string toPath, Done done) override;
    void        joinChannel(model::ConvRef conv, ConvDone done) override;
    void        createChannel(std::string name, bool isPrivate, ConvDone done) override;
    About       about(model::ConvRef conv) const override;
    std::string aboutText(std::string_view raw, bool toEdit) const override;
    void        refreshAbout(model::ConvRef conv) override;
    void        setAbout(
        model::ConvRef             conv,
        std::optional<std::string> topic,
        std::optional<std::string> purpose,
        Done                       done
    ) override;
    void loadChannelDirectory() override;
    void userTyping(model::ConvRef conv, model::Ts threadTs) override;
    void setPresence(bool away, Done done) override;
    void setStatus(std::string emoji, std::string text, int64_t expiry, Done done) override;
    void loadMembers(model::ConvRef conv, MembersDone done) override;
    void search(
        std::string                            query,
        prim::Fn<void(std::vector<SearchHit>)> done,
        model::ConvRef                         onlyIn = model::kNoConv
    ) override;
    void         loadMessage(model::ConvRef conv, model::Ts ts, MessageDone done) override;
    // <server>/<team>/pl/<post id>, as Mattermost's own apps open it.
    std::string  messageLink(model::ConvRef conv, model::Ts ts, model::Ts thread) const override;
    // This server's and team's links: …/pl/<post id>, …/channels/<name>,
    // and the Slack-shaped …/archives/<channel id>/p<ts> msga used to copy.
    bool         resolveLink(const std::string &url, LinkDone done) override;
    // POST /emoji, where the server allows custom emoji (EnableCustomEmoji).
    EmojiUpload  emojiUpload() const override;
    void         addEmoji(std::string name, std::string path, Done done) override;
    void         resolveUser(model::UserRef u) override;
    void         requestPresence(model::UserRef u) override;
    // Hidden: the poll that stands in for a dropped socket slows down.
    void         setWindowVisible(bool visible) override;
    // My own status (users/me/status): the footer's dot and presence toggle.
    SelfPresence selfPresence() const override;
    void         noteUserActivity() override;
    // The server's slash commands (commands/autocomplete), run by the
    // server (commands/execute); its answers only to me show in the chat.
    std::vector<Command> commands(model::ConvRef conv) override;
    uint64_t             commandsRevision(model::ConvRef conv) override;
    LocalResult          runLocalCommand(
        model::ConvRef     conv,
        model::Ts          thread,
        const std::string &name,
        const std::string &args,
        FormDone           formDone = nullptr
    ) override;
    // A command's dialog (runLocalCommand's open_dialog wait): its answers,
    // POST actions/dialogs/submit (no next-form step: dialogs are one page).
    void submitForm(
        const model::Form             &form,
        std::vector<model::FormAnswer> answers,
        prim::Fn<void(FormResult)>     done
    ) override;
    // Only sent when the dialog asked to hear about a cancel
    // (notify_on_cancel): actions/dialogs/submit with cancelled: true.
    void closeForm(const model::Form &form) override;

    // The conversation open when the workspace was last shown (kNoConv:
    // none, or not listed yet): kept across restarts in
    // <cacheDir>/mattermost/<team>.last.
    model::ConvRef lastConversation() const;

    // Opens this team's disk cache (app/cache/workspace_cache.h: the
    // accounts controller does at activation) and fills the empty Store
    // from it at once: channels, users, emoji. Messages are not kept.
    // Before connect(), whose answers then merge in; a user or emoji list
    // under a day old stands in (no /users, no /emoji at that boot). True
    // if a snapshot was there.
    bool openCache(std::string dir);
    // Writes what is pending (keep) or drops it, and stops writing: before
    // the Store is cleared (switch, sign-out) or the cache wiped.
    void closeCache(bool keep);

    struct Impl; // backend.cpp

private:
    std::unique_ptr<Impl> _impl;
    Credentials           _creds;
    bool                  _visible = true;
};

} // namespace mattermost

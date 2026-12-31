// Slack Web API JSON → the model, table-driven where it
// can be. Pure functions over the Store: references to users are interned
// (Store::internUser), so a message never waits for the roster.
#pragma once

#include "app/model/backend.h"
#include "app/model/store.h"
#include "base/json.h"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace slack::mapjson {

// USLACKBOT (Slackbot) / USLACK (the "Slack" workspace notifier): absent
// from users.list, is_bot=false, no observable presence.
bool                         isSlackSystemUser(std::string_view id);
// A users.list / users.info member. realName / profileName: real_name and
// display_name (enterprise directories fill display_name with a login
// slug); displayName as for full names (the Store re-resolves it); avatar:
// profile.image_72.
model::User                  toUser(const json::Value &u);
// Slack's "Names" preference. A user's display_real_names_override
// (users.prefs.get, client.userBoot "prefs"): 1 full names, -1 display
// names, 0 the workspace's default; kNoPref when absent. The workspace's
// display_real_names (team.prefs.get, userBoot team prefs): 1 full names,
// 0 display names, kNoPref when absent.
constexpr int                kNoPref = 2;
int                          namesOverride(const json::Value &prefs);
int                          namesDefault(const json::Value &prefs);
// What they make together: 1 full names, 0 display names, kNoPref while
// not decided (the override, or for 0 the default, not known).
int                          realNamesFrom(int override, int teamDefault);
// users.prefs.get / client.userBoot "prefs"'s vip_users: the viewer's own
// VIP list, a comma-separated string of user ids. Empty when absent.
std::vector<std::string>     vipUsers(const json::Value &prefs);
// The viewer's muted conversations (the web client's "Mute and hide"):
// users.prefs.get / client.userBoot "prefs"'s muted_channels, a
// comma-separated string of conversation ids (an array is accepted too).
// False when the pref is absent, so an old answer can't clear every mute;
// true with an empty list when Slack says nothing is muted.
//
// Mutes live in all_notifications_prefs now (each channel's "muted"), which
// outranks the older muted_channels; both are read here.
bool                         mutedChannels(const json::Value &prefs, std::vector<std::string> &out);
// Whether the account has all_notifications_prefs: mutes are then written a
// channel at a time with users.prefs.setNotifications.
bool                         channelNotifyPrefs(const json::Value &prefs);
// A conversations.list / client.userBoot / im.list / conversations.info
// channel or IM. Unread falls back to 1 when latest > last_read (Slack often
// reports unread_count 0 for channels).
model::Conversation          toConversation(const json::Value &c, model::Store &store);
// A message from conversations.history / .replies / chat.postMessage /
// search: text, user or bot identity, files, attachments and unfurls,
// reactions, thread fields, edited, subtype. A message_changed event maps
// its nested "message". Messages whose blocks say more than `text` (bot
// sections, headers, context lines, tables) get mrkdwn built from the
// blocks instead of the fallback text.
model::Message               toMessage(const json::Value &m, model::Store &store);
// A files.list file: the file, who shared it and when.
model::SharedFile            toSharedFile(const json::Value &f, model::Store &store);
// bookmarks.list's "bookmarks": the links and workflows (Bookmark::workflow
// set), in Slack's order (rank); the pins marker is left out.
std::vector<model::Bookmark> toBookmarks(const json::Value &list);

// ── Workflows and forms ─────────────────────────────────────────────────────
// "https://slack.com/shortcuts/Ft0…/<hash>" → "Ft0…"; "" for any other link.
std::string workflowTriggerOf(std::string_view link);
// A view (view_opened's, or the next one views.submit answers with): the
// modal as a form. Input blocks are fields; section, header and context
// blocks are Notes; an input this app can't fill in is Unsupported.
// Options keep their JSON (Workflow Builder gives their text as rich_text):
// the answer gives them back as they came.
model::Form toForm(const json::Value &view);
// views.submit's `state`: {"values":{block_id:{action_id:{type, …}}}}, the
// answer of form.fields[i] at answers[i] (missing: empty). Empty fields
// go as null / [] (Slack's own client does the same); Notes and
// Unsupported fields not at all.
std::string formState(const model::Form &form, const std::vector<model::FormAnswer> &answers);
// views.submit's response_action "errors": {block_id: message} → one per
// field ("" = fine).
std::vector<std::string> formErrors(const model::Form &form, const json::Value &errors);

// Block Kit → mrkdwn (rich_text, section, header, context, table). Image
// blocks are not text (see toBlocks). An unknown type falls back per
// unknownBlockMrkdwn, using `*fallback` for the "message's text" leg.
std::string blocksToMrkdwn(const json::Value &blocks, std::string_view *fallback = nullptr);
// The blocks as structure (model::Block) when any is a header, divider,
// image or table — what is drawn as such; else none (the mrkdwn is enough).
// Text blocks become Text blocks of their mrkdwn; actions/inputs are skipped.
std::vector<model::Block> toBlocks(const json::Value &blocks, std::string_view *fallback = nullptr);

// A conversation's live huddle from a "room" object:
// false when it is no huddle (call_family != "huddle").
// A room with neither has_ended nor a date_end is live, even with nobody
// in it; nobody listed means its host (created_by).
struct HuddleRoom {
    bool                        active = false;
    std::string                 link; // huddle_link
    std::vector<model::UserRef> participants;
};
bool toHuddleRoom(const json::Value &room, model::Store &store, HuddleRoom &out);
// The newest huddle_thread message's room in a history page
// (the first page's check), false when there is none or it is no huddle.
bool newestHuddleRoom(const json::Value &messages, model::Store &store, HuddleRoom &out);

// One client.counts entry (channels, mpims and ims alike).
struct Counts {
    std::string id;
    model::Ts   latest = 0, lastRead = 0;
    uint32_t    unread = 0, mentions = 0; // unread: a 1 stands in for has_unreads
};
std::vector<Counts> toCounts(const json::Value &resp);

// stars.list items that are conversations (not starred messages or files).
void starredConversationIds(const json::Value &items, std::vector<std::string> &out);

// users.channelSections.list: the custom ("standard") sections in sidebar
// order (Slack chains them by next_channel_section_id), and the id of each
// of Slack's own sections by type ("channels", "direct_messages"…).
void toSections(
    const json::Value                            &resp,
    std::vector<model::Store::Section>           &out,
    std::unordered_map<std::string, std::string> &system
);

// An app's or bot's picture from an "icons" object: image_72, else 48, else
// 36 ("" for none).
std::string firstIcon(const json::Value &icons);
// Epoch seconds Slack sends as a number or as a string ("1767225600").
int64_t     epochSecs(const json::Value &v);

// One thread of subscriptions.thread.getView (the Threads feed): where it
// is, how far I read it, and its replies (latest_replies and
// unread_replies, deduplicated, oldest first, threadTs set) with each
// reply's parent_user_id == me. False for one to skip: unsubscribed
// (subscribed false, conv and root still set), or in a conversation the
// Store doesn't have.
struct FeedThread {
    model::ConvRef              conv = model::kNoConv;
    model::Ts                   root = 0, lastRead = 0;
    bool                        subscribed = true;
    std::vector<model::Message> replies;
    std::vector<char>           parentIsMe; // per reply
};
bool toFeedThread(const json::Value &t, model::Store &store, FeedThread &out);

// The current_ts that asks getView for the page after this answer: its last
// thread's latest_reply (the feed's order, newest first), whether or not
// toFeedThread skips that thread. Empty at the end of the feed, also when it
// would be `current`, the one this answer was asked with.
std::string nextFeedCursor(const json::Value &answer, std::string_view current);

// One subscription of subscriptions.thread.getTimestamps (the feed where
// getView is refused, issue #118): which thread, its newest message and my
// read cursor; no messages. False for one in a conversation the Store
// doesn't have.
struct ThreadSub {
    model::ConvRef conv = model::kNoConv;
    model::Ts      root = 0, latest = 0, lastRead = 0;
};
bool toThreadSub(const json::Value &t, model::Store &store, ThreadSub &out);

// activity.feed's `types` for a tab of the Activity page.
const char *activityTypes(model::Backend::ActivityFilter filter);
// One activity.feed item: what it is and where its message is — the feed
// carries no text (messages.list brings that). False for a type the page
// doesn't show, or one in a conversation the Store doesn't have.
bool toActivityItem(const json::Value &v, model::Store &store, model::Backend::ActivityItem &out);
// client.counts' activity_v2: the unread items of the types the page shows.
int  activityUnread(const json::Value &resp);

} // namespace slack::mapjson

// The MCP tool table and the read handlers. See tools.h for the shape and
// docs/MCP.md for the surface.
#include "app/mcp/tools.h"

#include "app/mcp/format.h"
#include "app/mcp/gates.h"
#include "app/mcp/slack_api.h"
#include "app/mrkdwn/markdown.h"
#include "app/model/store.h"
#include "app/slack/web_api.h"
#include "base/crypto.h"
#include "base/file.h"
#include "base/str.h"
#include "base/time.h"
#include "plat/plat.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace mcp::tools {

namespace {

// The table. One row per tool, in advertised order; Gates reads `gate`.
// schemaJson adds the optional `workspace` selector the aggregate endpoint
// uses to every schema but list_workspaces', so the literals leave it out.
const Row kTools[] = {
    {
        "conversations_history",
        "Get Conversation History",
        "Get messages from a channel or DM by channel_id, #name, or @username",
        R"J({"type":"object","properties":{"channel_id":{"type":"string","description":"Channel ID (C.../D.../G...) or name starting with # or @ (e.g. #general, @alice)"},"include_activity_messages":{"type":"boolean","description":"Include activity messages such as channel_join or channel_leave (default: false)"},"cursor":{"type":"string","description":"Pagination cursor from the last row of the previous response"},"limit":{"type":"string","description":"Time range (1d, 7d, 1w, 30d, 1m, 90d) or message count (e.g. 50). Must be empty when cursor is provided."},"fields":{"type":"string","description":"Comma-separated message columns to return (e.g. msgID,userUser,text,time) or 'compact' to omit permalink and redundant columns (default: all)"}},"required":["channel_id"]})J",
        "",
    },
    {
        "conversations_replies",
        "Get Thread Replies",
        "Get the replies of a message thread by channel_id and thread_ts",
        R"J({"type":"object","properties":{"channel_id":{"type":"string","description":"Channel ID (C.../D.../G...) or name starting with # or @"},"thread_ts":{"type":"string","description":"Parent message timestamp in format 1234567890.123456"},"include_activity_messages":{"type":"boolean","description":"Include activity messages (default: false)"},"cursor":{"type":"string","description":"Pagination cursor from the last row of the previous response"},"limit":{"type":"string","description":"Time range (1d, 30d, 90d) or message count (e.g. 50). Must be empty when cursor is provided."},"fields":{"type":"string","description":"Comma-separated message columns to return (e.g. msgID,userUser,text,time) or 'compact' to omit permalink and redundant columns (default: all)"}},"required":["channel_id","thread_ts"]})J",
        "",
    },
    {
        "conversations_search_messages",
        "Search Messages",
        "Search Slack messages by query, filters, or a full Slack message URL",
        R"J({"type":"object","properties":{"search_query":{"type":"string","description":"Search query or full Slack message URL"},"filter_in_channel":{"type":"string","description":"Filter to a public/private channel ID or #name"},"filter_in_im_or_mpim":{"type":"string","description":"Filter to a DM/MPIM ID or @username"},"filter_users_with":{"type":"string","description":"Filter threads/DMs with a specific user ID or @username"},"filter_users_from":{"type":"string","description":"Filter messages from a specific user ID or @username"},"filter_date_before":{"type":"string","description":"Filter messages sent before date (YYYY-MM-DD, month, Today, Yesterday)"},"filter_date_after":{"type":"string","description":"Filter messages sent after date"},"filter_date_on":{"type":"string","description":"Filter messages sent on date"},"filter_date_during":{"type":"string","description":"Filter messages sent during period"},"filter_threads_only":{"type":"boolean","description":"Include only thread messages (default: false)"},"cursor":{"type":"string","description":"Pagination cursor from previous search response"},"limit":{"type":"integer","description":"Max results per page (1-100, default: 20)"},"fields":{"type":"string","description":"Comma-separated message columns to return (e.g. msgID,userUser,text,time) or 'compact' to omit permalink and redundant columns (default: all)"}}})J",
        "",
    },
    {
        "conversations_unreads",
        "Get Unread Messages",
        "List channels and DMs with unread messages, sorted by priority",
        R"J({"type":"object","properties":{"include_messages":{"type":"boolean","description":"If true (default), fetch unread messages; if false, return summary only"},"channel_types":{"type":"string","enum":["all","dm","group_dm","partner","internal"],"description":"Channel filter: 'all' (default), 'dm', 'group_dm', 'partner', 'internal'"},"max_channels":{"type":"integer","description":"Max channels to process (1-50, default: 50)"},"max_messages_per_channel":{"type":"integer","description":"Max messages per channel (default: 10)"},"mentions_only":{"type":"boolean","description":"If true, only return channels with @mentions (default: false)"},"include_muted":{"type":"boolean","description":"If true, include muted channels (default: false)"}}})J",
        "",
    },
    {
        "channels_list",
        "List Channels",
        "List channels the workspace exposes, with optional type and text filters",
        R"J({"type":"object","properties":{"channel_types":{"type":"string","description":"Comma-separated channel types: public_channel, private_channel, im, mpim"},"sort":{"type":"string","description":"Optional sort: 'popularity'"},"limit":{"type":"integer","description":"Max channels to return (1-999, default: 100)"},"cursor":{"type":"string","description":"Pagination cursor"},"query":{"type":"string","description":"Optional case-insensitive substring query"},"query_targets":{"type":"string","description":"Comma-separated fields to match query against: name, topic, purpose (default: name)"},"include_purpose":{"type":"boolean","description":"Hydrate each channel's purpose via conversations.info (default: true; set false for instant local directory results without Slack API calls)"}},"required":["channel_types"]})J",
        "",
    },
    {
        "channels_me",
        "List My Channels",
        "List channels the authenticated user is a member of",
        R"J({"type":"object","properties":{"channel_types":{"type":"string","description":"Comma-separated channel types (default: public_channel,private_channel)"},"limit":{"type":"integer","description":"Max channels to return (1-999, default: 100)"},"cursor":{"type":"string","description":"Pagination cursor"},"include_purpose":{"type":"boolean","description":"Hydrate each channel's purpose via conversations.info (default: true; set false for instant local directory results without Slack API calls)"}}})J",
        "",
    },
    {
        "users_search",
        "Search Users",
        "Search users by real name, display name, username, email, or user ID",
        R"J({"type":"object","properties":{"query":{"type":"string","description":"Query matching real name, display name, username, email, or Slack user ID"},"limit":{"type":"integer","description":"Max results to return (1-100, default: 10)"}},"required":["query"]})J",
        "",
    },
    {
        "saved_list",
        "List Saved Items",
        "List items saved for later, optionally hydrated with their messages",
        R"J({"type":"object","properties":{"filter":{"type":"string","enum":["saved","completed","archived"],"description":"Filter: 'saved' (default), 'completed', or 'archived'"},"limit":{"type":"integer","description":"Max items to return (1-50, default: 50)"},"include_messages":{"type":"boolean","description":"Fetch message content for each saved item (default: true)"},"max_messages_per_item":{"type":"integer","description":"Max messages per saved item for thread replies (default: 5)"}}})J",
        "",
    },
    {
        "usergroups_list",
        "List User Groups",
        "List Slack user groups, optionally including members and counts",
        R"J({"type":"object","properties":{"include_users":{"type":"boolean","description":"Include comma-separated user IDs in each group (default: false)"},"include_count":{"type":"boolean","description":"Include user count (default: true)"},"include_disabled":{"type":"boolean","description":"Include disabled/archived groups (default: false)"}}})J",
        "",
    },
    {
        "attachment_get_data",
        "Get Attachment Data",
        "Download a Slack file attachment to a local file or as base64 (max 5 MB)",
        R"J({"type":"object","properties":{"file_id":{"type":"string","description":"Slack file ID (e.g. F0123456789)"},"delivery":{"type":"string","enum":["file","base64"],"description":"How to return the bytes: 'file' (default) writes them to a private file in the user cache and returns its local path; 'base64' returns them inline in data_base64. Files are capped at 5 MB either way."}},"required":["file_id"]})J",
        "attachment",
    },
    {
        "usergroups_me",
        "My User Groups",
        "List the authenticated user's user groups, or join/leave a user group",
        R"J({"type":"object","properties":{"action":{"type":"string","enum":["list","join","leave"],"description":"Action: 'list', 'join', or 'leave'"},"usergroup_id":{"type":"string","description":"User group ID (e.g. S0123456789), required for 'join' and 'leave'"}},"required":["action"]})J",
        "",
    },
    {
        "conversations_add_message",
        "Post Message",
        "Post a message to a channel or DM, optionally as a thread reply",
        R"J({"type":"object","properties":{"channel_id":{"type":"string","description":"Channel ID (C.../D.../G...) or name starting with # or @"},"thread_ts":{"type":"string","description":"Optional thread timestamp (1234567890.123456) to reply in a thread"},"text":{"type":"string","description":"Message text in the format specified by content_type"},"content_type":{"type":"string","enum":["text/markdown","text/plain"],"description":"Content type: 'text/markdown' (default) or 'text/plain'"},"blocks":{"type":"string","description":"Optional raw Slack Block Kit JSON array string"}},"required":["channel_id"]})J",
        "add-message",
    },
    {
        "reactions_add",
        "Add Reaction",
        "Add an emoji reaction to a message",
        R"J({"type":"object","properties":{"channel_id":{"type":"string","description":"Channel ID (C.../D.../G...) or name starting with # or @"},"timestamp":{"type":"string","description":"Timestamp of the target message (1234567890.123456)"},"emoji":{"type":"string","description":"Emoji name without colons (e.g. thumbsup, rocket)"}},"required":["channel_id","timestamp","emoji"]})J",
        "reaction",
    },
    {
        "reactions_remove",
        "Remove Reaction",
        "Remove an emoji reaction from a message",
        R"J({"type":"object","properties":{"channel_id":{"type":"string","description":"Channel ID (C.../D.../G...) or name starting with # or @"},"timestamp":{"type":"string","description":"Timestamp of the target message (1234567890.123456)"},"emoji":{"type":"string","description":"Emoji name without colons (e.g. thumbsup, rocket)"}},"required":["channel_id","timestamp","emoji"]})J",
        "reaction",
    },
    {
        "conversations_mark",
        "Mark Channel Read",
        "Mark a channel as read up to a timestamp (or the latest message)",
        R"J({"type":"object","properties":{"channel_id":{"type":"string","description":"Channel ID (C.../D.../G...) or #name/@username"},"ts":{"type":"string","description":"Timestamp to mark read up to; if omitted, marks latest message as read"}},"required":["channel_id"]})J",
        "mark",
    },
    {
        "conversations_join",
        "Join Channel",
        "Join a public channel as the authenticated user",
        R"J({"type":"object","properties":{"channel_id":{"type":"string","description":"Channel ID (C.../D.../G...) or #name/@username"}},"required":["channel_id"]})J",
        "channel-membership",
    },
    {
        "conversations_leave",
        "Leave Channel",
        "Leave a channel as the authenticated user",
        R"J({"type":"object","properties":{"channel_id":{"type":"string","description":"Channel ID (C.../D.../G...) or #name/@username"}},"required":["channel_id"]})J",
        "channel-membership",
    },
    {
        "saved_update",
        "Update Saved Item",
        "Update a saved item's completion state or due date",
        R"J({"type":"object","properties":{"item_id":{"type":"string","description":"Channel/DM ID where the saved message lives"},"ts":{"type":"string","description":"Message timestamp of the saved item"},"mark":{"type":"string","description":"Set to 'completed' to mark done"},"date_due":{"type":"integer","description":"Unix timestamp for due date/reminder (0 to clear)"}},"required":["item_id","ts"]})J",
        "saved-write",
    },
    {
        "saved_clear_completed",
        "Clear Completed Saved Items",
        "Remove all completed items from Saved for Later",
        R"J({"type":"object","properties":{}})J",
        "saved-write",
    },
    {
        "usergroups_create",
        "Create User Group",
        "Create a Slack user group with an optional handle, description, and channels",
        R"J({"type":"object","properties":{"name":{"type":"string","description":"Display name of the user group"},"handle":{"type":"string","description":"Optional @mention handle without @"},"description":{"type":"string","description":"Optional description"},"channels":{"type":"string","description":"Optional comma-separated default channel IDs"}},"required":["name"]})J",
        "usergroups-write",
    },
    {
        "usergroups_update",
        "Update User Group",
        "Update a Slack user group's name, handle, description, or channels",
        R"J({"type":"object","properties":{"usergroup_id":{"type":"string","description":"User group ID (S...)"},"name":{"type":"string"},"handle":{"type":"string"},"description":{"type":"string"},"channels":{"type":"string"}},"required":["usergroup_id"]})J",
        "usergroups-write",
    },
    {
        "usergroups_users_update",
        "Update User Group Members",
        "Replace the member list of a Slack user group",
        R"J({"type":"object","properties":{"usergroup_id":{"type":"string","description":"User group ID (S...)"},"users":{"type":"string","description":"Comma-separated user IDs replacing the entire member list"}},"required":["usergroup_id","users"]})J",
        "usergroups-write",
    },
    {
        "list_workspaces",
        "List Workspaces",
        "List the signed-in Slack workspaces",
        R"J({"type":"object","properties":{}})J",
        "",
    },
};

constexpr size_t kToolCount = sizeof(kTools) / sizeof(kTools[0]);

// The JSON annotations for a row: read-only tools are readOnly+idempotent;
// the two tools with mixed or unusual actions are handled below.
std::string annotationsFor(const Row &r) {
    const std::string_view name(r.name);
    // usergroups_me is advertised always (gate ""), but its join/leave actions
    // are gated, so it is neither read-only nor idempotent.
    if (name == "usergroups_me")
        return R"({"destructiveHint":false,"idempotentHint":false})";
    // attachment_get_data is gated by the `attachment` gate, but reading a
    // file is still read-only/idempotent.
    if (name == "attachment_get_data")
        return R"({"readOnlyHint":true,"idempotentHint":true})";
    if (r.gate[0] == '\0')
        return R"({"readOnlyHint":true,"idempotentHint":true})";
    const bool  destructive = name == "reactions_remove" || name == "conversations_leave" ||
                              name == "saved_clear_completed" || name == "usergroups_users_update";
    const bool  idempotent  = !(name == "conversations_add_message" || name == "usergroups_create");
    std::string out         = R"({"destructiveHint":)";
    out += destructive ? "true" : "false";
    out += R"(,"idempotentHint":)";
    out += idempotent ? "true" : "false";
    out += '}';
    return out;
}

// ── Small helpers ───────────────────────────────────────────────────────────

std::string paramStr(const json::Value &args, std::string_view key) {
    return std::string(args[key].str());
}

// str::trim's view as an owning string (the handlers compare/store trimmed
// arguments).
std::string trimStr(std::string_view s) {
    return std::string(str::trim(s));
}

int64_t nowSecs() {
    return int64_t(std::time(nullptr));
}

// str::split's parts as owning strings (the CSV header rows).
std::vector<std::string> splitStrings(std::string_view s, char sep) {
    std::vector<std::string> out;
    for (std::string_view p : str::split(s, sep))
        out.emplace_back(p);
    return out;
}

// A CSV document from rows where row 0 is the header. "" when there is no data
// row (an empty slice is "").
std::string csvAll(const std::vector<std::vector<std::string>> &rows) {
    if (rows.size() <= 1)
        return {};
    std::string out;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (i)
            out += '\n';
        out += format::csvRow(rows[i]);
    }
    return out;
}

// The epoch seconds of a Slack timestamp ("1700000000.000100"); 0 on junk.
int64_t tsSeconds(std::string_view ts) {
    const size_t     dot  = ts.find('.');
    std::string_view secs = dot == std::string_view::npos ? ts : ts.substr(0, dot);
    int64_t          n    = 0;
    const auto       r    = std::from_chars(secs.data(), secs.data() + secs.size(), n);
    if (r.ec == std::errc() && r.ptr == secs.data() + secs.size())
        return n;
    return 0;
}

// "YYYY-MM-DDTHH:MM:SSZ" from epoch seconds; "" when unset.
std::string isoUtc(int64_t secs) {
    if (secs <= 0)
        return {};
    const base::CivilTime t = base::utcTime(secs);
    char                  buf[32];
    std::snprintf(
        buf,
        sizeof buf,
        "%04d-%02d-%02dT%02d:%02d:%02dZ",
        t.year,
        t.month,
        t.day,
        t.hour,
        t.minute,
        t.second
    );
    return buf;
}

// "YYYY-MM-DD HH:MM" (UTC) or "" for 0.
std::string humanUtc(int64_t secs) {
    if (secs <= 0)
        return {};
    const base::CivilTime t = base::utcTime(secs);
    char                  buf[32];
    std::snprintf(
        buf, sizeof buf, "%04d-%02d-%02d %02d:%02d", t.year, t.month, t.day, t.hour, t.minute
    );
    return buf;
}

std::string cursorEncode(size_t offset) {
    return crypto::base64("offset:" + std::to_string(offset));
}

// False + *offset unchanged on a bad cursor.
bool cursorDecode(std::string_view raw, size_t *offset) {
    const std::string trimmed = trimStr(raw);
    if (trimmed.empty()) {
        *offset = 0;
        return true;
    }
    std::string decoded;
    if (crypto::base64Decode(trimmed, &decoded)) {
        std::string_view           text    = str::trim(decoded);
        constexpr std::string_view kPrefix = "offset:";
        if (str::startsWith(text, kPrefix))
            text = str::trim(text.substr(kPrefix.size()));
        int64_t    n = 0;
        const auto r = std::from_chars(text.data(), text.data() + text.size(), n);
        if (r.ec == std::errc() && r.ptr == text.data() + text.size() && n >= 0) {
            *offset = size_t(n);
            return true;
        }
    }
    int64_t    n = 0;
    const auto r = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), n);
    if (r.ec == std::errc() && r.ptr == trimmed.data() + trimmed.size() && n >= 0) {
        *offset = size_t(n);
        return true;
    }
    return false;
}

// A channel's display name as the CSV has it: "#name" for a channel,
// "@name" for a DM/group.
std::string channelLabel(const model::Store &store, const model::Conversation &c) {
    std::string name = c.name;
    if (c.kind == model::ConvKind::Dm && name.empty() && c.dmUser != model::kNoUser)
        name = std::string(store.user(c.dmUser).mentionLabel());
    if (name.empty())
        return {};
    if (c.kind == model::ConvKind::Channel || c.kind == model::ConvKind::Private)
        return name.front() == '#' ? name : str::concat({"#", name});
    return name.front() == '@' || name.front() == '#' ? name : str::concat({"@", name});
}

// Resolve a "#name"/"@user"/id to a conversation id via the live Store. A raw
// C/D/G id is returned as-is (uppercase letters and digits only, so a channel
// named "General" is looked up instead of passing as a fake id). "" when
// nothing matches.
std::string resolveChannel(const model::Store *store, std::string_view raw) {
    std::string s = trimStr(raw);
    if (s.empty())
        return {};
    if (s.size() > 1 && (s[0] == 'C' || s[0] == 'D' || s[0] == 'G') &&
        std::all_of(s.begin() + 1, s.end(), [](char c) {
            return std::isupper(static_cast<unsigned char>(c)) ||
                   std::isdigit(static_cast<unsigned char>(c));
        }))
        return s;
    std::string needle = s;
    if (needle.front() == '#' || needle.front() == '@')
        needle = needle.substr(1);
    if (needle.empty())
        return {};
    // A name needs the live directory; a raw id above needed nothing.
    if (!store)
        return {};
    for (size_t i = 0; i < store->conversationCount(); ++i) {
        const model::Conversation &c = store->conversation(model::ConvRef(i));
        if (str::iequals(c.name, needle) || str::iequals(c.id, needle))
            return c.id;
        if (c.kind == model::ConvKind::Dm && c.dmUser != model::kNoUser &&
            str::iequals(store->user(c.dmUser).name, needle))
            return c.id;
    }
    return {};
}

// ── Message rows (conversations_history / replies / search) ────────────────

constexpr const char *kMessageHeader =
    "msgID,userID,userUser,realName,channelID,ThreadTs,text,time,permalink,reactions,botName,"
    "fileCount,attachmentIDs,hasMedia,cursor";

std::string messagePermalink(const model::Store &store, std::string_view channel, std::string ts) {
    std::string base = store.workspaceUrl;
    if (base.empty())
        return {};
    if (base.back() != '/')
        base += '/';
    ts.erase(std::remove(ts.begin(), ts.end(), '.'), ts.end());
    return str::concat({base, "archives/", channel, "/p", ts});
}

// The message body as the CSV has it: the raw mrkdwn plus the flattened
// Block Kit blocks, legacy attachments and email files, then decoded.
std::string
messageText(const json::Value &msg, const model::Store &store, std::string_view teamId) {
    const std::string        raw(str::trim(msg["text"].str()));
    std::vector<std::string> parts;
    if (!raw.empty())
        parts.push_back(raw);

    const std::string blocksText = format::blocksToText(msg["blocks"]);
    if (!str::trim(blocksText).empty() && str::trim(blocksText) != raw)
        parts.push_back(blocksText);

    const std::string attachmentsText = format::attachmentsToText(msg["attachments"]);
    if (!str::trim(attachmentsText).empty())
        parts.push_back(attachmentsText);

    const std::string emailText = format::emailFilesToText(msg["files"]);
    if (!str::trim(emailText).empty())
        parts.push_back(emailText);

    std::string joined;
    for (const std::string &p : parts) {
        if (!joined.empty())
            joined += '\n';
        joined += p;
    }
    return format::decodeText(joined, store, teamId);
}

std::vector<std::string> messageRow(
    const json::Value  &msg,
    const model::Store &store,
    std::string_view    channel,
    std::string_view    teamId,
    std::string_view    cursor
) {
    const std::string ts     = std::string(msg["ts"].str());
    const std::string userId = msg["user"].str().empty() ? std::string(msg["bot_id"].str())
                                                         : std::string(msg["user"].str());
    std::string       userUser, realName;
    if (!userId.empty()) {
        const model::UserRef u = store.findUser(userId);
        if (u != model::kNoUser) {
            userUser = std::string(store.user(u).name);
            realName =
                store.user(u).realName.empty() ? store.user(u).profileName : store.user(u).realName;
        }
    }
    const std::string botName =
        msg["user"].str().empty()
            ? (msg["username"].str().empty() ? std::string(msg["bot_id"].str())
                                             : std::string(msg["username"].str()))
            : std::string();

    std::string reactions;
    for (json::Value r : msg["reactions"]) {
        if (!reactions.empty())
            reactions += '|';
        reactions += std::string(r["name"].str());
        reactions += ':';
        reactions += std::to_string(r["count"].integer());
    }

    std::string attachmentIds;
    int         fileCount = 0;
    for (json::Value f : msg["files"]) {
        ++fileCount;
        const std::string id(f["id"].str());
        if (id.empty())
            continue;
        if (!attachmentIds.empty())
            attachmentIds += ',';
        attachmentIds += id;
    }

    return {
        ts,
        userId,
        userUser,
        realName,
        std::string(channel),
        std::string(msg["thread_ts"].str()),
        messageText(msg, store, teamId),
        isoUtc(tsSeconds(ts)),
        messagePermalink(store, channel, ts),
        reactions,
        botName,
        std::to_string(fileCount),
        attachmentIds,
        fileCount > 0 ? "true" : "false",
        std::string(cursor),
    };
}

constexpr const char *kMessageCols[] = {
    "msgID",
    "userID",
    "userUser",
    "realName",
    "channelID",
    "ThreadTs",
    "text",
    "time",
    "permalink",
    "reactions",
    "botName",
    "fileCount",
    "attachmentIDs",
    "hasMedia",
    "cursor",
};
constexpr size_t kMessageColCount = sizeof(kMessageCols) / sizeof(kMessageCols[0]);
constexpr size_t kCursorColIndex  = kMessageColCount - 1;

// Compact preset: keeps identifiers, handles, thread parent, decoded text,
// time, reactions, bots, attachment IDs, and pagination cursor; drops the
// long per-row permalink plus duplicate realName/channelID/fileCount/hasMedia.
constexpr size_t kCompactMessageCols[] = {0, 1, 2, 5, 6, 7, 9, 10, 12, 14};

// Empty `cols` means emit all 15 columns (kMessageHeader, default).
bool parseMessageFields(const json::Value &arg, std::vector<size_t> *cols, std::string *err) {
    cols->clear();
    if (!arg.exists() || arg.isNull())
        return true;
    if (!arg.isString()) {
        *err = "fields must be a string (comma-separated column names or 'compact')";
        return false;
    }
    const std::string raw = trimStr(arg.str());
    if (raw.empty())
        return true;
    if (str::iequals(raw, "compact")) {
        cols->assign(std::begin(kCompactMessageCols), std::end(kCompactMessageCols));
        return true;
    }
    for (std::string_view part : str::split(raw, ',')) {
        const std::string tok = trimStr(part);
        if (tok.empty())
            continue;
        size_t found = kMessageColCount;
        for (size_t i = 0; i < kMessageColCount; ++i) {
            if (str::iequals(tok, kMessageCols[i])) {
                found = i;
                break;
            }
        }
        if (found == kMessageColCount) {
            *err = str::concat(
                {"invalid field '", tok, "' (expected 'compact' or message column names)"}
            );
            cols->clear();
            return false;
        }
        if (std::find(cols->begin(), cols->end(), found) == cols->end())
            cols->push_back(found);
    }
    if (cols->empty()) {
        *err = "fields must name at least one column or 'compact'";
        return false;
    }
    return true;
}

std::vector<size_t>
effectiveMessageCols(const std::vector<size_t> &cols, bool hasNextCursor) {
    if (cols.empty())
        return {};
    std::vector<size_t> out = cols;
    if (hasNextCursor && std::find(out.begin(), out.end(), kCursorColIndex) == out.end())
        out.push_back(kCursorColIndex);
    return out;
}

std::string messageCsvHeader(const std::vector<size_t> &cols) {
    if (cols.empty())
        return kMessageHeader;
    std::string out;
    for (size_t i = 0; i < cols.size(); ++i) {
        if (i > 0)
            out += ',';
        out += kMessageCols[cols[i]];
    }
    return out;
}

std::vector<std::string>
projectMessageRow(std::vector<std::string> &&full, const std::vector<size_t> &cols) {
    if (cols.empty())
        return std::move(full);
    std::vector<std::string> out;
    out.reserve(cols.size());
    for (size_t idx : cols)
        out.push_back(idx < full.size() ? full[idx] : std::string());
    return out;
}

std::vector<std::string>
emptyMessageRowWithCursor(const std::vector<size_t> &cols, std::string_view nextCursor) {
    const size_t             n = cols.empty() ? kMessageColCount : cols.size();
    std::vector<std::string> out(n);
    if (cols.empty()) {
        out.back() = std::string(nextCursor);
        return out;
    }
    for (size_t i = 0; i < cols.size(); ++i) {
        if (cols[i] == kCursorColIndex)
            out[i] = std::string(nextCursor);
    }
    return out;
}

void setRowCursor(
    std::vector<std::string>  &row,
    const std::vector<size_t> &cols,
    std::string_view           nextCursor
) {
    if (nextCursor.empty())
        return;
    if (cols.empty()) {
        if (!row.empty())
            row.back() = std::string(nextCursor);
        return;
    }
    for (size_t i = 0; i < cols.size() && i < row.size(); ++i) {
        if (cols[i] == kCursorColIndex)
            row[i] = std::string(nextCursor);
    }
}

// The Slack subtypes that are channel activity, not conversation.
bool isActivitySubtype(std::string_view subtype) {
    static const char *kActivity[] = {
        "channel_join",
        "channel_leave",
        "channel_topic",
        "channel_purpose",
        "channel_name",
        "channel_archive",
        "channel_unarchive",
        "group_join",
        "group_leave",
        "group_topic",
        "group_purpose",
        "group_name",
        "group_archive",
        "group_unarchive",
        "pinned_item",
        "unpinned_item",
    };
    for (const char *s : kActivity)
        if (subtype == s)
            return true;
    return false;
}

// ── Handler plumbing ────────────────────────────────────────────────────────

using Done = std::function<void(std::string)>;

// Defined with the write tools; forward-declared for the gated attachment read.
bool channelAllowedFor(const Ctx &ctx, std::string_view group, std::string_view channelId);

void ok(const Done &done, std::string csv) {
    done(successResult(csv));
}
void fail(const Done &done, std::string msg) {
    done(errorResult(msg));
}

// A workspace has an app, client and auth while it is running; a call without
// them cannot reach Slack.
bool writeReady(const Ctx &ctx) {
    return ctx.app && ctx.client && ctx.workspace.auth;
}

constexpr const char *kNoSession = "workspace is not running; this tool needs a live Slack session";

// One Slack API call. With an app (the running server) it goes through
// mcp::slack_api::call, so a 429 is retried; without one (a bare test Ctx) the
// backend call is used directly. Either way the ctx's liveness guard gates the
// reply, and the ctx is copied into the callback so the handler can check it
// again before touching `store`, auth or client.
void apiCall(Ctx &ctx, std::string_view method, std::string form, slack::ApiDone done) {
    if (!ctx.app) {
        slack::apiCall(
            *ctx.client,
            *ctx.workspace.auth,
            method,
            std::move(form),
            [ctx, done = std::move(done)](const json::Document &doc, const std::string &err) {
                if (!ctx.alive())
                    return;
                done(doc, err);
            }
        );
        return;
    }
    slack_api::call(
        *ctx.app,
        *ctx.client,
        *ctx.workspace.auth,
        method,
        std::move(form),
        std::move(done),
        [ctx]() { return ctx.alive(); }
    );
}

// ── channels_list / channels_me (from the live Store) ──────────────────────

enum class CType : uint8_t { Public, Private, Im, Mpim };

bool parseChannelType(std::string_view raw, CType *out) {
    if (raw == "public_channel")
        *out = CType::Public;
    else if (raw == "private_channel")
        *out = CType::Private;
    else if (raw == "im")
        *out = CType::Im;
    else if (raw == "mpim")
        *out = CType::Mpim;
    else
        return false;
    return true;
}

bool typeMatches(CType t, const model::Conversation &c) {
    switch (t) {
    case CType::Im:
        return c.kind == model::ConvKind::Dm;
    case CType::Mpim:
        return c.kind == model::ConvKind::Group;
    case CType::Private:
        return c.kind == model::ConvKind::Private;
    case CType::Public:
        return c.kind == model::ConvKind::Channel;
    }
    return false;
}

// Parses a comma list of channel types; false + *err on an unknown or empty
// entry list.
bool parseChannelTypes(std::string_view raw, std::vector<CType> *out, std::string *err) {
    out->clear();
    for (std::string_view part : str::split(raw, ',')) {
        const std::string trimmed = trimStr(part);
        if (trimmed.empty())
            continue;
        CType t;
        if (!parseChannelType(trimmed, &t)) {
            *err = str::concat(
                {"invalid channel type '",
                 trimmed,
                 "' (expected public_channel, private_channel, im, or mpim)"}
            );
            return false;
        }
        if (std::find(out->begin(), out->end(), t) == out->end())
            out->push_back(t);
    }
    if (out->empty()) {
        *err =
            "channel_types must contain at least one of: public_channel, private_channel, im, mpim";
        return false;
    }
    return true;
}

// A conversation snapshot safe to hold across the async conversations.info
// calls: the Store's vectors may reallocate between loop turns, so the handler
// copies what it needs up front.
struct ConvView {
    std::string id, label, topic;
    uint32_t    memberCount = 0;
};

std::vector<ConvView>
convViews(const model::Store &store, const std::vector<CType> &types, bool membersOnly) {
    std::vector<ConvView> out;
    for (size_t i = 0; i < store.conversationCount(); ++i) {
        const model::Conversation &c = store.conversation(model::ConvRef(i));
        if (membersOnly && !c.member)
            continue;
        if (std::none_of(types.begin(), types.end(), [&](CType t) { return typeMatches(t, c); }))
            continue;
        out.push_back(ConvView{c.id, channelLabel(store, c), c.topic, c.memberCount});
    }
    return out;
}

void sortConvs(std::vector<ConvView> &v, bool popularity) {
    if (popularity)
        std::stable_sort(v.begin(), v.end(), [](const ConvView &a, const ConvView &b) {
            return a.memberCount != b.memberCount ? a.memberCount > b.memberCount : a.id < b.id;
        });
    else
        std::stable_sort(v.begin(), v.end(), [](const ConvView &a, const ConvView &b) {
            return a.id < b.id;
        });
}

// A channel id → purpose, filled by conversations.info.
using PurposeMap = std::map<std::string, std::string>;

// The channel CSV for one page. `end` is the absolute index one past the page
// (for the cursor); `more` says another page follows.
std::string channelPageCsv(
    const std::vector<ConvView> &page, size_t end, bool more, const PurposeMap &purpose
) {
    if (page.empty())
        return {}; // csvAll's rule: a header with no data row is ""
    std::string out = "id,name,topic,purpose,memberCount,cursor";
    for (size_t i = 0; i < page.size(); ++i) {
        const ConvView &c  = page[i];
        const auto      it = purpose.find(c.id);
        out += '\n';
        format::csvRow(
            out,
            {
                c.id,
                c.label,
                c.topic,
                it != purpose.end() ? it->second : std::string(),
                std::to_string(c.memberCount),
                (more && i + 1 == page.size()) ? cursorEncode(end) : std::string(),
            }
        );
    }
    return out;
}

// A page can name up to 999 channels, and a purpose query examines every
// candidate before it filters; one serial conversations.info per row would
// then be hundreds of round trips (and hold the tool call open for minutes).
// Hydrate at most this many: a row past the cap keeps an empty purpose, so it
// simply does not match a purpose query.
constexpr size_t kMaxHydrations = 50;

// Sequential conversations.info for `ids`, filling *purpose, then `done`.
struct ChannelInfo {
    Ctx                         ctx;
    std::vector<std::string>    ids;
    std::shared_ptr<PurposeMap> purpose;
    std::function<void()>       done;
    size_t                      idx = 0;
};

void infoNext(const std::shared_ptr<ChannelInfo> &st) {
    if (!st->ctx.alive())
        return;
    // A DM has no Slack purpose, so conversations.info would be a wasted
    // round-trip; skip it (and an empty id) without a call.
    while (st->idx < st->ids.size() && (st->ids[st->idx].empty() || st->ids[st->idx][0] == 'D'))
        ++st->idx;
    if (st->idx >= st->ids.size() || st->idx >= kMaxHydrations) {
        st->done();
        return;
    }
    const std::string id = st->ids[st->idx];
    std::string       form;
    slack::addParam(form, "channel", id);
    apiCall(
        st->ctx,
        "conversations.info",
        std::move(form),
        [st, id](const json::Document &doc, const std::string &err) {
            if (!st->ctx.alive())
                return;
            if (err.empty()) {
                const std::string purpose(doc.root()["channel"]["purpose"]["value"].str());
                if (!purpose.empty())
                    (*st->purpose)[id] = purpose;
            }
            ++st->idx;
            infoNext(st);
        }
    );
}

// The channels_list/channels_me pipeline: filter, sort, page, and fill the
// fields the Store lacks (purpose) from conversations.info. A purpose query
// target forces hydration before the filter; otherwise only the returned page
// is hydrated. `done` gets the raw CSV (tools wrap it, the resource does not).
void runChannelQuery(
    Ctx                      ctx,
    std::vector<ConvView>    convs,
    std::string              query,
    std::vector<std::string> targets,
    size_t                   offset,
    int                      limit,
    bool                     popularity,
    bool                     includePurpose,
    Done                     done
) {
    const bool        hasQuery = !query.empty();
    const std::string needle   = query; // icontains folds case on both sides
    const bool        purposeTarget =
        hasQuery && std::find(targets.begin(), targets.end(), "purpose") != targets.end();
    const bool hasClient = ctx.client && ctx.workspace.auth;

    auto storeMatch = [&](const ConvView &c) {
        for (const std::string &t : targets) {
            std::string_view hay;
            if (t == "name")
                hay = c.label;
            else if (t == "topic")
                hay = c.topic;
            else
                continue; // purpose is decided after hydration
            if (str::icontains(hay, needle))
                return true;
        }
        return false;
    };
    auto pageOf = [&](std::vector<ConvView> &v) {
        const size_t          start = std::min(offset, v.size());
        const size_t          end   = std::min(start + size_t(limit), v.size());
        std::vector<ConvView> page(
            std::make_move_iterator(v.begin() + start), std::make_move_iterator(v.begin() + end)
        );
        return std::make_pair(std::move(page), end);
    };

    // No live session or purpose hydration disabled: answer straight from the
    // local Store with zero conversations.info calls.
    if (!hasClient || !includePurpose) {
        if (hasQuery) {
            std::vector<ConvView> kept;
            for (ConvView &c : convs)
                if (storeMatch(c))
                    kept.push_back(std::move(c));
            convs = std::move(kept);
        }
        sortConvs(convs, popularity);
        auto [page, end] = pageOf(convs);
        done(channelPageCsv(page, end, end < convs.size(), {}));
        return;
    }

    if (purposeTarget) {
        // Hydrate every candidate, then filter on all targets and page.
        auto pm     = std::make_shared<PurposeMap>();
        auto st     = std::make_shared<ChannelInfo>();
        st->ctx     = ctx;
        st->purpose = pm;
        // infoNext stops at index kMaxHydrations, so later ids would never be read.
        for (size_t i = 0; i < std::min(convs.size(), kMaxHydrations); ++i)
            st->ids.push_back(convs[i].id);
        st->done = [convs = std::move(convs),
                    needle,
                    targets = std::move(targets),
                    offset,
                    limit,
                    popularity,
                    done = std::move(done),
                    pm]() mutable {
            std::vector<ConvView> kept;
            for (ConvView &c : convs) {
                bool hit = false;
                for (const std::string &t : targets) {
                    std::string_view hay;
                    if (t == "name")
                        hay = c.label;
                    else if (t == "topic")
                        hay = c.topic;
                    else if (t == "purpose") {
                        const auto it = pm->find(c.id);
                        if (it != pm->end())
                            hay = it->second;
                    }
                    if (str::icontains(hay, needle)) {
                        hit = true;
                        break;
                    }
                }
                if (hit)
                    kept.push_back(std::move(c));
            }
            sortConvs(kept, popularity);
            const size_t          start = std::min(offset, kept.size());
            const size_t          end   = std::min(start + size_t(limit), kept.size());
            std::vector<ConvView> page(
                std::make_move_iterator(kept.begin() + start),
                std::make_move_iterator(kept.begin() + end)
            );
            done(channelPageCsv(page, end, end < kept.size(), *pm));
        };
        infoNext(st);
        return;
    }

    // No purpose target: filter on Store fields, page, then hydrate the page.
    if (hasQuery) {
        std::vector<ConvView> kept;
        for (ConvView &c : convs)
            if (storeMatch(c))
                kept.push_back(std::move(c));
        convs = std::move(kept);
    }
    sortConvs(convs, popularity);
    auto [page, end] = pageOf(convs);
    const bool more  = end < convs.size();
    auto       pm    = std::make_shared<PurposeMap>();
    auto       st    = std::make_shared<ChannelInfo>();
    st->ctx          = ctx;
    st->purpose      = pm;
    for (size_t i = 0; i < std::min(page.size(), kMaxHydrations); ++i)
        st->ids.push_back(page[i].id);
    st->done = [page = std::move(page), end, more, done = std::move(done), pm]() mutable {
        done(channelPageCsv(page, end, more, *pm));
    };
    infoNext(st);
}

bool parseIncludePurpose(const json::Value &arg, bool *out, std::string *err) {
    if (!arg.exists() || arg.isNull()) {
        *out = true;
        return true;
    }
    if (!arg.isBool()) {
        *err = "include_purpose must be a boolean";
        return false;
    }
    *out = arg.boolean();
    return true;
}

void handleChannelsList(Ctx &ctx, const json::Value &args, Done done) {
    const model::Store *store = ctx.workspace.store;
    if (!store) {
        fail(done, "workspace is not running; channels_list needs the live directory");
        return;
    }
    std::vector<CType> types;
    std::string        err;
    if (!parseChannelTypes(paramStr(args, "channel_types"), &types, &err)) {
        fail(done, err);
        return;
    }
    bool includePurpose = true;
    if (!parseIncludePurpose(args["include_purpose"], &includePurpose, &err)) {
        fail(done, err);
        return;
    }

    const std::string        query = trimStr(paramStr(args, "query"));
    std::vector<std::string> targets;
    if (!query.empty()) {
        const std::string rawTargets =
            paramStr(args, "query_targets").empty() ? "name" : paramStr(args, "query_targets");
        for (std::string_view part : str::split(rawTargets, ',')) {
            const std::string t = trimStr(part);
            if (t.empty())
                continue;
            if (t != "name" && t != "topic" && t != "purpose") {
                fail(
                    done,
                    str::concat(
                        {"invalid query target '", t, "' (expected name, topic, or purpose)"}
                    )
                );
                return;
            }
            targets.push_back(t);
        }
        if (targets.empty())
            targets.push_back("name");
        if (!includePurpose &&
            std::find(targets.begin(), targets.end(), "purpose") != targets.end()) {
            fail(done, "include_purpose cannot be false when query_targets includes 'purpose'");
            return;
        }
    }

    const std::string sort       = trimStr(paramStr(args, "sort"));
    bool              popularity = false;
    if (!sort.empty()) {
        if (str::iequals(sort, "popularity"))
            popularity = true;
        else {
            fail(done, str::concat({"invalid sort '", sort, "' (expected popularity)"}));
            return;
        }
    }

    int limit     = args["limit"].isNumber() ? int(args["limit"].integer()) : 100;
    limit         = std::clamp(limit, 1, 999);
    size_t offset = 0;
    if (!cursorDecode(paramStr(args, "cursor"), &offset)) {
        fail(done, str::concat({"invalid cursor: ", paramStr(args, "cursor")}));
        return;
    }

    runChannelQuery(
        ctx,
        convViews(*store, types, false),
        query,
        std::move(targets),
        offset,
        limit,
        popularity,
        includePurpose,
        [done = std::move(done)](std::string csv) { ok(done, std::move(csv)); }
    );
}

void handleChannelsMe(Ctx &ctx, const json::Value &args, Done done) {
    const model::Store *store = ctx.workspace.store;
    if (!store) {
        fail(done, "workspace is not running; channels_me needs the live directory");
        return;
    }
    std::string raw = paramStr(args, "channel_types");
    if (str::trim(raw).empty())
        raw = "public_channel,private_channel";
    std::vector<CType> types;
    std::string        err;
    if (!parseChannelTypes(raw, &types, &err)) {
        fail(done, err);
        return;
    }
    bool includePurpose = true;
    if (!parseIncludePurpose(args["include_purpose"], &includePurpose, &err)) {
        fail(done, err);
        return;
    }
    int limit     = args["limit"].isNumber() ? int(args["limit"].integer()) : 100;
    limit         = std::clamp(limit, 1, 999);
    size_t offset = 0;
    if (!cursorDecode(paramStr(args, "cursor"), &offset)) {
        fail(done, str::concat({"invalid cursor: ", paramStr(args, "cursor")}));
        return;
    }
    runChannelQuery(
        ctx,
        convViews(*store, types, true),
        "",
        {},
        offset,
        limit,
        false,
        includePurpose,
        [done = std::move(done)](std::string csv) { ok(done, std::move(csv)); }
    );
}

// ── users_search (from the live Store) ─────────────────────────────────────

bool userMatches(const model::User &u, const std::string &needle) {
    for (const std::string *f :
         {&u.id, &u.name, &u.realName, &u.profileName, &u.displayName, &u.email, &u.title})
        if (str::icontains(*f, needle))
            return true;
    return false;
}

int userRank(const model::User &u, const std::string &needle) {
    if (str::iequals(u.id, needle) || str::iequals(u.name, needle) || str::iequals(u.email, needle))
        return 0;
    for (const std::string *f : {&u.realName, &u.profileName, &u.displayName})
        if (str::iequals(std::string_view(*f).substr(0, needle.size()), needle))
            return 1;
    return 2;
}

// The DM channel id for a user, from the Store's DM conversations; "" if none.
std::string dmChannelFor(const model::Store &store, std::string_view userId) {
    for (size_t i = 0; i < store.conversationCount(); ++i) {
        const model::Conversation &c = store.conversation(model::ConvRef(i));
        if (c.kind == model::ConvKind::Dm && c.dmUser != model::kNoUser &&
            store.user(c.dmUser).id == userId)
            return c.id;
    }
    return {};
}

void handleUsersSearch(Ctx &ctx, const json::Value &args, Done done) {
    const model::Store *store = ctx.workspace.store;
    if (!store) {
        fail(done, "workspace is not running; users_search needs the live directory");
        return;
    }
    const std::string query = trimStr(paramStr(args, "query"));
    if (query.empty()) {
        fail(done, "query must not be empty");
        return;
    }
    int limit = args["limit"].isNumber() ? int(args["limit"].integer()) : 10;
    limit     = std::clamp(limit, 1, 100);

    std::string needle = query; // userMatches/userRank fold case themselves
    if (!needle.empty() && needle.front() == '@')
        needle = needle.substr(1);

    // The exact id to keep a deleted user for, with any leading '@' stripped.
    std::string exactId = query;
    if (!exactId.empty() && exactId.front() == '@')
        exactId = exactId.substr(1);

    struct Hit {
        model::UserRef u;
        int            rank;
    };
    std::vector<Hit> hits;
    for (size_t i = 0; i < store->userCount(); ++i) {
        const model::User &u = store->user(model::UserRef(i));
        if (u.id.empty())
            continue;
        if (u.deleted && !str::iequals(u.id, exactId))
            continue;
        if (!userMatches(u, needle))
            continue;
        hits.push_back({model::UserRef(i), userRank(u, needle)});
    }
    std::stable_sort(hits.begin(), hits.end(), [&](const Hit &a, const Hit &b) {
        if (a.rank != b.rank)
            return a.rank < b.rank;
        const model::User &ua = store->user(a.u);
        const model::User &ub = store->user(b.u);
        if (ua.name != ub.name)
            return ua.name < ub.name;
        return ua.id < ub.id;
    });
    if (hits.size() > size_t(limit))
        hits.resize(size_t(limit));

    std::string csv;
    for (const Hit &h : hits) {
        const model::User &u    = store->user(h.u);
        const std::string  real = u.realName.empty() ? u.profileName : u.realName;
        if (csv.empty())
            csv = "UserID,UserName,RealName,DisplayName,Email,Title,DMChannelID";
        csv += '\n';
        format::csvRow(
            csv, {u.id, u.name, real, u.profileName, u.email, u.title, dmChannelFor(*store, u.id)}
        );
    }
    ok(done, std::move(csv));
}

// Every user as users_search's CSV (same columns), sorted by id: the
// slack://<workspace>/users resource body.
std::string usersDirectoryCsv(const model::Store &store) {
    // Each user's DM channel in one pass (the first DM wins, as dmChannelFor).
    std::vector<const std::string *> dm(store.userCount(), nullptr);
    for (size_t i = 0; i < store.conversationCount(); ++i) {
        const model::Conversation &c = store.conversation(model::ConvRef(i));
        if (c.kind == model::ConvKind::Dm && c.dmUser < dm.size() && !dm[c.dmUser])
            dm[c.dmUser] = &c.id;
    }
    std::vector<model::UserRef> refs;
    for (size_t i = 0; i < store.userCount(); ++i)
        if (!store.user(model::UserRef(i)).id.empty())
            refs.push_back(model::UserRef(i));
    if (refs.empty())
        return {}; // csvAll's rule: a header with no data row is ""
    std::sort(refs.begin(), refs.end(), [&](model::UserRef a, model::UserRef b) {
        return store.user(a).id < store.user(b).id;
    });
    std::string out = "UserID,UserName,RealName,DisplayName,Email,Title,DMChannelID";
    for (const model::UserRef r : refs) {
        const model::User &u    = store.user(r);
        const std::string  real = u.realName.empty() ? u.profileName : u.realName;
        out += '\n';
        format::csvRow(
            out,
            {u.id, u.name, real, u.profileName, u.email, u.title, dm[r] ? *dm[r] : std::string()}
        );
    }
    return out;
}

// ── conversations_history / conversations_replies (API) ────────────────────

void handleHistory(Ctx &ctx, const json::Value &args, bool replies, Done done) {
    if (!ctx.client || !ctx.workspace.auth || !ctx.workspace.store) {
        fail(done, "workspace is not running; this tool needs a live Slack session");
        return;
    }
    const std::string rawChannel = paramStr(args, "channel_id");
    if (rawChannel.empty()) {
        fail(done, "channel_id must not be empty");
        return;
    }
    const std::string channel = resolveChannel(ctx.workspace.store, rawChannel);
    if (channel.empty()) {
        fail(done, str::concat({"unknown channel: ", rawChannel}));
        return;
    }
    const std::string cursor   = trimStr(paramStr(args, "cursor"));
    const std::string limitArg = trimStr(paramStr(args, "limit"));
    if (!cursor.empty() && !limitArg.empty()) {
        fail(done, "limit must be empty when cursor is provided");
        return;
    }
    std::vector<size_t> fields;
    std::string         fieldsErr;
    if (!parseMessageFields(args["fields"], &fields, &fieldsErr)) {
        fail(done, fieldsErr);
        return;
    }

    std::string form;
    slack::addParam(form, "channel", channel);
    if (replies) {
        const std::string threadTs = trimStr(paramStr(args, "thread_ts"));
        if (threadTs.empty()) {
            fail(done, "thread_ts must not be empty");
            return;
        }
        slack::addParam(form, "ts", threadTs);
    }
    if (!cursor.empty()) {
        slack::addParam(form, "limit", "100");
        slack::addParam(form, "cursor", cursor);
    } else {
        int64_t           oldest = 0;
        int               count  = 0;
        const std::string expr   = limitArg.empty() ? "1d" : limitArg;
        if (!format::parseLimit(expr, nowSecs(), &oldest, &count)) {
            fail(done, str::concat({"invalid limit '", expr, "' (expected a count or Nd/Nw/Nm)"}));
            return;
        }
        slack::addParam(form, "limit", std::to_string(count));
        if (oldest > 0) {
            slack::addParam(form, "oldest", std::to_string(oldest));
            slack::addParam(form, "latest", std::to_string(nowSecs()));
        }
    }

    const bool includeActivity = args["include_activity_messages"].boolean();
    apiCall(
        ctx,
        replies ? "conversations.replies" : "conversations.history",
        std::move(form),
        [ctx, done, channel, includeActivity, fields = std::move(fields)](
            const json::Document &doc, const std::string &err
        ) {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            const model::Store       &store = *ctx.workspace.store;
            const json::Value         root  = doc.root();
            const std::string         nextCursor(root["response_metadata"]["next_cursor"].str());
            const std::vector<size_t> cols = effectiveMessageCols(fields, !nextCursor.empty());
            // Built in place. The last row is held back until the cursor is
            // known: the cursor is in the `cursor` column and goes through
            // csvRow (quoting) rather than being appended raw.
            std::string              csv;
            std::vector<std::string> pending;
            bool                     havePending = false;
            auto                     flush       = [&] {
                if (csv.empty())
                    csv = messageCsvHeader(cols);
                csv += '\n';
                format::csvRow(csv, pending);
                havePending = false;
            };
            for (json::Value m : root["messages"]) {
                if (isActivitySubtype(m["subtype"].str()) && !includeActivity)
                    continue;
                if (havePending)
                    flush();
                pending = projectMessageRow(
                    messageRow(m, store, channel, ctx.workspace.teamId, ""), cols
                );
                havePending = true;
            }
            if (!nextCursor.empty()) {
                // The cursor must ride the last row even when no message
                // survived (an all-activity page); a row of empty fields
                // carries it, so the agent knows the channel is not finished.
                if (!havePending)
                    pending = emptyMessageRowWithCursor(cols, nextCursor);
                else
                    setRowCursor(pending, cols, nextCursor);
                havePending = true;
            }
            if (havePending)
                flush();
            ok(done, std::move(csv));
        }
    );
}

// ── conversations_search_messages (API) ────────────────────────────────────

// Resolve a user id from an id, @handle or name in the live Store; "" if none.
std::string resolveUser(const model::Store *store, std::string_view raw) {
    std::string s = trimStr(raw);
    if (!s.empty() && (s.front() == '@' || s.front() == '#'))
        s = s.substr(1);
    if (s.empty())
        return {};
    for (size_t i = 0; i < store->userCount(); ++i) {
        const model::User &u = store->user(model::UserRef(i));
        if (str::iequals(u.id, s) || str::iequals(u.name, s))
            return u.id;
    }
    return {};
}

// A Slack message permalink split into its parts; ok=false when it is not one.
struct ParsedUrl {
    std::string channel;
    std::string messageTs;
    std::string threadTs;
    bool        ok = false;
};

ParsedUrl parseSlackUrl(std::string_view raw) {
    ParsedUrl         out;
    const std::string url    = trimStr(raw);
    const size_t      scheme = url.find("://");
    if (scheme == std::string::npos)
        return out;
    const size_t hostStart = scheme + 3;
    const size_t slash     = url.find('/', hostStart);
    if (slash == std::string::npos)
        return out;
    const std::string host = str::asciiLower(url.substr(hostStart, slash - hostStart));
    if (host != "slack.com" && !str::endsWith(host, ".slack.com") && host != "slack-gov.com" &&
        !str::endsWith(host, ".slack-gov.com"))
        return out;
    std::string  path = url.substr(slash);
    std::string  query;
    const size_t q = path.find('?');
    if (q != std::string::npos) {
        query = path.substr(q + 1);
        path  = path.substr(0, q);
    }
    // /archives/<channel>/p<digits>
    constexpr std::string_view kPrefix = "/archives/";
    if (!str::startsWith(path, kPrefix))
        return out;
    std::string_view rest = std::string_view(path).substr(kPrefix.size());
    const size_t     seg  = rest.find('/');
    if (seg == std::string_view::npos)
        return out;
    out.channel = std::string(rest.substr(0, seg));
    rest        = rest.substr(seg + 1);
    if (out.channel.empty() || !str::startsWith(rest, "p"))
        return out;
    rest = rest.substr(1);
    if (rest.size() <= 6 ||
        !std::all_of(rest.begin(), rest.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return out;
    out.messageTs =
        str::concat({rest.substr(0, rest.size() - 6), ".", rest.substr(rest.size() - 6)});
    for (std::string_view pair : str::split(query, '&')) {
        const size_t eq = pair.find('=');
        if (eq == std::string_view::npos)
            continue;
        if (pair.substr(0, eq) == "thread_ts" && eq + 1 < pair.size())
            out.threadTs = std::string(pair.substr(eq + 1));
    }
    out.ok = true;
    return out;
}

// A date filter value Slack search understands: today/yesterday resolved to
// YYYY-MM-DD, anything else passed through.
std::string normalizeDate(std::string_view raw) {
    const std::string lower = str::asciiLower(trimStr(raw));
    if (lower == "today" || lower == "yesterday") {
        const int64_t     days = lower == "yesterday" ? 1 : 0;
        const int64_t     secs = nowSecs() - days * 86400;
        const std::string iso  = isoUtc(secs);
        return iso.substr(0, 10);
    }
    return trimStr(raw);
}

// The page number of a search cursor (base64 "page:N" or a bare integer).
// False when it is neither, so the caller reports a bad cursor instead of
// silently restarting at page 1.
bool searchPage(std::string_view raw, int *page) {
    const std::string trimmed = trimStr(raw);
    if (trimmed.empty()) {
        *page = 1;
        return true;
    }
    std::string decoded;
    if (crypto::base64Decode(trimmed, &decoded)) {
        // Own the trimmed text: trimStr returns by value, so a view bound
        // directly to it would dangle at the semicolon. `text` re-points into
        // `trimmedDecoded`, which lives to the end of this block.
        const std::string trimmedDecoded = trimStr(decoded);
        std::string_view  text           = trimmedDecoded;
        if (str::startsWith(text, "page:"))
            text = text.substr(5);
        int64_t    n = 0;
        const auto r = std::from_chars(text.data(), text.data() + text.size(), n);
        if (r.ec == std::errc() && r.ptr == text.data() + text.size() && n >= 1) {
            *page = int(n);
            return true;
        }
    }
    int64_t    n = 0;
    const auto r = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), n);
    if (r.ec == std::errc() && r.ptr == trimmed.data() + trimmed.size() && n >= 1) {
        *page = int(n);
        return true;
    }
    return false;
}

// Builds the message CSV from a search.matches array.
std::string searchRowsCsv(
    const json::Value         &matches,
    const model::Store        &store,
    std::string_view           fallbackChannel,
    std::string_view           teamId,
    std::string_view           nextCursor,
    const std::vector<size_t> &fields
) {
    // Built in place, the last row held back until the cursor is known (it is
    // in the `cursor` column and goes through csvRow's quoting).
    const std::vector<size_t> cols = effectiveMessageCols(fields, !nextCursor.empty());
    std::string               csv;
    std::vector<std::string>  pending;
    bool                      havePending = false;
    auto                      flush       = [&] {
        if (csv.empty())
            csv = messageCsvHeader(cols);
        csv += '\n';
        format::csvRow(csv, pending);
        havePending = false;
    };
    for (json::Value m : matches) {
        std::string channel(m["channel"]["id"].str());
        if (channel.empty())
            channel = std::string(fallbackChannel);
        if (havePending)
            flush();
        pending     = projectMessageRow(messageRow(m, store, channel, teamId, ""), cols);
        havePending = true;
    }
    if (havePending && !nextCursor.empty())
        setRowCursor(pending, cols, nextCursor);
    if (havePending)
        flush();
    return csv;
}

void searchByQuery(
    Ctx &ctx, const json::Value &args, std::vector<size_t> fields, Done done
) {
    const model::Store *store = ctx.workspace.store;

    std::vector<std::string> parts;
    const std::string        query = trimStr(paramStr(args, "search_query"));
    if (!query.empty())
        parts.push_back(query);

    std::string       fallbackChannel;
    const std::string inChannel = trimStr(paramStr(args, "filter_in_channel"));
    if (!inChannel.empty()) {
        const std::string id = resolveChannel(store, inChannel);
        if (!id.empty()) {
            const model::ConvRef c = store->findConversation(id);
            parts.push_back(
                str::concat({"in:#", c != model::kNoConv ? store->conversation(c).name : id})
            );
            fallbackChannel = id;
        } else {
            parts.push_back(str::concat({"in:", inChannel}));
        }
    }
    const std::string inIm = trimStr(paramStr(args, "filter_in_im_or_mpim"));
    if (!inIm.empty()) {
        const std::string id = resolveChannel(store, inIm);
        if (!id.empty()) {
            const model::ConvRef c = store->findConversation(id);
            const std::string    name =
                c != model::kNoConv ? channelLabel(*store, store->conversation(c)) : std::string();
            if (!name.empty() && name.front() == '@')
                parts.push_back(str::concat({"in:", name}));
            else
                parts.push_back(str::concat({"in:<#", id, ">"}));
            if (fallbackChannel.empty())
                fallbackChannel = id;
        } else {
            parts.push_back(str::concat({"in:", inIm}));
        }
    }
    const std::string rawWith = trimStr(paramStr(args, "filter_users_with"));
    if (!rawWith.empty()) {
        const std::string withUser = resolveUser(store, rawWith);
        if (withUser.empty()) {
            // Silently dropping the filter would return everyone's messages.
            fail(done, str::concat({"unknown user: ", rawWith}));
            return;
        }
        parts.push_back(str::concat({"with:<@", withUser, ">"}));
    }
    const std::string rawFrom = trimStr(paramStr(args, "filter_users_from"));
    if (!rawFrom.empty()) {
        const std::string fromUser = resolveUser(store, rawFrom);
        if (fromUser.empty()) {
            fail(done, str::concat({"unknown user: ", rawFrom}));
            return;
        }
        parts.push_back(str::concat({"from:<@", fromUser, ">"}));
    }

    for (const auto &[key, prefix] :
         {std::pair{"filter_date_before", "before"},
          std::pair{"filter_date_after", "after"},
          std::pair{"filter_date_on", "on"},
          std::pair{"filter_date_during", "during"}}) {
        const std::string raw = trimStr(paramStr(args, key));
        if (!raw.empty())
            parts.push_back(str::concat({prefix, ":", normalizeDate(raw)}));
    }
    if (args["filter_threads_only"].boolean())
        parts.push_back("is:thread");

    std::string joined;
    for (const std::string &p : parts) {
        if (!joined.empty())
            joined += ' ';
        joined += p;
    }
    if (str::trim(joined).empty()) {
        fail(done, "search query must not be empty");
        return;
    }

    int page = 1;
    if (!searchPage(paramStr(args, "cursor"), &page)) {
        fail(done, str::concat({"invalid cursor: ", paramStr(args, "cursor")}));
        return;
    }
    int count = args["limit"].isNumber() ? int(args["limit"].integer()) : 20;
    count     = std::clamp(count, 1, 100);

    std::string form;
    slack::addParam(form, "query", joined);
    slack::addParam(form, "count", std::to_string(count));
    slack::addParam(form, "page", std::to_string(page));
    slack::addParam(form, "sort", "timestamp");
    slack::addParam(form, "sort_dir", "desc");
    apiCall(
        ctx,
        "search.messages",
        std::move(form),
        [ctx, done, fallbackChannel, fields = std::move(fields)](
            const json::Document &doc, const std::string &err
        ) {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            const json::Value payload = doc.root()["messages"];
            const int64_t     pageNo  = payload["pagination"]["page"].integer();
            const int64_t     pageCnt = payload["pagination"]["page_count"].integer();
            std::string       nextCursor;
            if (pageCnt > 0 && pageNo < pageCnt)
                nextCursor = std::to_string(int(pageNo) + 1);
            ok(done,
               searchRowsCsv(
                   payload["matches"],
                   *ctx.workspace.store,
                   fallbackChannel,
                   ctx.workspace.teamId,
                   nextCursor,
                   fields
               ));
        }
    );
}

// A Slack URL: read the one message (or its thread) directly.
void searchByUrl(Ctx &ctx, const ParsedUrl &url, std::vector<size_t> fields, Done done) {
    const std::string channel = url.channel;

    if (!url.threadTs.empty()) {
        std::string form;
        slack::addParam(form, "channel", channel);
        slack::addParam(form, "ts", url.threadTs);
        slack::addParam(form, "limit", "100");
        apiCall(
            ctx,
            "conversations.replies",
            std::move(form),
            [ctx, done, channel, fields = std::move(fields)](
                const json::Document &doc, const std::string &err
            ) {
                if (!ctx.alive())
                    return;
                if (!err.empty()) {
                    fail(done, err);
                    return;
                }
                std::string csv;
                for (json::Value m : doc.root()["messages"]) {
                    if (csv.empty())
                        csv = messageCsvHeader(fields);
                    csv += '\n';
                    format::csvRow(
                        csv,
                        projectMessageRow(
                            messageRow(m, *ctx.workspace.store, channel, ctx.workspace.teamId, ""),
                            fields
                        )
                    );
                }
                ok(done, std::move(csv));
            }
        );
        return;
    }

    std::string form;
    slack::addParam(form, "channel", channel);
    slack::addParam(form, "limit", "1");
    slack::addParam(form, "oldest", url.messageTs);
    slack::addParam(form, "latest", url.messageTs);
    slack::addParam(form, "inclusive", "true");
    apiCall(
        ctx,
        "conversations.history",
        std::move(form),
        [ctx, done, channel, ts = url.messageTs, fields = std::move(fields)](
            const json::Document &doc, const std::string &err
        ) {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            std::string csv;
            auto        addRow = [&](const json::Value &m) {
                if (csv.empty())
                    csv = messageCsvHeader(fields);
                csv += '\n';
                format::csvRow(
                    csv,
                    projectMessageRow(
                        messageRow(m, *ctx.workspace.store, channel, ctx.workspace.teamId, ""),
                        fields
                    )
                );
            };
            bool matched = false;
            for (json::Value m : doc.root()["messages"]) {
                if (std::string(m["ts"].str()) != ts)
                    continue;
                addRow(m);
                matched = true;
            }
            if (!matched) {
                // The window missed it; fall back to the newest message.
                for (json::Value m : doc.root()["messages"])
                    addRow(m);
            }
            ok(done, std::move(csv));
        }
    );
}

void handleSearch(Ctx &ctx, const json::Value &args, Done done) {
    if (!ctx.client || !ctx.workspace.auth || !ctx.workspace.store) {
        fail(done, "workspace is not running; this tool needs a live Slack session");
        return;
    }
    std::vector<size_t> fields;
    std::string         fieldsErr;
    if (!parseMessageFields(args["fields"], &fields, &fieldsErr)) {
        fail(done, fieldsErr);
        return;
    }
    const ParsedUrl url = parseSlackUrl(paramStr(args, "search_query"));
    if (url.ok)
        searchByUrl(ctx, url, std::move(fields), done);
    else
        searchByQuery(ctx, args, std::move(fields), done);
}

// ── conversations_unreads (API + Store) ────────────────────────────────────

struct UnreadCand {
    std::string id, name, kind;
    int         priority     = 3;
    int64_t     mentionCount = 0;
    bool        hasUnreads   = false;
    std::string lastRead, latest;
};

int priorityFor(std::string_view kind) {
    if (kind == "dm")
        return 0;
    if (kind == "group_dm")
        return 1;
    if (kind == "partner")
        return 2;
    return 3;
}

// muted channel ids from users.prefs.get (prefs.all_notifications_prefs is a
// JSON string with a channels map).
std::set<std::string> mutedChannels(const json::Document &doc) {
    std::set<std::string> muted;
    json::Value           prefs = doc.root()["prefs"]["all_notifications_prefs"];
    json::Document        inner;
    json::Value           root;
    if (prefs.isString()) {
        if (inner.parse(std::string(prefs.str()), nullptr))
            root = inner.root();
    } else {
        root = prefs;
    }
    for (json::Value kv : root["channels"])
        if (kv["muted"].boolean())
            muted.insert(std::string(kv.key()));
    return muted;
}

std::vector<UnreadCand> unreadCandidates(
    const model::Store             &store,
    const json::Value              &counts,
    bool                            mentionsOnly,
    const std::vector<std::string> &allowed
) {
    std::vector<UnreadCand> cands;
    auto                    collect = [&](const json::Value &entry, std::string_view hint) {
        if (!entry["has_unreads"].boolean() && entry["mention_count"].integer() == 0)
            return;
        if (mentionsOnly && entry["mention_count"].integer() == 0)
            return;
        const std::string id(entry["id"].str());

        std::string kind;
        if (hint == "dm")
            kind = "dm";
        else if (hint == "group_dm")
            kind = "group_dm";
        const model::ConvRef c = store.findConversation(id);
        if (kind.empty()) {
            if (c != model::kNoConv && store.conversation(c).kind == model::ConvKind::Dm)
                kind = "dm";
            else if (c != model::kNoConv && store.conversation(c).kind == model::ConvKind::Group)
                kind = "group_dm";
            else if (c != model::kNoConv && store.conversation(c).extShared)
                kind = "partner";
            else
                kind = "internal";
        }
        if (!allowed.empty() && std::find(allowed.begin(), allowed.end(), kind) == allowed.end())
            return;

        std::string name =
            c != model::kNoConv ? channelLabel(store, store.conversation(c)) : std::string();
        if (name.empty())
            name = id;
        cands.push_back(
            UnreadCand{
                id,
                name,
                kind,
                priorityFor(kind),
                entry["mention_count"].integer(),
                entry["has_unreads"].boolean(),
                std::string(entry["last_read"].str()),
                std::string(entry["latest"].str()),
            }
        );
    };
    for (json::Value e : counts["ims"])
        collect(e, "dm");
    for (json::Value e : counts["mpims"])
        collect(e, "group_dm");
    for (json::Value e : counts["channels"])
        collect(e, "");
    return cands;
}

// The unread hydration chain: one conversations.history per channel.
struct HydrateState {
    Ctx                     ctx;
    Done                    done;
    std::vector<UnreadCand> cands;
    std::string             csv         = kMessageHeader; // rows appended as each channel arrives
    int                     maxMessages = 10;
    size_t                  idx         = 0;
};

void hydrateNext(const std::shared_ptr<HydrateState> &st) {
    if (!st->ctx.alive())
        return;
    if (st->idx >= st->cands.size()) {
        if (st->csv.size() == std::string_view(kMessageHeader).size())
            st->csv.clear(); // csvAll's rule: a header with no data row is ""
        ok(st->done, std::move(st->csv));
        return;
    }
    const UnreadCand &c    = st->cands[st->idx];
    const std::string chan = c.id;
    std::string       form;
    slack::addParam(form, "channel", chan);
    slack::addParam(form, "limit", std::to_string(st->maxMessages));
    if (!c.lastRead.empty()) {
        slack::addParam(form, "oldest", c.lastRead);
        slack::addParam(form, "inclusive", "false");
    }
    apiCall(
        st->ctx,
        "conversations.history",
        std::move(form),
        [st, chan](const json::Document &doc, const std::string &err) {
            if (!st->ctx.alive())
                return;
            if (err.empty())
                for (json::Value m : doc.root()["messages"]) {
                    st->csv += '\n';
                    format::csvRow(
                        st->csv,
                        messageRow(m, *st->ctx.workspace.store, chan, st->ctx.workspace.teamId, "")
                    );
                }
            ++st->idx;
            hydrateNext(st);
        }
    );
}

void finishUnreads(
    Ctx ctx, Done done, std::vector<UnreadCand> cands, bool includeMessages, int maxMessages
) {
    if (!includeMessages) {
        std::string csv;
        for (const UnreadCand &c : cands) {
            if (csv.empty())
                csv = "channel_id,channel_name,channel_type,mention_count,has_unreads,last_read,"
                      "latest";
            csv += '\n';
            format::csvRow(
                csv,
                {c.id,
                 c.name,
                 c.kind,
                 std::to_string(c.mentionCount),
                 c.hasUnreads ? "true" : "false",
                 c.lastRead,
                 c.latest}
            );
        }
        ok(done, std::move(csv));
        return;
    }
    auto st         = std::make_shared<HydrateState>();
    st->ctx         = std::move(ctx);
    st->done        = std::move(done);
    st->cands       = std::move(cands);
    st->maxMessages = maxMessages;
    hydrateNext(st);
}

void handleUnreads(Ctx &ctx, const json::Value &args, Done done) {
    if (!writeReady(ctx) || !ctx.workspace.store) {
        fail(done, kNoSession);
        return;
    }
    const bool includeMessages =
        !args["include_messages"].exists() || args["include_messages"].boolean();
    const bool mentionsOnly = args["mentions_only"].boolean();
    const bool includeMuted = args["include_muted"].boolean();
    int maxChannels = args["max_channels"].isNumber() ? int(args["max_channels"].integer()) : 50;
    maxChannels     = std::clamp(maxChannels, 1, int(kMaxHydrations));
    int maxMessages = args["max_messages_per_channel"].isNumber()
                          ? int(args["max_messages_per_channel"].integer())
                          : 10;
    maxMessages     = std::clamp(maxMessages, 1, 100);

    const std::string        rawTypes = trimStr(paramStr(args, "channel_types"));
    std::vector<std::string> allowed;
    if (!rawTypes.empty() && !str::iequals(rawTypes, "all")) {
        for (std::string_view part : str::split(rawTypes, ',')) {
            const std::string t = str::asciiLower(trimStr(part));
            if (t.empty())
                continue;
            if (t != "dm" && t != "group_dm" && t != "partner" && t != "internal") {
                fail(
                    done,
                    str::concat(
                        {"invalid channel_types value '",
                         t,
                         "' (expected all, dm, group_dm, partner, or internal)"}
                    )
                );
                return;
            }
            allowed.push_back(t);
        }
    }

    const model::Store *store = ctx.workspace.store;
    slack_api::clientCounts(
        *ctx.app,
        *ctx.client,
        *ctx.workspace.auth,
        [ctx,
         done,
         includeMessages,
         mentionsOnly,
         includeMuted,
         maxChannels,
         maxMessages,
         allowed,
         store](const json::Document &doc, const std::string &err) mutable {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            // The candidates are plain values, so they survive past this
            // callback (the counts document does not).
            std::vector<UnreadCand> cands =
                unreadCandidates(*store, doc.root(), mentionsOnly, allowed);

            auto finish = [ctx, done, includeMessages, maxChannels, maxMessages, cands](
                              const std::set<std::string> &muted
                          ) mutable {
                if (!ctx.alive())
                    return;
                std::vector<UnreadCand> kept;
                for (UnreadCand &c : cands)
                    if (!muted.count(c.id))
                        kept.push_back(std::move(c));
                std::stable_sort(
                    kept.begin(), kept.end(), [](const UnreadCand &a, const UnreadCand &b) {
                        if (a.priority != b.priority)
                            return a.priority < b.priority;
                        if (a.mentionCount != b.mentionCount)
                            return a.mentionCount > b.mentionCount;
                        return a.latest > b.latest;
                    }
                );
                if (kept.size() > size_t(maxChannels))
                    kept.resize(size_t(maxChannels));
                finishUnreads(
                    std::move(ctx), std::move(done), std::move(kept), includeMessages, maxMessages
                );
            };

            if (includeMuted) {
                finish({});
                return;
            }
            slack_api::usersPrefsGet(
                *ctx.app,
                *ctx.client,
                *ctx.workspace.auth,
                [ctx, done, finish](const json::Document &pdoc, const std::string &perr) mutable {
                    if (!ctx.alive())
                        return;
                    // "Could not read mutes" is not "nothing muted": fail
                    // rather than return the muted channels as unread.
                    if (!perr.empty()) {
                        fail(done, perr);
                        return;
                    }
                    finish(mutedChannels(pdoc));
                },
                [ctx]() { return ctx.alive(); }
            );
        },
        [ctx]() { return ctx.alive(); }
    );
}

// ── saved_list (API) ────────────────────────────────────────────────────────

// The saved-item hydration chain: for each item, conversations.history for its
// one message and (when it is a thread) conversations.replies, then the message
// rows appended after the summary. Port of saved.rs's hydrate_saved_item.
struct SavedHydrate {
    Ctx                                              ctx;
    Done                                             done;
    const model::Store                              *store = nullptr;
    std::string                                      teamId;
    std::vector<std::pair<std::string, std::string>> items; // (item_id, ts)
    int                                              maxMessages = 5;
    std::string                                      summary;
    std::string msgCsv; // the message rows, each after a '\n', built as they arrive
    size_t      idx = 0;
};

void savedHydrateNext(const std::shared_ptr<SavedHydrate> &st) {
    if (!st->ctx.alive())
        return;
    if (st->idx >= st->items.size()) {
        if (st->msgCsv.empty()) {
            ok(st->done, st->summary);
            return;
        }
        // The hydrated messages are their own CSV document with the message
        // header, after a blank line following the saved-item summary.
        ok(st->done, str::concat({str::trim(st->summary), "\n\n", kMessageHeader, st->msgCsv}));
        return;
    }
    const std::string itemId = st->items[st->idx].first;
    const std::string ts     = st->items[st->idx].second;
    if (ts.empty()) {
        ++st->idx;
        savedHydrateNext(st);
        return;
    }
    std::string form;
    slack::addParam(form, "channel", itemId);
    slack::addParam(form, "limit", "1");
    slack::addParam(form, "oldest", ts);
    slack::addParam(form, "latest", ts);
    slack::addParam(form, "inclusive", "true");
    apiCall(
        st->ctx,
        "conversations.history",
        std::move(form),
        [st, itemId](const json::Document &doc, const std::string &err) {
            if (!st->ctx.alive())
                return;
            if (err.empty()) {
                json::Value first;
                for (json::Value m : doc.root()["messages"]) {
                    first = m;
                    break;
                }
                if (first.exists()) {
                    const std::string threadTs(first["thread_ts"].str());
                    const bool inThread = !threadTs.empty() || first["reply_count"].integer() > 0;
                    if (inThread && st->maxMessages > 1) {
                        // `first` is a handle into `doc`, which dies when this
                        // callback returns; the replies callback below may run
                        // later, so own a copy of the message it falls back to.
                        auto firstDoc = std::make_shared<json::Document>();
                        firstDoc->parse(json::write(first));
                        std::string rform;
                        slack::addParam(rform, "channel", itemId);
                        slack::addParam(
                            rform,
                            "ts",
                            threadTs.empty() ? std::string(first["ts"].str()) : threadTs
                        );
                        slack::addParam(rform, "limit", std::to_string(st->maxMessages));
                        apiCall(
                            st->ctx,
                            "conversations.replies",
                            std::move(rform),
                            [st,
                             itemId,
                             firstDoc](const json::Document &rdoc, const std::string &rerr) {
                                if (!st->ctx.alive())
                                    return;
                                bool any = false;
                                if (rerr.empty()) {
                                    for (json::Value m : rdoc.root()["messages"]) {
                                        st->msgCsv += '\n';
                                        format::csvRow(
                                            st->msgCsv,
                                            messageRow(m, *st->store, itemId, st->teamId, "")
                                        );
                                        any = true;
                                    }
                                }
                                if (!any) {
                                    st->msgCsv += '\n';
                                    format::csvRow(
                                        st->msgCsv,
                                        messageRow(
                                            firstDoc->root(), *st->store, itemId, st->teamId, ""
                                        )
                                    );
                                }
                                ++st->idx;
                                savedHydrateNext(st);
                            }
                        );
                        return;
                    }
                    st->msgCsv += '\n';
                    format::csvRow(
                        st->msgCsv, messageRow(first, *st->store, itemId, st->teamId, "")
                    );
                }
            }
            ++st->idx;
            savedHydrateNext(st);
        }
    );
}

void handleSavedList(Ctx &ctx, const json::Value &args, Done done) {
    if (!writeReady(ctx) || !ctx.workspace.store) {
        fail(done, kNoSession);
        return;
    }
    std::string filter = trimStr(paramStr(args, "filter"));
    if (filter.empty())
        filter = "saved";
    if (filter != "saved" && filter != "completed" && filter != "archived") {
        fail(
            done,
            str::concat({"invalid filter '", filter, "' (expected saved, completed, or archived)"})
        );
        return;
    }
    int limit = args["limit"].isNumber() ? int(args["limit"].integer()) : 50;
    limit     = std::clamp(limit, 1, int(kMaxHydrations));
    const bool includeMessages =
        !args["include_messages"].exists() || args["include_messages"].boolean();
    int maxMessages =
        args["max_messages_per_item"].isNumber() ? int(args["max_messages_per_item"].integer()) : 5;
    maxMessages = std::clamp(maxMessages, 1, 50);

    const model::Store *store = ctx.workspace.store;
    slack_api::savedList(
        *ctx.app,
        *ctx.client,
        *ctx.workspace.auth,
        filter,
        limit,
        "",
        [ctx, done, store, includeMessages, maxMessages](
            const json::Document &doc, const std::string &err
        ) mutable {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            std::vector<std::vector<std::string>> rows;
            rows.push_back(
                {"ItemID", "ChannelID", "ChannelName", "Ts", "DateCreated", "DateDue", "State"}
            );
            std::vector<std::pair<std::string, std::string>> items;
            for (json::Value item : doc.root()["saved_items"]) {
                const std::string    itemId(item["item_id"].str());
                std::string          channelName = itemId;
                const model::ConvRef c           = store->findConversation(itemId);
                if (c != model::kNoConv)
                    channelName = channelLabel(*store, store->conversation(c));
                rows.push_back({
                    itemId,
                    itemId,
                    channelName,
                    std::string(item["ts"].str()),
                    humanUtc(item["date_created"].integer()),
                    humanUtc(item["date_due"].integer()),
                    std::string(item["state"].str()),
                });
                items.emplace_back(itemId, std::string(item["ts"].str()));
            }
            const std::string summary = csvAll(rows);
            if (!includeMessages || items.empty()) {
                ok(done, summary);
                return;
            }
            auto st         = std::make_shared<SavedHydrate>();
            st->ctx         = std::move(ctx);
            st->done        = std::move(done);
            st->store       = store;
            st->teamId      = st->ctx.workspace.teamId;
            st->items       = std::move(items);
            st->maxMessages = maxMessages;
            st->summary     = summary;
            savedHydrateNext(st);
        },
        [ctx]() { return ctx.alive(); }
    );
}

// ── usergroups_list (API) ───────────────────────────────────────────────────

// Defined with the usergroup write tools, which share them.
std::vector<std::string> usergroupHeader(bool includeUsers);
std::vector<std::string> usergroupRow(const json::Value &g, bool includeUsers);

void handleUsergroupsList(Ctx &ctx, const json::Value &args, Done done) {
    if (!ctx.client || !ctx.workspace.auth) {
        fail(done, "workspace is not running; this tool needs a live Slack session");
        return;
    }
    const bool includeUsers = args["include_users"].boolean();
    const bool includeCount =
        args["include_count"].exists() ? args["include_count"].boolean() : true;
    const bool includeDisabled = args["include_disabled"].boolean();

    std::string form;
    slack::addParam(form, "include_users", includeUsers ? "true" : "false");
    slack::addParam(form, "include_count", includeCount ? "true" : "false");
    slack::addParam(form, "include_disabled", includeDisabled ? "true" : "false");
    apiCall(
        ctx,
        "usergroups.list",
        std::move(form),
        [ctx, done, includeUsers](const json::Document &doc, const std::string &err) {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            std::string csv;
            for (json::Value g : doc.root()["usergroups"]) {
                if (csv.empty())
                    format::csvRow(csv, usergroupHeader(includeUsers));
                csv += '\n';
                format::csvRow(csv, usergroupRow(g, includeUsers));
            }
            ok(done, std::move(csv));
        }
    );
}

// ── attachment_get_data (API, disk or base64, 5 MB cap) ─────────────────────

constexpr int64_t kMaxAttachmentBytes = 5 * 1024 * 1024;
constexpr size_t  kMaxAttachmentName  = 180; // leaves room for .tmp<pid> under NAME_MAX

// How attachment_get_data hands the bytes back: a private file on this machine
// (the default, so a multi-megabyte download never rides a JSON-RPC response)
// or base64 in the reply (for an MCP client that cannot read local files).
enum class Delivery : uint8_t { File, Base64 };

bool parseDelivery(const json::Value &arg, Delivery *out, std::string *err) {
    if (!arg.exists() || arg.isNull()) {
        *out = Delivery::File;
        return true;
    }
    if (!arg.isString()) {
        *err = "delivery must be a string ('file' or 'base64')";
        return false;
    }
    const std::string value = trimStr(arg.str());
    if (value.empty() || value == "file") {
        *out = Delivery::File;
        return true;
    }
    if (value == "base64") {
        *out = Delivery::Base64;
        return true;
    }
    *err = str::concat({"invalid delivery '", value, "' (expected 'file' or 'base64')"});
    return false;
}

bool isWindowsReservedStem(std::string_view stem) {
    const std::string upper = str::asciiUpper(stem);
    if (upper == "CON" || upper == "PRN" || upper == "AUX" || upper == "NUL")
        return true;
    if (upper.size() == 4 &&
        (str::startsWith(upper, "COM") || str::startsWith(upper, "LPT")) &&
        upper[3] >= '1' && upper[3] <= '9')
        return true;
    return false;
}

// Clamps a UTF-8 string to at most `maxBytes` without splitting a multi-byte sequence.
std::string_view utf8Prefix(std::string_view s, size_t maxBytes) {
    if (s.size() <= maxBytes)
        return s;
    size_t n = maxBytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80)
        --n;
    return s.substr(0, n);
}

std::string sanitizeAttachmentName(std::string_view name) {
    std::string base(file::baseName(name));
    for (char &c : base) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x20 || uc == 0x7f || c == ':')
            c = '_';
    }
    while (!base.empty() && (base.back() == ' ' || base.back() == '.'))
        base.pop_back();
    if (base.empty() || base == "." || base == "..")
        return "file";

    const size_t dot  = base.find('.');
    const size_t stemEnd = dot == std::string::npos ? base.size() : dot;
    if (isWindowsReservedStem(std::string_view(base).substr(0, stemEnd)))
        base.insert(base.begin(), '_');

    if (base.size() > kMaxAttachmentName) {
        const size_t lastDot = base.rfind('.');
        if (lastDot != std::string::npos && lastDot > 0 && base.size() - lastDot <= 32) {
            const std::string ext     = base.substr(lastDot);
            const size_t      stemMax = kMaxAttachmentName - ext.size();
            const auto        stem    = utf8Prefix(std::string_view(base).substr(0, lastDot), stemMax);
            base = stem.empty() ? std::string("file") + ext : str::concat({stem, ext});
        } else {
            const auto head = utf8Prefix(base, kMaxAttachmentName);
            base            = head.empty() ? std::string("file") : std::string(head);
        }
    }
    if (base.empty() || base == "." || base == "..")
        return "file";
    return base;
}

std::string attachmentDownloadsRoot(plat::App &app) {
    const std::string cache = app.standardDir(plat::StandardDir::Cache);
    if (cache.empty())
        return {};
    return file::join(cache, "msga/mcp-downloads");
}

bool ensurePrivateDir(std::string_view path) {
#ifdef _WIN32
    return file::makeDirs(path);
#else
    if (file::exists(path))
        return file::isRealDir(path);
    return file::makeDir(path, 0700);
#endif
}

// A fresh path for a downloaded copy of `name` under the user-owned Cache
// directory (<Cache>/msga/mcp-downloads/<random>/<sanitized basename>), with
// private 0700 directories on POSIX. "" when there is no cache directory or
// the private directory cannot be made.
std::string attachmentTempPath(plat::App &app, std::string_view name) {
    const std::string cache = app.standardDir(plat::StandardDir::Cache);
    if (cache.empty())
        return {};
    const std::string msgaDir = file::join(cache, "msga");
    const std::string root    = file::join(msgaDir, "mcp-downloads");
    if (!file::makeDirs(cache) || !ensurePrivateDir(msgaDir) || !ensurePrivateDir(root))
        return {};

    sweepAttachmentDownloads(app);

    const std::string rnd = crypto::randomHex(8);
    if (rnd.empty())
        return {};
    const std::string dir = file::join(root, rnd);
#ifdef _WIN32
    if (file::exists(dir) || !file::makeDirs(dir))
        return {};
#else
    if (!file::makeDir(dir, 0700))
        return {};
#endif
    return file::join(dir, sanitizeAttachmentName(name));
}

// Removes a copy attachmentTempPath made, and the random directory around it.
void removeTempAttachment(const std::string &path) {
    if (path.empty())
        return;
    file::remove(path);
    file::remove(file::dirName(path));
}

// The channel ids a file's metadata says it is shared in: the legacy
// channels/groups/ims arrays, else the shares.public / shares.private maps.
std::vector<std::string> fileChannelIds(const json::Value &file) {
    std::vector<std::string> ids;
    for (const char *key : {"channels", "groups", "ims"})
        for (json::Value ch : file[key]) {
            const std::string id(ch.str());
            if (!id.empty())
                ids.push_back(id);
        }
    if (!ids.empty())
        return ids;
    for (const char *share : {"public", "private"})
        for (json::Value kv : file["shares"][share])
            if (!kv.key().empty())
                ids.emplace_back(kv.key());
    return ids;
}

// Whether a file's channels pass the `attachment` gate. `channelAllowedFor`
// answers per channel, so: a gate that allows an unnamed channel (All, and a
// denylist like "!C3") must let every listed channel pass, while an allowlist
// ("C1,C2") needs the file shared in at least one allowed channel.
bool attachmentChannelsAllowed(const Ctx &ctx, const json::Value &file) {
    const std::vector<std::string> ids = fileChannelIds(file);
    if (channelAllowedFor(ctx, "attachment", ""))
        return std::all_of(ids.begin(), ids.end(), [&](const std::string &id) {
            return channelAllowedFor(ctx, "attachment", id);
        });
    return !ids.empty() && std::any_of(ids.begin(), ids.end(), [&](const std::string &id) {
        return channelAllowedFor(ctx, "attachment", id);
    });
}

// A Slack file URL we may hand the workspace's credentials to: https on Slack's
// own hosts, or plain http on loopback when the workspace session itself points
// at loopback (the fake Slack the tests run against). "" when trusted, else the
// reason to refuse.
std::string untrustedFileUrl(const std::string &url, const slack::Auth &auth) {
    const size_t scheme = url.find("://");
    if (scheme == std::string::npos)
        return "refusing to send Slack credentials to untrusted attachment URL";
    const std::string proto = str::asciiLower(url.substr(0, scheme));
    const size_t      start = scheme + 3;
    size_t            end   = url.find_first_of("/?#", start);
    if (end == std::string::npos)
        end = url.size();
    std::string  host = str::asciiLower(url.substr(start, end - start));
    const size_t port = host.find(':');
    if (port != std::string::npos)
        host = host.substr(0, port);

    const bool slackHost =
        (host == "slack.com" || str::endsWith(host, ".slack.com") || host == "slack-gov.com" ||
         str::endsWith(host, ".slack-gov.com"));
    if (proto == "https" && slackHost)
        return {};

    const bool        loopbackHost = host == "127.0.0.1" || host == "localhost";
    const std::string base         = str::asciiLower(auth.base);
    const bool        loopbackBase =
        str::startsWith(base, "http://127.0.0.1") || str::startsWith(base, "http://localhost");
    if (proto == "http" && loopbackHost && loopbackBase)
        return {};

    return "refusing to send Slack credentials to untrusted attachment URL";
}

void handleAttachment(Ctx &ctx, const json::Value &args, Done done) {
    if (!writeReady(ctx)) {
        fail(done, kNoSession);
        return;
    }
    const std::string fileId = trimStr(paramStr(args, "file_id"));
    if (fileId.empty()) {
        fail(done, "file_id must not be empty");
        return;
    }
    Delivery    delivery;
    std::string deliveryErr;
    if (!parseDelivery(args["delivery"], &delivery, &deliveryErr)) {
        fail(done, deliveryErr);
        return;
    }
    slack_api::filesInfo(
        *ctx.app,
        *ctx.client,
        *ctx.workspace.auth,
        fileId,
        [ctx, done, fileId, delivery](const json::Document &doc, const std::string &err) {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            const json::Value file = doc.root()["file"];
            if (!file.exists()) {
                fail(done, str::concat({"file not found: ", fileId}));
                return;
            }
            // The file id the reply names; the gate message uses it too.
            const std::string fileIdOut =
                file["id"].str().empty() ? fileId : std::string(file["id"].str());
            if (!attachmentChannelsAllowed(ctx, file)) {
                fail(
                    done,
                    str::concat(
                        {"file ",
                         fileIdOut,
                         " is not in an allowed channel for attachment_get_data"}
                    )
                );
                return;
            }
            const int64_t size = file["size"].integer();
            if (size > kMaxAttachmentBytes) {
                fail(
                    done,
                    str::concat(
                        {"file is ",
                         std::to_string(size),
                         " bytes, over the ",
                         std::to_string(kMaxAttachmentBytes),
                         " byte cap"}
                    )
                );
                return;
            }
            std::string url(file["url_private_download"].str());
            if (url.empty())
                url = std::string(file["url_private"].str());
            if (url.empty()) {
                fail(done, str::concat({"file ", fileId, " has no downloadable private URL"}));
                return;
            }
            const std::string refusal = untrustedFileUrl(url, *ctx.workspace.auth);
            if (!refusal.empty()) {
                fail(done, refusal);
                return;
            }
            // Copy the fields the reply needs out of `file` now: `file` is a
            // {document,index} handle into `doc`, and the owning Document dies
            // when this callback returns, while the download's callback runs
            // later and would read freed memory if it captured `file`.
            const std::string fileName(file["name"].str());
            const std::string fileMime(file["mimetype"].str());
            const std::string fileType(file["filetype"].str());
            // Pick the destination before the download, so no bytes are held
            // while the temp directory is made and a failure can still clean
            // up. The RAII guard cleans up the directory even if `alive()`
            // drops the download callback before it invokes `done`.
            struct TempAttachmentGuard {
                std::string path;
                bool        keep = false;
                ~TempAttachmentGuard() {
                    if (!keep && !path.empty())
                        removeTempAttachment(path);
                }
            };
            std::shared_ptr<TempAttachmentGuard> tempGuard;
            std::string                          path;
            if (delivery == Delivery::File) {
                path = attachmentTempPath(*ctx.app, fileName);
                if (path.empty()) {
                    fail(done, "could not create a temporary file for the attachment");
                    return;
                }
                tempGuard       = std::make_shared<TempAttachmentGuard>();
                tempGuard->path = path;
            }
            // ctx is copied above so app/client/auth outlive the download.
            slack_api::downloadFile(
                *ctx.app,
                *ctx.client,
                *ctx.workspace.auth,
                std::move(url),
                [ctx, done, fileIdOut, fileName, fileMime, fileType, delivery, path, tempGuard](
                    std::string body, const std::string &dlErr
                ) {
                    if (!ctx.alive())
                        return;
                    if (!dlErr.empty()) {
                        fail(done, dlErr);
                        return;
                    }
                    // The metadata's size can lie (or be omitted), so cap the
                    // bytes we actually got before returning or writing them.
                    if (int64_t(body.size()) > kMaxAttachmentBytes) {
                        fail(
                            done,
                            str::concat(
                                {"file is ",
                                 std::to_string(body.size()),
                                 " bytes, over the ",
                                 std::to_string(kMaxAttachmentBytes),
                                 " byte cap"}
                            )
                        );
                        return;
                    }
                    const int64_t bytes = int64_t(body.size());
                    if (delivery == Delivery::File) {
                        // 0600: the copy is private to this user. Not durable:
                        // a download can be fetched again.
                        if (!file::writeAtomic(path, body, 0600, false)) {
                            fail(
                                done,
                                str::concat({"could not write attachment to ", path})
                            );
                            return;
                        }
                        tempGuard->keep = true;
                        std::string().swap(body);
                        json::Writer w;
                        w.beginObject()
                            .key("file_id")
                            .value(fileIdOut)
                            .key("name")
                            .value(fileName)
                            .key("mimetype")
                            .value(fileMime)
                            .key("filetype")
                            .value(fileType)
                            .key("size")
                            .value(bytes)
                            .key("path")
                            .value(path);
                        w.endObject();
                        done(successResult(w.take()));
                        return;
                    }
                    // Free each stage as soon as the next is built: a 5 MB body
                    // otherwise lives on beside its base64, the JSON and the envelope.
                    std::string data = crypto::base64(body);
                    std::string().swap(body);
                    json::Writer w;
                    w.beginObject()
                        .key("file_id")
                        .value(fileIdOut)
                        .key("name")
                        .value(fileName)
                        .key("mimetype")
                        .value(fileMime)
                        .key("filetype")
                        .value(fileType)
                        .key("size")
                        .value(bytes)
                        .key("data_base64")
                        .value(data);
                    w.endObject();
                    std::string().swap(data);
                    std::string text   = w.take();
                    std::string result = successResult(text);
                    std::string().swap(text);
                    done(std::move(result));
                },
                kMaxAttachmentBytes,
                [ctx]() { return ctx.alive(); }
            );
        },
        [ctx]() { return ctx.alive(); }
    );
}

// ── Write tools ─────────────────────────────────────────────────────────────

// A gated tool's channel policy: a group that is off, or a channel its
// allow/deny list excludes, is refused. A null gates pointer means no gating is
// configured (tests): every channel is allowed.
bool channelAllowedFor(const Ctx &ctx, std::string_view group, std::string_view channelId) {
    return !ctx.gates || ctx.gates->channelAllowed(group, channelId);
}

// One write call, through the same helper as the reads: a 429 is retried and
// a dead workspace drops the reply. `ctx.app` is required (writeReady checks
// it), since the retry needs an app timer.
void apiWrite(Ctx &ctx, std::string_view method, std::string form, slack::ApiDone done) {
    apiCall(ctx, method, std::move(form), std::move(done));
}

// The signed-in user's id, from the live Store; "" when unknown.
std::string myUserId(const model::Store *store) {
    if (!store || store->me == model::kNoUser)
        return {};
    return store->user(store->me).id;
}

// A Slack user id: "U…" or "W…" of uppercase letters and digits (a
// usergroups members list passes one through unchanged).
bool isUserId(std::string_view value) {
    if (value.size() <= 1)
        return false;
    if (value.front() != 'U' && value.front() != 'W')
        return false;
    for (char c : value.substr(1))
        if (!std::isupper(static_cast<unsigned char>(c)) &&
            !std::isdigit(static_cast<unsigned char>(c)))
            return false;
    return true;
}

// ── Markdown → Slack mrkdwn ────────────────────────────────────────────────

// A line that is an ATX heading ("# Title", 1–6 hashes then a space): the
// heading text, or false.
bool headingText(std::string_view line, std::string_view *out) {
    size_t hashes = 0;
    while (hashes < line.size() && line[hashes] == '#')
        ++hashes;
    if (hashes == 0 || hashes > 6)
        return false;
    const std::string_view rest = line.substr(hashes);
    if (rest.empty() || rest.front() != ' ')
        return false;
    const std::string_view heading = str::trim(rest);
    if (heading.empty())
        return false;
    *out = heading;
    return true;
}

// Agent Markdown → Slack: headings (which mrkdwn has none of) become a bold
// line, outside code fences; mrkdwn::compose, the composer's own converter,
// does the rest. Its blocks are "" unless the text has a list.
mrkdwn::Composed markdownToSlack(std::string_view input) {
    std::string text;
    text.reserve(input.size() + 16);
    bool inFence = false;
    bool first   = true;
    for (std::string_view line : str::split(input, '\n')) {
        if (!first)
            text += '\n';
        first                       = false;
        const std::string_view body = prim::trim(line, " \t");
        std::string_view       heading;
        if (str::startsWith(body, "```"))
            inFence = !inFence;
        else if (!inFence && headingText(body, &heading)) {
            text += str::concat({"*", heading, "*"});
            continue;
        }
        text.append(line);
    }
    return mrkdwn::compose(text);
}

// ── Usergroup rows ──────────────────────────────────────────────────────────

// One user-group row; `users` only when asked.
std::vector<std::string> usergroupRow(const json::Value &g, bool includeUsers) {
    std::vector<std::string> row = {
        std::string(g["id"].str()),
        std::string(g["name"].str()),
        std::string(g["handle"].str()),
        std::string(g["description"].str()),
        std::to_string(g["user_count"].integer()),
        g["is_external"].boolean() ? "true" : "false",
    };
    if (includeUsers) {
        std::string users;
        for (json::Value u : g["users"]) {
            if (!users.empty())
                users += ',';
            users += std::string(u.str());
        }
        row.push_back(users);
    }
    return row;
}

// The user-group CSV header; `users` only when asked.
std::vector<std::string> usergroupHeader(bool includeUsers) {
    std::vector<std::string> header = {
        "id", "name", "handle", "description", "user_count", "is_external"
    };
    if (includeUsers)
        header.push_back("users");
    return header;
}

// The one-group CSV a usergroup write returns.
std::string singleUsergroupCsv(const json::Value &group, bool includeUsers) {
    std::string csv;
    format::csvRow(csv, usergroupHeader(includeUsers));
    csv += '\n';
    format::csvRow(csv, usergroupRow(group, includeUsers));
    return csv;
}

// The one-group CSV for a members write: `sent` is the list just sent, shown
// even when Slack's response omits it.
std::string updatedUsergroupCsv(const json::Value &group, const std::vector<std::string> &sent) {
    std::vector<std::string> row = usergroupRow(group, /*includeUsers=*/true);
    std::string              joined;
    for (const std::string &u : sent) {
        if (!joined.empty())
            joined += ',';
        joined += u;
    }
    if (row.back().empty())
        row.back() = joined;
    if (row[4] == "0")
        row[4] = std::to_string(sent.size());
    std::string csv;
    format::csvRow(
        csv, {"id", "name", "handle", "description", "user_count", "is_external", "users"}
    );
    csv += '\n';
    format::csvRow(csv, row);
    return csv;
}

// usergroups.users.update for `users`, then the one-group CSV (a join/leave or
// a members replace).
void updateUsergroupUsers(
    Ctx &ctx, const std::string &usergroupId, const std::vector<std::string> &users, Done done
) {
    std::string joined;
    for (const std::string &u : users) {
        if (!joined.empty())
            joined += ',';
        joined += u;
    }
    slack_api::usergroupsUsersUpdate(
        *ctx.app,
        *ctx.client,
        *ctx.workspace.auth,
        usergroupId,
        joined,
        [ctx, done, users](const json::Document &doc, const std::string &err) {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            ok(done, updatedUsergroupCsv(doc.root()["usergroup"], users));
        },
        [ctx]() { return ctx.alive(); }
    );
}

// ── conversations_add_message ───────────────────────────────────────────────

void handleAddMessage(Ctx &ctx, const json::Value &args, Done done) {
    if (!writeReady(ctx) || !ctx.workspace.store) {
        fail(done, kNoSession);
        return;
    }
    const std::string rawChannel = paramStr(args, "channel_id");
    if (rawChannel.empty()) {
        fail(done, "channel_id must not be empty");
        return;
    }
    const std::string channel = resolveChannel(ctx.workspace.store, rawChannel);
    if (channel.empty()) {
        fail(done, str::concat({"unknown channel: ", rawChannel}));
        return;
    }
    if (!channelAllowedFor(ctx, "add-message", channel)) {
        fail(
            done,
            str::concat({"channel ", channel, " is not allowed for conversations_add_message"})
        );
        return;
    }

    const std::string rawText   = trimStr(paramStr(args, "text"));
    const std::string rawBlocks = trimStr(paramStr(args, "blocks"));
    if (rawText.empty() && rawBlocks.empty()) {
        fail(done, "at least one of text or blocks must be provided");
        return;
    }
    if (!rawBlocks.empty()) {
        json::Document bdoc;
        if (!bdoc.parse(rawBlocks, nullptr) || !bdoc.root().isArray()) {
            fail(done, "blocks must be a valid JSON array");
            return;
        }
    }
    std::string contentType = trimStr(paramStr(args, "content_type"));
    if (contentType.empty())
        contentType = "text/markdown";
    std::string sentText = rawText;
    std::string blocks   = rawBlocks;
    if (contentType == "text/markdown") {
        mrkdwn::Composed composed = markdownToSlack(rawText);
        sentText                  = std::move(composed.mrkdwn);
        if (blocks.empty())
            blocks = std::move(composed.blocks); // a list: rich_text, as the composer sends it
    } else if (contentType != "text/plain") {
        fail(
            done,
            str::concat(
                {"invalid content_type '", contentType, "' (expected text/markdown or text/plain)"}
            )
        );
        return;
    }
    const std::string threadTs = trimStr(paramStr(args, "thread_ts"));

    std::string form;
    slack::addParam(form, "channel", channel);
    if (!rawText.empty())
        slack::addParam(form, "text", sentText);
    if (!threadTs.empty())
        slack::addParam(form, "thread_ts", threadTs);
    if (!blocks.empty())
        slack::addParam(form, "blocks", blocks);
    slack::addParam(form, "unfurl_links", "false");
    slack::addParam(form, "unfurl_media", "false");

    const std::string myUid = myUserId(ctx.workspace.store);
    apiWrite(
        ctx,
        "chat.postMessage",
        std::move(form),
        [ctx, done, channel, sentText, threadTs, myUid](
            const json::Document &doc, const std::string &err
        ) {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            // Slack answers with the posted message; a sparse response falls
            // back to the fields we sent.
            json::Document fallback;
            json::Value    message = doc.root()["message"];
            if (!message.exists()) {
                json::Writer w;
                w.beginObject()
                    .key("ts")
                    .value(std::string(doc.root()["ts"].str()))
                    .key("channel")
                    .value(std::string(doc.root()["channel"].str()))
                    .key("text")
                    .value(sentText)
                    .key("thread_ts")
                    .value(threadTs)
                    .key("user")
                    .value(myUid)
                    .endObject();
                fallback.parse(w.take(), nullptr);
                message = fallback.root();
            }
            std::vector<std::vector<std::string>> rows;
            rows.push_back(splitStrings(kMessageHeader, ','));
            rows.push_back(
                messageRow(message, *ctx.workspace.store, channel, ctx.workspace.teamId, "")
            );
            ok(done, csvAll(rows));
        }
    );
}

// ── reactions_add / reactions_remove ────────────────────────────────────────

void handleReaction(Ctx &ctx, const json::Value &args, bool adding, Done done) {
    const char *name = adding ? "reactions_add" : "reactions_remove";
    if (!writeReady(ctx)) {
        fail(done, kNoSession);
        return;
    }
    const std::string rawChannel = paramStr(args, "channel_id");
    if (rawChannel.empty()) {
        fail(done, "channel_id must not be empty");
        return;
    }
    const std::string channel = resolveChannel(ctx.workspace.store, rawChannel);
    if (channel.empty()) {
        fail(done, str::concat({"unknown channel: ", rawChannel}));
        return;
    }
    if (!channelAllowedFor(ctx, "reaction", channel)) {
        fail(done, str::concat({"channel ", channel, " is not allowed for ", name}));
        return;
    }
    const std::string timestamp = trimStr(paramStr(args, "timestamp"));
    if (timestamp.empty()) {
        fail(done, "timestamp must not be empty");
        return;
    }
    std::string emoji = trimStr(paramStr(args, "emoji"));
    size_t      b     = 0;
    size_t      e     = emoji.size();
    while (b < e && emoji[b] == ':')
        ++b;
    while (e > b && emoji[e - 1] == ':')
        --e;
    emoji = emoji.substr(b, e - b);
    if (emoji.empty()) {
        fail(done, "emoji must not be empty");
        return;
    }

    std::string form;
    slack::addParam(form, "channel", channel);
    slack::addParam(form, "timestamp", timestamp);
    slack::addParam(form, "name", emoji);
    apiWrite(
        ctx,
        adding ? "reactions.add" : "reactions.remove",
        std::move(form),
        [ctx, done, channel, timestamp, emoji, adding](
            const json::Document &doc, const std::string &err
        ) {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            json::Writer w;
            w.beginObject()
                .key("ok")
                .value(true)
                .key("channel")
                .value(channel)
                .key("timestamp")
                .value(timestamp)
                .key("emoji")
                .value(emoji)
                .key("action")
                .value(adding ? "added" : "removed")
                .endObject();
            ok(done, w.take());
        }
    );
}

// ── conversations_mark ──────────────────────────────────────────────────────

void markChannel(Ctx &ctx, const std::string &channel, const std::string &ts, Done done) {
    std::string form;
    slack::addParam(form, "channel", channel);
    slack::addParam(form, "ts", ts);
    apiWrite(
        ctx,
        "conversations.mark",
        std::move(form),
        [ctx, done, channel, ts](const json::Document &doc, const std::string &err) {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            json::Writer w;
            w.beginObject()
                .key("ok")
                .value(true)
                .key("channel")
                .value(channel)
                .key("ts")
                .value(ts)
                .endObject();
            ok(done, w.take());
        }
    );
}

void handleMark(Ctx &ctx, const json::Value &args, Done done) {
    if (!writeReady(ctx)) {
        fail(done, kNoSession);
        return;
    }
    const std::string rawChannel = paramStr(args, "channel_id");
    if (rawChannel.empty()) {
        fail(done, "channel_id must not be empty");
        return;
    }
    const std::string channel = resolveChannel(ctx.workspace.store, rawChannel);
    if (channel.empty()) {
        fail(done, str::concat({"unknown channel: ", rawChannel}));
        return;
    }
    if (!channelAllowedFor(ctx, "mark", channel)) {
        fail(done, str::concat({"channel ", channel, " is not allowed for conversations_mark"}));
        return;
    }
    const std::string ts = trimStr(paramStr(args, "ts"));
    if (!ts.empty()) {
        markChannel(ctx, channel, ts, std::move(done));
        return;
    }
    // No ts: mark the newest message read, so fetch just that one first.
    std::string form;
    slack::addParam(form, "channel", channel);
    slack::addParam(form, "limit", "1");
    apiWrite(
        ctx,
        "conversations.history",
        std::move(form),
        [ctx, done, channel](const json::Document &doc, const std::string &err) mutable {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            json::Value first;
            for (json::Value m : doc.root()["messages"]) {
                first = m;
                break;
            }
            const std::string latest =
                first.exists() ? std::string(first["ts"].str()) : std::string();
            if (latest.empty()) {
                fail(done, str::concat({"channel ", channel, " has no messages to mark as read"}));
                return;
            }
            markChannel(ctx, channel, latest, std::move(done));
        }
    );
}

// ── conversations_join / conversations_leave ────────────────────────────────

void leaveResult(const Done &done, const std::string &channel, const json::Document &doc) {
    json::Writer w;
    w.beginObject()
        .key("ok")
        .value(true)
        .key("channel")
        .value(channel)
        .key("not_in_channel")
        .value(doc.root()["not_in_channel"].boolean())
        .key("action")
        .value("left")
        .endObject();
    ok(done, w.take());
}

void leavePlain(Ctx &ctx, const std::string &channel, Done done) {
    std::string form;
    slack::addParam(form, "channel", channel);
    apiWrite(
        ctx,
        "conversations.leave",
        std::move(form),
        [ctx, done, channel](const json::Document &doc, const std::string &err) {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            leaveResult(done, channel, doc);
        }
    );
}

void leaveChannel(Ctx &ctx, const std::string &channel, Done done) {
    // Enterprise Grid often rejects the plain endpoint but accepts the
    // webclient-shaped form, so try that shape first and fall back (web.rs).
    const slack::Auth &auth       = *ctx.workspace.auth;
    const bool         enterprise = !auth.orgToken.empty() || !auth.orgBase.empty();
    if (enterprise) {
        std::string form;
        slack::addParam(form, "channel", channel);
        slack::addParam(form, "_x_reason", "channel-leave");
        slack::addParam(form, "_x_mode", "online");
        slack::addParam(form, "_x_sonic", "true");
        slack::addParam(form, "_x_app_name", "client");
        apiWrite(
            ctx,
            "conversations.leave",
            std::move(form),
            [ctx, channel, done](const json::Document &doc, const std::string &err) mutable {
                if (!ctx.alive())
                    return;
                if (err.empty()) {
                    leaveResult(done, channel, doc);
                    return;
                }
                leavePlain(ctx, channel, std::move(done));
            }
        );
        return;
    }
    leavePlain(ctx, channel, std::move(done));
}

void handleChannelMembership(Ctx &ctx, const json::Value &args, bool joining, Done done) {
    const char *name = joining ? "conversations_join" : "conversations_leave";
    if (!writeReady(ctx)) {
        fail(done, kNoSession);
        return;
    }
    const std::string rawChannel = paramStr(args, "channel_id");
    if (rawChannel.empty()) {
        fail(done, "channel_id must not be empty");
        return;
    }
    const std::string channel = resolveChannel(ctx.workspace.store, rawChannel);
    if (channel.empty()) {
        fail(done, str::concat({"unknown channel: ", rawChannel}));
        return;
    }
    if (!channelAllowedFor(ctx, "channel-membership", channel)) {
        fail(done, str::concat({"channel ", channel, " is not allowed for ", name}));
        return;
    }
    if (joining) {
        std::string form;
        slack::addParam(form, "channel", channel);
        apiWrite(
            ctx,
            "conversations.join",
            std::move(form),
            [ctx, done, channel](const json::Document &doc, const std::string &err) {
                if (!ctx.alive())
                    return;
                if (!err.empty()) {
                    fail(done, err);
                    return;
                }
                json::Writer w;
                w.beginObject()
                    .key("ok")
                    .value(true)
                    .key("channel")
                    .value(channel)
                    .key("name")
                    .value(std::string(doc.root()["channel"]["name"].str()))
                    .key("action")
                    .value("joined")
                    .endObject();
                ok(done, w.take());
            }
        );
        return;
    }
    leaveChannel(ctx, channel, std::move(done));
}

// ── usergroups_me ───────────────────────────────────────────────────────────

void handleUsergroupsMe(Ctx &ctx, const json::Value &args, Done done) {
    if (!writeReady(ctx)) {
        fail(done, kNoSession);
        return;
    }
    const std::string rawAction = trimStr(paramStr(args, "action"));
    const std::string action    = str::asciiLower(rawAction);
    if (action == "list") {
        const std::string me = myUserId(ctx.workspace.store);
        if (me.empty()) {
            fail(done, "workspace is not running; usergroups_me needs the signed-in user");
            return;
        }
        std::string form;
        slack::addParam(form, "include_users", "true");
        slack::addParam(form, "include_count", "true");
        slack::addParam(form, "include_disabled", "false");
        apiWrite(
            ctx,
            "usergroups.list",
            std::move(form),
            [ctx, done, me](const json::Document &doc, const std::string &err) {
                if (!ctx.alive())
                    return;
                if (!err.empty()) {
                    fail(done, err);
                    return;
                }
                std::vector<std::vector<std::string>> rows;
                rows.push_back(
                    {"id", "name", "handle", "description", "user_count", "is_external"}
                );
                for (json::Value g : doc.root()["usergroups"]) {
                    bool mine = false;
                    for (json::Value u : g["users"])
                        if (std::string(u.str()) == me) {
                            mine = true;
                            break;
                        }
                    if (mine)
                        rows.push_back(usergroupRow(g, false));
                }
                ok(done, csvAll(rows));
            }
        );
        return;
    }
    if (action == "join" || action == "leave") {
        // The tool is advertised always; only its write actions are gated.
        if (ctx.gates && !ctx.gates->groupEnabled("usergroups-write")) {
            fail(done, "usergroups_me is disabled");
            return;
        }
        const std::string usergroupId = trimStr(paramStr(args, "usergroup_id"));
        if (usergroupId.empty()) {
            fail(done, str::concat({"usergroup_id is required for '", action, "'"}));
            return;
        }
        const std::string me = myUserId(ctx.workspace.store);
        if (me.empty()) {
            fail(done, "workspace is not running; usergroups_me needs the signed-in user");
            return;
        }
        std::string form;
        slack::addParam(form, "usergroup", usergroupId);
        apiWrite(
            ctx,
            "usergroups.users.list",
            std::move(form),
            [ctx, done, usergroupId, me, action](
                const json::Document &doc, const std::string &err
            ) mutable {
                if (!ctx.alive())
                    return;
                if (!err.empty()) {
                    fail(done, err);
                    return;
                }
                std::vector<std::string> users;
                for (json::Value u : doc.root()["users"])
                    users.push_back(std::string(u.str()));
                if (action == "join") {
                    if (std::find(users.begin(), users.end(), me) == users.end())
                        users.push_back(me);
                } else {
                    users.erase(std::remove(users.begin(), users.end(), me), users.end());
                    if (users.empty()) {
                        fail(done, "cannot leave usergroup as the last remaining member");
                        return;
                    }
                }
                updateUsergroupUsers(ctx, usergroupId, users, std::move(done));
            }
        );
        return;
    }
    fail(done, str::concat({"invalid action '", rawAction, "' (expected list, join, or leave)"}));
}

// ── usergroups_create / usergroups_update / usergroups_users_update ─────────

void handleUsergroupsCreate(Ctx &ctx, const json::Value &args, Done done) {
    if (!writeReady(ctx)) {
        fail(done, kNoSession);
        return;
    }
    const std::string name = trimStr(paramStr(args, "name"));
    if (name.empty()) {
        fail(done, "name must not be empty");
        return;
    }
    slack_api::usergroupsCreate(
        *ctx.app,
        *ctx.client,
        *ctx.workspace.auth,
        name,
        trimStr(paramStr(args, "handle")),
        trimStr(paramStr(args, "description")),
        trimStr(paramStr(args, "channels")),
        [ctx, done](const json::Document &doc, const std::string &err) {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            ok(done, singleUsergroupCsv(doc.root()["usergroup"], /*includeUsers=*/true));
        },
        [ctx]() { return ctx.alive(); }
    );
}

void handleUsergroupsUpdate(Ctx &ctx, const json::Value &args, Done done) {
    if (!writeReady(ctx)) {
        fail(done, kNoSession);
        return;
    }
    const std::string usergroupId = trimStr(paramStr(args, "usergroup_id"));
    if (usergroupId.empty()) {
        fail(done, "usergroup_id must not be empty");
        return;
    }
    const std::string name        = trimStr(paramStr(args, "name"));
    const std::string handle      = trimStr(paramStr(args, "handle"));
    const std::string description = trimStr(paramStr(args, "description"));
    const std::string channels    = trimStr(paramStr(args, "channels"));
    if (name.empty() && handle.empty() && description.empty() && channels.empty()) {
        fail(done, "at least one of name, handle, description, or channels must be provided");
        return;
    }
    slack_api::usergroupsUpdate(
        *ctx.app,
        *ctx.client,
        *ctx.workspace.auth,
        usergroupId,
        name,
        handle,
        description,
        channels,
        [ctx, done](const json::Document &doc, const std::string &err) {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            ok(done, singleUsergroupCsv(doc.root()["usergroup"], /*includeUsers=*/true));
        },
        [ctx]() { return ctx.alive(); }
    );
}

void handleUsergroupsUsersUpdate(Ctx &ctx, const json::Value &args, Done done) {
    if (!writeReady(ctx)) {
        fail(done, kNoSession);
        return;
    }
    const std::string usergroupId = trimStr(paramStr(args, "usergroup_id"));
    if (usergroupId.empty()) {
        fail(done, "usergroup_id must not be empty");
        return;
    }
    const std::string        rawUsers = paramStr(args, "users"); // str::split views into this
    std::vector<std::string> users;
    for (std::string_view part : str::split(rawUsers, ',')) {
        const std::string raw = trimStr(part);
        if (raw.empty())
            continue;
        if (raw.front() == '@' || !isUserId(raw)) {
            if (!ctx.workspace.store) {
                fail(done, "workspace is not running; cannot resolve usernames");
                return;
            }
            const std::string id = resolveUser(ctx.workspace.store, raw);
            if (id.empty()) {
                fail(done, str::concat({"unknown user: ", raw}));
                return;
            }
            users.push_back(id);
        } else {
            users.push_back(raw);
        }
    }
    if (users.empty()) {
        fail(done, "users must contain at least one user ID or @username");
        return;
    }
    updateUsergroupUsers(ctx, usergroupId, users, std::move(done));
}

// ── saved_update / saved_clear_completed ────────────────────────────────────

void handleSavedUpdate(Ctx &ctx, const json::Value &args, Done done) {
    if (!writeReady(ctx)) {
        fail(done, kNoSession);
        return;
    }
    const std::string rawItem = paramStr(args, "item_id");
    if (rawItem.empty()) {
        fail(done, "item_id must not be empty");
        return;
    }
    const std::string itemId = resolveChannel(ctx.workspace.store, rawItem);
    if (itemId.empty()) {
        fail(done, str::concat({"unknown channel: ", rawItem}));
        return;
    }
    if (!channelAllowedFor(ctx, "saved-write", itemId)) {
        fail(done, str::concat({"channel ", itemId, " is not allowed for saved_update"}));
        return;
    }
    const std::string ts = trimStr(paramStr(args, "ts"));
    if (ts.empty()) {
        fail(done, "ts must not be empty");
        return;
    }
    const std::string mark = trimStr(paramStr(args, "mark"));
    if (!mark.empty() && mark != "completed") {
        fail(done, str::concat({"invalid mark '", mark, "' (only 'completed' is supported)"}));
        return;
    }
    // Present (even 0, which clears the reminder) is distinct from absent.
    std::optional<int64_t> due;
    if (args["date_due"].isNumber())
        due = args["date_due"].integer();
    if (mark.empty() && !due.has_value()) {
        fail(done, "at least one of mark or date_due must be provided");
        return;
    }
    slack_api::savedUpdate(
        *ctx.app,
        *ctx.client,
        *ctx.workspace.auth,
        itemId,
        ts,
        mark,
        due,
        [ctx, done, itemId, ts](const json::Document &doc, const std::string &err) {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            json::Writer w;
            w.beginObject()
                .key("ok")
                .value(true)
                .key("item_id")
                .value(itemId)
                .key("ts")
                .value(ts)
                .endObject();
            ok(done, w.take());
        },
        [ctx]() { return ctx.alive(); }
    );
}

void handleSavedClearCompleted(Ctx &ctx, Done done) {
    // Slack's saved.clearCompleted cannot be scoped to a channel, so a
    // saved-write allow/deny list must not let it run: it would clear every
    // completed item workspace-wide. A null gates means no gating (tests).
    if (ctx.gates && !ctx.gates->groupUnrestricted("saved-write")) {
        fail(
            done,
            "saved_clear_completed needs the saved-write policy on everywhere (a channel list "
            "cannot scope it)"
        );
        return;
    }
    if (!writeReady(ctx)) {
        fail(done, kNoSession);
        return;
    }
    slack_api::savedClearCompleted(
        *ctx.app,
        *ctx.client,
        *ctx.workspace.auth,
        [ctx, done](const json::Document &doc, const std::string &err) {
            if (!ctx.alive())
                return;
            if (!err.empty()) {
                fail(done, err);
                return;
            }
            json::Writer w;
            w.beginObject()
                .key("ok")
                .value(true)
                .key("action")
                .value("cleared_completed")
                .endObject();
            ok(done, w.take());
        },
        [ctx]() { return ctx.alive(); }
    );
}

// Writes a parsed schema value back out, recursively copying it: used for the
// members around `properties` (type, required, …) and for property schemas
// whose own "description" is handled by compactSchema.
void writeSchemaValue(json::Writer &w, const json::Value &v) {
    switch (v.type()) {
    case json::Type::Object:
        w.beginObject();
        for (json::Value m : v) {
            w.key(m.key());
            writeSchemaValue(w, m);
        }
        w.endObject();
        break;
    case json::Type::Array:
        w.beginArray();
        for (json::Value e : v)
            writeSchemaValue(w, e);
        w.endArray();
        break;
    case json::Type::String:
        w.value(v.str());
        break;
    case json::Type::Bool:
        w.value(v.boolean());
        break;
    case json::Type::Int:
        w.value(v.integer());
        break;
    case json::Type::Double:
        w.value(v.number());
        break;
    default:
        w.null();
        break;
    }
}

// The compact form of one row's schema: the `workspace` selector first, then
// each property by name with its type and other constraints, but without the
// prose `description` members. A property that is itself named "description"
// (usergroups_create) keeps its name and type; only the description annotations
// go. Parsing and rewriting through the writer keeps the result valid JSON
// where dropping keys from the raw literal by hand would be error-prone.
std::string compactSchema(std::string_view schema, std::string_view name, bool includeWorkspace) {
    json::Document doc;
    if (!doc.parse(std::string(schema), nullptr))
        return std::string(schema); // the literals are valid; keep the surface valid
    json::Writer w;
    w.beginObject();
    for (json::Value m : doc.root()) {
        if (m.key() == "properties") {
            w.key("properties").beginObject();
            if (includeWorkspace && name != "list_workspaces")
                w.key("workspace").beginObject().key("type").value("string").endObject();
            for (json::Value p : m) {
                w.key(p.key());
                if (!p.isObject()) {
                    writeSchemaValue(w, p);
                    continue;
                }
                w.beginObject();
                for (json::Value f : p) {
                    if (f.key() == "description")
                        continue; // the only prose a compact schema drops
                    w.key(f.key());
                    writeSchemaValue(w, f);
                }
                w.endObject();
            }
            w.endObject();
            continue;
        }
        if (m.key() == "description")
            continue;
        w.key(m.key());
        writeSchemaValue(w, m);
    }
    w.endObject();
    return w.take();
}

// Cache each row's compact schema once per workspace-inclusion mode: `kTools`
// is static, so `tools/list` in compact mode builds the list with plain string
// appends instead of re-parsing 23 literals on every call.
const std::vector<std::string> &compactSchemasCache(bool includeWorkspace) {
    auto build = [](bool withWs) {
        auto *v = new std::vector<std::string>();
        v->reserve(kToolCount);
        for (const Row &r : kTools)
            v->push_back(compactSchema(r.schema, r.name, withWs));
        return v;
    };
    if (includeWorkspace) {
        static const std::vector<std::string> *withWs = build(true);
        return *withWs;
    }
    static const std::vector<std::string> *withoutWs = build(false);
    return *withoutWs;
}

} // namespace

// ── Public accessors ────────────────────────────────────────────────────────

const Row *table(size_t *count) {
    if (count)
        *count = kToolCount;
    return kTools;
}

const Row *find(std::string_view name) {
    for (const Row &r : kTools)
        if (name == r.name)
            return &r;
    return nullptr;
}

std::vector<std::string> readToolNames() {
    std::vector<std::string> names;
    for (const Row &r : kTools)
        if (r.gate[0] == '\0')
            names.emplace_back(r.name);
    return names;
}

std::string schemaJson(const Gates &gates, bool includeWorkspace) {
    const bool                     compact = gates.compactSchemas;
    const std::vector<std::string> *compactRows =
        compact ? &compactSchemasCache(includeWorkspace) : nullptr;
    std::string out   = R"({"tools":[)";
    bool        first = true;
    for (size_t i = 0; i < kToolCount; ++i) {
        const Row &r = kTools[i];
        // A disabled tool is absent from tools/list as well as refused when
        // called, so the advertised surface is what the server will run.
        if (!gates.toolEnabled(r.name))
            continue;
        if (!first)
            out += ',';
        first = false;
        out += R"({"name":)";
        json::escapeString(out, r.name);
        if (compact) {
            // Names and argument shapes only: a harness that loads every schema
            // up front pairs this with a skill for the prose (docs/skills).
            out += R"(,"inputSchema":)";
            out += (*compactRows)[i];
            out += R"(,"annotations":)";
            out += annotationsFor(r);
            out += '}';
            continue;
        }
        out += R"(,"title":)";
        json::escapeString(out, r.title);
        out += R"(,"description":)";
        json::escapeString(out, r.description);
        out += R"(,"inputSchema":)";
        // Every literal opens its properties with this; workspace goes first
        // when not pinned to /mcp/<workspace>.
        constexpr std::string_view kProps = R"("properties":{)";
        const std::string_view     schema(r.schema);
        const size_t               props = schema.find(kProps);
        if (props == std::string_view::npos || !includeWorkspace) {
            out += r.schema;
        } else {
            const size_t at = props + kProps.size();
            out += schema.substr(0, at);
            if (std::string_view(r.name) != "list_workspaces") {
                out +=
                    R"J("workspace":{"type":"string","description":"Slack workspace id, slug or )J"
                    R"J(name (default: the active workspace)"})J";
                if (at >= schema.size() || schema[at] != '}')
                    out += ',';
            }
            out += schema.substr(at);
        }
        out += R"(,"annotations":)";
        out += annotationsFor(r);
        out += '}';
    }
    out += "]}";
    return out;
}

std::string successResult(std::string_view text) {
    json::Writer w;
    w.beginObject().key("content").beginArray().beginObject().key("type").value("text");
    w.key("text").value(text);
    w.endObject().endArray().endObject();
    return w.take();
}

std::string errorResult(std::string_view msg) {
    json::Writer w;
    w.beginObject().key("content").beginArray().beginObject().key("type").value("text");
    w.key("text").value(msg);
    w.endObject().endArray().key("isError").value(true).endObject();
    return w.take();
}

void sweepAttachmentDownloads(plat::App &app, int64_t maxAgeSecs) {
    if (maxAgeSecs < 0)
        return;
    const std::string root = attachmentDownloadsRoot(app);
    if (root.empty())
        return;
    std::vector<file::DirEntry> entries;
    if (!file::listDir(root, &entries))
        return;
    const int64_t now = base::nowSecs();
    for (const file::DirEntry &e : entries) {
        if (e.name == "." || e.name == "..")
            continue;
        if (e.mtime > 0 && now - e.mtime >= maxAgeSecs)
            file::removeTree(file::join(root, e.name));
    }
}

std::string workspacesCsv(const std::vector<Workspace> &all) {
    std::vector<std::vector<std::string>> rows;
    rows.push_back({"key", "team_id", "slug", "name", "active"});
    for (const Workspace &w : all)
        rows.push_back({w.key, w.teamId, w.slug, w.name, w.active ? "true" : "false"});
    return csvAll(rows);
}

std::string resourcesJson(const std::vector<std::string> &slugs) {
    std::string out   = R"({"resources":[)";
    bool        first = true;
    for (const std::string &slug : slugs) {
        for (const bool channels : {true, false}) {
            if (!first)
                out += ',';
            first = false;
            const std::string uri =
                str::concat({"slack://", slug, channels ? "/channels" : "/users"});
            out += R"({"uri":)";
            json::escapeString(out, uri);
            out += R"(,"name":)";
            json::escapeString(
                out, channels ? "Directory of Slack channels" : "Directory of Slack users"
            );
            out += R"(,"description":)";
            json::escapeString(
                out, channels ? "CSV directory of Slack channels." : "CSV directory of Slack users."
            );
            out += R"(,"mimeType":"text/csv"})";
        }
    }
    out += "]}";
    return out;
}

void resourceRead(
    Ctx &ctx, std::string_view kind, std::function<void(std::string, std::string)> done
) {
    const model::Store *store = ctx.workspace.store;
    if (!store) {
        done({}, "workspace is not running; the directory resource needs the live directory");
        return;
    }
    if (kind == "channels") {
        // Every channel type, uncapped, so the resource is the whole directory
        // (channels_list caps at 999 and requires an explicit type list).
        std::vector<CType> types;
        for (const char *name : {"public_channel", "private_channel", "im", "mpim"}) {
            CType t;
            parseChannelType(name, &t);
            types.push_back(t);
        }
        runChannelQuery(
            ctx,
            convViews(*store, types, false),
            "",
            {},
            0,
            100000,
            false,
            true,
            [done](std::string csv) { done(std::move(csv), {}); }
        );
        return;
    }
    if (kind == "users") {
        done(usersDirectoryCsv(*store), {});
        return;
    }
    done({}, str::concat({"unknown resource kind: ", kind}));
}

void call(Ctx &ctx, std::string_view name, const json::Value &args) {
    Done done = ctx.done;
    if (!done) {
        // The server always installs one; guard against a null for safety.
        return;
    }
    if (name == "conversations_history") {
        handleHistory(ctx, args, false, std::move(done));
    } else if (name == "conversations_replies") {
        handleHistory(ctx, args, true, std::move(done));
    } else if (name == "conversations_search_messages") {
        handleSearch(ctx, args, std::move(done));
    } else if (name == "conversations_unreads") {
        handleUnreads(ctx, args, std::move(done));
    } else if (name == "channels_list") {
        handleChannelsList(ctx, args, std::move(done));
    } else if (name == "channels_me") {
        handleChannelsMe(ctx, args, std::move(done));
    } else if (name == "users_search") {
        handleUsersSearch(ctx, args, std::move(done));
    } else if (name == "saved_list") {
        handleSavedList(ctx, args, std::move(done));
    } else if (name == "usergroups_list") {
        handleUsergroupsList(ctx, args, std::move(done));
    } else if (name == "attachment_get_data") {
        handleAttachment(ctx, args, std::move(done));
    } else if (name == "conversations_add_message") {
        handleAddMessage(ctx, args, std::move(done));
    } else if (name == "reactions_add") {
        handleReaction(ctx, args, true, std::move(done));
    } else if (name == "reactions_remove") {
        handleReaction(ctx, args, false, std::move(done));
    } else if (name == "conversations_mark") {
        handleMark(ctx, args, std::move(done));
    } else if (name == "conversations_join") {
        handleChannelMembership(ctx, args, true, std::move(done));
    } else if (name == "conversations_leave") {
        handleChannelMembership(ctx, args, false, std::move(done));
    } else if (name == "usergroups_me") {
        handleUsergroupsMe(ctx, args, std::move(done));
    } else if (name == "usergroups_create") {
        handleUsergroupsCreate(ctx, args, std::move(done));
    } else if (name == "usergroups_update") {
        handleUsergroupsUpdate(ctx, args, std::move(done));
    } else if (name == "usergroups_users_update") {
        handleUsergroupsUsersUpdate(ctx, args, std::move(done));
    } else if (name == "saved_update") {
        handleSavedUpdate(ctx, args, std::move(done));
    } else if (name == "saved_clear_completed") {
        handleSavedClearCompleted(ctx, std::move(done));
    } else {
        fail(done, str::concat({"unknown tool: ", name}));
    }
}

} // namespace mcp::tools

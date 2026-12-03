#include "app/agent_cli/catalog.h"

#include "app/model/store.h"
#include "app/mrkdwn/mrkdwn.h"
#include "app/slack/slack_backend.h"
#include "app/slack/web_api.h"
#include "base/crypto.h"
#include "base/str.h"
#include "base/time.h"
#include "base/utf8.h"
#include "net/net.h"
#include "prim/fn.h"

#include <algorithm>
#include <charconv>
#include <tuple>
#include <set>
#include <mutex>
#include <vector>

namespace agent_cli {
namespace {

using V = json::Value;
using W = json::Writer;
using S = std::string_view;
using slack::addParam;

struct Operation {
    S    name, method, fields;
    bool writes = false;
};

constexpr Operation operations[] = {
    {"channels list", "conversations.list", "query cursor limit type"},
    {"channels mine", "users.conversations", "query cursor limit type"},
    {"users search", "users.list", "query cursor limit"},
    {"search", "search.messages", "query cursor limit"},
    {"unreads", "", "cursor limit mentions_only include_muted include_messages"},
    {"saved list", "saved.list", "cursor limit include_messages type"},
    {"groups list", "usergroups.list", "query cursor limit include_users include_disabled"},
    {"groups mine", "usergroups.list", "query cursor limit include_users include_disabled"},
    {"files list", "files.list", "channel cursor limit type"},
    {"files info", "files.info", "file"},
    {"files download", "", "file"},
    {"saved update", "saved.update", "item channel ts mark date_due", true},
    {"saved clear-completed", "saved.clearCompleted", "", true},
    {"groups create", "usergroups.create", "name handle description channels", true},
    {"groups update", "usergroups.update", "group name handle description channels", true},
    {"groups members", "usergroups.users.update", "group users", true},
    {"groups join", "usergroups.users.update", "group", true},
    {"groups leave", "usergroups.users.update", "group", true},
    {"reaction add", "reactions.add", "channel ts emoji", true},
    {"reaction remove", "reactions.remove", "channel ts emoji", true},
    {"channel mark", "conversations.mark", "channel ts", true},
    {"channel join", "conversations.join", "channel", true},
    {"channel leave", "conversations.leave", "channel", true},
};

const Operation *lookup(S action) {
    for (const auto &op : operations)
        if (op.name == action)
            return &op;
    return nullptr;
}

bool containsWord(S words, S word) {
    if (word.empty() || word.find(' ') != S::npos)
        return false;
    for (S s : str::split(words, ' '))
        if (s == word)
            return true;
    return false;
}

bool validId(S s, S prefixes) {
    return s.size() >= 2 && s.size() <= 32 && prefixes.find(s.front()) != S::npos &&
           std::ranges::all_of(s, [](char c) {
               return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
           });
}

bool validTs(S s) {
    const auto dot = s.find('.');
    return dot > 0 && dot <= 11 && s.size() == dot + 7 &&
           std::ranges::all_of(s.substr(0, dot), [](char c) { return c >= '0' && c <= '9'; }) &&
           std::ranges::all_of(s.substr(dot + 1), [](char c) { return c >= '0' && c <= '9'; });
}

bool plain(S value, size_t max) {
    return value.size() <= max &&
           std::ranges::none_of(value, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

bool idArray(V a, S prefixes, bool allowEmpty) {
    if (!a.isArray() || (!allowEmpty && !a.size()) || a.size() > 10000)
        return false;
    std::set<S> seen;
    for (const auto v : a)
        if (!validId(v.str(), prefixes) || !seen.insert(v.str()).second)
            return false;
    return true;
}

bool validFields(const Operation &op, V r) {
    std::set<S> keys;
    for (auto v : r) {
        const auto k = v.key();
        if (!keys.insert(k).second)
            return false;
        if (k == "workspace" || k == "action")
            continue;
        if (k == "apply") {
            if (!op.writes || !v.isBool())
                return false;
            continue;
        }
        if (!containsWord(op.fields, k))
            return false;
        if (containsWord(
                "include_muted include_users include_messages include_disabled mentions_only", k
            )) {
            if (!v.isBool())
                return false;
        } else if (k == "limit") {
            if (!v.isInt() || v.integer() < 1 || v.integer() > 100)
                return false;
        } else if (k == "date_due") {
            if (!v.isInt() || v.integer() < 0 || v.integer() > 253402300799LL)
                return false;
        } else if (k == "channels" || k == "users") {
            if (!idArray(v, k == "channels" ? "CG" : "UW", k == "channels"))
                return false;
        } else if (!v.isString() || !plain(v.str(), k == "query" ? 2048 : 1024)) {
            return false;
        } else if (
            (k == "group" && !validId(v.str(), "S")) || (k == "file" && !validId(v.str(), "F")) ||
            ((k == "channel" || k == "item") && !validId(v.str(), "CGD")) ||
            (k == "ts" && !validTs(v.str()))
        ) {
            return false;
        }
    }
    return validId(r["workspace"].str(), "T");
}

bool matches(S value, S needle) {
    return needle.empty() ||
           str::asciiLower(value).find(str::asciiLower(needle)) != std::string::npos;
}

void copy(W &out, V source, std::initializer_list<S> fields) {
    for (S key : fields)
        if (source.has(key))
            out.key(key).value(source[key]);
}

Result finish(V request, W &out, int code = 0, S why = {}) {
    out.key("workspace").value(request["workspace"].str());
    out.key("status").value(
        code == 0    ? "done"
        : code == 31 ? "unknown"
        : code == 32 ? "done_unverified"
                     : "not_done"
    );
    if (!why.empty())
        out.key("reason").value(why);
    return {code, out.endObject().take()};
}

Result failure(V r, int code, S why) {
    W out;
    out.beginObject();
    return finish(r, out, code, why);
}

class Calls {
public:
    explicit Calls(const Call &call) : _call(call), _deadline(base::monotonicMs() + 60000) {}
    std::string operator()(S method, std::string form, json::Document &doc) const {
        const auto left = _deadline - base::monotonicMs();
        if (left <= 0)
            return "timeout";
        return _call(method, std::move(form), doc, int(std::min<int64_t>(15000, left)));
    }

private:
    const Call &_call;
    int64_t     _deadline;
};

void param(std::string &form, V r, S key, S wire = {}) {
    if (r.has(key))
        addParam(form, wire.empty() ? key : wire, r[key].str());
}

std::string csv(V values) {
    std::string result;
    for (const auto v : values) {
        if (!result.empty())
            result.push_back(',');
        result += v.str();
    }
    return result;
}

int indexOf(S token, char prefix, int initial) {
    if (token.empty())
        return initial;
    if (token.size() < 3 || token[0] != prefix || token[1] != ':')
        return -1;
    int n          = 0;
    auto [end, ec] = std::from_chars(token.data() + 2, token.data() + token.size(), n);
    return ec == std::errc{} && end == token.data() + token.size() && n >= initial && n < 100000000
               ? n
               : -1;
}

std::string roomType(V room) {
    if (room["is_im"].boolean())
        return "im";
    if (room["is_mpim"].boolean())
        return "mpim";
    return room["is_private"].boolean() ? "private_channel" : "public_channel";
}

void message(W &out, V m) {
    copy(out, m, {"ts", "thread_ts", "user", "username", "text", "reply_count", "permalink"});
    const auto channel = m["channel"];
    if (channel.isObject())
        out.key("channel").value(channel["id"].str());
    else if (channel.isString())
        out.key("channel").value(channel.str());
}

void fileFields(W &out, V f) {
    copy(
        out, f, {"id", "name", "title", "mimetype", "filetype", "size", "created", "user", "mode"}
    );
}

bool channelTypes(S types) {
    if (types.empty())
        return false;
    for (const S type : str::split(types, ','))
        if (!containsWord("public_channel private_channel im mpim", type))
            return false;
    return true;
}

Result directories(V r, const Operation &op, Calls &call, S user) {
    const bool people = op.name == "users search";
    auto       query  = r["query"].str();
    if (query.starts_with(people ? "@" : "#"))
        query.remove_prefix(1);
    if (people && query.empty())
        return failure(r, 2, "query_required");
    const auto types = r["type"].str("public_channel,private_channel,im,mpim");
    if (!people && !channelTypes(types))
        return failure(r, 2, "invalid_channel_type");
    const int   limit = int(r["limit"].integer(50));
    std::string cursor(r["cursor"].str());
    W           out;
    out.beginObject().key(people ? "users" : "channels").beginArray();
    size_t                count = 0;
    std::set<std::string> seen;
    for (int page = 0; page < 20 && count == 0; ++page) {
        std::string form;
        if (!people) {
            addParam(form, "types", types);
            addParam(form, "exclude_archived", "true");
            if (op.name == "channels mine")
                addParam(form, "user", user);
        }
        addParam(form, "limit", std::to_string(limit));
        if (!cursor.empty())
            addParam(form, "cursor", cursor);
        json::Document doc;
        if (auto e = call(op.method, std::move(form), doc); !e.empty())
            return failure(r, 16, e);
        const auto rows = doc.root()[people ? "members" : "channels"];
        if (!rows.isArray())
            return failure(r, 16, "malformed_directory");
        for (auto row : rows) {
            const auto profile = row["profile"];
            if (people && row["deleted"].boolean())
                continue;
            if (!matches(row["id"].str(), query) && !matches(row["name"].str(), query) &&
                (!people || (!matches(profile["display_name"].str(), query) &&
                             !matches(row["real_name"].str(), query) &&
                             !matches(profile["real_name"].str(), query) &&
                             !matches(profile["email"].str(), query))))
                continue;
            out.beginObject();
            copy(out, row, {"id", "name"});
            if (people) {
                copy(out, profile, {"display_name", "real_name", "email"});
                if (!profile.has("real_name"))
                    copy(out, row, {"real_name"});
            } else {
                out.key("type").value(roomType(row));
                copy(out, row, {"is_member", "num_members", "user"});
            }
            out.endObject();
            ++count;
        }
        cursor = std::string(doc.root()["response_metadata"]["next_cursor"].str());
        if (cursor.empty())
            break;
        if (!seen.insert(cursor).second)
            return failure(r, 16, "invalid_pagination");
    }
    out.endArray().key("next_cursor").value(cursor);
    return finish(r, out);
}

// A pasted permalink names one message. Fetch just that timestamp, even when
// the user belongs to two workspaces containing channels with the same name.
Result searchPermalink(V r, const mrkdwn::MessageRef &ref, Calls &call) {
    if (r.has("cursor"))
        return failure(r, 2, "invalid_cursor");
    std::string method = ref.threadTs.empty() ? "conversations.history" : "conversations.replies";
    std::string form;
    addParam(form, "channel", ref.conv);
    addParam(form, "oldest", ref.ts);
    addParam(form, "latest", ref.ts);
    addParam(form, "inclusive", "true");
    addParam(form, "limit", "2");
    if (!ref.threadTs.empty())
        addParam(form, "ts", ref.threadTs);
    json::Document doc;
    if (auto e = call(method, std::move(form), doc); !e.empty())
        return failure(r, 16, e);
    if (!doc.root()["messages"].isArray())
        return failure(r, 16, "malformed_results");
    W out;
    out.beginObject().key("messages").beginArray();
    int matched = 0;
    for (auto m : doc.root()["messages"]) {
        if (m["ts"].str() != ref.ts)
            continue;
        out.beginObject();
        if (!m.has("channel"))
            out.key("channel").value(ref.conv);
        message(out, m);
        out.endObject();
        ++matched;
        break;
    }
    out.endArray().key("next_cursor").value("").key("total").value(matched);
    return finish(r, out);
}

Result numbered(V r, const Operation &op, Calls &call) {
    const bool search = op.name == "search";
    const int  page   = indexOf(r["cursor"].str(), 'p', 1);
    if (page < 1 || (search && r["query"].str().empty()))
        return failure(r, 2, "query_or_cursor_invalid");
    if (search) {
        const auto ref = mrkdwn::parseMessageLink(r["query"].str());
        if (ref.valid() && (ref.host == "slack.com" || ref.host.ends_with(".slack.com")) &&
            validId(ref.conv, "CGD") && validTs(ref.ts) &&
            (ref.threadTs.empty() || validTs(ref.threadTs)))
            return searchPermalink(r, ref, call);
    }
    std::string form;
    addParam(form, "page", std::to_string(page));
    addParam(form, "count", std::to_string(r["limit"].integer(30)));
    if (search)
        param(form, r, "query");
    else {
        param(form, r, "channel");
        param(form, r, "type", "types");
    }
    json::Document doc;
    if (auto e = call(op.method, std::move(form), doc); !e.empty())
        return failure(r, 16, e);
    const auto root = search ? doc.root()["messages"] : doc.root();
    const auto rows = root[search ? "matches" : "files"];
    if (!rows.isArray())
        return failure(r, 16, "malformed_results");
    W out;
    out.beginObject().key(search ? "messages" : "files").beginArray();
    for (auto row : rows) {
        out.beginObject();
        if (search)
            message(out, row);
        else
            fileFields(out, row);
        out.endObject();
    }
    const auto pages = root["pagination"]["page_count"].integer(root["paging"]["pages"].integer());
    out.endArray().key("next_cursor").value(page < pages ? "p:" + std::to_string(page + 1) : "");
    if (root.has("total"))
        out.key("total").value(root["total"]);
    return finish(r, out);
}

Result groups(V r, const Operation &op, Calls &call, S user) {
    const auto offset = indexOf(r["cursor"].str(), 'o', 0);
    if (offset < 0)
        return failure(r, 2, "invalid_cursor");
    const bool  mine = op.name == "groups mine", members = r["include_users"].boolean();
    std::string form;
    addParam(form, "include_users", mine || members ? "true" : "false");
    addParam(form, "include_disabled", r["include_disabled"].boolean() ? "true" : "false");
    addParam(form, "include_count", "true");
    json::Document doc;
    if (auto e = call(op.method, std::move(form), doc); !e.empty())
        return failure(r, 16, e);
    const auto rows = doc.root()["usergroups"];
    if (!rows.isArray())
        return failure(r, 16, "malformed_groups");
    W out;
    out.beginObject().key("groups").beginArray();
    const int   limit = int(r["limit"].integer(50));
    int         index = 0, n = 0;
    std::string next;
    for (auto group : rows) {
        bool member = false;
        for (auto item : group["users"])
            member |= item.str() == user;
        if ((mine && !member) || (!matches(group["name"].str(), r["query"].str()) &&
                                  !matches(group["handle"].str(), r["query"].str())))
            continue;
        if (index++ < offset)
            continue;
        if (n == limit) {
            next = "o:" + std::to_string(offset + n);
            break;
        }
        out.beginObject();
        copy(out, group, {"id", "name", "handle", "description", "user_count", "date_delete"});
        if (members)
            copy(out, group, {"users"});
        out.endObject();
        ++n;
    }
    out.endArray().key("next_cursor").value(next);
    return finish(r, out);
}

Result saved(V r, Calls &call) {
    const auto filter = r["type"].str("saved");
    if (!containsWord("saved completed archived", filter))
        return failure(r, 2, "invalid_saved_filter");
    std::string form;
    addParam(form, "filter", filter);
    addParam(form, "limit", std::to_string(r["limit"].integer(30)));
    param(form, r, "cursor");
    json::Document doc;
    if (auto e = call("saved.list", std::move(form), doc); !e.empty())
        return failure(r, 16, e);
    const auto rows = doc.root()["saved_items"];
    if (!rows.isArray())
        return failure(r, 16, "malformed_saved_items");
    W out;
    out.beginObject().key("items").beginArray();
    for (auto row : rows) {
        out.beginObject();
        copy(out, row, {"item_id", "item_type", "ts", "state", "date_due", "date_created"});
        const auto id = row["item_id"].str(), ts = row["ts"].str();
        if (r["include_messages"].boolean() && row["item_type"].str() == "message" &&
            validId(id, "CGD") && validTs(ts)) {
            auto           embedded = row["message"];
            json::Document history;
            if (!embedded.isObject() || embedded["ts"].str() != ts) {
                auto query = net::formEncode(
                    {{"channel", std::string(id)},
                     {"oldest", std::string(ts)},
                     {"latest", std::string(ts)},
                     {"inclusive", "true"},
                     {"limit", "1"}}
                );
                auto why = call("conversations.history", std::move(query), history);
                if (!why.empty())
                    out.key("message_error").value(why);
                embedded = {};
                for (auto m : history.root()["messages"])
                    if (m["ts"].str() == ts) {
                        embedded = m;
                        break;
                    }
            }
            if (embedded.isObject()) {
                out.key("message").beginObject();
                message(out, embedded);
                out.endObject();
            }
        }
        out.endObject();
    }
    out.endArray().key("next_cursor").value(doc.root()["response_metadata"]["next_cursor"].str());
    return finish(r, out);
}

Result unreads(V r, const CatalogAccess &access) {
    const int offset = indexOf(r["cursor"].str(), 'o', 0);
    if (offset < 0)
        return failure(r, 2, "invalid_cursor");
    json::Document doc;
    if (!doc.parse(access.unreads, nullptr) || !doc.root().isArray())
        return failure(r, 16, "unread_snapshot_unavailable");
    W out;
    out.beginObject().key("channels").beginArray();
    int         index = 0, emitted = 0;
    std::string next;
    for (auto row : doc.root()) {
        if ((!r["include_muted"].boolean() && row["muted"].boolean()) ||
            (r["mentions_only"].boolean() && !row["mentions"].integer()))
            continue;
        if (index++ < offset)
            continue;
        if (emitted == r["limit"].integer(50)) {
            next = "o:" + std::to_string(offset + emitted);
            break;
        }
        out.beginObject();
        copy(out, row, {"id", "name", "unread", "mentions", "muted", "last_read", "latest"});
        if (r["include_messages"].boolean())
            copy(out, row, {"messages"});
        out.endObject();
        ++emitted;
    }
    out.endArray().key("next_cursor").value(next);
    return finish(r, out);
}

// Slack replaces the entire member list. Two CLI requests editing the same
// group must not compute replacements from the same old roster.
std::mutex            membershipMutex;
std::set<std::string> editingGroups;
struct MembershipEdit {
    std::string key;
    bool        begin(S workspace, S group) {
        auto            target = std::string(workspace) + "/" + std::string(group);
        std::lock_guard lock(membershipMutex);
        if (!editingGroups.insert(target).second)
            return false;
        key = std::move(target);
        return true;
    }
    ~MembershipEdit() {
        if (!key.empty()) {
            std::lock_guard lock(membershipMutex);
            editingGroups.erase(key);
        }
    }
};

Result writeAction(V r, const Operation &op, S user, Calls &call) {
    const S     action = op.name, group = r["group"].str(), channel = r["channel"].str(),
                ts   = r["ts"].str();
    const S     item = r["item"].str(channel), emoji = r["emoji"].str();
    std::string form;
    if (action.starts_with("reaction ")) {
        auto base = emoji;
        if (const auto tone = base.find("::"); tone != S::npos) {
            const auto suffix = base.substr(tone);
            if (!containsWord(
                    "::skin-tone-2 ::skin-tone-3 ::skin-tone-4 ::skin-tone-5 ::skin-tone-6", suffix
                ))
                return failure(r, 2, "invalid_reaction_target");
            base = base.substr(0, tone);
        }
        if (channel.empty() || ts.empty() || base.empty() || emoji.size() > 100 ||
            !std::ranges::all_of(base, [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
                       c == '+';
            }))
            return failure(r, 2, "invalid_reaction_target");
        addParam(form, "channel", channel);
        addParam(form, "timestamp", ts);
        addParam(form, "name", emoji);
    } else if (action.starts_with("channel ")) {
        if (channel.empty() || (action == "channel join" && !validId(channel, "C")) ||
            (action == "channel leave" && !validId(channel, "CG")))
            return failure(r, 2, "invalid_channel");
        addParam(form, "channel", channel);
        if (action == "channel mark")
            addParam(form, "ts", ts.empty() ? model::formatTs(base::nowMicros()) : std::string(ts));
    } else if (action == "saved update") {
        if (item.empty() || ts.empty() || (!channel.empty() && item != channel) ||
            (!r.has("mark") && !r.has("date_due")) ||
            (r.has("mark") && r["mark"].str() != "completed"))
            return failure(r, 2, "invalid_saved_update");
        addParam(form, "item_type", "message");
        addParam(form, "item_id", item);
        addParam(form, "ts", ts);
        param(form, r, "mark");
        if (r.has("date_due"))
            addParam(form, "date_due", std::to_string(r["date_due"].integer()));
    } else if (action.starts_with("groups ")) {
        if ((action != "groups create" && group.empty()) ||
            (r.has("name") && r["name"].str().empty()) ||
            (action == "groups create" && r["name"].str().empty()) ||
            (action == "groups update" && !r.has("name") && !r.has("handle") &&
             !r.has("description") && !r.has("channels")) ||
            (action == "groups members" && !r.has("users")))
            return failure(r, 2, "invalid_group_update");
        if (!group.empty())
            addParam(form, "usergroup", group);
        for (S key : {"name", "handle", "description"})
            param(form, r, key);
        if (r.has("channels"))
            addParam(form, "channels", csv(r["channels"]));
        if (r.has("users"))
            addParam(form, "users", csv(r["users"]));
    }
    W out;
    out.beginObject();
    copy(
        out,
        r,
        {"action",
         "channel",
         "item",
         "ts",
         "file",
         "group",
         "emoji",
         "name",
         "handle",
         "description",
         "users",
         "channels",
         "mark",
         "date_due"}
    );
    if (!r["apply"].boolean()) {
        out.key("workspace").value(r["workspace"].str()).key("status").value("dry_run");
        return {0, out.endObject().take()};
    }
    MembershipEdit        membership;
    std::set<std::string> members;
    if (op.method == "usergroups.users.update") {
        if (!membership.begin(r["workspace"].str(), group))
            return failure(r, 30, "group_membership_busy");
        for (auto value : r["users"])
            members.emplace(value.str());
    }
    if (action == "groups join" || action == "groups leave") {
        json::Document pre;
        if (const auto e = call("usergroups.users.list", form, pre); !e.empty())
            return failure(r, 30, e);
        const auto users = pre.root()["users"];
        if (!idArray(users, "UW", true))
            return failure(r, 30, "malformed_group_members");
        for (auto v : users)
            members.emplace(v.str());
        const bool join = action == "groups join";
        if (members.contains(std::string(user)) == join) {
            out.key("changed").value(false);
            return finish(r, out);
        }
        if (join)
            members.emplace(user);
        else
            members.erase(std::string(user));
        if (members.empty())
            return failure(r, 30, "group_requires_a_member");
        std::string usersCsv;
        for (const auto &id : members) {
            if (!usersCsv.empty())
                usersCsv += ",";
            usersCsv += id;
        }
        addParam(form, "users", usersCsv);
    }
    json::Document response;
    const auto     e = call(op.method, std::move(form), response);
    if (!e.empty()) {
        // Slack's explicit rejection is definitive. A transport failure after
        // dispatch must not cause a retry of an operation that may have landed.
        const bool rejected = response.root()["ok"].isBool() && !response.root()["ok"].boolean();
        return finish(r, out, rejected || e == "ratelimited" ? 30 : 31, e);
    }
    if (!response.root()["ok"].boolean())
        return finish(r, out, 32, "missing_acknowledgement");
    if (op.method == "usergroups.users.update") {
        json::Document after;
        auto           actual = response.root()["usergroup"]["users"];
        if (!actual.isArray()) {
            std::string query;
            addParam(query, "usergroup", group);
            if (auto err = call("usergroups.users.list", std::move(query), after); !err.empty())
                return finish(r, out, 32, "group_membership_unverified");
            actual = after.root()["users"];
        }
        bool matchesRoster = idArray(actual, "UW", false) && actual.size() == members.size();
        for (auto u : actual)
            matchesRoster = matchesRoster && members.contains(std::string(u.str()));
        if (!matchesRoster)
            return finish(r, out, 32, "group_membership_changed");
    }
    if (action.starts_with("groups ")) {
        const auto id = response.root()["usergroup"]["id"].str();
        if ((!id.empty() && !group.empty() && id != group) ||
            (action == "groups create" && !validId(id, "S")))
            return finish(r, out, 32, "group_identity_unverified");
        if (!id.empty())
            out.key("group_id").value(id);
    }
    return finish(r, out);
}

} // namespace

bool isCatalogAction(std::string_view action) {
    return lookup(action) != nullptr;
}
bool isCatalogMutation(std::string_view action) {
    const auto *op = lookup(action);
    return op && op->writes;
}
bool isCatalogWriteMethod(std::string_view method) {
    return std::ranges::any_of(operations, [&](const auto &op) {
        return op.writes && op.method == method;
    });
}

std::string snapshotUnreads(const model::Store &store, bool includeMessages) {
    std::vector<model::ConvRef> rows;
    for (model::ConvRef i = 0; i < store.conversationCount(); ++i) {
        const auto &c = store.conversation(i);
        if (c.member && (c.unread || c.mentions))
            rows.push_back(i);
    }
    std::stable_sort(rows.begin(), rows.end(), [&](auto x, auto y) {
        auto priority = [](const model::Conversation &c) {
            return std::tuple{!c.muted, bool(c.mentions), c.isDirect(), c.latest};
        };
        return priority(store.conversation(x)) > priority(store.conversation(y));
    });
    W out;
    out.beginArray();
    for (auto i : rows) {
        const auto &c = store.conversation(i);
        out.beginObject()
            .key("id")
            .value(c.id)
            .key("name")
            .value(c.name)
            .key("unread")
            .value(int64_t(c.unread))
            .key("mentions")
            .value(int64_t(c.mentions))
            .key("muted")
            .value(c.muted)
            .key("last_read")
            .value(model::formatTs(c.lastRead))
            .key("latest")
            .value(model::formatTs(c.latest));
        if (includeMessages) {
            out.key("messages").beginArray();
            int count = 0;
            for (auto it = c.messages.rbegin();
                 it != c.messages.rend() && it->ts > c.lastRead && count < 3;
                 ++it) {
                if (it->user == store.me || it->isReply())
                    continue;
                out.beginObject()
                    .key("ts")
                    .value(model::formatTs(it->ts))
                    .key("user")
                    .value(store.user(it->user).id)
                    .key("text")
                    .value(S(it->text).substr(0, utf8::truncateAt(it->text, 2048)))
                    .endObject();
                ++count;
            }
            out.endArray();
        }
        out.endObject();
    }
    return out.endArray().take();
}

Result
executeCatalog(json::Value r, const Call &api, std::string_view user, const CatalogAccess &access) {
    const auto *op = lookup(r["action"].str());
    if (!op || !validFields(*op, r) || !validId(user, "UW"))
        return failure(r, 2, "invalid_catalog_request");
    Calls call(api);
    if (op->writes)
        return writeAction(r, *op, user, call);
    if (op->name.starts_with("channels ") || op->name == "users search")
        return directories(r, *op, call, user);
    if (op->name == "search" || op->name == "files list")
        return numbered(r, *op, call);
    if (op->name.starts_with("groups "))
        return groups(r, *op, call, user);
    if (op->name == "unreads")
        return unreads(r, access);
    if (op->name == "saved list")
        return saved(r, call);
    if (!r.has("file"))
        return failure(r, 2, "file_id_required");
    const std::string file(r["file"].str());
    if (op->name == "files download") {
        if (!access.downloadFile)
            return failure(r, 16, "file_download_unavailable");
        auto           result = access.downloadFile(file, 15000);
        json::Document returned;
        if (!returned.parse(result.json, nullptr) || !returned.root().isObject())
            return failure(r, 16, "invalid_download_result");
        W out;
        out.beginObject();
        if (result.code)
            return finish(r, out, result.code, returned.root()["reason"].str("download_failed"));
        if (returned.root()["id"].str() != file)
            return failure(r, 16, "file_identity_mismatch");
        copy(out, returned.root(), {"id", "name", "mime", "size", "data_base64"});
        return finish(r, out);
    }
    std::string form;
    addParam(form, "file", file);
    json::Document doc;
    if (auto e = call(op->method, std::move(form), doc); !e.empty())
        return failure(r, 16, e);
    if (doc.root()["file"]["id"].str() != file)
        return failure(r, 16, "file_identity_mismatch");
    W out;
    out.beginObject().key("file").beginObject();
    fileFields(out, doc.root()["file"]);
    out.endObject();
    return finish(r, out);
}

namespace {

constexpr size_t fileLimit = 5u * 1024 * 1024;

bool fileLocation(S url, S expectedId) {
    constexpr S prefix = "https://files.slack.com/files-pri/";
    if (!url.starts_with(prefix) || !plain(url, 4096) || url.find('#') != S::npos)
        return false;
    auto path        = url.substr(prefix.size());
    path             = path.substr(0, path.find('?'));
    const auto slash = path.find('/');
    if (slash == S::npos || slash + 1 >= path.size())
        return false;
    const auto key  = path.substr(0, slash);
    const auto dash = key.find('-');
    if (dash == S::npos || !validId(key.substr(0, dash), "TE") ||
        key.substr(dash + 1) != expectedId)
        return false;
    for (S part : str::split(path.substr(slash + 1), '/')) {
        const auto decoded = net::percentDecode(part);
        if (decoded.empty() || decoded == "." || decoded == ".." || !plain(decoded, 1024) ||
            decoded.find_first_of("/\\") != S::npos)
            return false;
    }
    return true;
}

class FileBody final : public net::Handler {
public:
    explicit FileBody(size_t size) : _size(size) { streamBody = true; }
    bool body(const char *chunk, size_t count) override {
        if (count > _size - bytes.size()) {
            exceeded = true;
            return false;
        }
        bytes.append(chunk, count);
        return true;
    }
    std::string bytes;
    bool        exceeded = false;

private:
    size_t _size;
};

} // namespace

void fetchCatalogFile(
    json::Value            file,
    std::string_view       id,
    int                    timeoutMs,
    const CatalogFetch    &fetch,
    prim::Fn<void(Result)> done
) {
    if (!validId(id, "F") || file["id"].str() != id)
        return done(error(16, "file_identity_mismatch"));
    if (!file["size"].isInt() || file["size"].integer() < 0 ||
        file["size"].integer() > int64_t(fileLimit))
        return done(error(16, "file_size_unavailable_or_too_large"));
    const S url = file["url_private_download"].str(file["url_private"].str());
    if (!fileLocation(url, id) || file["is_external"].boolean())
        return done(error(16, "unrecognized_private_file_location"));
    if (timeoutMs <= 0)
        return done(error(15, "timeout"));
    const size_t size = size_t(file["size"].integer());
    auto         sink = std::make_shared<FileBody>(size);
    net::Request req;
    req.url          = url;
    req.timeoutMs    = std::min(15000, timeoutMs);
    req.maxRedirects = 0;
    req.handler      = sink;
    fetch(
        std::move(req),
        [id   = std::string(id),
         name = std::string(file["name"].str()),
         mime = std::string(file["mimetype"].str()),
         size,
         sink,
         done = std::move(done)](net::Response response) {
            if (sink->exceeded)
                return done(error(16, "file_size_mismatch"));
            if (response.status != 200 || !response.error.empty())
                return done(error(16, "file_download_failed"));
            if (sink->bytes.size() != size)
                return done(error(16, "file_size_mismatch"));
            if (str::asciiLower(response.header("Content-Type")).starts_with("text/html") &&
                !str::asciiLower(mime).starts_with("text/html"))
                return done(error(16, "unexpected_file_content_type"));
            W out;
            out.beginObject()
                .key("id")
                .value(id)
                .key("name")
                .value(name)
                .key("mime")
                .value(mime)
                .key("size")
                .value(int64_t(size))
                .key("data_base64")
                .value(crypto::base64(sink->bytes));
            done({0, out.endObject().take()});
        }
    );
}

void startCatalogDownload(
    slack::SlackBackend   &backend,
    std::string            fileId,
    int                    timeoutMs,
    prim::Fn<bool()>       active,
    prim::Fn<void(Result)> done
) {
    if (!validId(fileId, "F"))
        return done(error(2, "invalid_file_id"));
    if (!active())
        return done(error(15, "cancelled"));
    if (timeoutMs <= 0)
        return done(error(15, "timeout"));
    const auto  until = base::monotonicMs() + std::min(15000, timeoutMs);
    const auto  alive = backend.alive();
    std::string form;
    addParam(form, "file", fileId);
    backend.apiOnce(
        "files.info",
        std::move(form),
        int(until - base::monotonicMs()),
        [&backend,
         alive,
         until,
         fileId = std::move(fileId),
         active = std::move(active),
         done   = std::move(done)](json::Document doc, std::string why) {
            if (!*alive || !active())
                return done(error(15, "cancelled"));
            if (!why.empty())
                return done(error(16, why));
            // Credentials are attached only when the fixed file ID and Slack
            // download URL have matched. A 3xx never gets a second request.
            auto fetch = [&backend](net::Request req, prim::Fn<void(net::Response)> reply) {
                slack::addAuthHeaders(req.headers, backend.auth());
                backend.client().send(std::move(req), std::move(reply));
            };
            fetchCatalogFile(
                doc.root()["file"],
                fileId,
                int(until - base::monotonicMs()),
                fetch,
                [alive, active, done = std::move(done)](Result result) {
                    if (!*alive || !active())
                        return done(error(15, "cancelled"));
                    done(std::move(result));
                }
            );
        }
    );
}

} // namespace agent_cli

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
#include <chrono>
#include <cstdio>
#include <map>
#include <tuple>
#include <set>
#include <mutex>
#include <vector>

namespace agent_cli {

// Only this immutable projection crosses from the UI loop to a signed-in CLI request.
struct CatalogDirectory {
    struct Room {
        std::string name, unreadType;
        bool        muted;
    };
    std::map<std::string, Room, std::less<>>        rooms;
    std::map<std::string, std::string, std::less<>> handles, direct;
};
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
    {"channels list", "conversations.list", "query cursor limit type sort query_targets"},
    {"channels mine", "users.conversations", "query cursor limit type sort query_targets"},
    {"users search", "users.list", "query cursor limit"},
    {"directory channels", "conversations.list", "cursor limit"},
    {"directory users", "users.list", "cursor limit"},
    {"search",
     "search.messages",
     "query cursor limit filter_in_channel filter_in_im_or_mpim filter_users_with "
     "filter_users_from filter_date_before filter_date_after filter_date_on filter_date_during "
     "filter_threads_only"},
    {"unreads", "", "cursor limit mentions_only include_muted include_messages types max_messages"},
    {"saved list", "saved.list", "cursor limit include_messages type max_messages"},
    {"groups list",
     "usergroups.list",
     "query cursor limit include_users include_disabled include_count"},
    {"groups mine",
     "usergroups.list",
     "query cursor limit include_users include_disabled include_count"},
    {"files list", "files.list", "channel cursor limit type"},
    {"files info", "files.info", "file"},
    {"files download", "", "file binary"},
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
                "include_muted include_users include_messages include_disabled include_count "
                "mentions_only filter_threads_only binary",
                k
            )) {
            if (!v.isBool())
                return false;
        } else if (k == "limit" || k == "max_messages") {
            const int max = k == "limit" && (op.name.starts_with("channels ") ||
                                             op.name.starts_with("directory "))
                                ? 999
                                : 100;
            if (!v.isInt() || v.integer() < 1 || v.integer() > max)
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
    Calls(const Call &call, S host)
        : workspaceHost(host), _call(call), _deadline(base::monotonicMs() + 60000) {}
    const S     workspaceHost;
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

// Files can be shared directly, in a forwarded message, or through a Block
// Kit image's slack_file. A later copy can fill in an ID-only reference.
struct FileSummary {
    S       id, name, title, mime;
    int64_t size = -1;
};

class MessageFiles {
public:
    void add(FileSummary file) {
        if (!validId(file.id, "F"))
            file.id = {};
        if (file.id.empty() && file.name.empty() && file.title.empty() && file.mime.empty())
            return;
        if (!file.id.empty()) {
            const auto [it, inserted] = _indices.emplace(file.id, _files.size());
            if (!inserted) {
                auto &previous = _files[it->second];
                if (previous.name.empty())
                    previous.name = file.name;
                if (previous.title.empty())
                    previous.title = file.title;
                if (previous.mime.empty())
                    previous.mime = file.mime;
                if (previous.size < 0)
                    previous.size = file.size;
                return;
            }
        }
        _files.push_back(file);
    }

    void addSlack(V file) {
        if (file.isObject())
            add(
                {file["id"].str(),
                 file["name"].str(),
                 file["title"].str(),
                 file["mimetype"].str(),
                 file["size"].integer(-1)}
            );
    }

    void blockFiles(V node) {
        if (node.isObject())
            addSlack(node["slack_file"]);
        for (V child : node)
            if (child.isObject() || child.isArray())
                blockFiles(child);
    }

    void write(W &out) const {
        out.key("files").beginArray();
        for (const auto &f : _files) {
            out.beginObject();
            if (!f.id.empty())
                out.key("id").value(f.id);
            if (!f.name.empty())
                out.key("name").value(f.name);
            if (!f.title.empty())
                out.key("title").value(f.title);
            if (!f.mime.empty())
                out.key("mimetype").value(f.mime);
            if (f.size >= 0)
                out.key("size").value(f.size);
            out.endObject();
        }
        out.endArray();
    }

private:
    std::vector<FileSummary> _files;
    std::map<S, size_t>      _indices;
};

bool exactMessage(V m, S channel, S ts, S thread = {}) {
    const auto target = m["channel"], root = m["thread_ts"];
    return m.isObject() && m["ts"].str() == ts &&
           (!target.exists() ||
            (target.isObject() ? target["id"].str() : target.str()) == channel) &&
           (thread.empty() || root.str() == thread || (ts == thread && root.str().empty()));
}

void message(W &out, V m, S channel, S host) {
    copy(out, m, {"ts", "thread_ts", "user", "text", "reply_count"});
    const auto rawChannel = m["channel"];
    if (rawChannel.isObject())
        channel = rawChannel["id"].str(channel);
    else if (rawChannel.isString())
        channel = rawChannel.str();
    if (!channel.empty())
        out.key("channel").value(channel);
    out.key("user_id").value(m["user"].str()).key("bot_id").value(m["bot_id"].str());
    writeMessageDetails(out, m, channel, host);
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

bool listHas(S list, S value) {
    for (S part : str::split(list, ','))
        if (str::iequals(str::trim(part), value))
            return true;
    return false;
}

struct DirectoryRow {
    std::string id, name, topic, purpose, type, peer, display, real, email, title, dm;
    int64_t     members = 0;
    int         rank    = 0;
    bool        member  = false;
};

Result directories(V r, const Operation &op, Calls &call, S user, const CatalogAccess &access) {
    const bool people   = op.name == "users search" || op.name == "directory users";
    const bool resource = op.name.starts_with("directory ");
    const bool mine     = op.name == "channels mine";
    S          query    = str::trim(r["query"].str());
    if (query.starts_with(people ? "@" : "#"))
        query.remove_prefix(1);
    if (op.name == "users search" && query.empty())
        return failure(r, 2, "query_required");
    const S types = r["type"].str(
        mine ? "public_channel,private_channel" : "public_channel,private_channel,im,mpim"
    );
    if (!people && !channelTypes(types))
        return failure(r, 2, "invalid_channel_type");
    const S targets = r["query_targets"].str("name");
    for (S part : str::split(targets, ','))
        if (!containsWord("name topic purpose", str::trim(part)))
            return failure(r, 2, "invalid_query_target");
    const S sort = r["sort"].str("id");
    if (!containsWord("id name popularity", sort))
        return failure(r, 2, "invalid_sort");
    const int   limit    = int(r["limit"].integer(resource ? 999 : people ? 10 : 100));
    // Earlier CLI versions returned a Slack cursor. Continue those pages if supplied.
    const S     incoming = r["cursor"].str();
    int         offset   = 0;
    std::string cursor;
    if (incoming.starts_with("o:")) {
        offset = indexOf(incoming, 'o', 0);
        if (offset < 0)
            return failure(r, 2, "invalid_cursor");
    } else
        cursor = std::string(incoming);
    std::vector<DirectoryRow> rows;
    std::set<std::string>     cursors, ids;
    for (int page = 0;; ++page) {
        if (page >= 500)
            return failure(r, 16, "directory_too_large");
        std::string form;
        if (!people) {
            addParam(form, "types", types);
            addParam(form, "exclude_archived", "true");
            if (mine)
                addParam(form, "user", user);
        }
        // Filter and globally order the entire directory; don't depend on Slack's API order.
        addParam(form, "limit", "200");
        if (!cursor.empty())
            addParam(form, "cursor", cursor);
        json::Document doc;
        if (auto why = call(op.method, std::move(form), doc); !why.empty())
            return failure(r, 16, why);
        const auto values = doc.root()[people ? "members" : "channels"];
        if (!values.isArray())
            return failure(r, 16, "malformed_directory");
        for (auto v : values) {
            const S id = v["id"].str();
            if (!validId(id, people ? "UW" : "CGD") || !ids.emplace(id).second)
                continue;
            DirectoryRow row;
            row.id   = id;
            row.name = v["name"].str();
            if (people) {
                if (!resource && v["deleted"].boolean() && !str::iequals(id, query))
                    continue;
                const auto p = v["profile"];
                row.display  = p["display_name"].str();
                row.real     = p["real_name"].str(v["real_name"].str());
                if (row.real.empty())
                    row.real = row.display;
                row.email = p["email"].str();
                row.title = p["title"].str();
                if (access.directory) {
                    auto dm = access.directory->direct.find(id);
                    if (dm != access.directory->direct.end())
                        row.dm = dm->second;
                }
                const auto exact = [&](S value) {
                    return !query.empty() && str::iequals(value, query);
                };
                const auto prefix = [&](S value) {
                    return !query.empty() &&
                           str::asciiLower(value).starts_with(str::asciiLower(query));
                };
                if (exact(id) || exact(row.name) || exact(row.email))
                    row.rank = 0;
                else if (prefix(row.real) || prefix(row.display))
                    row.rank = 1;
                else if (
                    matches(row.name, query) || matches(row.display, query) ||
                    matches(row.real, query) || matches(row.email, query) ||
                    matches(row.title, query) || matches(row.id, query)
                )
                    row.rank = 2;
                else
                    continue;
            } else {
                if (v["is_archived"].boolean())
                    continue;
                row.type = roomType(v);
                if (!listHas(types, row.type))
                    continue;
                row.topic   = v["topic"]["value"].str();
                row.purpose = v["purpose"]["value"].str();
                row.members = v["num_members"].integer();
                row.member  = v["is_member"].boolean(mine);
                row.peer    = v["user"].str();
                if (row.name.empty() && access.directory) {
                    auto found = access.directory->rooms.find(id);
                    if (found != access.directory->rooms.end())
                        row.name = found->second.name;
                }
                if (resource && !row.name.empty() && row.name.front() != '#' &&
                    row.name.front() != '@')
                    row.name.insert(
                        row.name.begin(), row.type == "im" || row.type == "mpim" ? '@' : '#'
                    );
                if (!query.empty() && !str::iequals(row.id, query) &&
                    !(listHas(targets, "name") && matches(row.name, query)) &&
                    !(listHas(targets, "topic") && matches(row.topic, query)) &&
                    !(listHas(targets, "purpose") && matches(row.purpose, query)))
                    continue;
            }
            rows.push_back(std::move(row));
        }
        cursor = doc.root()["response_metadata"]["next_cursor"].str();
        if (cursor.empty())
            break;
        if (!cursors.insert(cursor).second)
            return failure(r, 16, "invalid_pagination");
    }
    std::sort(rows.begin(), rows.end(), [&](const DirectoryRow &a, const DirectoryRow &b) {
        if (people && !resource) {
            if (a.rank != b.rank)
                return a.rank < b.rank;
            if (a.name != b.name)
                return a.name < b.name;
        }
        if (sort == "popularity" && a.members != b.members)
            return a.members > b.members;
        if (sort == "name" && !str::iequals(a.name, b.name))
            return str::asciiLower(a.name) < str::asciiLower(b.name);
        return a.id < b.id;
    });
    W out;
    out.beginObject().key(people ? "users" : "channels").beginArray();
    size_t end = std::min(rows.size(), size_t(offset) + size_t(limit));
    for (size_t i = size_t(offset); i < end; ++i) {
        const auto &v = rows[i];
        out.beginObject().key("id").value(v.id).key("name").value(v.name);
        if (people)
            out.key("real_name")
                .value(v.real)
                .key("display_name")
                .value(v.display)
                .key("email")
                .value(v.email)
                .key("title")
                .value(v.title)
                .key("dm_channel_id")
                .value(v.dm);
        else {
            out.key("topic")
                .value(v.topic)
                .key("purpose")
                .value(v.purpose)
                .key("member_count")
                .value(v.members);
            if (!resource)
                out.key("type")
                    .value(v.type)
                    .key("is_member")
                    .value(v.member)
                    .key("num_members")
                    .value(v.members)
                    .key("user")
                    .value(v.peer);
        }
        out.endObject();
    }
    out.endArray().key("next_cursor").value(end < rows.size() ? "o:" + std::to_string(end) : "");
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
        if (!exactMessage(m, ref.conv, ref.ts, ref.threadTs))
            continue;
        out.beginObject();
        message(out, m, ref.conv, ref.host);
        out.endObject();
        ++matched;
        break;
    }
    out.endArray().key("next_cursor").value("").key("total").value(matched);
    return finish(r, out);
}

std::string
searchQuery(V r, const CatalogDirectory *d, std::string &why, std::string &fallbackChannel) {
    std::string query(str::trim(r["query"].str()));
    const auto  clause = [&](S name, S value) {
        if (!query.empty())
            query += ' ';
        query += name;
        query += ':';
        query += value;
    };
    for (S key : {"filter_in_channel", "filter_in_im_or_mpim"}) {
        const S value = str::trim(r[key].str());
        if (value.empty())
            continue;
        if (fallbackChannel.empty()) {
            if (validId(value, "CGD"))
                fallbackChannel = value;
            else if (d) {
                auto label = value;
                if (label.starts_with("#") || label.starts_with("@"))
                    label.remove_prefix(1);
                for (const auto &[id, room] : d->rooms) {
                    S name = room.name;
                    if (name.starts_with("#") || name.starts_with("@"))
                        name.remove_prefix(1);
                    const bool direct = room.unreadType == "dm" || room.unreadType == "group_dm";
                    if (direct == (key == "filter_in_im_or_mpim") && str::iequals(name, label)) {
                        fallbackChannel = id;
                        break;
                    }
                }
            }
        }
        if (d && validId(value, "CGD")) {
            auto room = d->rooms.find(value);
            if (room != d->rooms.end() && !room->second.name.empty() &&
                (key == "filter_in_channel" || room->second.name.starts_with("@"))) {
                const auto &name = room->second.name;
                clause(
                    "in", key == "filter_in_channel" && !name.starts_with("#") ? "#" + name : name
                );
                continue;
            }
            clause("in", "<#" + std::string(value) + ">");
        } else
            clause("in", value);
    }
    for (const auto &[field, name] :
         {std::pair<S, S>{"filter_users_with", "with"}, {"filter_users_from", "from"}}) {
        S value = str::trim(r[field].str());
        if (value.empty())
            continue;
        if (value.starts_with("<@") && value.ends_with(">"))
            value = value.substr(2, value.size() - 3);
        if (value.starts_with("@"))
            value.remove_prefix(1);
        if (!validId(value, "UW")) {
            if (!d) {
                why = "unknown_user";
                return {};
            }
            auto i = d->handles.find(str::asciiLower(value));
            if (i == d->handles.end()) {
                why = "unknown_user";
                return {};
            }
            value = i->second;
        }
        clause(name, "<@" + std::string(value) + ">");
    }
    for (const auto &[field, name] :
         {std::pair<S, S>{"filter_date_before", "before"},
          {"filter_date_after", "after"},
          {"filter_date_on", "on"},
          {"filter_date_during", "during"}}) {
        S value = str::trim(r[field].str());
        if (value.empty())
            continue;
        if (str::iequals(value, "today") || str::iequals(value, "yesterday")) {
            using namespace std::chrono;
            auto day = floor<days>(system_clock::now());
            if (str::iequals(value, "yesterday"))
                day -= days{1};
            const year_month_day date(day);
            char                 buf[24];
            std::snprintf(
                buf,
                sizeof(buf),
                "%04d-%02u-%02u",
                int(date.year()),
                unsigned(date.month()),
                unsigned(date.day())
            );
            clause(name, buf);
        } else
            clause(name, value);
    }
    if (r["filter_threads_only"].boolean())
        clause("is", "thread");
    if (query.empty())
        why = "query_required";
    return query;
}

Result numbered(V r, const Operation &op, Calls &call, const CatalogAccess &access) {
    const bool search = op.name == "search";
    const int  page   = indexOf(r["cursor"].str(), 'p', 1);
    if (page < 1)
        return failure(r, 2, "query_or_cursor_invalid");
    std::string query, fallbackChannel;
    if (search) {
        std::string why;
        query = searchQuery(r, access.directory.get(), why, fallbackChannel);
        if (!why.empty())
            return failure(r, 2, why);
        const auto ref = mrkdwn::parseMessageLink(query);
        if (ref.valid() && (ref.host == "slack.com" || ref.host.ends_with(".slack.com")) &&
            validId(ref.conv, "CGD") && validTs(ref.ts) &&
            (ref.threadTs.empty() || validTs(ref.threadTs)))
            return searchPermalink(r, ref, call);
    }
    std::string form;
    addParam(form, "page", std::to_string(page));
    addParam(form, "count", std::to_string(r["limit"].integer(search ? 20 : 30)));
    if (search) {
        addParam(form, "query", query);
        addParam(form, "sort", "timestamp");
        addParam(form, "sort_dir", "desc");
    } else {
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
            message(out, row, fallbackChannel, call.workspaceHost);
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
    addParam(form, "include_count", r["include_count"].boolean(true) ? "true" : "false");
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
        copy(out, group, {"id", "name", "handle", "description", "date_delete", "is_external"});
        if (r["include_count"].boolean(true))
            copy(out, group, {"user_count"});
        if (members)
            copy(out, group, {"users"});
        out.endObject();
        ++n;
    }
    out.endArray().key("next_cursor").value(next);
    return finish(r, out);
}

Result saved(V r, Calls &call, const CatalogAccess &access) {
    const auto filter = r["type"].str("saved");
    if (!containsWord("saved completed archived", filter))
        return failure(r, 2, "invalid_saved_filter");
    std::string form;
    addParam(form, "filter", filter);
    addParam(form, "include_tombstones", "true");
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
        copy(
            out,
            row,
            {"item_id",
             "item_type",
             "ts",
             "thread_ts",
             "state",
             "date_due",
             "date_created",
             "is_tombstone"}
        );
        const auto id = row["item_id"].str(), ts = row["ts"].str();
        if (validId(id, "CGD")) {
            std::string label(id);
            if (access.directory) {
                auto known = access.directory->rooms.find(id);
                if (known != access.directory->rooms.end() && !known->second.name.empty()) {
                    label = known->second.name;
                    if (label.front() != '@' && label.front() != '#')
                        label.insert(
                            label.begin(),
                            (known->second.unreadType == "dm" ||
                             known->second.unreadType == "group_dm")
                                ? '@'
                                : '#'
                        );
                }
            }
            out.key("channel").value(id).key("channel_name").value(label);
        }
        if (r["include_messages"].boolean() && row["item_type"].str("message") == "message" &&
            validId(id, "CGD") && validTs(ts)) {
            auto           embedded = row["message"];
            json::Document history;
            const auto     parent = row["thread_ts"].str();
            if (!exactMessage(embedded, id, ts, parent)) {
                auto query = net::formEncode(
                    {{"channel", std::string(id)},
                     {"oldest", std::string(ts)},
                     {"latest", std::string(ts)},
                     {"inclusive", "true"},
                     {"limit", "1"}}
                );
                if (!parent.empty() && validTs(parent))
                    addParam(query, "ts", parent);
                auto why =
                    parent.empty() || validTs(parent)
                        ? call(
                              parent.empty() ? "conversations.history" : "conversations.replies",
                              std::move(query),
                              history
                          )
                        : std::string("invalid_thread");
                if (!why.empty())
                    out.key("message_error").value(why);
                embedded = {};
                for (auto m : history.root()["messages"])
                    if (exactMessage(m, id, ts, parent)) {
                        embedded = m;
                        break;
                    }
            }
            if (embedded.isObject()) {
                out.key("message").beginObject();
                message(out, embedded, id, call.workspaceHost);
                out.endObject();
            }
            const S    threadRoot = embedded["thread_ts"].str(row["thread_ts"].str());
            const bool threaded   = validTs(threadRoot) ||
                                    (embedded.isObject() && embedded["reply_count"].integer() > 0);
            const int  maximum    = int(r["max_messages"].integer(5));
            if (threaded && maximum > 1) {
                std::string query;
                addParam(query, "channel", id);
                addParam(query, "ts", validTs(threadRoot) ? threadRoot : ts);
                addParam(query, "limit", std::to_string(maximum));
                json::Document replies;
                auto           why = call("conversations.replies", std::move(query), replies);
                if (!why.empty() || !replies.root()["messages"].isArray())
                    out.key("thread_error").value(why.empty() ? "malformed_thread" : why);
                else {
                    out.key("messages").beginArray();
                    int emitted = 0;
                    for (auto msg : replies.root()["messages"]) {
                        if (emitted == maximum)
                            break;
                        if (!validTs(msg["ts"].str()) ||
                            !exactMessage(
                                msg, id, msg["ts"].str(), validTs(threadRoot) ? threadRoot : ts
                            ))
                            continue;
                        out.beginObject();
                        message(out, msg, id, call.workspaceHost);
                        out.endObject();
                        ++emitted;
                    }
                    out.endArray();
                }
            }
        }
        out.endObject();
    }
    out.endArray().key("next_cursor").value(doc.root()["response_metadata"]["next_cursor"].str());
    return finish(r, out);
}

Result cachedUnreads(V r, const CatalogAccess &access) {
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
    out.endArray().key("next_cursor").value(next).key("source").value("memory");
    return finish(r, out);
}

int unreadPriority(S kind) {
    if (kind == "dm")
        return 0;
    if (kind == "group_dm")
        return 1;
    if (kind == "partner")
        return 2;
    return 3;
}

Result unreads(V r, Calls &call, const CatalogAccess &access) {
    const int offset = indexOf(r["cursor"].str(), 'o', 0);
    if (offset < 0)
        return failure(r, 2, "invalid_cursor");
    S types = r["types"].str("all");
    if (!str::iequals(types, "all"))
        for (S type : str::split(types, ','))
            if (!containsWord("dm group_dm partner internal", str::asciiLower(str::trim(type))))
                return failure(r, 2, "invalid_unread_type");
    // Requests from older embedded callers can supply only a pre-built snapshot.
    // The desktop supplies its signed-in directory and queries Slack for current counts.
    if (!access.directory && !access.unreads.empty())
        return cachedUnreads(r, access);
    json::Document counts;
    if (auto why = call("client.counts", {}, counts); !why.empty())
        return failure(r, 16, why);
    const auto root = counts.root();
    if (!root["ims"].isArray() && !root["mpims"].isArray() && !root["channels"].isArray())
        return failure(r, 16, "malformed_unreads");
    std::set<std::string, std::less<>> muted;
    if (!r["include_muted"].boolean()) {
        json::Document prefs, encoded;
        if (auto why = call("users.prefs.get", {}, prefs); !why.empty())
            return failure(r, 16, why);
        auto settings = prefs.root()["prefs"]["all_notifications_prefs"];
        if (settings.isString()) {
            if (!encoded.parse(settings.str(), nullptr))
                return failure(r, 16, "malformed_mute_preferences");
            settings = encoded.root();
        }
        if (!prefs.root()["prefs"].isObject() || (settings.exists() && !settings.isObject()))
            return failure(r, 16, "malformed_mute_preferences");
        for (auto kv : settings["channels"])
            if (kv["muted"].boolean())
                muted.emplace(kv.key());
        for (auto id : str::split(prefs.root()["prefs"]["muted_channels"].str(), ','))
            if (!id.empty())
                muted.emplace(id);
    }
    struct Row {
        V           entry;
        S           id;
        std::string name, kind;
        bool        muted;
    };
    std::vector<Row> rows;
    std::set<S>      seen;
    for (S section : {"ims", "mpims", "channels"}) {
        for (auto entry : root[section]) {
            const S id = entry["id"].str();
            if (!validId(id, "CDG") || !seen.insert(id).second)
                continue;
            if ((!entry["has_unreads"].boolean() || r["mentions_only"].boolean()) &&
                entry["mention_count"].integer() <= 0)
                continue;
            std::string kind = section == "ims"     ? "dm"
                               : section == "mpims" ? "group_dm"
                                                    : "internal";
            std::string name(id);
            bool        isMuted = muted.contains(id);
            if (access.directory) {
                auto found = access.directory->rooms.find(id);
                if (found != access.directory->rooms.end()) {
                    if (section == "channels")
                        kind = found->second.unreadType;
                    if (!found->second.name.empty()) {
                        name = found->second.name;
                        if (!name.starts_with("#") && !name.starts_with("@"))
                            name.insert(0, (kind == "dm" || kind == "group_dm") ? "@" : "#");
                    }
                    // For include-muted reads, avoid an extra preferences request just for the
                    // label.
                    if (r["include_muted"].boolean())
                        isMuted = found->second.muted;
                }
            }
            if ((!r["include_muted"].boolean() && isMuted) ||
                (!str::iequals(types, "all") && !listHas(types, kind)))
                continue;
            rows.push_back({entry, id, std::move(name), std::move(kind), isMuted});
        }
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) {
        auto pa = unreadPriority(a.kind), pb = unreadPriority(b.kind);
        if (pa != pb)
            return pa < pb;
        auto ma = a.entry["mention_count"].integer(), mb = b.entry["mention_count"].integer();
        if (ma != mb)
            return ma > mb;
        auto ta = model::parseTs(a.entry["latest"].str()),
             tb = model::parseTs(b.entry["latest"].str());
        return ta != tb ? ta > tb : a.id < b.id;
    });
    const auto end =
        std::min(rows.size(), size_t(offset) + std::min<size_t>(50, r["limit"].integer(50)));
    const int maximum = int(r["max_messages"].integer(10));
    W         out;
    out.beginObject().key("channels").beginArray();
    for (size_t i = size_t(offset); i < end; ++i) {
        const auto &v = rows[i];
        out.beginObject()
            .key("id")
            .value(v.id)
            .key("name")
            .value(v.name)
            .key("type")
            .value(v.kind)
            .key("muted")
            .value(v.muted)
            .key("mentions")
            .value(v.entry["mention_count"].integer())
            .key("has_unreads")
            .value(v.entry["has_unreads"].boolean());
        if (v.entry["unread_count"].isInt())
            out.key("unread").value(v.entry["unread_count"]);
        copy(out, v.entry, {"last_read", "latest"});
        if (r["include_messages"].boolean()) {
            std::string form;
            addParam(form, "channel", v.id);
            addParam(form, "limit", std::to_string(maximum));
            const S oldest = v.entry["last_read"].str();
            if (!oldest.empty()) {
                addParam(form, "oldest", oldest);
                addParam(form, "inclusive", "false");
            }
            json::Document history;
            auto           why = call("conversations.history", std::move(form), history);
            if (!why.empty() || !history.root()["messages"].isArray())
                out.key("message_error").value(why.empty() ? "malformed_history" : why);
            else {
                out.key("messages").beginArray();
                int emitted = 0;
                for (auto m : history.root()["messages"]) {
                    if (emitted == maximum)
                        break;
                    const S ts = m["ts"].str();
                    if (!validTs(ts) || !exactMessage(m, v.id, ts) ||
                        (!oldest.empty() && model::parseTs(ts) <= model::parseTs(oldest)))
                        continue;
                    out.beginObject();
                    message(out, m, v.id, call.workspaceHost);
                    out.endObject();
                    ++emitted;
                }
                out.endArray();
            }
        }
        out.endObject();
    }
    out.endArray()
        .key("next_cursor")
        .value(end < rows.size() ? "o:" + std::to_string(end) : "")
        .key("source")
        .value("slack");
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

Result writeAction(V r, const Operation &op, S user, Calls &call, bool enterprise) {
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
        if (action == "channel mark" && !ts.empty())
            addParam(form, "ts", ts);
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
    if (action == "channel mark" && ts.empty()) {
        json::Document history;
        std::string    query;
        addParam(query, "channel", channel);
        addParam(query, "limit", "1");
        if (auto why = call("conversations.history", std::move(query), history); !why.empty())
            return failure(r, 30, why);
        const auto messages = history.root()["messages"];
        if (!messages.isArray())
            return failure(r, 30, "malformed_history");
        if (!messages.size()) {
            out.key("changed").value(false);
            return finish(r, out);
        }
        S newest = messages[0]["ts"].str();
        if (!validTs(newest))
            return failure(r, 30, "invalid_mark_timestamp");
        addParam(form, "ts", newest);
        out.key("ts").value(newest);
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
    std::string    error;
    if (action == "channel leave" && enterprise) {
        // Grid supports the Web client's leave form. Retry plain only after
        // Slack definitively rejects those arguments, never after an uncertain write.
        auto gridForm = form;
        addParam(gridForm, "_x_reason", "channel-leave");
        addParam(gridForm, "_x_mode", "online");
        addParam(gridForm, "_x_sonic", "true");
        addParam(gridForm, "_x_app_name", "client");
        error                  = call(op.method, std::move(gridForm), response);
        const bool unsupported = !response.root()["ok"].boolean(true) &&
                                 (error == "invalid_arguments" || error == "invalid_arg_name" ||
                                  error == "invalid_form_data");
        if (unsupported) {
            response = {};
            error    = call(op.method, std::move(form), response);
        }
    } else
        error = call(op.method, std::move(form), response);
    const auto &e = error;
    if (!e.empty()) {
        // Slack's explicit rejection is definitive. A transport failure after
        // dispatch must not cause a retry of an operation that may have landed.
        const bool rejected = response.root()["ok"].isBool() && !response.root()["ok"].boolean();
        return finish(r, out, rejected || e == "ratelimited" ? 30 : 31, e);
    }
    if (!response.root()["ok"].boolean())
        return finish(r, out, 32, "missing_acknowledgement");
    if (action == "channel join") {
        const auto joined = response.root()["channel"];
        if (joined.has("id") && joined["id"].str() != channel)
            return finish(r, out, 32, "channel_identity_unverified");
        out.key("name").value(joined["name"].str());
    } else if (action == "channel leave")
        out.key("not_in_channel").value(response.root()["not_in_channel"].boolean());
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
        if (!id.empty()) {
            out.key("group_id").value(id).key("usergroup").beginObject();
            copy(
                out,
                response.root()["usergroup"],
                {"id",
                 "name",
                 "handle",
                 "description",
                 "user_count",
                 "users",
                 "is_external",
                 "date_delete"}
            );
            out.endObject();
        }
    }
    return finish(r, out);
}

} // namespace

void writeMessageDetails(json::Writer &out, json::Value message, S channel, S workspaceHost) {
    const auto user = message["user_profile"], bot = message["bot_profile"];
    const auto username = message["username"].str(user["name"].str(user["display_name"].str()));
    if (!username.empty())
        out.key("username").value(username);
    if (user["real_name"].isString())
        out.key("real_name").value(user["real_name"].str());
    const auto botName = bot["name"].str(message["bot_id"].str().empty() ? S{} : username);
    if (!botName.empty())
        out.key("bot_name").value(botName);
    if (message["subtype"].isString())
        out.key("subtype").value(message["subtype"].str());
    const auto ts = message["ts"].str(), thread = message["thread_ts"].str();
    if (validId(channel, "CDG") && validTs(ts)) {
        const auto ref = mrkdwn::parseMessageLink(message["permalink"].str());
        if (workspaceHost.empty() && ref.conv == channel && ref.ts == ts &&
            (ref.host == "slack.com" || ref.host.ends_with(".slack.com")))
            workspaceHost = ref.host;
        if (!workspaceHost.empty())
            out.key("permalink")
                .value(
                    mrkdwn::messagePermalink(
                        {std::string(workspaceHost),
                         std::string(channel),
                         std::string(ts),
                         validTs(thread) && thread != ts ? std::string(thread) : std::string(),
                         {}}
                    )
                );
    }
    out.key("reactions").beginArray();
    for (const auto reaction : message["reactions"]) {
        const auto name = reaction["name"].str();
        if (!name.empty() && reaction["count"].integer(-1) >= 0)
            out.beginObject()
                .key("name")
                .value(name)
                .key("count")
                .value(reaction["count"].integer())
                .endObject();
    }
    out.endArray();
    MessageFiles files;
    for (V f : message["files"])
        files.addSlack(f);
    files.addSlack(message["file"]);
    for (V a : message["attachments"]) {
        for (V f : a["files"])
            files.addSlack(f);
        files.blockFiles(a["blocks"]);
    }
    files.blockFiles(message["blocks"]);
    files.write(out);
}

namespace {
void withAuthorNames(W &out, V node, const model::Store &store) {
    if (node.isArray()) {
        out.beginArray();
        for (V row : node)
            withAuthorNames(out, row, store);
        out.endArray();
        return;
    }
    if (!node.isObject()) {
        out.value(node);
        return;
    }
    out.beginObject();
    for (V field : node) {
        out.key(field.key());
        if (field.key() == "messages" || field.key() == "message" || field.key() == "items" ||
            field.key() == "channels")
            withAuthorNames(out, field, store);
        else
            out.value(field);
    }
    if (node["ts"].isString() && node.has("files")) {
        auto id = node["user_id"].str();
        if (id.empty())
            id = node["bot_id"].str();
        const auto ref = store.findUser(id);
        if (ref != model::kNoUser) {
            const auto &user = store.user(ref);
            const auto &real = user.realName.empty() ? user.profileName : user.realName;
            if (!node.has("username") && !user.name.empty())
                out.key("username").value(user.name);
            if (!node.has("real_name") && !real.empty())
                out.key("real_name").value(real);
            if (!node.has("bot_name") && user.bot && !user.name.empty())
                out.key("bot_name").value(user.name);
        }
    }
    out.endObject();
}
} // namespace

void resolveMessageAuthors(Result &result, const model::Store &store) {
    if (result.code || !store.userCount())
        return;
    json::Document response;
    if (!response.parse(result.json))
        return;
    W out;
    withAuthorNames(out, response.root(), store);
    result.json = out.take();
}

bool needsCatalogDirectory(json::Value r) {
    const auto action = r["action"].str();
    return action == "search" || action == "unreads" || action == "saved list" ||
           action == "users search" || action.starts_with("directory ") ||
           action.starts_with("channels ");
}

std::shared_ptr<const CatalogDirectory> snapshotCatalogDirectory(const model::Store &store) {
    auto directory = std::make_shared<CatalogDirectory>();
    for (model::UserRef i = 0; i < store.userCount(); ++i) {
        const auto &u = store.user(i);
        if (!u.name.empty() && !u.deleted)
            directory->handles.emplace(str::asciiLower(u.name), u.id);
    }
    for (model::ConvRef i = 0; i < store.conversationCount(); ++i) {
        const auto &c    = store.conversation(i);
        std::string type = c.kind == model::ConvKind::Dm      ? "dm"
                           : c.kind == model::ConvKind::Group ? "group_dm"
                           : c.extShared                      ? "partner"
                                                              : "internal";
        const auto &peer = store.user(c.dmUser);
        if (c.kind == model::ConvKind::Dm && !peer.id.empty())
            directory->direct.emplace(peer.id, c.id);
        const std::string label = c.kind == model::ConvKind::Dm && !peer.name.empty()
                                      ? "@" + peer.name
                                  : c.name.empty() ? store.displayName(i)
                                                   : c.name;
        directory->rooms.emplace(c.id, CatalogDirectory::Room{label, std::move(type), c.muted});
    }
    return directory;
}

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
                    .value(S(it->text).substr(0, utf8::truncateAt(it->text, 2048)));
                const auto &author = store.user(it->user);
                out.key("user_id").value(author.id);
                if (!author.name.empty())
                    out.key("username").value(author.name);
                if (!author.realName.empty())
                    out.key("real_name").value(author.realName);
                if (!it->subtype().empty())
                    out.key("subtype").value(it->subtype());
                if (it->extra && !it->extra->botName.empty())
                    out.key("bot_name").value(it->extra->botName);
                out.key("permalink").value(store.permalink(i, it->ts, it->threadTs));
                out.key("reactions").beginArray();
                for (const auto &reaction : it->reactions)
                    out.beginObject()
                        .key("name")
                        .value(reaction.name)
                        .key("count")
                        .value(int64_t(reaction.count))
                        .endObject();
                out.endArray();
                MessageFiles files;
                const auto   add = [&](const model::File &f) {
                    const bool stub = f.name.empty() && f.title.empty() && f.mime.empty();
                    files.add({f.id, f.name, f.title, f.mime, stub && !f.size ? -1 : f.size});
                };
                for (const auto &f : it->files())
                    add(f);
                for (const auto &a : it->attachments())
                    for (const auto &f : a.files)
                        add(f);
                files.write(out);
                out.endObject();
                ++count;
            }
            out.endArray();
        }
        out.endObject();
    }
    return out.endArray().take();
}

Result executeCatalog(
    json::Value          r,
    const Call          &api,
    std::string_view     user,
    const CatalogAccess &access,
    S                    workspaceHost,
    bool                 enterprise
) {
    const auto *op = lookup(r["action"].str());
    if (!op || !validFields(*op, r) || !validId(user, "UW"))
        return failure(r, 2, "invalid_catalog_request");
    Calls call(api, workspaceHost);
    if (op->writes)
        return writeAction(r, *op, user, call, enterprise);
    if (op->name.starts_with("channels ") || op->name == "users search" ||
        op->name.starts_with("directory "))
        return directories(r, *op, call, user, access);
    if (op->name == "search" || op->name == "files list")
        return numbered(r, *op, call, access);
    if (op->name.starts_with("groups "))
        return groups(r, *op, call, user);
    if (op->name == "unreads")
        return unreads(r, call, access);
    if (op->name == "saved list")
        return saved(r, call, access);
    if (!r.has("file"))
        return failure(r, 2, "file_id_required");
    const std::string file(r["file"].str());
    if (op->name == "files download") {
        if (!access.downloadFile)
            return failure(r, 16, "file_download_unavailable");
        const bool     binary = r["binary"].boolean();
        auto           result = access.downloadFile(file, 15000, binary);
        json::Document returned;
        if (!returned.parse(result.json, nullptr) || !returned.root().isObject())
            return failure(r, 16, "invalid_download_result");
        W out;
        out.beginObject();
        if (result.code)
            return finish(r, out, result.code, returned.root()["reason"].str("download_failed"));
        if (returned.root()["id"].str() != file)
            return failure(r, 16, "file_identity_mismatch");
        if (binary ? returned.root()["transfer"].str() != "spool"
                   : !returned.root()["data_base64"].isString())
            return failure(r, 16, "invalid_download_result");
        copy(out, returned.root(), {"id", "name", "mime", "size"});
        copy(out, returned.root(), {binary ? "transfer" : "data_base64"});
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
    FileBody(size_t size, std::shared_ptr<AttachmentSpool> target)
        : spool(std::move(target)), _size(size) {
        streamBody   = true;
        streamErrors = bool(spool);
    }
    bool body(const char *chunk, size_t count) override {
        if (count > _size - received) {
            exceeded = true;
            return false;
        }
        if (spool) {
            if (!spool->write(chunk, count)) {
                writeFailed = true;
                return false;
            }
        } else {
            bytes.append(chunk, count);
        }
        received += count;
        return true;
    }
    std::shared_ptr<AttachmentSpool> spool;
    std::string bytes; // used only by explicitly requested base64 and legacy clients
    size_t      received = 0;
    bool        exceeded = false, writeFailed = false;

private:
    size_t _size;
};

} // namespace

void fetchCatalogFile(
    json::Value            file,
    std::string_view       id,
    int                    timeoutMs,
    const CatalogFetch    &fetch,
    prim::Fn<bool()>       fileAllowed,
    prim::Fn<void(Result)> done,
    OpenAttachment         openAttachment
) {
    if (!validId(id, "F") || file["id"].str() != id)
        return done(error(16, "file_identity_mismatch"));
    if (!fileAllowed || !fileAllowed())
        return done(error(30, "local_file_permission_required"));
    if (!file["size"].isInt() || file["size"].integer() < 0 ||
        file["size"].integer() > int64_t(fileLimit))
        return done(error(16, "file_size_unavailable_or_too_large"));
    const S url = file["url_private_download"].str(file["url_private"].str());
    if (!fileLocation(url, id) || file["is_external"].boolean())
        return done(error(16, "unrecognized_private_file_location"));
    if (timeoutMs <= 0)
        return done(error(15, "timeout"));
    const size_t size = size_t(file["size"].integer());
    auto         spool = openAttachment ? openAttachment() : nullptr;
    if (openAttachment && !spool)
        return done(error(16, "file_spool_unavailable"));
    auto         sink = std::make_shared<FileBody>(size, std::move(spool));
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
         fileAllowed = std::move(fileAllowed),
         done        = std::move(done)](net::Response response) {
            if (!fileAllowed())
                return done(error(30, "local_file_permission_required"));
            if (sink->exceeded)
                return done(error(16, "file_size_mismatch"));
            if (sink->writeFailed)
                return done(error(16, "file_spool_write_failed"));
            if (response.status != 200 || !response.error.empty())
                return done(error(16, "file_download_failed"));
            if (sink->received != size)
                return done(error(16, "file_size_mismatch"));
            const auto length   = str::trim(response.header("Content-Length"));
            const auto encoding = str::trim(response.header("Content-Encoding"));
            if (!length.empty() && (encoding.empty() || str::iequals(encoding, "identity"))) {
                uint64_t declared = 0;
                const auto [end, ec] =
                    std::from_chars(length.data(), length.data() + length.size(), declared);
                if (ec != std::errc{} || end != length.data() + length.size() || declared != size)
                    return done(error(16, "file_size_mismatch"));
            }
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
                .value(int64_t(size));
            if (sink->spool) {
                if (!sink->spool->commit())
                    return done(error(16, "file_spool_commit_failed"));
                out.key("transfer").value("spool");
            } else {
                out.key("data_base64").value(crypto::base64(sink->bytes));
            }
            done({0, out.endObject().take()});
        }
    );
}

void startCatalogDownload(
    slack::SlackBackend        &backend,
    std::string                 fileId,
    int                         timeoutMs,
    prim::Fn<bool()>            active,
    prim::Fn<bool(json::Value)> fileAllowed,
    prim::Fn<void(Result)>      done,
    OpenAttachment              openAttachment
) {
    if (!fileAllowed)
        return done(error(30, "local_file_permission_required"));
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
         fileId         = std::move(fileId),
         active         = std::move(active),
         openAttachment = std::move(openAttachment),
         fileAllowed    = std::move(fileAllowed),
         done           = std::move(done)](json::Document doc, std::string why) {
            if (!*alive || !active())
                return done(error(15, "cancelled"));
            if (!why.empty())
                return done(error(16, why));
            auto       metadata = std::make_shared<json::Document>(std::move(doc));
            const auto file     = metadata->root()["file"];
            // Credentials are attached only when the fixed file ID and Slack
            // download URL have matched. A 3xx never gets a second request.
            auto       fetch = [&backend](net::Request req, prim::Fn<void(net::Response)> reply) {
                slack::addAuthHeaders(req.headers, backend.auth());
                backend.client().send(std::move(req), std::move(reply));
            };
            fetchCatalogFile(
                file,
                fileId,
                int(until - base::monotonicMs()),
                fetch,
                [metadata, fileAllowed, alive, active] {
                    return *alive && active() && fileAllowed(metadata->root()["file"]);
                },
                [alive, active, done = std::move(done)](Result result) {
                    if (!*alive || !active())
                        return done(error(15, "cancelled"));
                    done(std::move(result));
                },
                std::move(openAttachment)
            );
        }
    );
}

} // namespace agent_cli

#include "app/agent_cli_client/cache.h"
#include "app/agent_cli_client/unicode.h"
#include "app/agent_cli_client/environment.h"

#include "app/cache/workspace_format.h"
#include "base/file.h"
#include "base/process.h"
#include "base/str.h"
#include "base/utf8.h"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <map>
#include <set>

namespace cli {
namespace {

using View = std::string_view;
using json::Value;
using json::Writer;

struct Options {
    View   command, query, workspace, conversation, thread;
    bool   stale = false, activity = false, navigate = false;
    size_t limit = 20;
};

bool digits(View text) {
    return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
}

int64_t timestamp(View text) {
    const size_t dot = text.find('.');
    if (dot < 9 || dot > 11 || text.size() != dot + 7 || !digits(text.substr(0, dot)) ||
        !digits(text.substr(dot + 1)))
        return 0;
    int64_t seconds = 0, micros = 0;
    std::from_chars(text.data(), text.data() + dot, seconds);
    std::from_chars(text.data() + dot + 1, text.data() + text.size(), micros);
    return seconds * 1000000 + micros;
}

std::string stamp(int64_t value) {
    auto seconds = value / 1000000;
    auto micros  = value % 1000000;
    if (micros < 0) {
        --seconds;
        micros += 1000000;
    }
    return std::to_string(seconds) + "." + std::to_string(micros + 1000000).substr(1);
}

std::optional<Options> parseOptions(const Args &args) {
    if (args.empty() || (args[0] != "find" && args[0] != "read" && args[0] != "search" &&
                         args[0] != "status" && args[0] != "open"))
        return {};
    Options out{.command = args[0]};
    bool    positional = false, optionsDone = false;
    for (size_t i = 1; i < args.size(); ++i) {
        const View word = args[i];
        if (!optionsDone && word == "--") {
            optionsDone = true;
            continue;
        }
        if (optionsDone || word.empty() || word.front() != '-') {
            if (positional)
                return {};
            out.query  = word;
            positional = true;
            continue;
        }
        if (word == "--change-operator-view" && out.command == "open") {
            out.navigate = true;
            continue;
        }
        if (word == "--allow-stale" && out.command != "status" && out.command != "open") {
            out.stale = true;
            continue;
        }
        if (word == "--include-activity" && out.command == "read") {
            out.activity = true;
            continue;
        }
        const auto eq  = word.find('=');
        const View key = word.substr(0, eq);
        if (eq == View::npos &&
            (i + 1 == args.size() || (args[i + 1] != "-" && args[i + 1].starts_with('-'))))
            return {};
        const View value = eq == View::npos ? View(args[++i]) : word.substr(eq + 1);
        if (key == "--workspace")
            out.workspace = value;
        else if (key == "--thread" && out.command == "read" && timestamp(value))
            out.thread = value;
        else if (key == "--in" && out.command == "search")
            out.conversation = value;
        else if (key == "--limit" && out.command != "find") {
            const auto count =
                std::from_chars(value.data(), value.data() + value.size(), out.limit);
            if (count.ec != std::errc{} || count.ptr != value.data() + value.size() || !out.limit)
                return {};
        } else
            return {};
    }
    if ((!positional && out.command != "search" && out.command != "status") ||
        (positional && out.command == "status"))
        return {};
    return out;
}

bool slackHost(View host) {
    constexpr View suffix = ".slack.com";
    if (!host.ends_with(suffix) || host.size() == suffix.size())
        return false;
    host.remove_suffix(suffix.size());
    return std::ranges::all_of(host, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    });
}

struct Workspace {
    std::string id, host, name, path;
    void        write(Writer &w) const {
        w.beginObject()
            .key("id")
            .value(id)
            .key("host")
            .value(host)
            .key("name")
            .value(name)
            .endObject();
    }
};

Reply rejection(int code, View reason, View hint) {
    Writer w;
    w.beginObject().key("error").value(reason).key("hint").value(hint).endObject();
    return {code, w.take()};
}

std::optional<Reply> listWorkspaces(const std::string &root, std::vector<Workspace> &workspaces) {
    std::vector<file::DirEntry> entries;
    file::listDir(root, &entries);
    std::ranges::sort(entries, {}, &file::DirEntry::name);
    for (const auto &entry : entries) {
        const View name = entry.name;
        if (!entry.isDir || !name.starts_with("slack_") || !validId(name.substr(6), "TE"))
            continue;
        Workspace      team{.id = std::string(name.substr(6)), .path = file::join(root, name)};
        const auto     metadata = file::join(team.path, "workspace.json");
        json::Document doc;
        if (file::exists(metadata)) {
            if (!doc.parseFile(metadata))
                return error(16, "unreadable-local-data");
            const auto record = doc.root();
            if (record["v"].exactInteger() != cache::kVersion || record["id"].str() != team.id ||
                !slackHost(record["host"].str()))
                return error(16, "invalid-cached-workspace");
            team.host = record["host"].str();
            team.name = record["name"].str();
        }
        workspaces.push_back(std::move(team));
    }
    return {};
}

using WorkspaceList = std::vector<const Workspace *>;
std::optional<Reply> selectWorkspace(WorkspaceList &choices, View selector) {
    const auto known = choices;
    if (!selector.empty()) {
        const auto key = casefold(selector);
        auto       exact =
            std::ranges::find_if(choices, [&](const auto *w) { return casefold(w->id) == key; });
        if (exact != choices.end())
            choices = {*exact};
        else
            std::erase_if(choices, [&](const auto *w) {
                const View host = w->host;
                return casefold(w->name) != key && host.substr(0, host.find('.')) != key;
            });
    }
    if (choices.empty() && !selector.empty() && !known.empty()) {
        Writer out;
        out.beginObject().key("error").value("workspace-not-found").key("candidates").beginArray();
        for (const auto *row : known)
            row->write(out);
        return Reply(13, out.endArray().endObject().take());
    }
    if (choices.empty())
        return selector.empty() ? error(12, "no-workspaces") : error(13, "workspace-not-found");
    if (choices.size() == 1)
        return {};
    Writer out;
    out.beginObject().key("error").value("ambiguous-workspace").key("candidates").beginArray();
    for (const auto *row : choices)
        row->write(out);
    out.endArray().endObject();
    return Reply(14, out.take());
}

std::optional<MessageLink> permalink(View input) {
    const auto scheme = input.find("://");
    if (scheme == View::npos || !str::iequals(input.substr(0, scheme), "https") ||
        input.find('#') != View::npos)
        return {};
    input.remove_prefix(scheme + 3);
    const auto slash = input.find('/');
    if (slash == View::npos)
        return {};
    auto authority = input.substr(0, slash);
    if (authority.ends_with(":443"))
        authority.remove_suffix(4);
    MessageLink out{.host = str::asciiLower(authority)};
    if (!slackHost(out.host))
        return {};
    input.remove_prefix(slash);
    const auto q    = input.find('?');
    View       path = input.substr(0, q);
    if (path.ends_with('/'))
        path.remove_suffix(1);
    if (path.starts_with("/client/") && out.host == "app.slack.com") {
        path.remove_prefix(8);
        const auto teamEnd = path.find('/');
        if (teamEnd == View::npos || !validId(path.substr(0, teamEnd), "TE"))
            return {};
        out.team = path.substr(0, teamEnd);
        path.remove_prefix(teamEnd + 1);
    } else if (path.starts_with("/archives/"))
        path.remove_prefix(10);
    else
        return {};
    const auto p = path.find('/');
    if (p == View::npos || !validId(path.substr(0, p), "CDG"))
        return {};
    out.channel      = path.substr(0, p);
    const View token = path.substr(p + 1);
    if (token.size() < 16 || token.size() > 18 || token[0] != 'p' || !digits(token.substr(1)))
        return {};
    std::from_chars(token.data() + 1, token.data() + token.size(), out.target);
    if (q != View::npos) {
        View query     = input.substr(q + 1);
        bool sawThread = false;
        while (!query.empty()) {
            const auto amp  = query.find('&');
            const auto pair = query.substr(0, amp);
            const auto eq   = pair.find('=');
            if (str::percentDecode(pair.substr(0, eq)) == "thread_ts") {
                if (sawThread || eq == View::npos)
                    return {};
                sawThread = true;
                out.root  = timestamp(str::percentDecode(pair.substr(eq + 1)));
                if (!out.root)
                    return {};
            }
            if (amp == View::npos)
                break;
            query.remove_prefix(amp + 1);
        }
    }
    return out;
}

std::optional<Reply>
snapshot(const std::string &path, const char *key, json::Document &doc, bool optional) {
    if (!file::exists(path)) {
        if (optional)
            return {};
        Writer w;
        w.beginObject().key("error").value("not-cached").key("file").value(file::baseName(path));
        return Reply(13, w.endObject().take());
    }
    if (!doc.parseFile(path))
        return error(16, "unreadable-local-data");
    if (doc.root()["v"].exactInteger() != cache::kVersion || !doc.root()[key].isArray()) {
        Writer w;
        w.beginObject()
            .key("error")
            .value("unsupported-cache-format")
            .key("file")
            .value(file::baseName(path));
        return Reply(16, w.endObject().take());
    }
    return {};
}

enum class Kind { Channel, Private, Dm, Group, User };
constexpr View kinds[] = {"channel", "private", "dm", "group", "user"};

struct Entry {
    Kind              kind;
    View              id, name, handle, peer;
    int64_t           flags;
    std::vector<View> dms;
    const Entry      *user = nullptr;

    void write(Writer &w) const {
        w.beginObject().key("kind").value(kinds[size_t(kind)]).key("id").value(id);
        w.key("name").value(name);
        if (kind == Kind::User) {
            w.key("handle").value(handle).key("bot").value(bool(flags & 4));
            w.key("deactivated").value(bool(flags & 32)).key("external").value(bool(flags & 64));
            w.key("dm_ids").beginArray();
            for (auto dm : dms)
                w.value(dm);
            w.endArray();
        } else {
            w.key("externally_shared").value(bool(flags & 8));
            if (kind == Kind::Dm) {
                w.key("peer_id");
                if (peer.empty())
                    w.null();
                else
                    w.value(peer);
                w.key("evidence").value("workspace roster dmUser");
                if (user)
                    w.key("handle").value(handle).key("deactivated").value(bool(user->flags & 32));
            } else
                w.key("member").value(bool(flags & 4));
        }
        w.endObject();
    }
};

class Directory {
public:
    std::optional<Reply> load(const Workspace &team);
    std::optional<Reply> resolve(View query, bool conversation, const Entry *&entry) const;
    const Entry         *user(View id) const {
        const auto found = users.find(id);
        return found == users.end() ? nullptr : found->second;
    }

    std::vector<Entry> people, rooms;

private:
    json::Document          _users, _roster;
    std::map<View, Entry *> users, channels;
};

std::optional<Reply> Directory::load(const Workspace &team) {
    if (auto failure = snapshot(file::join(team.path, "users.json"), "u", _users, true))
        return failure;
    if (auto failure = snapshot(file::join(team.path, "roster.json"), "c", _roster, false))
        return failure;
    const auto rows = _users.root()["u"];
    people.reserve(rows.size());
    for (const auto row : rows) {
        const auto id = row[0].str();
        if (row.size() < 10 || !validId(id, "UW"))
            continue;
        const Entry person{
            .kind   = Kind::User,
            .id     = id,
            .name   = row[2].str(),
            .handle = row[1].str(),
            .flags  = row[9].exactInteger()
        };
        auto [it, inserted] = users.try_emplace(id, nullptr);
        if (inserted) {
            people.push_back(person);
            it->second = &people.back();
        } else
            *it->second = person;
    }
    const auto roster = _roster.root()["c"];
    rooms.reserve(roster.size());
    for (const auto row : roster) {
        const auto id   = row[0].str();
        const auto type = row[3].exactInteger(-1);
        if (row.size() < 12 || !validId(id, "CDG") || type < 0 || type >= int64_t(Kind::User))
            continue;
        Entry entry{
            .kind = Kind(type), .id = id, .name = row[1].str(), .flags = row[11].exactInteger()
        };
        if (entry.kind == Kind::Dm) {
            entry.peer      = row[4].str();
            const auto peer = users.find(entry.peer);
            if (peer != users.end()) {
                entry.user   = peer->second;
                entry.handle = peer->second->handle;
                entry.name   = peer->second->name.empty() ? entry.handle : peer->second->name;
                peer->second->dms.push_back(id);
            }
        }
        auto [it, inserted] = channels.try_emplace(id, nullptr);
        if (inserted) {
            rooms.push_back(entry);
            it->second = &rooms.back();
        } else
            *it->second = entry;
    }
    return {};
}

std::optional<Reply> Directory::resolve(View query, bool conversation, const Entry *&entry) const {
    const std::string key = casefold(str::trim(query));
    if (key.empty())
        return error(2, "empty-query");
    std::vector<const Entry *> hits;
    if (validId(query, "CDGUW")) {
        if (auto channel = channels.find(query); channel != channels.end())
            hits.push_back(channel->second);
        else if (auto *person = user(query))
            hits.push_back(person);
    } else {
        const auto fragment = [&](const Entry &candidate) {
            return casefold(candidate.name).find(key) != std::string::npos ||
                   casefold(candidate.handle).find(key) != std::string::npos;
        };
        if (key.front() != '#')
            for (const auto &person : people)
                if (key.front() == '@' ? casefold(person.handle) == View(key).substr(1)
                                       : fragment(person))
                    hits.push_back(&person);
        if (key.front() != '@')
            for (const auto &room : rooms)
                if (key.front() == '#'
                        ? ((room.kind == Kind::Channel || room.kind == Kind::Private) &&
                           casefold(room.name) == View(key).substr(1))
                        : room.kind != Kind::Dm && fragment(room))
                    hits.push_back(&room);
    }
    if (hits.empty()) {
        // The nearest names, so that the next call can be the right one.
        const auto  bare = View(key).substr(key.front() == '#' || key.front() == '@');
        Writer      w;
        size_t      listed = 0;
        const auto  offer  = [&](char sigil, View shown, View other) {
            if (shown.empty() || listed >= 10 ||
                (casefold(shown).find(bare) == std::string::npos &&
                 casefold(other).find(bare) == std::string::npos))
                return;
            ++listed;
            w.value(std::string(1, sigil) + std::string(shown));
        };
        w.beginObject().key("error").value("not-found").key("candidates").beginArray();
        if (!bare.empty() && !validId(query, "CDGUW")) {
            for (const auto &room : rooms)
                if (room.kind == Kind::Channel || room.kind == Kind::Private)
                    offer('#', room.name, {});
            for (const auto &person : people)
                offer('@', person.handle, person.name);
        }
        return Reply(13, w.endArray().endObject().take());
    }
    if (hits.size() > 1) {
        Writer w;
        w.beginObject().key("error").value("ambiguous").key("candidates").beginArray();
        for (const auto *hit : hits)
            hit->write(w);
        return Reply(14, w.endArray().endObject().take());
    }
    entry = hits[0];
    if (!conversation)
        return {};
    if (entry->kind == Kind::Dm && entry->peer.empty())
        return error(13, "unverified-dm-peer");
    if (entry->kind != Kind::User)
        return {};
    if (entry->dms.empty())
        return error(13, "no-cached-dm");
    if (entry->dms.size() > 1) {
        Writer w;
        w.beginObject().key("error").value("ambiguous-dm").key("candidates").beginArray();
        for (const auto id : entry->dms)
            w.value(id);
        return Reply(14, w.endArray().endObject().take());
    }
    entry = channels.at(entry->dms[0]);
    return {};
}

struct Attachment {
    View    id, name, mime, title;
    int64_t size = -1;

    void write(Writer &w) const {
        w.beginObject().key("id").value(id);
        if (!name.empty())
            w.key("name").value(name);
        if (!mime.empty())
            w.key("mimetype").value(mime);
        if (!title.empty())
            w.key("title").value(title);
        if (size >= 0)
            w.key("size").value(size);
        w.endObject();
    }
};

std::vector<Attachment> attachments(Value extra) {
    std::vector<Attachment> files;
    const auto              add = [&](Value list) {
        if (!list.isArray())
            return;
        for (const auto row : list) {
            const auto id = row[0].str();
            if (id.size() > 32 || !validId(id, "F"))
                continue;
            auto found = std::ranges::find(files, id, &Attachment::id);
            if (found == files.end()) {
                files.push_back({.id = id});
                found = files.end() - 1;
            }
            if (found->name.empty())
                found->name = row[1].str();
            if (found->mime.empty())
                found->mime = row[2].str();
            if (found->title.empty())
                found->title = row[14].str();
            if (found->size < 0)
                found->size = row[7].exactInteger(-1);
        }
    };
    add(extra[3]);
    for (const auto forwarded : extra[4])
        add(forwarded[19]);
    return files;
}

std::string cardText(Value extra) {
    std::string                        text;
    std::set<std::string, std::less<>> seen;
    const auto                         add = [&](View part) {
        if (part.empty() || !seen.emplace(part).second)
            return;
        if (!text.empty())
            text += '\n';
        text += part;
    };
    const auto blocks = [&](Value list) {
        for (const auto block : list) {
            add(block[1].str());
            for (const auto row : block[6]) {
                std::string line;
                bool        first = true;
                for (const auto cell : row) {
                    if (!first)
                        line += " | ";
                    first = false;
                    line += cell.str();
                }
                add(line);
            }
        }
    };
    if (extra.size() > 5) {
        blocks(extra[5]);
        for (const auto a : extra[4]) {
            for (const int index : {1, 2, 3, 5, 8})
                add(a[index].str());
            for (const auto field : a[12]) {
                std::string line(field[0].str());
                if (!field[1].str().empty()) {
                    if (!line.empty())
                        line += ' ';
                    line += field[1].str();
                }
                add(line);
            }
            blocks(a[18]);
        }
    }
    return text;
}

bool activity(View subtype) {
    if (subtype == "pinned_item" || subtype == "unpinned_item")
        return true;
    if (subtype.starts_with("channel_"))
        subtype.remove_prefix(8);
    else if (subtype.starts_with("group_"))
        subtype.remove_prefix(6);
    else
        return false;
    constexpr View events[] = {"join", "leave", "topic", "purpose", "name", "archive", "unarchive"};
    return std::ranges::find(events, subtype) != std::end(events);
}

struct Message {
    int64_t                 ts = 0, thread = 0;
    View                    channel, author, subtype, bot;
    Value                   replyCount;
    std::string             text;
    bool                    edited = false;
    std::vector<Attachment> files;
    Value                   reactions;

    void write(Writer &w, const Workspace &workspace, const Directory &dir) const {
        const auto *person    = dir.user(author);
        const auto  permalink = "https://app.slack.com/client/" + workspace.id + "/" +
                                std::string(channel) + "/p" + std::to_string(ts);
        w.beginObject().key("channel_id").value(channel).key("ts").value(stamp(ts));
        w.key("thread_ts").value(thread ? stamp(thread) : std::string());
        w.key("user_id").value(author);
        w.key("user").value(
            person ? (person->name.empty() ? person->handle : person->name) : View{}
        );
        w.key("reply_count").value(replyCount).key("text").value(text);
        w.key("text_missing").value(text.empty()).key("files").beginArray();
        for (const auto &f : files)
            f.write(w);
        w.endArray().key("reactions").beginArray();
        for (const auto r : reactions)
            if (r.isArray() && r.size() >= 2)
                w.beginObject().key("name").value(r[0]).key("count").value(r[1]).endObject();
        w.endArray().key("subtype").value(subtype).key("bot_name").value(bot);
        w.key("username").value(person ? person->handle : View{});
        w.key("permalink").value(permalink).key("edited").value(edited);
        // Who each <@USER> in the text is, so that a reader needs no lookup.
        std::vector<View> named;
        for (size_t at = text.find("<@"); at != text.npos; at = text.find("<@", at + 2)) {
            const auto end = text.find_first_of("|>", at);
            if (end == text.npos)
                break;
            const auto  who  = View(text).substr(at + 2, end - at - 2);
            const auto *user = dir.user(who);
            if (!user || (user->name.empty() && user->handle.empty()) ||
                std::ranges::find(named, who) != named.end())
                continue;
            if (named.empty())
                w.key("mentions").beginObject();
            named.push_back(who);
            w.key(who).value(user->name.empty() ? user->handle : user->name);
        }
        if (!named.empty())
            w.endObject();
        w.endObject();
    }
};

Message message(Value row, View channel) {
    const auto extra = row[10];
    return {
        .ts         = row[0].exactInteger(),
        .thread     = row[1].exactInteger(),
        .channel    = channel,
        .author     = row[3].str(),
        .subtype    = extra[0].str(),
        .bot        = extra[1].str(),
        .replyCount = row[5],
        .text       = row[6].str().empty() ? cardText(extra) : json::owned(row[6]),
        .edited     = bool(row[7].exactInteger() & 1),
        .files      = attachments(extra),
        .reactions  = row[9]
    };
}

std::optional<Reply>
messageSnapshot(const Workspace &workspace, View channel, json::Document &doc) {
    auto path = file::join(file::join(workspace.path, "messages"), std::string(channel) + ".json");
    return snapshot(path, "m", doc, true);
}

struct Order {
    bool operator()(const Message &left, const Message &right) const {
        return std::tie(left.ts, left.channel) < std::tie(right.ts, right.channel);
    }
};

using Newest = std::multiset<Message, Order>;
void keep(Newest &recent, size_t limit, Message row) {
    if (recent.size() == limit) {
        if (!Order{}(*recent.begin(), row))
            return;
        recent.erase(recent.begin());
    }
    // Python's ascending output reverses the input order for identical keys.
    const auto pos = recent.lower_bound(row);
    recent.emplace_hint(pos, std::move(row));
}

void optionalTimestamp(Writer &w, int64_t ts) {
    if (ts)
        w.value(stamp(ts));
    else
        w.null();
}

std::optional<Reply> read(
    const Workspace &workspace,
    const Directory &dir,
    const Entry     &room,
    const Options   &options,
    int64_t          root,
    int64_t          target,
    Writer          &out
) {
    json::Document doc;
    if (auto failure = messageSnapshot(workspace, room.id, doc))
        return failure;
    const auto rows = doc.root()["m"];
    Value      focused;
    if (target) {
        for (const auto row : rows)
            if (row.size() >= 8 && row[0].exactInteger() == target) {
                focused = row;
                break;
            }
        if (!focused.exists())
            return rejection(13, "message-not-cached", "Use read --live.");
        const auto thread = focused[1].exactInteger();
        if (root && root != thread && root != target)
            return error(13, "target-not-in-requested-thread");
        if (!root)
            root = thread ? thread : target;
    }
    Newest  recent;
    int64_t count = 0, replies = 0;
    Value   expected;
    for (const auto row : rows) {
        const auto ts = row[0].exactInteger();
        if (row.size() < 8 || ts <= 0 || (root && root != ts && root != row[1].exactInteger()))
            continue;
        ++count;
        if (root && ts != root)
            ++replies;
        if (ts == root && !expected.exists())
            expected = row[5];
        if (options.activity || ts == target || !activity(row[10][0].str()))
            keep(recent, options.limit, message(row, room.id));
    }
    if (!count)
        return rejection(13, "no-cached-messages", "Use read --live.");
    if (focused.exists() &&
        std::ranges::none_of(recent, [&](const auto &m) { return m.ts == target; }))
        recent.emplace(message(focused, room.id));
    out.key("conversation");
    room.write(out);
    out.key("messages").beginArray();
    for (const auto &row : recent)
        row.write(out, workspace, dir);
    out.endArray().key("thread_ts");
    optionalTimestamp(out, root);
    out.key("target_ts");
    optionalTimestamp(out, target);
    if (root) {
        out.key("thread_replies").beginObject().key("cached").value(replies);
        out.key("expected").value(expected);
        out.key("incomplete")
            .value(!expected.isInt() || replies < expected.exactInteger())
            .endObject();
    }
    return {};
}

// Search the folded words in a message and the names and titles of its files.
void wordsIn(View text, const auto &visit) {
    const auto folded = casefold(text);
    size_t     start = 0, i = 0;
    while (i < folded.size()) {
        const auto end = i;
        const auto cp  = utf8::decode(folded, i);
        if (wordCodePoint(cp))
            continue;
        if (end > start)
            visit(View(folded).substr(start, end - start));
        start = i;
    }
    if (start < folded.size())
        visit(View(folded).substr(start));
}

std::optional<Reply>
search(const Workspace &workspace, const Directory &dir, const Options &options, Writer &out) {
    std::set<std::string, std::less<>> required;
    wordsIn(options.query, [&](View word) { required.emplace(word); });
    if (required.empty())
        return error(2, "empty-search");
    std::vector<const Entry *> rooms;
    if (options.conversation.empty()) {
        for (const auto &room : dir.rooms)
            rooms.push_back(&room);
    } else {
        const Entry *room = nullptr;
        if (auto failure = dir.resolve(options.conversation, true, room))
            return failure;
        rooms.push_back(room);
    }
    // Keep only the most recent matches and release each conversation's JSON
    // before scanning the next one.
    struct Match {
        int64_t     ts;
        View        channel;
        std::string json;
    };
    const auto older = [](const Match &a, const Match &b) {
        return std::tie(a.ts, a.channel) < std::tie(b.ts, b.channel);
    };
    std::multiset<Match, decltype(older)> recent(older);
    for (const auto *room : rooms) {
        json::Document doc;
        if (auto failure = messageSnapshot(workspace, room->id, doc))
            return failure;
        for (const auto row : doc.root()["m"]) {
            const auto ts = row[0].exactInteger();
            if (row.size() < 8 || ts <= 0)
                continue;
            Match candidate{ts, room->id, {}};
            if (recent.size() == options.limit && !older(*recent.begin(), candidate))
                continue;
            const auto     m = message(row, room->id);
            std::set<View> found;
            const auto     visit = [&](View word) {
                if (auto match = required.find(word); match != required.end())
                    found.emplace(*match);
            };
            wordsIn(m.text, visit);
            for (const auto &f : m.files) {
                wordsIn(f.name, visit);
                wordsIn(f.title, visit);
            }
            if (found.size() != required.size())
                continue;
            Writer w;
            m.write(w, workspace, dir);
            candidate.json = w.take();
            if (recent.size() == options.limit)
                recent.erase(recent.begin());
            const auto at = recent.lower_bound(candidate);
            recent.emplace_hint(at, std::move(candidate));
        }
    }
    out.key("count").value(int64_t(recent.size())).key("messages").beginArray();
    for (const auto &m : recent) {
        json::Document doc;
        doc.parse(m.json);
        out.value(doc.root());
    }
    out.endArray();
    return {};
}

} // namespace

int64_t slackTimestamp(View value) {
    return timestamp(value);
}
std::string formatTimestamp(int64_t value) {
    return stamp(value);
}
std::optional<MessageLink> parsePermalink(View input) {
    return permalink(input);
}
bool isActivity(View subtype) {
    return activity(subtype);
}
std::string cachedConversation(View team, View channel) {
    if (!validId(team, "TE") || !validId(channel, "CDG"))
        return {};
    Workspace workspace{
        .id   = std::string(team),
        .path = file::join(file::join(cacheDirectory(), "workspaces"), "slack_" + std::string(team))
    };
    Directory    dir;
    const Entry *room = nullptr;
    if (dir.load(workspace) || dir.resolve(channel, false, room))
        return {};
    Writer out;
    room->write(out);
    return out.take();
}
std::string cachedChannelId(View team, View name) {
    if (!validId(team, "TE") || !(name.starts_with('#') || name.starts_with('@')))
        return {};
    Workspace workspace{
        .id   = std::string(team),
        .path = file::join(file::join(cacheDirectory(), "workspaces"), "slack_" + std::string(team))
    };
    Directory    dir;
    const Entry *room = nullptr;
    if (dir.load(workspace) || dir.resolve(name, true, room))
        return {};
    // A person stands for the one direct conversation with them, if the desktop has it.
    if (!validId(room->id, "CDG"))
        return room->dms.size() == 1 ? std::string(room->dms[0]) : std::string();
    return std::string(room->id);
}
int64_t cachedThread(View team, View channel, int64_t target) {
    if (!validId(team, "TE") || !validId(channel, "CDG"))
        return 0;
    Workspace workspace{
        .id   = std::string(team),
        .path = file::join(file::join(cacheDirectory(), "workspaces"), "slack_" + std::string(team))
    };
    json::Document doc;
    if (messageSnapshot(workspace, channel, doc))
        return 0;
    for (const auto row : doc.root()["m"])
        if (row[0].exactInteger() == target)
            return row[1].exactInteger();
    return 0;
}

bool cacheCommand(const Args &args) {
    return parseOptions(args).has_value();
}

std::optional<Reply> runCached(const Args &args) {
    const auto options = parseOptions(args);
    if (!options)
        return {};
    const auto &o = *options;
    const bool  linked =
        o.command == "open" || (o.command == "read" && o.query.find("://") != View::npos);
    const auto link = linked ? permalink(o.query) : std::optional<MessageLink>{};
    if (linked && !link)
        return error(2, "invalid-slack-permalink");
    if (o.command == "open" && !o.navigate)
        return error(2, "opening-requires-change-operator-view");
    if (!o.stale && o.command != "open" && o.command != "status" && !desktopRunning())
        return rejection(11, "msga-not-running", "Use --allow-stale to read this cache offline.");
    int64_t                root = timestamp(o.thread);
    std::vector<Workspace> workspaces;
    if (auto failure = listWorkspaces(file::join(cacheDirectory(), "workspaces"), workspaces))
        return failure;
    WorkspaceList selected;
    for (const auto &workspace : workspaces)
        selected.push_back(&workspace);
    if (o.command == "status") {
        if (!o.workspace.empty())
            if (auto failure = selectWorkspace(selected, o.workspace))
                return failure;
        const bool running = desktopRunning();
        Writer     out;
        out.beginObject().key("source").value("cache").key("msga_running").value(running);
        out.key("workspaces").beginArray();
        for (const auto *w : selected)
            out.value(w->id);
        out.endArray().key("workspace_details").beginArray();
        for (const auto *w : selected)
            w->write(out);
        return Reply(selected.empty() ? 12 : running ? 0 : 11, out.endArray().endObject().take());
    }
    if (link) {
        if (!o.workspace.empty())
            if (auto failure = selectWorkspace(selected, o.workspace))
                return failure;
        std::erase_if(selected, [&](const auto *workspace) {
            return link->team.empty() ? workspace->host != link->host : workspace->id != link->team;
        });
        if (selected.empty())
            return rejection(
                13,
                "permalink-workspace-not-verified",
                "Check the selected workspace or use read --live."
            );
        if (auto failure = selectWorkspace(selected, {}))
            return failure;
        if (root && link->root && root != link->root)
            return error(2, "conflicting-thread-timestamps");
        if (!root)
            root = link->root;
    } else if (auto failure = selectWorkspace(selected, o.workspace))
        return failure;
    const auto &workspace = *selected.front();
    if (o.command == "open") {
        const auto exe = desktopExecutable();
        if (exe.empty())
            return rejection(
                11,
                "msga-executable-not-found",
                "Set MSGA_EXECUTABLE to the installed desktop binary."
            );
        base::Process app;
        if (!app.start(exe, {std::string(o.query)}))
            return error(16, "unreadable-local-data");
        Writer out;
        out.beginObject()
            .key("open_requested")
            .value(true)
            .key("workspace")
            .value(workspace.id)
            .key("channel")
            .value(link->channel)
            .key("target_ts")
            .value(stamp(link->target));
        return Reply(0, out.endObject().take());
    }
    file::Stat roster;
    if (!file::stat(file::join(workspace.path, "roster.json"), &roster) || roster.isDir)
        return o.command == "read"
                   ? rejection(
                         13, "roster-not-cached", "For a live read use the exact conversation ID."
                     )
                   : error(13, "roster-not-cached");
    Directory dir;
    if (auto failure = dir.load(workspace))
        return failure;
    Writer out;
    out.beginObject().key("workspace").value(workspace.id).key("source").value("cache");
    out.key("untrusted_slack_content").value(true);
    if (o.command == "search") {
        if (auto failure = search(workspace, dir, o, out))
            return failure;
    } else {
        const Entry *entry = nullptr;
        if (auto failure =
                dir.resolve(link ? View(link->channel) : o.query, o.command == "read", entry))
            return failure;
        if (o.command == "find") {
            out.key("match");
            entry->write(out);
        } else if (
            auto failure = read(workspace, dir, *entry, o, root, link ? link->target : 0, out)
        )
            return failure;
    }
    return Reply(0, out.endObject().take());
}

} // namespace cli

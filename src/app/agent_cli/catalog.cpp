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
#include <cstdio>
#include <mutex>
#include <vector>

namespace agent_cli {

// Only this immutable projection crosses from the UI loop to a signed-in CLI request.
struct CatalogDirectory {
    // rooms: conversation ID to one byte ('0' + unread kind * 2 + muted) and the label.
    // handles: lower-case user handle to user ID. direct: user ID to its DM channel.
    DmChannels rooms, handles, direct;
};
namespace {

using namespace detail;
using V = json::Value;
using W = json::Writer;
using S = std::string_view;

// The order is the index: reads first, then every operation that changes Slack.
enum Op {
    ChannelsList,
    ChannelsMine,
    UsersSearch,
    DirectoryChannels,
    DirectoryUsers,
    Search,
    Unreads,
    SavedList,
    GroupsList,
    GroupsMine,
    FilesList,
    FilesInfo,
    FilesDownload,
    SavedUpdate, // the first write
    SavedClear,
    GroupsCreate,
    GroupsUpdate,
    GroupsMembers,
    GroupsJoin,
    GroupsLeave,
    ReactionAdd,
    ReactionRemove,
    ChannelMark,
    ChannelJoin,
    ChannelLeave,
    OpCount
};

struct Operation {
    const char *name, *method, *fields;
};

constexpr Operation operations[OpCount] = {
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
    {"saved update", "saved.update", "item channel ts mark date_due"},
    {"saved clear-completed", "saved.clearCompleted", ""},
    {"groups create", "usergroups.create", "name handle description channels"},
    {"groups update", "usergroups.update", "group name handle description channels"},
    {"groups members", "usergroups.users.update", "group users"},
    {"groups join", "usergroups.users.update", "group"},
    {"groups leave", "usergroups.users.update", "group"},
    {"reaction add", "reactions.add", "channel ts emoji"},
    {"reaction remove", "reactions.remove", "channel ts emoji"},
    {"channel mark", "conversations.mark", "channel ts"},
    {"channel join", "conversations.join", "channel"},
    {"channel leave", "conversations.leave", "channel"},
};

int lookup(S action) {
    for (int op = 0; op < OpCount; ++op)
        if (action == operations[op].name)
            return op;
    return -1;
}

bool validTs(S s) {
    return decimalTs(s, 11);
}

bool plain(S value, size_t max) {
    return value.size() <= max &&
           std::ranges::none_of(value, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

bool idArray(V a, const char *prefixes, bool allowEmpty) {
    if (!a.isArray() || (!allowEmpty && !a.size()) || a.size() > 10000)
        return false;
    Ids seen;
    for (const auto v : a)
        if (!validId(v.str(), prefixes) || !addId(seen, v.str()))
            return false;
    return true;
}

bool validFields(int op, V r) {
    const bool wide = op == ChannelsList || op == ChannelsMine || op == DirectoryChannels ||
                      op == DirectoryUsers;
    Ids        keys;
    for (auto v : r) {
        const auto k = v.key();
        if (!addId(keys, k))
            return false;
        if (k == "workspace" || k == "action")
            continue;
        if (k == "apply") {
            if (op < SavedUpdate || !v.isBool())
                return false;
            continue;
        }
        if (!hasWord(operations[op].fields, k))
            return false;
        if (hasWord(
                "include_muted include_users include_messages include_disabled include_count "
                "mentions_only filter_threads_only binary",
                k
            )) {
            if (!v.isBool())
                return false;
        } else if (k == "limit" || k == "max_messages") {
            const int max = k == "limit" && wide ? 999 : 100;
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
    return validId(text(r, "workspace"), "T");
}

bool matches(S value, S needle) {
    return needle.empty() ||
           str::asciiLower(value).find(str::asciiLower(needle)) != std::string::npos;
}

// One request: its arguments, the Slack client with a deadline, and the answer
// being written. Every step reports the exit code it ended the answer with.
struct Ctx {
    V                    r;
    const Call          &call;
    const CatalogAccess &access;
    S                    host, user;
    int64_t              deadline;
    bool                 enterprise;
    W                    out;
    std::string          error; // of the last Slack call; empty when it succeeded

    bool api(const char *method, std::string &&form, json::Document &doc) {
        const auto left = deadline - base::monotonicMs();
        if (left <= 0)
            error = "timeout";
        else
            error = call(method, std::move(form), doc, int(std::min<int64_t>(15000, left)));
        return error.empty();
    }
    // Completes the answer written so far.
    int end(int code = 0, S why = {}, bool dryRun = false) {
        put(out, "workspace", text(r, "workspace"));
        put(out, "status", statusName(code, dryRun));
        if (!why.empty())
            put(out, "reason", why);
        out.endObject();
        return code;
    }
    // Replaces the answer with the reason alone.
    int failWith(int code, S why) {
        out = W();
        out.beginObject();
        return end(code, why);
    }
    int fail(int code, const char *why) { return failWith(code, why); }
    int failed(int code) { return failWith(code, error); }
};

void param(std::string &form, V r, const char *key, const char *wire = nullptr) {
    if (r.has(key))
        addForm(form, wire ? wire : key, text(r, key));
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

// "o:<offset>" or "p:<page>"; empty when there is no further page.
void putCursor(W &out, char kind, int64_t next) {
    std::string cursor;
    if (next >= 0) {
        cursor.push_back(kind);
        cursor.push_back(':');
        cursor += str::number(next);
    }
    put(out, "next_cursor", cursor);
}

S nextCursor(V root) {
    return text(root["response_metadata"], "next_cursor");
}

// The directory's projection of one conversation. Kinds index `kinds`, in unread priority.
constexpr const char *const kinds[] = {"dm", "group_dm", "partner", "internal"};
struct Room {
    S    name;
    int  kind;
    bool muted;
};
Room decodeRoom(S packed) {
    const int bits = packed[0] - '0';
    return {packed.substr(1), bits >> 1, bool(bits & 1)};
}
bool findRoom(const CatalogDirectory *directory, S id, Room &room) {
    const auto *packed = directory ? findId(directory->rooms, id) : nullptr;
    if (packed)
        room = decodeRoom(*packed);
    return packed != nullptr;
}

// "#name" or "@name", unless the label already has its sigil.
std::string labelled(S name, bool direct) {
    std::string label(name);
    if (!label.empty() && label.front() != '#' && label.front() != '@')
        label.insert(label.begin(), direct ? '@' : '#');
    return label;
}

// A stable merge sort of references through one comparator, shared by every listing.
using Less = bool (*)(const void *context, uint32_t a, uint32_t b);
void sortRefs(std::vector<uint32_t> &refs, Less less, const void *context) {
    const size_t          n = refs.size();
    std::vector<uint32_t> merged(n);
    for (size_t width = 1; width < n; width *= 2) {
        for (size_t low = 0; low < n; low += 2 * width) {
            const size_t mid = std::min(low + width, n), high = std::min(low + 2 * width, n);
            size_t       i = low, j = mid, k = low;
            while (i < mid || j < high)
                merged[k++] = j < high && (i == mid || less(context, refs[j], refs[i])) ? refs[j++]
                                                                                        : refs[i++];
        }
        refs.swap(merged);
    }
}
std::vector<uint32_t> sortedOrder(size_t count, Less less, const void *context) {
    std::vector<uint32_t> order(count);
    for (size_t i = 0; i < count; ++i)
        order[i] = uint32_t(i);
    sortRefs(order, less, context);
    return order;
}

// Files can be shared directly, in a forwarded message, or through a Block
// Kit image's slack_file. A later copy can fill in an ID-only reference.
struct FileSummary {
    S       field[4]; // id, name, title, mimetype
    int64_t size = -1;
};
constexpr const char *const fileKeys[] = {"id", "name", "title", "mimetype"};

class MessageFiles {
public:
    void add(FileSummary file) {
        S &id = file.field[0];
        if (!validId(id, "F"))
            id = {};
        bool empty = true;
        for (const S value : file.field)
            empty = empty && value.empty();
        if (empty)
            return;
        if (!id.empty())
            for (auto &previous : _files)
                if (previous.field[0] == id) {
                    for (int i = 1; i < 4; ++i)
                        if (previous.field[i].empty())
                            previous.field[i] = file.field[i];
                    if (previous.size < 0)
                        previous.size = file.size;
                    return;
                }
        _files.push_back(file);
    }

    void addSlack(V file) {
        if (!file.isObject())
            return;
        FileSummary summary;
        for (int i = 0; i < 4; ++i)
            summary.field[i] = text(file, fileKeys[i]);
        summary.size = integer(file, "size", -1);
        add(summary);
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
            for (int i = 0; i < 4; ++i)
                if (!f.field[i].empty())
                    put(out, fileKeys[i], f.field[i]);
            if (f.size >= 0)
                putInt(out, "size", f.size);
            out.endObject();
        }
        out.endArray();
    }

private:
    std::vector<FileSummary> _files;
};

void reaction(W &out, S name, int64_t count) {
    out.beginObject();
    put(out, "name", name);
    putInt(out, "count", count);
    out.endObject();
}

bool exactMessage(V m, S channel, S ts, S thread = {}) {
    const auto target = m["channel"], root = m["thread_ts"];
    return m.isObject() && text(m, "ts") == ts &&
           (!target.exists() ||
            (target.isObject() ? text(target, "id") : target.str()) == channel) &&
           (thread.empty() || root.str() == thread || (ts == thread && root.str().empty()));
}

V firstExact(V messages, S channel, S ts, S thread) {
    for (auto m : messages)
        if (exactMessage(m, channel, ts, thread))
            return m;
    return {};
}

// The one message at `ts`, read from its channel or from the thread it replies in.
bool fetchExact(Ctx &c, S channel, S ts, S thread, const char *limit, json::Document &doc) {
    std::string form;
    addForm(form, "channel", channel);
    addForm(form, "oldest", ts);
    addForm(form, "latest", ts);
    addForm(form, "inclusive", "true");
    addForm(form, "limit", limit);
    if (!thread.empty())
        addForm(form, "ts", thread);
    return c.api(
        thread.empty() ? "conversations.history" : "conversations.replies", std::move(form), doc
    );
}

void message(W &out, V m, S channel, S host) {
    out.beginObject();
    copyFields(out, m, "ts thread_ts user");
    if (m.has("text") || m.has("blocks") || m.has("attachments"))
        put(out, "text", detail::messageBody(m));
    copyFields(out, m, "reply_count");
    const auto rawChannel = m["channel"];
    if (rawChannel.isObject())
        channel = rawChannel["id"].str(channel);
    else if (rawChannel.isString())
        channel = rawChannel.str();
    if (!channel.empty())
        put(out, "channel", channel);
    put(out, "user_id", text(m, "user"));
    put(out, "bot_id", text(m, "bot_id"));
    writeMessageDetails(out, m, channel, host);
    out.endObject();
}

// A bounded page of one conversation's messages, or why it could not be read.
void pageMessages(
    Ctx        &c,
    bool        read,
    V           messages,
    const char *errorKey,
    const char *malformed,
    S           channel,
    S           thread,
    S           after,
    int         maximum
) {
    if (!read || !messages.isArray()) {
        put(c.out, errorKey, read ? S(malformed) : S(c.error));
        return;
    }
    c.out.key("messages").beginArray();
    int emitted = 0;
    for (auto m : messages) {
        if (emitted == maximum)
            break;
        const S ts = text(m, "ts");
        if (!validTs(ts) || !exactMessage(m, channel, ts, thread) ||
            (!after.empty() && model::parseTs(ts) <= model::parseTs(after)))
            continue;
        message(c.out, m, channel, c.host);
        ++emitted;
    }
    c.out.endArray();
}

void fileFields(W &out, V f) {
    copyFields(out, f, "id name title mimetype filetype size created user mode");
}

// Every comma-separated part is one of `words`: as written, trimmed (1), or
// trimmed and lower-cased (2).
bool allIn(S list, const char *words, int mode) {
    str::Splitter parts(list, ',');
    for (S part; parts.next(&part);) {
        if (mode)
            part = str::trim(part);
        if (!hasWord(words, mode == 2 ? S(str::asciiLower(part)) : part))
            return false;
    }
    return true;
}

bool listHas(S list, S value) {
    str::Splitter parts(list, ',');
    for (S part; parts.next(&part);)
        if (str::iequals(str::trim(part), value))
            return true;
    return false;
}

struct DirectoryRow {
    // id, name, then real_name/display_name/email/title/dm_channel_id of a person
    // or topic/purpose/user of a conversation.
    std::string field[7];
    const char *type    = "";
    int64_t     members = 0;
    int         rank    = 0;
    bool        member  = false;
};
constexpr const char *const personKeys[] = {
    "id", "name", "real_name", "display_name", "email", "title", "dm_channel_id"
};
constexpr const char *const channelKeys[] = {"id", "name", "topic", "purpose"};

struct DirectoryQuery {
    bool                    people, resource, mine;
    S                       query, types, targets;
    const CatalogDirectory *directory;
};

bool same(S value, S query) {
    return !query.empty() && str::iequals(value, query);
}
bool begins(S value, S query) {
    return !query.empty() && str::asciiLower(value).starts_with(str::asciiLower(query));
}

// False when the entry is filtered out.
bool directoryRow(const DirectoryQuery &q, V v, S id, DirectoryRow &row) {
    const S query = q.query;
    auto   &name  = row.field[1];
    row.field[0]  = id;
    name          = text(v, "name");
    if (q.people) {
        if (!q.resource && flag(v, "deleted") && !str::iequals(id, query))
            return false;
        const auto p    = v["profile"];
        auto      &real = row.field[2], &display = row.field[3], &email = row.field[4];
        auto      &title = row.field[5];
        display          = text(p, "display_name");
        real             = p["real_name"].str(text(v, "real_name"));
        if (real.empty())
            real = display;
        email = text(p, "email");
        title = text(p, "title");
        if (q.directory)
            if (const auto *dm = findId(q.directory->direct, id))
                row.field[6] = *dm;
        if (same(id, query) || same(name, query) || same(email, query))
            row.rank = 0;
        else if (begins(real, query) || begins(display, query))
            row.rank = 1;
        else if (
            matches(name, query) || matches(display, query) || matches(real, query) ||
            matches(email, query) || matches(title, query) || matches(id, query)
        )
            row.rank = 2;
        else
            return false;
        return true;
    }
    if (flag(v, "is_archived"))
        return false;
    const bool im = flag(v, "is_im"), mpim = !im && flag(v, "is_mpim");
    row.type = im                      ? "im"
               : mpim                  ? "mpim"
               : flag(v, "is_private") ? "private_channel"
                                       : "public_channel";
    if (!listHas(q.types, row.type))
        return false;
    auto &topic = row.field[2], &purpose = row.field[3];
    topic        = text(v["topic"], "value");
    purpose      = text(v["purpose"], "value");
    row.members  = integer(v, "num_members");
    row.member   = v["is_member"].boolean(q.mine);
    row.field[4] = text(v, "user");
    Room known;
    if (name.empty() && findRoom(q.directory, id, known))
        name = known.name;
    if (q.resource)
        name = labelled(name, im || mpim);
    return query.empty() || str::iequals(id, query) ||
           (listHas(q.targets, "name") && matches(name, query)) ||
           (listHas(q.targets, "topic") && matches(topic, query)) ||
           (listHas(q.targets, "purpose") && matches(purpose, query));
}

struct DirectoryOrder {
    const DirectoryRow *rows;
    bool                ranked;
    char                sort; // the first letter of id, name or popularity
};
bool directoryLess(const void *context, uint32_t x, uint32_t y) {
    const auto &order = *static_cast<const DirectoryOrder *>(context);
    const auto &a = order.rows[x], &b = order.rows[y];
    const auto &an = a.field[1], &bn = b.field[1];
    if (order.ranked) {
        if (a.rank != b.rank)
            return a.rank < b.rank;
        if (an != bn)
            return an < bn;
    }
    if (order.sort == 'p' && a.members != b.members)
        return a.members > b.members;
    if (order.sort == 'n' && !str::iequals(an, bn))
        return str::asciiLower(an) < str::asciiLower(bn);
    return a.field[0] < b.field[0];
}

int directories(Ctx &c, int op) {
    const V        r = c.r;
    DirectoryQuery q;
    q.people    = op == UsersSearch || op == DirectoryUsers;
    q.resource  = op == DirectoryChannels || op == DirectoryUsers;
    q.mine      = op == ChannelsMine;
    q.directory = c.access.directory.get();
    q.query     = str::trim(text(r, "query"));
    if (q.query.starts_with(q.people ? "@" : "#"))
        q.query.remove_prefix(1);
    if (op == UsersSearch && q.query.empty())
        return c.fail(2, "query_required");
    q.types = textOr(
        r,
        "type",
        q.mine ? "public_channel,private_channel" : "public_channel,private_channel,im,mpim"
    );
    if (!q.people && !allIn(q.types, "public_channel private_channel im mpim", 0))
        return c.fail(2, "invalid_channel_type");
    q.targets = textOr(r, "query_targets", "name");
    if (!allIn(q.targets, "name topic purpose", 1))
        return c.fail(2, "invalid_query_target");
    const S sort = textOr(r, "sort", "id");
    if (!hasWord("id name popularity", sort))
        return c.fail(2, "invalid_sort");
    const int   limit    = int(integer(r, "limit", q.resource ? 999 : q.people ? 10 : 100));
    // Earlier CLI versions returned a Slack cursor. Continue those pages if supplied.
    const S     incoming = text(r, "cursor");
    int         offset   = 0;
    std::string cursor;
    if (incoming.starts_with("o:")) {
        offset = indexOf(incoming, 'o', 0);
        if (offset < 0)
            return c.fail(2, "invalid_cursor");
    } else
        cursor = incoming;
    std::vector<DirectoryRow> rows;
    Ids                       cursors, ids;
    for (int page = 0;; ++page) {
        if (page >= 500)
            return c.fail(16, "directory_too_large");
        std::string form;
        if (!q.people) {
            addForm(form, "types", q.types);
            addForm(form, "exclude_archived", "true");
            if (q.mine)
                addForm(form, "user", c.user);
        }
        // Filter and globally order the entire directory; don't depend on Slack's API order.
        addForm(form, "limit", "200");
        if (!cursor.empty())
            addForm(form, "cursor", cursor);
        json::Document doc;
        if (!c.api(operations[op].method, std::move(form), doc))
            return c.failed(16);
        const auto values = doc.root()[q.people ? "members" : "channels"];
        if (!values.isArray())
            return c.fail(16, "malformed_directory");
        for (auto v : values) {
            const S id = text(v, "id");
            if (!validId(id, q.people ? "UW" : "CGD") || !addId(ids, id))
                continue;
            rows.emplace_back();
            if (!directoryRow(q, v, id, rows.back()))
                rows.pop_back();
        }
        cursor = nextCursor(doc.root());
        if (cursor.empty())
            break;
        if (!addId(cursors, cursor))
            return c.fail(16, "invalid_pagination");
    }
    const DirectoryOrder by{rows.data(), q.people && !q.resource, sort[0]};
    const auto           order = sortedOrder(rows.size(), directoryLess, &by);
    auto                &out   = c.out;
    out.key(q.people ? "users" : "channels").beginArray();
    const size_t end = std::min(rows.size(), size_t(offset) + size_t(limit));
    for (size_t i = size_t(offset); i < end; ++i) {
        const auto &v = rows[order[i]];
        out.beginObject();
        const auto *keys = q.people ? personKeys : channelKeys;
        for (int k = 0; k < (q.people ? 7 : 4); ++k)
            put(out, keys[k], v.field[k]);
        if (!q.people) {
            putInt(out, "member_count", v.members);
            if (!q.resource) {
                put(out, "type", v.type);
                putBool(out, "is_member", v.member);
                putInt(out, "num_members", v.members);
                put(out, "user", v.field[4]);
            }
        }
        out.endObject();
    }
    out.endArray();
    putCursor(out, 'o', end < rows.size() ? int64_t(end) : -1);
    return c.end();
}

// A pasted permalink names one message. Fetch just that timestamp, even when
// the user belongs to two workspaces containing channels with the same name.
int searchPermalink(Ctx &c, const mrkdwn::MessageRef &ref) {
    if (c.r.has("cursor"))
        return c.fail(2, "invalid_cursor");
    json::Document doc;
    if (!fetchExact(c, ref.conv, ref.ts, ref.threadTs, "2", doc))
        return c.failed(16);
    const auto messages = doc.root()["messages"];
    if (!messages.isArray())
        return c.fail(16, "malformed_results");
    c.out.key("messages").beginArray();
    const auto found = firstExact(messages, ref.conv, ref.ts, ref.threadTs);
    if (found.exists())
        message(c.out, found, ref.conv, ref.host);
    c.out.endArray();
    put(c.out, "next_cursor", "");
    putInt(c.out, "total", found.exists());
    return c.end();
}

void clause(
    std::string &query, const char *name, S value, const char *open = "", const char *close = ""
) {
    if (!query.empty())
        query += ' ';
    query += name;
    query += ':';
    query += open;
    query += value;
    query += close;
}

S unsigil(S name) {
    if (name.starts_with("#") || name.starts_with("@"))
        name.remove_prefix(1);
    return name;
}

struct SearchFilter {
    const char *field, *clause;
};
constexpr SearchFilter searchFilters[] = {
    {"filter_users_with", "with"},     {"filter_users_from", "from"},
    {"filter_date_before", "before"},  {"filter_date_after", "after"},
    {"filter_date_on", "on"},          {"filter_date_during", "during"},
};

// The reason the request cannot be searched, or null with Slack's query text.
const char *
searchQuery(V r, const CatalogDirectory *d, std::string &query, std::string &fallbackChannel) {
    query = str::trim(text(r, "query"));
    for (int direct = 0; direct < 2; ++direct) {
        const S value = str::trim(text(r, direct ? "filter_in_im_or_mpim" : "filter_in_channel"));
        if (value.empty())
            continue;
        const bool isId = validId(value, "CGD");
        if (fallbackChannel.empty()) {
            if (isId)
                fallbackChannel = value;
            else if (d) {
                const S label = unsigil(value);
                for (const auto &[id, packed] : d->rooms) {
                    const Room room = decodeRoom(packed);
                    if ((room.kind < 2) == bool(direct) &&
                        str::iequals(unsigil(room.name), label)) {
                        fallbackChannel = id;
                        break;
                    }
                }
            }
        }
        Room room;
        if (d && isId) {
            if (findRoom(d, value, room) && !room.name.empty() &&
                (!direct || room.name.starts_with("@")))
                clause(query, "in", room.name, !direct && !room.name.starts_with("#") ? "#" : "");
            else
                clause(query, "in", value, "<#", ">");
        } else
            clause(query, "in", value);
    }
    for (int i = 0; i < 6; ++i) {
        const auto &filter = searchFilters[i];
        S           value  = str::trim(text(r, filter.field));
        if (value.empty())
            continue;
        if (i < 2) {
            if (value.starts_with("<@") && value.ends_with(">"))
                value = value.substr(2, value.size() - 3);
            if (value.starts_with("@"))
                value.remove_prefix(1);
            if (!validId(value, "UW")) {
                const auto *known = d ? findId(d->handles, str::asciiLower(value)) : nullptr;
                if (!known)
                    return "unknown_user";
                value = *known;
            }
            clause(query, filter.clause, value, "<@", ">");
            continue;
        }
        const bool yesterday = str::iequals(value, "yesterday");
        char       buf[24];
        if (yesterday || str::iequals(value, "today")) {
            const auto date = base::utcTime(base::nowSecs() - (yesterday ? 86400 : 0));
            std::snprintf(
                buf,
                sizeof(buf),
                "%04d-%02u-%02u",
                date.year,
                unsigned(date.month),
                unsigned(date.day)
            );
            value = buf;
        }
        clause(query, filter.clause, value);
    }
    if (flag(r, "filter_threads_only"))
        clause(query, "is", "thread");
    return query.empty() ? "query_required" : nullptr;
}

int numbered(Ctx &c, int op) {
    const V    r      = c.r;
    const bool search = op == Search;
    const int  page   = indexOf(text(r, "cursor"), 'p', 1);
    if (page < 1)
        return c.fail(2, "query_or_cursor_invalid");
    std::string query, fallbackChannel;
    if (search) {
        if (const char *why = searchQuery(r, c.access.directory.get(), query, fallbackChannel))
            return c.fail(2, why);
        const auto ref = mrkdwn::parseMessageLink(query);
        if (ref.valid() && slackHost(ref.host) && validId(ref.conv, "CGD") && validTs(ref.ts) &&
            (ref.threadTs.empty() || validTs(ref.threadTs)))
            return searchPermalink(c, ref);
    }
    std::string form;
    addNumber(form, "page", page);
    addNumber(form, "count", integer(r, "limit", search ? 20 : 30));
    if (search) {
        addForm(form, "query", query);
        addForm(form, "sort", "timestamp");
        addForm(form, "sort_dir", "desc");
    } else {
        param(form, r, "channel");
        param(form, r, "type", "types");
    }
    json::Document doc;
    if (!c.api(operations[op].method, std::move(form), doc))
        return c.failed(16);
    const auto root = search ? doc.root()["messages"] : doc.root();
    const auto rows = root[search ? "matches" : "files"];
    if (!rows.isArray())
        return c.fail(16, "malformed_results");
    auto &out = c.out;
    out.key(search ? "messages" : "files").beginArray();
    for (auto row : rows) {
        if (search) {
            message(out, row, fallbackChannel, c.host);
            continue;
        }
        out.beginObject();
        fileFields(out, row);
        out.endObject();
    }
    const auto pages = root["pagination"]["page_count"].integer(integer(root["paging"], "pages"));
    out.endArray();
    putCursor(out, 'p', page < pages ? page + 1 : -1);
    copyFields(out, root, "total");
    return c.end();
}

int groups(Ctx &c, int op) {
    const V    r      = c.r;
    const auto offset = indexOf(text(r, "cursor"), 'o', 0);
    if (offset < 0)
        return c.fail(2, "invalid_cursor");
    const bool  mine = op == GroupsMine, members = flag(r, "include_users");
    const bool  counted = r["include_count"].boolean(true);
    std::string form;
    addForm(form, "include_users", mine || members ? "true" : "false");
    addForm(form, "include_disabled", flag(r, "include_disabled") ? "true" : "false");
    addForm(form, "include_count", counted ? "true" : "false");
    json::Document doc;
    if (!c.api(operations[op].method, std::move(form), doc))
        return c.failed(16);
    const auto rows = doc.root()["usergroups"];
    if (!rows.isArray())
        return c.fail(16, "malformed_groups");
    auto &out = c.out;
    out.key("groups").beginArray();
    const int limit = int(integer(r, "limit", 50));
    const S   query = text(r, "query");
    int       index = 0, n = 0;
    int64_t   next = -1;
    for (auto group : rows) {
        bool member = false;
        for (auto item : group["users"])
            member |= item.str() == c.user;
        if ((mine && !member) ||
            (!matches(text(group, "name"), query) && !matches(text(group, "handle"), query)))
            continue;
        if (index++ < offset)
            continue;
        if (n == limit) {
            next = offset + n;
            break;
        }
        out.beginObject();
        copyFields(out, group, "id name handle description date_delete is_external");
        if (counted)
            copyFields(out, group, "user_count");
        if (members)
            copyFields(out, group, "users");
        out.endObject();
        ++n;
    }
    out.endArray();
    putCursor(out, 'o', next);
    return c.end();
}

// The saved message itself and, when it belongs to a thread, a bounded part of it.
void savedMessages(Ctx &c, V row, S id, S ts, int maximum) {
    auto           embedded = row["message"];
    json::Document history;
    const auto     parent = text(row, "thread_ts");
    if (!exactMessage(embedded, id, ts, parent)) {
        if (parent.empty() || validTs(parent))
            fetchExact(c, id, ts, parent, "1", history);
        else
            c.error = "invalid_thread";
        if (!c.error.empty())
            put(c.out, "message_error", c.error);
        embedded = firstExact(history.root()["messages"], id, ts, parent);
    }
    if (embedded.isObject()) {
        c.out.key("message");
        message(c.out, embedded, id, c.host);
    }
    const S    threadRoot = embedded["thread_ts"].str(parent);
    const bool rooted     = validTs(threadRoot);
    const bool threaded   = rooted || (embedded.isObject() && integer(embedded, "reply_count") > 0);
    if (!threaded || maximum <= 1)
        return;
    const S     root = rooted ? threadRoot : ts;
    std::string query;
    addForm(query, "channel", id);
    addForm(query, "ts", root);
    addNumber(query, "limit", maximum);
    json::Document replies;
    const bool     read = c.api("conversations.replies", std::move(query), replies);
    pageMessages(
        c, read, replies.root()["messages"], "thread_error", "malformed_thread", id, root, {},
        maximum
    );
}

int saved(Ctx &c) {
    const V    r      = c.r;
    const auto filter = textOr(r, "type", "saved");
    if (!hasWord("saved completed archived", filter))
        return c.fail(2, "invalid_saved_filter");
    std::string form;
    addForm(form, "filter", filter);
    addForm(form, "include_tombstones", "true");
    addNumber(form, "limit", integer(r, "limit", 30));
    param(form, r, "cursor");
    json::Document doc;
    if (!c.api("saved.list", std::move(form), doc))
        return c.failed(16);
    const auto rows = doc.root()["saved_items"];
    if (!rows.isArray())
        return c.fail(16, "malformed_saved_items");
    auto &out = c.out;
    out.key("items").beginArray();
    for (auto row : rows) {
        out.beginObject();
        copyFields(
            out, row, "item_id item_type ts thread_ts state date_due date_created is_tombstone"
        );
        const auto id = text(row, "item_id"), ts = text(row, "ts");
        const bool channel = validId(id, "CGD");
        if (channel) {
            std::string label(id);
            Room        known;
            if (findRoom(c.access.directory.get(), id, known) && !known.name.empty())
                label = labelled(known.name, known.kind < 2);
            put(out, "channel", id);
            put(out, "channel_name", label);
        }
        if (flag(r, "include_messages") && textOr(row, "item_type", "message") == "message" &&
            channel && validTs(ts))
            savedMessages(c, row, id, ts, int(integer(r, "max_messages", 5)));
        out.endObject();
    }
    out.endArray();
    put(out, "next_cursor", nextCursor(doc.root()));
    return c.end();
}

int cachedUnreads(Ctx &c, int offset) {
    const V        r = c.r;
    json::Document doc;
    if (!doc.parse(c.access.unreads, nullptr) || !doc.root().isArray())
        return c.fail(16, "unread_snapshot_unavailable");
    auto &out = c.out;
    out.key("channels").beginArray();
    int     index = 0, emitted = 0;
    int64_t next = -1;
    for (auto row : doc.root()) {
        if ((!flag(r, "include_muted") && flag(row, "muted")) ||
            (flag(r, "mentions_only") && !integer(row, "mentions")))
            continue;
        if (index++ < offset)
            continue;
        if (emitted == integer(r, "limit", 50)) {
            next = offset + emitted;
            break;
        }
        out.beginObject();
        copyFields(out, row, "id name unread mentions muted last_read latest");
        if (flag(r, "include_messages"))
            copyFields(out, row, "messages");
        out.endObject();
        ++emitted;
    }
    out.endArray();
    putCursor(out, 'o', next);
    put(out, "source", "memory");
    return c.end();
}

struct UnreadRow {
    V       entry;
    S       id, name; // name: the directory's label, empty when it has none
    uint8_t kind;     // index into kinds
    bool    muted;
};
bool unreadLess(const void *context, uint32_t x, uint32_t y) {
    const auto *rows = static_cast<const UnreadRow *>(context);
    const auto &a = rows[x], &b = rows[y];
    if (a.kind != b.kind)
        return a.kind < b.kind;
    const auto ma = integer(a.entry, "mention_count"), mb = integer(b.entry, "mention_count");
    if (ma != mb)
        return ma > mb;
    const auto ta = model::parseTs(text(a.entry, "latest")),
               tb = model::parseTs(text(b.entry, "latest"));
    return ta != tb ? ta > tb : a.id < b.id;
}

int unreads(Ctx &c) {
    const V   r      = c.r;
    const int offset = indexOf(text(r, "cursor"), 'o', 0);
    if (offset < 0)
        return c.fail(2, "invalid_cursor");
    const S    types = textOr(r, "types", "all");
    const bool all   = str::iequals(types, "all");
    if (!all && !allIn(types, "dm group_dm partner internal", 2))
        return c.fail(2, "invalid_unread_type");
    // Requests from older embedded callers can supply only a pre-built snapshot.
    // The desktop supplies its signed-in directory and queries Slack for current counts.
    const auto *directory = c.access.directory.get();
    if (!directory && !c.access.unreads.empty())
        return cachedUnreads(c, offset);
    json::Document counts;
    if (!c.api("client.counts", {}, counts))
        return c.failed(16);
    const auto root = counts.root();
    if (!root["ims"].isArray() && !root["mpims"].isArray() && !root["channels"].isArray())
        return c.fail(16, "malformed_unreads");
    const bool includeMuted = flag(r, "include_muted"), mentionsOnly = flag(r, "mentions_only");
    Ids        muted;
    if (!includeMuted) {
        json::Document prefs, encoded;
        if (!c.api("users.prefs.get", {}, prefs))
            return c.failed(16);
        const auto values   = prefs.root()["prefs"];
        auto       settings = values["all_notifications_prefs"];
        if (settings.isString()) {
            if (!encoded.parse(settings.str(), nullptr))
                return c.fail(16, "malformed_mute_preferences");
            settings = encoded.root();
        }
        if (!values.isObject() || (settings.exists() && !settings.isObject()))
            return c.fail(16, "malformed_mute_preferences");
        for (auto kv : settings["channels"])
            if (flag(kv, "muted"))
                addId(muted, kv.key());
        str::Splitter listed(text(values, "muted_channels"), ',');
        for (S id; listed.next(&id);)
            if (!id.empty())
                addId(muted, id);
    }
    std::vector<UnreadRow> rows;
    Ids                    seen;
    for (int section = 0; section < 3; ++section) {
        for (auto entry : root[section == 0 ? "ims" : section == 1 ? "mpims" : "channels"]) {
            const S id = text(entry, "id");
            if (!validId(id, "CDG") || !addId(seen, id))
                continue;
            if ((!flag(entry, "has_unreads") || mentionsOnly) &&
                integer(entry, "mention_count") <= 0)
                continue;
            UnreadRow row{
                entry, id, {}, uint8_t(section == 2 ? 3 : section), findId(muted, id) != nullptr
            };
            Room known;
            if (findRoom(directory, id, known)) {
                if (section == 2)
                    row.kind = uint8_t(known.kind);
                row.name = known.name;
                // For include-muted reads, avoid an extra preferences request just for the
                // label.
                if (includeMuted)
                    row.muted = known.muted;
            }
            if ((!includeMuted && row.muted) || (!all && !listHas(types, kinds[row.kind])))
                continue;
            rows.push_back(row);
        }
    }
    const auto order = sortedOrder(rows.size(), unreadLess, rows.data());
    const auto end   = std::min(
        rows.size(), size_t(offset) + std::min<size_t>(50, size_t(integer(r, "limit", 50)))
    );
    const int maximum = int(integer(r, "max_messages", 10));
    auto     &out     = c.out;
    out.key("channels").beginArray();
    for (size_t i = size_t(offset); i < end; ++i) {
        const auto &v     = rows[order[i]];
        const V     entry = v.entry;
        out.beginObject();
        put(out, "id", v.id);
        put(out, "name", v.name.empty() ? std::string(v.id) : labelled(v.name, v.kind < 2));
        put(out, "type", kinds[v.kind]);
        putBool(out, "muted", v.muted);
        putInt(out, "mentions", integer(entry, "mention_count"));
        putBool(out, "has_unreads", flag(entry, "has_unreads"));
        if (entry["unread_count"].isInt())
            out.key("unread").value(entry["unread_count"]);
        copyFields(out, entry, "last_read latest");
        if (flag(r, "include_messages")) {
            std::string form;
            addForm(form, "channel", v.id);
            addNumber(form, "limit", maximum);
            const S oldest = text(entry, "last_read");
            if (!oldest.empty()) {
                addForm(form, "oldest", oldest);
                addForm(form, "inclusive", "false");
            }
            json::Document history;
            const bool     read = c.api("conversations.history", std::move(form), history);
            pageMessages(
                c, read, history.root()["messages"], "message_error", "malformed_history", v.id,
                {}, oldest, maximum
            );
        }
        out.endObject();
    }
    out.endArray();
    putCursor(out, 'o', end < rows.size() ? int64_t(end) : -1);
    put(out, "source", "slack");
    return c.end();
}

// Slack replaces the entire member list. Two CLI requests editing the same
// group must not compute replacements from the same old roster.
std::mutex membershipMutex;
Ids        editingGroups;
struct MembershipEdit {
    std::string key;
    bool        begin(S workspace, S group) {
        auto            target = str::concat({workspace, "/", group});
        std::lock_guard lock(membershipMutex);
        if (!addId(editingGroups, target))
            return false;
        key = std::move(target);
        return true;
    }
    ~MembershipEdit() {
        if (!key.empty()) {
            std::lock_guard lock(membershipMutex);
            editingGroups.erase(editingGroups.find(key));
        }
    }
};

int writeAction(Ctx &c, int op) {
    const V     r = c.r;
    const S     group = text(r, "group"), channel = text(r, "channel"), ts = text(r, "ts");
    const S     item = r["item"].str(channel), emoji = text(r, "emoji"), user = c.user;
    const char *method     = operations[op].method;
    const bool  groupWrite = op >= GroupsCreate && op <= GroupsLeave;
    const bool  membership = op >= GroupsMembers && op <= GroupsLeave;
    std::string form;
    if (op == ReactionAdd || op == ReactionRemove) {
        auto base = emoji;
        if (const auto tone = base.find("::"); tone != S::npos) {
            const auto suffix = base.substr(tone);
            if (!hasWord(
                    "::skin-tone-2 ::skin-tone-3 ::skin-tone-4 ::skin-tone-5 ::skin-tone-6", suffix
                ))
                return c.fail(2, "invalid_reaction_target");
            base = base.substr(0, tone);
        }
        if (channel.empty() || ts.empty() || base.empty() || emoji.size() > 100 ||
            !std::ranges::all_of(base, [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
                       c == '+';
            }))
            return c.fail(2, "invalid_reaction_target");
        addForm(form, "channel", channel);
        addForm(form, "timestamp", ts);
        addForm(form, "name", emoji);
    } else if (op >= ChannelMark) {
        if (channel.empty() || (op == ChannelJoin && !validId(channel, "C")) ||
            (op == ChannelLeave && !validId(channel, "CG")))
            return c.fail(2, "invalid_channel");
        addForm(form, "channel", channel);
        if (op == ChannelMark && !ts.empty())
            addForm(form, "ts", ts);
    } else if (op == SavedUpdate) {
        if (item.empty() || ts.empty() || (!channel.empty() && item != channel) ||
            (!r.has("mark") && !r.has("date_due")) ||
            (r.has("mark") && text(r, "mark") != "completed"))
            return c.fail(2, "invalid_saved_update");
        addForm(form, "item_type", "message");
        addForm(form, "item_id", item);
        addForm(form, "ts", ts);
        param(form, r, "mark");
        if (r.has("date_due"))
            addNumber(form, "date_due", integer(r, "date_due"));
    } else if (groupWrite) {
        if ((op != GroupsCreate && group.empty()) || (r.has("name") && text(r, "name").empty()) ||
            (op == GroupsCreate && text(r, "name").empty()) ||
            (op == GroupsUpdate && !r.has("name") && !r.has("handle") && !r.has("description") &&
             !r.has("channels")) ||
            (op == GroupsMembers && !r.has("users")))
            return c.fail(2, "invalid_group_update");
        if (!group.empty())
            addForm(form, "usergroup", group);
        param(form, r, "name");
        param(form, r, "handle");
        param(form, r, "description");
        if (r.has("channels"))
            addForm(form, "channels", csv(r["channels"]));
        if (r.has("users"))
            addForm(form, "users", csv(r["users"]));
    }
    auto &out = c.out;
    copyFields(
        out,
        r,
        "action channel item ts file group emoji name handle description users channels mark "
        "date_due"
    );
    if (!flag(r, "apply"))
        return c.end(0, {}, true);
    if (op == ChannelMark && ts.empty()) {
        json::Document history;
        std::string    query;
        addForm(query, "channel", channel);
        addForm(query, "limit", "1");
        if (!c.api("conversations.history", std::move(query), history))
            return c.failed(30);
        const auto messages = history.root()["messages"];
        if (!messages.isArray())
            return c.fail(30, "malformed_history");
        if (!messages.size()) {
            putBool(out, "changed", false);
            return c.end();
        }
        const S newest = text(messages[0], "ts");
        if (!validTs(newest))
            return c.fail(30, "invalid_mark_timestamp");
        addForm(form, "ts", newest);
        put(out, "ts", newest);
    }
    MembershipEdit edit;
    Ids            members;
    if (membership) {
        if (!edit.begin(text(r, "workspace"), group))
            return c.fail(30, "group_membership_busy");
        for (auto value : r["users"])
            addId(members, value.str());
    }
    if (op == GroupsJoin || op == GroupsLeave) {
        json::Document pre;
        if (!c.api("usergroups.users.list", std::string(form), pre))
            return c.failed(30);
        const auto users = pre.root()["users"];
        if (!idArray(users, "UW", true))
            return c.fail(30, "malformed_group_members");
        for (auto v : users)
            addId(members, v.str());
        const bool join = op == GroupsJoin;
        if ((findId(members, user) != nullptr) == join) {
            putBool(out, "changed", false);
            return c.end();
        }
        if (join)
            addId(members, user);
        else
            members.erase(members.find(user));
        if (members.empty())
            return c.fail(30, "group_requires_a_member");
        std::string usersCsv;
        for (const auto &member : members) {
            if (!usersCsv.empty())
                usersCsv += ",";
            usersCsv += member.first;
        }
        addForm(form, "users", usersCsv);
    }
    json::Document response;
    bool           sent;
    if (op == ChannelLeave && c.enterprise) {
        // Grid supports the Web client's leave form. Retry plain only after
        // Slack definitively rejects those arguments, never after an uncertain write.
        auto gridForm = form;
        addForm(gridForm, "_x_reason", "channel-leave");
        addForm(gridForm, "_x_mode", "online");
        addForm(gridForm, "_x_sonic", "true");
        addForm(gridForm, "_x_app_name", "client");
        sent                   = c.api(method, std::move(gridForm), response);
        const bool unsupported = !response.root()["ok"].boolean(true) &&
                                 hasWord(
                                     "invalid_arguments invalid_arg_name invalid_form_data", c.error
                                 );
        if (unsupported) {
            response = {};
            sent     = c.api(method, std::move(form), response);
        }
    } else
        sent = c.api(method, std::move(form), response);
    const V answer = response.root(), ok = answer["ok"];
    if (!sent) {
        // Slack's explicit rejection is definitive. A transport failure after
        // dispatch must not cause a retry of an operation that may have landed.
        const bool rejected = ok.isBool() && !ok.boolean();
        return c.end(rejected || c.error == "ratelimited" ? 30 : 31, c.error);
    }
    if (!ok.boolean())
        return c.end(32, "missing_acknowledgement");
    if (op == ChannelJoin) {
        const auto joined = answer["channel"];
        if (joined.has("id") && text(joined, "id") != channel)
            return c.end(32, "channel_identity_unverified");
        put(out, "name", text(joined, "name"));
    } else if (op == ChannelLeave)
        putBool(out, "not_in_channel", flag(answer, "not_in_channel"));
    const V usergroup = answer["usergroup"];
    if (membership) {
        json::Document after;
        auto           actual = usergroup["users"];
        if (!actual.isArray()) {
            std::string query;
            addForm(query, "usergroup", group);
            if (!c.api("usergroups.users.list", std::move(query), after))
                return c.end(32, "group_membership_unverified");
            actual = after.root()["users"];
        }
        bool matchesRoster = idArray(actual, "UW", false) && actual.size() == members.size();
        for (auto u : actual)
            matchesRoster = matchesRoster && findId(members, u.str());
        if (!matchesRoster)
            return c.end(32, "group_membership_changed");
    }
    if (groupWrite) {
        const auto id = text(usergroup, "id");
        if ((!id.empty() && !group.empty() && id != group) ||
            (op == GroupsCreate && !validId(id, "S")))
            return c.end(32, "group_identity_unverified");
        if (!id.empty()) {
            put(out, "group_id", id);
            out.key("usergroup").beginObject();
            copyFields(
                out, usergroup, "id name handle description user_count users is_external date_delete"
            );
            out.endObject();
        }
    }
    return c.end();
}

int run(Ctx &c) {
    const V   r  = c.r;
    const int op = lookup(text(r, "action"));
    if (op < 0 || !validFields(op, r) || !validId(c.user, "UW"))
        return c.fail(2, "invalid_catalog_request");
    if (op >= SavedUpdate)
        return writeAction(c, op);
    if (op <= DirectoryUsers)
        return directories(c, op);
    if (op == Search || op == FilesList)
        return numbered(c, op);
    if (op == GroupsList || op == GroupsMine)
        return groups(c, op);
    if (op == Unreads)
        return unreads(c);
    if (op == SavedList)
        return saved(c);
    if (!r.has("file"))
        return c.fail(2, "file_id_required");
    const std::string file(text(r, "file"));
    auto             &out = c.out;
    if (op == FilesDownload) {
        if (!c.access.downloadFile)
            return c.fail(16, "file_download_unavailable");
        const bool     binary = flag(r, "binary");
        auto           result = c.access.downloadFile(file, 15000, binary);
        json::Document returned;
        const bool     parsed = returned.parse(result.json, nullptr);
        const V        answer = returned.root();
        if (!parsed || !answer.isObject())
            return c.fail(16, "invalid_download_result");
        if (result.code)
            return c.end(result.code, textOr(answer, "reason", "download_failed"));
        if (text(answer, "id") != file)
            return c.fail(16, "file_identity_mismatch");
        if (binary ? text(answer, "transfer") != "spool" : !answer["data_base64"].isString())
            return c.fail(16, "invalid_download_result");
        copyFields(out, answer, "id name mime size");
        copyFields(out, answer, binary ? "transfer" : "data_base64");
        return c.end();
    }
    std::string form;
    addForm(form, "file", file);
    json::Document doc;
    if (!c.api(operations[op].method, std::move(form), doc))
        return c.failed(16);
    const V info = doc.root()["file"];
    if (text(info, "id") != file)
        return c.fail(16, "file_identity_mismatch");
    out.key("file").beginObject();
    fileFields(out, info);
    out.endObject();
    return c.end();
}

} // namespace

void writeMessageDetails(json::Writer &out, json::Value message, S channel, S workspaceHost) {
    const auto user = message["user_profile"], bot = message["bot_profile"];
    const auto username = message["username"].str(user["name"].str(text(user, "display_name")));
    if (!username.empty())
        put(out, "username", username);
    if (user["real_name"].isString())
        put(out, "real_name", text(user, "real_name"));
    const auto botName = bot["name"].str(text(message, "bot_id").empty() ? S{} : username);
    if (!botName.empty())
        put(out, "bot_name", botName);
    if (message["subtype"].isString())
        put(out, "subtype", text(message, "subtype"));
    const auto ts = text(message, "ts"), thread = text(message, "thread_ts");
    if (validId(channel, "CDG") && validTs(ts)) {
        auto ref = mrkdwn::parseMessageLink(text(message, "permalink"));
        if (workspaceHost.empty() && ref.conv == channel && ref.ts == ts && slackHost(ref.host))
            workspaceHost = ref.host;
        if (!workspaceHost.empty()) {
            if (ref.host != workspaceHost)
                ref.host = workspaceHost;
            ref.conv     = channel;
            ref.ts       = ts;
            ref.threadTs = validTs(thread) && thread != ts ? thread : S{};
            ref.author.clear();
            put(out, "permalink", mrkdwn::messagePermalink(ref));
        }
    }
    out.key("reactions").beginArray();
    for (const auto item : message["reactions"]) {
        const auto name = text(item, "name");
        if (!name.empty() && integer(item, "count", -1) >= 0)
            reaction(out, name, integer(item, "count"));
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
        if (hasWord("messages message items channels", field.key()))
            withAuthorNames(out, field, store);
        else
            out.value(field);
    }
    if (node["ts"].isString() && node.has("files")) {
        auto id = text(node, "user_id");
        if (id.empty())
            id = text(node, "bot_id");
        const auto ref = store.findUser(id);
        if (ref != model::kNoUser) {
            const auto &user = store.user(ref);
            const auto &real = user.realName.empty() ? user.profileName : user.realName;
            if (!node.has("username") && !user.name.empty())
                put(out, "username", user.name);
            if (!node.has("real_name") && !real.empty())
                put(out, "real_name", real);
            if (!node.has("bot_name") && user.bot && !user.name.empty())
                put(out, "bot_name", user.name);
        }
        // Who each <@USER> in the text is, so that a reader needs no lookup.
        const auto                    body = text(node, "text");
        std::vector<std::string_view> named;
        for (size_t at = body.find("<@"); at != body.npos && !node.has("mentions");
             at        = body.find("<@", at + 2)) {
            const auto end = body.find_first_of("|>", at);
            if (end == body.npos)
                break;
            const auto who = body.substr(at + 2, end - at - 2);
            const auto ref = store.findUser(who);
            if (ref == model::kNoUser || std::ranges::find(named, who) != named.end())
                continue;
            const auto &user = store.user(ref);
            const auto &real = user.realName.empty() ? user.profileName : user.realName;
            if (real.empty() && user.name.empty())
                continue;
            if (named.empty())
                out.key("mentions").beginObject();
            named.push_back(who);
            out.key(who).value(real.empty() ? user.name : real);
        }
        if (!named.empty())
            out.endObject();
    }
    out.endObject();
}

bool snapshotLess(const void *context, uint32_t x, uint32_t y) {
    const auto &store = *static_cast<const model::Store *>(context);
    const auto &a = store.conversation(x), &b = store.conversation(y);
    // Unmuted first, then mentions, then direct conversations, then the newest.
    if (a.muted != b.muted)
        return b.muted;
    if (bool(a.mentions) != bool(b.mentions))
        return bool(a.mentions);
    if (a.isDirect() != b.isDirect())
        return a.isDirect();
    return a.latest > b.latest;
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
    const int op = lookup(text(r, "action"));
    return (op >= ChannelsList && op <= SavedList);
}

std::shared_ptr<const CatalogDirectory> snapshotCatalogDirectory(const model::Store &store) {
    auto directory = std::make_shared<CatalogDirectory>();
    for (model::UserRef i = 0; i < store.userCount(); ++i) {
        const auto &u = store.user(i);
        if (!u.name.empty() && !u.deleted)
            addPair(directory->handles, str::asciiLower(u.name), u.id);
    }
    for (model::ConvRef i = 0; i < store.conversationCount(); ++i) {
        const auto &c    = store.conversation(i);
        const bool  dm   = c.kind == model::ConvKind::Dm;
        const int   kind = dm ? 0 : c.kind == model::ConvKind::Group ? 1 : c.extShared ? 2 : 3;
        const auto &peer = store.user(c.dmUser);
        if (dm && !peer.id.empty())
            addPair(directory->direct, peer.id, c.id);
        std::string packed(1, char('0' + kind * 2 + c.muted));
        if (dm && !peer.name.empty()) {
            packed += '@';
            packed += peer.name;
        } else
            packed += c.name.empty() ? store.displayName(i) : c.name;
        addPair(directory->rooms, c.id, packed);
    }
    return directory;
}

bool isCatalogAction(std::string_view action) {
    return lookup(action) >= 0;
}
bool isCatalogMutation(std::string_view action) {
    return lookup(action) >= SavedUpdate;
}
bool isCatalogWriteMethod(std::string_view method) {
    for (int op = SavedUpdate; op < OpCount; ++op)
        if (method == operations[op].method)
            return true;
    return false;
}

std::string snapshotUnreads(const model::Store &store, bool includeMessages) {
    std::vector<model::ConvRef> rows;
    for (model::ConvRef i = 0; i < store.conversationCount(); ++i) {
        const auto &c = store.conversation(i);
        if (c.member && (c.unread || c.mentions))
            rows.push_back(i);
    }
    sortRefs(rows, snapshotLess, &store);
    W out;
    out.beginArray();
    for (auto i : rows) {
        const auto &c = store.conversation(i);
        out.beginObject();
        put(out, "id", c.id);
        put(out, "name", c.name);
        putInt(out, "unread", int64_t(c.unread));
        putInt(out, "mentions", int64_t(c.mentions));
        putBool(out, "muted", c.muted);
        put(out, "last_read", model::formatTs(c.lastRead));
        put(out, "latest", model::formatTs(c.latest));
        if (includeMessages) {
            out.key("messages").beginArray();
            int count = 0;
            for (auto it = c.messages.rbegin();
                 it != c.messages.rend() && it->ts > c.lastRead && count < 3;
                 ++it) {
                if (it->user == store.me || it->isReply())
                    continue;
                const auto &author = store.user(it->user);
                out.beginObject();
                put(out, "ts", model::formatTs(it->ts));
                put(out, "user", author.id);
                put(out, "text", S(it->text).substr(0, utf8::truncateAt(it->text, 2048)));
                put(out, "user_id", author.id);
                if (!author.name.empty())
                    put(out, "username", author.name);
                if (!author.realName.empty())
                    put(out, "real_name", author.realName);
                if (!it->subtype().empty())
                    put(out, "subtype", it->subtype());
                if (it->extra && !it->extra->botName.empty())
                    put(out, "bot_name", it->extra->botName);
                put(out, "permalink", store.permalink(i, it->ts, it->threadTs));
                out.key("reactions").beginArray();
                for (const auto &item : it->reactions)
                    reaction(out, item.name, int64_t(item.count));
                out.endArray();
                MessageFiles files;
                const auto   add = [&](const model::File &f) {
                    const bool stub = f.name.empty() && f.title.empty() && f.mime.empty();
                    files.add({{f.id, f.name, f.title, f.mime}, stub && !f.size ? -1 : f.size});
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
    Ctx c{r, api, access, workspaceHost, user, base::monotonicMs() + 60000, enterprise, W{}, {}};
    c.out.beginObject();
    const int code = run(c);
    return {code, c.out.take()};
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
    str::Splitter parts(path.substr(slash + 1), '/');
    for (S part; parts.next(&part);) {
        const auto decoded = net::percentDecode(part);
        if (decoded.empty() || decoded == "." || decoded == ".." || !plain(decoded, 1024) ||
            decoded.find_first_of("/\\") != S::npos)
            return false;
    }
    return true;
}

// The byte sink of one download, and what its answer is checked against.
class FileBody final : public net::Handler {
public:
    bool body(const char *chunk, size_t count) override {
        if (count > size - received) {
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

    void deliver(const net::Response &response) {
        int         code = 16;
        const char *why  = nullptr;
        if (!allowed()) {
            code = 30;
            why  = "local_file_permission_required";
        } else if (exceeded)
            why = "file_size_mismatch";
        else if (writeFailed)
            why = "file_spool_write_failed";
        else if (response.status != 200 || !response.error.empty())
            why = "file_download_failed";
        else if (received != size)
            why = "file_size_mismatch";
        else {
            const auto length   = str::trim(response.header("Content-Length"));
            const auto encoding = str::trim(response.header("Content-Encoding"));
            if (!length.empty() && (encoding.empty() || str::iequals(encoding, "identity"))) {
                uint64_t declared = 0;
                const auto [end, ec] =
                    std::from_chars(length.data(), length.data() + length.size(), declared);
                if (ec != std::errc{} || end != length.data() + length.size() || declared != size)
                    why = "file_size_mismatch";
            }
            if (!why &&
                str::asciiLower(response.header("Content-Type")).starts_with("text/html") &&
                !str::asciiLower(mime).starts_with("text/html"))
                why = "unexpected_file_content_type";
            if (!why && spool && !spool->commit())
                why = "file_spool_commit_failed";
        }
        if (why)
            return reply(done, code, why);
        W out;
        out.beginObject();
        put(out, "id", id);
        put(out, "name", name);
        put(out, "mime", mime);
        putInt(out, "size", int64_t(size));
        if (spool)
            put(out, "transfer", "spool");
        else
            put(out, "data_base64", crypto::base64(bytes));
        done({0, out.endObject().take()});
    }

    std::shared_ptr<AttachmentSpool> spool;
    std::string bytes; // used only by explicitly requested base64 and legacy clients
    std::string id, name, mime;
    prim::Fn<bool()>            allowed;
    prim::Fn<void(Result)>      done;
    size_t                      size = 0, received = 0;
    bool                        exceeded = false, writeFailed = false;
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
    const auto  size = file["size"];
    const S     url  = file["url_private_download"].str(text(file, "url_private"));
    int         code = 16;
    const char *why  = nullptr;
    if (!validId(id, "F") || text(file, "id") != id)
        why = "file_identity_mismatch";
    else if (!fileAllowed || !fileAllowed()) {
        code = 30;
        why  = "local_file_permission_required";
    } else if (!size.isInt() || size.integer() < 0 || size.integer() > int64_t(fileLimit))
        why = "file_size_unavailable_or_too_large";
    else if (!fileLocation(url, id) || flag(file, "is_external"))
        why = "unrecognized_private_file_location";
    else if (timeoutMs <= 0) {
        code = 15;
        why  = "timeout";
    }
    if (why)
        return reply(done, code, why);
    auto spool = openAttachment ? openAttachment() : nullptr;
    if (openAttachment && !spool)
        return reply(done, 16, "file_spool_unavailable");
    auto sink          = std::make_shared<FileBody>();
    sink->streamBody   = true;
    sink->streamErrors = bool(spool);
    sink->spool        = std::move(spool);
    sink->size         = size_t(size.integer());
    sink->id           = id;
    sink->name         = text(file, "name");
    sink->mime         = text(file, "mimetype");
    sink->allowed      = std::move(fileAllowed);
    sink->done         = std::move(done);
    net::Request req;
    req.url          = url;
    req.timeoutMs    = std::min(15000, timeoutMs);
    req.maxRedirects = 0;
    req.handler      = sink;
    fetch(std::move(req), [sink](net::Response response) {
        sink->deliver(response);
        // The callbacks belong to this answer, not to the transport's handler.
        sink->allowed = nullptr;
        sink->done    = nullptr;
    });
}

namespace {
struct Download {
    slack::SlackBackend             *backend;
    std::shared_ptr<bool>            alive;
    int64_t                          until;
    std::string                      fileId;
    prim::Fn<bool()>                 active;
    prim::Fn<bool(json::Value)>      fileAllowed;
    prim::Fn<void(Result)>           done;
    OpenAttachment                   openAttachment;
    json::Document                   metadata; // the answer of files.info

    bool current() const { return *alive && active(); }
    void finish(Result result) const {
        if (!current())
            return reply(done, 15, "cancelled");
        done(std::move(result));
    }
};
} // namespace

void startCatalogDownload(
    slack::SlackBackend        &backend,
    std::string                 fileId,
    int                         timeoutMs,
    prim::Fn<bool()>            active,
    prim::Fn<bool(json::Value)> fileAllowed,
    prim::Fn<void(Result)>      done,
    OpenAttachment              openAttachment
) {
    int         code = 15;
    const char *why  = nullptr;
    if (!fileAllowed) {
        code = 30;
        why  = "local_file_permission_required";
    } else if (!validId(fileId, "F")) {
        code = 2;
        why  = "invalid_file_id";
    } else if (!active())
        why = "cancelled";
    else if (timeoutMs <= 0)
        why = "timeout";
    if (why)
        return reply(done, code, why);
    auto job            = std::make_shared<Download>();
    job->backend        = &backend;
    job->alive          = backend.alive();
    job->until          = base::monotonicMs() + std::min(15000, timeoutMs);
    job->fileId         = std::move(fileId);
    job->active         = std::move(active);
    job->fileAllowed    = std::move(fileAllowed);
    job->done           = std::move(done);
    job->openAttachment = std::move(openAttachment);
    std::string form;
    addForm(form, "file", job->fileId);
    backend.apiOnce(
        "files.info",
        std::move(form),
        int(job->until - base::monotonicMs()),
        [job](json::Document doc, std::string error) {
            if (!job->current())
                return reply(job->done, 15, "cancelled");
            if (!error.empty())
                return job->done(agent_cli::error(16, error));
            job->metadata = std::move(doc);
            // Credentials are attached only when the fixed file ID and Slack
            // download URL have matched. A 3xx never gets a second request.
            fetchCatalogFile(
                job->metadata.root()["file"],
                job->fileId,
                int(job->until - base::monotonicMs()),
                [job](net::Request req, prim::Fn<void(net::Response)> answer) {
                    slack::addAuthHeaders(req.headers, job->backend->auth());
                    job->backend->client().send(std::move(req), std::move(answer));
                },
                [job] {
                    return job->current() && job->fileAllowed(job->metadata.root()["file"]);
                },
                [job](Result result) { job->finish(std::move(result)); },
                std::move(job->openAttachment)
            );
        }
    );
}

} // namespace agent_cli

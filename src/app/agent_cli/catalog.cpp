#include "app/agent_cli/catalog.h"
#include "app/agent_cli/mentions.h"

#include "app/model/store.h"
#include "app/mrkdwn/mrkdwn.h"

#include <vector>

namespace agent_cli {

namespace {

using namespace detail;
using V = json::Value;
using W = json::Writer;
using S = std::string_view;

bool validTs(S s) {
    return decimalTs(s, 11);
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
        if (!node.has("mentions")) {
            writeMentions(out, text(node, "text"), [&](S id) -> S {
                const auto ref = store.findUser(id);
                if (ref == model::kNoUser)
                    return {};
                const auto &user = store.user(ref);
                const auto &real = user.realName.empty() ? user.profileName : user.realName;
                return real.empty() ? user.name : real;
            });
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

} // namespace agent_cli

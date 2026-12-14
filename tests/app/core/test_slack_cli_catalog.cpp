// Fixed CLI operations use the signed-in workspace; all Slack replies here are fixtures.
#include "app/slack/slack_json.h"
#include "app/agent_cli/catalog.h"
#include "app/model/store.h"
#include "net/net.h"
#include "support/fake_slack_server.h"
#include "support/test.h"

#include <map>
#include <tuple>
#include <vector>

#include "slack_cli_catalog_fixture.h"

using namespace cli_catalog_fixture;

TEST("catalog: the Slack directory follows cursors, filters names and omits unrelated fields") {
    Fixture f{
        {{"conversations.list",
          R"({"channels":[{"id":"C1","name":"old"}],"response_metadata":{"next_cursor":"more"}})",
          {{"limit", "200"}}},
         {"conversations.list",
          R"({"channels":[{"id":"C2","name":"Support","is_private":true,"irrelevant":"hidden"}]})",
          {{"cursor", "more"}}}}
    };
    auto channels = resultJson(f.run("channels list", R"("query":"SUP","limit":2)"));
    CHECK(channels.root()["channels"].size() == 1);
    CHECK(channels.root()["channels"][0]["id"].str() == "C2");
    CHECK(channels.root()["channels"][0]["type"].str() == "private_channel");
    CHECK(!channels.root()["channels"][0].has("irrelevant"));
    Fixture mine{
        {{"users.conversations",
          R"({"channels":[]})",
          {{"user", "UME"}, {"types", "public_channel"}}}}
    };
    CHECK(resultJson(mine.run("channels mine", R"("type":"public_channel")"))
              .root()["channels"]
              .isArray());
    Fixture users{
        {{"users.list",
          R"({"members":[{"id":"UOLD","deleted":true,"name":"other"},{"id":"U2","name":"alias","profile":{"display_name":"Pat","email":"pat@example.invalid","private_field":"hidden"}}]})"}}
    };
    auto found = resultJson(users.run("users search", R"("query":"PAT@")"));
    CHECK(found.root()["users"].size() == 1);
    CHECK(found.root()["users"][0]["id"].str() == "U2");
    CHECK(!found.root()["users"][0].has("private_field"));
}

TEST("catalog: live search and files use numbered Slack pagination") {
    Fixture search{
        {{"search.messages",
          R"({"messages":{"total":5,"matches":[{"channel":{"id":"C1"},"ts":"12.000001","text":"body"}],"paging":{"page":1,"pages":3}}})",
          {{"query", "in:general from:alex has:link"}, {"page", "1"}, {"count", "2"}}}}
    };
    auto docs =
        resultJson(search.run("search", R"("query":"in:general from:alex has:link","limit":2)"));
    CHECK(docs.root()["next_cursor"].str() == "p:2");
    CHECK(docs.root()["messages"][0]["channel"].str() == "C1");
    Fixture files{
        {{"files.list",
          R"({"files":[{"id":"F1","name":"test.txt","url_private":"private"}],"paging":{"pages":2}})",
          {{"channel", "C1"}, {"types", "text"}, {"page", "2"}}}}
    };
    auto result =
        resultJson(files.run("files list", R"("channel":"C1","type":"text","cursor":"p:2")"));
    CHECK(result.root()["next_cursor"].str().empty());
    CHECK(!result.root()["files"][0].has("url_private"));
    Fixture info{{{"files.info", R"({"file":{"id":"F2"}})", {{"file", "F1"}}}}};
    CHECK(info.run("files info", R"("file":"F1")").code != 0);
}

TEST("catalog: saved items can hydrate their exact message and groups filter by membership") {
    Fixture saved{
        {{"saved.list",
          R"({"saved_items":[{"item_id":"C1","item_type":"message","ts":"123.000001","state":"saved"}]})",
          {{"filter", "saved"}}},
         {"conversations.history",
          R"({"messages":[{"ts":"123.000002","text":"other"},{"ts":"123.000001","text":"requested"}]})",
          {{"channel", "C1"},
           {"oldest", "123.000001"},
           {"latest", "123.000001"},
           {"inclusive", "true"}}}}
    };
    auto items = resultJson(saved.run("saved list", R"("include_messages":true)"));
    CHECK(items.root()["items"][0]["message"]["text"].str() == "requested");
    Fixture groups{
        {{"usergroups.list",
          R"({"usergroups":[{"id":"S1","users":["UOTHER"]},{"id":"S2","users":["UME","UOTHER"],"name":"Ops"}]})",
          {{"include_users", "true"}, {"include_disabled", "false"}}}}
    };
    auto mine = resultJson(groups.run("groups mine"));
    CHECK(mine.root()["groups"].size() == 1);
    CHECK(mine.root()["groups"][0]["id"].str() == "S2");
    CHECK(!mine.root()["groups"][0].has("users"));
}

TEST("catalog: unread snapshots respect mentions, muted channels, pagination and message opt-in") {
    model::Store store;
    model::User  author;
    author.id = "UOTHER";
    store.addUser(std::move(author));
    for (auto name : {"C1", "C2", "C3"}) {
        model::Conversation c;
        c.id              = name;
        c.name            = name;
        c.unread          = 2;
        c.mentions        = name[1] != '1';
        c.muted           = name[1] == '3';
        c.latest          = 123000001;
        auto           id = store.addConversation(std::move(c));
        model::Message m;
        m.ts   = 123000001;
        m.user = store.findUser("UOTHER");
        m.text = "unread";
        store.addMessage(id, std::move(m));
    }
    Fixture f;
    f.access.unreads = agent_cli::snapshotUnreads(store, true);
    auto page        = resultJson(f.run("unreads", R"("include_messages":true,"limit":1)"));
    CHECK(page.root()["channels"][0]["id"].str() == "C2");
    CHECK(page.root()["channels"][0]["messages"][0]["text"].str() == "unread");
    CHECK(page.root()["next_cursor"].str() == "o:1");
    auto mentions = resultJson(f.run("unreads", R"("mentions_only":true,"include_muted":true)"));
    CHECK(mentions.root()["channels"].size() == 2);
    CHECK(!mentions.root()["channels"][0].has("messages"));
}

TEST("catalog: every fixed mutation previews without dispatch and submits once on apply") {
    struct Op {
        S action, method, fields, key, value;
    };
    for (const auto &[action, method, fields, key, value] : std::vector<Op>{
             {"reaction add",
              "reactions.add",
              R"("channel":"C1","ts":"123.000001","emoji":"+1")",
              "name",
              "+1"},
             {"reaction remove",
              "reactions.remove",
              R"("channel":"C1","ts":"123.000001","emoji":"eyes")",
              "timestamp",
              "123.000001"},
             {"channel mark",
              "conversations.mark",
              R"("channel":"C1","ts":"123.000001")",
              "ts",
              "123.000001"},
             {"channel join", "conversations.join", R"("channel":"C1")", "channel", "C1"},
             {"channel leave", "conversations.leave", R"("channel":"G1")", "channel", "G1"},
             {"saved update",
              "saved.update",
              R"("item":"C1","ts":"123.000001","date_due":0,"mark":"completed")",
              "date_due",
              "0"},
             {"saved clear-completed", "saved.clearCompleted", "", "", ""},
             {"groups create",
              "usergroups.create",
              R"("name":"On call","handle":"on-call","channels":["C1","C2"])",
              "channels",
              "C1,C2"},
             {"groups update",
              "usergroups.update",
              R"("group":"S1","description":"changed")",
              "description",
              "changed"},
             {"groups members",
              "usergroups.users.update",
              R"("group":"S1","users":["UME","U2"])",
              "users",
              "UME,U2"}
         }) {
        CHECK(agent_cli::isCatalogMutation(action));
        CHECK(agent_cli::isCatalogWriteMethod(method));
        Fixture f;
        auto    preview = resultJson(f.run(action, fields));
        CHECK(preview.root()["status"].str() == "dry_run");
        std::string ack =
            action == "groups create" ? R"({"ok":true,"usergroup":{"id":"S9"}})" : R"({"ok":true})";
        if (action == "groups members")
            ack = R"({"ok":true,"usergroup":{"id":"S1","users":["U2","UME"]}})";
        f.expected.push_back({std::string(method), ack, {}});
        if (!key.empty())
            f.expected.back().parameters.emplace(key, value);
        std::string apply(fields);
        if (!apply.empty())
            apply += ",";
        apply += R"("apply":true)";
        CHECK(resultJson(f.run(action, apply)).root()["status"].str() == "done");
        CHECK(f.index == 1);
    }
}

TEST("catalog: self-membership preserves other users and rejects uncertain or invalid writes") {
    Fixture join{
        {{"usergroups.users.list", R"({"users":["U2"]})", {{"usergroup", "S1"}}},
         {"usergroups.users.update", R"({"ok":true})", {{"users", "U2,UME"}}},
         {"usergroups.users.list", R"({"users":["U2","UME"]})"}}
    };
    CHECK(join.run("groups join", R"("group":"S1","apply":true)").code == 0);
    Fixture leave{{{"usergroups.users.list", R"({"users":["UME"]})"}}};
    CHECK(leave.run("groups leave", R"("group":"S1","apply":true)").code == 30);
    Fixture noSideEffects;
    CHECK(
        noSideEffects
            .run(
                "saved update",
                R"("channel":"C1","item":"COTHER","ts":"123.000001","mark":"completed","apply":true)"
            )
            .code == 2
    );
    CHECK(
        noSideEffects.run("groups members", R"("group":"S1","users":["U1","U1"],"apply":true)")
            .code == 2
    );
    CHECK(
        noSideEffects.run("files download", R"("file":"F1","url":"https://example.invalid")")
            .code == 2
    );
    CHECK(noSideEffects.run("files info", R"("file":"F1","apply":true)").code == 2);
    Fixture timeout{{{"conversations.join", "", {}, "timeout"}}};
    CHECK(
        resultJson(timeout.run("channel join", R"("channel":"C1","apply":true)"), 31)
            .root()["status"]
            .str() == "unknown"
    );
    Fixture refused{
        {{"conversations.join",
          R"({"ok":false,"error":"restricted_action"})",
          {},
          "restricted_action"}}
    };
    CHECK(refused.run("channel join", R"("channel":"C1","apply":true)").code == 30);
}

TEST("catalog: file downloads validate metadata and bound the real streamed bytes") {
    const auto run =
        [](S url, S returnedId, int64_t declared, size_t received, int status, int &requests) {
            json::Writer w;
            w.beginObject()
                .key("id")
                .value(returnedId)
                .key("name")
                .value("sample.txt")
                .key("mimetype")
                .value("text/plain")
                .key("size")
                .value(declared)
                .key("url_private_download")
                .value(url)
                .endObject();
            json::Document meta;
            if (!CHECK(meta.parse(w.take())))
                return Result{2, "{}"};
            Result result{-1, {}};
            agent_cli::fetchCatalogFile(
                meta.root(),
                "F1",
                5000,
                [&](net::Request req, auto reply) {
                    ++requests;
                    CHECK(req.url == url);
                    CHECK(req.method == "GET");
                    CHECK(req.maxRedirects == 0);
                    REQUIRE(req.handler);
                    CHECK(req.handler->streamBody);
                    std::string   bytes(received, 'a');
                    net::Response response;
                    response.status = status;
                    if (status == 200 && !req.handler->body(bytes.data(), bytes.size()))
                        response.error = "sink";
                    reply(std::move(response));
                },
                [] { return true; },
                [&](Result r) { result = std::move(r); }
            );
            return result;
        };
    const S good  = "https://files.slack.com/files-pri/T1-F1/download/sample.txt";
    int     calls = 0;
    auto    ok    = resultJson(run(good, "F1", 3, 3, 200, calls));
    CHECK(ok.root()["data_base64"].str() == "YWFh");
    CHECK(ok.root()["name"].str() == "sample.txt");
    CHECK(calls == 1);
    CHECK(run(good, "F2", 3, 3, 200, calls).code != 0);
    for (S bad :
         {"https://files.slack.com.evil.invalid/files-pri/T1-F1/f",
          "https://files.slack.com@evil.invalid/files-pri/T1-F1/f",
          "http://files.slack.com/files-pri/T1-F1/f",
          "https://files.slack.com/files-pri/T1-F10/f",
          "https://files.slack.com/files-pri/T1-F1/%2e%2e/file",
          "https://files.slack.com/files-pri/T1-F1/a%2Fb"})
        CHECK(run(bad, "F1", 3, 3, 200, calls).code != 0);
    CHECK(run(good, "F1", 6 * 1024 * 1024, 1, 200, calls).code != 0);
    CHECK(calls == 1);
    CHECK(run(good, "F1", 2, 3, 200, calls).code != 0);
    CHECK(run(good, "F1", 3, 2, 200, calls).code != 0);
    CHECK(run(good, "F1", 3, 0, 302, calls).code != 0);
    CHECK(calls == 4);
}

#ifndef _WIN32
TEST("catalog: live search uses the local Slack HTTP fixture") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(
        fakeslack::ctl(
            "POST",
            "/_ctl/set",
            R"({"search.messages":{"ok":true,"messages":{"matches":[{"ts":"123.000001","text":"fixture"}]}}})"
        )
            .ok()
    );
    json::Document request;
    REQUIRE(request.parse(R"({"workspace":"T1","action":"search","query":"in:general"})"));
    const auto call = [](S method, std::string form, json::Document &out, int) {
        auto res = fakeslack::ctl("POST", "/api/" + std::string(method), std::move(form));
        return res.ok() && out.parse(res.body) ? std::string() : std::string("fixture_error");
    };
    auto result = resultJson(agent_cli::executeCatalog(request.root(), call, "UME", {}));
    CHECK(result.root()["messages"][0]["text"].str() == "fixture");
}
#endif

TEST("catalog: permalink search opens the matching reply instead of a different message") {
    Fixture f{
        {{"conversations.replies",
          R"({"messages":[{"ts":"1700000000.000001","text":"root"},{"ts":"1700000000.123456","thread_ts":"1700000000.000001","channel":"COTHER","text":"wrong channel"},{"ts":"1700000000.123456","thread_ts":"1700000000.000009","text":"wrong thread"},{"ts":"1700000000.123456","thread_ts":"1700000000.000001","text":"reply"}]})",
          {{"channel", "C1"}, {"ts", "1700000000.000001"}, {"latest", "1700000000.123456"}}}}
    };
    auto response = resultJson(f.run(
        "search",
        R"("query":"https://fixture.slack.com/archives/C1/p1700000000123456?thread_ts=1700000000.000001")"
    ));
    CHECK(response.root()["messages"].size() == 1);
    CHECK(response.root()["messages"][0]["text"].str() == "reply");
    CHECK(response.root()["messages"][0]["channel"].str() == "C1");
}

TEST("catalog: reads keep stable file IDs and group membership pages") {
    Fixture f{
        {{"files.info",
          R"({"file":{"id":"F1","name":"sample","size":0,"url_private_download":"private"}})",
          {{"file", "F1"}}}}
    };
    auto metadata = resultJson(f.run("files info", R"("file":"F1")"));
    CHECK(metadata.root()["file"]["id"].str() == "F1");
    CHECK(!metadata.root()["file"].has("url_private_download"));
    f.access.downloadFile = [](const std::string &id, int timeout, bool) {
        CHECK(id == "F1" && timeout <= 15000);
        return Result{
            0, R"({"id":"F1","name":"sample","mime":"text/plain","size":0,"data_base64":""})"
        };
    };
    CHECK(resultJson(f.run("files download", R"("file":"F1")")).root()["name"].str() == "sample");
    const std::string groups =
        R"({"usergroups":[{"id":"S1","users":["U1"]},{"id":"S2","users":["U2"]}]})";
    Fixture paging{
        {{"usergroups.list", groups, {{"include_users", "true"}}}, {"usergroups.list", groups}}
    };
    auto first = resultJson(paging.run("groups list", R"("limit":1,"include_users":true)"));
    CHECK(first.root()["next_cursor"].str() == "o:1");
    CHECK(first.root()["groups"][0]["users"][0].str() == "U1");
    auto second = resultJson(paging.run("groups list", R"("limit":1,"cursor":"o:1")"));
    CHECK(second.root()["groups"][0]["id"].str() == "S2");
    CHECK(!second.root()["groups"][0].has("users"));
    Fixture re{{{"reactions.add", R"({"ok":true})", {{"name", "wave::skin-tone-4"}}}}};
    CHECK(
        re.run(
              "reaction add",
              R"("apply":true,"channel":"C1","ts":"123.000001","emoji":"wave::skin-tone-4")"
        )
            .code == 0
    );
}

TEST("catalog: a file-only search, permalink and saved message expose only safe file handles") {
    const std::string message =
        R"({"channel":{"id":"C1"},"ts":"1700000000.012345","files":[{"id":"F1","name":"hello.txt","title":"Hello","size":6,"mimetype":"text/plain","url_private":"hidden.example.invalid","thumb_80":"hidden.example.invalid","permalink":"hidden.example.invalid"}]})";
    const std::string link = "https://sample.slack.com/archives/C1/p1700000000012345";
    Fixture           f{
        {{"search.messages", R"({"messages":{"matches":[)" + message + "]}}"},
         {"conversations.history", R"({"messages":[)" + message + "]}"},
         {"saved.list",
          R"({"saved_items":[{"item_type":"message","item_id":"C1","ts":"1700000000.012345","message":)" +
              message + "}]}"}}
    };
    auto search = resultJson(f.run("search", R"("query":"in:test has:file")"));
    auto direct = resultJson(f.run("search", R"("query":")" + link + "\""));
    auto saved  = resultJson(f.run("saved list", R"("include_messages":true)"));
    for (auto row :
         {search.root()["messages"][0],
          direct.root()["messages"][0],
          saved.root()["items"][0]["message"]}) {
        auto files = row["files"];
        REQUIRE(files.size() == 1 && files[0].isObject());
        CHECK(files[0].size() == 5 && files[0]["id"].str() == "F1");
        CHECK(files[0]["title"].str() == "Hello");
        CHECK(json::write(row).find("hidden.example.invalid") == std::string::npos);
    }
    const auto     id = search.root()["messages"][0]["files"][0]["id"].str();
    json::Document metadata;
    REQUIRE(metadata.parse(
        R"({"id":"F1","name":"hello.txt","mimetype":"text/plain","size":6,"url_private_download":"https://files.slack.com/files-pri/T1-F1/download/hello.txt"})"
    ));
    int  gets    = 0;
    bool granted = false, revoke = false;
    f.access.downloadFile = [&](const std::string &file, int timeout, bool) {
        Result result{-1, {}};
        agent_cli::fetchCatalogFile(
            metadata.root(),
            file,
            timeout,
            [&](net::Request req, auto reply) {
                ++gets;
                CHECK(req.method == "GET" && req.maxRedirects == 0);
                CHECK(req.handler->body("Hello\n", 6));
                if (revoke)
                    granted = false;
                net::Response response;
                response.status = 200;
                reply(std::move(response));
            },
            [&] { return granted; },
            [&](Result r) { result = std::move(r); }
        );
        return result;
    };
    const std::string arg = R"("file":")" + std::string(id) + "\"";
    CHECK(f.run("files download", arg).code == 30);
    CHECK(gets == 0);
    granted         = true;
    auto downloaded = resultJson(f.run("files download", arg));
    CHECK(downloaded.root()["id"].str() == id && downloaded.root()["size"].integer() == 6);
    CHECK(downloaded.root()["data_base64"].str() == "SGVsbG8K");
    CHECK(gets == 1);
    revoke        = true;
    auto withheld = resultJson(f.run("files download", arg), 30);
    CHECK(gets == 2 && !withheld.root().has("data_base64"));
}

TEST("catalog: a cached file-only unread has a usable handle and no private media paths") {
    model::Store store;
    model::User  author;
    author.id = "UOTHER";
    store.addUser(std::move(author));
    model::Conversation c;
    c.id                = "C1";
    c.unread            = 1;
    c.latest            = 1700000000012345;
    auto           conv = store.addConversation(std::move(c));
    json::Document message;
    REQUIRE(message.parse(
        R"({"ts":"1700000000.012345","user":"UOTHER","subtype":"file_share","files":[{"id":"F1","name":"fixture.txt","title":"Fixture Title","mimetype":"text/plain","size":6,"url_private":"hidden.private.invalid"}],"attachments":[{"is_msg_unfurl":true,"files":[{"id":"F1"}]}]})"
    ));
    store.addMessage(conv, slack::mapjson::toMessage(message.root(), store));
    auto           snippets = agent_cli::snapshotUnreads(store, true);
    json::Document result;
    REQUIRE(result.parse(snippets));
    auto row = result.root()[0]["messages"][0];
    CHECK(row["text"].str().empty() && row["subtype"].str() == "file_share");
    CHECK(row["files"].size() == 1 && row["files"][0]["id"].str() == "F1");
    CHECK(row["files"][0]["size"].integer() == 6);
    CHECK(row["files"][0]["title"].str() == "Fixture Title");
    CHECK(snippets.find("hidden.private.invalid") == std::string::npos);
    CHECK(agent_cli::snapshotUnreads(store, false).find("fixture.txt") == std::string::npos);
}

TEST("catalog: the grants limit bounds spooled downloads; base64 stays at 5 MiB") {
    struct Sink final : agent_cli::AttachmentSpool {
        size_t bytes = 0;
        bool   write(const char *, size_t count) override { return bytes += count, true; }
        bool   commit() override { return true; }
    };
    const auto metadata = [](size_t size) -> std::shared_ptr<json::Document> {
        auto doc = std::make_shared<json::Document>();
        CHECK(doc->parse(
            R"({"id":"F1","name":"big.zip","mimetype":"application/zip","url_private_download":"https://files.slack.com/files-pri/T1-F1/download/big.zip","size":)" +
            std::to_string(size) + "}"
        ));
        return doc;
    };
    int        gets = 0, timeout = 0;
    const auto download = [&](json::Value file, bool spooled, size_t limit) {
        Result result{-1, {}};
        agent_cli::fetchCatalogFile(
            file,
            "F1",
            600000,
            [&](net::Request req, auto reply) {
                ++gets;
                timeout                = req.timeoutMs;
                const size_t      size = size_t(file["size"].integer());
                const std::string block(64 * 1024, 'x');
                for (size_t sent = 0; sent < size; sent += block.size())
                    CHECK(req.handler->body(block.data(), std::min(block.size(), size - sent)));
                net::Response response;
                response.status = 200;
                reply(std::move(response));
            },
            [] { return true; },
            [&](Result r) { result = std::move(r); },
            spooled ? agent_cli::OpenAttachment([] { return std::make_shared<Sink>(); })
                    : agent_cli::OpenAttachment{},
            limit
        );
        return result;
    };
    constexpr size_t mib  = 1024 * 1024;
    const auto       six  = metadata(6 * mib);
    const auto       code = [](const Result &r, std::string_view why) {
        return r.code == 16 && r.json.find(why) != std::string::npos;
    };
    // The default limit refuses 6 MiB before any request, spooled or not.
    CHECK(code(
        download(six->root(), true, agent_cli::defaultDownloadLimit), "file_exceeds_download_limit"
    ));
    CHECK(code(download(six->root(), false, 64 * mib), "file_size_unavailable_or_too_large"));
    CHECK(gets == 0);
    // A raised limit lets the spooled download through, with the longer deadline.
    const auto spooled = download(six->root(), true, 8 * mib);
    CHECK(spooled.code == 0 && spooled.json.find(R"("transfer":"spool")") != std::string::npos);
    CHECK(gets == 1 && timeout == agent_cli::spoolDeadlineMs(6 * mib));
    // No grant goes past the HTTP layer's body limit.
    const auto huge = metadata(agent_cli::maxDownloadLimit + 1);
    CHECK(code(download(huge->root(), true, SIZE_MAX), "file_size_unavailable_or_too_large"));
    CHECK(gets == 1);
}

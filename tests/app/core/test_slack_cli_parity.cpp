// Workspace CLI parity against synthetic Slack pages. No desktop account is involved.
#include "app/model/store.h"
#include "slack_cli_catalog_fixture.h"

using namespace cli_catalog_fixture;

namespace {
constexpr S directoryPage = R"({"channels":[
    {"id":"C3","name":"third","num_members":25,"topic":{"value":"partners"}},
    {"id":"C1","name":"first","num_members":3,"is_private":true,"purpose":{"value":"Partner startups"}},
    {"id":"C2","name":"second","num_members":35,"purpose":{"value":"Operations"}},
    {"id":"C4","is_archived":true,"name":"archived"}]})";

agent_cli::CatalogAccess roster() {
    model::Store store;
    model::User  u;
    u.id            = "UAL";
    u.name          = "alex";
    const auto peer = store.addUser(std::move(u));
    for (auto [id, name, kind] :
         {std::tuple<S, S, model::ConvKind>{"D1", "alex", model::ConvKind::Dm},
          {"G1", "alex-sam", model::ConvKind::Group},
          {"C1", "platform", model::ConvKind::Channel},
          {"C2", "external", model::ConvKind::Channel},
          {"C3", "silenced", model::ConvKind::Channel}}) {
        model::Conversation c;
        c.id        = id;
        c.name      = name;
        c.kind      = kind;
        c.extShared = (id == "C2");
        c.muted     = (id == "C3");
        if (kind == model::ConvKind::Dm)
            c.dmUser = peer;
        store.addConversation(std::move(c));
    }
    agent_cli::CatalogAccess access;
    access.directory = agent_cli::snapshotCatalogDirectory(store);
    return access;
}
} // namespace

TEST("catalog parity: topic and purpose filter before global sort and stable cursor pagination") {
    const std::string query =
        R"("query":"partner","query_targets":"topic,purpose","sort":"popularity","limit":1)";
    Fixture f{
        {{"conversations.list", std::string(directoryPage)},
         {"conversations.list", std::string(directoryPage)}}
    };
    auto       first = resultJson(f.run("channels list", query));
    const auto row   = first.root()["channels"][0];
    CHECK(row["id"].str() == "C3");
    CHECK(row["member_count"].integer() == 25);
    CHECK(row["topic"].str() == "partners");
    CHECK(first.root()["next_cursor"].str() == "o:1");
    auto second = resultJson(f.run("channels list", query + R"(,"cursor":"o:1")"));
    CHECK(second.root()["channels"][0]["id"].str() == "C1");
    CHECK(second.root()["channels"][0]["purpose"].str() == "Partner startups");
    CHECK(second.root()["next_cursor"].str().empty());
    Fixture dirs{
        {{"conversations.list", std::string(directoryPage)},
         {"users.conversations",
          R"({"channels":[]})",
          {{"types", "public_channel,private_channel"}}}}
    };
    auto channels = resultJson(dirs.run("directory channels", R"("limit":999)"));
    CHECK(channels.root()["channels"].size() == 3);
    CHECK(channels.root()["channels"][0]["name"].str() == "#first");
    CHECK(dirs.run("channels mine").code == 0);
    CHECK(dirs.run("channels list", R"("query_targets":"purpose,secret")").code == 2);
    CHECK(dirs.run("channels mine", R"("limit":1000)").code == 2);
}

TEST("catalog parity: user ranks, profile title, DM and exact deactivated user are exposed") {
    std::string people = R"({"members":[
        {"id":"UD","name":"alex-old","deleted":true},
        {"id":"UX","name":"x","profile":{"real_name":"Pat","title":"Alex specialist"}},
        {"id":"UA","name":"aaa","profile":{"display_name":"Alexandra"}},
        {"id":"UAL","name":"alex","profile":{"display_name":"A","email":"alex@example.invalid","title":"Engineer"}}]})";
    Fixture f{{{"users.list", people}, {"users.list", people}, {"users.list", people}}, roster()};
    auto    hits = resultJson(f.run("users search", R"("query":"@alex")"));
    REQUIRE(hits.root()["users"].size() == 3);
    CHECK(hits.root()["users"][0]["id"].str() == "UAL");
    CHECK(hits.root()["users"][0]["dm_channel_id"].str() == "D1");
    CHECK(hits.root()["users"][0]["title"].str() == "Engineer");
    CHECK(hits.root()["users"][1]["id"].str() == "UA");
    CHECK(hits.root()["users"][2]["id"].str() == "UX");
    auto old = resultJson(f.run("users search", R"("query":"UD")"));
    CHECK(old.root()["users"][0]["id"].str() == "UD");
    auto all = resultJson(f.run("directory users"));
    REQUIRE(all.root()["users"].size() == 4);
    CHECK(all.root()["users"][0]["id"].str() == "UA");
    CHECK(all.root()["users"][2]["id"].str() == "UD");
}

TEST(
    "catalog parity: structured Slack search resolves signed-in aliases and works without free text"
) {
    Fixture f{
        {{"search.messages",
          R"({"messages":{"matches":[{"ts":"12.000000","text":"match"}],"total":1}})",
          {{"sort", "timestamp"},
           {"sort_dir", "desc"},
           {"count", "20"},
           {"query",
            "in:#platform in:@alex with:<@UAL> from:<@UAL> before:2026-11-01 after:2026-09-01 "
            "on:2026-10-02 during:October is:thread"}}}},
        roster()
    };
    auto response = resultJson(f.run(
        "search",
        R"("filter_in_channel":"C1","filter_in_im_or_mpim":"D1","filter_users_with":"@alex","filter_users_from":"UAL","filter_date_before":"2026-11-01","filter_date_after":"2026-09-01","filter_date_on":"2026-10-02","filter_date_during":"October","filter_threads_only":true)"
    ));
    CHECK(response.root()["total"].integer(-1) == 1);
    CHECK(response.root()["messages"][0]["channel"].str() == "C1");
    CHECK(f.run("search", R"("query":"narrow","filter_users_from":"@unknown")").code == 2);
    CHECK(f.run("search", R"("filter_threads_only":"yes")").code == 2);
    CHECK(f.run("search").code == 2);
    CHECK(f.index == 1);
}

TEST(
    "catalog parity: unread priority, mute preferences, mention counts and live bounded histories"
) {
    std::string counts = R"({"channels":[
        {"id":"C1","has_unreads":true,"mention_count":7,"latest":"15.000000"},
        {"id":"C2","has_unreads":true,"mention_count":1,"latest":"13.000000"},
        {"id":"C3","has_unreads":true,"mention_count":10}],
        "ims":[{"id":"D1","has_unreads":true,"mention_count":0,"last_read":"10.000000","latest":"12.000000"}],
        "mpims":[{"id":"G1","has_unreads":true,"mention_count":2,"latest":"11.000000"}]})";
    std::string prefs =
        R"({"prefs":{"all_notifications_prefs":"{\"channels\":{\"C3\":{\"muted\":true}}}"}})";
    Fixture f{
        {{"client.counts", counts},
         {"users.prefs.get", prefs},
         {"conversations.history",
          R"({"messages":[{"ts":"12.000000","text":"new"},{"ts":"10.000000","text":"read"}]})",
          {{"channel", "D1"}, {"limit", "2"}, {"oldest", "10.000000"}, {"inclusive", "false"}}},
         {"client.counts", counts},
         {"users.prefs.get", prefs},
         {"client.counts", counts},
         {"users.prefs.get", prefs},
         {"client.counts", counts}},
        roster()
    };
    auto first =
        resultJson(f.run("unreads", R"("limit":1,"max_messages":2,"include_messages":true)"));
    CHECK(first.root()["channels"][0]["id"].str() == "D1");
    CHECK(first.root()["channels"][0]["type"].str() == "dm");
    REQUIRE(first.root()["channels"][0]["messages"].size() == 1);
    CHECK(first.root()["channels"][0]["messages"][0]["text"].str() == "new");
    CHECK(first.root()["next_cursor"].str() == "o:1");
    auto rest = resultJson(f.run("unreads", R"("cursor":"o:1")"));
    REQUIRE(rest.root()["channels"].size() == 3);
    CHECK(rest.root()["channels"][0]["id"].str() == "G1");
    CHECK(rest.root()["channels"][1]["id"].str() == "C2");
    CHECK(rest.root()["channels"][2]["id"].str() == "C1");
    CHECK(!rest.root()["channels"][0].has("messages"));
    auto filtered = resultJson(f.run("unreads", R"("types":"dm,partner","mentions_only":true)"));
    REQUIRE(filtered.root()["channels"].size() == 1);
    CHECK(filtered.root()["channels"][0]["name"].str() == "#external");
    auto muted = resultJson(f.run("unreads", R"("types":"internal","include_muted":true)"));
    CHECK(muted.root()["channels"][0]["id"].str() == "C3");
    CHECK(muted.root()["channels"][0]["muted"].boolean());
    CHECK(f.run("unreads", R"("types":"private")").code == 2);
    CHECK(f.index == f.expected.size());
}

TEST("catalog parity: explicit mute lookup errors do not silently expose muted messages") {
    Fixture f{
        {{"client.counts", R"({"channels":[]})"}, {"users.prefs.get", {}, {}, "not_allowed"}},
        roster()
    };
    auto result = resultJson(f.run("unreads"), 16);
    CHECK(result.root()["reason"].str() == "not_allowed");
}

TEST("catalog parity: saved thread hydration is optional, bounded and attached to its saved item") {
    std::string list =
        R"({"saved_items":[{"item_type":"message","item_id":"C1","ts":"12.000000","message":{"ts":"12.000000","thread_ts":"11.000000","text":"saved reply"},"state":"archived"}]})";
    Fixture f{
        {{"saved.list", list, {{"filter", "archived"}, {"include_tombstones", "true"}}},
         {"saved.list", list},
         {"conversations.replies",
          R"({"messages":[{"ts":"11.000000","text":"parent"},{"ts":"11.000001","thread_ts":"10.000000","text":"wrong thread"},{"ts":"12.000000","thread_ts":"11.000000","text":"saved reply"},{"ts":"13.000000","thread_ts":"11.000000","text":"too far"}]})",
          {{"channel", "C1"}, {"ts", "11.000000"}, {"limit", "2"}}}}
    };
    auto summary = resultJson(f.run("saved list", R"("type":"archived")"));
    CHECK(!summary.root()["items"][0].has("messages"));
    auto hydrated = resultJson(f.run("saved list", R"("include_messages":true,"max_messages":2)"));
    const auto item = hydrated.root()["items"][0];
    CHECK(item["message"]["text"].str() == "saved reply");
    REQUIRE(item["messages"].size() == 2);
    CHECK(item["messages"][0]["text"].str() == "parent");
    CHECK(item["messages"][1]["channel"].str() == "C1");
    CHECK(f.index == f.expected.size());
}

TEST("catalog parity: group count and member output are independently controllable") {
    Fixture f{
        {{"usergroups.list",
          R"({"usergroups":[{"id":"S1","name":"On call","is_external":true,"user_count":2,"users":["UME","UZ"]}]})",
          {{"include_count", "false"}, {"include_users", "true"}}}}
    };
    auto response =
        resultJson(f.run("groups mine", R"("include_users":true,"include_count":false)"));
    const auto group = response.root()["groups"][0];
    CHECK(group["is_external"].boolean());
    CHECK(!group.has("user_count"));
    CHECK(group["users"].size() == 2);
}

TEST(
    "catalog parity: marking a channel finds its actual newest timestamp and skips empty histories"
) {
    Fixture f{
        {{"conversations.history",
          R"({"messages":[{"ts":"123.000001"}]})",
          {{"channel", "C1"}, {"limit", "1"}}},
         {"conversations.mark", R"({"ok":true})", {{"channel", "C1"}, {"ts", "123.000001"}}},
         {"conversations.history", R"({"messages":[]})"},
         {"conversations.history", R"({"messages":[{"ts":"bad"}]})"}}
    };
    CHECK(
        resultJson(f.run("channel mark", R"("channel":"C1")")).root()["status"].str() == "dry_run"
    );
    auto applied = resultJson(f.run("channel mark", R"("channel":"C1","apply":true)"));
    CHECK(applied.root()["ts"].str() == "123.000001");
    auto empty = resultJson(f.run("channel mark", R"("channel":"C1","apply":true)"));
    CHECK(!empty.root()["changed"].boolean(true));
    CHECK(f.run("channel mark", R"("channel":"C1","apply":true)").code == 30);
    CHECK(f.index == f.expected.size());
}

TEST(
    "catalog parity: Grid leave tries the native Slack form and only retries definitive argument "
    "errors"
) {
    Fixture f{
        {{"conversations.leave",
          R"({"ok":false,"error":"invalid_arguments"})",
          {{"channel", "C1"},
           {"_x_reason", "channel-leave"},
           {"_x_mode", "online"},
           {"_x_sonic", "true"},
           {"_x_app_name", "client"}},
          "invalid_arguments"},
         {"conversations.leave",
          R"({"ok":true,"not_in_channel":true})",
          {{"channel", "C1"}, {"_x_reason", ""}}},
         {"conversations.leave", {}, {{"_x_reason", "channel-leave"}}, "timeout"},
         {"conversations.join", R"({"ok":true,"channel":{"id":"C1","name":"platform"}})"},
         {"conversations.join", R"({"ok":true,"channel":{"id":"C2","name":"wrong"}})"}}
    };
    f.enterprise = true;
    auto left    = resultJson(f.run("channel leave", R"("channel":"C1","apply":true)"));
    CHECK(left.root()["not_in_channel"].boolean());
    auto unknown = resultJson(f.run("channel leave", R"("channel":"C1","apply":true)"), 31);
    CHECK(unknown.root()["status"].str() == "unknown");
    auto joined = resultJson(f.run("channel join", R"("channel":"C1","apply":true)"));
    CHECK(joined.root()["name"].str() == "platform");
    CHECK(f.run("channel join", R"("channel":"C1","apply":true)").code == 32);
    CHECK(f.index == f.expected.size());
}

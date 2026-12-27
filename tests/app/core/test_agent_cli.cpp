// Fixed-operation Slack CLI commands against a deterministic, in-memory Slack.
// The desktop execution path is exercised in test_agent_cli_live.cpp.
#include "app/agent_cli/commands.h"
#include "base/str.h"
#include "support/test.h"

#include <map>
#include <vector>

namespace {

using Params = std::map<std::string, std::string>;
Params fields(std::string_view encoded) {
    Params values;
    for (const auto part : str::split(encoded, '&')) {
        const auto eq = part.find('=');
        if (eq != part.npos)
            values[str::percentDecode(part.substr(0, eq))] =
                str::percentDecode(part.substr(eq + 1));
    }
    return values;
}

const std::string auth =
    R"({"ok":true,"team_id":"T01","user_id":"U01","url":"https://example.slack.com/","sensitive_fixture":"never expose"})";
const std::string channel = R"({"ok":true,"channel":{"id":"C01","is_member":true}})";
const std::string dm =
    R"({"ok":true,"channel":{"id":"D01","is_im":true,"user":"U02","context_team_id":"T01"}})";
const std::string user =
    R"({"ok":true,"user":{"id":"U02","profile":{"display_name":"Fixture Friend"}}})";
const std::string empty   = R"({"ok":true,"drafts":[]})";
const std::string stamp   = "1700000000.012345";
const std::string version = "1700000000.7654321";
const std::string plainBlocks =
    R"([{"type":"rich_text","elements":[{"type":"rich_text_section","elements":[{"type":"text","text":"hello"}]}]}])";
std::string saved(std::string_view destinations, std::string_view key = "Dr01") {
    return R"({"id":")" + std::string(key) + R"(","last_updated_ts":")" + version +
           R"(","destinations":)" + std::string(destinations) + R"(,"blocks":)" + plainBlocks + "}";
}
std::string draftPage(std::string_view drafts, bool more = false) {
    return R"({"ok":true,"drafts":[)" + std::string(drafts) + R"(],"has_more":)" +
           (more ? "true}" : "false}");
}
const std::string one = saved(R"([{"channel_id":"C01"}])");
struct Step {
    std::string method, answer;
    Params      expect = {};
    std::string error  = {};
};
struct Scenario {
    agent_cli::DmChannels                       dmChannels;
    std::vector<Step>                           steps;
    std::vector<std::pair<std::string, Params>> calls;
    json::Document                              output;
    int                                         run(std::string_view requestFields) {
        calls.clear();
        json::Document request;
        request.parse(R"({"workspace":"T01",)" + std::string(requestFields) + "}");
        auto result = agent_cli::execute(
            request.root(),
            "T01",
            [&](std::string_view method, std::string form, json::Document &reply, int timeout) {
                auto       params = fields(form);
                const auto i      = calls.size();
                calls.emplace_back(std::string(method), params);
                CHECK(timeout > 0);
                if (i >= steps.size())
                    return std::string("unexpected_call");
                auto &step = steps[i];
                CHECK(method == step.method);
                for (const auto &[key, expected] : step.expect)
                    CHECK(params.contains(key) && params[key] == expected);
                if (!step.answer.empty())
                    reply.parse(step.answer, nullptr);
                return step.error;
            },
            dmChannels
        );
        CHECK(calls.size() == steps.size());
        CHECK(output.parse(result.json, nullptr));
        CHECK(result.json.find("never expose") == std::string::npos);
        return result.code;
    }
};

} // namespace

TEST("agent_cli: live reads preserve cursors, exact timestamps and author IDs") {
    Scenario s;
    s.steps = {
        {"auth.test", auth},
        {"conversations.history",
         R"({"messages":[{"ts":"1700000000.012345","text":"one","user":"U02","reply_count":3}],"has_more":true,"response_metadata":{"next_cursor":"cursor one"}})",
         {{"oldest", "1700000000.000000"}, {"limit", "100"}, {"channel", "C01"}}}
    };
    CHECK(
        s.run(R"("action":"read","channel":"C01","oldest":"1700000000.000000","limit":100)") == 0
    );
    CHECK_STR(s.output.root()["self_id"].str(), "U01");
    CHECK_STR(s.output.root()["workspace_host"].str(), "example.slack.com");
    CHECK_STR(s.output.root()["messages"][0]["user_id"].str(), "U02");
    CHECK_STR(s.output.root()["next_cursor"].str(), "cursor one");
    CHECK(s.output.root()["has_more"].boolean());
    s.steps = {
        {"auth.test", auth},
        {"conversations.replies",
         R"({"messages":[{"ts":"1700000000.123456","text":"root"},{"ts":"1700000000.234567","thread_ts":"1700000000.123456","text":"reply","user":"U01"}]})",
         {{"cursor", "cursor one"},
          {"oldest", "1700000000.234567"},
          {"latest", "1700000000.234567"},
          {"ts", "1700000000.123456"},
          {"inclusive", "true"}}}
    };
    CHECK(
        s.run(
            R"("action":"read","channel":"C01","thread":"1700000000.123456","target_ts":"1700000000.234567","cursor":"cursor one")"
        ) == 0
    );
    CHECK(s.output.root()["messages"].size() == 1);
    CHECK_STR(s.output.root()["messages"][0]["text"].str(), "reply");
    CHECK_FALSE(s.output.root()["has_more"].boolean());
}

TEST(
    "agent_cli: requires a fixed operation, explicit confirmation and the exact signed-in workspace"
) {
    Scenario s;
    CHECK(s.run(R"("action":"send","text":"a","channel":"C01","method":"chat.postMessage")") == 2);
    CHECK(s.run(R"("action":"send","text":"a","channel":"C01","send":"true")") == 2);
    s.steps = {{"auth.test", R"({"ok":true,"team_id":"T02","user_id":"U01"})"}};
    CHECK(s.run(R"("action":"send","text":"a","channel":"C01","send":true)") == 12);
}

TEST("agent_cli: list pages and show a draft from the signed-in account") {
    Scenario   s;
    const auto other = one.substr(0, one.size() - 1) + R"(,"team_id":"T09"})";
    const auto d     = saved(R"([{"channel_id":"C02"}])", "Dr02");
    s.steps          = {
        {"auth.test", auth},
        {"drafts.list", draftPage(d, true)},
        {"drafts.list", draftPage(one), {{"next_ts", version}}}
    };
    CHECK(s.run(R"("action":"draft list","channel":"C01")") == 0);
    CHECK(s.output.root()["drafts"].size() == 1);
    CHECK_STR(s.output.root()["drafts"][0]["id"].str(), "Dr01");
    s.steps = {{"auth.test", auth}, {"drafts.list", draftPage(other)}};
    CHECK(s.run(R"("action":"draft show","id":"Dr01")") == 30);
    CHECK(!s.output.root().has("text"));
    s.steps = {{"auth.test", auth}, {"drafts.list", draftPage(one)}};
    CHECK(s.run(R"("action":"draft show","id":"Dr01")") == 0);
    CHECK_STR(s.output.root()["text"].str(), "hello");
    CHECK(s.output.root()["text_exact"].boolean());
}

TEST("agent_cli: create previews and verifies the one applied change") {
    Scenario s;
    s.steps = {{"auth.test", auth}, {"conversations.info", channel}, {"drafts.list", empty}};
    CHECK(s.run(R"("action":"draft create","channel":"C01","text":"hello\n")") == 0);
    CHECK_STR(s.output.root()["status"].str(), "dry_run");
    CHECK(s.output.root()["trailing_newlines_trimmed"].integer() == 1);
    s.steps.push_back(
        {"drafts.create",
         R"({"ok":true,"draft":{"id":"Dr01"}})",
         {{"blocks", plainBlocks}, {"destinations", R"([{"channel_id":"C01"}])"}}}
    );
    s.steps.push_back({"drafts.list", draftPage(one)});
    CHECK(s.run(R"("action":"draft create","channel":"C01","text":"hello","apply":true)") == 0);
    CHECK(s.output.root()["text_matches"].boolean());
    CHECK(!s.output.root()["client_msg_id"].str().empty());
    s.steps = {
        {"auth.test", auth}, {"conversations.info", channel}, {"drafts.list", draftPage(one)}
    };
    CHECK(s.run(R"("action":"draft create","channel":"C01","text":"new","apply":true)") == 33);
}

TEST("agent_cli: versioned update and delete protect changes, files and scheduled drafts") {
    Scenario          s;
    const std::string update =
        R"("action":"draft update","channel":"C01","id":"Dr01","text":"hello","apply":true,)";
    const std::string remove =
        R"("action":"draft delete","channel":"C01","id":"Dr01","apply":true,)";
    const std::string expect = R"("expect_updated":")" + version + '"';
    s.steps                  = {
        {"auth.test", auth}, {"conversations.info", channel}, {"drafts.list", draftPage(one)}
    };
    CHECK(s.run(update + R"("expect_updated":"1700000000.000000")") == 34);
    s.steps.push_back(
        {"drafts.update",
         R"({"ok":true,"draft":{"id":"Dr01"}})",
         {{"draft_id", "Dr01"}, {"client_last_updated_ts", "1700000000766"}}}
    );
    s.steps.push_back({"drafts.list", draftPage(one)});
    CHECK(s.run(update + expect) == 0);
    s.steps = {
        {"auth.test", auth},
        {"drafts.list", draftPage(one)},
        {"drafts.delete", R"({"ok":true})", {{"client_last_updated_ts", "1700000000766"}}},
        {"drafts.list", empty}
    };
    CHECK(s.run(remove + expect) == 0);
    for (const auto field :
         {R"(,"file_ids":["F01"]})", R"(,"is_from_composer":true})", R"(,"attachments":[{}]})"}) {
        const auto protectedDraft = one.substr(0, one.size() - 1) + field;
        s.steps                   = {
            {"auth.test", auth},
            {"conversations.info", channel},
            {"drafts.list", draftPage(protectedDraft)}
        };
        CHECK(s.run(update + expect) == 30);
        s.steps = {
            {"auth.test", auth},
            {"drafts.list", draftPage(protectedDraft)},
            {"drafts.delete", R"({"ok":true})"},
            {"drafts.list", empty}
        };
        CHECK(s.run(remove + expect) == 0);
    }
    for (const auto field : {R"(,"date_scheduled":123})", R"(,"date_scheduled":"123"})"}) {
        const auto scheduled = one.substr(0, one.size() - 1) + field;
        s.steps              = {{"auth.test", auth}, {"drafts.list", draftPage(scheduled)}};
        CHECK(s.run(remove + expect) == 30);
    }
    s.steps = {
        {"auth.test", auth},
        {"drafts.list", draftPage(one)},
        {"drafts.delete", R"({"ok":false,"error":"draft_has_conflict"})", {}, "draft_has_conflict"}
    };
    CHECK(s.run(remove + expect) == 34);
}

TEST("agent_cli: the one send is verified or reported as unknown or unverified") {
    Scenario s;
    auto     send = R"("action":"send","channel":"C01","text":"hello","send":true)";
    s.steps       = {
        {"auth.test", auth},
        {"conversations.info", channel},
        {"chat.postMessage", {}, {}, "timeout"}
    };
    CHECK(s.run(send) == 31);
    CHECK_STR(s.output.root()["status"].str(), "unknown");
    s.steps[2] = {
        "chat.postMessage",
        R"({"ok":true,"channel":"C01","ts":"1700000000.012345"})",
        {{"blocks", plainBlocks}, {"text", "hello"}}
    };
    s.steps.push_back(
        {"conversations.history",
         R"({"ok":true,"messages":[]})",
         {{"oldest", stamp}, {"latest", stamp}}}
    );
    CHECK(s.run(send) == 32);
    CHECK_STR(s.output.root()["status"].str(), "done_unverified");
    s.steps[3].answer =
        R"({"ok":true,"messages":[{"user":"U01","ts":"1700000000.012345","blocks":)" + plainBlocks +
        "}]}";
    s.steps.push_back(
        {"chat.getPermalink",
         R"({"ok":true,"permalink":"https://example.slack.com/archives/C01/p1700000000012345"})"}
    );
    CHECK(s.run(send) == 0);
    CHECK(s.output.root()["text_matches"].boolean());
    CHECK(!s.output.root()["permalink"].str().empty());
    CHECK(!s.calls[2].second["client_msg_id"].empty());
}

TEST("agent_cli: edit previews the current text and changes only the caller's own message") {
    Scenario   s;
    const auto own =
        R"({"ok":true,"messages":[{"user":"U01","ts":"1700000000.012345","text":"old","thread_ts":"1700000000.000001"}]})";
    const auto root = R"({"ok":true,"messages":[{"ts":"1700000000.000001","user":"U02"}]})";
    auto       edit =
        std::string(R"("action":"edit","channel":"C01","thread":"1700000000.000001","ts":")") +
        stamp + R"(","text":"hello")";
    // A send-only flag, a missing or malformed ts are refused before Slack is called.
    CHECK(s.run(edit + R"(,"send":true)") == 2);
    CHECK(s.run(R"("action":"edit","channel":"C01","text":"hello")") == 2);
    CHECK(s.run(R"("action":"edit","channel":"C01","ts":"17","text":"hello")") == 2);
    s.steps = {
        {"auth.test", auth},
        {"conversations.info", channel},
        {"conversations.history", root},
        {"conversations.replies",
         own,
         {{"ts", "1700000000.000001"}, {"oldest", stamp}, {"latest", stamp}}}
    };
    CHECK(s.run(edit) == 0);
    CHECK_STR(s.output.root()["status"].str(), "dry_run");
    CHECK_STR(s.output.root()["current"]["text"].str(), "old");
    CHECK_STR(s.output.root()["text"].str(), "hello");
    // Someone else's message is never edited.
    s.steps[3].answer =
        R"({"ok":true,"messages":[{"user":"U02","ts":"1700000000.012345","text":"old","thread_ts":"1700000000.000001"}]})";
    CHECK(s.run(edit + R"(,"apply":true)") == 30);
    CHECK_STR(s.output.root()["reason"].str(), "not_own_message");
    // A reply addressed without its thread, or in another thread, is not found.
    s.steps[3].answer = R"({"ok":true,"messages":[]})";
    CHECK(s.run(edit + R"(,"apply":true)") == 13);
    CHECK_STR(s.output.root()["reason"].str(), "message_not_found");
    s.steps[3].answer = own;
    s.steps.push_back(
        {"chat.update",
         R"({"ok":true,"channel":"C01","ts":"1700000000.012345"})",
         {{"ts", stamp},
          {"channel", "C01"},
          {"parse", "none"},
          {"text", "hello"},
          {"blocks", plainBlocks}}}
    );
    s.steps.push_back(
        {"conversations.replies",
         R"({"ok":true,"messages":[{"user":"U01","ts":"1700000000.012345","thread_ts":"1700000000.000001","edited":{"ts":"1"},"blocks":)" +
             plainBlocks + "}]}"}
    );
    s.steps.push_back(
        {"chat.getPermalink",
         R"({"ok":true,"permalink":"https://example.slack.com/archives/C01/p1700000000012345"})"}
    );
    CHECK(s.run(edit + R"(,"apply":true)") == 0);
    CHECK_STR(s.output.root()["status"].str(), "done");
    CHECK(s.output.root()["text_matches"].boolean());
    CHECK(s.output.root()["message"]["edited"].boolean());
    CHECK_STR(s.output.root()["message"]["text"].str(), "hello");
    s.steps.pop_back();
    s.steps[5].answer =
        R"({"ok":true,"messages":[{"user":"U01","ts":"1700000000.012345","thread_ts":"1700000000.000001","text":"old"}]})";
    CHECK(s.run(edit + R"(,"apply":true)") == 32);
    CHECK_STR(s.output.root()["reason"].str(), "edit_read_back_differs");
    // A structured edit: Slack keeps the blocks (adding list indents and link
    // flags) but stores the fallback text with line breaks as spaces.
    const auto composed =
        R"([{"type":"rich_text","elements":[{"type":"rich_text_section","elements":[{"type":"text","text":"hi"}]},{"type":"rich_text_list","style":"bullet","elements":[{"type":"rich_text_section","elements":[{"type":"link","text":"a","url":"https://e.x/"}]}]}]}])";
    const auto stored =
        R"([{"type":"rich_text","block_id":"b1","elements":[{"type":"rich_text_section","elements":[{"type":"text","text":"hi"}]},{"type":"rich_text_list","style":"bullet","indent":0,"elements":[{"type":"rich_text_section","elements":[{"type":"link","text":"a","url":"https://e.x/","unsafe":true}]}]}]}])";
    s.steps[4] = {
        "chat.update",
        R"({"ok":true,"channel":"C01","ts":"1700000000.012345"})",
        {{"text", "hi\n\n• <https://e.x/|a>"}, {"blocks", composed}, {"parse", "none"}}
    };
    s.steps[5].answer =
        R"({"ok":true,"messages":[{"user":"U01","ts":"1700000000.012345","thread_ts":"1700000000.000001","text":"hi  • <https://e.x/|a>","blocks":)" +
        std::string(stored) + "}]}";
    s.steps.push_back({"chat.getPermalink", R"({"ok":false})", {}, "not_found"});
    const auto markdown =
        std::string(R"("action":"edit","channel":"C01","thread":"1700000000.000001","ts":")") +
        stamp +
        R"x(","content_type":"text/markdown","text":"hi\n\n- [a](https://e.x/)","apply":true)x";
    CHECK(s.run(markdown) == 0);
    CHECK(s.output.root()["blocks_match"].boolean());
    CHECK(s.output.root()["text_matches"].boolean());
    CHECK(s.output.root()["message"]["blocks"].isArray());
    s.steps.pop_back();
    s.steps.resize(5);
    s.steps[4] = {
        "chat.update", R"({"ok":false,"error":"cant_update_message"})", {}, "cant_update_message"
    };
    CHECK(s.run(edit + R"(,"apply":true)") == 30);
    CHECK_STR(s.output.root()["reason"].str(), "slack_refused_change");
}

TEST("agent_cli: DM recipient, user mention and broadcast are checked at preview time") {
    Scenario s;
    CHECK(s.run(R"("action":"send","channel":"C01","text":"hey @here")") == 2);
    s.steps = {{"auth.test", auth}, {"conversations.info", dm}};
    CHECK(
        s.run(
            R"("action":"send","channel":"D01","text":"hello","expect_user":"U09","send":true)"
        ) == 30
    );
    s.steps.push_back({"users.info", user, {{"user", "U02"}}});
    s.steps.push_back(
        {"conversations.members", R"({"members":["U01"],"response_metadata":{"next_cursor":"n"}})"}
    );
    s.steps.push_back({"conversations.members", R"({"members":["U02"]})", {{"cursor", "n"}}});
    s.steps.push_back({"users.info", user});
    CHECK(
        s.run(R"("action":"send","channel":"D01","text":"hello <@U02>","expect_user":"U02")") == 0
    );
    CHECK_STR(s.output.root()["status"].str(), "dry_run");
    CHECK_STR(s.output.root()["target"]["peer"].str(), "U02");
    CHECK_STR(s.output.root()["mentions"][0]["name"].str(), "Fixture Friend");
    CHECK(s.output.root()["mentions"][0]["in_conversation"].boolean());

    // A user group alerts many people too.
    const std::string group = R"("action":"send","channel":"C01","text":"hi <!subteam^S1>")";
    s.steps.clear();
    CHECK(s.run(group) == 2);
    CHECK_STR(s.output.root()["reason"].str(), "broadcast_not_allowed");
    s.steps = {
        {"auth.test", auth},
        {"conversations.info", channel},
        {"usergroups.list", R"({"usergroups":[{"id":"S1","name":"Fixture Group"}]})"}
    };
    CHECK(s.run(group + R"(,"allow_broadcast":true)") == 0);
    CHECK_STR(s.output.root()["mentions"][0]["name"].str(), "Fixture Group");
}

TEST("agent_cli: private DM drafts addressed by a user resolve to the allowed channel") {
    Scenario s;
    s.dmChannels.emplace("U02", "D01");
    const auto known   = saved(R"([{"user_ids":["U02"]}])");
    const auto unknown = saved(R"([{"user_ids":["U09"]}])", "Dr09");
    s.steps            = {{"auth.test", auth}, {"drafts.list", draftPage(known + "," + unknown)}};
    CHECK(s.run(R"("action":"draft list","channel":"D01")") == 0);
    CHECK(s.output.root()["drafts"].size() == 1);
    CHECK_STR(s.output.root()["drafts"][0]["destinations"][0]["channel_id"].str(), "D01");
    s.steps = {
        {"auth.test", auth},
        {"conversations.info", dm},
        {"users.info", user},
        {"drafts.list", draftPage(known)}
    };
    s.dmChannels.clear();
    CHECK(
        s.run(
            R"("action":"draft create","channel":"D01","expect_user":"U02","text":"hello","apply":true)"
        ) == 33
    );
}

TEST("agent_cli: an incomplete draft list never authorizes a mutation") {
    Scenario   s;
    const auto truncated = R"({"ok":true,"drafts":[],"has_more":true})";
    s.steps = {{"auth.test", auth}, {"conversations.info", channel}, {"drafts.list", truncated}};
    CHECK(s.run(R"("action":"draft create","channel":"C01","text":"hello","apply":true)") == 30);
    CHECK_STR(s.output.root()["reason"].str(), "draft_list_failed");
    const auto repeats = draftPage(one, true);
    s.steps            = {{"auth.test", auth}, {"drafts.list", repeats}, {"drafts.list", repeats}};
    CHECK(s.run(R"("action":"draft list")") == 30);
}

TEST("agent_cli: history accepts the Unix epoch as an inclusive lower bound") {
    Scenario s;
    s.steps = {
        {"auth.test", auth},
        {"conversations.history", R"({"messages":[]})", {{"oldest", "0.000000"}}}
    };
    CHECK(s.run(R"("action":"read","channel":"C01","oldest":"0.000000")") == 0);
}

TEST("agent_cli: a user-only group draft cannot be overwritten by an ambiguous destination") {
    Scenario   s;
    const auto group    = R"({"ok":true,"channel":{"id":"G01","is_mpim":true}})";
    const auto possible = saved(R"([{"user_ids":["U02","U03"]}])");
    s.steps             = {
        {"auth.test", auth}, {"conversations.info", group}, {"drafts.list", draftPage(possible)}
    };
    CHECK(s.run(R"("action":"draft create","channel":"G01","text":"test","apply":true)") == 33);
    CHECK_STR(s.output.root()["reason"].str(), "group_draft_target_unverified");
}

TEST("agent_cli: file-only history and replies expose the same safe downloadable attachments") {
    Scenario          s;
    const std::string fields =
        R"("user":"U02","subtype":"file_share","user_profile":{"real_name":"Fixture Author"},"reactions":[{"name":"eyes","count":2,"users":["never expose"]}],"files":[{"id":"FABC","file_access":"check_file_info"}],"attachments":[{"is_msg_unfurl":true,"files":[{"id":"FABC","name":"note.txt","title":"Fixture note","mimetype":"text/plain","size":4,"url_private":"never expose"}]}],"blocks":[{"type":"image","slack_file":{"id":"FOTHER","url":"never expose"}}])";
    for (const bool reply : {false, true}) {
        const std::string thread = reply ? R"(,"thread_ts":"1700000000.000001")" : "";
        const std::string args   = reply ? R"(,"thread":"1700000000.000001")" : "";
        s.steps                  = {
            {"auth.test", auth},
            {reply ? "conversations.replies" : "conversations.history",
             R"({"messages":[{"ts":"1700000000.012345",)" + fields + thread + "}]}"}
        };
        CHECK(
            s.run(R"("action":"read","channel":"C01","target_ts":"1700000000.012345")" + args) == 0
        );
        auto row = s.output.root()["messages"][0];
        CHECK(row["text_missing"].boolean());
        CHECK(row["subtype"].str() == "file_share");
        CHECK(row["real_name"].str() == "Fixture Author");
        CHECK(row["reactions"][0]["name"].str() == "eyes");
        CHECK(row["reactions"][0]["count"].integer() == 2);
        CHECK(
            row["permalink"].str().starts_with(
                "https://example.slack.com/archives/C01/p1700000000012345"
            )
        );
        CHECK((row["permalink"].str().find("thread_ts=") != std::string_view::npos) == reply);
        auto files = row["files"];
        REQUIRE(files.size() == 2);
        CHECK(files[0].size() == 5);
        CHECK(files[0]["id"].str() == "FABC");
        CHECK(files[0]["name"].str() == "note.txt");
        CHECK(files[0]["title"].str() == "Fixture note");
        CHECK(files[0]["mimetype"].str() == "text/plain");
        CHECK(files[0]["size"].integer() == 4);
        CHECK(files[1].size() == 1 && files[1]["id"].str() == "FOTHER");
    }
}

TEST(
    "agent_cli: formatted sends preview and compare the actual posted Block Kit and exact target"
) {
    Scenario          s;
    const std::string data = R"([{"type":"section","text":{"type":"mrkdwn","text":"*safe*"}}])";
    const std::string args = R"("action":"send","channel":"C01","blocks":)" + data;
    s.steps                = {{"auth.test", auth}, {"conversations.info", channel}};
    CHECK(s.run(args) == 0);
    CHECK(s.output.root()["status"].str() == "dry_run");
    CHECK(json::write(s.output.root()["blocks"]) == data);
    const std::string readBack =
        R"({"messages":[{"ts":"1700000000.012345","user":"U01","text":"Slack accessible fallback","blocks":[{"block_id":"GENERATED","text":{"text":"*safe*","type":"mrkdwn","verbatim":false},"type":"section"}]}]})";
    s.steps.push_back(
        {"chat.postMessage",
         R"({"channel":"C01","ts":"1700000000.012345"})",
         {{"channel", "C01"}, {"blocks", data}, {"unfurl_media", "false"}}}
    );
    s.steps.push_back(
        {"conversations.history",
         readBack,
         {{"channel", "C01"}, {"latest", stamp}, {"oldest", stamp}}}
    );
    s.steps.push_back({"chat.getPermalink", R"({"ok":true})"});
    CHECK(s.run(args + R"(,"send":true)") == 0);
    CHECK(s.output.root()["blocks_match"].boolean());
    CHECK(!s.calls[2].second.contains("text"));
    s.steps.pop_back();
    s.steps[3].answer.replace(s.steps[3].answer.find("*safe*"), 6, "*changed*");
    CHECK(s.run(args + R"(,"send":true)") == 32);
    CHECK_FALSE(s.output.root()["blocks_match"].boolean());
    s.steps[3].answer = readBack;
    s.steps[3].answer.replace(s.steps[3].answer.find("U01"), 3, "U99");
    CHECK(s.run(args + R"(,"send":true)") == 32);

    s.steps = {{"auth.test", auth}, {"conversations.info", channel}};
    const std::string markdown =
        R"("action":"send","channel":"C01","content_type":"text/markdown","text":"**bold**")";
    CHECK(s.run(markdown) == 0);
    auto heading = markdown;
    heading.replace(heading.find("**bold**"), 8, "# Heading");
    CHECK(s.run(heading) == 0);
    CHECK(json::write(s.output.root()["blocks"]).find(R"("bold":true)") != std::string::npos);
    CHECK(s.run(markdown) == 0);
    const auto generated = json::write(s.output.root()["blocks"]);
    CHECK(generated.find(R"("bold":true)") != std::string::npos);
    s.steps.push_back(
        {"chat.postMessage",
         R"({"channel":"C01","ts":"1700000000.012345"})",
         {{"blocks", generated}, {"text", "*bold*"}}}
    );
    s.steps.push_back(
        {"conversations.history",
         R"({"messages":[{"ts":"1700000000.012345","user":"U01","text":"*bold*","blocks":)" +
             generated + "}]}"}
    );
    s.steps.push_back({"chat.getPermalink", "{}"});
    CHECK(s.run(markdown + R"(,"send":true)") == 0);
    CHECK(s.output.root()["blocks_match"].boolean() && s.output.root()["text_matches"].boolean());
}

TEST("agent_cli: Block Kit user groups, broadcasts and DM recipients keep the send guards") {
    Scenario          s;
    const std::string args = R"("action":"send","channel":"C01","blocks":)";
    CHECK(
        s.run(args + R"([{"type":"section","text":{"type":"mrkdwn","text":"<!here|here>"}}])") == 2
    );
    CHECK(
        s.run(
            args + R"([{"type":"rich_text","elements":[{"type":"usergroup","usergroup_id":"S1"}]}])"
        ) == 2
    );
    CHECK(
        s.run(
            args + R"([{"type":"rich_text","elements":[{"type":"broadcast","range":"channel"}]}])"
        ) == 2
    );
    CHECK(
        s.run(
            args + R"([{"type":"rich_text","elements":[{"type":"user","user_id":"invalid"}]}])"
        ) == 2
    );
    CHECK(s.run(args + R"([{"type":"divider"}],"content_type":"application/json")") == 2);
    CHECK(s.run(args + R"([])") == 2);
    CHECK(s.run(args + R"([{"type":"divider","type":"broadcast","range":"channel"}])") == 2);
    CHECK(s.run(R"("action":"draft create","channel":"C01","blocks":[{"type":"divider"}])") == 2);

    s.steps = {
        {"auth.test", auth},
        {"conversations.info", channel},
        {"conversations.members", R"({"members":["U02"]})", {{"channel", "C01"}}},
        {"users.info", user, {{"user", "U02"}}}
    };
    CHECK(
        s.run(
            args + R"([{"type":"section","text":{"type":"mrkdwn","text":"Hello <@U02|friend>!"}}])"
        ) == 0
    );
    CHECK(s.output.root()["mentions"][0]["id"].str() == "U02");

    s.steps = {{"auth.test", auth}, {"conversations.info", dm}};
    CHECK(
        s.run(
            R"("action":"send","channel":"D01","expect_user":"UWRONG","blocks":[{"type":"divider"}],"send":true)"
        ) == 30
    );
}

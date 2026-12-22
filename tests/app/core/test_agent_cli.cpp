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
struct Step {
    std::string method, answer;
    Params      expect = {};
    std::string error  = {};
};
struct Scenario {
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
            }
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

TEST("agent_cli: requires a fixed operation and the exact signed-in workspace") {
    Scenario s;
    CHECK(s.run(R"("action":"status","method":"chat.postMessage")") == 2);
    CHECK(s.run(R"("action":"chat.postMessage")") == 2);
    CHECK(s.run(R"("action":"read","channel":"C01","limit":"1")") == 2);
    s.steps = {{"auth.test", R"({"ok":true,"team_id":"T02","user_id":"U01"})"}};
    CHECK(s.run(R"("action":"read","channel":"C01")") == 12);
}

TEST("agent_cli: history accepts the Unix epoch as an inclusive lower bound") {
    Scenario s;
    s.steps = {
        {"auth.test", auth},
        {"conversations.history", R"({"messages":[]})", {{"oldest", "0.000000"}}}
    };
    CHECK(s.run(R"("action":"read","channel":"C01","oldest":"0.000000")") == 0);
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

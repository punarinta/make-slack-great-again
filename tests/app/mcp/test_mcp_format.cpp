// CSV rows, mention decoding, the smart limit parser.
#include "app/mcp/format.h"
#include "support/test.h"

TEST("mcp_format: csv quotes and joins") {
    CHECK_STR(mcp::format::csvRow({"a", "b,c", "d\"e"}), "a,\"b,c\",\"d\"\"e\"");
}

TEST("mcp_format: limit parses counts and windows") {
    int64_t oldest = 0;
    int     count  = 0;
    CHECK(mcp::format::parseLimit("50", 0, &oldest, &count));
    CHECK(count == 50);
    CHECK(mcp::format::parseLimit("1d", 1'700'000'000, &oldest, &count));
    CHECK(count == 100);
    CHECK(oldest > 0 && oldest < 1'700'000'000);
    CHECK_FALSE(mcp::format::parseLimit("banana", 0, &oldest, &count));
}

TEST("mcp_format: text decodes mentions and links") {
    // decodeText takes a Store for name lookup; an empty Store leaves ids.
    model::Store store;
    CHECK_STR(
        mcp::format::decodeText("hi <@U1> <#C1|general> <http://x|here>", store, "T1"),
        "hi <@U1> #general here (http://x)"
    );
}

TEST("mcp_format: blocks flatten to one line") {
    json::Document doc;
    doc.parse(R"([
        {"type":"header","text":{"type":"plain_text","text":"Big header"}},
        {"type":"section","text":{"type":"mrkdwn","text":"Section body"},
         "fields":[{"type":"mrkdwn","text":"Field one"},{"type":"mrkdwn","text":"Field two"}]},
        {"type":"context","elements":[{"type":"mrkdwn","text":"ctx one"},{"type":"mrkdwn","text":"ctx two"}]},
        {"type":"rich_text","elements":[
            {"type":"rich_text_section","elements":[
                {"type":"text","text":"Hello"},
                {"type":"user","user_id":"U1"},
                {"type":"channel","channel_id":"C1"},
                {"type":"emoji","name":"wave"},
                {"type":"link","url":"https://example.com","text":"Example"}
            ]}
        ]},
        {"type":"divider"}
    ])");
    CHECK_STR(
        mcp::format::blocksToText(doc.root()),
        "Big header Section body Field one Field two ctx one ctx two Hello <@U1> <#C1> :wave: "
        "Example"
    );
}

TEST("mcp_format: attachments summarize their parts") {
    json::Document doc;
    doc.parse(R"([
        {"title":"Deploy","title_link":"https://example.com/deploy","author_name":"Alice",
         "pretext":"Pre","text":"Line one\nLine two",
         "fields":[{"title":"Status","value":"ok"}],"footer":"Foot",
         "blocks":[{"type":"section","text":{"type":"mrkdwn","text":"Block body"}}]},
        {"text":"Second"}
    ])");
    CHECK_STR(
        mcp::format::attachmentsToText(doc.root()),
        "[Deploy](https://example.com/deploy); Alice; Pre; Line one Line two; Status: ok; Foot; "
        "Block body, Second"
    );
}

TEST("mcp_format: email files summarize sender, cc and subject") {
    json::Document doc;
    doc.parse(R"([
        {"filetype":"email","from":[{"name":"Alice","address":"alice@example.com"}],
         "cc":[{"name":"Bob","address":"bob@example.com"}],"subject":"Hello there"},
        {"mode":"email","from":[{"name":"","address":"carol@example.com"}],"subject":"Second"},
        {"filetype":"pdf","subject":"Ignored"}
    ])");
    CHECK_STR(
        mcp::format::emailFilesToText(doc.root()),
        "Email, From: alice at example.com, CC: bob at example.com, Subject: Hello there, "
        "Email, From: carol at example.com, CC: , Subject: Second"
    );
}

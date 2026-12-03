#include "app/agent_cli/request.h"
#include "base/file.h"
#include "base/time.h"
#include "support/test.h"
#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace {
std::string privateDir(const std::string &parent, std::string_view name) {
    const auto dir = file::join(parent, name);
    file::makeDirs(dir);
#ifndef _WIN32
    ::chmod(dir.c_str(), 0700);
#endif
    return dir;
}
std::string packet(int64_t deadline) {
    json::Writer wire;
    return wire.beginObject()
        .key("v")
        .value(int64_t(1))
        .key("expires")
        .value(deadline)
        .key("args")
        .beginObject()
        .key("action")
        .value("workspaces")
        .endObject()
        .endObject()
        .take();
}
} // namespace

TEST("agent CLI request: a private request is claimed once, cancellation prevents a late reply") {
    const std::string id(32, 'a');
    const auto        cache = base::test::makeTempDir("cli-request-");
    const auto        dir   = privateDir(privateDir(cache, "agent-cli"), id);
    const auto        input = file::join(dir, "request.json");
    REQUIRE(file::writeAtomic(input, packet(base::nowSecs() + 60), 0600));
    REQUIRE(file::writeAtomic(file::join(dir, "response.part"), "", 0600));
    CHECK(!agent_cli::takeRequest(cache, "../request"));
    auto req = agent_cli::takeRequest(cache, id);
    REQUIRE(req);
    CHECK(req->active());
    CHECK(!agent_cli::takeRequest(cache, id));
    req->finish({0, R"({"status":"done"})"});
    std::string answer;
    REQUIRE(file::readAll(file::join(dir, "response.json"), &answer));
    json::Document parsed;
    REQUIRE(parsed.parse(answer));
    CHECK_STR(parsed.root()["result"]["status"].str(), "done");
    base::test::removeTree(dir);
    CHECK(!req->active());
    req->finish({0, "{}"});
    CHECK(!file::exists(dir));
}

TEST("agent CLI request: expired and insecure inputs fail closed") {
    const std::string id(32, 'b');
    const auto        cache = base::test::makeTempDir("cli-request-");
    const auto        dir   = privateDir(privateDir(cache, "agent-cli"), id);
    const auto        input = file::join(dir, "request.json");
    REQUIRE(file::writeAtomic(input, packet(base::nowSecs() - 2), 0600));
    CHECK(!agent_cli::takeRequest(cache, id));
#ifndef _WIN32
    REQUIRE(file::writeAtomic(input, packet(base::nowSecs() + 60), 0644));
    REQUIRE(::chmod(input.c_str(), 0644) == 0);
    CHECK(!agent_cli::takeRequest(cache, id));
#endif
}

TEST("agent CLI grants: mutations require an exact workspace, operation and target") {
    const auto cfg     = base::test::makeTempDir("cli-rules-");
    const auto allowed = [&](std::string_view wire) {
        json::Document doc;
        return doc.parse(std::string(wire)) && agent_cli::permitted(cfg, doc.root());
    };
    constexpr auto send = R"({"action":"send","workspace":"T01","channel":"C01","send":true})";
    CHECK(!allowed(send));
    CHECK(allowed(R"({"action":"send","workspace":"T01","channel":"C01"})"));
    const auto path = file::join(cfg, "agent-cli-permissions.json");
    REQUIRE(
        file::writeAtomic(
            path,
            R"({"v":1,"workspaces":{"T01":{"send":["C01"],"groups members":["S01"],"saved clear-completed":["workspace"]}}})",
            0600
        )
    );
    CHECK(allowed(send));
    CHECK(!allowed(R"({"action":"send","workspace":"T02","channel":"C01","send":true})"));
    CHECK(!allowed(R"({"action":"send","workspace":"T01","channel":"C02","send":true})"));
    CHECK(!allowed(R"({"action":"reaction add","workspace":"T01","channel":"C01","apply":true})"));
    CHECK(allowed(R"({"action":"groups members","workspace":"T01","group":"S01","apply":true})"));
    CHECK(allowed(R"({"action":"saved clear-completed","workspace":"T01","apply":true})"));
    CHECK(!allowed(R"({"action":"something else","workspace":"T01","apply":true})"));
    REQUIRE(file::remove(path));
    CHECK(!allowed(send));
}

TEST("agent CLI grants: attachments check the verified file ID and every Slack share") {
    const auto     cfg  = base::test::makeTempDir("cli-file-grants-");
    const auto     path = file::join(cfg, "agent-cli-permissions.json");
    json::Document req, shared;
    REQUIRE(req.parse(R"({"action":"files download","workspace":"T01","file":"F01"})"));
    REQUIRE(shared.parse(
        R"({"id":"F01","groups":["G1"],"shares":{"public":{"C1":[]},"private":{"D1":[]}}})"
    ));
    const auto allowed = [&] { return agent_cli::permittedFile(cfg, req.root(), shared.root()); };
    CHECK(!allowed());
    const auto set = [&](std::string grant) {
        return file::writeAtomic(path, R"({"v":1,"workspaces":{"T01":{)" + grant + "}}}", 0600);
    };
    REQUIRE(set(R"("files download":["C1"])"));
    CHECK(allowed());
    REQUIRE(set(R"("files download":["F01"])"));
    CHECK(allowed());
    REQUIRE(set(R"("files download":["C2"])"));
    CHECK(!allowed());
    REQUIRE(set(R"("files download":{"deny":["D1"]})"));
    CHECK(!allowed());
    REQUIRE(set(R"("files download":{"deny":["C2"]})"));
    CHECK(allowed());
    REQUIRE(set(R"("files download":true,"enabled_actions":["status"])"));
    CHECK(!allowed());
    CHECK(!agent_cli::permitted(cfg, req.root()));
    REQUIRE(file::writeAtomic(path, R"({"v":1,"workspaces":{"*":{"files download":true}}})", 0600));
    CHECK(allowed());
    REQUIRE(
        file::writeAtomic(
            path,
            R"({"v":1,"workspaces":{"*":{"files download":true},"T01":{"files download":false}}})",
            0600
        )
    );
    CHECK(!allowed());
    REQUIRE(set(R"("files download":true)"));
    REQUIRE(shared.parse(R"({"id":"FOTHER"})"));
    CHECK(!allowed());
    base::test::removeTree(cfg);
}

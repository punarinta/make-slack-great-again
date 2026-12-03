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

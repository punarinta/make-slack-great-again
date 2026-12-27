#include "app/agent_cli/grants.h"
#include "app/agent_cli/request.h"
#include "base/file.h"
#include "base/time.h"
#include "support/test.h"
#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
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
#ifndef _WIN32
    // The caller holds a lock on its request for as long as it lives.
    const int caller = ::open(input.c_str(), O_RDONLY);
    REQUIRE(::flock(caller, LOCK_EX) == 0);
#endif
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
    // A refused download leaves no bytes behind.
    REQUIRE(file::writeAtomic(req->attachment(), "bytes", 0600));
    REQUIRE(file::writeAtomic(file::join(dir, "response.part"), "", 0600));
    REQUIRE(req->finish({30, "{}"}));
    CHECK(!file::exists(req->attachment()));
#ifndef _WIN32
    ::close(caller);
    CHECK(!req->active());
#endif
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
        return doc.parse(std::string(wire)) &&
               agent_cli::Grants(cfg, doc.root()["workspace"].str()).permits(doc.root());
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
    // Editing has its own grant: a send grant for the channel does not cover it.
    CHECK(!allowed(R"({"action":"edit","workspace":"T01","channel":"C01","apply":true})"));
    REQUIRE(file::writeAtomic(path, R"({"v":1,"workspaces":{"T01":{"edit":["C01"]}}})", 0600));
    CHECK(allowed(R"({"action":"edit","workspace":"T01","channel":"C01","apply":true})"));
    CHECK(!allowed(R"({"action":"edit","workspace":"T01","channel":"C02","apply":true})"));
    CHECK(!allowed(R"({"action":"edit","workspace":"T02","channel":"C01","apply":true})"));
    CHECK(!allowed(send));
    REQUIRE(
        file::writeAtomic(
            path,
            R"({"v":1,"workspaces":{"T01":{"enabled_actions":["read"],"edit":["C01"]}}})",
            0600
        )
    );
    CHECK(!allowed(R"({"action":"edit","workspace":"T01","channel":"C01"})"));
    REQUIRE(file::remove(path));
    CHECK(!allowed(R"({"action":"edit","workspace":"T01","channel":"C01","apply":true})"));
    CHECK(!allowed(send));
}

TEST("agent CLI grants: attachments check the verified file ID and every Slack share") {
    const auto     cfg  = base::test::makeTempDir("cli-file-grants-");
    const auto     path = file::join(cfg, "agent-cli-permissions.json");
    json::Document shared;
    REQUIRE(shared.parse(
        R"({"id":"F01","groups":["G1"],"shares":{"public":{"C1":[]},"private":{"D1":[]}}})"
    ));
    const auto grants  = [&] { return agent_cli::Grants(cfg, "T01"); };
    const auto allowed = [&] { return grants().mayDownload(shared.root()); };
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
    CHECK(!grants().enabled("files download") && grants().enabled("status"));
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
    base::test::removeTree(cfg);
}

TEST("agent CLI grants: the attachment size limit comes from the grants file") {
    const auto     cfg   = base::test::makeTempDir("cli-download-limit-");
    const auto     path  = file::join(cfg, "agent-cli-permissions.json");
    constexpr auto mib   = agent_cli::kMiB;
    const auto     limit = [&] { return agent_cli::Grants(cfg, "T01").downloadLimit(); };
    const auto     set   = [&](std::string workspaces) {
        return file::writeAtomic(path, R"({"v":1,"workspaces":{)" + workspaces + "}}", 0600);
    };
    CHECK(limit() == 5 * mib);
    REQUIRE(set(R"("*":{"download_limit_mib":20})"));
    CHECK(limit() == 20 * mib);
    REQUIRE(set(R"("*":{"download_limit_mib":20},"T01":{"download_limit_mib":1024})"));
    CHECK(limit() == 1024 * mib);
    for (const char *bad : {"0", "1025", "-1", "1.5", "\"64\"", "true"}) {
        REQUIRE(set(
            std::string(R"("*":{"download_limit_mib":20},"T01":{"download_limit_mib":)") + bad + "}"
        ));
        CHECK(limit() == 5 * mib);
    }
#ifndef _WIN32
    // A grants file others can write is not trusted, so the default applies.
    REQUIRE(set(R"("T01":{"download_limit_mib":64})"));
    ::chmod(path.c_str(), 0666);
    CHECK(limit() == 5 * mib);
#endif
    base::test::removeTree(cfg);
}

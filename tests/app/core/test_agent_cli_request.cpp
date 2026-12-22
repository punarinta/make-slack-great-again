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

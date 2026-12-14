#include "app/agent_cli/request.h"
#include "app/agent_cli/catalog.h"
#include "net/transport.h"
#include "base/file.h"
#include "base/time.h"
#include "support/test.h"
#ifndef _WIN32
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

TEST("agent CLI grants: the attachment size limit comes from the grants file") {
    const auto     cfg  = base::test::makeTempDir("cli-download-limit-");
    const auto     path = file::join(cfg, "agent-cli-permissions.json");
    json::Document req;
    REQUIRE(req.parse(R"({"action":"files download","workspace":"T01","file":"F01"})"));
    constexpr size_t mib   = 1024 * 1024;
    const auto       limit = [&] { return agent_cli::downloadLimit(cfg, req.root()); };
    const auto       set   = [&](std::string workspaces) {
        return file::writeAtomic(path, R"({"v":1,"workspaces":{)" + workspaces + "}}", 0600);
    };
    CHECK(limit() == agent_cli::defaultDownloadLimit);
    REQUIRE(set(R"("*":{"download_limit_mib":20})"));
    CHECK(limit() == 20 * mib);
    REQUIRE(set(R"("*":{"download_limit_mib":20},"T01":{"download_limit_mib":1024})"));
    CHECK(limit() == 1024 * mib);
    for (const char *bad : {"0", "1025", "-1", "1.5", "\"64\"", "true"}) {
        REQUIRE(set(
            std::string(R"("*":{"download_limit_mib":20},"T01":{"download_limit_mib":)") + bad + "}"
        ));
        CHECK(limit() == agent_cli::defaultDownloadLimit);
    }
#ifndef _WIN32
    // A grants file others can write is not trusted, so the default applies.
    REQUIRE(set(R"("T01":{"download_limit_mib":64})"));
    ::chmod(path.c_str(), 0666);
    CHECK(limit() == agent_cli::defaultDownloadLimit);
#endif
    base::test::removeTree(cfg);
}

TEST(
    "agent CLI request: binary attachments stream into a private job and publish with its response"
) {
    const auto cache = base::test::makeTempDir("cli-binary-");
    const auto root  = privateDir(cache, "agent-cli");
    int        index = 0;
    for (std::string_view mode :
         {"ok",
          "zero",
          "short",
          "over",
          "redirect",
          "html",
          "deny",
          "revoke",
          "cancel",
          "bad_length",
          "response_write",
          "response_claim",
          "collision"}) {
        auto       id           = std::string(31, 'f') + "0123456789abcdef"[index++];
        auto       dir          = privateDir(root, id);
        const auto part         = file::join(dir, "attachment.part");
        const auto final        = file::join(dir, "attachment.bin");
        const auto responsePart = file::join(dir, "response.part");
        auto       packet =
            std::string(R"({"v":1,"expires":)") + std::to_string(base::nowSecs() + 60) +
            R"(,"args":{"workspace":"T1","action":"files download","file":"F1","binary":true}})";
        REQUIRE(file::writeAtomic(file::join(dir, "request.json"), packet, 0600));
        REQUIRE(file::writeAtomic(responsePart, "", 0600));
        auto req = agent_cli::takeRequest(cache, id);
        REQUIRE(req);
        const std::string bytes = mode == "zero" ? std::string() : std::string("a\0b\n", 4);
        json::Document    fileInfo;
        REQUIRE(fileInfo.parse(
            R"({"id":"F1","name":"fixture","mimetype":"application/octet-stream","url_private_download":"https://files.slack.com/files-pri/T1-F1/download/fixture","size":)" +
            std::to_string(bytes.size()) + "}"
        ));
        if (mode == "collision")
            REQUIRE(file::writeAtomic(final, "do not replace", 0600));
        agent_cli::CatalogAccess access;
        int                      calls   = 0;
        bool                     granted = mode != "deny";
        access.downloadFile              = [&](const std::string &file, int ms, bool binary) {
            CHECK(file == "F1" && binary);
            agent_cli::Result result{-1, "{}"};
            agent_cli::fetchCatalogFile(
                fileInfo.root(),
                file,
                ms,
                [&](net::Request get, auto reply) {
                    ++calls;
                    REQUIRE(get.handler);
                    CHECK(net::detail::bodySink(get, 200) == get.handler.get());
                    CHECK(net::detail::bodySink(get, 302) == get.handler.get());
                    CHECK(get.maxRedirects == 0);
                    CHECK(file::exists(part));
#ifndef _WIN32
                    struct stat st{};
                    CHECK(::lstat(part.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
#endif
                    for (size_t i = 0; i < bytes.size() - (mode == "short"); ++i)
                        CHECK(get.handler->body(&bytes[i], 1));
                    if (mode == "over")
                        CHECK_FALSE(get.handler->body("!", 1));
                    if (mode == "revoke")
                        granted = false;
                    net::Response rsp;
                    rsp.status = mode == "redirect" ? 302 : 200;
                    if (mode == "bad_length")
                        rsp.headers.push_back({"Content-Length", "1000"});
                    if (mode == "html")
                        rsp.headers.push_back({"Content-Type", "text/html"});
                    reply(std::move(rsp));
                },
                [&] { return granted; },
                [&](agent_cli::Result r) { result = std::move(r); },
                [&] { return req->openAttachment(); }
            );
            return result;
        };
        auto result = agent_cli::executeCatalog(req->document.root()["args"], {}, "U1", access);
        CHECK((calls == 0) == (mode == "deny"));
        CHECK(result.json.find("data_base64") == std::string::npos);
        CHECK(result.json.find("files.slack.com") == std::string::npos);
        if (mode != "collision")
            CHECK_FALSE(file::exists(final));
        if (mode == "cancel")
            file::remove(file::join(dir, "processing.json"));
        if (mode == "response_write")
            file::remove(responsePart);
        if (mode == "response_claim")
            privateDir(dir, "response.json");
        const bool delivered = req->finish(result);
        if (mode == "ok" || mode == "zero") {
            CHECK(delivered && result.code == 0);
            std::string actual;
            REQUIRE(file::readAll(final, &actual));
            CHECK(actual == bytes);
            CHECK(file::exists(file::join(dir, "response.json")));
        } else if (mode == "collision") {
            std::string original;
            CHECK(!delivered && file::readAll(final, &original) && original == "do not replace");
        } else {
            CHECK_FALSE(file::exists(final));
            if (mode == "cancel" || mode == "response_write" || mode == "response_claim")
                CHECK_FALSE(delivered);
            else
                CHECK(delivered && result.code != 0);
        }
        CHECK_FALSE(file::exists(part));
    }
    base::test::removeTree(cache);
}

#ifndef _WIN32
TEST("agent CLI request: a symlink cannot redirect the attachment spool") {
    const auto cache         = base::test::makeTempDir("cli-spool-link-");
    const auto root          = privateDir(cache, "agent-cli");
    const auto id            = std::string(32, 'c');
    const auto dir           = privateDir(root, id);
    const auto protectedFile = file::join(cache, "existing");
    REQUIRE(file::writeAtomic(protectedFile, "keep", 0600));
    const auto part  = file::join(dir, "attachment.part");
    const auto final = file::join(dir, "attachment.bin");
    auto       packet =
        std::string(R"({"v":1,"expires":)") + std::to_string(base::nowSecs() + 60) +
        R"(,"args":{"workspace":"T1","action":"files download","file":"F1","binary":true}})";
    REQUIRE(file::writeAtomic(file::join(dir, "request.json"), packet, 0600));
    REQUIRE(file::writeAtomic(file::join(dir, "response.part"), "", 0600));
    auto req = agent_cli::takeRequest(cache, id);
    REQUIRE(req);
    REQUIRE(::symlink(protectedFile.c_str(), part.c_str()) == 0);
    CHECK(!req->openAttachment());
    REQUIRE(file::remove(part));
    auto spool = req->openAttachment();
    REQUIRE(spool && spool->write("raw!", 4) && spool->commit());
    REQUIRE(file::remove(part));
    REQUIRE(::symlink(protectedFile.c_str(), part.c_str()) == 0);
    CHECK_FALSE(req->finish(
        {0, R"({"status":"done","workspace":"T1","id":"F1","size":4,"transfer":"spool"})"}
    ));
    CHECK(!file::exists(final));
    std::string original;
    CHECK(file::readAll(protectedFile, &original) && original == "keep");
    base::test::removeTree(cache);
}
#endif

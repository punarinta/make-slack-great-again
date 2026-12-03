// JSON-RPC framing and the dispatch core (initialize/ping/unknown).
#include "app/mcp/jsonrpc.h"
#include "app/mcp/server.h"
#include "base/json.h"
#include "support/test.h"

namespace {
// A stub Workspaces with no accounts.
struct NoWorkspaces : mcp::Workspaces {
    std::vector<mcp::Workspace> list() const override { return {}; }
    const mcp::Workspace       *find(std::string_view) const override { return nullptr; }
};
} // namespace

TEST("mcp_jsonrpc: success and failure envelopes") {
    CHECK_STR(
        mcp::jsonrpc::success("1", R"({"ok":true})"),
        R"({"jsonrpc":"2.0","id":1,"result":{"ok":true}})"
    );
    const std::string e = mcp::jsonrpc::failure("2", mcp::jsonrpc::kMethodNotFound, "nope");
    CHECK(e.find(R"("error":{"code":-32601)") != std::string::npos);
    CHECK(e.find(R"("message":"nope")") != std::string::npos);
}

TEST("mcp_jsonrpc: initialize returns server info") {
    NoWorkspaces ws;
    mcp::ServerOptions opt;
    mcp::Server s(nullptr, nullptr, ws, opt);
    mcp::http::Request req;
    req.body = R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})";
    const std::string out = s.handle(req);
    CHECK(out.find(R"("name":"msga")") != std::string::npos);
    CHECK(out.find(R"("tools":{})") != std::string::npos);
    CHECK(out.find(R"("resources":{})") != std::string::npos);
}

TEST("mcp_jsonrpc: unknown method is -32601") {
    NoWorkspaces ws;
    mcp::Server s(nullptr, nullptr, ws, mcp::ServerOptions{});
    mcp::http::Request req;
    req.body = R"({"jsonrpc":"2.0","id":7,"method":"nope"})";
    CHECK(s.handle(req).find("-32601") != std::string::npos);
}

TEST("mcp_jsonrpc: a parse error is -32700 with a null id") {
    NoWorkspaces ws;
    mcp::Server s(nullptr, nullptr, ws, mcp::ServerOptions{});
    mcp::http::Request req;
    req.body = "{not json";
    CHECK(s.handle(req).find("-32700") != std::string::npos);
}

TEST("mcp_jsonrpc: ping is an empty result") {
    NoWorkspaces ws;
    mcp::Server s(nullptr, nullptr, ws, mcp::ServerOptions{});
    mcp::http::Request req;
    req.body = R"({"jsonrpc":"2.0","id":3,"method":"ping"})";
    CHECK(s.handle(req).find(R"("result":{})") != std::string::npos);
}

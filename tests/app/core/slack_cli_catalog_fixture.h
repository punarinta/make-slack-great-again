#pragma once

#include "app/agent_cli/catalog.h"
#include "net/net.h"
#include "support/test.h"

#include <map>
#include <vector>

namespace cli_catalog_fixture {
using agent_cli::CatalogAccess;
using agent_cli::Result;
using S = std::string_view;

struct Step {
    std::string                        method, response;
    std::map<std::string, std::string> parameters;
    std::string                        error;
};

struct Fixture {
    std::vector<Step> expected;
    CatalogAccess     access;
    size_t            index = 0;

    bool enterprise = false;

    Result run(S action, S fields = {}) {
        json::Document request;
        std::string    wire = R"({"workspace":"T1","action":")" + std::string(action) + "\"";
        if (!fields.empty())
            wire += "," + std::string(fields);
        if (!CHECK(request.parse(wire + "}")))
            return {2, "{}"};
        auto call = [&](S method, std::string form, json::Document &out, int ms) {
            CHECK(ms > 0 && ms <= 15000);
            if (!CHECK(index < expected.size()))
                return std::string("unexpected_call");
            const auto &step = expected[index++];
            CHECK(method == step.method);
            for (const auto &[name, value] : step.parameters)
                CHECK(net::queryValue(form, name) == value);
            if (!step.response.empty())
                CHECK(out.parse(step.response));
            return step.error;
        };
        return agent_cli::executeCatalog(request.root(), call, "UME", access, {}, enterprise);
    }
};

inline json::Document resultJson(const Result &result, int code = 0) {
    CHECK(result.code == code);
    json::Document answer;
    CHECK(answer.parse(result.json));
    return answer;
}
} // namespace cli_catalog_fixture

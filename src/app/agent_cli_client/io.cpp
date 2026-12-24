#include "app/agent_cli_client/client.h"

#include <algorithm>

namespace cli {
bool validId(std::string_view id, std::string_view prefixes) {
    return id.size() >= 2 && prefixes.find(id.front()) != std::string_view::npos &&
           std::all_of(id.begin() + 1, id.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z');
           });
}
Reply error(int code, std::string_view message, std::string_view hint) {
    json::Writer w;
    w.beginObject().key("error").value(message);
    if (!hint.empty())
        w.key("hint").value(hint);
    return {code, w.endObject().take()};
}
std::string envelope(const Reply &reply) {
    return "{\"code\":" + std::to_string(reply.code) + ",\"result\":" + reply.result + "}";
}
void appendQuoted(std::string &out, std::string_view text) {
    out += '"';
    for (const char c : text) {
        if (c == '"')
            out += '"';
        out += c;
    }
    out += '"';
}
void appendCsvField(std::string &out, std::string_view text, bool forceQuotes) {
    if (forceQuotes || text.find_first_of(",\"\r\n") != text.npos)
        appendQuoted(out, text);
    else
        out += text;
}

} // namespace cli

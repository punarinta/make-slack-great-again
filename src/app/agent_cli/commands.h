// Fixed, workspace-scoped operations. The desktop supplies the Slack client.
// Callers cannot choose an API method, URL or credentials.
#pragma once

#include "base/json.h"
#include "prim/fn.h"

#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace agent_cli {

struct CatalogAccess;

using Call = prim::Fn<
    std::string(std::string_view method, std::string form, json::Document &answer, int timeoutMs)>;

using DmChannels = std::map<std::string, std::string, std::less<>>; // peer ID to its DM channel

struct Result {
    int         code;
    std::string json;
};

Result error(int code, std::string_view reason);
// One live operation. The exact workspace comes from the running application.
Result execute(
    json::Value          request,
    std::string_view     workspace,
    const Call          &call,
    const DmChannels    &dmChannels = {},
    const CatalogAccess *catalog    = nullptr
);

// One out-of-line copy of the steps every fixed operation repeats: reading a
// request field, writing a result field, adding a form parameter.
namespace detail {

using Ids = DmChannels; // an ordered set of IDs; the mapped strings stay empty

// False when the key is already present (the first value is kept).
bool               addPair(DmChannels &map, std::string_view key, std::string_view value);
bool               addId(Ids &ids, std::string_view id);
const std::string *findId(const DmChannels &map, std::string_view key);

std::string_view text(json::Value object, const char *key);
std::string_view textOr(json::Value object, const char *key, const char *fallback);
bool             flag(json::Value object, const char *key);
int64_t          integer(json::Value object, const char *key, int64_t fallback = 0);

// A Slack message as a person reads it: its text, then what its Block Kit blocks and
// legacy attachments say beyond that text. Link previews are left out.
std::string messageBody(json::Value message);

void put(json::Writer &out, const char *key, std::string_view value);
void putInt(json::Writer &out, const char *key, int64_t value);
void putBool(json::Writer &out, const char *key, bool value);
// Copies each of the space-separated members that `source` has.
void copyFields(json::Writer &out, json::Value source, const char *keys);

void addForm(std::string &form, const char *key, std::string_view value);
void addNumber(std::string &form, const char *key, int64_t value);

// A Slack object ID: 2 to 32 upper-case letters and digits after a known prefix.
bool        validId(std::string_view text, const char *prefixes);
// Decimal seconds (at most `secondsDigits`), a dot and six fractional digits.
bool        decimalTs(std::string_view text, size_t secondsDigits);
// `word` is one of the space-separated `words`.
bool        hasWord(const char *words, std::string_view word);
bool        slackHost(std::string_view host);
const char *statusName(int code, bool dryRun);
void        reply(const prim::Fn<void(Result)> &done, int code, const char *reason);

} // namespace detail

} // namespace agent_cli

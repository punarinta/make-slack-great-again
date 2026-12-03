// Tool output formatting for the MCP read tools: RFC 4180 CSV rows, Slack
// mrkdwn decoding, and the smart `limit` parser (a count, or a `1d`/`2w`/`1m`
// window). See docs/MCP.md.
#pragma once

#include "app/model/store.h" // decodeText looks names up in the live Store
#include "base/json.h"       // blocks/attachments/email flattening

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mcp::format {

// One CSV record: fields joined by ',', each quoted per RFC 4180 when it holds
// a comma, a quote or a line break (quotes doubled). No trailing newline.
std::string csvRow(const std::vector<std::string> &fields);
// The same record appended to `out` (the large CSVs build in place).
void        csvRow(std::string &out, const std::vector<std::string> &fields);

// Slack mrkdwn with its `<…>` tokens resolved for reading: a known `<@U…>` as
// `@user`, `<#C…|name>` as `#name`, `<url|label>` as `label (url)`, `<url>` as
// `url`. An unknown user id keeps its raw token. `teamId` is the aggregate
// endpoint's workspace id; the Store already belongs to one workspace, so it
// is currently only reserved for cross-workspace mentions.
std::string decodeText(std::string_view mrkdwn, const model::Store &store, std::string_view teamId);

// Parses a history `limit` argument. A bare count ("50") sets *count and no
// window; a duration ("1d"/"2w"/"1m", case-insensitive) asks for the newest
// 100 messages in a window ending at nowSecs, setting *oldest. False when the
// argument is neither — the caller reports a bad argument.
bool parseLimit(std::string_view limit, int64_t nowSecs, int64_t *oldest, int *count);

// The three message-body flatteners, over the raw Slack JSON a
// conversations.history/search response carries. blocksToText turns Block Kit
// into one line; attachmentsToText summarizes legacy attachments; emailFilesToText
// summarizes .eml files. Empty when there is nothing to add.
std::string blocksToText(const json::Value &blocks);
std::string attachmentsToText(const json::Value &attachments);
std::string emailFilesToText(const json::Value &files);

} // namespace mcp::format

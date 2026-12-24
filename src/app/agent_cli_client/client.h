// The pieces every command shares.
#pragma once

#include "base/json.h"

#include <optional>
#include <string>
#include <vector>

namespace cli {

using Args                  = std::vector<std::string>;
constexpr size_t maxRequest = 96 * 1024;

// The arguments from argv[first], and standard streams ready for a
// command-line caller (startup_posix.cpp, startup_win.cpp).
Args startCommandLine(int argc, char **argv, int first);
bool validId(std::string_view id, std::string_view prefixes);

struct Reply {
    Reply(int exitCode, std::string json) : code(exitCode), result(std::move(json)) {}
    int         code;
    std::string result;
    bool        raw = false;
};
Reply       error(int code, std::string_view message, std::string_view hint = {});
std::string envelope(const Reply &reply);
// Double embedded quotes in a quoted field. CSV also quotes commas and line breaks.
void        appendQuoted(std::string &out, std::string_view text);
void        appendCsvField(std::string &out, std::string_view text, bool forceQuotes = false);

} // namespace cli

#include "app/agent_cli_client/input.h"

#include "base/str.h"

namespace cli {

bool optionValue(const Args &args, size_t &i, size_t equals, std::string_view &value) {
    if (equals != std::string_view::npos) {
        value = std::string_view(args[i]).substr(equals + 1);
    } else {
        if (i + 1 == args.size() || (args[i + 1] != "-" && args[i + 1].starts_with('-')))
            return false;
        value = args[++i];
    }
    return true;
}

bool oneOf(std::string_view word, std::string_view list) {
    str::Splitter words(list, ' ');
    for (std::string_view next; words.next(&next);)
        if (next == word)
            return true;
    return false;
}

} // namespace cli

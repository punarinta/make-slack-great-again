#include "app/agent_cli_client/help.h"

#include <algorithm>

namespace cli {

std::optional<Reply> help(const Args &args) {
    std::string action;
    bool        requested = args.empty();
    for (const auto &word : args) {
        if (word == "--")
            break;
        if (word == "--help" || word == "-h") {
            requested = true;
            break;
        }
        if (!word.starts_with('-') && std::ranges::count(action, ' ') < 1) {
            if (!action.empty())
                action += ' ';
            action += word;
        }
    }
    if (!requested)
        return {};
    std::string text;
    if (action == "session")
        text = "Usage: msga-slack session\n"
               "Send a JSON argv array per line.\n"
               "Each reply contains the command's exit code and result. EOF ends the session.\n"
               "Example: [\"find\",\"@alice\"]\n";
    else if (action == "read")
        text = "Usage: msga-slack read TARGET [--limit N] [--thread TS]\n"
               "TARGET is '#channel', a channel ID or a message link (reads its thread).\n"
               "Prints the newest N cached messages (default 20), one per line.\n"
               "  --thread TS      the cached part of the thread under the message with that ts\n"
               "  --allow-stale    also works with MSGA closed\n"
               "  --json           full records: IDs, permalinks, reactions, file details\n"
               "  --format csv     the same rows as CSV; --fields ts,author,text keeps columns\n"
               "  --include-activity  --workspace TEAM\n";
    else if (action == "search")
        text = "Usage: msga-slack search 'words' [--in CHANNEL] [--limit N] [--workspace TEAM]\n"
               "Prints the newest cached messages that contain all the words, one per line.\n"
               "  --json (full records), --format csv, --fields ts,author,text\n";
    else if (action == "find")
        text = "Usage: msga-slack find QUERY [--workspace TEAM] [--allow-stale]\n";
    else if (action == "open")
        text = "Usage: msga-slack open PERMALINK --change-operator-view [--workspace TEAM]\n";
    else if (action == "status")
        text = "Usage: msga-slack status [--workspace TEAM]\n";
    if (text.empty())
        text = "Usage: msga-slack COMMAND [OPTIONS]\n"
               "  msga-slack read '#channel' [--limit N] [--thread TS]\n"
               "  msga-slack search 'words' [--in '#channel'] [--limit N]\n"
               "No setup is needed with one signed-in workspace.\n"
               "Commands: status, find, read, search, open, session\n"
               "Use msga-slack COMMAND --help for command options.\n";
    Reply reply(0, std::move(text));
    reply.raw = true;
    return reply;
}

} // namespace cli

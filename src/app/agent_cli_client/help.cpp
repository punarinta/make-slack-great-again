#include "app/agent_cli_client/help.h"
#include "app/agent_cli_client/catalog.h"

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
    std::string text = catalogHelp(action);
    if (action == "session")
        text = "Usage: msga-slack session\n"
               "Send a JSON argv array per line, or an object with argv and stdin.\n"
               "Each reply contains the command's exit code and result. EOF ends the session.\n"
               "Example: [\"workspaces\"]\n";
    else if (action == "read")
        text = "Usage: msga-slack read TARGET [--since 90d|YYYY-MM-DD] [--limit N] [--thread TS]\n"
               "TARGET is '#channel', a channel ID or a message link (reads its thread).\n"
               "Prints the newest N messages (default 20) since yesterday or --since, one per\n"
               "line. The cache answers when it holds the conversation, Slack otherwise.\n"
               "  --thread TS      the whole thread under the message with that ts\n"
               "  --limit N        more messages; a closing '# older messages' line marks a cut\n"
               "  --live           ask Slack even when the cache could answer\n"
               "  --allow-stale    cache only; also works with MSGA closed\n"
               "  --json           full records: IDs, permalinks, reactions, file details\n"
               "  --format csv     the same rows as CSV; --fields ts,author,text keeps columns\n"
               "  --page [--cursor CURSOR]  page a window 100 at a time; --limit 30d pages a span\n"
               "  --include-activity  --workspace TEAM  --timeout SECONDS  --start-app\n";
    else if (action == "find")
        text = "Usage: msga-slack find QUERY [--workspace TEAM] [--allow-stale]\n";
    else if (action == "open")
        text =
            "Usage: msga-slack open PERMALINK --change-operator-view [--workspace TEAM] [--live]\n";
    else if (action == "confirm")
        text = "Usage: msga-slack confirm --to TARGET --after SECONDS --file PATH [--workspace "
               "TEAM] [--thread TS]\n";
    else if (action == "capabilities")
        text = "Usage: msga-slack capabilities --workspace TEAM\n";
    else if (action == "status" || action == "workspaces")
        text = "Usage: msga-slack status [--live] [--workspace TEAM] [--timeout SECONDS]\n"
               "       msga-slack workspaces [--timeout SECONDS]\n";
    if (text.empty())
        text = "Usage: msga-slack COMMAND [OPTIONS]\n"
               "  msga-slack read '#channel' [--since 7d] [--limit N] [--thread TS]\n"
               "  msga-slack search 'words' [--in '#channel'] [--from-user @handle] [--since 30d]\n"
               "  msga-slack files download --file-id FILE_ID   (prints the saved path)\n"
               "No setup is needed with one signed-in workspace.\n"
               "Commands: status, workspaces, capabilities, find, read, search, confirm, open,\n"
               "          draft, send, edit, directory, channels, users, unreads, saved,\n"
               "          groups, files, reaction, channel, session\n"
               "Use msga-slack COMMAND --help for command options.\n";
    Reply reply(0, std::move(text));
    reply.raw = true;
    return reply;
}

} // namespace cli

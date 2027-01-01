// The one executable's mode decision (agent_cli_client/mode.h).
#include "app/agent_cli_client/mode.h"
#include "support/test.h"

#include <vector>

namespace {

int mode(std::initializer_list<const char *> words) {
    std::vector<const char *> argv(words);
    return cli::commandLineStart(int(argv.size()), argv.data());
}

} // namespace

TEST("one executable: a launch is the desktop unless it is invoked as the command line") {
    // How a double click, a launcher entry, Finder and a second launch arrive.
    CHECK(mode({"msga"}) == 0);
    CHECK(mode({"/usr/bin/msga"}) == 0);
    CHECK(mode({"/Applications/MSGA.app/Contents/MacOS/msga", "-psn_0_123456"}) == 0);
    CHECK(mode({"C:\\Program Files\\msga\\msga.exe"}) == 0);
    // Links and the desktop's own flags, which the app parses itself.
    CHECK(mode({"msga", "msga://oauth?code=1"}) == 0);
    CHECK(mode({"msga", "slack://channel?team=T1&id=C1"}) == 0);
    CHECK(mode({"msga", "https://example.slack.com/archives/C1/p1700000000123456"}) == 0);
    CHECK(mode({"msga", "--theme", "dark"}) == 0);
    CHECK(mode({"msga", "--agent-cli-notify=0123456789abcdef0123456789abcdef"}) == 0);
    CHECK(mode({"msga", "--notification-click=7"}) == 0);
    CHECK(mode({"msga", "--claude-status", "slack"}) == 0);
    CHECK(mode({"msga", "--log", "slack"}) == 0); // only the first argument selects
    CHECK(mode({"msga", "Slack"}) == 0);
    CHECK(mode({"msga-slackware"}) == 0);
    CHECK(mode({nullptr}) == 0);
    // The command line: by name (a link or a copy), or the subcommand.
    CHECK(mode({"msga-slack"}) == 1);
    CHECK(mode({"/home/u/.local/bin/msga-slack", "find", "@a"}) == 1);
    CHECK(mode({"C:\\tools\\msga-slack.exe", "workspaces"}) == 1);
    CHECK(mode({"C:/tools/MSGA-SLACK.EXE"}) == 0); // names are matched as written
    CHECK(mode({"msga", "slack"}) == 2);
    CHECK(mode({"/Applications/MSGA.app/Contents/MacOS/msga", "slack", "--help"}) == 2);
    // --gui starts the desktop under any name (how --start-app launches a copy).
    CHECK(mode({"msga-slack", "--gui"}) == 0);
    CHECK(mode({"msga", "--gui", "slack"}) == 0);
}

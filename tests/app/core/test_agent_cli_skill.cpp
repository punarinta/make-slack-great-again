// The one executable's mode decision (agent_cli_client/mode.h) and the agent
// skill Settings installs (agent_cli/skill_install.h), in a temporary home.
#include "app/agent_cli/skill_install.h"
#include "app/agent_cli_client/mode.h"
#include "base/file.h"
#include "support/test.h"

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

namespace skill = agent_cli::skill;

int mode(std::initializer_list<const char *> words) {
    std::vector<const char *> argv(words);
    return cli::commandLineStart(int(argv.size()), argv.data());
}

std::string text(const std::string &path) {
    std::string out;
    file::readAll(path, &out);
    return out;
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

TEST("agent skill: found per agent, installed, updated, kept when edited, removed") {
    const auto home = base::test::makeTempDir("skill-home-");
    CHECK(skill::targets(home, {}, "msga-slack").empty()); // no agent here
    CHECK(skill::targets({}, {}, "msga-slack").empty());

    file::makeDirs(file::join(home, ".claude"));
    file::makeDirs(file::join(home, ".codex"));
    file::makeDirs(file::join(home, ".omp/agent"));
    auto found = skill::targets(home, {}, "msga-slack");
    REQUIRE(found.size() == 2);
    CHECK_STR(found[0].agents, "Claude Code");
    CHECK_STR(found[0].file, file::join(home, ".claude/skills/msga-slack/SKILL.md"));
    CHECK_STR(found[1].agents, "Codex, OMP");
    CHECK_STR(found[1].file, file::join(home, ".agents/skills/msga-slack/SKILL.md"));
    CHECK(found[0].state == skill::State::Missing);

    auto done = skill::install(found, "msga-slack", false);
    REQUIRE(done.size() == 2);
    CHECK(done[0].result == skill::Result::Installed);
    CHECK(done[1].result == skill::Result::Installed);
    const auto first = text(found[0].file);
    CHECK(first.starts_with("---\nname: msga-slack\ndescription: "));
    CHECK(first.find("\n# msga-skill ") != std::string::npos);
    CHECK(first.find("not on `PATH`") == std::string::npos);
    CHECK_STR(first, skill::document("msga-slack"));
    CHECK_STR(text(found[1].file), first);
#ifndef _WIN32
    struct stat info{};
    REQUIRE(::stat(found[0].file.c_str(), &info) == 0);
    CHECK((info.st_mode & 0777 & ~0644) == 0);
    REQUIRE(::stat(std::string(file::dirName(found[0].file)).c_str(), &info) == 0);
    CHECK((info.st_mode & 0777 & ~0755) == 0);
#endif
    // Nothing else appeared in the home.
    CHECK(!file::exists(file::join(home, ".codex/skills")));
    CHECK(!file::exists(file::join(home, ".omp/agent/skills")));

    // A second run changes nothing.
    found = skill::targets(home, {}, "msga-slack");
    CHECK(found[0].state == skill::State::Current);
    done = skill::install(found, "msga-slack", false);
    CHECK(done[0].result == skill::Result::Unchanged);

    // Another install path: our own copy is updated and names the command.
    const std::string elsewhere = "'/opt/My Apps/msga' slack";
    found                       = skill::targets(home, {}, elsewhere);
    CHECK(found[0].state == skill::State::Outdated);
    done = skill::install(found, elsewhere, false);
    CHECK(done[0].result == skill::Result::Updated);
    CHECK(text(found[0].file).find("Run it as `'/opt/My Apps/msga' slack`") != std::string::npos);
    CHECK(text(found[0].file).starts_with("---\nname: msga-slack\n"));

    // The user's edit is kept, on install and on removal, unless asked.
    const auto mine = text(found[1].file) + "\nMy own note.\n";
    REQUIRE(file::writeAtomic(found[1].file, mine));
    found = skill::targets(home, {}, "msga-slack");
    CHECK(found[1].state == skill::State::Edited);
    done = skill::install(found, "msga-slack", false);
    CHECK(done[0].result == skill::Result::Updated);
    CHECK(done[1].result == skill::Result::SkippedEdited);
    CHECK_STR(text(found[1].file), mine);
    done = skill::remove(found, false);
    CHECK(done[0].result == skill::Result::Removed);
    CHECK(done[1].result == skill::Result::SkippedEdited);
    CHECK(!file::exists(file::dirName(found[0].file))); // the empty directory goes too
    CHECK(file::isDir(file::join(home, ".claude/skills")));
    CHECK_STR(text(found[1].file), mine);
    done = skill::install(found, "msga-slack", true);
    CHECK(done[1].result == skill::Result::Updated);
    CHECK_STR(text(found[1].file), skill::document("msga-slack"));

    // A skill somebody else wrote under the same name is not ours either.
    REQUIRE(file::writeAtomic(found[0].file, "---\nname: msga-slack\n---\nother\n"));
    CHECK(skill::targets(home, {}, "msga-slack")[0].state == skill::State::Edited);
    // A plain copy of the shipped file (the old manual install) is.
    std::string plain = skill::document("msga-slack");
    const auto  at    = plain.find("# msga-skill ");
    plain.erase(at, plain.find('\n', at) + 1 - at);
    REQUIRE(file::writeAtomic(found[0].file, plain));
    CHECK(skill::targets(home, {}, "msga-slack")[0].state == skill::State::Outdated);
    done = skill::remove(skill::targets(home, {}, "msga-slack"), false);
    CHECK(done[0].result == skill::Result::Removed);
    CHECK(done[1].result == skill::Result::Removed);
    CHECK(skill::remove(skill::targets(home, {}, "msga-slack"), false)[0].result ==
          skill::Result::Absent);

    // CLAUDE_CONFIG_DIR moves Claude Code's directory; ~/.agents alone counts.
    const auto other = base::test::makeTempDir("skill-claude-");
    const auto bare  = base::test::makeTempDir("skill-bare-");
    file::makeDirs(file::join(bare, ".agents"));
    found = skill::targets(bare, other, "msga-slack");
    REQUIRE(found.size() == 2);
    CHECK_STR(found[0].file, file::join(other, "skills/msga-slack/SKILL.md"));
    CHECK_STR(found[1].agents, "~/.agents");
#ifndef _WIN32
    // A skill directory that is a link is not written through.
    const auto outside = base::test::makeTempDir("skill-outside-");
    file::makeDirs(file::join(other, "skills"));
    REQUIRE(::symlink(outside.c_str(), file::join(other, "skills/msga-slack").c_str()) == 0);
    done = skill::install(found, "msga-slack", true);
    CHECK(done[0].result == skill::Result::Failed);
    CHECK(!file::exists(file::join(outside, "SKILL.md")));
    CHECK(done[1].result == skill::Result::Installed);
#endif
    for (const auto &dir : {home, other, bare})
        base::test::removeTree(dir);
}

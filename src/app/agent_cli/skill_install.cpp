#include "app/agent_cli/skill_install.h"

#include "base/crypto.h"
#include "base/file.h"
#include "base/process.h"
#include "base/str.h"

#include <cstdio>

namespace agent_cli::skill {
extern const unsigned char kSkillMd[];
extern const unsigned      kSkillMd_size;

namespace {

// A YAML comment in the front matter: no agent shows it to its model. No
// colon, so a line-by-line "key: value" reader skips it too.
constexpr std::string_view kMarker = "# msga-skill ";
constexpr std::string_view kName   = "skills/msga-slack/SKILL.md";

std::string_view pristine() {
    return {reinterpret_cast<const char *>(kSkillMd), kSkillMd_size};
}

std::string hashOf(std::string_view text) {
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", (unsigned long long)crypto::fnv1a(text));
    return hex;
}

// The text without its marker line, and that line's hash ("" when absent).
std::string unmarked(std::string_view text, std::string *hash) {
    const auto at = text.find(kMarker);
    if (at == std::string_view::npos || (at && text[at - 1] != '\n'))
        return std::string(text);
    const auto end = text.find('\n', at);
    if (end == std::string_view::npos)
        return std::string(text);
    *hash = std::string(text.substr(at + kMarker.size(), end - at - kMarker.size()));
    return std::string(text.substr(0, at)) + std::string(text.substr(end + 1));
}

State stateOf(const std::string &path, std::string_view wanted) {
    std::string text;
    if (!file::exists(path))
        return State::Missing;
    if (!file::readRange(path, 0, 256 * 1024, &text))
        return State::Edited;
    if (text == wanted)
        return State::Current;
    std::string hash;
    const auto  body = unmarked(text, &hash);
    // Ours when the marker's hash still matches, or a plain copy of the file
    // this build carries (docs/SLACK_AGENT_CLI.md used to say `cp`).
    return hash == hashOf(body) || text == pristine() ? State::Outdated : State::Edited;
}

std::string quoted(const std::string &path) {
    if (path.find_first_of(" '\"\\$`") == std::string::npos)
        return path;
#ifdef _WIN32
    return "\"" + path + "\"";
#else
    std::string out = "'";
    for (char c : path)
        out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
#endif
}

} // namespace

std::string invocation(const std::string &executable) {
    const auto self   = file::realPath(executable);
    const auto onPath = base::findExecutable("msga-slack");
    if (!self.empty() && !onPath.empty() && file::realPath(onPath) == self)
        return "msga-slack";
    // The link the build and install put beside the executable, if it is there.
    const auto dir  = std::string(file::dirName(executable));
    const auto link = file::join(dir, "msga-slack");
    if (!self.empty() && file::realPath(link) == self)
        return quoted(link);
    return quoted(executable) + " slack";
}

std::string document(std::string_view invocation) {
    std::string text(pristine());
    if (invocation != "msga-slack") {
        // After the front matter: where to find the program on this computer.
        const auto end  = text.find("\n---\n", 3);
        const auto note = "\n`msga-slack` is not on `PATH` here. Run it as `" +
                          std::string(invocation) + "` with the same arguments.\n";
        if (end != std::string::npos)
            text.insert(end + 5, note);
    }
    const auto front = text.find("\n---\n", 3);
    if (!text.starts_with("---\n") || front == std::string::npos)
        return text;
    const auto hash = hashOf(text);
    text.insert(front + 1, std::string(kMarker) + hash + "\n");
    return text;
}

std::vector<Target> targets(
    const std::string &home, const std::string &claudeConfigDir, std::string_view invocation
) {
    std::vector<Target> out;
    if (home.empty())
        return out;
    const auto wanted = document(invocation);
    const auto add    = [&](std::string agents, const std::string &root) {
        Target t{std::move(agents), file::join(root, kName)};
        t.state = stateOf(t.file, wanted);
        out.push_back(std::move(t));
    };
    const auto claude = claudeConfigDir.empty() ? file::join(home, ".claude") : claudeConfigDir;
    if (file::isDir(claude))
        add("Claude Code", claude);
    static constexpr struct {
        const char *dir, *name;
    } shared[] = {
        {".codex", "Codex"},
        {".omp", "OMP"},
        {".pi", "pi"},
        {".gemini", "Gemini CLI"},
        {".config/opencode", "opencode"},
        {".cursor", "Cursor"},
    };
    std::string agents;
    for (const auto &agent : shared)
        if (file::isDir(file::join(home, agent.dir)))
            agents += (agents.empty() ? "" : ", ") + std::string(agent.name);
    const auto common = file::join(home, ".agents");
    if (!agents.empty() || file::isDir(common))
        add(agents.empty() ? "~/.agents" : agents, common);
    return out;
}

std::vector<Outcome>
install(const std::vector<Target> &targets, std::string_view invocation, bool replaceEdited) {
    std::vector<Outcome> out;
    const auto           text = document(invocation);
    for (const auto &target : targets) {
        const auto state = stateOf(target.file, text); // now, not when it was listed
        Result     result;
        if (state == State::Current)
            result = Result::Unchanged;
        else if (state == State::Edited && !replaceEdited)
            result = Result::SkippedEdited;
        else {
            // Through a link the user made, a write could land anywhere.
            const auto dir  = std::string(file::dirName(target.file));
            const bool safe = file::makeDirs(dir) && file::isRealDir(dir);
            result = safe && file::writeAtomic(target.file, text, 0644)
                         ? (state == State::Missing ? Result::Installed : Result::Updated)
                         : Result::Failed;
        }
        out.push_back({target, result});
        out.back().target.state = stateOf(target.file, text);
    }
    return out;
}

std::vector<Outcome> remove(const std::vector<Target> &targets, bool removeEdited) {
    std::vector<Outcome> out;
    for (const auto &target : targets) {
        const auto state = stateOf(target.file, {});
        Result     result;
        if (state == State::Missing)
            result = Result::Absent;
        else if (state == State::Edited && !removeEdited)
            result = Result::SkippedEdited;
        else {
            // The file, then its directory when nothing else is in it.
            result = file::remove(target.file) ? Result::Removed : Result::Failed;
            file::remove(file::dirName(target.file));
        }
        out.push_back({target, result});
        out.back().target.state = result == Result::Removed ? State::Missing : state;
    }
    return out;
}

} // namespace agent_cli::skill

// Installs the msga-slack agent skill (docs/skills/msga-slack/SKILL.md, compiled
// in) where the coding agents on this computer look for skills.
//
//   Claude Code            <CLAUDE_CONFIG_DIR or ~/.claude>/skills/msga-slack/SKILL.md
//   Codex, OMP, pi, Gemini CLI, opencode, Cursor
//                          ~/.agents/skills/msga-slack/SKILL.md (the location
//                          they share; each also has one of its own, which
//                          would list the skill twice)
//
// A location is used when its agent's settings directory exists. Nothing
// outside those two skill directories is written. A copy carries a marker
// line with the hash of its text: one the user edited, or wrote, is left
// alone unless asked otherwise.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace agent_cli::skill {

enum class State : uint8_t {
    Missing,   // no file
    Current,   // ours, as this build writes it
    Outdated,  // ours, from another version or install path
    Edited,    // not ours, or changed since we wrote it
};
enum class Result : uint8_t { Installed, Updated, Unchanged, Removed, Absent, SkippedEdited, Failed };

struct Target {
    std::string agents; // "Claude Code", "Codex, OMP"
    std::string file;   // …/skills/msga-slack/SKILL.md
    State       state = State::Missing;
};
struct Outcome {
    Target target;
    Result result;
};

// How an agent should run the command line: "msga-slack" when that name on
// PATH is this executable, else the absolute command.
std::string invocation(const std::string &executable);
// The file's text for that invocation, marker included.
std::string document(std::string_view invocation);

// The locations of the agents found under `home` (configDir: Claude Code's
// CLAUDE_CONFIG_DIR, or empty), with the state of each.
std::vector<Target> targets(const std::string &home, const std::string &claudeConfigDir, std::string_view invocation);
std::vector<Outcome> install(const std::vector<Target> &targets, std::string_view invocation, bool replaceEdited);
std::vector<Outcome> remove(const std::vector<Target> &targets, bool removeEdited);

} // namespace agent_cli::skill

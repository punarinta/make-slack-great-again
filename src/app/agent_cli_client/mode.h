// How one msga executable decides between the desktop app and the Slack
// command line. Decided from the invocation alone, before anything starts:
// a running desktop never turns a plain launch into a command.
//
//   msga-slack ARGS…      the executable under that name (a link or a copy;
//                         also msga-slack.exe): the command line
//   msga slack ARGS…      the same, for a bundle or a Windows install
//   msga --gui …          always the desktop, whatever the name
//   anything else         the desktop: no arguments, Finder's -psn_…, msga://
//                         and Slack links, the desktop's own -- flags
#pragma once

#include <string_view>

namespace cli {

inline constexpr std::string_view kProgram    = "msga-slack";
inline constexpr std::string_view kSubcommand = "slack";
inline constexpr std::string_view kDesktopArg = "--gui";

// The index of the first command-line argument, or 0 to run the desktop.
inline int commandLineStart(int argc, const char *const *argv) {
    if (argc < 1 || !argv[0])
        return 0;
    if (argc > 1 && argv[1] == kDesktopArg)
        return 0;
    std::string_view name = argv[0];
    name.remove_prefix(name.find_last_of("/\\") + 1); // npos + 1 == 0
    if (name.size() > 4) {
        const auto ext = name.substr(name.size() - 4);
        if (ext == ".exe" || ext == ".EXE")
            name.remove_suffix(4);
    }
    if (name == kProgram)
        return 1;
    return argc > 1 && argv[1] == kSubcommand ? 2 : 0;
}

// Runs the command line; the process exit code.
int runCommandLine(int argc, char **argv, int first);

} // namespace cli

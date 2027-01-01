#include "app/agent_cli_client/client.h"

#include "base/winstr.h"

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <fcntl.h>
#include <io.h>

namespace cli {
namespace {

bool usable(DWORD id) {
    const HANDLE handle = GetStdHandle(id);
    return handle && handle != INVALID_HANDLE_VALUE && GetFileType(handle) != FILE_TYPE_UNKNOWN;
}

} // namespace

Args startCommandLine(int, char **, int first) {
    // msga.exe is a GUI-subsystem program: it has standard streams only when
    // the caller passed them (pipes and files, which is how agents and
    // shells capture output). Started bare from a console it has none, so
    // it borrows the console of its parent.
    const bool in = usable(STD_INPUT_HANDLE), out = usable(STD_OUTPUT_HANDLE),
               err = usable(STD_ERROR_HANDLE);
    if (!(in && out && err) && AttachConsole(ATTACH_PARENT_PROCESS)) {
        if (!in)
            std::freopen("CONIN$", "rb", stdin);
        if (!out)
            std::freopen("CONOUT$", "wb", stdout);
        if (!err)
            std::freopen("CONOUT$", "wb", stderr);
    }
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    Args args;
    int  count = 0;
    if (auto wide = CommandLineToArgvW(GetCommandLineW(), &count)) {
        for (int i = first; i < count; ++i)
            args.push_back(base::narrow(wide[i]));
        LocalFree(wide);
    }
    return args;
}

} // namespace cli

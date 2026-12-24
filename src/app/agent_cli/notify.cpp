#include "app/agent_cli/notify.h"

#ifdef _WIN32
#include "base/winstr.h"
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

bool agent_cli::privatePath(const std::string &path, bool directory) {
#ifdef _WIN32
    // The profile's own permissions keep other accounts out.
    const DWORD attrs = GetFileAttributesW(base::widePath(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_REPARSE_POINT) &&
           bool(attrs & FILE_ATTRIBUTE_DIRECTORY) == directory;
#else
    struct stat s{};
    return ::lstat(path.c_str(), &s) == 0 && s.st_uid == ::geteuid() && !(s.st_mode & 0077) &&
           (directory ? S_ISDIR(s.st_mode) : S_ISREG(s.st_mode));
#endif
}

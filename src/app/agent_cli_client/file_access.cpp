#include "app/agent_cli_client/file_access.h"

#include <fcntl.h>
#include <sys/stat.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include "base/winstr.h"
#else
#include <unistd.h>
#endif

namespace cli {

#ifdef _WIN32
Fd openPrivateFile(const std::string &path) {
    const auto handle = CreateFileW(
        base::widePath(path).c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr
    );
    if (handle == INVALID_HANDLE_VALUE)
        return Fd();
    const auto fd = _open_osfhandle(intptr_t(handle), _O_RDONLY | _O_BINARY | _O_NOINHERIT);
    if (fd < 0) {
        CloseHandle(handle);
        return Fd();
    }
    Fd opened(fd);
    if (!privateFd(opened.get(), false))
        return Fd();
    return opened;
}

bool privateDirectory(const std::string &path) {
    const auto attrs = GetFileAttributesW(base::widePath(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES &&
           (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ==
               FILE_ATTRIBUTE_DIRECTORY;
}

Fd openNewFile(const std::string &path) {
    return Fd(_wopen(
        base::widePath(path).c_str(),
        _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY | _O_NOINHERIT,
        _S_IREAD | _S_IWRITE
    ));
}

bool publishNewFile(const std::string &staging, const std::string &output, bool &exists) {
    if (MoveFileW(base::widePath(staging).c_str(), base::widePath(output).c_str()))
        return true;
    const auto error = GetLastError();
    exists           = error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS;
    return false;
}
#else
Fd openPrivateFile(const std::string &path) {
    Fd fd(open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!privateFd(fd.get(), false))
        return Fd();
    return fd;
}

bool privateDirectory(const std::string &path) {
    const Fd fd(open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    return privateFd(fd.get(), true);
}
#endif

std::optional<std::string> privateSnapshot(int fd, size_t limit) {
#ifdef _WIN32
    const auto length = _filelengthi64(fd);
#else
    struct stat info{};
    const auto  length = fstat(fd, &info) == 0 ? info.st_size : -1;
#endif
    if (length < 0 || uint64_t(length) > limit)
        return {};
    std::string out(size_t(length), '\0');
    if (!readExact(fd, out.data(), out.size(), Clock::now() + std::chrono::seconds(1)))
        return {};
    char extra;
#ifdef _WIN32
    if (::_read(fd, &extra, 1) != 0)
        return {};
#else
    if (::read(fd, &extra, 1) != 0)
        return {};
#endif
    return out;
}

} // namespace cli

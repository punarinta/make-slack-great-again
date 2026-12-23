// old_settings.h on Windows: the store's registry tree,
// HKEY_CURRENT_USER\Software\msga\msga. A key's '/' separates subkeys,
// its last part is the value name, and a '\' in a key part is stored as '/'
// (as earlier versions escaped it); "Default" and "." name the key's default
// value.
#include "base/old_settings.h"

#include "base/process.h"
#include "base/winstr.h"

#include <windows.h>

namespace oldsettings {

namespace {

using base::wide;

const wchar_t *root() {
    return base::testProcess() ? L"Software\\msga-tests\\msga" : L"Software\\msga\\msga";
}

// Store key → (its registry key's path, the value's name).
void split(std::string_view key, std::wstring *path, std::wstring *name) {
    std::string k(key);
    for (char &c : k)
        c = c == '/' ? '\\' : c == '\\' ? '/' : c;
    const size_t slash = k.rfind('\\');
    *path              = root();
    if (slash != std::string::npos)
        *path += L"\\" + wide(k.substr(0, slash));
    std::string n = slash == std::string::npos ? k : k.substr(slash + 1);
    if (n == "Default" || n == ".")
        n.clear();
    *name = wide(n);
}

} // namespace

// The native store (old_settings.cpp picks it, or the tests' INI file).
namespace native {

bool get(std::string_view key, std::string *value) {
    std::wstring path, name;
    split(key, &path, &name);
    HKEY h = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_READ, &h) != ERROR_SUCCESS)
        return false;
    DWORD type = 0, size = 0;
    bool  found = false;
    if (RegQueryValueExW(h, name.c_str(), nullptr, &type, nullptr, &size) == ERROR_SUCCESS) {
        std::string data(size + 4, '\0');
        DWORD       got = DWORD(data.size());
        if (RegQueryValueExW(
                h, name.c_str(), nullptr, &type, reinterpret_cast<BYTE *>(data.data()), &got
            ) == ERROR_SUCCESS)
            found = decodeRegistry(type, std::string_view(data.data(), got), value);
    }
    RegCloseKey(h);
    return found;
}

bool write(std::string_view key, std::string_view value) {
    std::wstring path, name;
    split(key, &path, &name);
    HKEY h = nullptr;
    if (RegCreateKeyExW(
            HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &h, nullptr
        ) != ERROR_SUCCESS)
        return false;
    // A string value as stored: REG_SZ, NUL-terminated UTF-16.
    const std::wstring w  = wide(encodeString(value));
    const bool         ok = RegSetValueExW(
                                h,
                                name.c_str(),
                                0,
                                REG_SZ,
                                reinterpret_cast<const BYTE *>(w.c_str()),
                                DWORD((w.size() + 1) * sizeof(wchar_t))
                            ) == ERROR_SUCCESS;
    RegCloseKey(h);
    return ok;
}

bool remove(std::string_view key) {
    std::wstring path, name;
    split(key, &path, &name);
    HKEY h = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_SET_VALUE, &h) != ERROR_SUCCESS)
        return true; // nothing there
    const LONG r = RegDeleteValueW(h, name.c_str());
    RegCloseKey(h);
    return r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND;
}

} // namespace native

} // namespace oldsettings

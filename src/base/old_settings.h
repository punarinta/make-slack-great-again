// The settings store of earlier msga versions (organization "msga",
// application "msga"), read and written in its own encodings, so an earlier
// version and this one share one store:
//
//   Linux     $XDG_CONFIG_HOME/msga/msga.conf, an INI file
//   macOS     CFPreferences domain "com.msga.msga" (~/Library/Preferences/
//             com.msga.msga.plist); a key's '/' is '.' there
//   Windows   HKEY_CURRENT_USER\Software\msga\msga, one subkey per '/'
//
// It holds the credentials (secret.h) on Linux and Windows, exactly as earlier
// versions kept them: they had no keychain there, and a rolled-back install
// must still find refreshed tokens. On macOS it is the fallback for a keychain
// that refuses. Everything else earlier versions kept in it is left alone.
// Keys are slash paths ("workspace/slack:T0/auth"), values UTF-8 strings.
//
// A test process (base::testProcess(), which the test harness marks) uses
// the INI file on every OS, under the XDG_CONFIG_HOME the harness points at
// a temporary directory: no test reaches CFPreferences or the registry. A
// demo run (base::isolatedStorage()) does the same under its own throwaway
// XDG_CONFIG_HOME. Only the native backends' own tests do
// (detail::nativeInTests), in the domain "com.msga-tests.msga" / key
// "Software\msga-tests\msga", and remove what they wrote.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace oldsettings {

// One key's value, into `value` (may be null: is it there?). False when absent.
bool get(std::string_view key, std::string *value = nullptr);
// Sets a string value, or removes the key. False when the store could not be
// written.
bool write(std::string_view key, std::string_view value);
bool remove(std::string_view key);

// ── The store's encodings (pure; the platform code above and the tests use
// them) ──
// A stored string to its value: "@ByteArray(…)", "@@…"; false for
// "@Invalid()", no value.
bool        decodeString(std::string s, std::string *value);
// A string value as stored ("@…" gets another '@').
std::string encodeString(std::string_view s);
// One key of an INI file, as earlier versions read it.
bool        iniValue(std::string_view text, std::string_view key, std::string *value);
// `text` with `key` set to the string `value` (or removed when null). Every
// other line stays as it was.
std::string setIniValue(std::string_view text, std::string_view key, const std::string *value);
// A registry value's string (REG_SZ, or REG_BINARY = UTF-16LE bytes) as
// earlier versions read it; false for the other types.
bool        decodeRegistry(uint32_t type, std::string_view bytes, std::string *value);
// "$XDG_CONFIG_HOME/msga/msga.conf" (Linux's store, and every OS's in tests;
// "" without a home).
std::string iniPath();

namespace detail {
// Tests only, macOS and Windows: true sends get/write/remove to the
// native store (its test domain) instead of the tests' INI file.
extern bool nativeInTests;
} // namespace detail

} // namespace oldsettings

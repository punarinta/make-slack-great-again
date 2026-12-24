// old_settings.h on macOS: the store's CFPreferences domain, "com.msga.msga"
// (the organization "msga" becomes "com.msga", then the application name).
// Keys rotate '/' → '.', '.' → U+00B7, U+00B7 → '/'; a string is a CFString.
// Read through CFPreferences, never the .plist file, which cfprefsd may not
// have flushed.
#include "base/old_settings.h"

#include "base/cfstr.h"
#include "base/process.h"
#include "base/utf8.h"

#include <CoreFoundation/CoreFoundation.h>

namespace oldsettings {

namespace {

CFStringRef domain() {
    return base::testProcess() ? CFSTR("com.msga-tests.msga") : CFSTR("com.msga.msga");
}

// The key as CFPreferences has it (rotateSlashesDotsAndMiddots); the caller
// releases it.
CFStringRef nativeKey(std::string_view key) {
    std::string out;
    for (size_t i = 0; i < key.size();) {
        const uint32_t cp = utf8::decode(key, i);
        utf8::append(out, cp == '/' ? '.' : cp == '.' ? 0xB7 : cp == 0xB7 ? '/' : cp);
    }
    return base::cfString(out);
}

bool setValue(std::string_view key, CFPropertyListRef value) {
    CFStringRef k = nativeKey(key);
    CFPreferencesSetValue(k, value, domain(), kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFRelease(k);
    return CFPreferencesSynchronize(domain(), kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
}

} // namespace

// The native store (old_settings.cpp picks it, or the tests' INI file).
namespace native {

bool get(std::string_view key, std::string *value) {
    CFStringRef       k = nativeKey(key);
    CFPropertyListRef v =
        CFPreferencesCopyValue(k, domain(), kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFRelease(k);
    if (!v)
        return false;
    // Any other type is no credential.
    const bool found = CFGetTypeID(v) == CFStringGetTypeID() &&
                       decodeString(base::fromCFString(static_cast<CFStringRef>(v)), value);
    CFRelease(v);
    return found;
}

bool write(std::string_view key, std::string_view value) {
    CFStringRef v  = base::cfString(encodeString(value));
    const bool  ok = v && setValue(key, v);
    if (v)
        CFRelease(v);
    return ok;
}

bool remove(std::string_view key) {
    return setValue(key, nullptr);
}

} // namespace native

} // namespace oldsettings

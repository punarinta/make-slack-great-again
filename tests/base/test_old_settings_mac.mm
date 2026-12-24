// old_settings_mac.mm against values laid out as earlier versions wrote them
// into CFPreferences ('/' → '.', CF types), in the tests' own domain
// (a test process's: com.msga-tests.msga), removed again afterwards.
#include "base/old_settings.h"
#include "base/process.h"
#include "support/test.h"

#include <CoreFoundation/CoreFoundation.h>

namespace {

const CFStringRef kDomain = CFSTR("com.msga-tests.msga");

void put(CFStringRef key, CFPropertyListRef v) {
    CFPreferencesSetValue(key, v, kDomain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
}

// oldsettings on the native store for one case (tests otherwise get the INI
// file), and the test domain emptied again however the case ends.
struct NativeStore {
    NativeStore() { oldsettings::detail::nativeInTests = true; }
    ~NativeStore() {
        oldsettings::detail::nativeInTests = false;
        CFArrayRef keys =
            CFPreferencesCopyKeyList(kDomain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        if (keys) {
            CFPreferencesSetMultiple(
                nullptr, keys, kDomain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost
            );
            CFRelease(keys);
        }
        CFPreferencesSynchronize(kDomain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    }
};

} // namespace

TEST("old settings (macOS): the CFPreferences layout") {
    REQUIRE(base::testProcess());
    NativeStore native;
    // A string, a "@"-escaped one, and a number (no credential).
    put(CFSTR("workspace.slack:T1.auth"), CFSTR("{\"xoxp\":\"a\"}"));
    put(CFSTR("gif.giphy.apiKey"), CFSTR("@@g"));
    int         n   = 7;
    CFNumberRef num = CFNumberCreate(nullptr, kCFNumberIntType, &n);
    put(CFSTR("emoji.skinTone"), num);
    CFRelease(num);
    // A '.' inside a store key is a middle dot in the CF key.
    put(CFSTR("llm.providers.custom·x.model"), CFSTR("m"));
    CFPreferencesSynchronize(kDomain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);

    std::string s;
    CHECK(oldsettings::get("workspace/slack:T1/auth", &s));
    CHECK_STR(s, "{\"xoxp\":\"a\"}");
    CHECK(oldsettings::get("gif/giphy/apiKey", &s));
    CHECK_STR(s, "@g");
    CHECK(oldsettings::get("llm/providers/custom.x/model", &s));
    CHECK_STR(s, "m");
    CHECK_FALSE(oldsettings::get("emoji/skinTone"));
    // Writes land where earlier versions read them.
    REQUIRE(oldsettings::write("llm/anthropic/apiKey", "@k"));
    CFPropertyListRef v = CFPreferencesCopyValue(
        CFSTR("llm.anthropic.apiKey"), kDomain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost
    );
    CHECK(
        (v && CFStringCompare(static_cast<CFStringRef>(v), CFSTR("@@k"), 0) == kCFCompareEqualTo)
    );
    if (v)
        CFRelease(v);
    CHECK(oldsettings::get("llm/anthropic/apiKey", &s));
    CHECK_STR(s, "@k");
    REQUIRE(oldsettings::remove("llm/anthropic/apiKey"));
    CHECK_FALSE(oldsettings::get("llm/anthropic/apiKey"));
}

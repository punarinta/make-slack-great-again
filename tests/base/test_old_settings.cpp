// old_settings.h: the INI and registry encodings against a real settings
// file of an earlier version (old_settings_fixture.h), and the Linux store in the test's temporary
// XDG_CONFIG_HOME.
#include "base/file.h"
#include "base/old_settings.h"
#include "base/process.h"
#include "support/test.h"
#include "support/old_settings_fixture.h"

#include <string>

namespace {

std::string at(std::string_view ini, std::string_view key) {
    std::string v;
    return oldsettings::iniValue(ini, key, &v) ? v : std::string("<none>");
}

std::string stored(std::string_view key) {
    std::string v;
    return oldsettings::get(key, &v) ? v : std::string("<none>");
}

std::string registry(uint32_t type, std::string_view bytes) {
    std::string v;
    return oldsettings::decodeRegistry(type, bytes, &v) ? v : std::string("<none>");
}

// UTF-16LE bytes, as RegQueryValueExW returns them.
std::string utf16(std::u16string_view s, bool nul) {
    std::string out;
    for (char16_t c : s) {
        out.push_back(char(c & 0xFF));
        out.push_back(char(c >> 8));
    }
    if (nul)
        out.append(2, '\0');
    return out;
}

} // namespace

TEST("old settings: the INI file as earlier versions read it") {
    const std::string_view m = oldsettings_fixture::kIni;
    // [General] keys have no section prefix.
    CHECK_STR(at(m, "active"), "slack:T0123");
    // A list is no credential.
    CHECK_STR(at(m, "workspaces"), "");
    // %3A in a key, quotes and \" escapes in a value.
    CHECK_STR(
        at(m, "workspace/slack:T0123/auth"),
        R"({"xoxp":"xoxc-1-2","refreshToken":"","expiresAt":"0","cookie":"xoxd-a%2Fb=c;d"})"
    );
    CHECK_STR(at(m, "workspace/slack:T0123/displayName"), "Acme, Inc.");
    CHECK_STR(
        at(m, "workspace/slack:T0456/displayName"),
        "\xC3\x9Cn\xC3\xAF"
        "c\xC3\xB6"
        "d\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC"
    );
    CHECK_STR(at(m, "credentials/slackClientSecret"), "sec\"ret\\x");
    CHECK_STR(at(m, "gif/giphy/apiKey"), "@giphy"); // "@@" undone
    CHECK_STR(at(m, "spaces/lead"), " padded ");
    CHECK_STR(
        at(m, "multi/line"),
        "a\nb\tc\x01"
        "d"
    ); // \x1 then an escaped digit
    // A key that is also a group: claudeCode/lastDir and claudeCode/lastDir/<role>.
    CHECK_STR(at(m, "claudeCode/lastDir"), "/home/u/src");
    CHECK_STR(at(m, "claudeCode/lastDir/architect"), "/home/u/src/a b");
    CHECK_STR(at(m, "claudeCode/recentDirs/2/path"), "/home/u/x,y");
    // @ByteArray with \x and \0 escapes: saved window geometry bytes.
    const std::string g = at(m, "window/geometry");
    REQUIRE(g.size() == 66);
    CHECK((uint8_t(g[0]) == 0x01 && uint8_t(g[1]) == 0xd9 && uint8_t(g[3]) == 0xcb));
    CHECK(uint8_t(g[48]) == 0x0a); // "\n" inside a byte array
    CHECK(uint8_t(g[65]) == 0x97);
    CHECK_STR(at(m, "nope"), "<none>");
    CHECK_STR(at(m, "lastDir"), "<none>"); // a key is looked up in its own section
    // Twice the same key: the last one, as earlier versions read it.
    CHECK_STR(at("[a]\nk=1\n[b]\nk=2\n[a]\nk=3\n", "a/k"), "3");
}

TEST("old settings: one key rewritten, everything else kept, still readable") {
    const std::string text = oldsettings_fixture::kIni;
    // Replace in place.
    const std::string v1   = R"({"xoxp":"xoxc-NEW","cookie":"a;b, c"})";
    std::string       t    = oldsettings::setIniValue(text, "workspace/slack:T0123/auth", &v1);
    CHECK(
        t.find(R"(slack%3AT0123\auth="{\"xoxp\":\"xoxc-NEW\",\"cookie\":\"a;b, c\"}")") !=
        std::string::npos
    );
    CHECK_STR(at(t, "workspace/slack:T0123/auth"), v1);
    CHECK_STR(
        at(t, "workspace/slack:T0456/displayName"), at(text, "workspace/slack:T0456/displayName")
    );
    // A new key in an existing section, one in a new section, one in [General].
    const std::string v2 = "@at", v3 = "line\nbreak", v4 = "g";
    t = oldsettings::setIniValue(t, "llm/openai/apiKey", &v2);
    t = oldsettings::setIniValue(t, "brand new/key", &v3);
    t = oldsettings::setIniValue(t, "toplevel", &v4);
    CHECK_STR(at(t, "llm/openai/apiKey"), "@at");
    CHECK(t.find("openai\\apiKey=@@at") != std::string::npos);
    CHECK_STR(at(t, "brand new/key"), "line\nbreak");
    CHECK(t.find("[brand%20new]\nkey=line\\nbreak") != std::string::npos);
    CHECK_STR(at(t, "toplevel"), "g");
    CHECK_STR(at(t, "active"), "slack:T0123");
    // Removal takes the line and nothing else.
    t = oldsettings::setIniValue(t, "workspace/slack:T0123/auth", nullptr);
    CHECK_STR(at(t, "workspace/slack:T0123/auth"), "<none>");
    CHECK_STR(at(t, "workspace/slack:T0123/displayName"), "Acme, Inc.");
    // An empty file gets a section.
    CHECK_STR(oldsettings::setIniValue("", "a/b", &v4), "[a]\nb=g\n");
    CHECK_STR(oldsettings::setIniValue("", "x", &v4), "[General]\nx=g\n");
}

TEST("old settings: registry values as earlier versions read them") {
    // REG_SZ, a string.
    CHECK_STR(registry(1, utf16(u"xoxc-é", true)), "xoxc-\xC3\xA9");
    CHECK_STR(registry(1, utf16(u"@@x", true)), "@x");
    // REG_BINARY: a @ByteArray string with NULs, as UTF-16.
    CHECK(
        registry(3, utf16(std::u16string(u"@ByteArray(\x01\0\xd9)", 15), false)) ==
        std::string("\x01\0\xd9", 3)
    );
    // REG_DWORD, REG_MULTI_SZ: no credential.
    CHECK_STR(registry(4, std::string("\x2a\0\0\0", 4)), "<none>");
    CHECK_STR(registry(7, utf16(std::u16string(u"a\0bc\0\0", 6), false)), "<none>");
}

TEST("old settings: string escapes") {
    std::string v = "kept";
    CHECK_FALSE(oldsettings::decodeString("@Invalid()", &v));
    CHECK_STR(v, "kept");
    CHECK_STR(oldsettings::encodeString("@a"), "@@a");
}

#if !defined(_WIN32) && !defined(__APPLE__)
TEST("old settings: the Linux store is msga.conf under XDG_CONFIG_HOME") {
    const std::string path = oldsettings::iniPath();
    CHECK_STR(
        path,
        file::join(
            base::env("XDG_CONFIG_HOME").empty() ? file::join(base::env("HOME"), ".config")
                                                 : base::env("XDG_CONFIG_HOME"),
            "msga/msga.conf"
        )
    );
    file::remove(path);
    REQUIRE(oldsettings::write("workspace/slack:T1/auth", "{\"xoxp\":\"a\"}"));
    CHECK((file::size(path) > 0));
    CHECK_FALSE(file::exists(path + ".lock")); // released
    CHECK_STR(stored("workspace/slack:T1/auth"), "{\"xoxp\":\"a\"}");
    REQUIRE(oldsettings::write("workspace/slack:T1/displayName", "One"));
    REQUIRE(oldsettings::remove("workspace/slack:T1/auth"));
    CHECK_FALSE(oldsettings::get("workspace/slack:T1/auth"));
    CHECK_STR(stored("workspace/slack:T1/displayName"), "One");
    file::remove(path);
}

// A change of the same size, by us or another process, within one timestamp
// tick, is seen.
TEST("old settings: get() sees every change to the file") {
    const std::string path = oldsettings::iniPath();
    file::remove(path);
    CHECK_FALSE(oldsettings::get("a/k"));
    REQUIRE(oldsettings::write("a/k", "one"));
    CHECK_STR(stored("a/k"), "one");
    REQUIRE(oldsettings::write("a/k", "two"));
    CHECK_STR(stored("a/k"), "two");
    std::string text;
    REQUIRE(file::readAll(path, &text));
    const size_t at = text.find("two");
    REQUIRE(at != std::string::npos);
    text.replace(at, 3, "six"); // another process's edit
    REQUIRE(file::overwrite(path, text));
    CHECK_STR(stored("a/k"), "six");
    file::remove(path);
    CHECK_FALSE(oldsettings::get("a/k"));
}
#endif

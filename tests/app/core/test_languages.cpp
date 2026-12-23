// The downloadable languages (app/i18n/languages.h): the tree's own tables
// (src/app/i18n/<code>.bin), which one a setting asks for, the table file
// checks, and the download against the local fake server (never GitHub).
#include "support/fake_slack_server.h"
#include "app/i18n/languages.h"
#include "base/file.h"
#include "base/i18n.h"
#include "base/time.h"
#include "net/net.h"
#include "support/test.h"

#include <string>
#include <vector>

namespace {

std::string treeTable(const char *code) {
    std::string bytes;
    file::readAll(std::string(MSGA_SOURCE_DIR "/src/app/i18n/") + code + ".bin", &bytes);
    return bytes;
}

// A folder holding the tree's tables for `codes`, registered as the one
// tables are read from.
std::string registerTables(const std::vector<const char *> &codes) {
    const std::string dir = base::test::makeTempDir("msga_i18n_");
    for (const char *c : codes)
        file::writeAtomic(dir + "/" + c + ".bin", treeTable(c));
    app_i18n::registerLanguages(dir);
    return dir;
}

} // namespace

TEST("languages: every known one has a table in the tree") {
    REQUIRE(!app_i18n::known().empty());
    for (const app_i18n::Known &k : app_i18n::known()) {
        CHECK(*k.name != '\0');
        CHECK_FALSE(app_i18n::unpack(treeTable(k.code), k.forms).empty());
    }
    CHECK(app_i18n::findKnown("ja") != nullptr);
    CHECK(app_i18n::findKnown("pl") != nullptr);
    CHECK(app_i18n::findKnown("en") == nullptr); // built in, never downloaded
}

TEST("languages: the one a setting asks for") {
    using app_i18n::wanted;
    CHECK_STR(wanted("ja", {}), "ja");
    CHECK_STR(wanted("en", {"ja-JP"}), "");
    CHECK_STR(wanted("xx", {}), "");
    CHECK_STR(wanted("system", {"pl-PL"}), "pl");
    CHECK_STR(wanted("system", {"de-DE", "ja_JP.UTF-8"}), "ja");
    CHECK_STR(wanted("system", {"en-US", "ja"}), ""); // English comes first
    CHECK_STR(wanted("system", {"de"}), "");
    CHECK_STR(wanted("system", {}), "");
}

TEST("languages: the Japanese table translates") {
    const std::string dir = registerTables({"ja"});
    REQUIRE(i18n::setLanguage("ja"));
    CHECK_STR(i18n::currentCode(), "ja");
    CHECK_STR(i18n::tr("Today"), "今日");
    CHECK_STR(i18n::tr("Not a UI string"), "Not a UI string");
    // Japanese dates (the date language, set apart from the table: a
    // language change shows in dates at once): year-month-day with counters,
    // the day period first.
    base::setDateLanguage("ja");
    const int64_t t   = base::fromLocal(2026, 3, 15, 14, 34);
    const int64_t now = base::fromLocal(2026, 9, 30, 12, 0);
    CHECK_STR(base::formatDate(t, now), "3月15日");
    CHECK_STR(base::formatDate(base::fromLocal(2020, 3, 15, 12, 0), now), "2020年3月15日");
    base::setUse24h(false);
    CHECK_STR(base::formatTime(t), "午後2:34");
    CHECK_STR(base::formatDateTime(t), "3月15日 午後2:34");
    i18n::setPreferredLanguage({"ja_JP.UTF-8"});
    CHECK_STR(i18n::currentCode(), "ja");
    i18n::setLanguage("en");
    CHECK_STR(i18n::tr("Today"), "Today");
    base::setDateLanguage("en");
    // Polish has no table in this folder: not selectable, English stays.
    CHECK_FALSE(i18n::setLanguage("pl"));
    CHECK_STR(i18n::currentCode(), "en");
    base::test::removeTree(dir);
}

TEST("languages: the Polish table and its three plural forms") {
    const std::string dir = registerTables({"pl"});
    REQUIRE(i18n::setLanguage("pl"));
    CHECK_STR(i18n::tr("Today"), "Dzisiaj");
    CHECK_STR(i18n::trn("%n minute ago", "%n minutes ago", 1), "1 minutę temu");
    CHECK_STR(i18n::trn("%n minute ago", "%n minutes ago", 3), "3 minuty temu");
    CHECK_STR(i18n::trn("%n minute ago", "%n minutes ago", 5), "5 minut temu");
    CHECK_STR(i18n::trn("%n minute ago", "%n minutes ago", 12), "12 minut temu");
    CHECK_STR(i18n::trn("%n minute ago", "%n minutes ago", 22), "22 minuty temu");
    i18n::setLanguage("en");
    base::test::removeTree(dir);
}

TEST("languages: a file that is no table is refused") {
    CHECK(
        app_i18n::inflate(reinterpret_cast<const unsigned char *>("\x01\x02\x03"), 3, 10).empty()
    );
    const std::string ja = treeTable("ja");
    REQUIRE(ja.size() > 12);
    CHECK_FALSE(app_i18n::unpack(ja, 1).empty());
    CHECK(app_i18n::unpack(ja, 3).empty()); // another plural rule's table
    std::string bad = ja;
    bad[0]          = 'X'; // not "MSGT"
    CHECK(app_i18n::unpack(bad, 1).empty());
    bad    = ja;
    bad[4] = 2; // a later format
    CHECK(app_i18n::unpack(bad, 1).empty());
    bad     = ja;
    bad[11] = 0x7f; // claims ~2 GB unpacked
    CHECK(app_i18n::unpack(bad, 1).empty());
    CHECK(app_i18n::unpack(ja.substr(0, ja.size() / 2), 1).empty()); // cut short
    CHECK(app_i18n::unpack(ja.substr(0, 11), 1).empty());
    CHECK(app_i18n::unpack(std::string(4 << 20, 'M'), 1).empty()); // far too big

    // A broken file in the folder: the language is not selected.
    const std::string dir = base::test::makeTempDir("msga_i18n_");
    file::writeAtomic(dir + "/ja.bin", ja.substr(0, ja.size() / 2));
    app_i18n::registerLanguages(dir);
    CHECK_FALSE(i18n::setLanguage("ja"));
    CHECK_STR(i18n::currentCode(), "en");
    base::test::removeTree(dir);
}

TEST("languages: a table is downloaded once per version") {
    const std::string &srv = fakeslack::server();
    if (srv.empty())
        return; // no python3
    net::Client                               client(fakeslack::app());
    const std::string                         dir = base::test::makeTempDir("msga_i18n_");
    std::vector<std::pair<std::string, bool>> done;
    auto run = [&](app_i18n::Downloader &d, const std::string &code) {
        const size_t before = done.size();
        d.onDone            = [&](const std::string &c, bool ok) { done.emplace_back(c, ok); };
        d.ensure(code);
        return fakeslack::pumpUntil([&] { return done.size() > before; });
    };
    std::string have;

    {
        app_i18n::Downloader d(fakeslack::app(), client, dir, 7);
        d.setBaseUrl(srv + "/i18n/");
        REQUIRE(run(d, "pl"));
        CHECK(done.back() == std::make_pair(std::string("pl"), true));
        CHECK((file::readAll(dir + "/pl.bin", &have) && have == treeTable("pl")));
        CHECK((file::readAll(dir + "/pl.version", &have) && have == "7"));
        // Already this version's: said at once, nothing fetched.
        d.ensure("pl");
        CHECK(done.size() == 2);
        CHECK(done.back() == std::make_pair(std::string("pl"), true));
        d.ensure("");   // English
        d.ensure("xx"); // unknown
        fakeslack::pumpFor(200);
        CHECK(done.size() == 2);
    }
    {
        // The next start of the same version: its version file says so, so
        // no download (this address would fail one).
        app_i18n::Downloader d(fakeslack::app(), client, dir, 7);
        d.setBaseUrl(srv + "/nothing/");
        REQUIRE(run(d, "pl"));
        CHECK(done.back().second);
    }
    {
        // A new version downloads it again; an answer that is no table
        // leaves the old one in place.
        app_i18n::Downloader d(fakeslack::app(), client, dir, 8);
        d.setBaseUrl(srv + "/files-pri/"); // .../pl.bin: bytes 0..255, no table
        REQUIRE(run(d, "pl"));
        CHECK_FALSE(done.back().second);
        CHECK((file::readAll(dir + "/pl.bin", &have) && have == treeTable("pl")));
        CHECK((file::readAll(dir + "/pl.version", &have) && have == "7"));
        // …and so does a 404; a failed one is tried again on the next ensure.
        d.setBaseUrl(srv + "/nothing/");
        REQUIRE(run(d, "pl"));
        CHECK_FALSE(done.back().second);
        d.setBaseUrl(srv + "/i18n/");
        REQUIRE(run(d, "pl"));
        CHECK(done.back().second);
        CHECK((file::readAll(dir + "/pl.version", &have) && have == "8"));
    }
    app_i18n::registerLanguages(dir);
    REQUIRE(i18n::setLanguage("pl"));
    CHECK_STR(i18n::tr("Yesterday"), "Wczoraj");
    i18n::setLanguage("en");
    base::test::removeTree(dir);
}

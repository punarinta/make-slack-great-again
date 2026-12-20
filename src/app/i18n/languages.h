// msga's languages. English is built into base/i18n; every other language is
// a table file downloaded from the public repository's release branch
// (src/app/i18n/<code>.bin, made from <code>.po by tools/i18n.py) into
// <dataDir>/i18n, and read from there when it becomes the active language.
// The languages a release knows, with their plural rules, are compiled in
// (languages_generated.cpp).
//
// A table is keyed by the hashes of the English strings, so one made for
// another version still works: what it lacks shows in English. Each table is
// downloaded again once per version of msga (<code>.version holds the
// version it was downloaded by), in the background; a language becomes
// active at the next start.
//
// Table file: "MSGT", u8 format (1), u8 plural form count, u16 0, u32 the
// table's size, then the table (base/i18n.h's format) as raw deflate.
#pragma once

#include "prim/fn.h"

#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace net {
class Client;
}
namespace plat {
class App;
}

namespace app_i18n {

struct Known {
    const char *code;  // "ja", "pt_BR"
    const char *name;  // in the language itself, as Settings lists it
    int         forms; // plural forms (its table's)
};
// The languages this release has tables for (generated; English not listed).
std::span<const Known> known();
const Known           *findKnown(std::string_view code);

// Registers every known language with i18n, its table read from
// `dir`/<code>.bin when it is selected ("": none can be).
void        registerLanguages(std::string dir);
// The known language that `setting` ("system", "en", "ja", …) stands for, with
// `preferred` the OS's languages, most preferred first; "" for English.
std::string wanted(std::string_view setting, const std::vector<std::string> &preferred);

// Unpacks a table: raw deflate of exactly `size` bytes; empty on failure.
std::string inflate(const unsigned char *data, size_t len, size_t size);
// A table file's table, when it is one with `formCount` plural forms; else "".
std::string unpack(std::string_view file, int formCount);
// `code`'s table from the registered folder (languages_generated.cpp's loaders).
std::string loadTable(const char *code, int formCount);
void        registerKnown(); // generated: i18n::registerLanguage for each known one

// Downloads the tables. UI thread only; callbacks run on it.
class Downloader {
public:
    // `dir` as registerLanguages'; `version` the running msga's.
    Downloader(plat::App &app, net::Client &client, std::string dir, int version);
    ~Downloader();
    Downloader(const Downloader &)            = delete;
    Downloader &operator=(const Downloader &) = delete;

    // Where <code>.bin is fetched from (tests point it at their server).
    void setBaseUrl(std::string url) { _base = std::move(url); }
    // Makes sure `code`'s table is there and was downloaded by this version:
    // fetches it in the background when not. "" and unknown codes: nothing;
    // one already being fetched: its answer is still to come.
    void ensure(const std::string &code);
    // The outcome of ensure(): whether `code`'s table is now this version's
    // (at once when this Downloader already knows it is).
    prim::Fn<void(const std::string &code, bool ok)> onDone;

private:
    void fetch(const std::string &code, int formCount);
    void finish(const std::string &code, bool ok);

    plat::App               &_app;
    net::Client             &_client;
    std::string              _dir;
    std::string              _base;
    int                      _version;
    std::vector<std::string> _busy;    // being checked or downloaded
    std::vector<std::string> _current; // this version's, on disk
    std::shared_ptr<char>    _alive = std::make_shared<char>();
};

} // namespace app_i18n

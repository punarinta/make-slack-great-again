#include "app/i18n/languages.h"

#include "app/model/jobs.h"
#include "base/file.h"
#include "base/i18n.h"
#include "base/log.h"
#include "base/str.h"
#include "net/net.h"
#include "prim/bytes.h"
#include "stb/stb_config.h"
#include "stb/stb_image.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

using i18n::arg;
using i18n::tr;

namespace app_i18n {

namespace {

constexpr const char *kBaseUrl =
    "https://raw.githubusercontent.com/punarinta/make-slack-great-again/release/src/app/i18n/";
constexpr size_t kHeadSize = 12;
// Far above any real table (a few tens of KiB packed, ~70 KiB unpacked).
constexpr size_t kMaxFile  = size_t(1) << 20;
constexpr size_t kMaxTable = size_t(4) << 20;

std::string &tableDir() {
    static std::string dir;
    return dir;
}

std::string tablePath(std::string_view dir, std::string_view code, const char *ext) {
    return file::join(dir, str::concat({code, ext}));
}

bool contains(const std::vector<std::string> &v, const std::string &s) {
    return std::find(v.begin(), v.end(), s) != v.end();
}

} // namespace

const Known *findKnown(std::string_view code) {
    for (const Known &k : known())
        if (code == k.code)
            return &k;
    return nullptr;
}

void registerLanguages(std::string dir) {
    tableDir() = std::move(dir);
    registerKnown();
}

std::string wanted(std::string_view setting, const std::vector<std::string> &preferred) {
    if (setting != "system")
        return findKnown(setting) ? std::string(setting) : std::string();
    // As i18n::setPreferredLanguage picks: the first one msga has, English
    // included.
    for (const std::string &tag : preferred) {
        const std::string code = i18n::primaryCode(tag);
        if (code == "en")
            return {};
        if (findKnown(code))
            return code;
    }
    return {};
}

std::string inflate(const unsigned char *data, size_t len, size_t size) {
    // The PNG decoder's inflate: already in the binary.
    int   got = 0;
    char *raw = stbi_zlib_decode_malloc_guesssize_headerflag(
        reinterpret_cast<const char *>(data), int(len), int(size), &got, 0
    );
    std::string out;
    if (raw && size_t(got) == size)
        out.assign(raw, size);
    std::free(raw);
    return out;
}

std::string unpack(std::string_view f, int formCount) {
    if (f.size() < kHeadSize || f.size() > kMaxFile || std::memcmp(f.data(), "MSGT", 4) != 0 ||
        f[4] != 1 || int(uint8_t(f[5])) != formCount)
        return {};
    const uint32_t size = prim::le32(f.data() + 8);
    if (size == 0 || size > kMaxTable)
        return {};
    return inflate(
        reinterpret_cast<const unsigned char *>(f.data() + kHeadSize), f.size() - kHeadSize, size
    );
}

std::string loadTable(const char *code, int formCount) {
    if (tableDir().empty())
        return {};
    std::string f;
    if (!file::readRange(tablePath(tableDir(), code, ".bin"), 0, kMaxFile + 1, &f))
        return {};
    return unpack(f, formCount);
}

// ── Downloader ──────────────────────────────────────────────────────────────

Downloader::Downloader(plat::App &app, net::Client &client, std::string dir, int version)
    : _app(app), _client(client), _dir(std::move(dir)), _base(kBaseUrl), _version(version) {}

Downloader::~Downloader() = default;

void Downloader::ensure(const std::string &code) {
    const Known *k = findKnown(code);
    if (!k || _dir.empty() || contains(_busy, code))
        return;
    if (contains(_current, code)) {
        if (onDone)
            onDone(code, true);
        return;
    }
    _busy.push_back(code);
    // Its table and version file on a worker: no disk on the UI thread. A
    // table that does not unpack is downloaded again, whatever its version.
    auto                stamp = std::make_shared<std::string>();
    std::weak_ptr<char> alive = _alive;
    model::runInBackground(
        _app,
        [stamp,
         forms = k->forms,
         bin   = tablePath(_dir, code, ".bin"),
         path  = tablePath(_dir, code, ".version")] {
            std::string f;
            if (file::readRange(bin, 0, kMaxFile + 1, &f) && !unpack(f, forms).empty())
                file::readRange(path, 0, 32, stamp.get());
        },
        [this, alive, stamp, code, forms = k->forms] {
            if (alive.expired())
                return;
            if (str::trim(*stamp) == str::number(int64_t(_version)))
                finish(code, true);
            else
                fetch(code, forms);
        }
    );
}

void Downloader::fetch(const std::string &code, int formCount) {
    const int    job = model::jobs().begin(arg(tr("Downloading %1"), findKnown(code)->name));
    net::Request req;
    req.url                   = str::concat({_base, code, ".bin"});
    std::weak_ptr<char> alive = _alive;
    _client.send(std::move(req), [this, alive, code, formCount, job](net::Response r) {
        model::jobs().end(job);
        if (alive.expired())
            return;
        if (!r.ok() || r.body.size() > kMaxFile) {
            LOG_WARN("i18n", "%s: %s (HTTP %d)", code.c_str(), r.error.c_str(), r.status);
            return finish(code, false);
        }
        // Checked, then written, on a worker: the table to disk for good,
        // then its version file (lost: the table is just fetched again).
        auto ok = std::make_shared<bool>(false);
        model::runInBackground(
            _app,
            [ok,
             formCount,
             body  = std::move(r.body),
             bin   = tablePath(_dir, code, ".bin"),
             stamp = tablePath(_dir, code, ".version"),
             v     = str::number(int64_t(_version))] {
                *ok = !unpack(body, formCount).empty() && file::writeAtomic(bin, body) &&
                      file::writeAtomic(stamp, v, 0644, false);
            },
            [this, alive, ok, code] {
                if (alive.expired())
                    return;
                if (!*ok)
                    LOG_WARN("i18n", "%s: not a table, or not written", code.c_str());
                finish(code, *ok);
            }
        );
    });
}

void Downloader::finish(const std::string &code, bool ok) {
    std::erase(_busy, code);
    if (ok)
        _current.push_back(code);
    if (onDone)
        onDone(code, ok);
}

} // namespace app_i18n

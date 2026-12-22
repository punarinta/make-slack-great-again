#include "app/screens/messages/pdf_pages.h"

#include "app/model/jobs.h"
#include "app/screens/common/downloads.h"
#include "app/screens/common/remote_images.h"
#include "base/crypto.h"
#include "base/file.h"
#include "base/host.h"
#include "base/i18n.h"
#include "base/process.h"
#include "base/str.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace screens {

namespace {

constexpr int64_t kMaxFile = 200 << 20; // a bigger one is left to a real PDF viewer
constexpr int     kMaxSide = 4096;      // px

using Stop = std::atomic<bool>;

#ifdef MSGA_FREEDESKTOP
constexpr int    kTimeoutMs = 20'000;
constexpr size_t kMaxMemory = size_t(1) << 30;

// Not from a Flatpak sandbox: the program would run outside it.
bool canDrawPdf() {
    return !base::host::sandboxed() && !base::findExecutable("pdftoppm").empty() &&
           !base::findExecutable("pdfinfo").empty();
}

// What it printed; "" when it failed, or was stopped.
std::string poppler(
    const char *tool, const std::vector<std::string> &args, size_t maxOutput, const Stop &stop
) {
    base::RunOptions o;
    for (const std::string &kv : base::mergedEnv({})) // ours holds more than it needs to know
        if (!str::startsWith(kv, "HOME="))            // fontconfig's cache
            o.env.push_back(kv.substr(0, kv.find('=') + 1));
    o.env.push_back("LC_ALL=C");
    o.mergeStderr     = false;
    o.timeoutMs       = kTimeoutMs;
    o.stop            = &stop;
    o.maxOutput       = maxOutput;
    o.maxMemory       = kMaxMemory;
    base::RunResult r = base::run(base::findExecutable(tool), args, o);
    return r.code == 0 ? std::move(r.output) : std::string();
}

// 0: unreadable (damaged, or it asks for a password).
int pdfPageCount(const std::string &file, const Stop &stop) {
    const std::string out = poppler("pdfinfo", {file}, 64 << 10, stop);
    const size_t      at  = out.rfind("\nPages:");
    return at == std::string::npos ? 0 : std::max(0, std::atoi(out.c_str() + at + 7));
}

// The page with its longer side `side` px, whatever size it says it has;
// empty when it couldn't be drawn.
gfx::Bitmap drawPdfPage(const std::string &file, int page, int side, const Stop &stop) {
    const std::string n   = str::number(page);
    const size_t      max = size_t(side + 1) * size_t(side + 1) * 3 + 64;
    const std::string out = poppler(
        "pdftoppm",
        {"-q", "-cropbox", "-f", n, "-l", n, "-scale-to", str::number(side), file},
        max,
        stop
    );
    int w = 0, h = 0, head = 0; // a binary PPM: the header, one white space, RGB
    if (std::sscanf(out.c_str(), "P6 %d %d 255%n", &w, &h, &head) != 2 || w <= 0 || h <= 0 ||
        w > side + 1 || h > side + 1 || out.size() != size_t(head) + 1 + size_t(w) * size_t(h) * 3)
        return {};
    gfx::Bitmap    b(w, h);
    const uint8_t *s = reinterpret_cast<const uint8_t *>(out.data()) + head + 1;
    for (uint32_t *d = b.pixels(), *end = d + size_t(w) * size_t(h); d < end; ++d, s += 3)
        *d = 0xff000000U | uint32_t(s[0]) << 16 | uint32_t(s[1]) << 8 | s[2];
    return b;
}
#else
bool canDrawPdf() {
    return false;
}
int pdfPageCount(const std::string &, const Stop &) {
    return 0;
}
gfx::Bitmap drawPdfPage(const std::string &, int, int, const Stop &) {
    return {};
}
#endif

} // namespace

struct PdfPages::Job {
    Stop stop{false};
    int  count = 0;
    Page page;
};

PdfPages::PdfPages(Context &ctx, const model::File &f, prim::Fn<void()> changed)
    : _app(ctx.app.platform()), _changed(std::move(changed)), _w(float(std::max(1, f.width))),
      _h(float(std::max(1, f.height))) {}

PdfPages::~PdfPages() {
    stop();
}

std::unique_ptr<PdfPages>
PdfPages::open(Context &ctx, const model::File &f, prim::Fn<void()> changed) {
    const std::string &source = f.source();
    const bool         remote = RemoteImages::isRemote(source);
    // The path starts with a '/': it can't pass for an option.
    if (!f.isPdf() || !f.external.empty() || f.size > kMaxFile ||
        !(remote || str::startsWith(source, "/")) || !canDrawPdf())
        return nullptr;
    const std::string path = remote ? openedFilePath(ctx, f, "pdf") : source;
    if (path.empty())
        return nullptr;
    std::unique_ptr<PdfPages> p(new PdfPages(ctx, f, std::move(changed)));
    if (!remote || file::size(path) > 0) {
        p->_file = path;
        return p;
    }
    // Under a name of its own until it is whole: a viewer closed and opened
    // again downloads beside the first one.
    const std::string temp = str::concat({path, ".", crypto::randomHex(4)});
    const int         job  = model::jobs().begin(i18n::arg(i18n::tr("Downloading %1"), f.name));
    fetchFile(
        p->_app,
        ctx.backend,
        source,
        temp,
        [&ctx, p = p.get(), alive = std::weak_ptr<char>(p->_alive), path, temp, job](
            bool ok, const std::string &
        ) {
            model::jobs().end(job);
            ok = ok && std::rename(temp.c_str(), path.c_str()) == 0;
            if (!ok || alive.expired())
                return;
            if (ctx.remote)
                ctx.remote->noteWritten(path);
            p->_file = path;
            p->drawNext();
        }
    );
    return p;
}

const PdfPages::Page *PdfPages::find(int number) const {
    for (const Page &p : _pages)
        if (p.number == number)
            return &p;
    return nullptr;
}

const gfx::Bitmap *PdfPages::shown() const {
    const Page *p = find(_page);
    return p && !p->bitmap.empty() ? &p->bitmap : nullptr;
}

bool PdfPages::failed() const {
    const Page *p = find(_page);
    return p && p->bitmap.empty();
}

// The longer side of a page (one not drawn yet: shaped as the last) in the box.
int PdfPages::sideFor(const Page *p) const {
    const float w = p ? float(p->bitmap.width()) : _w, h = p ? float(p->bitmap.height()) : _h;
    const float fit = std::min(_boxW / w, _boxH / h);
    return int(std::clamp(std::max(w, h) * fit, 1.f, float(kMaxSide)));
}

void PdfPages::stop() {
    if (_job)
        _job->stop = true; // its result is dropped
    _job.reset();
}

bool PdfPages::go(int by) {
    const int to = _page + by;
    if (to < 1 || to > _count)
        return false;
    _page = to;
    std::erase_if(_pages, [to](const Page &p) { return std::abs(p.number - to) > 1; });
    if (_job && _job->page.number != to && (!find(to) || std::abs(_job->page.number - to) > 1))
        stop();
    drawNext();
    return true;
}

void PdfPages::setBox(float w, float h) {
    _boxW = w;
    _boxH = h;
    drawNext();
}

// The shown page, then the next, then the one before: one program at a time.
void PdfPages::drawNext() {
    if (_file.empty() || _job || _boxW <= 0 || _boxH <= 0)
        return;
    for (const int n : {_page, _page + 1, _page - 1}) {
        if (n < 1 || (n > _count && n != 1))
            continue;
        const Page *p = find(n);
        // Failed, or drawn for this box (less what rounding its shape makes).
        if (p && (p->bitmap.empty() || std::abs(sideFor(p) - p->side) <= 2))
            continue;
        _job              = std::make_shared<Job>();
        _job->count       = _count;
        _job->page.number = n;
        _job->page.side   = sideFor(p);
        model::runInBackground(
            _app,
            [job = _job, file = _file] {
                if (!job->count && !job->stop)
                    job->count = pdfPageCount(file, job->stop);
                if (job->count && !job->stop)
                    job->page.bitmap =
                        drawPdfPage(file, job->page.number, job->page.side, job->stop);
            },
            [this, job = _job] {
                if (job->stop) // and this may be gone
                    return;
                _job.reset();
                _count = job->count;
                if (!_count) {
                    _file.clear();
                    return;
                }
                if (const gfx::Bitmap &b = job->page.bitmap; !b.empty())
                    _w = float(b.width()), _h = float(b.height());
                std::erase_if(_pages, [&](const Page &p) { return p.number == job->page.number; });
                _pages.push_back(std::move(job->page));
                drawNext();
                _changed();
            }
        );
        return;
    }
}

} // namespace screens

// The file viewer on a PDF: its pages (pdf_pages.h) drawn by poppler where it
// is installed, and by a stand-in script everywhere, headless.
#include "app/fake/fake_backend.h"
#include "app/identity.h"
#include "app/model/jobs.h"
#include "app/screens/common/downloads.h"
#include "app/screens/common/remote_images.h"
#include "app/screens/messages/message_list.h"
#include "app/screens/messages/image_cache.h"
#include "app/screens/messages/pdf_pages.h"
#include "base/file.h"
#include "base/process.h"
#include "base/str.h"
#include "base/time.h"
#include "plat/testing.h"
#include "support/test.h"
#include "ui/controls.h"

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace screens;

namespace {

ui::App &app() {
    static std::unique_ptr<ui::App> a = [] {
        std::string err;
        return ui::App::create(&err);
    }();
    return *a;
}

bool until(const prim::Fn<bool()> &done, int ms = 10000) {
    for (const int64_t end = base::monotonicMs() + ms; !done(); app().pump(2))
        if (base::monotonicMs() > end)
            return false;
    return true;
}

// `n` pages of w×h points: page i is all red but for its lower i/n in blue,
// so a picture says which page it is.
std::string makePdf(int n, int w = 600, int h = 800) {
    std::vector<std::string> objects{"<</Type/Catalog/Pages 2 0 R>>", ""};
    std::string              kids;
    for (int i = 1; i <= n; ++i) {
        const std::string draw = str::concat(
            {"1 0 0 rg 0 0 ",
             str::number(w),
             " ",
             str::number(h),
             " re f 0 0 1 rg 0 0 ",
             str::number(w),
             " ",
             str::number(int64_t(h) * i / n),
             " re f"}
        );
        kids += str::number(int64_t(objects.size()) + 1) + " 0 R ";
        objects.push_back(
            str::concat(
                {"<</Type/Page/Parent 2 0 R/MediaBox[0 0 ",
                 str::number(w),
                 " ",
                 str::number(h),
                 "]/Contents ",
                 str::number(int64_t(objects.size()) + 2),
                 " 0 R>>"}
            )
        );
        objects.push_back(
            str::concat(
                {"<</Length ", str::number(int64_t(draw.size())), ">>stream\n", draw, "\nendstream"}
            )
        );
    }
    objects[1]      = str::concat({"<</Type/Pages/Kids[", kids, "]/Count ", str::number(n), ">>"});
    std::string out = "%PDF-1.4\n", xref;
    for (size_t i = 0; i < objects.size(); ++i) {
        char line[32];
        std::snprintf(line, sizeof line, "%010zu 00000 n \n", out.size());
        xref += line;
        out += str::concat({str::number(int64_t(i) + 1), " 0 obj\n", objects[i], "\nendobj\n"});
    }
    const std::string size = str::number(int64_t(objects.size()) + 1);
    return str::concat(
        {out,
         "xref\n0 ",
         size,
         "\n0000000000 65535 f \n",
         xref,
         "trailer<</Size ",
         size,
         "/Root 1 0 R>>\nstartxref\n",
         str::number(int64_t(out.size())),
         "\n%%EOF"}
    );
}

struct Backend : fake::FakeBackend {
    using fake::FakeBackend::FakeBackend;
    std::string body;
    int         asked = 0;
    bool        slow  = false; // the answer waits for land()

    prim::Fn<void()> land;
    void             downloadFile(const std::string &, std::string toPath, Done done) override {
        ++asked;
        land = [this, toPath, done] {
            const bool ok = file::writeAtomic(toPath, body);
            done(ok, ok ? "" : "http 404");
        };
        if (!slow)
            app().platform().post([this] { land(); });
    }
};

struct Env {
    model::Store                store;
    Backend                     backend{store, app().platform()};
    ImageCache                  images{app().platform()};
    Context                     ctx{app(), store, backend, images};
    std::unique_ptr<ui::Window> win;
    std::string                 dir  = base::test::makeTempDir("msga-pdf");
    std::string                 path = base::env("PATH");
    model::File                 f;

    Env() {
        plat::WindowDesc d;
        d.size   = {900, 700};
        win      = std::make_unique<ui::Window>(d);
        // A name that would be an option or a command if it were ever one.
        f.name   = "-r 9999 $(touch x).pdf";
        f.mime   = "application/pdf";
        f.path   = dir + "/a.pdf";
        f.thumb  = std::string(MSGA_TEST_ASSETS) + "/avatars/mira.png";
        f.width  = 256;
        f.height = 256;
    }
    ~Env() {
        win.reset();
        model::waitBackground();
        base::test::setEnv("PATH", path);
    }
    void write(const std::string &pdf) { REQUIRE(file::writeAtomic(f.path, pdf)); }
    // Only this pdftoppm (after `body`) and pdfinfo are on $PATH: 2×2 pages.
    void standIn(const std::string &body, int pages) {
        const auto tool = [&](const char *name, const std::string &text) {
            const std::string p = str::concat({dir, "/bin/", name});
            REQUIRE(file::writeAtomic(p, "#!/bin/sh\nPATH=/usr/bin:/bin\nd=" + dir + "\n" + text));
            REQUIRE(::chmod(p.c_str(), 0755) == 0);
        };
        tool("pdfinfo", "echo 'Title: x'; echo 'Pages:   " + str::number(pages) + "'\n");
        tool("pdftoppm", body + "\nprintf 'P6\\n2 2\\n255\\nabcabcabcabc'\n");
        base::test::setEnv("PATH", dir + "/bin");
    }
    ui::Popup *open() {
        ui::Popup *v = showFileViewer(ctx, *win, nullptr, 0, f);
        app().pump(2);
        return v;
    }
    void key(plat::Key k) {
        app().platform().testHooks()->injectKey(win->native(), k, true);
        app().platform().testHooks()->injectKey(win->native(), k, false);
        app().pump(2);
    }
    std::string read(const char *name) {
        std::string s;
        file::readAll(dir + "/" + name, &s);
        return s;
    }
};

// What the viewer's bar says after the file's name.
std::string pageText(ui::Popup *v) {
    return static_cast<ui::Label *>(v->child(0)->child(1))->text();
}

ui::View *findTip(ui::View *v, std::string_view tip) {
    if (v->tooltip() == tip)
        return v;
    for (size_t i = 0; i < v->childCount(); ++i)
        if (ui::View *f = findTip(v->child(i), tip))
            return f;
    return nullptr;
}

bool havePoppler() {
    return !base::findExecutable("pdftoppm").empty() && !base::findExecutable("pdfinfo").empty();
}

bool running(const std::string &pid) {
    return ::kill(pid_t(std::atoi(pid.c_str())), 0) == 0;
}

} // namespace

TEST("pdf: poppler's pages, their count, and the neighbours kept") {
    if (!havePoppler())
        return;
    Env e;
    e.write(makePdf(5));
    auto p = PdfPages::open(e.ctx, e.f, [] {});
    REQUIRE(p != nullptr);
    p->setBox(300, 400);
    // The share of the middle column that is blue, in fifths.
    const auto fifths = [&] {
        const gfx::Bitmap *b = p->shown();
        int                n = 0;
        for (int y = 0; b && y < b->height(); ++y)
            n += b->pixels()[size_t(y) * size_t(b->width()) + size_t(b->width() / 2)] == 0xff0000ff;
        return b ? (n * 5 + b->height() / 2) / b->height() : 0;
    };
    // Drawn again once its shape is known, if the guess was off.
    REQUIRE(until([&] { return p->shown() && p->shown()->height() == 400; }));
    CHECK(p->shown()->width() == 300);
    CHECK(p->count() == 5);
    CHECK(fifths() == 1);
    CHECK_FALSE(p->go(-1));
    for (int page = 2; page <= 5; ++page) {
        REQUIRE(p->go(1));
        REQUIRE(until([&] { return p->shown() != nullptr; }));
        CHECK(p->page() == page && fifths() == page);
        CHECK(p->held() <= 3);
    }
    CHECK_FALSE(p->go(1));
    REQUIRE(p->go(-2));
    REQUIRE(until([&] { return p->held() == 3; })); // 3, then 4 and 2 ahead of time
    CHECK(fifths() == 3);
    // A bigger box: the same page again, sharper.
    p->setBox(600, 800);
    REQUIRE(until([&] { return p->shown()->height() == 800; }));
}

TEST("pdf: a page of any size is drawn into the box") {
    if (!havePoppler())
        return;
    for (const auto &[w, h] : {std::pair{1000000, 1000000}, {1, 14400}, {14400, 1}}) {
        Env e;
        e.write(makePdf(2, w, h));
        auto p = PdfPages::open(e.ctx, e.f, [] {});
        REQUIRE(p != nullptr);
        p->setBox(300, 400);
        REQUIRE(until([&] { return p->shown() || p->failed(); }));
        REQUIRE(p->shown() != nullptr);
        CHECK(p->shown()->width() <= 301 && p->shown()->height() <= 401);
    }
}

TEST("pdf: a damaged, empty or cut file leaves the viewer as it was") {
    if (!havePoppler())
        return;
    const std::string whole = makePdf(3);
    for (const std::string &pdf :
         {std::string("%PDF-1.4\nnot really"), std::string(), makePdf(0), whole.substr(0, 200)}) {
        Env e;
        e.write(pdf);
        ui::Popup *v = e.open();
        model::waitBackground();
        app().pump(20);
        CHECK(e.win->topPopup() == v);
        CHECK(v->child(1)->visible()); // the service's picture of page 1
        CHECK(findTip(v, "Next") == nullptr);
    }
}

TEST("pdf: the viewer says which page it is on and goes through them by key and button") {
    Env e;
    e.standIn("echo \"$@\" >> $d/args; env > $d/env", 3);
    base::test::setEnv("MSGA_TEST_SECRET", "xoxc-1");
    e.write("%PDF");
    ui::Popup *v = e.open();
    REQUIRE(until([&] { return pageText(v) == "Page 1 of 3"; }));
    base::test::unsetEnv("MSGA_TEST_SECRET");
    CHECK_FALSE(v->child(1)->visible()); // the drawn page took over
    e.key(plat::Key::Right);
    CHECK(pageText(v) == "Page 2 of 3");
    ui::View *next = findTip(v, "Next");
    REQUIRE(next != nullptr);
    static_cast<ui::Clickable *>(next)->onClick();
    CHECK(pageText(v) == "Page 3 of 3");
    e.key(plat::Key::Right); // looping, as through a message's pictures
    CHECK(pageText(v) == "Page 1 of 3");
    e.key(plat::Key::Left);
    CHECK(pageText(v) == "Page 3 of 3");
    CHECK(e.win->topPopup() == v);
    model::waitBackground();
    // The path is its own argument, and nothing of ours is in its environment.
    CHECK(str::startsWith(e.read("args"), "-q -cropbox -f 1 -l 1 -scale-to "));
    CHECK(e.read("args").find(e.f.path) != std::string::npos);
    CHECK(e.read("env").find("HOME=") != std::string::npos);
    CHECK(e.read("env").find("xoxc-1") == std::string::npos);
    CHECK(e.read("env").find("XDG_") == std::string::npos);
}

TEST("pdf: a page that can't be drawn says so, the others still open") {
    Env e;
    e.standIn("[ $4 = 2 ] && exit 1", 3);
    e.write("%PDF");
    auto p = PdfPages::open(e.ctx, e.f, [] {});
    REQUIRE(p != nullptr);
    p->setBox(300, 400);
    REQUIRE(until([&] { return p->shown() != nullptr; }));
    REQUIRE(p->go(1));
    REQUIRE(until([&] { return p->failed(); }));
    REQUIRE(p->go(1));
    CHECK(until([&] { return p->shown() != nullptr; }));
}

TEST("pdf: without the program nothing is downloaded and the viewer is as before") {
    Env e;
    e.f.path = "https://files.pdf.test/a.pdf";
    base::test::setEnv("PATH", e.dir);
    ui::Popup *v = e.open();
    app().pump(20);
    CHECK(e.backend.asked == 0);
    CHECK(v->child(1)->visible());
    CHECK(findTip(v, "Next") == nullptr);
}

TEST("pdf: a remote file is downloaded when opened, once") {
    Env e;
    e.standIn("", 3);
    e.f.path       = "https://files.pdf.test/" + std::string(file::baseName(e.dir)) + ".pdf";
    e.backend.body = "%PDF";
    app().pump(5);
    CHECK(e.backend.asked == 0);
    for (int i = 0; i < 2; ++i) {
        ui::Popup *v = e.open();
        REQUIRE(until([&] { return pageText(v) == "Page 1 of 3"; }));
        v->close();
        app().pump(2);
    }
    CHECK(e.backend.asked == 1);
    CHECK(model::jobs().count() == 0);
}

TEST("pdf: a viewer opened again joins the download under way") {
    Env e;
    e.standIn("", 3);
    e.f.path       = "https://files.pdf.test/" + std::string(file::baseName(e.dir)) + ".pdf";
    e.backend.body = "%PDF";
    e.backend.slow = true;
    e.open()->close();
    app().pump(2);
    ui::Popup *v = e.open();
    CHECK(e.backend.asked == 1);
    CHECK(model::jobs().count() == 1);
    e.backend.land();
    CHECK(until([&] { return pageText(v) == "Page 1 of 3"; }));
    CHECK(model::jobs().count() == 0);
}

TEST("pdf: the cache's sweep leaves the file alone while it is viewed") {
    Env e;
    // Page 2 on: only while the file is there.
    e.standIn("for f; do :; done; [ $4 = 1 ] || [ -s \"$f\" ] || exit 1", 9);
    const std::string cache = identity::cacheDir(app().platform());
    const std::string files = file::join(cache, "files");
    RemoteImages      remote(app().platform(), nullptr, e.dir + "/images");
    remote.coverDirs({files}, {});
    remote.setLimitMb(50);
    e.ctx.remote   = &remote;
    e.f.path       = "https://files.pdf.test/" + std::string(file::baseName(e.dir)) + ".pdf";
    e.backend.body = "%PDF" + std::string(size_t(60) << 20, ' '); // over the limit by itself
    ui::Popup *v   = e.open();
    REQUIRE(until([&] { return pageText(v) == "Page 1 of 9"; }));
    app().pump(200); // where a sweep would take it
    for (int i = 0; i < 4; ++i)
        e.key(plat::Key::Right);
    CHECK(until([&] { return !v->child(1)->visible(); }, 3000));
    v->close(); // and now it goes
    const auto left = [&] {
        std::vector<file::DirEntry> all;
        file::listDir(files, &all);
        return std::count_if(all.begin(), all.end(), [](const auto &d) {
            return d.size > 50 << 20;
        });
    };
    CHECK(until([&] { return left() == 0; }, 3000));
    e.ctx.remote = nullptr;
}

TEST("pdf: a file in the cache counts as just used once it is opened") {
    Env e;
    e.standIn("", 3);
    e.f.path       = "https://files.pdf.test/" + std::string(file::baseName(e.dir)) + ".pdf";
    e.backend.body = "%PDF";
    ui::Popup *v   = e.open();
    REQUIRE(until([&] { return pageText(v) == "Page 1 of 3"; }));
    v->close();
    app().pump(2);
    const std::string path = openedFilePath(e.ctx, e.f, "pdf");
    const timespec    old[2]{{1000, 0}, {1000, 0}};
    REQUIRE(::utimensat(AT_FDCWD, path.c_str(), old, 0) == 0);
    e.open();
    struct stat st{};
    REQUIRE(::stat(path.c_str(), &st) == 0);
    CHECK(st.st_mtime > 1000);
}

TEST("pdf: closing the viewer, or moving on, kills the program") {
    Env e;
    // Page 1 at once; any other writes its pid and hangs.
    e.standIn("[ $4 = 1 ] || { echo $$ > $d/pid$4.tmp; mv $d/pid$4.tmp $d/pid$4; sleep 60; }", 9);
    e.write("%PDF");
    ui::Popup *v = e.open();
    REQUIRE(until([&] { return !e.read("pid2").empty(); }));
    CHECK(running(e.read("pid2")));
    e.key(plat::Key::Right);
    CHECK(running(e.read("pid2"))); // the page now waited for
    e.key(plat::Key::Right);
    CHECK(until([&] { return !running(e.read("pid2")); }, 2000));
    REQUIRE(until([&] { return !e.read("pid3").empty(); }));
    CHECK(running(e.read("pid3")));
    v->close();
    CHECK(until([&] { return !running(e.read("pid3")); }, 2000));
}

TEST("pdf: a page in the middle as rendered (MSGA_TEST_DUMP), MSGA_TEST_PDF timed") {
    const char *dir = std::getenv("MSGA_TEST_DUMP"), *pdf = std::getenv("MSGA_TEST_PDF");
    if (!dir || !pdf || !havePoppler())
        return;
    Env e;
    e.f.path = pdf;
    e.f.name = "Quarterly report.pdf";
    e.win->native().setSize({1200, 1000});
    app().pump(5);
    const auto rss = [] {
        const std::string s =
            base::run("/bin/cat", {"/proc/" + std::to_string(getpid()) + "/status"}, {}).output;
        return std::atoi(s.c_str() + s.find("VmRSS:") + 6);
    };
    const int  before = rss();
    int64_t    t      = base::monotonicMs();
    ui::Popup *v      = e.open();
    REQUIRE(until([&] { return pageText(v) == "Page 1 of 120"; }));
    std::printf("first page %d ms\n", int(base::monotonicMs() - t));
    for (int i = 2; i <= 60; ++i) {
        t = base::monotonicMs();
        e.key(plat::Key::Right);
        REQUIRE(until([&] { return !v->child(1)->visible(); }));
        if (i <= 4)
            std::printf("page %d without waiting for it: %d ms\n", i, int(base::monotonicMs() - t));
        if (i == 57)
            until([] { return false; }, 1500);
    }
    until([] { return false; }, 1500);
    std::printf("rss %d kB before, %d kB on page 60\n", before, rss());
    for (const bool dark : {false, true}) {
        app().setThemeMode(dark ? ui::ThemeMode::Dark : ui::ThemeMode::Light);
        app().pump(5);
        e.win->dumpFullRepaint(str::concat({dir, dark ? "/pdf_dark.ppm" : "/pdf_light.ppm"}));
    }
    app().setThemeMode(ui::ThemeMode::System);
}

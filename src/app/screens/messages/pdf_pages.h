// A PDF's pages for the file viewer (message_list.cpp), as pictures drawn one
// at a time by a program of the system: on Linux and the BSDs poppler's
// pdftoppm (and pdfinfo, for how many there are), found on $PATH. Elsewhere,
// and without it, open() is null and the viewer shows the service's picture of
// page 1 alone. A backend for another system replaces the three functions at
// the top of pdf_pages.cpp.
//
// The file comes from strangers, so it is never parsed in this process. The
// program gets a local path and next to no environment (no login, no URL),
// limits on time, memory and output, and is killed once its page is not
// wanted any more: the viewer moved on or closed.
#pragma once

#include "app/screens/messages/context_fwd.h"

#include <memory>
#include <string>
#include <vector>

namespace screens {

class PdfPages {
public:
    // Downloads `f` to the cache (a local file is read in place) and draws its
    // first page. `changed`: count() is known, or a page is there or failed.
    // Null when its pages can't be shown here.
    static std::unique_ptr<PdfPages>
    open(Context &ctx, const model::File &f, prim::Fn<void()> changed);
    ~PdfPages();

    int                count() const { return _count; } // 0: not known (yet), or unreadable
    int                page() const { return _page; }   // from 1
    // `by` pages on; false, and nothing changes, when there is no such page.
    bool               go(int by);
    // The physical pixels a page is fitted into; until then none is drawn.
    void               setBox(float w, float h);
    // The page, perhaps still at the size of an earlier box; null until drawn.
    const gfx::Bitmap *shown() const;
    bool               failed() const;                        // it couldn't be drawn
    size_t             held() const { return _pages.size(); } // tests

private:
    struct Page {
        int         number = 0;
        int         side   = 0; // the longer side asked for
        gfx::Bitmap bitmap;     // empty: it couldn't be drawn
    };
    struct Job;
    PdfPages(Context &ctx, const model::File &f, prim::Fn<void()> changed);
    const Page *find(int number) const;
    int         sideFor(const Page *p) const;
    void        stop();
    void        drawNext();

    Context              &_ctx;
    prim::Fn<void()>      _changed;
    std::string           _file;    // "": still downloading, or unreadable
    std::string           _written; // downloaded for this viewer; the cache hears of it at the end
    int                   _count = 0, _page = 1;
    float                 _boxW = 0, _boxH = 0;
    float                 _w, _h; // the last page's shape: a guess at the next one's
    std::vector<Page>     _pages; // the shown one and its neighbours
    std::shared_ptr<Job>  _job;   // the page being drawn
    std::shared_ptr<char> _alive = std::make_shared<char>();
};

} // namespace screens

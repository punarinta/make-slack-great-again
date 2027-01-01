// The phone interface's shell (MSGA_MOBILE builds only): one pane at a time.
// The channel list with the workspace rail beside it is the first screen; a
// conversation or a page takes the whole window, with a back arrow in its
// header. A thread covers the messages by itself (ThreadBody on a narrow
// window) and brings its own arrow.
#include "base/i18n.h"
#include "gfx/icons_generated.h"
#include "screens/shell/activity_page.h"
#include "screens/shell/header.h"
#include "screens/shell/message_search.h"
#include "screens/shell/nav_chrome.h"
#include "screens/shell/saved_page.h"
#include "screens/shell/scheduled_page.h"
#include "screens/shell/shell.h"
#include "screens/shell/teammate_page.h"
#include "screens/shell/threads_page.h"

using namespace ui;
using i18n::tr;
using model::kNoConv;

namespace shell {

namespace {
constexpr float kBackBox = 44; // a finger's target
} // namespace

void Shell::buildMobile() {
    _sidebar->style().width(kAuto).flex(1);
    // A back arrow first in every header row; the row's own left padding goes.
    const auto addBack = [this](View *row) {
        auto back = std::make_unique<GlyphButton>(
            gfx::Icon::ChevronLeft, kBackBox, 22, C::FormIconStrong, tr("Back")
        );
        back->onClick = [this] { mobileBack(); };
        back->style().noShrink();
        row->adopt(std::move(back), 0);
        row->style().pad.l = 0;
        row->style().gap   = 4;
    };
    addBack(_header);
    for (OverviewPage *p :
         {static_cast<OverviewPage *>(_activityPage),
          static_cast<OverviewPage *>(_threadsPage),
          static_cast<OverviewPage *>(_savedPage),
          static_cast<OverviewPage *>(_scheduledPage)})
        if (p)
            addBack(p->child(0));
    if (_teammatePage)
        addBack(_teammatePage->child(0));
    syncPanes();
}

void Shell::showPane(bool list) {
    if (_paneList == list)
        return;
    _paneList = list;
    if (list)
        _win.setFocus(nullptr); // nothing to type into: the keyboard goes
    syncPanes();
    updateReading(); // a conversation behind the list isn't being read
}

// The one place that says which panes show; called after whatever else
// changed their visibility.
void Shell::syncPanes() {
    const bool list = _signedIn && !_waiting && _paneList;
    _sidebar->setVisible(list);
    _listHandle->setVisible(false);
    _mainPane->setVisible(_signedIn && !list);
    _rail->setVisible(list || !_signedIn || _waiting);
}

// A thread has the pane to itself, under its own header; the conversation's
// comes back with the messages.
void Shell::syncThreadChrome() {
    const bool on = !threadOpen() && !detailsOpen() && _current != kNoConv;
    _header->setVisible(on);
    _tabs->setVisible(on);
    updateTopicLine();
    updateHuddleBanner();
}

bool Shell::mobileListShown() const {
    return _paneList;
}

bool Shell::mobileBack() {
    if (Popup *p = _win.topPopup()) {
        _win.closePopup(p);
        return true;
    }
    if (_paneList)
        return false; // the first screen: the system's own back
    if (_search->shown())
        _search->hideNow();
    else if (threadOpen())
        closeThread();
    else if (detailsOpen())
        closeDetails();
    else
        showPane(true);
    return true;
}

} // namespace shell

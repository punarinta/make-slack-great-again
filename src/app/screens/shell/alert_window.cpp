#include "screens/shell/alert_window.h"

#include "base/i18n.h"
#include "ui/controls.h"

using i18n::tr;

namespace shell {

void AlertWindow::show(
    const std::string         &text,
    const std::string         &action,
    prim::Fn<void()>           act,
    std::optional<plat::Point> at
) {
    plat::WindowDesc desc;
    desc.title         = "MSGA";
    desc.size          = kSize;
    desc.minSize       = {360, 130};
    desc.position      = at;
    ui::Window &w      = _win.open(desc);
    w.onCloseRequested = [this] { _win.closeSoon(); };
    auto *body         = w.root().add<ui::View>();
    body->style().column().padding(20).spacing(16);
    auto *label = body->add<ui::Label>(text, ui::Font::Body, ui::C::Text);
    label->setMaxLines(0);
    label->style().flex(1);
    auto *row = body->add<ui::View>();
    row->style().row().spacing(8).justifyContent(ui::Justify::End).noShrink();
    if (act) {
        auto *later    = row->add<ui::Button>(tr("Later"), ui::Button::Kind::Secondary);
        later->onClick = [this] { _win.closeSoon(); };
    }
    const bool hasAct = bool(act);
    auto      *ok     = row->add<ui::Button>(hasAct ? action : tr("OK"), ui::Button::Kind::Primary);
    ok->onClick       = [this, act = std::move(act)] {
        if (act)
            act();
        _win.closeSoon();
    };
    w.native().activate();
}

} // namespace shell

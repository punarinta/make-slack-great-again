#include "app/screens/messages/inquiry_dialog.h"

#include "app/model/jobs.h"
#include "base/i18n.h"
#include "base/process.h"
#include "base/str.h"
#include "ui/controls.h"

namespace screens {

using i18n::arg;
using i18n::tr;
using ui::Align;
using ui::Button;
using ui::C;
using V = ui::Button::Kind;

const char *inquiryQuestionText(InquiryQuestion question) {
    return question == InquiryQuestion::Why
               ? tr("Explain why we're seeing this, why it matters, and what you need from me.")
               : tr("I agree with the quoted proposal. Go ahead with it and tell me the result.");
}

void showInquiryDialog(ui::Window &w, std::string prompt, std::string handler) {
    auto  dialog = std::make_unique<ui::Dialog>(tr("Tell agent about..."), 640);
    auto *card   = dialog.get();
    auto *edit   = card->content()->add<ui::TextEdit>();
    edit->style().padding(10);
    edit->setFont(ui::Font::Field);
    edit->setBackground(C::FormBg, 6);
    edit->setBorder(C::FieldBorder);
    edit->setMinLines(9);
    edit->setMaxLines(15);
    edit->setText(std::move(prompt));
    const uint32_t end = uint32_t(edit->text().size());
    edit->setSelection(end, end);
    auto *notice = ui::styledLabel(
        card->content(),
        handler.empty() ? tr("Set Agentic Inquiry Handler in Settings → AI assistance.") : "",
        ui::pxFont(13, text::Weight::Regular, ui::color(C::FormTextMuted))
    );
    auto actions = std::make_unique<ui::View>();
    actions->style().row().spacing(8).items(Align::Center);
    auto addQuestion = [&](const char *label, InquiryQuestion question) {
        auto *button    = actions->add<Button>(label, V::Secondary, Button::Form::Normal);
        button->onClick = [edit, question] {
            const std::string_view text = edit->text();
            size_t                 from = text.size();
            for (const auto previous : {InquiryQuestion::Why, InquiryQuestion::Sure}) {
                const std::string_view preset = inquiryQuestionText(previous);
                if (text.ends_with(preset)) {
                    from -= preset.size();
                    break;
                }
            }
            const std::string_view before    = text.substr(0, from);
            const auto             separator = before.empty() || before.ends_with("\n\n") ? ""
                                               : before.ends_with('\n')                   ? "\n"
                                                                                          : "\n\n";
            edit->setSelection(uint32_t(from), uint32_t(text.size()));
            edit->insertText(str::concat({separator, inquiryQuestionText(question)}));
            edit->focus();
        };
    };
    addQuestion(tr("Why?"), InquiryQuestion::Why);
    addQuestion(tr("Sure"), InquiryQuestion::Sure);
    auto *copy = actions->add<Button>(tr("Copy"), V::Secondary, Button::Form::Normal);
    auto *send = ui::Dialog::makeButton(tr("Send"), V::Primary);
    card->addButtonRow(send, ui::Dialog::makeButton(tr("Cancel"), V::Secondary), actions.release());
    send->setEnabled(!handler.empty());
    copy->onClick = [edit, notice] {
        ui::app()->platform().setClipboardText(edit->text());
        notice->setText(tr("Copied"));
    };
    auto alive     = std::make_shared<bool>(true);
    card->onClosed = [alive] { *alive = false; };
    send->onClick  = [card,
                      edit,
                      notice,
                      send,
                      handler = std::move(handler),
                      alive   = std::weak_ptr<bool>(alive)] {
        std::string input(edit->text());
        if (str::trim(input).empty())
            return;
        send->setEnabled(false);
        notice->setText(tr("Sending…"));
        auto result = std::make_shared<base::RunResult>();
        model::runInBackground(
            ui::app()->platform(),
            [result, handler, input = std::move(input)]() mutable {
                base::RunOptions options;
                options.input       = std::move(input);
                options.timeoutMs   = 30000;
                options.mergeStderr = false;
                *result             = base::run("bash", {"-c", handler}, options);
            },
            [card, notice, send, result, alive] {
                if (auto open = alive.lock(); !open || !*open)
                    return;
                if (result->started && !result->timedOut && result->code == 0) {
                    card->accept();
                    return;
                }
                notice->setText(
                    result->timedOut
                        ? tr("The inquiry handler timed out.")
                        : (!result->started ? tr("Could not start Bash.")
                                            : arg(tr("The inquiry handler exited with code %1."),
                                                  std::to_string(result->code)))
                );
                send->setEnabled(true);
            }
        );
    };
    edit->onKey = [send](const ui::Event &e) {
        if ((e.key != plat::Key::Enter && e.key != plat::Key::KpEnter) ||
            (e.mods & ui::kModMask) != plat::primaryMod())
            return false;
        if (send->enabled())
            send->onClick();
        return true;
    };
    w.showPopup(std::move(dialog));
    edit->focus();
}

} // namespace screens

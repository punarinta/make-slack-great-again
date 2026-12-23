// The app language's table (app/i18n/languages.h): offered when the system
// language has one, downloaded when picked, then a restart to show it.
#include "screens/shell/shell.h"

#include "app/i18n/languages.h"
#include "base/i18n.h"
#include "ui/controls.h"

using namespace ui;
using i18n::arg;
using i18n::tr;

namespace shell {

namespace {

// The language shown now, as app_i18n::wanted() names it ("" = English).
std::string running() {
    const std::string code = i18n::currentCode();
    return code == "en" ? std::string() : code;
}

std::string nameOf(const std::string &code) {
    const app_i18n::Known *k = app_i18n::findKnown(code);
    return k ? k->name : "English";
}

} // namespace

void Shell::setTranslations(app_i18n::Downloader *d) {
    _translations = d;
    if (!d)
        return;
    d->onDone = [this](const std::string &code, bool ok) { languageReady(code, ok); };
    const std::string code =
        app_i18n::wanted(_settings.language, _ctx.app.platform().preferredLanguages());
    if (code.empty())
        return;
    _languageCode = code;
    if (code == running()) {
        // Shown already: only a new version's table, quietly.
        _languageThen = LanguageThen::Nothing;
        d->ensure(code);
        return;
    }
    if (_settings.language != "system") {
        // Picked by hand (e.g. built into the version before): fetched now,
        // then the restart is offered.
        _languageThen = LanguageThen::OfferRestart;
        d->ensure(code);
        return;
    }
    // The system's language: asked once (a "no" is kept per language).
    if (_settings.declinedLanguage == code)
        return;
    const std::string name = nameOf(code);
    auto              dlg  = Dialog::confirm(
        arg(tr("%1 is available"), name),
        arg(tr("Your system language is %1, and MSGA is available in it. Download it and "
               "restart MSGA in %1?"),
            name),
        tr("Download and restart"),
        Button::Kind::Primary,
        themed(C::FormText)
    );
    dlg->onAccepted = [this, code] {
        _languageCode = code;
        _languageThen = LanguageThen::Restart;
        _translations->ensure(code);
    };
    dlg->onRejected = [this, code] {
        _settings.declinedLanguage = code;
        saveSettingsAsync();
    };
    _win.showPopup(std::move(dlg));
}

void Shell::languageChanged() {
    if (!_translations)
        return;
    const std::string code =
        app_i18n::wanted(_settings.language, _ctx.app.platform().preferredLanguages());
    _languageCode = code;
    _languageThen = LanguageThen::Nothing;
    if (code == running())
        return; // back to the language shown: no restart
    if (code.empty())
        return offerLanguageRestart(code); // English: nothing to fetch
    _languageThen = LanguageThen::OfferRestart;
    _translations->ensure(code);
}

void Shell::languageReady(const std::string &code, bool ok) {
    if (code != _languageCode)
        return; // another language was picked since
    const LanguageThen then = _languageThen;
    _languageThen           = LanguageThen::Nothing;
    if (then == LanguageThen::Nothing)
        return;
    if (ok) {
        if (then == LanguageThen::Restart)
            restart();
        else
            offerLanguageRestart(code);
        return;
    }
    auto dlg = Dialog::confirm(
        tr("Download failed"),
        arg(tr("%1 could not be downloaded. Check the connection and try again."), nameOf(code)),
        tr("Try again"),
        Button::Kind::Primary,
        themed(C::FormText)
    );
    dlg->onAccepted = [this, code, then] {
        _languageCode = code;
        _languageThen = then;
        _translations->ensure(code);
    };
    (_settingsWin ? *_settingsWin : _win).showPopup(std::move(dlg));
}

void Shell::offerLanguageRestart(const std::string &code) {
    auto dlg = Dialog::confirm(
        tr("Restart MSGA?"),
        arg(tr("MSGA switches to %1 when it starts again."), nameOf(code)),
        tr("Restart now"),
        Button::Kind::Primary,
        themed(C::FormText)
    );
    dlg->onAccepted = [this] { restart(); };
    (_settingsWin ? *_settingsWin : _win).showPopup(std::move(dlg));
}

} // namespace shell

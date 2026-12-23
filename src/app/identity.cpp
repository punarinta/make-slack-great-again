#include "app/identity.h"

#include "base/file.h"
#include "base/host.h"
#include "base/process.h"
#include "base/utf8.h"
#include "plat/plat.h"

namespace identity {

namespace {

std::string under(const std::string &base, const char *rel) {
    return base.empty() ? std::string() : file::join(base, rel);
}

} // namespace

const char *appId() {
#if defined(MSGA_FLATPAK)
    // The Flatpak's: its .desktop file is named by it, and the shell matches
    // the window (Wayland app_id) and the notifications to that.
    return "com.nisdos.msga";
#elif defined(MSGA_FREEDESKTOP)
    return base::host::inFlatpak() ? "com.nisdos.msga" : "msga";
#else
    return "com.nisdos.msga";
#endif
}

bool flatpak() {
#if defined(MSGA_FLATPAK)
    return true;
#else
    return base::host::inFlatpak();
#endif
}

const char *instanceKey() {
    return appId();
}

std::string configDir(plat::App &app) {
#if defined(MSGA_FREEDESKTOP)
    return under(app.standardDir(plat::StandardDir::Config), "msga");
#else
    return dataDir(app);
#endif
}

std::string dataDir(plat::App &app) {
#ifdef _WIN32
    // The data directory is in the roaming profile; plat's Data is the local one.
    return under(app.standardDir(plat::StandardDir::Config), "msga/MSGA");
#else
    return under(app.standardDir(plat::StandardDir::Data), "msga/MSGA");
#endif
}

std::string cacheDir(plat::App &app) {
#ifdef _WIN32
    return under(app.standardDir(plat::StandardDir::Cache), "msga/MSGA/cache");
#else
    return under(app.standardDir(plat::StandardDir::Cache), "msga/MSGA");
#endif
}

std::string crashLogPath(plat::App &app) {
    return under(dataDir(app), "crash.log");
}

} // namespace identity

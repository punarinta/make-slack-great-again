#include "app/media/sounds.h"

#include "app/identity.h"
#include "app/model/jobs.h"
#include "base/file.h"
#include "base/i18n.h"
#include "base/str.h"
#include "plat/audio.h"
#include "plat/plat.h"
#include "prim/sort.h"
#include "prim/fn.h"

#include <algorithm>
#include <cstdlib>
#include <memory>

using i18n::tr;

// The chime (sfx/notify.wav, synthesized by scripts/gen-notify-sound.py),
// compiled in by src/tools/embed.cmake.
namespace sounds::data {
extern const unsigned char kNotifyWav[];
extern const unsigned      kNotifyWav_size;
} // namespace sounds::data

namespace sounds {

namespace {

constexpr std::string_view kSystem = "system:";
constexpr std::string_view kSlack  = "slack:";

// Where a Slack app keeps its sounds, loose .mp3 files. They are Slack's: used
// from there, never copied. BLOCKING: run off the UI thread.
std::vector<std::string> slackDirs() {
    std::vector<std::string> out;
#ifdef _WIN32
    const char                 *local = std::getenv("LOCALAPPDATA");
    const auto                  root  = str::concat({local ? local : "", "/slack"});
    std::vector<file::DirEntry> versions;
    file::listDir(root, &versions);
    for (const file::DirEntry &e : versions)
        if (e.isDir && str::startsWith(e.name, "app-"))
            out.push_back(str::concat({root, "/", e.name, "/resources"}));
#elif defined(__APPLE__)
    out = {"/Applications/Slack.app/Contents/Resources"};
#else
    const char *home = std::getenv("HOME");
    for (const std::string &flatpak :
         {std::string("/var/lib"), str::concat({home ? home : "", "/.local/share"})})
        out.push_back(
            str::concat(
                {flatpak, "/flatpak/app/com.slack.Slack/current/active/files/extra/resources"}
            )
        );
    out.push_back("/usr/lib/slack/resources");
    out.push_back("/snap/slack/current/usr/lib/slack/resources");
#endif
    return out;
}

// "knock_brush.mp3" -> "Slack: Knock brush"
void addSlackSounds(std::vector<Entry> &out) {
    for (const std::string &dir : slackDirs()) {
        std::vector<file::DirEntry> files;
        file::listDir(dir, &files);
        for (const file::DirEntry &e : files) {
            if (e.isDir || !e.name.ends_with(".mp3"))
                continue;
            std::string label = e.name.substr(0, e.name.size() - 4);
            std::replace(label.begin(), label.end(), '_', ' ');
            if (label[0] >= 'a' && label[0] <= 'z')
                label[0] = char(label[0] - 'a' + 'A');
            out.push_back({str::concat({kSlack, e.name}), str::concat({"Slack: ", label})});
        }
        if (!out.empty())
            break;
    }
    prim::sort(out.begin(), out.end(), [](const Entry &a, const Entry &b) {
        return a.label < b.label;
    });
}

// The file a "slack:" or "file:" id names, "" when it is gone.
std::string filePath(std::string_view id) {
    if (str::startsWith(id, kFilePrefix)) {
        const std::string_view path = id.substr(kFilePrefix.size());
        return file::exists(path) ? std::string(path) : std::string();
    }
    if (str::startsWith(id, kSlack))
        for (const std::string &dir : slackDirs())
            if (std::string path = file::join(dir, id.substr(kSlack.size())); file::exists(path))
                return path;
    return {};
}

// Native audio APIs can't read from our binary, so the bundled WAV is written
// to a real file under the cache dir once and reused there. A size
// change (a release re-rendered the chime) rewrites it.
// BLOCKING: run off the UI thread.
std::string bundledPath(const std::string &dir) {
    if (dir.empty())
        return {};
    const std::string path = file::join(dir, "sfx-notify.wav");
    if (file::size(path) == int64_t(data::kNotifyWav_size))
        return path;
    const std::string_view bytes(
        reinterpret_cast<const char *>(data::kNotifyWav), data::kNotifyWav_size
    );
    if (!file::makeDirs(dir) || !file::writeAtomic(path, bytes, 0600))
        return {};
    return path;
}

} // namespace

std::vector<Entry> bundled() {
    return {{kDefaultId, tr("msga chime")}};
}

void systemSounds(plat::App &app, prim::Fn<void(std::vector<Entry>)> done) {
    auto list = std::make_shared<std::vector<Entry>>();
    model::runInBackground(
        app,
        [list] {
            addSlackSounds(*list);
            for (auto &s : plat::audio::systemSounds())
                list->push_back({str::concat({kSystem, s.name}), std::move(s.label)});
        },
        [list, done = std::move(done)] {
            if (done)
                done(std::move(*list));
        }
    );
}

void play(plat::App &app, const std::string &id) {
    // A system sound plays by name; the chime is the fallback for anything
    // that doesn't play (and for an unknown id).
    std::string name;
    if (str::startsWith(id, kSystem))
        name = id.substr(kSystem.size());
    auto path = std::make_shared<std::string>();
    model::runInBackground(
        app,
        [path, id, dir = identity::cacheDir(app)] {
            *path = filePath(id);
            if (path->empty())
                *path = bundledPath(dir);
        },
        [path, name] { plat::audio::playSound(name, *path); }
    );
}

} // namespace sounds

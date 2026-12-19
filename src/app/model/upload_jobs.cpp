#include "app/model/upload_jobs.h"

#include "app/model/jobs.h"
#include "base/file.h"
#include "base/i18n.h"
#include "base/str.h"
#include "base/time.h"

#include <algorithm>
#include <utility>

namespace model {

namespace {

constexpr std::string_view kPrefix = "upload:";

bool ours(const BackgroundJob &j) {
    return str::startsWith(j.id, kPrefix);
}

int64_t nowMs() {
    return base::nowMicros() / 1000;
}

} // namespace

UploadJobs::~UploadJobs() {
    for (const Upload &u : _uploads)
        jobs().end(u.footer); // ended ones are 0: ignored
}

UploadJobs::Id UploadJobs::begin(ConvRef conv, const std::vector<std::string> &paths) {
    Upload u;
    u.id             = _next++;
    u.conv           = conv;
    BackgroundJob &j = u.job;
    j.id             = key(u.id);
    j.name           = paths.size() == 1 ? std::string(file::baseName(paths[0]))
                                         : i18n::trn("%n file", "%n files", int64_t(paths.size()));
    if (paths.size() > 1) // the popover's second line: which ones
        for (const std::string &p : paths)
            j.command = j.command.empty() ? std::string(file::baseName(p))
                                          : str::concat({j.command, ", ", file::baseName(p)});
    j.startedMs = nowMs();
    j.upload    = true;
    u.footer    = jobs().begin(i18n::arg(i18n::tr("Uploading %1"), j.name));
    _uploads.push_back(std::move(u));
    publish(conv);
    return _next - 1;
}

std::string UploadJobs::key(Id id) {
    return str::concat({kPrefix, str::number(int64_t(id))});
}

UploadJobs::Upload *UploadJobs::find(Id id) {
    const auto it = std::find_if(_uploads.begin(), _uploads.end(), [id](const Upload &u) {
        return u.id == id;
    });
    return it == _uploads.end() ? nullptr : &*it;
}

bool UploadJobs::running(Id id) const {
    return std::any_of(_uploads.begin(), _uploads.end(), [id](const Upload &u) {
        return u.id == id && u.job.state == BackgroundJob::State::Running;
    });
}

void UploadJobs::progress(Id id, int64_t sent, int64_t total) {
    Upload *u = find(id);
    if (!u || u->job.state != BackgroundJob::State::Running || total <= 0)
        return;
    sent             = std::clamp<int64_t>(sent, 0, total);
    BackgroundJob &j = u->job;
    j.progress       = float(double(sent) / double(total));
    j.ratio          = i18n::arg(
        i18n::tr("%1 of %2"),
        str::byteSize(sent, str::ByteSize::Exact),
        str::byteSize(total, str::ByteSize::Exact)
    );
    j.line = j.ratio;
    publish(u->conv);
}

void UploadJobs::done(Id id) {
    end(id, BackgroundJob::State::Done, {});
}

void UploadJobs::failed(Id id, std::string why) {
    end(id, BackgroundJob::State::Failed, std::move(why));
}

void UploadJobs::stopped(Id id) {
    end(id, BackgroundJob::State::Stopped, {});
}

void UploadJobs::end(Id id, BackgroundJob::State state, std::string why) {
    Upload *u = find(id);
    if (!u || u->job.state != BackgroundJob::State::Running)
        return;
    jobs().end(std::exchange(u->footer, 0));
    BackgroundJob &j = u->job;
    j.state          = state;
    j.endedMs        = nowMs();
    j.error          = std::move(why);
    j.line           = j.error;
    j.progress       = -1;
    j.ratio.clear();
    publish(u->conv);
}

void UploadJobs::publish(ConvRef conv) {
    const std::vector<BackgroundJob> &now = _store.jobs(conv);
    // Ended ones the user has seen (dismissed: the Store left them out) go.
    std::erase_if(_uploads, [&](const Upload &u) {
        return u.conv == conv && u.job.state != BackgroundJob::State::Running &&
               std::none_of(now.begin(), now.end(), [&](const BackgroundJob &j) {
                   return j.id == u.job.id;
               });
    });
    std::vector<BackgroundJob> list;
    for (const BackgroundJob &j : now)
        if (!ours(j))
            list.push_back(j);
    for (const Upload &u : _uploads)
        if (u.conv == conv)
            list.push_back(u.job);
    _store.setJobs(conv, std::move(list));
}

} // namespace model

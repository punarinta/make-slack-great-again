// A send with files, as the user sees it go up: a background job in its
// conversation's header (Store::jobs: the ring, the bar, the error once it
// failed) and in the footer's task list (model::jobs()) while it runs, so it
// is seen from any conversation. The backends that upload own one and tell
// it how each send goes; the job ids are "upload:<n>", so a conversation's
// other jobs stay as they are.
#pragma once

#include "app/model/store.h"

#include <cstdint>
#include <string>
#include <vector>

namespace model {

class UploadJobs {
public:
    using Id = uint64_t;

    explicit UploadJobs(Store &store) : _store(store) {}
    ~UploadJobs(); // the footer's jobs end; the Store goes with the backend
    UploadJobs(const UploadJobs &)            = delete;
    UploadJobs &operator=(const UploadJobs &) = delete;

    // Local `paths` start going up into `conv`: named after the file, or
    // "3 files". Its bar fills once progress() says how far it is.
    Id                 begin(ConvRef conv, const std::vector<std::string> &paths);
    // `sent` of all its files' `total` bytes are up.
    void               progress(Id id, int64_t sent, int64_t total);
    // It ended: shared, refused (`why`, said to the user as is) or taken
    // back (undo, Stop). Unknown or already ended ids are ignored.
    void               done(Id id);
    void               failed(Id id, std::string why);
    void               stopped(Id id);
    bool               running(Id id) const;
    // Its BackgroundJob::id ("upload:<n>"): Backend::canStopJob / stopJob.
    static std::string key(Id id);

private:
    struct Upload {
        Id            id     = 0;
        ConvRef       conv   = kNoConv;
        int           footer = 0; // model::jobs()'s id while it runs
        BackgroundJob job;
    };
    Upload *find(Id id);
    void    end(Id id, BackgroundJob::State state, std::string why);
    // Our jobs in `conv` into the Store, beside the conversation's others.
    void    publish(ConvRef conv);

    Store              &_store;
    std::vector<Upload> _uploads; // running, and ended ones until dismissed
    Id                  _next = 1;
};

} // namespace model

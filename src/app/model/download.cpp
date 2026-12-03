#include "app/model/download.h"

#include "base/file.h"
#include "base/str.h"
#include "net/net.h"

#include <algorithm>
#include <utility>

namespace model {

namespace {

// The first bytes are kept for `reject` (a sign-in page shows itself early).
constexpr size_t kHeadBytes = 8192;

// On the net worker: the body to <toPath>.part as it arrives, then, once the
// answer is complete and accepted, flushed and renamed into place.
class FileSink final : public net::Handler {
public:
    FileSink(std::string toPath, DownloadReject reject)
        : _file(std::move(toPath)), _reject(reject) {
        streamBody = true;
    }

    bool body(const char *data, size_t n) override {
        if (_head.size() < kHeadBytes)
            _head.append(data, std::min(n, kHeadBytes - _head.size()));
        if (_file.write(data, n))
            return true;
        error = "write_failed";
        return false;
    }

    void finished(net::Response &r) override {
        if (!error.empty() || !r.error.empty() || !r.ok())
            return; // `done` says why; the .part goes with the writer
        if (_reject)
            error = _reject(r, _head);
        if (error.empty() && !_file.commit())
            error = "write_failed";
        committed = error.empty();
    }

    std::string error;             // ours: the write, or `reject`'s verdict
    bool        committed = false; // the file is in place

private:
    file::PartWriter _file;
    DownloadReject   _reject;
    std::string      _head;
};

} // namespace

void downloadToFile(
    net::Client                                 &client,
    net::Request                                 req,
    std::string                                  toPath,
    std::vector<std::shared_ptr<Backend::Done>> &held,
    Backend::Done                                done,
    DownloadReject                               reject
) {
    auto sink   = std::make_shared<FileSink>(std::move(toPath), reject);
    req.handler = sink;
    auto keep   = std::make_shared<Backend::Done>(std::move(done));
    held.push_back(keep);
    // `held` is the backend's, and so is `client`: no answer comes after it.
    client.send(std::move(req), [&held, keep, sink](net::Response r) {
        std::erase(held, keep);
        Backend::Done done = std::exchange(*keep, nullptr);
        if (!done)
            return;
        std::string err;
        if (str::startsWith(r.error, "cancelled"))
            err = "cancelled";
        else if (!sink->error.empty())
            err = sink->error; // a write that failed ("sink" from the transport)
        else if (!r.error.empty())
            err = r.error;
        else if (!r.ok())
            err = str::concat({"http ", str::number(r.status)});
        else if (!sink->committed)
            err = "write_failed";
        done(err.empty(), err);
    });
}

} // namespace model

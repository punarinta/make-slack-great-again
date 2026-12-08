// A remote file saved to disk for the backends' downloadFile (the "Save",
// "Open" and audio/video fetches of an attachment): streamed to
// <toPath>.part on the net worker as it arrives, flushed and renamed into
// place there; never held whole in memory.
#pragma once

#include "app/model/backend.h"

#include <memory>
#include <string>
#include <vector>

namespace net {
class Client;
struct Request;
struct Response;
} // namespace net

namespace model {

// Sends `req` on `client` and writes the 2xx body to `toPath`. `done` gets
// (true, "") with the file in place, or (false, why): "cancelled" when the
// transfer was cancelled, the transport's error, "http <status>",
// "write_failed", or what `reject` said. `reject` (may be null) looks at
// the answer before its body is written, on the net worker: a non-empty
// error refuses it (Slack's sign-in page served instead of the file).
//
// `held` keeps `done` alive with the backend: a backend going away
// (a workspace switch) cancels the transfer, which still answers, so the
// caller's background job ends.
using DownloadReject = std::string (*)(const net::Response &head, std::string_view firstBytes);
void downloadToFile(
    net::Client                                 &client,
    net::Request                                 req,
    std::string                                  toPath,
    std::vector<std::shared_ptr<Backend::Done>> &held,
    Backend::Done                                done,
    DownloadReject                               reject = nullptr
);

} // namespace model

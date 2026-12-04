// Image dimensions from a file's header (PNG, GIF, JPEG, WebP), no decoder
// needed: the message list sizes image cards with it before they load, and
// the demo fixture fills File records with it.
#pragma once

#include "app/model/types.h"

#include <cstdint>
#include <string>

namespace model {

// Width/height from an image file's header; false if not an image we know.
bool imageSize(const std::string &absPath, int32_t *w, int32_t *h);

// The pending copy's file card for a local file, before the upload answers:
// name, size, type from the name (an image's from its header, so one the
// table doesn't name, HEIC…, still previews from disk). Reads the file's
// size and header: a stat and a few bytes.
File fileFromPath(const std::string &path);

} // namespace model

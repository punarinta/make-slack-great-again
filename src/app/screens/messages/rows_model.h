// Row-building rules as pure functions, testable without a live
// MessageRow/ui::View. No ui:: dependency.
#pragma once

#include "app/model/store.h"

namespace screens {

// Nothing but image/table blocks draws without the colour bar.
bool onlyBlocks(const model::Attachment &a, model::Block::Kind kind);

} // namespace screens

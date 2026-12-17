#include "app/screens/messages/rows_model.h"

namespace screens {

bool onlyBlocks(const model::Attachment &a, model::Block::Kind kind) {
    using K  = model::Block::Kind;
    bool any = false;
    for (const model::Block &b : a.blocks) {
        if (b.kind == kind && (kind != K::Image || !b.image.empty()))
            any = true;
        else if (
            b.kind == K::Divider || b.kind == K::Image || b.kind == K::Table || !b.text.empty()
        )
            return false;
    }
    return any && a.pretext.empty() && a.author.empty() && a.title.empty() && a.text.empty() &&
           a.fields.empty() && a.footer.empty() && a.image.empty();
}

} // namespace screens

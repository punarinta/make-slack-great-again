#include "app/screens/messages/rows_model.h"

#include "base/str.h"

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

SentUsing sentUsing(const model::Store &st, std::string_view text) {
    constexpr std::string_view lead = "*Sent using* <@";
    const size_t               nl   = text.rfind('\n');
    const size_t               at   = nl == std::string_view::npos ? 0 : nl + 1;
    std::string_view           id   = text.substr(at);
    if (!str::startsWith(id, lead) || id.back() != '>')
        return {};
    id.remove_prefix(lead.size());
    id.remove_suffix(1);
    const model::UserRef app = st.findUser(id);
    if (app == model::kNoUser || !st.user(app).bot)
        return {};
    const size_t end = text.substr(0, at).find_last_not_of(" \n");
    return {app, end == std::string_view::npos ? 0 : end + 1};
}

SentUsing sentUsing(const model::Store &st, const model::Message &m) {
    const bool blocks = m.extra && !m.extra->blocks.empty();
    if (m.isHuddle() || (blocks && m.extra->blocks.back().kind != model::Block::Kind::Text))
        return {};
    const SentUsing s    = sentUsing(st, blocks ? m.extra->blocks.back().text : m.text);
    const bool      more = m.extra && (m.extra->blocks.size() > 1 || !m.extra->files.empty() ||
                                       !m.extra->attachments.empty());
    return s.keep || more ? s : SentUsing{};
}

const model::Message &
withoutSentUsing(const model::Store &st, const model::Message &m, model::Message &copy) {
    const SentUsing line = sentUsing(st, m);
    if (line.app == model::kNoUser)
        return m;
    copy = m.clone();
    if (!m.extra || m.extra->blocks.empty())
        copy.text.resize(line.keep);
    else if (line.keep)
        copy.extra->blocks.back().text.resize(line.keep);
    else if (copy.extra->blocks.pop_back(); copy.extra->blocks.empty())
        copy.text.clear();
    return copy;
}

} // namespace screens

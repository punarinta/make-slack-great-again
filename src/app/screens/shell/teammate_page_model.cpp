#include "screens/shell/teammate_page_model.h"

namespace shell {

bool isTeammateConversation(
    const model::Store &store,
    model::ConvRef      conv,
    const std::string  &mateId,
    const std::string  &agentSessionRole
) {
    const model::Conversation &cv = store.conversation(conv);
    return cv.member && cv.kind == model::ConvKind::Dm && cv.dmUser < store.userCount() &&
           agentSessionRole == mateId;
}

} // namespace shell

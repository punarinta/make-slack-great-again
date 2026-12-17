#include "screens/settings/settings_model.h"

namespace settings {

std::string normalizeAgainstDefault(const std::string &typed, const std::string &defaultValue) {
    return typed == defaultValue ? std::string() : typed;
}

std::string expandAgainstDefault(const std::string &stored, const std::string &defaultValue) {
    return stored.empty() ? defaultValue : stored;
}

} // namespace settings

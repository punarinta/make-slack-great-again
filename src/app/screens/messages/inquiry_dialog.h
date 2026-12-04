#pragma once

#include <string>

namespace ui {
class Window;
}

namespace screens {

enum class InquiryQuestion { Why, Sure };
const char *inquiryQuestionText(InquiryQuestion question);
void        showInquiryDialog(ui::Window &window, std::string prompt, std::string handler);

} // namespace screens

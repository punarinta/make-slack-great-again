#include "app/mrkdwn/list_mark.h"

#include "base/str.h"

namespace mrkdwn {

ListMark listMark(std::string_view line, unsigned marks) {
    const auto blank = [&](size_t i) {
        return i < line.size() && (line[i] == ' ' || (line[i] == '\t' && marks & kTabBlanks));
    };
    size_t i = 0;
    while (blank(i))
        ++i;
    ListMark m;
    m.indent                    = uint32_t(i);
    const std::string_view rest = line.substr(i);
    const char             c    = rest.empty() ? '\0' : rest[0];
    if (c == '-' || (c == '*' && marks & kStarMark) || (c == '+' && marks & kPlusMark)) {
        ++i;
        const std::string_view box = line.substr(i, 5);
        if (c == '-' && marks & kCheckMark && (box == " [ ] " || box == " [x] ")) {
            m.check = box[2];
            i += 4;
        }
    } else if (marks & kDotMark && str::startsWith(rest, "\xE2\x80\xA2")) { // •
        i += 3;
    } else if (marks & kNestedMark && str::startsWith(rest, "\xE2\x97\xA6")) { // ◦
        i += 3;
    } else if (marks & kNestedMark && str::startsWith(rest, "\xE2\x96\xAA")) { // ▪
        const std::string_view vs = rest.substr(3, 3);                         // VS15 / VS16
        i += vs == "\xEF\xB8\x8E" || vs == "\xEF\xB8\x8F" ? 6 : 3;
    } else {
        int    n = 0;
        size_t d = 0;
        while (d < rest.size() && d < 9 && rest[d] >= '0' && rest[d] <= '9')
            n = n * 10 + (rest[d++] - '0');
        const bool numbered = d > 0;
        if (!numbered && i > 0 && marks & kLetterMark)
            while (d < rest.size() && d < 6 && rest[d] >= 'a' && rest[d] <= 'z')
                ++d;
        if (!d || d >= rest.size() || !(rest[d] == '.' || (rest[d] == ')' && marks & kParenMark)))
            return m;
        if (numbered)
            m.number = n;
        else
            m.letters = rest.substr(0, d);
        i += d + 1;
    }
    if (blank(i))
        m.end = uint32_t(i + 1);
    return m;
}

int indentCols(std::string_view line) {
    int cols = 0;
    for (char c : line) {
        if (c == ' ')
            ++cols;
        else if (c == '\t')
            cols += 4;
        else
            break;
    }
    return cols;
}

} // namespace mrkdwn

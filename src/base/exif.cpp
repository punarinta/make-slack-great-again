#include "base/exif.h"

#include "prim/bytes.h"

#include <cstdint>

namespace exif {

namespace {

using prim::be16;
using prim::be32;
using prim::le16;
using prim::le32;

const unsigned char *u8(std::string_view s) {
    return reinterpret_cast<const unsigned char *>(s.data());
}

int jpeg(std::string_view b) {
    // The segments up to the scan: an APP1 that starts "Exif\0\0" holds it.
    size_t i = 2;
    while (i + 4 <= b.size()) {
        if (u8(b)[i] != 0xFF)
            return 1;
        const unsigned marker = u8(b)[i + 1];
        if (marker == 0xFF) { // fill byte
            ++i;
            continue;
        }
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) {
            i += 2;
            continue;
        }
        if (marker == 0xDA || marker == 0xD9) // the scan, or the end: none before it
            return 1;
        const size_t len = be16(u8(b) + i + 2);
        if (len < 2 || i + 2 + len > b.size())
            return 1;
        const std::string_view body = b.substr(i + 4, len - 2);
        if (marker == 0xE1 && body.substr(0, 6) == std::string_view("Exif\0\0", 6))
            return orientationOfTiff(body);
        i += 2 + len;
    }
    return 1;
}

int png(std::string_view b) {
    // eXIf must come before the image data.
    size_t i = 8;
    while (i + 12 <= b.size()) {
        const size_t           len  = be32(u8(b) + i);
        const std::string_view type = b.substr(i + 4, 4);
        if (type == "IDAT" || type == "IEND" || len > b.size() - i - 12)
            return 1;
        if (type == "eXIf")
            return orientationOfTiff(b.substr(i + 8, len));
        i += 12 + len;
    }
    return 1;
}

int webp(std::string_view b) {
    // RIFF chunks, each padded to an even size; EXIF usually comes last.
    size_t i = 12;
    while (i + 8 <= b.size()) {
        const size_t len = le32(u8(b) + i + 4);
        if (len > b.size() - i - 8)
            return 1;
        if (b.substr(i, 4) == "EXIF")
            return orientationOfTiff(b.substr(i + 8, len));
        i += 8 + len + (len & 1);
    }
    return 1;
}

} // namespace

int orientationOfTiff(std::string_view t) {
    if (t.substr(0, 6) == std::string_view("Exif\0\0", 6))
        t.remove_prefix(6);
    if (t.size() < 8)
        return 1;
    bool le;
    if (t.substr(0, 4) == std::string_view("II*\0", 4))
        le = true;
    else if (t.substr(0, 4) == std::string_view("MM\0*", 4))
        le = false;
    else
        return 1;
    const auto     p16  = [&](size_t at) { return le ? le16(u8(t) + at) : be16(u8(t) + at); };
    const auto     p32  = [&](size_t at) { return le ? le32(u8(t) + at) : be32(u8(t) + at); };
    const uint32_t ifd0 = p32(4);
    if (ifd0 < 8 || ifd0 > t.size() - 2)
        return 1;
    const uint32_t n = p16(ifd0);
    for (uint32_t k = 0; k < n; ++k) {
        const size_t e = ifd0 + 2 + size_t(k) * 12;
        if (e + 12 > t.size())
            return 1;
        // Orientation: tag 0x0112, a SHORT, its value in the entry itself.
        if (p16(e) == 0x0112) {
            const uint32_t v = p16(e + 8);
            return p16(e + 2) == 3 && v >= 1 && v <= 8 ? int(v) : 1;
        }
    }
    return 1;
}

int orientation(std::string_view b) {
    if (b.size() >= 4 && u8(b)[0] == 0xFF && u8(b)[1] == 0xD8)
        return jpeg(b);
    if (b.size() >= 8 && b.substr(0, 8) == "\x89PNG\r\n\x1a\n")
        return png(b);
    if (b.size() >= 12 && b.substr(0, 4) == "RIFF" && b.substr(8, 4) == "WEBP")
        return webp(b);
    return 1;
}

} // namespace exif

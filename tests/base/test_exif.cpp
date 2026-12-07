#include "support/test.h"
#include "base/exif.h"

#include <string>

namespace {

// A TIFF block with one IFD entry: `tag` = `value` (a SHORT unless `type`).
std::string tiff(bool littleEndian, int value, int tag = 0x0112, int type = 3) {
    const auto s16 = [&](int v) {
        return littleEndian ? std::string{char(v & 255), char(v >> 8)}
                            : std::string{char(v >> 8), char(v & 255)};
    };
    const auto s32 = [&](int v) { return littleEndian ? s16(v) + s16(0) : s16(0) + s16(v); };
    return (littleEndian ? std::string("II*\0", 4) : std::string("MM\0*", 4)) + s32(8) + s16(1) +
           s16(tag) + s16(type) + s32(1) + s16(value) + s16(0) + s32(0);
}

std::string be32(size_t v) {
    return {char(v >> 24), char(v >> 16), char(v >> 8), char(v)};
}
std::string le32(size_t v) {
    return {char(v), char(v >> 8), char(v >> 16), char(v >> 24)};
}

std::string jpegWith(const std::string &app1Body) {
    const size_t len = app1Body.size() + 2;
    return std::string("\xff\xd8\xff\xe0\x00\x04\x00\x00", 8) + "\xff\xe1" + char(len >> 8) +
           char(len & 255) + app1Body + std::string("\xff\xda\x00\x02", 4);
}

} // namespace

TEST("exif: the orientation in a TIFF block, either byte order") {
    for (int o = 1; o <= 8; ++o) {
        CHECK(exif::orientationOfTiff(tiff(true, o)) == o);
        CHECK(exif::orientationOfTiff(tiff(false, o)) == o);
        CHECK(exif::orientationOfTiff(std::string("Exif\0\0", 6) + tiff(false, o)) == o);
    }
    CHECK(exif::orientationOfTiff(tiff(true, 9)) == 1);               // out of range
    CHECK(exif::orientationOfTiff(tiff(true, 6, 0x0110)) == 1);       // another tag
    CHECK(exif::orientationOfTiff(tiff(true, 6, 0x0112, 4)) == 1);    // not a SHORT
    CHECK(exif::orientationOfTiff(tiff(true, 6).substr(0, 15)) == 1); // cut short
    CHECK(exif::orientationOfTiff("") == 1);
    CHECK(exif::orientationOfTiff("not a tiff at all") == 1);
    CHECK(
        exif::swapsSides(6) && exif::swapsSides(5) && !exif::swapsSides(3) && !exif::swapsSides(1)
    );
}

TEST("exif: found in a JPEG, a PNG and a WebP") {
    CHECK(exif::orientation(jpegWith(std::string("Exif\0\0", 6) + tiff(false, 6))) == 6);
    CHECK(exif::orientation(jpegWith(std::string("http://ns.adobe.com/xap", 23))) == 1); // XMP
    CHECK(exif::orientation(std::string("\xff\xd8\xff\xda\0\2", 6)) == 1); // none before the scan
    // A JPEG segment that runs past the end.
    CHECK(exif::orientation(std::string("\xff\xd8\xff\xe1\xff\xff", 6)) == 1);

    const std::string png  = std::string("\x89PNG\r\n\x1a\n", 8);
    const std::string ihdr = be32(13) + "IHDR" + std::string(13, '\0') + "crc!";
    const std::string exf  = tiff(true, 8);
    CHECK(exif::orientation(png + ihdr + be32(exf.size()) + "eXIf" + exf + "crc!") == 8);
    // After the image data it doesn't count.
    CHECK(
        exif::orientation(
            png + ihdr + be32(0) + "IDAT" + "crc!" + be32(exf.size()) + "eXIf" + exf + "crc!"
        ) == 1
    );

    const std::string vp8x = "VP8X" + le32(10) + std::string(10, '\0');
    const std::string odd  = "ALPH" + le32(3) + std::string(4, '\0'); // padded to even
    const std::string ex   = tiff(false, 3);
    const std::string body = "WEBP" + vp8x + odd + "EXIF" + le32(ex.size()) + ex;
    CHECK(exif::orientation("RIFF" + le32(body.size()) + body) == 3);

    CHECK(exif::orientation("GIF89a") == 1);
    CHECK(exif::orientation("") == 1);
}

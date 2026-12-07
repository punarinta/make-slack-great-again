// The EXIF orientation of a picture (a phone's photo, stored as the sensor
// saw it, with a tag saying how to turn it upright). Servers' previews come
// turned already; an original needs turning by whoever decodes it.
#pragma once

#include <string_view>

namespace exif {

// 1 (as stored) … 8, as EXIF numbers them:
//   1 as is            2 mirrored left-right   3 turned 180°   4 mirrored top-bottom
//   5 transposed       6 turned 90° clockwise  7 transversed   8 turned 90° anticlockwise
// 5…8 swap the width and height.
constexpr bool swapsSides(int orientation) {
    return orientation >= 5 && orientation <= 8;
}

// The orientation in an EXIF block, as a JPEG, PNG or WebP carries it. The
// block is laid out the way a TIFF file is inside (a byte-order header,
// "II*\0" or "MM\0*", then tagged entries), which is all this reads: TIFF
// images themselves aren't decoded. A leading "Exif\0\0" (JPEG's) is
// skipped. 1 when there is none or it is malformed.
int orientationOfExif(std::string_view block);

// The orientation a whole JPEG, PNG (eXIf) or WebP (EXIF chunk) file
// asks for; 1 for any other bytes, and when it has none.
int orientation(std::string_view file);

} // namespace exif

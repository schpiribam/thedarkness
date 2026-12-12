#pragma once
#include <cstdint>

namespace DarkRecomp::Horizon {

// Decoded pieces of default.xex. The Windows loader keeps these in
// std::vector; the Switch loader owns malloc'd buffers so it builds with
// -fno-exceptions and does not depend on the C++ runtime's allocator.
struct DecodedXex {
    uint8_t* header;
    uint32_t headerSize;
    uint8_t* image;
    uint32_t imageSize;
    const char* revisionName;

    DecodedXex();
    ~DecodedXex();
    DecodedXex(const DecodedXex&) = delete;
    DecodedXex& operator=(const DecodedXex&) = delete;
};

// Reads default.xex, verifies the whole-file SHA-256 against the revisions the
// AOT build was produced from, decodes the image and verifies the decoded
// SHA-256 as well. On failure returns false and points *error at a static
// message; no partial output is left behind.
bool loadXexFile(const char* path, DecodedXex& out, const char** error);

} // namespace DarkRecomp::Horizon

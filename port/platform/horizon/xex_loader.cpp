// Portable XEX2 loader for the Horizon build.
//
// Mirrors runtime/native/xex_image.cpp, which uses Windows BCrypt for AES and
// SHA-256. Here the same work is done with libnx's software/hardware crypto
// helpers, so the result can be verified on the console before any guest code
// runs.

#include "xex_loader.h"

#include "ppc_image_metadata.h" // kGameRevisions from the AOT build

#include <switch.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace DarkRecomp::Horizon {
namespace {

constexpr uint8_t kRetailKey[16] = {
    0x20, 0xb1, 0x85, 0xa5, 0x9d, 0x28, 0xfd, 0xc3,
    0x40, 0x58, 0x3f, 0xbb, 0x08, 0x96, 0xbf, 0x91};

constexpr uint32_t kXex2Magic = 0x58455832u; // "XEX2"
constexpr uint32_t kMaxImage = 64u * 1024u * 1024u;
constexpr uint32_t kMaxHeader = 0x100000u;

bool readBe32(const uint8_t* bytes, size_t size, size_t offset, uint32_t& value) {
    if (offset > size || size - offset < 4)
        return false;
    value = (uint32_t(bytes[offset]) << 24) | (uint32_t(bytes[offset + 1]) << 16) |
            (uint32_t(bytes[offset + 2]) << 8) | uint32_t(bytes[offset + 3]);
    return true;
}

bool decryptCbc(const uint8_t* key, uint8_t* dst, const uint8_t* src, size_t size) {
    if (!size || (size % AES_BLOCK_SIZE) != 0)
        return false;
    uint8_t iv[AES_BLOCK_SIZE] = {};
    Aes128CbcContext ctx{};
    aes128CbcContextCreate(&ctx, key, iv, false);
    return aes128CbcDecrypt(&ctx, dst, src, size) == size;
}

void sha256Hex(const uint8_t* data, size_t size, char out[65]) {
    uint8_t hash[32];
    sha256CalculateHash(hash, data, size);
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(hash); ++i) {
        out[i * 2] = digits[hash[i] >> 4];
        out[i * 2 + 1] = digits[hash[i] & 15];
    }
    out[64] = 0;
}

// Decodes file bytes in place. `file` is a private mutable copy owned by
// loadXexFile; `out` is only filled on success.
bool decodeXex(uint8_t* file, size_t fileSize, DecodedXex& out, const char** error) {
    uint32_t magic = 0, headerSize = 0, security = 0;
    if (fileSize < 24 || fileSize > kMaxImage ||
        !readBe32(file, fileSize, 0, magic) || magic != kXex2Magic) {
        *error = "not an XEX2 file";
        return false;
    }
    if (!readBe32(file, fileSize, 8, headerSize) ||
        !readBe32(file, fileSize, 16, security)) {
        *error = "truncated XEX header";
        return false;
    }
    if (headerSize < 24 || headerSize > fileSize || headerSize > kMaxHeader) {
        *error = "invalid XEX header size";
        return false;
    }
    if (security < 24 || security > headerSize || headerSize - security < 0x180) {
        *error = "invalid XEX security header";
        return false;
    }

    uint32_t imageSize = 0, imageBase = 0, optionalCount = 0;
    if (!readBe32(file, headerSize, security + 4, imageSize) ||
        !readBe32(file, headerSize, security + 0x110, imageBase) ||
        !readBe32(file, headerSize, 20, optionalCount)) {
        *error = "truncated XEX security/image fields";
        return false;
    }
    if (!imageSize || imageSize > kMaxImage || imageBase != 0x82000000u) {
        *error = "unsupported XEX image layout";
        return false;
    }
    if (optionalCount > (headerSize - 24) / 8) {
        *error = "invalid XEX optional header count";
        return false;
    }

    size_t format = 0;
    for (uint32_t i = 0; i < optionalCount; ++i) {
        uint32_t key = 0, value = 0;
        if (!readBe32(file, headerSize, 24 + size_t(i) * 8, key) ||
            !readBe32(file, headerSize, 28 + size_t(i) * 8, value)) {
            *error = "truncated XEX optional header";
            return false;
        }
        if (key == 0x3ff) {
            if (format) {
                *error = "duplicate XEX format header";
                return false;
            }
            format = value;
        }
    }
    if (format < 24 || format > headerSize || headerSize - format < 8) {
        *error = "missing XEX format header";
        return false;
    }

    uint32_t formatSize = 0, types = 0;
    if (!readBe32(file, headerSize, format, formatSize) ||
        !readBe32(file, headerSize, format + 4, types)) {
        *error = "truncated XEX format header";
        return false;
    }
    if (formatSize < 8 || formatSize > headerSize - format) {
        *error = "invalid XEX format size";
        return false;
    }
    const uint32_t encryption = types >> 16;
    const uint32_t compression = types & 0xffff;
    if (encryption > 1 || compression > 1) {
        *error = "unsupported XEX encryption/compression";
        return false;
    }

    uint8_t* decrypted = nullptr;
    const uint8_t* payload = file + headerSize;
    size_t payloadSize = fileSize - headerSize;

    if (encryption) {
        if (security + 0x160 > headerSize) {
            *error = "truncated XEX session key";
            return false;
        }
        const uint8_t* session = file + security + 0x150;
        uint8_t sessionKey[16] = {};
        if (!decryptCbc(kRetailKey, sessionKey, session, sizeof(sessionKey))) {
            *error = "cannot decrypt the XEX session key";
            return false;
        }

        decrypted = static_cast<uint8_t*>(std::malloc(payloadSize));
        if (!decrypted || !decryptCbc(sessionKey, decrypted, payload, payloadSize)) {
            std::memset(sessionKey, 0, sizeof(sessionKey));
            std::free(decrypted);
            *error = "cannot decrypt the XEX image";
            return false;
        }
        std::memset(sessionKey, 0, sizeof(sessionKey));
        payload = decrypted;
    }

    auto* image = static_cast<uint8_t*>(std::malloc(imageSize));
    auto* header = static_cast<uint8_t*>(std::malloc(headerSize));
    if (!image || !header) {
        std::free(decrypted);
        std::free(image);
        std::free(header);
        *error = "not enough memory for the XEX image";
        return false;
    }

    if (!compression) {
        if (payloadSize < imageSize) {
            std::free(decrypted);
            std::free(image);
            std::free(header);
            *error = "truncated XEX image";
            return false;
        }
        std::memcpy(image, payload, imageSize);
    } else {
        if (formatSize < 16 || (formatSize - 8) % 8 != 0) {
            std::free(decrypted);
            std::free(image);
            std::free(header);
            *error = "invalid XEX block table";
            return false;
        }
        size_t input = 0, output = 0;
        for (size_t block = format + 8; block < format + formatSize; block += 8) {
            uint32_t data = 0, zeros = 0;
            if (!readBe32(file, headerSize, block, data) ||
                !readBe32(file, headerSize, block + 4, zeros) ||
                input > payloadSize || data > payloadSize - input ||
                output > imageSize || data > imageSize - output ||
                zeros > imageSize - output - data) {
                std::free(decrypted);
                std::free(image);
                std::free(header);
                *error = "invalid XEX block range";
                return false;
            }
            std::memcpy(image + output, payload + input, data);
            input += data;
            output += data + zeros;
        }
        // The security image size includes a final zero-filled region that
        // need not have a block-table entry (0x8000 bytes in this revision).
        if (payloadSize - input >= 16) {
            std::free(decrypted);
            std::free(image);
            std::free(header);
            *error = "unexpected trailing XEX payload";
            return false;
        }
    }

    std::memcpy(header, file, headerSize);
    std::free(decrypted);

    if (imageSize < 2 || image[0] != 'M' || image[1] != 'Z') {
        std::free(image);
        std::free(header);
        *error = "decoded XEX image is invalid";
        return false;
    }

    out.header = header;
    out.headerSize = headerSize;
    out.image = image;
    out.imageSize = imageSize;
    return true;
}

bool decodeVerifiedXex(uint8_t* file, size_t fileSize, DecodedXex& out,
                       const char** error) {
    char hash[65];
    sha256Hex(file, fileSize, hash);

    const DarkRecomp::Native::GameRevision* revision = nullptr;
    for (const auto& candidate : kGameRevisions) {
        if (std::strcmp(hash, candidate.xexSha256) == 0) {
            revision = &candidate;
            break;
        }
    }
    if (!revision) {
        *error = "default.xex SHA-256 is not a supported AOT revision";
        return false;
    }

    if (!decodeXex(file, fileSize, out, error))
        return false;

    sha256Hex(out.image, out.imageSize, hash);
    if (std::strcmp(hash, revision->imageSha256) != 0) {
        *error = "decoded image SHA-256 does not match the supported revision";
        return false;
    }

    out.revisionName = revision->name;
    return true;
}

} // namespace

DecodedXex::DecodedXex()
    : header(nullptr), headerSize(0), image(nullptr), imageSize(0),
      revisionName("") {}

DecodedXex::~DecodedXex() {
    std::free(header);
    std::free(image);
}

bool loadXexFile(const char* path, DecodedXex& out, const char** error) {
    *error = nullptr;

    FILE* file = std::fopen(path, "rb");
    if (!file) {
        *error = "cannot open default.xex";
        return false;
    }
    if (std::fseek(file, 0, SEEK_END) != 0) {
        std::fclose(file);
        *error = "cannot seek default.xex";
        return false;
    }
    const long length = std::ftell(file);
    if (length < 24 || length > long(kMaxImage)) {
        std::fclose(file);
        *error = "invalid default.xex size";
        return false;
    }
    std::rewind(file);

    auto* bytes = static_cast<uint8_t*>(std::malloc(size_t(length)));
    if (!bytes) {
        std::fclose(file);
        *error = "not enough memory for default.xex";
        return false;
    }
    const size_t read = std::fread(bytes, 1, size_t(length), file);
    std::fclose(file);
    if (read != size_t(length)) {
        std::free(bytes);
        *error = "cannot read default.xex";
        return false;
    }

    const bool ok = decodeVerifiedXex(bytes, size_t(length), out, error);
    std::free(bytes);
    return ok;
}

} // namespace DarkRecomp::Horizon

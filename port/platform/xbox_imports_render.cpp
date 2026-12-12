// Engine-level draw anchors: per-frame draw-list observation (M3.1 -> M3.2).
//
// The reference renderer is engine-level HLE. Its first milestone is the
// copyright text (fixed-function font material) plus the intro video material
// CMWnd_ModTexture_PaintVideo_YUV2RGB. telem-48 proved a decoded text draw
// renders on deko3d; telem-49/50/51 generalised observation to a whole frame.
//
// This file now mirrors the reference's material model (render_trace.cpp
// submitTriangles). Each engine triangle-list submission is classified as text,
// opaque-colour or YUV video; unsupported materials are skipped rather than
// mis-drawn. The decoded draw is appended, in submission order, to a per-frame
// list published through port/platform/render_feed.h and replayed by
// host_render.cpp.
//
// Field offsets are the reference's, from renderer/engine/render_trace.cpp and
// renderer/engine/simple_mesh.cpp:
//   context 0x82A69B00
//     +16896 attributes[160]  (+92 material flags, +8 texture id, +144/+145 blend)
//     +17088 projection[64]
//     +17152 viewport[16]
//     +16512 descriptor (else +12480)
//     +8224 matrixBase, +8232 matrixIndex
// Every override only observes: the original leaf still runs exactly once
// through __imp__, and guest execution is unchanged.
//
// This file must stay free of libnx and of windows.h.

#include "ppc_context.h"

#include "guest_kernel.h"
#include "host_file.h"
#include "render_feed.h"
#include "xex_header.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

using DarkRecomp::Platform::guestArenaSpan;
using DarkRecomp::Platform::HostFile;
using DarkRecomp::Platform::hostFileClose;
using DarkRecomp::Platform::hostFileOpen;
using DarkRecomp::Platform::hostFileWrite;
using DarkRecomp::Platform::loadBe32;

using DarkRecomp::Platform::FeedDraw;
using DarkRecomp::Platform::FeedFrame;
using DarkRecomp::Platform::FeedTexture;
using DarkRecomp::Platform::FeedVertex;
using DarkRecomp::Platform::kFeedMaxDraws;
using DarkRecomp::Platform::kFeedMaxIndices;
using DarkRecomp::Platform::kFeedMaxTextureBytes;
using DarkRecomp::Platform::kFeedMaxTextures;
using DarkRecomp::Platform::kFeedMaxVertices;
using DarkRecomp::Platform::kFeedModeAlpha;
using DarkRecomp::Platform::kFeedModeColor;
using DarkRecomp::Platform::kFeedModeVideo;

// Strong override in port/platform/horizon/dark_log.cpp.
void DarkSwitchLog(const char* text);
// telem-81: durable channel for frame-slot changes (see guestVideoFrameWord).
void DarkSwitchRawLog(const char* text);

// Writer-private staging frame, filled by the draw observer during a guest frame
// and published by feedCommitFrame. Kept at global scope (internal linkage) so
// both the observer block and the publisher can name it.
namespace {
FeedFrame gStaging;
unsigned gSlotCount = 0;
uint32_t gSlotIds[kFeedMaxTextures] = {};
uint32_t gFramesObserved = 0;
uint32_t gFramesWithDraws = 0;
} // namespace

// ---- published frame feed --------------------------------------------------
//
// A seqlock over the decoded frame. The guest thread writes (odd sequence while
// a publish is in flight, then even), the render thread copies and re-checks. No
// lock is taken that the render thread could hold across a blocking deko3d call.
namespace DarkRecomp::Platform {
namespace {
FeedFrame gFeedFrame;
std::atomic<uint32_t> gFeedSequence{0};
} // namespace

uint32_t feedSequence() {
    return gFeedSequence.load(std::memory_order_acquire);
}

bool feedRead(uint32_t sequence, FeedFrame& out) {
    const uint32_t before = gFeedSequence.load(std::memory_order_acquire);
    if (before == 0 || (before & 1u) || before != sequence)
        return false;
    std::memcpy(&out, &gFeedFrame, sizeof(out));
    return gFeedSequence.load(std::memory_order_acquire) == before;
}

namespace FeedDetail {
void publishFrame(const FeedFrame& frame) {
    const uint32_t seq = gFeedSequence.load(std::memory_order_relaxed);
    gFeedSequence.store(seq + 1, std::memory_order_release); // odd: in flight
    std::memcpy(&gFeedFrame, &frame, sizeof(gFeedFrame));
    gFeedSequence.store(seq + 2, std::memory_order_release); // even: complete
}
} // namespace FeedDetail

void feedCommitFrame() {
    if (gStaging.drawCount)
        ++gFramesWithDraws;
    FeedDetail::publishFrame(gStaging);
    gStaging.drawCount = 0;
    gStaging.vertexCount = 0;
    gStaging.indexCount = 0;
    gStaging.textureCount = 0;
    gSlotCount = 0;
    ++gFramesObserved;
}
} // namespace DarkRecomp::Platform

namespace {

constexpr uint32_t kContext = 0x82A69B00;
constexpr unsigned kMaxVertices = 4096;
constexpr unsigned kMaxTriangles = 4096;
// telem-53: after telem-52 widened decodeImage to every draw material, a single
// boot frame can observe far more distinct images than textures a frame draws.
// The table is now LRU (see storeTexture) with a capacity comfortably above the
// working set, so a referenced texture is not evicted between observation and
// draw.
constexpr unsigned kMaxTextures = 32;
constexpr unsigned kMaxVideos = 2;
constexpr unsigned kMaxUvBytes = 512 * 1024;

uint16_t be16(const uint8_t* base, uint32_t address) {
    return uint16_t(uint16_t(base[address]) << 8 | base[address + 1]);
}

// Big-endian reader for a local byte array (the guest's own bytes); the guest
// *address* reader is DarkRecomp::Platform::loadBe32(base, address).
uint32_t be32(const uint8_t* p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]);
}

bool readBytes(const uint8_t* base, uint32_t address, void* dst, uint32_t size) {
    if (!size)
        return true;
    if (!guestArenaSpan(address, size))
        return false;
    std::memcpy(dst, base + address, size);
    return true;
}

// telem-101: guest doubles are stored big-endian (high word first). Read one so
// the update-loop time fields and the decoder/media clock can be compared
// numerically instead of as raw words.
double guestF64(const uint8_t* base, uint32_t address) {
    const uint64_t bits =
        (uint64_t(loadBe32(base, address)) << 32) | uint64_t(loadBe32(base, address + 4));
    double d;
    std::memcpy(&d, &bits, 8);
    return d;
}

// ---- observed engine textures ----------------------------------------------
//
// The reference keys textures by the engine's own id (BE16 at owner+168), which
// the image resolver returns in r3. This port decodes the same CImage formats
// the reference does: the one-byte alpha font plane, luminance, luminance-alpha
// and linear RGB. Alpha stays one channel (the text shader samples .r); every
// other format is expanded to RGBA8 so the colour shader can sample it.
// Row pitch and allocation alignment follow the original CImage lock 82788B60.
struct ObservedTexture {
    uint32_t id = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t channels = 0;
    uint32_t bytes = 0;
    // Recency stamp for LRU eviction (telem-53). Bumped on every store and on
    // every successful lookup so a texture the current frame draws stays hot.
    uint32_t stamp = 0;
    uint8_t pixels[kFeedMaxTextureBytes] = {};
};

ObservedTexture gTextures[kMaxTextures];
ObservedTexture gDecodeScratch;
unsigned gTextureCount = 0;
uint32_t gCurrentTextureId = 0;
uint32_t gObservedImages = 0;
// telem-55: number of video-owner object probes emitted (bounded; see observeVideo).
uint32_t gFrameProbes = 0;

// telem-57: video-container-selector reach counters, published through the
// heartbeat so the video path stays visible even if a hard exit truncates the log
// tail (telem-56's run ended exactly at the [VideoProbe] line). `calls` counts
// every observeVideo entry; `frames` those that found a non-zero frame pointer.
uint32_t gVideoObserveCalls = 0;
uint32_t gVideoFramesFound = 0;

// telem-81: live view of the material's frame slot. observeVideo sampled the
// owner only when the container selector fired, and in telem-80 that happened
// twice, before the movie player started, so frame=0 there proved nothing about
// the decoder. The heartbeat now samples owner+80 once a second and each video
// draw stamps it into the draw line, which separates "no frame was ever stored"
// from "the frame arrived after the selection".
uint8_t* gVideoBase = nullptr;
uint32_t gVideoOwner = 0;
uint32_t gVideoFrameWord = 0;
uint32_t gVideoFrameUpdates = 0;

// telem-90: store watch. The material's +80 frame slot is read by the draw anchor
// but no function in the recompiled tree stores a non-zero value into it, so the
// writer either uses a computed EA the static search cannot key on, or the slot
// is only ever cleared. Registering the address with the shared store path and
// logging the storing guest function's host return address is the decisive test:
// it separates "cleared by teardown", "written by a producer" and "never
// written". The handler is bounded so a clearing loop cannot wedge the log.
uint32_t gStoreWatchHits = 0;
void onStoreWatch(uint32_t address, uint32_t value, uint32_t caller) {
    if (gStoreWatchHits >= 48)
        return;
    ++gStoreWatchHits;
    char line[160];
    std::snprintf(line, sizeof(line), "[Store] addr=0x%08X val=0x%08X caller=0x%08X n=%u\n", address, value,
                  caller, gStoreWatchHits);
    DarkSwitchLog(line);
}

void armStoreWatch(uint32_t address) {
    if (!address)
        return;
    gPPCStoreWatchHandler = onStoreWatch;
    for (unsigned i = 0; i < gPPCStoreWatchCount; ++i)
        if (gPPCStoreWatchAddress[i] == address)
            return;
    if (gPPCStoreWatchCount < DARK_STORE_WATCH_CAPACITY)
        gPPCStoreWatchAddress[gPPCStoreWatchCount++] = address;
}

// telem-90: report any word of `obj` that points at a CImage header (the Y plane
// uses format 0x2000/bpp 1, the chroma sibling 0x20000/bpp 2). The plane header
// sits at the pointer itself for decoder-owned images and at pointer+12 for the
// frame's embedded planes, so both offsets are tried. Absent magic is also
// evidence: the producer has not built a plane object yet.
void scanObjectImages(const uint8_t* base, const char* tag, const uint8_t* obj, unsigned bytes) {
    char line[168];
    unsigned hits = 0;
    for (unsigned off = 0; off + 4 <= bytes; off += 4) {
        const uint32_t cand = be32(obj + off);
        if (cand < 0x80000000u || cand >= 0xA4000000u)
            continue;
        uint8_t ih[60];
        if (!readBytes(base, cand, ih, sizeof(ih)))
            continue;
        uint32_t hoff = be32(ih) == 0x82097610u ? 0u : (be32(ih + 12) == 0x82097610u ? 12u : 0xFFFFFFFFu);
        if (hoff == 0xFFFFFFFFu)
            continue;
        if (++hits > 6)
            break;
        std::snprintf(line, sizeof(line), "[Dec] %s+%u -> CImage 0x%08X +%u fmt=0x%X %ux%u bpp=%u\n", tag, off,
                      cand, hoff, be32(ih + hoff + 32), be32(ih + hoff + 16), be32(ih + hoff + 20),
                      be32(ih + hoff + 28));
        DarkSwitchLog(line);
    }
    std::snprintf(line, sizeof(line), "[Dec] %s scan hits=%u\n", tag, hits);
    DarkSwitchLog(line);
}

void dumpDecoder(const uint8_t* base, uint32_t owner, const uint8_t* video, uint32_t frame, uint32_t key) {
    const uint32_t decoder = be32(video + 96);
    char line[200];
    std::snprintf(line, sizeof(line), "[Dec] owner=0x%08X frame=0x%08X dec=0x%08X key=0x%08X\n", owner, frame,
                  decoder, key);
    DarkSwitchLog(line);
    if (decoder < 0x80000000u || !guestArenaSpan(decoder, 232))
        return;
    uint8_t d[232];
    std::memcpy(d, base + decoder, sizeof(d));
    const auto w = [&](unsigned off) { return be32(d + off); };
    std::snprintf(line, sizeof(line), "[Dec] run=%u err=%u vt=0x%08X 120=0x%08X 124=0x%08X 128=0x%08X\n", d[80],
                  d[81], w(0), w(120), w(124), w(128));
    DarkSwitchLog(line);
    std::snprintf(line, sizeof(line), "[Dec] 140=0x%08X 144=0x%08X ring 168=0x%08X 172=0x%08X 176=0x%08X\n",
                  w(140), w(144), w(168), w(172), w(176));
    DarkSwitchLog(line);
    std::snprintf(line, sizeof(line), "[Dec] out 180=0x%08X 184=0x%08X 188=0x%08X idx192=%u cnt224=%u back=0x%08X\n",
                  w(180), w(184), w(188), w(192), w(224), w(228));
    DarkSwitchLog(line);
    scanObjectImages(base, "dec", d, sizeof(d));
    const uint32_t codec = w(120);
    if (codec >= 0x80000000u && guestArenaSpan(codec, 96)) {
        uint8_t c[96];
        std::memcpy(c, base + codec, sizeof(c));
        std::snprintf(line, sizeof(line), "[Dec] codec=0x%08X vt=0x%08X\n", codec, be32(c));
        DarkSwitchLog(line);
        scanObjectImages(base, "codec", c, sizeof(c));
    }
}

// telem-95: dump `words` big-endian words from the guest at `addr`, eight per
// line, prefixed by `tag`. Bounded and span-checked so a bogus address is skipped
// instead of faulting. Shared by the update-argument and frame probes.
void dumpWords(const char* tag, const uint8_t* base, uint32_t addr, unsigned words) {
    uint8_t buf[128];
    if (words > sizeof(buf) / 4)
        words = sizeof(buf) / 4;
    if (!words || !readBytes(base, addr, buf, words * 4))
        return;
    for (unsigned i = 0; i < words; i += 8) {
        char line[200];
        int n = std::snprintf(line, sizeof(line), "%s+0x%02X:", tag, i * 4);
        for (unsigned k = 0; k < 8 && i + k < words && n > 0 && size_t(n) < sizeof(line) - 16; ++k)
            n += std::snprintf(line + n, sizeof(line) - size_t(n), " %08X", be32(buf + (i + k) * 4));
        DarkSwitchLog(line);
    }
}

// telem-95: name the owner object's methods. The owner (vt 0x82097CF8 for WMV,
// 0x82097E38 for Theora) reaches its acquire/release/getters through bctr, so the
// recompiled tree cannot resolve them and no direct call ever appears. Reading the
// table at runtime is the only way to map a vtable slot to a guest function and see
// which slot the engine dispatches.
void dumpOwnerVtable(const uint8_t* base, uint32_t owner) {
    static unsigned dumps = 0;
    if (dumps >= 1 || owner < 0x80000000u || !guestArenaSpan(owner, 4))
        return;
    ++dumps;
    const uint32_t vt = loadBe32(base, owner);
    char line[192];
    std::snprintf(line, sizeof(line), "[VideoVt] owner=0x%08X vt=0x%08X\n", owner, vt);
    DarkSwitchLog(line);
    if (vt < 0x80000000u || !guestArenaSpan(vt, 0x90))
        return;
    for (uint32_t off = 0; off < 0x90; off += 4) {
        std::snprintf(line, sizeof(line), "[VideoVt]  +0x%02X = 0x%08X\n", off,
                      loadBe32(base, vt + off));
        DarkSwitchLog(line);
    }
}

// telem-95: the create path in sub_8279DDC0 (loc_8279DEDC) runs through arg5's
// primary object ([[arg5]]->vt20 / vt24) and is gated on [arg5+20]&1 or the owner
// frame slot being empty. Dump arg5, its target object and their first words so the
// frame factory and its state bits are on record.
void dumpUpdateArgs(const uint8_t* base, uint32_t arg5) {
    static unsigned dumps = 0;
    if (dumps >= 6)
        return;
    ++dumps;
    // telem-96: telem-95 printed zero [UpdArg] lines, which hid whether arg5 was
    // null, a small non-pointer, or a valid-looking but out-of-arena value. The
    // create branch (loc_8279DEDC) dereferences [arg5] and [arg5+20] as pointers,
    // so the raw value is the fact we were missing. Log it unconditionally, then
    // do the detailed walk only when it really is a guest pointer.
    if (arg5 < 0x80000000u || !guestArenaSpan(arg5, 24)) {
        char line[160];
        std::snprintf(line, sizeof(line), "[UpdArg] #%u arg5=0x%08X not-guest-ptr\n", dumps, arg5);
        DarkSwitchLog(line);
        return;
    }
    const uint32_t w0 = loadBe32(base, arg5), w4 = loadBe32(base, arg5 + 4);
    const uint32_t w20 = loadBe32(base, arg5 + 20);
    char line[224];
    std::snprintf(line, sizeof(line), "[UpdArg] #%u arg5=0x%08X +0=0x%08X +4=0x%08X +20=0x%08X\n",
                  dumps, arg5, w0, w4, w20);
    DarkSwitchLog(line);
    dumpWords("[UpdArg]  arg5", base, arg5, 8);
    if (w0 >= 0x80000000u && guestArenaSpan(w0, 32)) {
        dumpWords("[UpdArg]  obj ", base, w0, 8);
        const uint32_t w00 = loadBe32(base, w0);
        if (w00 >= 0x80000000u && guestArenaSpan(w00, 32))
            dumpWords("[UpdArg]  obj0", base, w00, 8);
    }
}

// Recency clock for texture LRU. Monotonic; bumped on every store and lookup.
uint32_t gTextureClock = 0;

void storeTexture(uint32_t id, const ObservedTexture& texture) {
    if (!id || !texture.bytes)
        return;
    for (unsigned i = 0; i < gTextureCount; ++i)
        if (gTextures[i].id == id) {
            gTextures[i] = texture;
            gTextures[i].stamp = ++gTextureClock;
            return;
        }
    unsigned slot;
    if (gTextureCount < kMaxTextures) {
        slot = gTextureCount++;
    } else {
        // Replace the least-recently-used entry rather than dropping the newest:
        // the guest uploads several images per frame (GUI strips, placeholders)
        // and the texture a draw actually references arrives later.
        slot = 0;
        for (unsigned i = 1; i < gTextureCount; ++i)
            if (gTextures[i].stamp < gTextures[slot].stamp)
                slot = i;
    }
    gTextures[slot] = texture;
    gTextures[slot].stamp = ++gTextureClock;
}

ObservedTexture* findTexture(uint32_t id) {
    if (!id)
        return nullptr;
    for (unsigned i = 0; i < gTextureCount; ++i)
        if (gTextures[i].id == id) {
            gTextures[i].stamp = ++gTextureClock;
            return &gTextures[i];
        }
    return nullptr;
}

// Decodes a linear CImage at `image` into `out`. Returns false for anything that
// is not one of the supported linear (CPU-plane) layouts.
bool decodeImage(const uint8_t* base, uint32_t image, ObservedTexture& out) {
    uint8_t header[48];
    if (!image || !readBytes(base, image, header, sizeof(header)))
        return false;
    if (be32(header) != 0x82097610u)
        return false;
    const uint32_t width = be32(header + 16), height = be32(header + 20);
    const uint32_t pitch = be32(header + 24), bpp = be32(header + 28);
    const uint32_t format = be32(header + 32), flags = be32(header + 40);
    // Linear CPU plane only; compressed and tiled layouts are not decoded here.
    if (!(flags & 0x800u) || (flags & 0x1200u))
        return false;
    const bool alpha = format == 0x40000u && bpp == 1;
    const bool luma = format == 0x2000u && bpp == 1;
    const bool lumaAlpha = format == 0x20000u && bpp == 2;
    const bool rgb = (format == 0x40u || format == 0x800u) && bpp == 4;
    if (!alpha && !luma && !lumaAlpha && !rgb)
        return false;
    const uint32_t need = alpha || luma ? 1 : lumaAlpha ? 2 : 4;
    if (!width || !height || width > 4096 || height > 4096 || pitch < uint64_t(width) * need ||
        pitch > 8192)
        return false;
    const uint64_t allocation = be32(header + 8);
    uint64_t address = allocation;
    if (flags & 0x200000u)
        address = (address + 31) & ~31ull;
    else if (flags & 0x100000u)
        address = (address + 15) & ~15ull;
    const uint64_t size = uint64_t(pitch) * height;
    if (address - allocation + size > be32(header + 12) || !address ||
        address + size > 0x100000000ull)
        return false;
    const uint32_t channels = alpha ? 1 : 4;
    if (uint64_t(width) * height * channels > kFeedMaxTextureBytes)
        return false;

    out.id = 0;
    out.width = width;
    out.height = height;
    out.channels = channels;
    out.bytes = width * height * channels;
    uint8_t row[8192];
    for (uint32_t y = 0; y < height; ++y) {
        if (!readBytes(base, uint32_t(address) + y * pitch, row, width * need))
            return false;
        if (alpha) {
            std::memcpy(out.pixels + uint64_t(y) * width, row, width);
        } else {
            uint8_t* dst = out.pixels + uint64_t(y) * width * 4;
            for (uint32_t x = 0; x < width; ++x) {
                if (luma) {
                    dst[x * 4 + 0] = dst[x * 4 + 1] = dst[x * 4 + 2] = row[x];
                    dst[x * 4 + 3] = 255;
                } else if (lumaAlpha) {
                    // Linear CImage 0x20000 is A8L8; preserve L,L,L,A.
                    dst[x * 4 + 0] = dst[x * 4 + 1] = dst[x * 4 + 2] = row[x * 2 + 1];
                    dst[x * 4 + 3] = row[x * 2 + 0];
                } else { // rgb: original storage is B,G,R,X/A
                    dst[x * 4 + 0] = row[x * 4 + 2];
                    dst[x * 4 + 1] = row[x * 4 + 1];
                    dst[x * 4 + 2] = row[x * 4 + 0];
                    dst[x * 4 + 3] = format == 0x800u ? row[x * 4 + 3] : 255;
                }
            }
        }
    }
    return true;
}

void observeImage(const uint8_t* base, uint32_t image, uint32_t id, uint32_t mip) {
    ++gObservedImages;
    if (mip || !image || !id)
        return;
    ObservedTexture& texture = gDecodeScratch;
    texture.id = 0;
    texture.bytes = 0;
    if (!decodeImage(base, image, texture)) {
        // Record each distinct unsupported format once so the next decode step
        // knows what to add (compressed BC and tiled layouts land here).
        uint8_t header[48];
        if (!readBytes(base, image, header, sizeof(header)) || be32(header) != 0x82097610u)
            return;
        const uint32_t format = be32(header + 32);
        static uint32_t seenFormats[16] = {};
        static unsigned seenCount = 0;
        bool seen = false;
        for (unsigned i = 0; i < seenCount; ++i)
            if (seenFormats[i] == format)
                seen = true;
        if (!seen && seenCount < 16) {
            seenFormats[seenCount++] = format;
            char line[192];
            std::snprintf(line, sizeof(line),
                          "[ImageFmt] id=%u fmt=0x%X bpp=%u %ux%u flags=0x%X\n", id, format,
                          be32(header + 28), be32(header + 16), be32(header + 20), be32(header + 40));
            DarkSwitchLog(line);
        }
        return;
    }
    texture.id = id;
    storeTexture(id, texture);
    static unsigned reports = 0;
    if (reports < 48) {
        char line[192];
        std::snprintf(line, sizeof(line), "[Image] id=%u image=0x%08X %ux%u ch=%u bytes=%u\n", id,
                      image, texture.width, texture.height, texture.channels, texture.bytes);
        DarkSwitchLog(line);
        ++reports;
    }
}

// ---- observed intro video frames -------------------------------------------
//
// Mirrors previewObserveVideo/decodeVideoFrame: the container (WMV 0x82097C50 or
// Theora 0x82097D90) owns an array of video entries; an entry holds the frame's
// CPU CImages. The Y plane is linear 0x2000 (1 byte) and the chroma plane is
// linear 0x20000 (2 bytes, A8L8). Both planes are snapshotted the moment the
// engine selects a frame, because the container reuses that storage on its next
// update.
struct VideoEntry {
    uint32_t key = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t yBytes = 0;
    uint32_t uvBytes = 0;
    uint8_t y[kFeedMaxTextureBytes] = {};
    uint8_t uv[kMaxUvBytes] = {};
};

VideoEntry gVideos[kMaxVideos];
VideoEntry gVideoScratch;
unsigned gVideoCount = 0;

void storeVideo(const VideoEntry& entry) {
    for (unsigned i = 0; i < gVideoCount; ++i)
        if (gVideos[i].key == entry.key) {
            gVideos[i] = entry;
            return;
        }
    if (gVideoCount < kMaxVideos)
        gVideos[gVideoCount++] = entry;
}

const VideoEntry* findVideo(uint32_t key) {
    for (unsigned i = 0; i < gVideoCount; ++i)
        if (gVideos[i].key == key)
            return &gVideos[i];
    return nullptr;
}

// Copies one linear CImage plane row by row into `dst`. Mirrors decodePlane.
bool decodePlaneRaw(const uint8_t* base, uint32_t image, uint32_t format, uint32_t bpp,
                    uint32_t* outW, uint32_t* outH, uint8_t* dst, uint32_t cap) {
    uint8_t header[48];
    if (!image || !readBytes(base, image, header, sizeof(header)))
        return false;
    const uint32_t width = be32(header + 16), height = be32(header + 20);
    const uint32_t pitch = be32(header + 24), flags = be32(header + 40);
    if (be32(header) != 0x82097610u || be32(header + 32) != format || be32(header + 28) != bpp ||
        !(flags & 0x800u) || (flags & 0x1200u))
        return false;
    if (!width || !height || width > 2048 || height > 2048 || pitch < uint64_t(width) * bpp ||
        pitch > 8192)
        return false;
    const uint64_t allocation = be32(header + 8);
    uint64_t address = allocation;
    if (flags & 0x200000u)
        address = (address + 31) & ~31ull;
    else if (flags & 0x100000u)
        address = (address + 15) & ~15ull;
    const uint64_t size = uint64_t(pitch) * height;
    if (address - allocation + size > be32(header + 12) || !address ||
        address + size > 0x100000000ull)
        return false;
    if (uint64_t(width) * height * bpp > cap)
        return false;
    const uint32_t rowBytes = width * bpp;
    for (uint32_t y = 0; y < height; ++y)
        if (!readBytes(base, uint32_t(address) + y * pitch, dst + uint64_t(y) * rowBytes, rowBytes))
            return false;
    *outW = width;
    *outH = height;
    return true;
}

// telem-54: one capped diagnostic line per bail point so the next run shows
// exactly where the video path stops (header type, owner, planes) and how the
// observed key compares with the key the drawn quad references.
void videoNote(const char* why, uint32_t a, uint32_t b) {
    static unsigned notes = 0;
    if (notes >= 64)
        return;
    ++notes;
    char line[160];
    std::snprintf(line, sizeof(line), "[Video] %s a=0x%08X b=%u\n", why, a, b);
    DarkSwitchLog(line);
}

void observeVideo(const uint8_t* base, uint32_t container, uint32_t localId) {
    ++gVideoObserveCalls;
    // telem-56: prove whether the container-selector anchor fires at all this run.
    // telem-55's probe only runs once the owner object is reached, so a video path
    // that never gets there is invisible; this line separates "anchor not called"
    // from "gated out by localId%3" from "bailed later".
    static unsigned anchorCalls = 0;
    if (anchorCalls < 8) {
        ++anchorCalls;
        char line[112];
        std::snprintf(line, sizeof(line), "[VideoAnchor] c=0x%08X id=%u gate=%u\n", container, localId,
                      unsigned(localId % 3 == 2));
        DarkSwitchLog(line);
    }
    if (localId % 3 != 2)
        return;
    uint8_t header[64], array[28], video[136];
    if (!readBytes(base, container, header, sizeof(header))) {
        videoNote("bail:hdr-read", container, localId);
        return;
    }
    const uint32_t headerType = be32(header);
    const uint32_t ownerType = headerType == 0x82097C50u   ? 0x82097CF8u
                              : headerType == 0x82097D90u ? 0x82097E38u
                                                          : 0u;
    if (!ownerType) {
        videoNote("bail:type", headerType, localId);
        return;
    }
    if (!readBytes(base, be32(header + 56), array, sizeof(array))) {
        videoNote("bail:array", be32(header + 56), localId);
        return;
    }
    if (localId / 3 >= be32(array + 4)) {
        videoNote("bail:index", be32(array + 4), localId);
        return;
    }
    const uint64_t entry = uint64_t(be32(array + 24)) + (localId / 3) * 4ull;
    if (entry + 4 > 0x100000000ull) {
        videoNote("bail:entry", uint32_t(entry), localId);
        return;
    }
    // telem-87: `entry` comes straight out of guest data and can be garbage (telem-57
    // saw a 0xD); loadBe32 has no bounds check, so an unvalidated deref is exactly
    // what faults on the arena's uncommitted low page. Reject before reading.
    if (!guestArenaSpan(uint32_t(entry), 4) || uint32_t(entry) < 0x80000000u) {
        videoNote("bail:entry-bad", uint32_t(entry), localId);
        return;
    }
    const uint32_t owner = loadBe32(base, uint32_t(entry));
    if (!owner || !readBytes(base, owner, video, sizeof(video)) || be32(video) != ownerType) {
        videoNote("bail:owner", owner, localId);
        return;
    }
    const uint32_t frame = be32(video + 80), key = be32(video + 126);
    gVideoBase = const_cast<uint8_t*>(base);
    gVideoOwner = owner;
    // telem-95: name the owner's bctr-reached methods once the object is known.
    dumpOwnerVtable(base, owner);
    if (frame != gVideoFrameWord) {
        gVideoFrameWord = frame;
        ++gVideoFrameUpdates;
    }
    if (frame)
        ++gVideoFramesFound;
    // telem-57: one line per selection, so a frame that only turns up on a later
    // selection is visible rather than hidden behind a first-call-only probe.
    if (gVideoObserveCalls <= 40) {
        char obs[160];
        std::snprintf(obs, sizeof(obs),
                      "[VideoObs] call=%u id=%u owner=0x%08X frame=0x%08X key=0x%08X\n",
                      gVideoObserveCalls, localId, owner, frame, key);
        DarkSwitchLog(obs);
    }
    // telem-90: watch the frame slot, and dump the producer object once (again if a
    // frame ever appears, so the difference between the two states is on record).
    armStoreWatch(owner + 80);
    static unsigned decoderDumps = 0;
    if (decoderDumps < 1 || (frame && decoderDumps < 2)) {
        ++decoderDumps;
        dumpDecoder(base, owner, video, frame, key);
    }
    // telem-55: `video+80` (the reference's frame slot) reads zero for this
    // container, yet the key matches the drawn quad. Probe the owner object for
    // a word that points at the Y plane CImage (magic 0x82097610, format 0x2000,
    // bpp 1) and its chroma sibling, so the next build can use the right offset.
    //
    // telem-57 caution: this scans arbitrary words of the owner object as if they
    // were pointers. One of them was 1, and readBytes(base, 1 + 12, ...) faulted
    // on the arena's guard page because guestSpan had no lower bound. readBytes
    // now rejects addresses below kGuestAddressFloor, so a bogus candidate is
    // skipped instead of aborting the run.
    if (gFrameProbes < 2) {
        ++gFrameProbes;
        char line[192];
        std::snprintf(line, sizeof(line),
                      "[VideoProbe] hdr=0x%08X owner=0x%08X localId=%u frame=0x%08X key=0x%08X\n",
                      headerType, owner, localId, frame, key);
        DarkSwitchLog(line);
        // telem-57: raw words of the owner object (34 x u32) so the real layout is
        // visible even when no scan heuristic matches.
        for (uint32_t w = 0; w < sizeof(video) / 4; w += 8) {
            char dump[200];
            int n = std::snprintf(dump, sizeof(dump), "[VideoObs] owner+%u:", w * 4);
            for (uint32_t k = 0; k < 8 && (w + k) * 4 + 4 <= sizeof(video) && n > 0 &&
                                size_t(n) < sizeof(dump) - 16;
                 ++k)
                n += std::snprintf(dump + n, sizeof(dump) - size_t(n), " %08X",
                                   be32(video + (w + k) * 4));
            DarkSwitchLog(dump);
        }
        for (uint32_t off = 0; off + 4 <= sizeof(video); off += 4) {
            const uint32_t cand = be32(video + off);
            // telem-87: a word is only a pointer if it lands in the committed guest
            // image/heap window; otherwise skip it before any deref (a bounds-only
            // readBytes still faults on the arena's uncommitted low pages).
            if (cand < 0x80000000u || cand >= 0xA4000000u)
                continue;
            uint8_t ih[48];
            if (!readBytes(base, cand + 12, ih, sizeof(ih)))
                continue;
            if (be32(ih) == 0x82097610u && be32(ih + 32) == 0x2000u && be32(ih + 28) == 1u) {
                std::snprintf(line, sizeof(line), "[VideoProbe] y-offset=%u cand=0x%08X %ux%u\n", off,
                              cand, be32(ih + 16), be32(ih + 20));
                DarkSwitchLog(line);
            }
            if (readBytes(base, cand + 60, ih, sizeof(ih)) && be32(ih) == 0x82097610u &&
                be32(ih + 32) == 0x20000u && be32(ih + 28) == 2u) {
                std::snprintf(line, sizeof(line), "[VideoProbe] uv-offset=%u cand=0x%08X %ux%u\n", off,
                              cand, be32(ih + 16), be32(ih + 20));
                DarkSwitchLog(line);
            }
        }
    }
    if (!frame || !be16(video, 126) || !be16(video, 128)) {
        videoNote("bail:frame", key, frame);
        return;
    }
    uint8_t timestamp[8];
    if (!readBytes(base, frame, timestamp, sizeof(timestamp))) {
        videoNote("bail:stamp", frame, key);
        return;
    }

    VideoEntry& decoded = gVideoScratch;
    decoded.key = key;
    uint32_t yw = 0, yh = 0, uw = 0, uh = 0;
    if (!decodePlaneRaw(base, frame + 12, 0x2000u, 1, &yw, &yh, decoded.y, sizeof(decoded.y))) {
        videoNote("bail:y", frame + 12, key);
        return;
    }
    if (!decodePlaneRaw(base, frame + 60, 0x20000u, 2, &uw, &uh, decoded.uv, sizeof(decoded.uv))) {
        videoNote("bail:uv", frame + 60, key);
        return;
    }
    if (uw * 2 != yw || uh * 2 != yh) {
        videoNote("bail:size", yw, uh);
        return;
    }
    const VideoEntry* present = findVideo(key);
    if (present && present->width == yw && present->height == yh &&
        std::memcmp(present->y, decoded.y, size_t(yw) * yh) == 0)
        return;
    decoded.width = yw;
    decoded.height = yh;
    decoded.yBytes = yw * yh;
    decoded.uvBytes = uw * uh * 2;
    storeVideo(decoded);
    static unsigned reports = 0;
    if (reports < 8) {
        char line[160];
        std::snprintf(line, sizeof(line), "[Video] key=%u %ux%u y=%u uv=%u\n", key, yw, yh,
                      decoded.yBytes, decoded.uvBytes);
        DarkSwitchLog(line);
        ++reports;
    }
}

// ---- mesh decoding ---------------------------------------------------------
//
// Mirrors decodeSimpleMesh: count = BE16 at +0, positions at +4 (float3), uv at
// +8 (float2, components byte at +40), colours at +52 (D3DCOLOR A,R,G,B),
// indices BE16 at `indexAddress`. Meshes that are not the simple single-UV
// float3+float2 layout are skipped, not mis-drawn. Uncoloured meshes carry white.
uint8_t gVertices[kMaxVertices * 12];
uint8_t gUv[kMaxVertices * 8];
uint8_t gColors[kMaxVertices * 4];
uint8_t gIndices[kMaxTriangles * 6];

const char* decodeMesh(const uint8_t* base, uint32_t descriptor, uint32_t indexAddress,
                       uint32_t triangles, uint32_t* outCount, bool* outColored) {
    if (!triangles || triangles > kMaxTriangles)
        return "triangle budget";
    uint8_t header[68];
    if (!readBytes(base, descriptor, header, sizeof(header)))
        return "descriptor unreadable";
    const uint32_t count = be16(header, 0);
    if (!count || count > kMaxVertices)
        return "vertex budget";
    if (be16(header, 2) || be32(header + 48) || be32(header + 56) || be32(header + 60) ||
        be32(header + 64))
        return "extra vertex streams";
    for (unsigned stage = 1; stage < 8; ++stage)
        if (be32(header + 8 + stage * 4) || header[40 + stage])
            return "multiple UV streams";
    const bool colored = be32(header + 52) != 0;
    if (!be32(header + 4) || !be32(header + 8) || header[40] != 2)
        return "layout not float3+float2";
    if (!readBytes(base, be32(header + 4), gVertices, count * 12))
        return "positions unreadable";
    if (!readBytes(base, be32(header + 8), gUv, count * 8))
        return "uv unreadable";
    if (colored && !readBytes(base, be32(header + 52), gColors, count * 4))
        return "colors unreadable";
    if (!readBytes(base, indexAddress, gIndices, triangles * 6))
        return "indices unreadable";
    for (uint32_t i = 0; i < triangles * 3; ++i)
        if (be16(gIndices, i * 2) >= count)
            return "index out of range";
    *outCount = count;
    *outColored = colored;
    return nullptr;
}

void readMatrix4(const uint8_t* base, uint32_t address, float* out) {
    uint8_t raw[64];
    if (!readBytes(base, address, raw, sizeof(raw)))
        return;
    for (unsigned i = 0; i < 16; ++i) {
        const uint32_t bits = be32(raw + i * 4);
        std::memcpy(&out[i], &bits, 4);
    }
}

// Combined model * projection (row-major, row-vector convention). The guest's
// model is `matrixBase + index*656 + 16`; identity when unavailable, which is
// what the copyright text uses.
void buildMvp(const uint8_t* base, float* mvp) {
    float proj[16];
    readMatrix4(base, kContext + 17088, proj);
    float model[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const uint32_t matrixBase = loadBe32(base, kContext + 8224);
    const uint32_t matrixIndex = loadBe32(base, kContext + 8232);
    if (matrixBase && matrixIndex < 256 && guestArenaSpan(matrixBase + matrixIndex * 656 + 16, 64))
        readMatrix4(base, matrixBase + matrixIndex * 656 + 16, model);
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned j = 0; j < 4; ++j) {
            float sum = 0.0f;
            for (unsigned k = 0; k < 4; ++k)
                sum += model[i * 4 + k] * proj[k * 4 + j];
            mvp[i * 4 + j] = sum;
        }
}

// ---- texture publication ---------------------------------------------------
int32_t publishTexture(const uint8_t* pixels, uint32_t width, uint32_t height, uint32_t channels) {
    if (!width || !height || !channels || gSlotCount >= kFeedMaxTextures)
        return -1;
    const uint64_t bytes = uint64_t(width) * height * channels;
    if (bytes > kFeedMaxTextureBytes)
        return -1;
    const uint32_t slot = gSlotCount++;
    FeedTexture& meta = gStaging.textures[slot];
    meta.width = width;
    meta.height = height;
    meta.bytes = uint32_t(bytes);
    meta.channels = channels;
    std::memcpy(gStaging.texturePixels[slot], pixels, size_t(bytes));
    ++gStaging.textureCount;
    return int32_t(slot);
}

// Resolves a guest texture id to a feed slot, copying the pixels once per frame.
int32_t slotForTexture(uint32_t id) {
    if (!id)
        return -1;
    for (unsigned i = 0; i < gSlotCount; ++i)
        if (gSlotIds[i] == id)
            return int32_t(i);
    const ObservedTexture* texture = findTexture(id);
    if (!texture)
        return -1;
    const int32_t slot =
        publishTexture(texture->pixels, texture->width, texture->height, texture->channels);
    if (slot >= 0)
        gSlotIds[slot] = id;
    return slot;
}

// ---- material classification -----------------------------------------------
//
// Mirrors the reference's submitTriangles material contract exactly. Anything
// else is skipped: it would otherwise draw as an untinted or mis-sampled quad.
enum Material { kMatUnsupported = 0, kMatText, kMatOpaque, kMatVideo };

Material classifyMaterial(const uint8_t* base, const uint8_t* attr) {
    const uint32_t a0 = be32(attr), a4 = be32(attr + 4), a92 = be32(attr + 92);
    const uint8_t a144 = attr[144], a145 = attr[145];
    if (!a0 && !a4 && a92 == 0x01100218u && a144 == 5 && a145 == 6)
        return kMatText;
    if (!a0 && !a4 && a92 == 0x01100212u && a144 == 2 && a145 == 1)
        return kMatOpaque;
    if (a0 && !a4 && a92 == 0x01100212u && a144 == 2 && a145 == 1 &&
        be32(attr + 108) == 0xFFFFFFFFu && be32(attr + 116) == 0xFFFFFFFFu) {
        uint8_t program[20];
        static const char name[] = "CMWnd_ModTexture_PaintVideo_YUV2RGB";
        char actual[sizeof(name)];
        if (readBytes(base, a0, program, sizeof(program)) && be32(program) == 5 &&
            !be32(program + 8) && !be32(program + 12) && !be32(program + 16) &&
            readBytes(base, be32(program + 4), actual, sizeof(actual)) &&
            !std::memcmp(actual, name, sizeof(name)))
            return kMatVideo;
    }
    return kMatUnsupported;
}

// ---- per-frame accumulation ------------------------------------------------
uint32_t gMaterialReports = 0;
uint32_t gAppendFailures = 0;

// Appends one classified draw to the staging frame. Returns false when the
// material is unsupported, the layout is unsupported, the texture is missing, or
// the pools are full.
bool appendDraw(const uint8_t* base, uint32_t descriptor, uint32_t indexAddress, uint32_t triangles) {
    uint8_t attr[160];
    if (!readBytes(base, kContext + 16896, attr, sizeof(attr)))
        return false;
    const Material material = classifyMaterial(base, attr);
    const uint32_t key = be32(attr + 8);
    const uint32_t textureId = be16(attr, 8);

    if (gFramesWithDraws < 3 && gMaterialReports < 128) {
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[Mat] f=%u mat=%u tri=%u key=0x%08X texId=%u a0=0x%08X a92=0x%08X a144=%u a145=%u\n",
                      gFramesWithDraws, unsigned(material), triangles, key, textureId, be32(attr),
                      be32(attr + 92), attr[144], attr[145]);
        DarkSwitchLog(line);
        ++gMaterialReports;
    }
    if (material == kMatVideo) {
        static unsigned videoDraws = 0;
        if (videoDraws < 12) {
            const uint32_t liveFrame =
                (gVideoBase && gVideoOwner && guestArenaSpan(gVideoOwner + 80, 4))
                    ? loadBe32(gVideoBase, gVideoOwner + 80)
                    : 0;
            char line[160];
            std::snprintf(line, sizeof(line), "[VideoDraw] key=0x%08X tri=%u texId=%u frame=0x%08X\n",
                          key, triangles, textureId, liveFrame);
            DarkSwitchLog(line);
            ++videoDraws;
        }
    }
    if (material == kMatUnsupported)
        return false;

    uint32_t count = 0;
    bool colored = false;
    const char* reason = decodeMesh(base, descriptor, indexAddress, triangles, &count, &colored);
    if (reason) {
        if (gAppendFailures < 8) {
            char line[160];
            std::snprintf(line, sizeof(line), "[Draw] skip: %s (tri=%u)\n", reason, triangles);
            DarkSwitchLog(line);
            ++gAppendFailures;
        }
        return false;
    }
    const uint32_t indexCount = triangles * 3;
    if (gStaging.drawCount >= kFeedMaxDraws || gStaging.vertexCount + count > kFeedMaxVertices ||
        gStaging.indexCount + indexCount > kFeedMaxIndices)
        return false;

    int32_t slot = -1, slot2 = -1;
    uint32_t mode = kFeedModeAlpha;
    if (material == kMatVideo) {
        const VideoEntry* video = findVideo(key);
        if (!video) {
            if (gAppendFailures < 8) {
                DarkSwitchLog("[Draw] skip: video frame not observed\n");
                ++gAppendFailures;
            }
            return false;
        }
        slot = publishTexture(video->y, video->width, video->height, 1);
        slot2 = publishTexture(video->uv, video->width / 2, video->height / 2, 2);
        if (slot < 0 || slot2 < 0)
            return false;
        mode = kFeedModeVideo;
    } else {
        slot = slotForTexture(textureId);
        mode = material == kMatText ? kFeedModeAlpha : kFeedModeColor;
        if (slot < 0) {
            if (gAppendFailures < 8) {
                char line[160];
                std::snprintf(line, sizeof(line), "[Draw] skip: no texture id=%u mat=%u\n", textureId,
                              unsigned(material));
                DarkSwitchLog(line);
                ++gAppendFailures;
            }
            return false;
        }
    }

    const uint32_t vBase = gStaging.vertexCount;
    const uint32_t iBase = gStaging.indexCount;
    for (uint32_t i = 0; i < count; ++i) {
        FeedVertex& v = gStaging.vertices[vBase + i];
        for (unsigned j = 0; j < 3; ++j) {
            const uint32_t bits = be32(gVertices + i * 12 + j * 4);
            std::memcpy(&v.pos[j], &bits, 4);
        }
        for (unsigned j = 0; j < 2; ++j) {
            const uint32_t bits = be32(gUv + i * 8 + j * 4);
            std::memcpy(&v.uv[j], &bits, 4);
        }
        if (colored) {
            v.color[0] = gColors[i * 4 + 1] / 255.0f;
            v.color[1] = gColors[i * 4 + 2] / 255.0f;
            v.color[2] = gColors[i * 4 + 3] / 255.0f;
            v.color[3] = gColors[i * 4 + 0] / 255.0f;
        } else {
            v.color[0] = v.color[1] = v.color[2] = v.color[3] = 1.0f;
        }
    }
    // Rebase indices into the shared pool (the renderer draws with
    // vertexOffset 0). The pool cap guarantees vBase+count <= 65535.
    for (uint32_t j = 0; j < indexCount; ++j)
        gStaging.indices[iBase + j] = uint16_t(be16(gIndices, j * 2) + vBase);

    FeedDraw& draw = gStaging.draws[gStaging.drawCount++];
    buildMvp(base, draw.mvp);
    draw.firstIndex = iBase;
    draw.indexCount = indexCount;
    draw.vertexOffset = 0;
    draw.textureSlot = slot;
    draw.textureSlot2 = slot2;
    draw.mode = mode;

    gStaging.vertexCount += count;
    gStaging.indexCount += indexCount;
    return true;
}

} // namespace

// ---- anchor overrides ------------------------------------------------------

// sub_82256008 refreshes the engine's current texture id before an upload: the
// id is the BE16 at owner+168, read before the original runs.
extern "C" void __imp__sub_82256008(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_82256008) {
    const uint32_t owner = ctx.r3.u32;
    if (owner && guestArenaSpan(owner + 168, 2))
        gCurrentTextureId = uint32_t(be16(base, owner + 168));
    __imp__sub_82256008(ctx, base);
}

// sub_82257450 is the primary upload wrapper; its texture id is the high BE16 at
// owner+168 (metadata>>16). Read on entry, like the reference.
extern "C" void __imp__sub_82257450(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_82257450) {
    const uint32_t owner = ctx.r3.u32;
    if (owner && guestArenaSpan(owner + 168, 4))
        gCurrentTextureId = loadBe32(base, owner + 168) >> 16;
    __imp__sub_82257450(ctx, base);
}

// The image resolvers return the selected CImage in r3; observe it under the
// current texture id.
extern "C" void __imp__sub_827A42D8(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_827A42D8) {
    const uint32_t mip = ctx.r5.u32;
    __imp__sub_827A42D8(ctx, base);
    observeImage(base, ctx.r3.u32, gCurrentTextureId, mip);
}
extern "C" void __imp__sub_827A4530(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_827A4530) {
    const uint32_t mip = ctx.r5.u32;
    __imp__sub_827A4530(ctx, base);
    observeImage(base, ctx.r3.u32, gCurrentTextureId, mip);
}
extern "C" void __imp__sub_8279B6B0(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8279B6B0) {
    const uint32_t mip = ctx.r5.u32;
    __imp__sub_8279B6B0(ctx, base);
    observeImage(base, ctx.r3.u32, gCurrentTextureId, mip);
}

// The video container selectors hand back the selected frame; observe it. Both
// anchors use (container, localId) and the same owned Y/VU plane layout.
extern "C" void __imp__sub_8279DDC0(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8279DDC0) {
    const uint32_t container = ctx.r3.u32, localId = ctx.r4.u32, arg5 = ctx.r5.u32;
    __imp__sub_8279DDC0(ctx, base);
    observeVideo(base, container, localId);
    dumpUpdateArgs(base, arg5);
}
extern "C" void __imp__sub_827A1990(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_827A1990) {
    const uint32_t container = ctx.r3.u32, localId = ctx.r4.u32, arg5 = ctx.r5.u32;
    __imp__sub_827A1990(ctx, base);
    observeVideo(base, container, localId);
    dumpUpdateArgs(base, arg5);
}

// telem-90: decoder-pipeline entry probes. The material's setup/push/reset
// methods and the decoder's ctor/open/run/process are all reached through
// vtables, so the recompiled tree names only their weak wrappers. These strong
// overrides record the first calls per site with ctx.lr (the caller) and the
// arguments, which says whether the pipeline is entered at all and, when it is,
// where it stops (an empty enqueue argument, a run loop that never processes, a
// teardown that races in first). Read-only; the original leaf still runs once.
static uint32_t gDecInitCalls = 0;
static uint32_t gDecPushCalls = 0;
static uint32_t gDecEnqueueCalls = 0;
static uint32_t gDecRunCalls = 0;
static uint32_t gDecProcessCalls = 0;
static uint32_t gDecOpenCalls = 0;
static uint32_t gDecCtorCalls = 0;
static uint32_t gDecResetCalls = 0;

static void decEntry(const char* tag, uint32_t count, uint32_t a, uint32_t b, uint32_t lr) {
    if (count > 6)
        return;
    char line[168];
    std::snprintf(line, sizeof(line), "[Dec] %s #%u a=0x%08X b=0x%08X lr=0x%08X\n", tag, count, a, b, lr);
    DarkSwitchLog(line);
}

extern "C" void __imp__sub_8279D3B0(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8279D3B0) {
    decEntry("init", ++gDecInitCalls, ctx.r3.u32, 0, uint32_t(ctx.lr));
    // telem-95: arm the frame-slot watch as soon as the owner exists, in case the
    // acquire writes it before the container selector first fires.
    if (ctx.r3.u32 >= 0x80000000u)
        armStoreWatch(ctx.r3.u32 + 80);
    __imp__sub_8279D3B0(ctx, base);
}
extern "C" void __imp__sub_8279D5E0(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8279D5E0) {
    decEntry("push", ++gDecPushCalls, ctx.r3.u32, ctx.r4.u32, uint32_t(ctx.lr));
    __imp__sub_8279D5E0(ctx, base);
}
extern "C" void __imp__sub_8279CA10(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8279CA10) {
    const uint32_t decoder = ctx.r3.u32, frame = ctx.r4.u32;
    decEntry("enq", ++gDecEnqueueCalls, decoder, frame, uint32_t(ctx.lr));
    // telem-95: the enqueued object is the decoded frame the material is meant to
    // acquire; dump its words and the decoder's ring cursors so the hand-off target
    // is visible even while owner+80 stays zero.
    static unsigned enqDumps = 0;
    if (enqDumps < 3 && frame >= 0x80000000u && guestArenaSpan(frame, 96)) {
        ++enqDumps;
        dumpWords("[EnqFrm] ", base, frame, 24);
        if (decoder >= 0x80000000u && guestArenaSpan(decoder, 232)) {
            char line[208];
            std::snprintf(line, sizeof(line),
                          "[EnqRing] dec=0x%08X 168=0x%08X 172=0x%08X 176=0x%08X "
                          "180=0x%08X 184=0x%08X 188=0x%08X 192=%u 196=%u 200=%u\n",
                          decoder, loadBe32(base, decoder + 168), loadBe32(base, decoder + 172),
                          loadBe32(base, decoder + 176), loadBe32(base, decoder + 180),
                          loadBe32(base, decoder + 184), loadBe32(base, decoder + 188),
                          loadBe32(base, decoder + 192), loadBe32(base, decoder + 196),
                          loadBe32(base, decoder + 200));
            DarkSwitchLog(line);
        }
    }
    __imp__sub_8279CA10(ctx, base);
}
extern "C" void __imp__sub_8279C740(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8279C740) {
    decEntry("run", ++gDecRunCalls, ctx.r3.u32, 0, uint32_t(ctx.lr));
    __imp__sub_8279C740(ctx, base);
}
extern "C" void __imp__sub_8279C390(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8279C390) {
    decEntry("proc", ++gDecProcessCalls, ctx.r3.u32, 0, uint32_t(ctx.lr));
    __imp__sub_8279C390(ctx, base);
}
extern "C" void __imp__sub_8279CA98(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8279CA98) {
    decEntry("open", ++gDecOpenCalls, ctx.r3.u32, 0, uint32_t(ctx.lr));
    __imp__sub_8279CA98(ctx, base);
}
extern "C" void __imp__sub_8279CFB8(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8279CFB8) {
    decEntry("dctor", ++gDecCtorCalls, ctx.r3.u32, 0, uint32_t(ctx.lr));
    __imp__sub_8279CFB8(ctx, base);
}
extern "C" void __imp__sub_8279D338(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8279D338) {
    decEntry("reset", ++gDecResetCalls, ctx.r3.u32, 0, uint32_t(ctx.lr));
    __imp__sub_8279D338(ctx, base);
}

// telem-99: the container "update" that actually publishes a decoded frame.
// `sub_82796290` is the WMV container's (vt 0x82097C50) slot +24: it walks the owned
// video objects, calls the owner's acquire (vt+64 -> sub_8279D5D0) and, on a non-zero
// result, stores it into owner+80 at loc_827967B8 (`stw r28,80(r31)`). That store is
// the sole non-zero writer of the frame the renderer reads; every other +80 store is
// a ctor/release zeroing. No probe covered this level, and `[VideoAcq]` fires only if
// control reaches loc_82796720, so a run with no `[VideoAcq]` cannot tell "the update
// was never entered" from "it was entered but bailed earlier". Record the container /
// session / owner / decoder state on entry to separate the two.
// telem-100: the telem-99 probe stopped logging after eight video calls, and every one
// of those fell before the owner's decoder was attached (`[Dec] init` fires later in the
// run). So the log could not distinguish "the pump stopped being called" from "it keeps
// running but never reaches the acquire". Count every invocation with no early return,
// and on each call scan the WHOLE owned-object array for an owner that already has a
// decoder (owner+96 != 0) -- that is the object the renderer observes. Log the first
// calls in full, a periodic tick, and every call on which such a live owner is present.
static uint32_t gUpdCalls = 0;
extern "C" void __imp__sub_82796290(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_82796290) {
    const uint32_t container = ctx.r3.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    // telem-101: read the owner/decoder time state BEFORE the original runs, so the
    // numbers correspond to the gate inputs the update loop is about to test.
    uint32_t session = 0, count = 0, first = 0, firstVt = 0, dec = 0;
    uint32_t liveIdx = 0xFFFFFFFFu, liveOwner = 0, liveDec = 0;
    if (container >= 0x80000000u && guestArenaSpan(container, 64)) {
        session = loadBe32(base, container + 48);
        const uint32_t array = loadBe32(base, container + 56);
        if (array >= 0x80000000u && guestArenaSpan(array, 28)) {
            count = loadBe32(base, array + 4);
            const uint32_t entries = loadBe32(base, array + 24);
            const bool entriesOk = entries >= 0x80000000u && count && count < 4096u &&
                                   guestArenaSpan(entries, count * 4);
            if (entriesOk) {
                first = loadBe32(base, entries);
                if (first >= 0x80000000u && guestArenaSpan(first, 100)) {
                    firstVt = loadBe32(base, first);
                    dec = loadBe32(base, first + 96);
                }
                for (uint32_t i = 0; i < count; ++i) {
                    const uint32_t o = loadBe32(base, entries + i * 4);
                    if (o < 0x80000000u || !guestArenaSpan(o, 100))
                        continue;
                    if (loadBe32(base, o) != 0x82097CF8u)
                        continue;
                    const uint32_t d = loadBe32(base, o + 96);
                    if (d) {
                        liveIdx = i;
                        liveOwner = o;
                        liveDec = d;
                        break;
                    }
                }
            }
        }
    }
    double p40 = 0, p48 = 0, p56 = 0, p64 = 0, p72 = 0;
    double d96 = 0, d200 = 0, d208 = 0;
    uint32_t frame = 0, streamId = 0, flags = 0, ring180 = 0, ring184 = 0, ring188 = 0, idx196 = 0;
    // telem-102: the update calls `session` (= [container+48]) virtuals +124/+132/+136
    // late in the "is a frame due" computation; +136 returns f13, the scheduled time
    // that decides f31. The session is NOT the per-owner object (vt 0x82097CF8): its
    // vtable is longer, so resolve it here and name the three slot targets so the
    // f13 getter can be identified (and hooked) without another blind build.
    uint32_t sessVt = 0, sess124 = 0, sess132 = 0, sess136 = 0;
    if (session >= 0x80000000u && guestArenaSpan(session, 4)) {
        sessVt = loadBe32(base, session);
        if (sessVt >= 0x80000000u && guestArenaSpan(sessVt, 140)) {
            sess124 = loadBe32(base, sessVt + 124);
            sess132 = loadBe32(base, sessVt + 132);
            sess136 = loadBe32(base, sessVt + 136);
        }
    }
    const bool live = (liveIdx != 0xFFFFFFFFu);
    if (live && guestArenaSpan(liveOwner, 100)) {
        p40 = guestF64(base, liveOwner + 40);
        p48 = guestF64(base, liveOwner + 48);
        p56 = guestF64(base, liveOwner + 56);
        p64 = guestF64(base, liveOwner + 64);
        p72 = guestF64(base, liveOwner + 72);
        frame = loadBe32(base, liveOwner + 80);
        streamId = loadBe32(base, liveOwner + 84);
        flags = loadBe32(base, liveOwner + 92);
    }
    if (live && liveDec >= 0x80000000u && guestArenaSpan(liveDec, 232)) {
        d96 = guestF64(base, liveDec + 96);
        d200 = guestF64(base, liveDec + 200);
        d208 = guestF64(base, liveDec + 208);
        ring180 = loadBe32(base, liveDec + 180);
        ring184 = loadBe32(base, liveDec + 184);
        ring188 = loadBe32(base, liveDec + 188);
        idx196 = loadBe32(base, liveDec + 196);
    }
    __imp__sub_82796290(ctx, base);
    const uint32_t calls = ++gUpdCalls;
    if (!live && calls > 8 && (calls % 16u) != 0)
        return;
    static uint32_t logged = 0;
    if (logged >= 400)
        return;
    ++logged;
    char line[256];
    if (live) {
        static uint32_t sessDumps = 0;
        if (sessDumps < 4) {
            ++sessDumps;
            std::snprintf(line, sizeof(line),
                          "[VideoSess] #%u sess=0x%08X vt=0x%08X vt124=0x%08X vt132=0x%08X "
                          "vt136=0x%08X lr=0x%08X\n",
                          calls, session, sessVt, sess124, sess132, sess136, lr);
            DarkSwitchLog(line);
        }
        std::snprintf(line, sizeof(line),
                      "[VideoUpdL] #%u lr=0x%08X c=0x%08X count=%u idx=%u owner=0x%08X dec=0x%08X\n",
                      calls, lr, container, count, liveIdx, liveOwner, liveDec);
        DarkSwitchLog(line);
        static uint32_t timeDumps = 0;
        if (timeDumps < 8) {
            ++timeDumps;
            std::snprintf(line, sizeof(line),
                          "[VideoUpdT] #%u p40=%.9g p48=%.9g p56=%.9g p64=%.9g p72=%.9g "
                          "frame=0x%08X sid=%d fl=0x%08X\n",
                          calls, p40, p48, p56, p64, p72, frame, int32_t(streamId), flags);
            DarkSwitchLog(line);
            std::snprintf(line, sizeof(line),
                          "[VideoUpdD] #%u d96=%.9g d200=%.9g d208=%.9g ring180=0x%08X 184=0x%08X "
                          "188=0x%08X idx196=%u\n",
                          calls, d96, d200, d208, ring180, ring184, ring188, idx196);
            DarkSwitchLog(line);
        }
        return;
    }
    std::snprintf(line, sizeof(line),
                  "[VideoUpd] #%u lr=0x%08X c=0x%08X sess=0x%08X count=%u owner=0x%08X "
                  "vt=0x%08X dec=0x%08X live=none\n",
                  calls, lr, container, session, count, first, firstVt, dec);
    DarkSwitchLog(line);
}

// telem-100: the per-owner predicate `sub_8279D320` (owner vt+28) is the first gate in the
// update loop: it returns owner+96 != 0, and the loop skips the owner when it is zero.
// It is called for EVERY owner the loop visits (update lr=0x82796464) and also by the
// container selector (lr=0x8279DE90). Logging owner/dec/result/lr on it shows exactly
// which owners the update iterates and which pass the decoder gate.
extern "C" void __imp__sub_8279D320(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8279D320) {
    const uint32_t owner = ctx.r3.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    const uint32_t dec =
        (owner >= 0x80000000u && guestArenaSpan(owner, 100)) ? loadBe32(base, owner + 96) : 0;
    __imp__sub_8279D320(ctx, base);
    const uint32_t result = ctx.r3.u32 & 0xFF;
    static uint32_t calls = 0, logged = 0;
    ++calls;
    if (!(result != 0 || calls <= 40))
        return;
    if (logged >= 300)
        return;
    ++logged;
    char line[192];
    std::snprintf(line, sizeof(line), "[VideoGate] #%u owner=0x%08X dec=0x%08X r=%u lr=0x%08X\n",
                  calls, owner, dec, result, lr);
    DarkSwitchLog(line);
}

// telem-101/102: owner vt+44 = `sub_8279D558`. In the update loop it is called (with the
// out-pointer in r3 and the owner in r4) only AFTER the decoder gate and the
// session vt+124 gate, at the start of the "is a frame due" computation; it returns
// the decoder's current media time (f12) that the owner's own time (f31) must
// exceed before the acquire runs. A hit here proves the loop reached the timing
// test; the printed value is f12. NOTE: the out-pointer is a guest STACK address
// (~0x70FFxxxx), so the telem-101 `>= 0x80000000u` guard silently rejected it and
// printed 0.0 always -- keep only the arena-span check.
extern "C" void __imp__sub_8279D558(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8279D558) {
    const uint32_t out = ctx.r3.u32;
    const uint32_t owner = ctx.r4.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_8279D558(ctx, base);
    static uint32_t calls = 0;
    if (++calls > 64)
        return;
    const bool ok = guestArenaSpan(out, 8);
    const double f12 = ok ? guestF64(base, out) : 0.0;
    const uint32_t sid =
        (owner >= 0x80000000u && guestArenaSpan(owner, 100)) ? loadBe32(base, owner + 84) : 0;
    char line[208];
    std::snprintf(line, sizeof(line),
                  "[VideoT] #%u owner=0x%08X f12=%.9g sid=%d out=0x%08X ok=%u lr=0x%08X\n", calls,
                  owner, f12, int32_t(sid), out, ok ? 1u : 0u, lr);
    DarkSwitchLog(line);
}

// telem-101/102: the media clock `sub_820CB6C0(out)` produces f27, the "now" the update
// loop subtracts owner times from. Log its outputs (throttled by lr so the update-loop
// call lr=0x82796368 is always sampled) with 9 digits: a clock that does not advance
// would keep every frame "not due". Same stack out-pointer caveat as [VideoT].
extern "C" void __imp__sub_820CB6C0(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_820CB6C0) {
    const uint32_t out = ctx.r3.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_820CB6C0(ctx, base);
    static uint32_t calls = 0;
    static uint32_t updClk = 0;
    ++calls;
    const bool isUpd = (lr == 0x82796368u);
    if (!isUpd) {
        if (calls > 12 && (calls % 128u) != 0)
            return;
    } else if (++updClk > 40 && (updClk % 64u) != 0) {
        return;
    }
    const bool ok = guestArenaSpan(out, 8);
    const double f = ok ? guestF64(base, out) : 0.0;
    char line[176];
    std::snprintf(line, sizeof(line), "[VideoClk] #%u upd=%u now=%.9g lr=0x%08X\n", calls, updClk, f,
                  lr);
    DarkSwitchLog(line);
}

// telem-102: the two named helpers the update loop reaches on the non-acquire paths.
// `sub_82795DE8` is called when the session gate says "not ready" (session vt+124 == 0,
// or the flag state machine at 0x827964E8); `sub_82795470` is called on the bit21
// ("new frame ready") path just before owner+56/+48/+40 are stamped with f27. Logging
// entry (r3 = container, r4 = owner) tells which branch the loop actually took.
extern "C" void __imp__sub_82795DE8(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_82795DE8) {
    const uint32_t container = ctx.r3.u32;
    const uint32_t owner = ctx.r4.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_82795DE8(ctx, base);
    static uint32_t calls = 0;
    if (++calls > 40)
        return;
    char line[176];
    std::snprintf(line, sizeof(line), "[VideoSkip] #%u c=0x%08X owner=0x%08X lr=0x%08X\n", calls,
                  container, owner, lr);
    DarkSwitchLog(line);
}

extern "C" void __imp__sub_82795470(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_82795470) {
    const uint32_t container = ctx.r3.u32;
    const uint32_t owner = ctx.r4.u32;
    const uint32_t a5 = ctx.r5.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_82795470(ctx, base);
    static uint32_t calls = 0;
    if (++calls > 40)
        return;
    char line[192];
    std::snprintf(line, sizeof(line), "[VideoAdv] #%u c=0x%08X owner=0x%08X a5=0x%08X lr=0x%08X\n",
                  calls, container, owner, a5, lr);
    DarkSwitchLog(line);
}

// telem-102: `sub_82106300` is called on the "not due" path only when owner flag bit21 is
// set, with f31 (the owner's scheduled time) in r4 and f12 (the decoder media time) in
// r5 -- both doubles passed by value in the low halves of the GPRs. It is the only place
// the two compared quantities become visible at once, so log them verbatim.
extern "C" void __imp__sub_82106300(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_82106300) {
    const uint64_t f31bits = ctx.r4.u64;
    const uint64_t f12bits = ctx.r5.u64;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_82106300(ctx, base);
    static uint32_t calls = 0;
    if (++calls > 40)
        return;
    double f31 = 0, f12 = 0;
    std::memcpy(&f31, &f31bits, 8);
    std::memcpy(&f12, &f12bits, 8);
    char line[192];
    std::snprintf(line, sizeof(line), "[VideoNd] #%u f31=%.9g f12=%.9g lr=0x%08X\n", calls, f31, f12,
                  lr);
    DarkSwitchLog(line);
}

// telem-95: the frame hand-off pair. `sub_8279D5D0` is the owner's "pull a decoded
// frame from the decoder" method (`sub_8279C928([owner+96],0)`), and
// `sub_8279D5E0` its return counterpart. Both are addressed only through the owner
// vtable, so the recompiler emits no direct call for either; overriding them shows
// whether the engine ever asks for a frame and from which caller.
extern "C" void __imp__sub_8279D5D0(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8279D5D0) {
    const uint32_t owner = ctx.r3.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_8279D5D0(ctx, base);
    const uint32_t frame = ctx.r3.u32;
    static uint32_t calls = 0;
    if (++calls > 16)
        return;
    char line[176];
    std::snprintf(line, sizeof(line), "[VideoAcq] #%u owner=0x%08X frame=0x%08X lr=0x%08X\n", calls,
                  owner, frame, lr);
    DarkSwitchLog(line);
}
extern "C" void __imp__sub_8279C928(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8279C928) {
    const uint32_t decoder = ctx.r3.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    const uint32_t idx =
        (decoder >= 0x80000000u && guestArenaSpan(decoder, 232)) ? loadBe32(base, decoder + 196) : 0;
    __imp__sub_8279C928(ctx, base);
    const uint32_t frame = ctx.r3.u32;
    static uint32_t calls = 0;
    if (++calls > 16)
        return;
    char line[176];
    std::snprintf(line, sizeof(line), "[VideoDeq] #%u dec=0x%08X idx=%u frame=0x%08X lr=0x%08X\n",
                  calls, decoder, idx, frame, lr);
    DarkSwitchLog(line);
}

// Triangle-list entry. r3 = BE16 index array, r4 = triangle count. This is the
// reference's submit point; the descriptor comes from context+16512 (or the
// default context+12480). Everything is read on entry, before the original
// clobbers the registers -- exactly as the reference's wrapper observes it.
extern "C" void __imp__sub_8225DBC8(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8225DBC8) {
    const uint32_t indices = ctx.r3.u32;
    const uint32_t triangles = ctx.r4.u32;
    const uint32_t lr = uint32_t(ctx.lr);

    if (triangles && triangles != 65535u && indices && lr) {
        uint32_t descriptor = loadBe32(base, kContext + 16512);
        if (!descriptor)
            descriptor = kContext + 12480;
        appendDraw(base, descriptor, indices, triangles);
    }

    __imp__sub_8225DBC8(ctx, base);
}

namespace DarkRecomp::Platform {
uint32_t guestVideoObserveCalls() {
    return gVideoObserveCalls;
}
uint32_t guestVideoFramesFound() {
    return gVideoFramesFound;
}
// telem-81: read owner+80 live instead of trusting the single selection-time
// sample. Returns the current frame pointer and bumps the update counter when it
// changes; the first non-zero value is also stamped into darkness.raw, because a
// frame that appears after the selection is the interesting case.
uint32_t guestVideoFrameWord() {
    if (!gVideoBase || !gVideoOwner || !guestArenaSpan(gVideoOwner + 80, 4))
        return 0;
    const uint32_t frame = loadBe32(gVideoBase, gVideoOwner + 80);
    if (frame != gVideoFrameWord) {
        gVideoFrameWord = frame;
        ++gVideoFrameUpdates;
        if (frame) {
            char line[192];
            uint32_t tsHigh = 0, tsLow = 0;
            if (guestArenaSpan(frame, 8)) {
                tsHigh = loadBe32(gVideoBase, frame);
                tsLow = loadBe32(gVideoBase, frame + 4);
            }
            std::snprintf(line, sizeof(line),
                          "[VideoFrame] owner=0x%08X frame=0x%08X ts=%08X%08X\n", gVideoOwner,
                          frame, tsHigh, tsLow);
            DarkSwitchRawLog(line);
        }
    }
    return frame;
}
uint32_t guestVideoFrameChanges() {
    return gVideoFrameUpdates;
}
} // namespace DarkRecomp::Platform

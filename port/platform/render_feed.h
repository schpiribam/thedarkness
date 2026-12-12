#pragma once

#include <cstdint>

// The seam between the guest draw observer (port/platform/*.cpp) and the
// Horizon renderer (port/platform/horizon/*.cpp).
//
// The observer decodes engine simple-mesh draws (float3 position + float2 uv +
// optional float4 colour) and accumulates them into a per-frame draw list. The
// renderer consumes the list and hands it to deko3d. Neither side sees the
// other's dependencies: this header is free of libnx and of deko3d, so it
// compiles into both the static library and the NRO.
//
// M3.1 started with a single copyright-text draw. telem-49 generalised the seam
// to a whole frame: a shared vertex/index pool plus an ordered list of draws,
// each with its own model-projection matrix and texture slot(s). telem-52 adds
// the reference's other two materials: the opaque colour-texture material and
// the YUV intro-video material, so a draw now carries a mode and (for video) a
// second texture slot. The observer appends draws during the guest frame and
// commits the list once per presented frame (feedCommitFrame), so the renderer
// always sees a complete frame rather than a partially accumulated one.

namespace DarkRecomp::Platform {

constexpr unsigned kFeedMaxDraws = 256;
constexpr unsigned kFeedMaxVertices = 16384;
constexpr unsigned kFeedMaxIndices = 49152;
constexpr unsigned kFeedMaxTextures = 4;
// Per-texture storage. Sized for one 720p R8 plane (1280*720) and one 512x512
// RGBA8 plane (512*512*4), the two largest single planes the feed carries.
constexpr unsigned kFeedMaxTextureBytes = 1024 * 1024;

// Which pixel shader replays the draw. Mirrors the reference's three engine
// fragment programs (renderer/d3d11/engine_preview.cpp).
enum : uint32_t {
    kFeedModeAlpha = 0, // one-byte coverage in .r, tinted by the vertex colour
    kFeedModeColor = 1, // RGBA8 sampled directly and multiplied by the colour
    kFeedModeVideo = 2, // Y (R8) in slot 0, chroma (RG8) in slot 2, YUV -> RGB
};

// Interleaved vertex: float3 position, float2 uv, float4 colour. The colour is
// already expanded from the guest D3DCOLOR (A,R,G,B) to linear RGBA in [0,1];
// uncoloured meshes carry 1,1,1,1.
struct FeedVertex {
    float pos[3];
    float uv[2];
    float color[4];
};

// One draw. `mvp` is the guest's model * projection (row-major, row-vector
// convention) so the vertex shader can do `mul(vec4(pos,1), mvp)`. `textureSlot`
// indexes the frame's texture table (or -1 when the draw has none); for a video
// draw `textureSlot2` is the chroma plane, otherwise -1.
struct FeedDraw {
    float mvp[16];
    uint32_t firstIndex;
    uint32_t indexCount;
    uint32_t vertexOffset;
    int32_t textureSlot;
    int32_t textureSlot2;
    uint32_t mode;
};

// One frame texture. `channels` selects the sampled format: 1 = R8, 2 = RG8,
// 4 = RGBA8. bytes = width * height * channels.
struct FeedTexture {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t bytes = 0;
    uint32_t channels = 0;
};

// A complete frame. The pools are shared by all draws; draw records index into
// them. Each texture's pixels live at texturePixels[slot].
struct FeedFrame {
    uint32_t drawCount = 0;
    uint32_t vertexCount = 0;
    uint32_t indexCount = 0;
    uint32_t textureCount = 0;
    FeedDraw draws[kFeedMaxDraws];
    FeedTexture textures[kFeedMaxTextures];
    FeedVertex vertices[kFeedMaxVertices];
    uint16_t indices[kFeedMaxIndices];
    uint8_t texturePixels[kFeedMaxTextures][kFeedMaxTextureBytes];
};

// Monotonic publish counter. It is odd while a frame is being written and rises
// by two per completed frame; zero until the first frame lands. A consumer that
// observes a change should copy and re-check, discarding a torn read.
uint32_t feedSequence();

// Copies the frame at `sequence` into `out`. Returns false when `sequence` is
// stale or the writer moved on mid-copy, in which case the caller retries with
// the freshest sequence.
bool feedRead(uint32_t sequence, FeedFrame& out);

// Publisher used by the guest draw observer. Not part of the renderer's view.
namespace FeedDetail {
void publishFrame(const FeedFrame& frame);
}

// Called once per presented guest frame, before the renderer draws: publishes
// everything the observer accumulated since the last call and resets staging.
void feedCommitFrame();

} // namespace DarkRecomp::Platform

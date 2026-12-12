// deko3d display path for the Horizon build.
//
// M3.0 scaffolded the display chain (default window, swapchain, per-frame
// command recording) with an animated clear colour. M3.1 rendered the engine's
// copyright text from a single decoded draw. This file now consumes a whole
// per-frame draw list (port/platform/render_feed.h): a shared vertex/index pool
// plus an ordered list of draws, each with its own model-projection matrix and
// texture slot. Port/platform/xbox_imports_render.cpp decodes the engine draws
// and publishes the list; this module sizes the deko3d pools, uploads the frame's
// textures, and replays the draws in order.
//
// The shaders are the reference's D3D11 HLSL translated to GLSL and embedded in
// the binary (port/platform/horizon/shaders, compiled by uam and objcopy at
// build time). The vertex layout and blend match the reference's
// engine_preview.cpp: float3 position + float2 uv + float4 colour, alpha blend,
// a row-major model-projection matrix, and a one-byte alpha font plane.
//
// Only libnx/deko3d live here; port/platform/*.cpp never sees either.

#include "host_render.h"

#include <switch.h>
#include <deko3d.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>

#include "dark_log.h"
#include "../host_runtime.h"
#include "../render_feed.h"

// Defined in port/platform/horizon/main.cpp. The raw channel writes
// darkness.raw immediately, so a stage marker survives a fault that happens
// before the RAM log is flushed.
void logRaw(const char* text);

// Reports the present sub-stage to the heartbeat's `pst` field (see main.cpp).
extern "C" void darkPresentStage(uint32_t stage);

// The GLSL is compiled to DKSH and embedded as raw binary objects by
// port/CMakeLists.txt; objcopy names the blob symbols after the file.
extern "C" const uint8_t _binary_text_vsh_dksh_start[];
extern "C" const uint8_t _binary_text_vsh_dksh_end[];
extern "C" const uint8_t _binary_text_fsh_dksh_start[];
extern "C" const uint8_t _binary_text_fsh_dksh_end[];
extern "C" const uint8_t _binary_color_fsh_dksh_start[];
extern "C" const uint8_t _binary_color_fsh_dksh_end[];
extern "C" const uint8_t _binary_video_fsh_dksh_start[];
extern "C" const uint8_t _binary_video_fsh_dksh_end[];

namespace DarkRecomp::Horizon {
namespace {

constexpr uint32_t kFbNum = 2;
constexpr uint32_t kFbWidth = 1280;
constexpr uint32_t kFbHeight = 720;
constexpr uint32_t kCmdMemSize = 64 * 1024;

constexpr uint32_t kMaxDraws = Platform::kFeedMaxDraws;
constexpr uint32_t kMaxVertices = Platform::kFeedMaxVertices;
constexpr uint32_t kMaxIndices = Platform::kFeedMaxIndices;
constexpr uint32_t kMaxTextures = Platform::kFeedMaxTextures;
constexpr uint32_t kMaxTextureBytes = Platform::kFeedMaxTextureBytes;
constexpr uint32_t kVertexStride = 36; // 3*4 + 2*4 + 4*4
// Image descriptor 0 is the 1x1 white fallback; 1..kMaxTextures are the frame's
// texture slots. The sampler set has a single shared descriptor.
constexpr uint32_t kImageDescCount = kMaxTextures + 1;

// telem-76: deko3d routes every internal allocation through the device's
// cbAlloc callback. telem-75 ended inside dk::detail::RaiseError called from
// Device::allocMem, i.e. an allocation was refused, but the abort carried only
// "DkResult_Fail" and no size. This wrapper keeps the default semantics
// (aligned_alloc/free) and logs each large request plus every failure together
// with the process memory budget, so the failing request is on the card.
size_t gDkTotalAllocated = 0;
uint32_t gDkAllocCount = 0;
uint32_t gDkAllocFailures = 0;

DkResult hostDkAlloc(void*, size_t alignment, size_t size, void** out) {
    if (!out)
        return DkResult_Fail;
    const size_t align = alignment ? alignment : 8;
    const size_t alignedSize = (size + align - 1) & ~(align - 1);
    void* mem = std::aligned_alloc(align, alignedSize ? alignedSize : align);
    if (!mem) {
        ++gDkAllocFailures;
        uint64_t used = 0, total = 0;
        svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[DkAlloc] FAIL align=%u size=%u total=%u count=%u fails=%u "
                      "memUsed=%llu memTotal=%llu\n",
                      unsigned(align), unsigned(size), unsigned(gDkTotalAllocated),
                      gDkAllocCount, gDkAllocFailures, (unsigned long long)used,
                      (unsigned long long)total);
        logRaw(line);
        return DkResult_OutOfMemory;
    }
    gDkTotalAllocated += alignedSize;
    ++gDkAllocCount;
    if (alignedSize >= (1u << 20)) {
        char line[160];
        std::snprintf(line, sizeof(line), "[DkAlloc] size=%u align=%u total=%u\n",
                      unsigned(alignedSize), unsigned(align), unsigned(gDkTotalAllocated));
        logRaw(line);
    }
    *out = mem;
    return DkResult_Success;
}

void hostDkFree(void*, void* mem) {
    std::free(mem);
}

DkDevice s_device = nullptr;
DkSwapchain s_swapchain = nullptr;
DkQueue s_queue = nullptr;
DkCmdBuf s_cmdBuf = nullptr;
DkMemBlock s_cmdMem = nullptr;
DkMemBlock s_fbMem = nullptr;
DkImage s_framebuffers[kFbNum] = {};
bool s_ready = false;

// telem-77: only one host thread may be inside deko3d's queue at a time. The
// queue/swapchain is not thread-safe, and telem-76 aborted right when the WMV
// start path resumed its workers, which is exactly when a second guest thread
// could start flipping frames. The flag both detects that and keeps the render
// thread from corrupting the display chain: a second caller logs and returns.
std::atomic_flag s_presentBusy = ATOMIC_FLAG_INIT;
uint32_t s_presentOwner = 0;

// Static graphics objects, built once in renderInit.
DkMemBlock s_codeMem = nullptr;
DkShader s_vsh = {};
DkShader s_fshAlpha = {};
DkShader s_fshColor = {};
DkShader s_fshVideo = {};
DkMemBlock s_dataMem = nullptr;
uint32_t s_uniformOff = 0;
uint32_t s_vertexOff = 0;
uint32_t s_indexOff = 0;
uint32_t s_imageDescOff = 0;
uint32_t s_samplerDescOff = 0;
DkSampler s_sampler = {};

// CPU-visible staging for the frame's textures. Image blocks cannot be
// CPU-mapped, so texels are written here and moved into each image with a GPU
// copy. Slot s occupies [s*kMaxTextureBytes, (s+1)*kMaxTextureBytes).
DkMemBlock s_texStageMem = nullptr;

// White fallback image (descriptor 0) for draws without a texture.
DkMemBlock s_whiteMem = nullptr;
DkImage s_whiteImage = {};

// Per-slot font/UI textures. Recreated when the published extent or channel
// count changes.
DkMemBlock s_texMem[kMaxTextures] = {};
DkImage s_texture[kMaxTextures] = {};
uint32_t s_texWidth[kMaxTextures] = {};
uint32_t s_texHeight[kMaxTextures] = {};
uint32_t s_texChannels[kMaxTextures] = {};

// Consumer state: the freshest frame the observer published and its sequence.
Platform::FeedFrame s_frame;
uint32_t s_feedSeq = 0;
bool s_haveFrame = false;
bool s_loggedFirstFrame = false;
uint32_t s_framesDrawn = 0;

uint32_t alignUp(uint32_t value, uint32_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

// Every deko3d memblock creates an NvMap, and nvMapCreate rejects any size that
// is not page-aligned (size & 0xfff must be zero; see libnx map.c). The block's
// CPU address is page-aligned by allocMem. Code blocks are additionally fixed-
// mapped inside a GPU big-page window, so round those up to the big page size.
uint32_t blockSize(uint32_t size) {
    return alignUp(size, DK_MEMBLOCK_ALIGNMENT);
}

uint32_t codeBlockSize(uint32_t size) {
    return alignUp(size, 0x10000); // GPU big page
}

bool loadShader(DkShader* shader, const uint8_t* begin, const uint8_t* end, uint32_t* offset) {
    const uint32_t size = uint32_t(end - begin);
    const uint32_t codeOffset = alignUp(*offset, DK_SHADER_CODE_ALIGNMENT);
    std::memcpy(static_cast<uint8_t*>(dkMemBlockGetCpuAddr(s_codeMem)) + codeOffset, begin, size);
    DkShaderMaker maker;
    dkShaderMakerDefaults(&maker, s_codeMem, codeOffset);
    dkShaderInitialize(shader, &maker);
    *offset = codeOffset + size;
    return true;
}

// Raw-marked wrapper: dkMemBlockCreate aborts the process on failure, so the
// marker must be written *before* the call. The last "create" line in
// darkness.raw names the failing block and its exact size/flags.
DkMemBlock createBlock(const char* tag, DkMemBlockMaker* maker) {
    char line[128];
    std::snprintf(line, sizeof(line), "[Render] create %s size=%u flags=0x%x\n", tag, maker->size,
                  maker->flags);
    logRaw(line);
    return dkMemBlockCreate(maker);
}

// Maps a feed channel count to the deko3d image format the sampler reads.
DkImageFormat imageFormat(uint32_t channels) {
    if (channels == 1)
        return DkImageFormat_R8_Unorm;
    if (channels == 2)
        return DkImageFormat_RG8_Unorm;
    return DkImageFormat_RGBA8_Unorm;
}

// Creates (or recreates) slot `slot`'s image to the given extent and channel
// count. Block-linear layout: pixels never arrive from the CPU, the descriptor
// carries the tiling to the sampler.
bool ensureTextureImage(uint32_t slot, uint32_t width, uint32_t height, uint32_t channels) {
    if (slot >= kMaxTextures || !channels)
        return false;
    if (s_texMem[slot] && width == s_texWidth[slot] && height == s_texHeight[slot] &&
        channels == s_texChannels[slot])
        return true;
    if (s_texMem[slot]) {
        dkMemBlockDestroy(s_texMem[slot]);
        s_texMem[slot] = nullptr;
    }

    DkImageLayoutMaker layoutMaker;
    dkImageLayoutMakerDefaults(&layoutMaker, s_device);
    layoutMaker.format = imageFormat(channels);
    layoutMaker.dimensions[0] = width;
    layoutMaker.dimensions[1] = height;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &layoutMaker);

    const uint32_t size =
        blockSize(alignUp(uint32_t(dkImageLayoutGetSize(&layout)), dkImageLayoutGetAlignment(&layout)));
    if (!size)
        return false;
    DkMemBlockMaker memBlockMaker;
    dkMemBlockMakerDefaults(&memBlockMaker, s_device, size);
    memBlockMaker.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    s_texMem[slot] = createBlock("tex", &memBlockMaker);
    if (!s_texMem[slot])
        return false;
    dkImageInitialize(&s_texture[slot], &layout, s_texMem[slot], 0);
    s_texWidth[slot] = width;
    s_texHeight[slot] = height;
    s_texChannels[slot] = channels;
    return true;
}

// Records the GPU copies that move the frame's texture pixels into each slot's
// image. Called once per frame, after dkCmdBufClear.
void uploadFrameTextures(const Platform::FeedFrame& frame) {
    for (uint32_t slot = 0; slot < frame.textureCount && slot < kMaxTextures; ++slot) {
        const uint32_t width = frame.textures[slot].width;
        const uint32_t height = frame.textures[slot].height;
        const uint32_t channels = frame.textures[slot].channels;
        const uint32_t bytes = frame.textures[slot].bytes;
        const uint64_t rowBytes = uint64_t(width) * channels;
        if (!width || !height || !channels || !bytes || bytes != rowBytes * height ||
            rowBytes * height > kMaxTextureBytes)
            continue;
        if (!ensureTextureImage(slot, width, height, channels))
            continue;

        auto* stage = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(s_texStageMem)) +
                      uint64_t(slot) * kMaxTextureBytes;
        const uint8_t* source = frame.texturePixels[slot];
        for (uint32_t y = 0; y < height; ++y)
            std::memcpy(stage + uint64_t(y) * rowBytes, source + uint64_t(y) * rowBytes,
                        size_t(rowBytes));

        DkImageView copyView;
        dkImageViewDefaults(&copyView, &s_texture[slot]);
        DkCopyBuf src = {};
        src.addr = dkMemBlockGetGpuAddr(s_texStageMem) + uint64_t(slot) * kMaxTextureBytes;
        src.rowLength = 0;   // rows packed at the rect width
        src.imageHeight = 0;
        const DkImageRect rect = {0, 0, 0, width, height, 1};
        dkCmdBufCopyBufferToImage(s_cmdBuf, &src, &copyView, &rect, 0);
    }
}

// Pushes the image descriptors (0 = white, 1+slot = the frame's textures) and
// the shared sampler descriptor, then binds both descriptor sets. Rebuilt every
// frame: cheap, and it keeps every handle a draw may reference valid.
void updateDescriptors(const Platform::FeedFrame& frame) {
    DkImageView whiteView;
    dkImageViewDefaults(&whiteView, &s_whiteImage);
    DkImageDescriptor whiteDesc;
    dkImageDescriptorInitialize(&whiteDesc, &whiteView, false, false);
    dkCmdBufPushData(s_cmdBuf, dkMemBlockGetGpuAddr(s_dataMem) + s_imageDescOff, &whiteDesc,
                     sizeof(whiteDesc));

    for (uint32_t slot = 0; slot < kMaxTextures; ++slot) {
        const DkImage* image = (slot < frame.textureCount && s_texMem[slot]) ? &s_texture[slot]
                                                                             : &s_whiteImage;
        DkImageView view;
        dkImageViewDefaults(&view, image);
        DkImageDescriptor descriptor;
        dkImageDescriptorInitialize(&descriptor, &view, false, false);
        dkCmdBufPushData(s_cmdBuf,
                         dkMemBlockGetGpuAddr(s_dataMem) + s_imageDescOff +
                             uint64_t(slot + 1) * DK_IMAGE_DESCRIPTOR_ALIGNMENT,
                         &descriptor, sizeof(descriptor));
    }

    DkSamplerDescriptor samplerDescriptor;
    dkSamplerDescriptorInitialize(&samplerDescriptor, &s_sampler);
    dkCmdBufPushData(s_cmdBuf, dkMemBlockGetGpuAddr(s_dataMem) + s_samplerDescOff,
                     &samplerDescriptor, sizeof(samplerDescriptor));

    dkCmdBufBindImageDescriptorSet(s_cmdBuf, dkMemBlockGetGpuAddr(s_dataMem) + s_imageDescOff,
                                   kImageDescCount);
    dkCmdBufBindSamplerDescriptorSet(s_cmdBuf, dkMemBlockGetGpuAddr(s_dataMem) + s_samplerDescOff, 1);
}

// Records the draws in submission order. Assumes the render target, viewport and
// scissor are already bound and cleared. Each draw selects its fragment shader,
// blend mode and texture(s) from the feed's mode.
void drawFrame(const Platform::FeedFrame& frame) {
    DkColorState colorState;
    dkColorStateDefaults(&colorState);
    dkColorStateSetBlendEnable(&colorState, 0, true);
    DkColorWriteState colorWriteState;
    dkColorWriteStateDefaults(&colorWriteState);
    DkRasterizerState rasterizerState;
    dkRasterizerStateDefaults(&rasterizerState);
    // The guest's index winding follows D3D's CW front face; disable culling for
    // bring-up so a winding mismatch cannot silently hide geometry.
    rasterizerState.cullMode = DkFace_None;
    rasterizerState.frontFace = DkFrontFace_CW;
    dkCmdBufBindColorState(s_cmdBuf, &colorState);
    dkCmdBufBindColorWriteState(s_cmdBuf, &colorWriteState);
    dkCmdBufBindRasterizerState(s_cmdBuf, &rasterizerState);

    // The text material blends by coverage; the opaque colour and video
    // materials use ONE/ZERO (the video shader deliberately writes alpha 0).
    DkBlendState blendAlpha, blendOpaque;
    dkBlendStateDefaults(&blendAlpha);
    dkBlendStateSetFactors(&blendAlpha, DkBlendFactor_SrcAlpha, DkBlendFactor_InvSrcAlpha,
                           DkBlendFactor_One, DkBlendFactor_Zero);
    dkBlendStateDefaults(&blendOpaque);

    const DkVtxAttribState attribs[] = {
        DkVtxAttribState{0, 0, 0, DkVtxAttribSize_3x32, DkVtxAttribType_Float, 0},
        DkVtxAttribState{0, 0, 12, DkVtxAttribSize_2x32, DkVtxAttribType_Float, 0},
        DkVtxAttribState{0, 0, 20, DkVtxAttribSize_4x32, DkVtxAttribType_Float, 0},
    };
    const DkVtxBufferState buffers[] = {DkVtxBufferState{kVertexStride, 0}};
    dkCmdBufBindVtxBuffer(s_cmdBuf, 0, dkMemBlockGetGpuAddr(s_dataMem) + s_vertexOff,
                          kMaxVertices * kVertexStride);
    dkCmdBufBindVtxAttribState(s_cmdBuf, attribs, 3);
    dkCmdBufBindVtxBufferState(s_cmdBuf, buffers, 1);
    dkCmdBufBindIdxBuffer(s_cmdBuf, DkIdxFormat_Uint16, dkMemBlockGetGpuAddr(s_dataMem) + s_indexOff);

    for (uint32_t i = 0; i < frame.drawCount; ++i) {
        const Platform::FeedDraw& draw = frame.draws[i];
        if (!draw.indexCount)
            continue;
        const bool video = draw.mode == Platform::kFeedModeVideo;
        const DkShader* shaders[2] = {&s_vsh,
                                      video ? &s_fshVideo
                                            : (draw.mode == Platform::kFeedModeColor ? &s_fshColor
                                                                                     : &s_fshAlpha)};
        dkCmdBufBindShaders(s_cmdBuf, DkStageFlag_GraphicsMask, shaders, 2);
        dkCmdBufBindBlendStates(s_cmdBuf, 0, draw.mode == Platform::kFeedModeAlpha ? &blendAlpha
                                                                                  : &blendOpaque,
                                1);

        const uint32_t uniformOff = s_uniformOff + i * DK_UNIFORM_BUF_ALIGNMENT;
        dkCmdBufPushConstants(s_cmdBuf, dkMemBlockGetGpuAddr(s_dataMem) + uniformOff,
                              DK_UNIFORM_BUF_ALIGNMENT, 0, sizeof(draw.mvp), draw.mvp);
        dkCmdBufBindUniformBuffer(s_cmdBuf, DkStage_Vertex, 0,
                                  dkMemBlockGetGpuAddr(s_dataMem) + uniformOff,
                                  DK_UNIFORM_BUF_ALIGNMENT);

        DkResHandle handles[2];
        handles[0] = dkMakeTextureHandle(draw.textureSlot >= 0 ? uint32_t(draw.textureSlot) + 1 : 0, 0);
        uint32_t handleCount = 1;
        if (video) {
            handles[1] =
                dkMakeTextureHandle(draw.textureSlot2 >= 0 ? uint32_t(draw.textureSlot2) + 1 : 0, 0);
            handleCount = 2;
        }
        dkCmdBufBindTextures(s_cmdBuf, DkStage_Fragment, 0, handles, handleCount);
        dkCmdBufDrawIndexed(s_cmdBuf, DkPrimitive_Triangles, draw.indexCount, 1, draw.firstIndex,
                            int32_t(draw.vertexOffset), 0);
    }
}

} // namespace

bool renderInit() {
    if (s_ready)
        return true;

    DkDeviceMaker deviceMaker;
    dkDeviceMakerDefaults(&deviceMaker);
    deviceMaker.cbAlloc = hostDkAlloc;
    deviceMaker.cbFree = hostDkFree;
    s_device = dkDeviceCreate(&deviceMaker);
    if (!s_device) {
        DarkSwitchLog("[Render] deko3d device creation failed; staying on the text console\n");
        return false;
    }
    logRaw("[Render] device ok\n");

    // Framebuffer images. HwCompression is left off: it is an optimisation the
    // scaffold does not need and that a later decoder can add deliberately.
    DkImageLayoutMaker layoutMaker;
    dkImageLayoutMakerDefaults(&layoutMaker, s_device);
    layoutMaker.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent;
    layoutMaker.format = DkImageFormat_RGBA8_Unorm;
    layoutMaker.dimensions[0] = kFbWidth;
    layoutMaker.dimensions[1] = kFbHeight;

    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &layoutMaker);

    uint32_t imageSize = dkImageLayoutGetSize(&layout);
    const uint32_t imageAlign = dkImageLayoutGetAlignment(&layout);
    imageSize = alignUp(imageSize, imageAlign);

    DkMemBlockMaker memBlockMaker;
    dkMemBlockMakerDefaults(&memBlockMaker, s_device, blockSize(kFbNum * imageSize));
    memBlockMaker.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    s_fbMem = createBlock("fb(image)", &memBlockMaker);

    DkImage const* swapchainImages[kFbNum];
    for (uint32_t i = 0; i < kFbNum; ++i) {
        swapchainImages[i] = &s_framebuffers[i];
        dkImageInitialize(&s_framebuffers[i], &layout, s_fbMem, i * imageSize);
    }

    logRaw("[Render] create swapchain\n");
    DkSwapchainMaker swapchainMaker;
    dkSwapchainMakerDefaults(&swapchainMaker, s_device, nwindowGetDefault(), swapchainImages, kFbNum);
    s_swapchain = dkSwapchainCreate(&swapchainMaker);
    logRaw(s_swapchain ? "[Render]   swapchain ok\n" : "[Render]   swapchain null\n");

    // Command buffer and its backing memory.
    dkMemBlockMakerDefaults(&memBlockMaker, s_device, blockSize(kCmdMemSize));
    memBlockMaker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    s_cmdMem = createBlock("cmd", &memBlockMaker);

    logRaw("[Render] create cmdbuf\n");
    DkCmdBufMaker cmdBufMaker;
    dkCmdBufMakerDefaults(&cmdBufMaker, s_device);
    s_cmdBuf = dkCmdBufCreate(&cmdBufMaker);
    dkCmdBufAddMemory(s_cmdBuf, s_cmdMem, 0, kCmdMemSize);

    logRaw("[Render] create queue\n");
    DkQueueMaker queueMaker;
    dkQueueMakerDefaults(&queueMaker, s_device);
    queueMaker.flags = DkQueueFlags_Graphics;
    s_queue = dkQueueCreate(&queueMaker);
    logRaw(s_queue ? "[Render]   queue ok\n" : "[Render]   queue null\n");

    if (!s_swapchain || !s_cmdBuf || !s_queue) {
        DarkSwitchLog("[Render] deko3d object creation failed; staying on the text console\n");
        return false;
    }

    // Shader code memory. All modules live in one block; each is aligned to
    // DK_SHADER_CODE_ALIGNMENT as the loader above requires.
    const uint32_t vshSize = uint32_t(_binary_text_vsh_dksh_end - _binary_text_vsh_dksh_start);
    const uint32_t fshSize = uint32_t(_binary_text_fsh_dksh_end - _binary_text_fsh_dksh_start);
    const uint32_t colorSize = uint32_t(_binary_color_fsh_dksh_end - _binary_color_fsh_dksh_start);
    const uint32_t videoSize = uint32_t(_binary_video_fsh_dksh_end - _binary_video_fsh_dksh_start);
    {
        char line[160];
        std::snprintf(line, sizeof(line), "[Render] shader sizes vsh=%u text=%u color=%u video=%u\n",
                      vshSize, fshSize, colorSize, videoSize);
        logRaw(line);
    }
    dkMemBlockMakerDefaults(
        &memBlockMaker, s_device,
        codeBlockSize(alignUp(vshSize, DK_SHADER_CODE_ALIGNMENT) +
                      alignUp(fshSize, DK_SHADER_CODE_ALIGNMENT) +
                      alignUp(colorSize, DK_SHADER_CODE_ALIGNMENT) +
                      alignUp(videoSize, DK_SHADER_CODE_ALIGNMENT)));
    memBlockMaker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
    s_codeMem = createBlock("code", &memBlockMaker);
    uint32_t codeOffset = 0;
    loadShader(&s_vsh, _binary_text_vsh_dksh_start, _binary_text_vsh_dksh_end, &codeOffset);
    loadShader(&s_fshAlpha, _binary_text_fsh_dksh_start, _binary_text_fsh_dksh_end, &codeOffset);
    loadShader(&s_fshColor, _binary_color_fsh_dksh_start, _binary_color_fsh_dksh_end, &codeOffset);
    loadShader(&s_fshVideo, _binary_video_fsh_dksh_start, _binary_video_fsh_dksh_end, &codeOffset);

    // Dynamic data: per-draw uniforms, the shared vertex/index pools, the image
    // and sampler descriptor sets. One block, fixed offsets.
    s_uniformOff = 0;
    s_vertexOff = alignUp(s_uniformOff + kMaxDraws * DK_UNIFORM_BUF_ALIGNMENT, 64);
    s_indexOff = alignUp(s_vertexOff + kMaxVertices * kVertexStride, 64);
    s_imageDescOff = alignUp(s_indexOff + kMaxIndices * 2, DK_IMAGE_DESCRIPTOR_ALIGNMENT);
    s_samplerDescOff =
        alignUp(s_imageDescOff + kImageDescCount * DK_IMAGE_DESCRIPTOR_ALIGNMENT,
                DK_SAMPLER_DESCRIPTOR_ALIGNMENT);
    const uint32_t dataSize = s_samplerDescOff + DK_SAMPLER_DESCRIPTOR_ALIGNMENT;
    dkMemBlockMakerDefaults(&memBlockMaker, s_device, blockSize(dataSize));
    memBlockMaker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    s_dataMem = createBlock("data", &memBlockMaker);

    // CPU staging for the frame's texture pixels.
    dkMemBlockMakerDefaults(&memBlockMaker, s_device, blockSize(kMaxTextures * kMaxTextureBytes));
    memBlockMaker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    s_texStageMem = createBlock("texstage", &memBlockMaker);

    dkSamplerDefaults(&s_sampler);
    s_sampler.minFilter = DkFilter_Linear;
    s_sampler.magFilter = DkFilter_Linear;
    s_sampler.mipFilter = DkMipFilter_None;
    s_sampler.wrapMode[0] = DkWrapMode_ClampToEdge;
    s_sampler.wrapMode[1] = DkWrapMode_ClampToEdge;
    s_sampler.wrapMode[2] = DkWrapMode_ClampToEdge;

    // The 1x1 white fallback image (descriptor 0), uploaded once now.
    {
        DkImageLayoutMaker whiteLayoutMaker;
        dkImageLayoutMakerDefaults(&whiteLayoutMaker, s_device);
        whiteLayoutMaker.format = DkImageFormat_R8_Unorm;
        whiteLayoutMaker.dimensions[0] = 1;
        whiteLayoutMaker.dimensions[1] = 1;
        DkImageLayout whiteLayout;
        dkImageLayoutInitialize(&whiteLayout, &whiteLayoutMaker);
        const uint32_t whiteSize = blockSize(
            alignUp(uint32_t(dkImageLayoutGetSize(&whiteLayout)), dkImageLayoutGetAlignment(&whiteLayout)));
        dkMemBlockMakerDefaults(&memBlockMaker, s_device, whiteSize);
        memBlockMaker.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        s_whiteMem = createBlock("white(image)", &memBlockMaker);
        dkImageInitialize(&s_whiteImage, &whiteLayout, s_whiteMem, 0);

        auto* stage = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(s_texStageMem));
        stage[0] = 255;
        dkCmdBufClear(s_cmdBuf);
        DkImageView whiteView;
        dkImageViewDefaults(&whiteView, &s_whiteImage);
        DkCopyBuf src = {};
        src.addr = dkMemBlockGetGpuAddr(s_texStageMem);
        src.rowLength = 0;
        src.imageHeight = 0;
        const DkImageRect rect = {0, 0, 0, 1, 1, 1};
        dkCmdBufCopyBufferToImage(s_cmdBuf, &src, &whiteView, &rect, 0);
        dkQueueSubmitCommands(s_queue, dkCmdBufFinishList(s_cmdBuf));
        dkQueueWaitIdle(s_queue);
    }

    s_ready = true;
    char line[160];
    std::snprintf(line, sizeof(line), "[Render] deko3d up: %ux%u, %u framebuffers, shaders vsh=%u fsh=%u\n",
                  kFbWidth, kFbHeight, kFbNum, vshSize, fshSize);
    DarkSwitchLog(line);
    return true;
}

static void renderPresentOnce(uint32_t frame) {
    if (!s_ready)
        return;

    // Take the freshest consistent snapshot of what the observer published. The
    // reader copies into a static scratch: a FeedFrame is ~1.7 MiB and must not
    // sit on the guest thread's stack.
    const uint32_t seq = Platform::feedSequence();
    if (seq != 0 && seq != s_feedSeq) {
        if (Platform::feedRead(seq, s_frame)) {
            s_feedSeq = seq;
            s_haveFrame = true;
        }
    }

    // Blocks until a framebuffer is free; this also paces the loop to the
    // swapchain once the guest presents faster than the display drains.
    const int slot = dkQueueAcquireImage(s_queue, s_swapchain);
    if (slot < 0 || slot >= int(kFbNum)) {
        char marker[96];
        std::snprintf(marker, sizeof(marker), "[Render] acquire bad slot=%d\n", slot);
        logRaw(marker);
        DarkSwitchLog(marker);
        return;
    }
    darkPresentStage(3);

    dkCmdBufClear(s_cmdBuf);

    DkImageView view;
    dkImageViewDefaults(&view, &s_framebuffers[slot]);
    dkCmdBufBindRenderTarget(s_cmdBuf, &view, nullptr);

    const DkViewport viewport = {0.0f, 0.0f, float(kFbWidth), float(kFbHeight), 0.0f, 1.0f};
    const DkScissor scissor = {0, 0, kFbWidth, kFbHeight};
    dkCmdBufSetViewports(s_cmdBuf, 0, &viewport, 1);
    dkCmdBufSetScissors(s_cmdBuf, 0, &scissor, 1);

    const bool haveDraws = s_haveFrame && s_frame.drawCount && s_frame.indexCount;
    // telem-56: log every transition between "engine draws present" and "empty
    // frame" (the fallback animated clear, which reads as a coloured screen). This
    // names the exact frame the draw list goes empty/returns and how much the
    // observer published, so the coloured screen is never guessed at.
    static int s_lastHadDraws = -1;
    if (int(haveDraws) != s_lastHadDraws) {
        s_lastHadDraws = int(haveDraws);
        char line[160];
        std::snprintf(line, sizeof(line),
                      "[Render] drawstate frame=%u have=%d draws=%u idx=%u verts=%u tex=%u\n", frame,
                      int(s_haveFrame), s_frame.drawCount, s_frame.indexCount, s_frame.vertexCount,
                      s_frame.textureCount);
        DarkSwitchLog(line);
        logRaw(line);
    }

    if (haveDraws) {
        // The engine's own frame owns the screen: black background, then its
        // draws in submission order.
        dkCmdBufClearColorFloat(s_cmdBuf, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
        std::memcpy(static_cast<uint8_t*>(dkMemBlockGetCpuAddr(s_dataMem)) + s_vertexOff,
                    s_frame.vertices, s_frame.vertexCount * uint64_t(kVertexStride));
        std::memcpy(static_cast<uint8_t*>(dkMemBlockGetCpuAddr(s_dataMem)) + s_indexOff, s_frame.indices,
                    s_frame.indexCount * 2);
        uploadFrameTextures(s_frame);
        updateDescriptors(s_frame);
        drawFrame(s_frame);

        if (!s_loggedFirstFrame) {
            s_loggedFirstFrame = true;
            char line[160];
            std::snprintf(line, sizeof(line),
                          "[Render] first frame: %u draws, %u vertices, %u indices, %u textures\n",
                          s_frame.drawCount, s_frame.vertexCount, s_frame.indexCount,
                          s_frame.textureCount);
            DarkSwitchLog(line);
            logRaw(line);
        }
        ++s_framesDrawn;
    } else {
        // No engine draw yet: keep the unmistakable drift so a static screen
        // still reads as "not presenting".
        const float t = float(frame & 0x1FF) / 511.0f;
        dkCmdBufClearColorFloat(s_cmdBuf, 0, DkColorMask_RGBA, t, 1.0f - t, 0.45f, 1.0f);
    }

    const DkCmdList list = dkCmdBufFinishList(s_cmdBuf);
    dkQueueSubmitCommands(s_queue, list);
    darkPresentStage(4);
    dkQueuePresentImage(s_queue, s_swapchain, slot);
    darkPresentStage(5);
}

// telem-77/78: see s_presentBusy. Guest flips arrive from two guest threads
// once the WMV workers run (telem-77: tid 5589 the frame loop, tid 5643 the
// video thread), and deko3d's queue is single-threaded. telem-77 *dropped* the
// second caller; the run then stopped presenting and froze. telem-78 waits for
// the owner instead, so every flip is still served, and reports the wait.
void renderPresent(uint32_t frame) {
    if (!s_ready)
        return;
    const uint32_t tid = DarkRecomp::Platform::hostCurrentThreadId();
    static uint32_t lastTid = 0;
    if (tid != lastTid) {
        char line[128];
        std::snprintf(line, sizeof(line), "[Present] thread tid=%u prev=%u frame=%u\n", tid,
                      lastTid, frame);
        logRaw(line);
        lastTid = tid;
    }
    uint32_t waitedMs = 0;
    bool reported = false;
    while (s_presentBusy.test_and_set(std::memory_order_acquire)) {
        if (!reported) {
            reported = true;
            char line[128];
            std::snprintf(line, sizeof(line), "[Present] wait tid=%u owner=%u frame=%u\n", tid,
                          s_presentOwner, frame);
            logRaw(line);
        }
        svcSleepThread(200000ull); // 200 us
        waitedMs += 1;
        if ((waitedMs % 10000) == 0) {
            char line[128];
            std::snprintf(line, sizeof(line), "[Present] still waiting tid=%u owner=%u frame=%u s=%u\n",
                          tid, s_presentOwner, frame, waitedMs / 5000);
            logRaw(line);
        }
    }
    s_presentOwner = tid;
    renderPresentOnce(frame);
    s_presentBusy.clear(std::memory_order_release);
}

void renderShutdown() {
    if (!s_ready)
        return;
    dkQueueWaitIdle(s_queue);
    dkQueueDestroy(s_queue);
    dkCmdBufDestroy(s_cmdBuf);
    dkMemBlockDestroy(s_cmdMem);
    for (uint32_t i = 0; i < kMaxTextures; ++i)
        if (s_texMem[i])
            dkMemBlockDestroy(s_texMem[i]);
    dkMemBlockDestroy(s_texStageMem);
    dkMemBlockDestroy(s_whiteMem);
    dkMemBlockDestroy(s_dataMem);
    dkMemBlockDestroy(s_codeMem);
    dkSwapchainDestroy(s_swapchain);
    dkMemBlockDestroy(s_fbMem);
    dkDeviceDestroy(s_device);
    s_ready = false;
}

} // namespace DarkRecomp::Horizon

#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <memory>

#ifdef NXUI_BACKEND_DEKO3D
#include <deko3d.hpp>
#include <malloc.h>
#include <switch.h>
#else
// SDL2 backend — forward declare what we need
struct SDL_Window;
struct SDL_Renderer;
struct SDL_Texture;
#include <switch.h>
#endif

namespace nxui {

#ifdef NXUI_BACKEND_DEKO3D
inline constexpr uint32_t kGpuAlign = DK_MEMBLOCK_ALIGNMENT;   // 0x1000

struct GpuPool {
    dk::UniqueMemBlock block;
    void*    ownedStorage = nullptr;
    uint32_t size  = 0;
    uint32_t used  = 0;
    void*    cpuBase = nullptr;
    DkGpuAddr gpuBase = 0;

    GpuPool() = default;
    ~GpuPool() { reset(); }
    GpuPool(const GpuPool&) = delete;
    GpuPool& operator=(const GpuPool&) = delete;
    GpuPool(GpuPool&& o) noexcept
        : block(std::move(o.block))
        , ownedStorage(o.ownedStorage)
        , size(o.size), used(o.used)
        , cpuBase(o.cpuBase), gpuBase(o.gpuBase) {
        o.ownedStorage = nullptr;
        o.size = o.used = 0;
        o.cpuBase = nullptr;
        o.gpuBase = 0;
    }
    GpuPool& operator=(GpuPool&& o) noexcept {
        if (this != &o) {
            reset();
            block = std::move(o.block);
            ownedStorage = o.ownedStorage;
            size = o.size;
            used = o.used;
            cpuBase = o.cpuBase;
            gpuBase = o.gpuBase;
            o.ownedStorage = nullptr;
            o.size = o.used = 0;
            o.cpuBase = nullptr;
            o.gpuBase = 0;
        }
        return *this;
    }

    void reset() noexcept {
        // Destroy dk::MemBlock (nvAddressSpaceUnmap + nvMapClose) BEFORE freeing backing RAM!
        block = {};
        if (ownedStorage) {
            std::free(ownedStorage);
            ownedStorage = nullptr;
        }
        size = 0;
        used = 0;
        cpuBase = nullptr;
        gpuBase = 0;
    }

    bool create(dk::Device dev, uint32_t sz, uint32_t flags) {
        reset();
        if (sz == 0 || sz > UINT32_MAX - (kGpuAlign - 1)) return false;
        const uint32_t aligned = (sz + kGpuAlign - 1) & ~(kGpuAlign - 1);
        // Allocate backing RAM ourselves via memalign and hand it to setStorage()
        // so OOM returns false cleanly instead of deko3d's svcBreak(2359-0003)!
        void* mem = ::memalign(kGpuAlign, aligned);
        if (!mem) return false;
        block = dk::MemBlockMaker{dev, aligned}.setFlags(flags).setStorage(mem).create();
        if (!block) {
            std::free(mem);
            return false;
        }
        ownedStorage = mem;
        size = aligned;
        if (flags & DkMemBlockFlags_CpuUncached)
            cpuBase = block.getCpuAddr();
        gpuBase = block.getGpuAddr();
        used = 0;
        return true;
    }

    uint32_t alloc(uint32_t bytes, uint32_t align = 256) {
        uint32_t off = (used + align - 1) & ~(align - 1);
        if (off + bytes > size) return UINT32_MAX;
        used = off + bytes;
        return off;
    }

    DkGpuAddr gpuAddr(uint32_t off = 0) const { return gpuBase + off; }
    void*     cpuAddr(uint32_t off = 0) const { return (uint8_t*)cpuBase + off; }
};
#endif // NXUI_BACKEND_DEKO3D

class GpuDevice {
public:
    static constexpr int FB_WIDTH  = 1280;
    static constexpr int FB_HEIGHT = 720;
    static constexpr int NUM_FB    = 2;

    static constexpr int MAX_TEXTURES   = 2048;
    static constexpr int MAX_SAMPLERS   = 16;
    static constexpr int MAX_VERTICES   = 32768;
    static constexpr int VTX_BUF_SIZE   = MAX_VERTICES * 56;
    static constexpr int IDX_BUF_SIZE   = 256;
    static constexpr int VS_UBO_SIZE    = 256;
    static constexpr int FS_UBO_SIZE    = 256;
    static constexpr int FS_UBO_RING    = 512;
    static constexpr int CMD_BUF_SIZE   = 256 * 1024;
    static constexpr int CODE_POOL_SIZE = 256 * 1024;

    bool initialize();
    void shutdown();

    int  beginFrame();
    void endFrame();
    void abortFrame();
    bool isFrameActive() const { return m_frameActive; }
    void waitIdle();

    /// Present every `interval` vblanks (1 = 60 Hz, 2 = a steady 30 Hz for an
    /// idle UI). Free when unchanged; kept across swapchain rebuilds.
    void setSwapInterval(uint32_t interval);
    uint32_t swapInterval() const { return m_swapInterval; }

    /// Rebuild the deko3d swapchain after a console sleep. The vi layer's
    /// buffer queue goes stale across sleep and PresentQueue::acquireImage()
    /// blocks forever; dropping and re-creating the swapchain re-establishes it
    /// so the first frame after wake can be presented again.
    void recreateSwapchain();

    /// Close and re-open the default NWindow (same managed layer id), then
    /// rebuild the swapchain. Used once when a Frame Tap viewer connects so
    /// setPreallocatedBuffer / queueBuffer go through FT's vi mitm (registered
    /// ~30s after boot, after SwitchU's first window was already open).
    void remountDisplayForCaptureMitm();

    /// Copy the most recently presented framebuffer into tightly-packed RGBA8.
    /// When halfRes is true, downsamples to FB_WIDTH/2 x FB_HEIGHT/2 via the
    /// existing offscreen target. Must be called outside beginFrame/endFrame
    /// (e.g. from Activity::onAfterPresent).
    bool downloadFramebufferRgba(std::vector<uint8_t>& outRgba,
                                 int& outW, int& outH,
                                 bool halfRes = true);

    int  width()  const { return FB_WIDTH; }
    int  height() const { return FB_HEIGHT; }

    // Native 1080p Docked Mode (nwindowSetCrop dynamic presentation — 0 swapchain teardown, 0% handheld impact!)
    static void setDocked1080pAllowed(bool allow) { s_docked1080pAllowed = allow; }
    static bool docked1080pAllowed() { return s_docked1080pAllowed; }
    bool setDockedPresentation(bool docked);
    int  physWidth()     const { return m_physW; }
    int  physHeight()    const { return m_physH; }
    bool is1080pCapable() const { return m_allocW > FB_WIDTH && m_allocH > FB_HEIGHT; }
    bool is1080pActive()  const { return m_physW > FB_WIDTH && m_physH > FB_HEIGHT; }

#ifdef NXUI_BACKEND_DEKO3D
    // deko3d-specific accessors
    dk::Device   device()  const { return m_dev; }
    dk::Queue    queue()   const { return m_queue; }
    dk::CmdBuf  cmdBuf()  const { return m_cmdbuf[m_slot]; }
    int          slot()    const { return m_slot; }

    GpuPool& codePool()  { return m_codePool; }
    GpuPool& dataPool()  { return m_dataPool; }
    GpuPool& imagePool() { return m_imagePool; }

    DkGpuAddr imgDescGpuAddr()  const { return m_dataPool.gpuAddr(m_imgDescOff); }
    DkGpuAddr samDescGpuAddr()  const { return m_dataPool.gpuAddr(m_samDescOff); }
    void*     imgDescCpuAddr()  const { return m_dataPool.cpuAddr(m_imgDescOff); }
    void*     samDescCpuAddr()  const { return m_dataPool.cpuAddr(m_samDescOff); }

    DkGpuAddr vtxGpuAddr(int frame)   const { return m_dataPool.gpuAddr(m_vtxOff[frame]); }
    void*     vtxCpuAddr(int frame)   const { return m_dataPool.cpuAddr(m_vtxOff[frame]); }
    DkGpuAddr idxGpuAddr(int frame)   const { return m_dataPool.gpuAddr(m_idxOff[frame]); }
    void*     idxCpuAddr(int frame)   const { return m_dataPool.cpuAddr(m_idxOff[frame]); }
    DkGpuAddr vsUboGpuAddr(int frame) const { return m_dataPool.gpuAddr(m_vsUboOff[frame]); }
    void*     vsUboCpuAddr(int frame) const { return m_dataPool.cpuAddr(m_vsUboOff[frame]); }
    DkGpuAddr offscreenVsUboGpuAddr() const { return m_dataPool.gpuAddr(m_offVsUboOff); }
    void*     offscreenVsUboCpuAddr() const { return m_dataPool.cpuAddr(m_offVsUboOff); }
    DkGpuAddr basicFsUboGpuAddr(bool textured) const {
        return m_dataPool.gpuAddr(m_basicFsUboOff[textured ? 1 : 0]);
    }
    DkGpuAddr fsUboGpuAddr(int frame) const { return m_dataPool.gpuAddr(m_fsUboOff[frame]); }
    void*     fsUboCpuAddr(int frame) const { return m_dataPool.cpuAddr(m_fsUboOff[frame]); }
    DkGpuAddr nextFsUboGpuAddr(int frame) {
        const uint32_t index = m_fsUboRingPos[frame];
        m_fsUboRingPos[frame] = (index + 1u) % FS_UBO_RING;
        return m_dataPool.gpuAddr(m_fsUboOff[frame] + index * FS_UBO_SIZE);
    }
    void resetFsUboRing(int frame) { m_fsUboRingPos[frame] = 0; }

    struct OwnedMemBlock {
        dk::UniqueMemBlock block;
        void* storage = nullptr;

        OwnedMemBlock() = default;
        OwnedMemBlock(dk::UniqueMemBlock&& b, void* s = nullptr) noexcept
            : block(std::move(b)), storage(s) {}
        ~OwnedMemBlock() { reset(); }
        OwnedMemBlock(const OwnedMemBlock&) = delete;
        OwnedMemBlock& operator=(const OwnedMemBlock&) = delete;
        OwnedMemBlock(OwnedMemBlock&& o) noexcept
            : block(std::move(o.block)), storage(o.storage) {
            o.storage = nullptr;
        }
        OwnedMemBlock& operator=(OwnedMemBlock&& o) noexcept {
            if (this != &o) {
                reset();
                block = std::move(o.block);
                storage = o.storage;
                o.storage = nullptr;
            }
            return *this;
        }
        OwnedMemBlock& operator=(std::nullptr_t) noexcept {
            reset();
            return *this;
        }
        void reset() noexcept {
            block = {};
            if (storage) {
                std::free(storage);
                storage = nullptr;
            }
        }
        explicit operator bool() const noexcept { return (bool)block; }
        operator DkMemBlock() const noexcept { return static_cast<DkMemBlock>(block); }
        operator dk::MemBlock() const noexcept { return block; }
    };

    struct ImageAlloc {
        dk::MemBlock block;
        uint32_t     offset = 0;
        bool valid() const { return (bool)block; }
    };

    ImageAlloc allocImageFromPool(uint32_t size, uint32_t alignment = 0);
    void resetImagePool();
    dk::UniqueMemBlock allocImageMemory(uint32_t size);
    OwnedMemBlock      allocImageMemoryOwned(uint32_t size);
    void freeImageMemory(uint32_t size);
    // Defer destruction of a texture's dk::MemBlock by 4 frames so evictions
    // and Hero/Logo swaps NEVER stall the UI thread with gpu.waitIdle().
    void deferFreeImageMemory(dk::UniqueMemBlock&& block, uint32_t size);
    void deferFreeImageMemory(OwnedMemBlock&& mem, uint32_t size);
    void pumpRetiredImageMemory(bool forceAll = false);
    uint64_t retiredImageMemoryBytes() const { return m_retiredMemBytes; }
    static size_t freeHeapBytes();

    // Dynamic image cache budget scales cleanly with available process heap
    // (QLaunch runs with 64–288 MiB heap; standalone NRO with 208 MiB) while
    // retaining generous headroom for CPU decodes, Discord, audio, and fixed pools.
    static constexpr uint64_t kDefaultImageBudget = 44u * 1024u * 1024u;
    static constexpr uint64_t kMinImageBudget     = 20u * 1024u * 1024u;
    static constexpr uint64_t kMaxImageBudget     = 64u * 1024u * 1024u;
    // Process free-memory cushion before accepting a new image alloc.
    // Default 2 MiB keeps SwitchU lush; raise temporarily (e.g. Frame Tap
    // viewer light path) so concurrent sysmodules keep remount headroom.
    // Light target must stay below typical free-after-reclaim or every
    // icon/menu/font alloc is refused and the shell goes empty (soak 2026-10-27).
    static constexpr uint64_t kDefaultAllocationHeadroom = 2ull * 1024ull * 1024ull;
    // After reclaim+GPU release; clamped to free − UI reserve at enter time.
    static constexpr uint64_t kFrameTapLightAllocationHeadroom = 16ull * 1024ull * 1024ull;
    // Always leave this much process free for UI reloads while light.
    static constexpr uint64_t kFrameTapLightUiReserve = 6ull * 1024ull * 1024ull;
    uint64_t imageMemoryUsed() const { return m_imageMemUsed; }
    uint64_t imageMemoryBudget() const { return m_imageBudget; }
    void     setImageMemoryBudget(uint64_t bytes) {
        if (bytes < kMinImageBudget) bytes = kMinImageBudget;
        if (bytes > kMaxImageBudget) bytes = kMaxImageBudget;
        m_imageBudget = bytes;
    }
    uint64_t imageMemoryAvailable() const {
        return m_imageMemUsed < m_imageBudget
            ? m_imageBudget - m_imageMemUsed : 0;
    }
    uint64_t imageMemoryAvailableEffective() const {
        const uint64_t live = (m_retiredMemBytes <= m_imageMemUsed)
                                  ? (m_imageMemUsed - m_retiredMemBytes)
                                  : 0;
        return live < m_imageBudget ? (m_imageBudget - live) : 0;
    }
    uint64_t allocationHeadroom() const { return m_allocationHeadroom; }
    void setAllocationHeadroom(uint64_t bytes) { m_allocationHeadroom = bytes; }
    uint64_t frameCount() const { return m_frameCount; }

    /// Capture Horizon's last suspended application screenshot (1280x720 RGBA8,
    /// alpha forced to 0xFF) for seamless return-from-game transitions in
    /// QLaunch/SystemApplet mode. Returns false on cold boot or non-applet runs.
    bool captureLastApplicationRgba(std::vector<uint8_t>& outRgba,
                                    int& outW, int& outH);


    using LogSink = void (*)(const char* message);
    static void setLogSink(LogSink sink) { s_logSink = sink; }
    static void logGpu(const char* fmt, ...);

    bool uploadTexture(dk::Image& dst, const void* pixels, uint32_t size, uint32_t width, uint32_t height);
    void beginTextureUploadBatch();
    void endTextureUploadBatch();
    void abortTextureUploadBatch();
    void waitForTextureUploads();

    struct TextureUploadBatchGuard {
        GpuDevice& gpu;
        bool active = true;
        explicit TextureUploadBatchGuard(GpuDevice& g) : gpu(g) { gpu.beginTextureUploadBatch(); }
        ~TextureUploadBatchGuard() { if (active) gpu.endTextureUploadBatch(); }
        TextureUploadBatchGuard(const TextureUploadBatchGuard&) = delete;
        TextureUploadBatchGuard& operator=(const TextureUploadBatchGuard&) = delete;
    };

    static constexpr int NUM_OFFSCREEN = 3;
    dk::Image&       offscreenImage(int i)       { return m_offImages[i]; }
    const dk::Image& offscreenImage(int i) const { return m_offImages[i]; }
    bool offscreenReady() const { return m_offscreenReady; }

    dk::Image&       fbImage(int i)       { return m_fbImages[i]; }
    const dk::Image& fbImage(int i) const { return m_fbImages[i]; }
    dk::Image&       dsImage()            { return m_dsImage; }
    const dk::Image& dsImage() const      { return m_dsImage; }
#else
    // SDL2-specific accessors
    SDL_Renderer* sdlRenderer() const { return m_sdlRenderer; }
    SDL_Window*   sdlWindow()   const { return m_sdlWindow; }
    int           slot()        const { return m_slot; }

    // Stubs for pool-based allocation (SDL2 uses SDL_CreateTexture directly)
    void resetImagePool() {}
    static constexpr int NUM_OFFSCREEN = 3;
    bool offscreenReady() const { return false; }
    uint64_t imageMemoryUsed() const { return 0; }
    uint64_t imageMemoryBudget() const { return UINT64_MAX; }
    void     setImageMemoryBudget(uint64_t) {}
    uint64_t imageMemoryAvailable() const { return UINT64_MAX; }
    uint64_t imageMemoryAvailableEffective() const { return UINT64_MAX; }
    uint64_t retiredImageMemoryBytes() const { return 0; }
    static size_t freeHeapBytes() { return 256u * 1024u * 1024u; }
    static constexpr uint64_t kDefaultAllocationHeadroom = 2ull * 1024ull * 1024ull;
    static constexpr uint64_t kFrameTapLightAllocationHeadroom = 16ull * 1024ull * 1024ull;
    static constexpr uint64_t kFrameTapLightUiReserve = 6ull * 1024ull * 1024ull;
    uint64_t allocationHeadroom() const { return kDefaultAllocationHeadroom; }
    void setAllocationHeadroom(uint64_t) {}
    uint64_t frameCount() const { return 0; }
    bool captureLastApplicationRgba(std::vector<uint8_t>&, int&, int&) { return false; }
    void beginTextureUploadBatch() {}
    void endTextureUploadBatch() {}
    void abortTextureUploadBatch() {}
    void waitForTextureUploads() {}
#endif

private:
    uint32_t m_swapInterval = 1;
#ifdef NXUI_BACKEND_DEKO3D
    static constexpr int      NUM_UPLOAD_SLOTS    = 2;
    static constexpr uint32_t kUploadStagingBytes = 4u * 1024u * 1024u; // fits 1280x720 RGBA8
    static constexpr uint32_t kUploadCmdBufSize   = 64u * 1024u;

    struct UploadSlot {
        GpuPool          cmdPool;
        dk::UniqueCmdBuf cmdbuf;
        GpuPool          stagingPool;
        dk::Fence        fence;
        bool             inFlight = false;
    };

    bool createFramebuffers();
    bool createDepthStencil();
    bool createOffscreenTargets();
    bool hasSafeProcessHeadroom(uint32_t bytes, bool probeMemalign = true) const;
    void waitForUploadSlot(int idx);
    void flushUploadSlot(int idx);
    void flushPendingUploadBatch();
    void deferFreeImageMemoryImpl(dk::UniqueMemBlock&& block, void* storage, uint32_t size) noexcept;

    dk::UniqueDevice    m_dev;
    dk::UniqueQueue     m_queue;
    dk::UniqueCmdBuf    m_cmdbuf[NUM_FB];
    dk::UniqueSwapchain m_swapchain;

    GpuPool m_fbPool;
    GpuPool m_dsPool;
    GpuPool m_cmdPool[NUM_FB];
    GpuPool m_codePool;
    GpuPool m_dataPool;
    GpuPool m_imagePool;

    UploadSlot m_uploadSlots[NUM_UPLOAD_SLOTS];
    int        m_uploadSlot = 0;

    dk::Image  m_fbImages[NUM_FB];
    dk::Image  m_dsImage;
    dk::Image  m_offImages[NUM_OFFSCREEN];
    GpuPool    m_offPool;
    bool       m_offscreenReady = false;

    // Per-slot fences: signalled in endFrame, waited in beginFrame, so that
    // the CPU never overwrites command/vertex memory the GPU is still reading.
    dk::Fence  m_frameFences[NUM_FB];
    uint32_t   m_uploadBatchDepth = 0;
    bool       m_uploadSlotPrepared = false;
    unsigned   m_uploadBatchCount = 0;
    uint64_t   m_frameCount = 0;

    uint32_t m_vtxOff[NUM_FB] {};
    uint32_t m_idxOff[NUM_FB] {};
    uint32_t m_vsUboOff[NUM_FB] {};
    uint32_t m_offVsUboOff = 0;
    uint32_t m_basicFsUboOff[2] {};
    uint32_t m_fsUboOff[NUM_FB] {};
    uint32_t m_fsUboRingPos[NUM_FB] {};
    uint32_t m_imgDescOff = 0;
    uint32_t m_samDescOff = 0;

    uint64_t m_imageBudget  = kDefaultImageBudget;
    uint64_t m_imageMemUsed = 0;
    uint64_t m_retiredMemBytes = 0;
    uint64_t m_poolMemUsed  = 0;
    uint64_t m_allocationHeadroom = kDefaultAllocationHeadroom;
    uint64_t m_cpuHeapReserve = 24ull * 1024ull * 1024ull;
    static inline LogSink s_logSink = nullptr;

    static constexpr uint32_t kImageChunkSize = 2u * 1024u * 1024u;
    struct ImagePoolChunk {
        OwnedMemBlock mem;
        uint32_t size = 0;
        uint32_t used = 0;
    };
    std::vector<ImagePoolChunk> m_imageChunks;

    struct RetiredMemBlock {
        OwnedMemBlock mem;
        uint32_t size = 0;
        uint64_t readyFrame = 0;
    };
    std::vector<RetiredMemBlock> m_retiredMemBlocks;
#else
    SDL_Window*   m_sdlWindow   = nullptr;
    SDL_Renderer* m_sdlRenderer = nullptr;
#endif
    bool m_frameActive = false;
    int m_slot = -1;
    int m_allocW = FB_WIDTH;
    int m_allocH = FB_HEIGHT;
    int m_physW  = FB_WIDTH;
    int m_physH  = FB_HEIGHT;
    static inline bool s_docked1080pAllowed = true;
};

} // namespace nxui

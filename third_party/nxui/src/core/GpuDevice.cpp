#include <nxui/core/GpuDevice.hpp>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <array>
#include <cstdarg>
#ifdef NXUI_BACKEND_DEKO3D
#include <malloc.h>
#include <unistd.h>
#endif

#ifdef NXUI_BACKEND_DEKO3D
extern "C" {
    void __nx_win_exit(void);
    void __nx_win_init(void);
    // Weak in libnx (0): __nx_win_init opens this managed layer id.
    extern u64 __nx_vi_layer_id;
    extern char* fake_heap_start;
    extern char* fake_heap_end;
}
#endif

namespace nxui {

void GpuDevice::logGpu(const char* fmt, ...) {
    char buf[256];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (s_logSink) s_logSink(buf);
    else std::fprintf(stderr, "%s\n", buf);
}

static void dkDebugCallback(void* userData, const char* context, DkResult result,
                            const char* message) {
    (void)userData;
    GpuDevice::logGpu("[GpuDevice] deko3d ctx=%s result=%d msg=%s",
                      context ? context : "?", (int)result, message ? message : "");
}

bool GpuDevice::initialize() {
    // Measure actual granted process heap (NOT InfoType_TotalMemorySize, which
    // reports the process ceiling even when Switch 1 + sysmodules + a suspended
    // game leave only 64-128 MiB in the Applet Pool!).
    size_t heapBytes = 0;
    if (fake_heap_end > fake_heap_start) {
        heapBytes = static_cast<size_t>(fake_heap_end - fake_heap_start);
    } else {
        u64 total = 0, used = 0;
        if (R_SUCCEEDED(svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0)) &&
            R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)) &&
            total > used) {
            heapBytes = static_cast<size_t>(total - used);
        }
    }

    uint32_t stagingBytes = kUploadStagingBytes; // 4 MiB on 176+ MiB heaps
    if (heapBytes >= 240u * 1024u * 1024u) {
        m_imageBudget    = 56ull * 1024ull * 1024ull;
        m_cpuHeapReserve = 28ull * 1024ull * 1024ull;
        stagingBytes     = 4u * 1024u * 1024u;
    } else if (heapBytes >= 176u * 1024u * 1024u) {
        m_imageBudget    = 44ull * 1024ull * 1024ull;
        m_cpuHeapReserve = 22ull * 1024ull * 1024ull;
        stagingBytes     = 4u * 1024u * 1024u;
    } else if (heapBytes >= 120u * 1024u * 1024u) {
        m_imageBudget    = 32ull * 1024ull * 1024ull;
        m_cpuHeapReserve = 14ull * 1024ull * 1024ull;
        stagingBytes     = 2u * 1024u * 1024u;
    } else if (heapBytes > 0) {
        // Switch 1 tight 64-96 MiB Applet Pool (heavy game suspended + sysmodules):
        // 1 MiB per staging slot saves 6 MiB immediately; strip uploads handle full 1280x720!
        m_imageBudget    = 22ull * 1024ull * 1024ull;
        m_cpuHeapReserve = 8ull * 1024ull * 1024ull;
        stagingBytes     = 1u * 1024u * 1024u;
    } else {
        m_imageBudget    = kDefaultImageBudget;
        m_cpuHeapReserve = 20ull * 1024ull * 1024ull;
    }

    m_dev   = dk::DeviceMaker{}.setCbDebug(dkDebugCallback).create();
    if (!m_dev) return false;
    m_queue = dk::QueueMaker{m_dev}.setFlags(DkQueueFlags_Graphics).create();
    if (!m_queue) return false;

    for (int i = 0; i < NUM_FB; ++i) {
        if (!m_cmdPool[i].create(m_dev, CMD_BUF_SIZE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached))
            return false;
        m_cmdbuf[i] = dk::CmdBufMaker{m_dev}.create();
        m_cmdbuf[i].addMemory(m_cmdPool[i].block, 0, CMD_BUF_SIZE);
    }

    for (int i = 0; i < NUM_UPLOAD_SLOTS; ++i) {
        auto& slot = m_uploadSlots[i];
        if (!slot.cmdPool.create(m_dev, kUploadCmdBufSize,
                                 DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)) {
            return false;
        }
        slot.cmdbuf = dk::CmdBufMaker{m_dev}.create();
        slot.cmdbuf.addMemory(slot.cmdPool.block, 0, kUploadCmdBufSize);
        if (!slot.stagingPool.create(m_dev, stagingBytes,
                                     DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)) {
            if (!slot.stagingPool.create(m_dev, 1u * 1024u * 1024u,
                                         DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)) {
                return false;
            }
        }
        slot.inFlight = false;
    }
    m_uploadSlot = 0;
    m_uploadBatchDepth = 0;
    m_uploadSlotPrepared = false;
    m_uploadBatchCount = 0;
    m_frameCount = 0;
    m_frameActive = false;
    m_retiredMemBlocks.reserve(512);

    if (!m_codePool.create(m_dev, CODE_POOL_SIZE,
            DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code)) {
        return false;
    }

    uint32_t dataSize = 0;
    for (int i = 0; i < NUM_FB; ++i) {
        dataSize += VTX_BUF_SIZE + 256;
        dataSize += IDX_BUF_SIZE + 256;
        dataSize += VS_UBO_SIZE + 256;
        dataSize += FS_UBO_SIZE * FS_UBO_RING + 256;
    }
    dataSize += VS_UBO_SIZE + 256;       // static half-res offscreen VS UBO
    dataSize += FS_UBO_SIZE * 2 + 512;   // 2 static Basic FS UBOs (useTexture=0, 1)
    dataSize += MAX_TEXTURES * sizeof(DkImageDescriptor) + DK_IMAGE_DESCRIPTOR_ALIGNMENT;
    dataSize += MAX_SAMPLERS * sizeof(DkSamplerDescriptor) + DK_SAMPLER_DESCRIPTOR_ALIGNMENT;
    dataSize = (dataSize + kGpuAlign - 1) & ~(kGpuAlign - 1);
    if (!m_dataPool.create(m_dev, dataSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)) {
        return false;
    }

    for (int i = 0; i < NUM_FB; ++i) {
        m_vtxOff[i]   = m_dataPool.alloc(VTX_BUF_SIZE, 256);
        m_idxOff[i]   = m_dataPool.alloc(IDX_BUF_SIZE, 256);
        m_vsUboOff[i] = m_dataPool.alloc(VS_UBO_SIZE, DK_UNIFORM_BUF_ALIGNMENT);
        m_fsUboOff[i] = m_dataPool.alloc(FS_UBO_SIZE * FS_UBO_RING, DK_UNIFORM_BUF_ALIGNMENT);
    }
    m_offVsUboOff      = m_dataPool.alloc(VS_UBO_SIZE, DK_UNIFORM_BUF_ALIGNMENT);
    m_basicFsUboOff[0] = m_dataPool.alloc(FS_UBO_SIZE, DK_UNIFORM_BUF_ALIGNMENT);
    m_basicFsUboOff[1] = m_dataPool.alloc(FS_UBO_SIZE, DK_UNIFORM_BUF_ALIGNMENT);
    // Pre-fill static half-res ortho projection UBO for bindRenderTarget() (zero mid-frame CPU memcpy)
    {
        float proj[16] = {};
        const float offW = static_cast<float>(FB_WIDTH / 2);
        const float offH = static_cast<float>(FB_HEIGHT / 2);
        proj[ 0] =  2.f / offW;
        proj[ 5] = -2.f / offH;
        proj[10] = -1.f;
        proj[12] = -1.f;
        proj[13] =  1.f;
        proj[15] =  1.f;
        std::memset(m_dataPool.cpuAddr(m_offVsUboOff), 0, VS_UBO_SIZE);
        std::memcpy(m_dataPool.cpuAddr(m_offVsUboOff), proj, sizeof(proj));
    }
    // Pre-fill 2 static Basic FS UBOs (useTexture=0 and useTexture=1) so Basic draws
    // NEVER consume FS_UBO_RING slots or issue per-draw pushConstants!
    {
        std::memset(m_dataPool.cpuAddr(m_basicFsUboOff[0]), 0, FS_UBO_SIZE);
        std::memset(m_dataPool.cpuAddr(m_basicFsUboOff[1]), 0, FS_UBO_SIZE);
        const int32_t one = 1;
        std::memcpy(m_dataPool.cpuAddr(m_basicFsUboOff[1]), &one, sizeof(one));
    }
    m_imgDescOff = m_dataPool.alloc(MAX_TEXTURES * sizeof(DkImageDescriptor), DK_IMAGE_DESCRIPTOR_ALIGNMENT);
    m_samDescOff = m_dataPool.alloc(MAX_SAMPLERS * sizeof(DkSamplerDescriptor), DK_SAMPLER_DESCRIPTOR_ALIGNMENT);

    m_allocW = FB_WIDTH;
    m_allocH = FB_HEIGHT;
    m_physW  = FB_WIDTH;
    m_physH  = FB_HEIGHT;

    // Native 1080p Docked allocation: strictly gated on user setting + >= 112 MiB heap
    // (+9.9 MiB total for double-buffered 1080p + S8 stencil; works on 128/160 MiB QLaunch
    // Applet Pools while still keeping tight 64-96 MiB suspended-game pools at 720p!)
    constexpr int kDockedW = 1920;
    constexpr int kDockedH = 1080;
    bool created1080 = false;
    if (s_docked1080pAllowed && heapBytes >= 112u * 1024u * 1024u) {
        NWindow* win = nwindowGetDefault();
        if (win && R_SUCCEEDED(nwindowSetDimensions(win, kDockedW, kDockedH))) {
            m_allocW = kDockedW;
            m_allocH = kDockedH;
            if (createFramebuffers() && createDepthStencil()) {
                created1080 = true;
            } else {
                m_dsImage = {};
                m_dsPool.reset();
                for (int i = 0; i < NUM_FB; ++i) m_fbImages[i] = {};
                m_fbPool.reset();
                m_allocW = FB_WIDTH;
                m_allocH = FB_HEIGHT;
                nwindowSetDimensions(win, FB_WIDTH, FB_HEIGHT);
            }
        }
    }
    if (!created1080) {
        if (!createFramebuffers()) return false;
        if (!createDepthStencil()) return false;
    }
    // Offscreen blur targets stay 640x360 even in 1080p (zero extra blur GPU time!)
    createOffscreenTargets();

    std::array<DkImage const*, NUM_FB> fbArray;
    for (int i = 0; i < NUM_FB; ++i) fbArray[i] = &m_fbImages[i];
    m_swapchain = dk::SwapchainMaker{m_dev, nwindowGetDefault(), fbArray}.create();
    if (!m_swapchain) return false;

    const bool isDockedBoot = (appletGetOperationMode() == AppletOperationMode_Console);
    m_physW = (created1080 && isDockedBoot) ? m_allocW : FB_WIDTH;
    m_physH = (created1080 && isDockedBoot) ? m_allocH : FB_HEIGHT;
    if (created1080) {
        if (NWindow* win = nwindowGetDefault()) {
            nwindowSetCrop(win, 0, 0, m_physW, m_physH);
        }
    }
    logGpu("[GpuDevice] initialized alloc=%dx%d active=%dx%d heapMiB=%zu",
           m_allocW, m_allocH, m_physW, m_physH, heapBytes / (1024u * 1024u));

    return true;
}

bool GpuDevice::setDockedPresentation(bool docked) {
    const int targetW = (docked && m_allocW > FB_WIDTH) ? m_allocW : FB_WIDTH;
    const int targetH = (docked && m_allocH > FB_HEIGHT) ? m_allocH : FB_HEIGHT;
    if (targetW == m_physW && targetH == m_physH) {
        return false;
    }
    waitForTextureUploads();
    waitIdle();
    m_physW = targetW;
    m_physH = targetH;
    if (NWindow* win = nwindowGetDefault()) {
        nwindowSetCrop(win, 0, 0, m_physW, m_physH);
    }
    logGpu("[GpuDevice] switched presentation crop -> %dx%d (alloc=%dx%d)",
           m_physW, m_physH, m_allocW, m_allocH);
    return true;
}

bool GpuDevice::createFramebuffers() {
    dk::ImageLayout fbLayout;
    dk::ImageLayoutMaker{m_dev}
        .setFlags(DkImageFlags_UsageRender | DkImageFlags_UsagePresent |
                  DkImageFlags_Usage2DEngine | DkImageFlags_HwCompression)
        .setFormat(DkImageFormat_RGBA8_Unorm)
        .setDimensions(static_cast<uint32_t>(m_allocW), static_cast<uint32_t>(m_allocH))
        .initialize(fbLayout);

    uint64_t fbSize  = fbLayout.getSize();
    uint64_t fbAlign = fbLayout.getAlignment();
    uint32_t totalFb = 0;
    for (int i = 0; i < NUM_FB; ++i) {
        totalFb = (totalFb + fbAlign - 1) & ~(fbAlign - 1);
        totalFb += fbSize;
    }
    if (!m_fbPool.create(m_dev, totalFb, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image))
        return false;

    uint32_t off = 0;
    for (int i = 0; i < NUM_FB; ++i) {
        off = (off + fbAlign - 1) & ~(fbAlign - 1);
        m_fbImages[i].initialize(fbLayout, m_fbPool.block, off);
        off += fbSize;
    }
    return true;
}

bool GpuDevice::createDepthStencil() {
    dk::ImageLayout dsLayout;
    dk::ImageLayoutMaker{m_dev}
        .setFlags(DkImageFlags_UsageRender | DkImageFlags_HwCompression)
        .setFormat(DkImageFormat_S8)
        .setDimensions(static_cast<uint32_t>(m_allocW), static_cast<uint32_t>(m_allocH))
        .initialize(dsLayout);

    uint32_t dsSize = dsLayout.getSize();
    dsSize = (dsSize + kGpuAlign - 1) & ~(kGpuAlign - 1);
    if (!m_dsPool.create(m_dev, dsSize, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image))
        return false;
    m_dsImage.initialize(dsLayout, m_dsPool.block, 0);
    return true;
}

bool GpuDevice::createOffscreenTargets() {
    m_offscreenReady = false;
    // Half-resolution offscreen targets for blur (640x360)
    constexpr uint32_t offW = FB_WIDTH / 2;
    constexpr uint32_t offH = FB_HEIGHT / 2;

    dk::ImageLayout offLayout;
    dk::ImageLayoutMaker{m_dev}
        .setFlags(DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine)
        .setFormat(DkImageFormat_RGBA8_Unorm)
        .setDimensions(offW, offH)
        .initialize(offLayout);

    uint64_t offSize  = offLayout.getSize();
    uint64_t offAlign = offLayout.getAlignment();
    uint32_t totalOff = 0;
    for (int i = 0; i < NUM_OFFSCREEN; ++i) {
        totalOff = (totalOff + offAlign - 1) & ~(offAlign - 1);
        totalOff += offSize;
    }
    if (!hasSafeProcessHeadroom(totalOff, false) ||
        !m_offPool.create(m_dev, totalOff, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)) {
        return false;
    }

    uint32_t off = 0;
    for (int i = 0; i < NUM_OFFSCREEN; ++i) {
        off = (off + offAlign - 1) & ~(offAlign - 1);
        m_offImages[i].initialize(offLayout, m_offPool.block, off);
        off += offSize;
    }
    m_offscreenReady = true;
    return true;
}

size_t GpuDevice::freeHeapBytes() {
    // Compute from a single atomic ::mallinfo() snapshot (total - uordblks)
    // to eliminate cross-thread sbrk(0)+mallinfo() TOCTOU double-counting.
    const struct mallinfo mi = ::mallinfo();
    if (fake_heap_end > fake_heap_start) {
        const size_t total = static_cast<size_t>(fake_heap_end - fake_heap_start);
        const size_t used  = mi.uordblks + mi.hblkhd;
        return (total > used) ? (total - used) : 0u;
    }
    return mi.fordblks;
}

bool GpuDevice::hasSafeProcessHeadroom(uint32_t bytes, bool probeMemalign) const {
    if (bytes == 0 || bytes > UINT32_MAX - (kGpuAlign * 2u))
        return false;
    const uint32_t aligned = (bytes + kGpuAlign - 1) & ~(kGpuAlign - 1);
    u64 total = 0, used = 0;
    if (R_SUCCEEDED(svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0)) &&
        R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)) &&
        total > used) {
        const u64 headroom = m_allocationHeadroom;
        const u64 freeMemory = total - used;
        if (freeMemory < static_cast<u64>(aligned) + headroom)
            return false;
    }
    // Check TRUE remaining space inside newlib's fixed fake_heap arena so GPU
    // dkMemBlock allocations can NEVER starve CPU worker threads (SteamGridDB,
    // AlbumManager, Discord, audio) into std::bad_alloc!
    if (fake_heap_end > fake_heap_start) {
        const size_t freeHeap = freeHeapBytes();
        if (freeHeap < static_cast<size_t>(aligned) + static_cast<size_t>(m_cpuHeapReserve))
            return false;
    }
    if (probeMemalign) {
        // Legacy callers that let deko3d allocate internally still probe memalign first
        // (+4 KiB for deko3d metadata) to avoid RaiseError(DkResult_OutOfMemory = 2359-0003).
        void* probe = ::memalign(kGpuAlign, static_cast<size_t>(aligned) + kGpuAlign);
        if (!probe) return false;
        std::free(probe);
    }
    return true;
}

int GpuDevice::beginFrame() {
    if (!m_swapchain || !m_queue) return -1;
    if (m_frameActive) {
        abortFrame();
    }
    m_slot = m_queue.acquireImage(m_swapchain);
    if (m_slot < 0 || m_slot >= NUM_FB) {
        m_slot = -1;
        return -1;
    }
    m_frameActive = true;
    ++m_frameCount;

    // Wait for the GPU to finish the PREVIOUS frame that used this slot's
    // command memory / vertex buffer before we overwrite them.
    m_frameFences[m_slot].wait();

    // Reclaim any evicted texture memory whose GPU frames have finished (0 waitIdle!)
    pumpRetiredImageMemory(false);

    // Reset command buffer and re-feed its memory (clear invalidates memory
    // tracking — following the deko3d sample framework pattern).
    m_cmdbuf[m_slot].clear();
    m_cmdbuf[m_slot].addMemory(m_cmdPool[m_slot].block, 0, CMD_BUF_SIZE);
    return m_slot;
}

void GpuDevice::endFrame() {
    if (!m_frameActive || !m_swapchain || !m_queue || m_slot < 0 || m_slot >= NUM_FB) {
        m_frameActive = false;
        return;
    }
    // Submit any texture uploads batched during onRender() BEFORE the frame draws!
    flushPendingUploadBatch();

    // Signal the fence for this slot so the NEXT time beginFrame()
    // acquires the same slot, it can wait for completion.
    m_cmdbuf[m_slot].signalFence(m_frameFences[m_slot]);

    auto cmdList = m_cmdbuf[m_slot].finishList();
    m_queue.submitCommands(cmdList);
    m_queue.presentImage(m_swapchain, m_slot);
    m_frameActive = false;
}

void GpuDevice::abortFrame() {
    if (!m_frameActive) return;
    m_frameActive = false;
    flushPendingUploadBatch();
    if (!m_swapchain || !m_queue || m_slot < 0 || m_slot >= NUM_FB) return;

    // Discard partially recorded frame commands, signal the slot fence, and
    // present the dequeued swapchain slot back to NWindow so slots never leak!
    m_cmdbuf[m_slot].clear();
    m_cmdbuf[m_slot].addMemory(m_cmdPool[m_slot].block, 0, CMD_BUF_SIZE);
    m_cmdbuf[m_slot].signalFence(m_frameFences[m_slot]);
    auto cmdList = m_cmdbuf[m_slot].finishList();
    m_queue.submitCommands(cmdList);
    m_queue.presentImage(m_swapchain, m_slot);
}

bool GpuDevice::downloadFramebufferRgba(std::vector<uint8_t>& outRgba,
                                        int& outW, int& outH,
                                        bool halfRes) {
    if (m_slot < 0 || !m_queue)
        return false;

    waitForTextureUploads();
    waitIdle();

    const int srcW = m_physW;
    const int srcH = m_physH;
    const int fullW = FB_WIDTH;
    const int fullH = FB_HEIGHT;
    const bool useHalf = halfRes && m_offscreenReady;
    outW = useHalf ? fullW / 2 : fullW;
    outH = useHalf ? fullH / 2 : fullH;
    if (outW <= 0 || outH <= 0)
        return false;

    const uint32_t byteSize = static_cast<uint32_t>(outW) * static_cast<uint32_t>(outH) * 4u;
    const uint32_t stagingSize = (byteSize + kGpuAlign - 1) & ~(kGpuAlign - 1);
    if (!hasSafeProcessHeadroom(stagingSize, false))
        return false;
    void* stagingMem = ::memalign(kGpuAlign, stagingSize);
    if (!stagingMem)
        return false;
    OwnedMemBlock staging(
        dk::MemBlockMaker{m_dev, stagingSize}
            .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
            .setStorage(stagingMem)
            .create(),
        stagingMem);
    if (!staging || !staging.block.getCpuAddr())
        return false;

    // Full-res path needs an uncompressed blit target: swapchain images use
    // HwCompression, and copyImageToBuffer from those is unreliable / soft.
    dk::Image tempImage;
    OwnedMemBlock tempImageMem;
    if (!useHalf) {
        dk::ImageLayout layout;
        dk::ImageLayoutMaker{m_dev}
            .setFlags(DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine)
            .setFormat(DkImageFormat_RGBA8_Unorm)
            .setDimensions(static_cast<uint32_t>(fullW), static_cast<uint32_t>(fullH))
            .initialize(layout);
        const uint32_t imgSize =
            (static_cast<uint32_t>(layout.getSize()) + kGpuAlign - 1) & ~(kGpuAlign - 1);
        if (!hasSafeProcessHeadroom(imgSize, false))
            return false;
        void* tmpMem = ::memalign(kGpuAlign, imgSize);
        if (!tmpMem)
            return false;
        tempImageMem = OwnedMemBlock(
            dk::MemBlockMaker{m_dev, imgSize}
                .setFlags(DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)
                .setStorage(tmpMem)
                .create(),
            tmpMem);
        if (!tempImageMem)
            return false;
        tempImage.initialize(layout, tempImageMem, 0);
    }

    auto& dlSlot = m_uploadSlots[0];
    dlSlot.cmdbuf.clear();
    dlSlot.cmdbuf.addMemory(dlSlot.cmdPool.block, 0, kUploadCmdBufSize);

    dk::ImageView srcView{m_fbImages[m_slot]};
    dlSlot.cmdbuf.barrier(DkBarrier_Full, DkInvalidateFlags_Image);
    if (useHalf) {
        dk::ImageView dstView{m_offImages[0]};
        const DkImageRect srcRect{0, 0, 0,
                                  static_cast<uint32_t>(srcW),
                                  static_cast<uint32_t>(srcH), 1};
        const DkImageRect dstRect{0, 0, 0,
                                  static_cast<uint32_t>(outW),
                                  static_cast<uint32_t>(outH), 1};
        dlSlot.cmdbuf.blitImage(srcView, srcRect, dstView, dstRect, 0);
        dlSlot.cmdbuf.barrier(DkBarrier_Full, DkInvalidateFlags_Image);
        srcView = dk::ImageView{m_offImages[0]};
    } else {
        dk::ImageView dstView{tempImage};
        const DkImageRect srcRect{0, 0, 0,
                                  static_cast<uint32_t>(srcW),
                                  static_cast<uint32_t>(srcH), 1};
        const DkImageRect dstRect{0, 0, 0,
                                  static_cast<uint32_t>(fullW),
                                  static_cast<uint32_t>(fullH), 1};
        const uint32_t blitFlags = (srcW != fullW || srcH != fullH) ? DkBlitFlag_FilterLinear : 0u;
        dlSlot.cmdbuf.blitImage(srcView, srcRect, dstView, dstRect, blitFlags);
        dlSlot.cmdbuf.barrier(DkBarrier_Full, DkInvalidateFlags_Image);
        srcView = dstView;
    }

    const DkImageRect copyRect{0, 0, 0,
                               static_cast<uint32_t>(outW),
                               static_cast<uint32_t>(outH), 1};
    dlSlot.cmdbuf.copyImageToBuffer(
        srcView, copyRect,
        DkCopyBuf{staging.block.getGpuAddr(), 0, 0});

    // Force a 3D-engine sync so the copy finishes before CPU reads.
    // See deko3d notes on copyImageToBuffer + L2 invalidation.
    const uint32_t threedNop = 0x80000040u;
    dlSlot.cmdbuf.replayCmds({threedNop});
    dlSlot.cmdbuf.barrier(DkBarrier_None, DkInvalidateFlags_L2Cache);

    m_queue.submitCommands(dlSlot.cmdbuf.finishList());
    m_queue.waitIdle();

    outRgba.resize(byteSize);
    std::memcpy(outRgba.data(), staging.block.getCpuAddr(), byteSize);
    return true;
}

bool GpuDevice::captureLastApplicationRgba(std::vector<uint8_t>& outRgba,
                                           int& outW, int& outH) {
#ifdef NXUI_BACKEND_DEKO3D
    const AppletType at = appletGetAppletType();
    if (at != AppletType_LibraryApplet && at != AppletType_SystemApplet)
        return false;

    constexpr int kCapW = 1280;
    constexpr int kCapH = 720;
    constexpr size_t kCapBytes =
        static_cast<size_t>(kCapW) * static_cast<size_t>(kCapH) * 4u; // 0x384000

    std::vector<uint8_t> buf(kCapBytes);
    bool flag = false;
    const Result rc = appletGetLastApplicationCaptureImageEx(buf.data(), buf.size(), &flag);
    if (R_FAILED(rc) || !flag)
        return false;

    // Reject completely blank/uninitialized capture buffers (e.g. cold boot).
    bool hasNonZero = false;
    constexpr size_t kTotalPixels = static_cast<size_t>(kCapW) * static_cast<size_t>(kCapH);
    constexpr size_t kSampleStep = kTotalPixels / 64u;
    for (size_t px = 0; px < kTotalPixels; px += kSampleStep) {
        const size_t off = px * 4u;
        if (buf[off] != 0 || buf[off + 1] != 0 || buf[off + 2] != 0) {
            hasNonZero = true;
            break;
        }
    }
    if (!hasNonZero)
        return false;

    // Horizon's capture buffer often leaves alpha=0 (RGBX); force opaque alpha
    // so blended rendering displays the captured game frame cleanly.
    for (size_t i = 3; i < kCapBytes; i += 4u)
        buf[i] = 0xFFu;

    outRgba = std::move(buf);
    outW = kCapW;
    outH = kCapH;
    return true;
#else
    (void)outRgba;
    (void)outW;
    (void)outH;
    return false;
#endif
}

void GpuDevice::waitIdle() {
    if (m_queue) m_queue.waitIdle();
}

void GpuDevice::setSwapInterval(uint32_t interval) {
    if (interval == 0 || interval == m_swapInterval || !m_swapchain)
        return;
    m_swapchain.setSwapInterval(interval);
    m_swapInterval = interval;
}

void GpuDevice::recreateSwapchain() {
#ifdef NXUI_BACKEND_DEKO3D
    if (!m_dev || !m_queue)
        return;

    // The vi layer/swapchain goes stale across a console sleep: after wake,
    // PresentQueue::acquireImage() blocks forever and the menu freezes on the
    // last presented frame. Wait for in-flight commands, drop the old swapchain
    // so vi releases its buffers, then rebuild it against the current default
    // window.
    waitForTextureUploads();
    m_queue.waitIdle();

    m_swapchain = {};

    NWindow* win = nwindowGetDefault();
    if (win && m_allocW > FB_WIDTH) {
        nwindowSetDimensions(win, m_allocW, m_allocH);
    }
    std::array<DkImage const*, NUM_FB> fbArray;
    for (int i = 0; i < NUM_FB; ++i)
        fbArray[i] = &m_fbImages[i];
    m_swapchain = dk::SwapchainMaker{m_dev, win, fbArray}.create();
    if (win && m_allocW > FB_WIDTH) {
        nwindowSetCrop(win, 0, 0, m_physW, m_physH);
    }

    // Immediately present the pre-sleep framebuffer so the vi layer never
    // flashes black/garbage during the wake transition. The framebuffers still
    // hold the last frame rendered before sleep, so the screen stays seamless.
    if (m_swapchain) {
        const int slot = m_queue.acquireImage(m_swapchain);
        if (slot >= 0)
            m_queue.presentImage(m_swapchain, slot);
    }

    // Force the next beginFrame() to re-acquire a slot from the fresh swapchain.
    m_frameActive = false;
    m_slot = -1;
    // A new swapchain presents every vblank; the next setSwapInterval re-applies.
    m_swapInterval = 1;
    logGpu("[GpuDevice] swapchain re-created after sleep (valid=%d)", (bool)m_swapchain);
#endif
}

void GpuDevice::remountDisplayForCaptureMitm() {
#ifdef NXUI_BACKEND_DEKO3D
    if (!m_dev || !m_queue)
        return;

    waitForTextureUploads();
    m_queue.waitIdle();
    m_swapchain = {};

    // Drop the boot-time NWindow (opened before FT's vi mitm existed).
    // Re-opening the *same* managed layer does not produce setPreallocatedBuffer
    // traffic the mitm can see — create a fresh managed layer so binder
    // handshake matches a HOME-return process restart (~60fps fences).
    ::__nx_win_exit();
    u64 newLayer = 0;
    const Result layerRc = appletCreateManagedDisplayLayer(&newLayer);
    if (R_SUCCEEDED(layerRc) && newLayer != 0)
        ::__nx_vi_layer_id = newLayer;
    ::__nx_win_init();

    NWindow* win = nwindowGetDefault();
    if (win && m_allocW > FB_WIDTH) {
        nwindowSetDimensions(win, m_allocW, m_allocH);
    }
    std::array<DkImage const*, NUM_FB> fbArray;
    for (int i = 0; i < NUM_FB; ++i)
        fbArray[i] = &m_fbImages[i];
    m_swapchain = dk::SwapchainMaker{m_dev, win, fbArray}.create();
    if (win && m_allocW > FB_WIDTH) {
        nwindowSetCrop(win, 0, 0, m_physW, m_physH);
    }

    if (m_swapchain) {
        const int slot = m_queue.acquireImage(m_swapchain);
        if (slot >= 0)
            m_queue.presentImage(m_swapchain, slot);
    }

    m_frameActive = false;
    m_slot = -1;
    m_swapInterval = 1;
    logGpu("[GpuDevice] display remounted for FT capture mitm (valid=%d newLayer=0x%llx layerRc=0x%x)",
           (bool)m_swapchain, (unsigned long long)newLayer, layerRc);
#else
    recreateSwapchain();
#endif
}

dk::UniqueMemBlock GpuDevice::allocImageMemory(uint32_t size) {
    if (size == 0 || size > UINT32_MAX - (kGpuAlign - 1))
        return {};
    size = (size + kGpuAlign - 1) & ~(kGpuAlign - 1);
    bool headroomOk = hasSafeProcessHeadroom(size, true);
    if ((size > m_imageBudget || m_imageMemUsed > m_imageBudget - size || !headroomOk) &&
        !m_retiredMemBlocks.empty()) {
        // Reclaim deferred retired textures immediately before refusing on tight VRAM/RAM pools
        waitForTextureUploads();
        waitIdle();
        pumpRetiredImageMemory(true);
        headroomOk = hasSafeProcessHeadroom(size, true);
    }
    if (size > m_imageBudget || m_imageMemUsed > m_imageBudget - size) {
        GpuDevice::logGpu("[GpuDevice] image budget exceeded (%llu + %u > %llu), skipping\n",
                          (unsigned long long)m_imageMemUsed, size,
                          (unsigned long long)m_imageBudget);
        return {};
    }
    if (!headroomOk) {
        GpuDevice::logGpu("[GpuDevice] refusing %u image bytes (low process/heap headroom)\n", size);
        return {};
    }
    auto blk = dk::MemBlockMaker{m_dev, size}
        .setFlags(DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)
        .create();
    if (!blk) {
        GpuDevice::logGpu("[GpuDevice] image allocation failed (%u bytes)\n", size);
        return {};
    }
    m_imageMemUsed += size;
    return blk;
}

GpuDevice::OwnedMemBlock GpuDevice::allocImageMemoryOwned(uint32_t size) {
    if (size == 0 || size > UINT32_MAX - (kGpuAlign - 1))
        return {};
    size = (size + kGpuAlign - 1) & ~(kGpuAlign - 1);
    bool headroomOk = hasSafeProcessHeadroom(size, false);
    if ((size > m_imageBudget || m_imageMemUsed > m_imageBudget - size || !headroomOk) &&
        !m_retiredMemBlocks.empty()) {
        // Reclaim deferred retired textures immediately before refusing on tight VRAM/RAM pools
        waitForTextureUploads();
        waitIdle();
        pumpRetiredImageMemory(true);
        headroomOk = hasSafeProcessHeadroom(size, false);
    }
    if (size > m_imageBudget || m_imageMemUsed > m_imageBudget - size) {
        GpuDevice::logGpu("[GpuDevice] image budget exceeded (%llu + %u > %llu), skipping\n",
                          (unsigned long long)m_imageMemUsed, size,
                          (unsigned long long)m_imageBudget);
        return {};
    }
    if (!headroomOk) {
        GpuDevice::logGpu("[GpuDevice] refusing %u image bytes (low process/heap headroom)\n", size);
        return {};
    }
    // Allocate backing memory directly via memalign and hand it to dk::MemBlockMaker::setStorage()
    // so there is ZERO probe-then-allocate TOCTOU and OOM returns cleanly instead of 2359-0003!
    void* storage = ::memalign(kGpuAlign, size);
    if (!storage && !m_retiredMemBlocks.empty()) {
        waitForTextureUploads();
        waitIdle();
        pumpRetiredImageMemory(true);
        storage = ::memalign(kGpuAlign, size);
    }
    if (!storage) {
        GpuDevice::logGpu("[GpuDevice] refusing %u image bytes (memalign OOM/fragmentation)\n", size);
        return {};
    }
    auto blk = dk::MemBlockMaker{m_dev, size}
        .setFlags(DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)
        .setStorage(storage)
        .create();
    if (!blk) {
        std::free(storage);
        GpuDevice::logGpu("[GpuDevice] image allocation failed (%u bytes)\n", size);
        return {};
    }
    m_imageMemUsed += size;
    return OwnedMemBlock(std::move(blk), storage);
}

void GpuDevice::deferFreeImageMemoryImpl(dk::UniqueMemBlock&& block, void* storage, uint32_t size) noexcept {
    const uint32_t aligned = (size > 0) ? ((size + kGpuAlign - 1) & ~(kGpuAlign - 1)) : 0u;
    if (!block) {
        if (storage) std::free(storage);
        if (size > 0) freeImageMemory(size);
        return;
    }
    if (!m_queue || !m_dev) {
        // Device already shutting down
        block = {};
        if (storage) std::free(storage);
        if (aligned > 0) {
            m_imageMemUsed = (aligned <= m_imageMemUsed) ? (m_imageMemUsed - aligned) : 0;
        }
        return;
    }
    // Reserve capacity BEFORE moving ownership of (block, storage) into the
    // temporary RetiredMemBlock so a bad_alloc can NEVER destroy them before waitIdle()!
    if (m_retiredMemBlocks.size() == m_retiredMemBlocks.capacity()) {
        try {
            const size_t newCap = m_retiredMemBlocks.capacity()
                ? (m_retiredMemBlocks.capacity() * 2u) : 512u;
            m_retiredMemBlocks.reserve(newCap);
        } catch (const std::bad_alloc&) {
            waitForTextureUploads();
            waitIdle();
            pumpRetiredImageMemory(true);
            if (m_frameActive && m_retiredMemBlocks.size() < m_retiredMemBlocks.capacity()) {
                m_retiredMemBlocks.push_back(RetiredMemBlock{
                    OwnedMemBlock(std::move(block), storage), aligned, m_frameCount + 4
                });
                m_retiredMemBytes += aligned;
                return;
            }
            block = {};
            if (storage) std::free(storage);
            if (aligned > 0) {
                m_imageMemUsed = (aligned <= m_imageMemUsed) ? (m_imageMemUsed - aligned) : 0;
            }
            return;
        }
    }
    m_retiredMemBlocks.push_back(RetiredMemBlock{
        OwnedMemBlock(std::move(block), storage), aligned, m_frameCount + 4
    });
    m_retiredMemBytes += aligned;
}

void GpuDevice::deferFreeImageMemory(dk::UniqueMemBlock&& block, uint32_t size) {
    deferFreeImageMemoryImpl(std::move(block), nullptr, size);
}

void GpuDevice::deferFreeImageMemory(OwnedMemBlock&& mem, uint32_t size) {
    void* storage = mem.storage;
    mem.storage = nullptr;
    deferFreeImageMemoryImpl(std::move(mem.block), storage, size);
}

void GpuDevice::pumpRetiredImageMemory(bool forceAll) {
    if (m_retiredMemBlocks.empty())
        return;
    size_t write = 0;
    const uint64_t currentFrameReady = m_frameCount + 4;
    for (size_t i = 0; i < m_retiredMemBlocks.size(); ++i) {
        auto& item = m_retiredMemBlocks[i];
        // When forceAll runs mid-frame (m_frameActive == true), never destroy blocks
        // retired during THIS unsubmitted frame (readyFrame >= m_frameCount + 4), as
        // the active command buffer may still sample them!
        const bool canReclaim = forceAll
            ? (!m_frameActive || item.readyFrame < currentFrameReady)
            : (item.readyFrame <= m_frameCount);
        if (canReclaim) {
            if (item.size > 0) {
                m_imageMemUsed = (item.size <= m_imageMemUsed) ? (m_imageMemUsed - item.size) : 0;
                m_retiredMemBytes = (item.size <= m_retiredMemBytes) ? (m_retiredMemBytes - item.size) : 0;
            }
            item.mem.reset();
        } else {
            if (write != i) m_retiredMemBlocks[write] = std::move(item);
            ++write;
        }
    }
    m_retiredMemBlocks.resize(write);
    if (m_retiredMemBlocks.empty()) m_retiredMemBytes = 0;
}

void GpuDevice::freeImageMemory(uint32_t size) {
    // A Texture owns a standalone dk::MemBlock which is released immediately
    // after this bookkeeping hook returns. Waiting only for the upload queue
    // is insufficient: an already submitted graphics frame may still sample
    // that image, producing a GPU read page fault when edit-mode destroys its
    // temporary ghost texture. Drain both upload work and graphics work before
    // allowing the MemBlock destructor to run.
    waitForTextureUploads();
    waitIdle();
    if (size == 0)
        return;
    size = (size + kGpuAlign - 1) & ~(kGpuAlign - 1);
    if (size <= m_imageMemUsed)
        m_imageMemUsed -= size;
    else
        m_imageMemUsed = 0;
}

GpuDevice::ImageAlloc GpuDevice::allocImageFromPool(uint32_t size, uint32_t alignment) {
    if (size == 0 || size > UINT32_MAX - (kGpuAlign - 1))
        return {};
    if (alignment < kGpuAlign) alignment = kGpuAlign;
    size = (size + kGpuAlign - 1) & ~(kGpuAlign - 1);

    // Try to fit in an existing chunk first (full chunkSize is already accounted in m_imageMemUsed!).
    for (auto& chunk : m_imageChunks) {
        uint32_t aligned = 0;
        if ((alignment & (alignment - 1u)) == 0u) {
            aligned = (chunk.used + alignment - 1u) & ~(alignment - 1u);
        } else {
            aligned = ((chunk.used + alignment - 1u) / alignment) * alignment;
        }
        if (aligned >= chunk.used && aligned <= chunk.size && size <= chunk.size - aligned) {
            chunk.used = aligned + size;
            return {chunk.mem.block, aligned};
        }
    }

    // Need a new chunk — account full chunkSize (no alignment/tail undercount!) and
    // verify budget + process headroom against the full chunkSize.
    uint32_t chunkSize = std::max(kImageChunkSize, size);
    chunkSize = (chunkSize + kGpuAlign - 1) & ~(kGpuAlign - 1);

    bool headroomOk = hasSafeProcessHeadroom(chunkSize, false);
    if ((chunkSize > m_imageBudget || m_imageMemUsed > m_imageBudget - chunkSize || !headroomOk) &&
        !m_retiredMemBlocks.empty()) {
        waitForTextureUploads();
        waitIdle();
        pumpRetiredImageMemory(true);
        headroomOk = hasSafeProcessHeadroom(chunkSize, false);
    }
    if (chunkSize > m_imageBudget || m_imageMemUsed > m_imageBudget - chunkSize) {
        GpuDevice::logGpu("[GpuDevice] pool budget exceeded (%llu + %u > %llu)\n",
                          (unsigned long long)m_imageMemUsed, chunkSize,
                          (unsigned long long)m_imageBudget);
        return {};
    }
    if (!headroomOk) {
        GpuDevice::logGpu("[GpuDevice] pool refusing %u chunk bytes (low process/heap headroom)\n", chunkSize);
        return {};
    }

    void* storage = ::memalign(kGpuAlign, chunkSize);
    if (!storage) {
        GpuDevice::logGpu("[GpuDevice] pool memalign failed (%u bytes)\n", chunkSize);
        return {};
    }
    auto blk = dk::MemBlockMaker{m_dev, chunkSize}
        .setFlags(DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)
        .setStorage(storage)
        .create();
    if (!blk) {
        std::free(storage);
        GpuDevice::logGpu("[GpuDevice] pooled image allocation failed (%u bytes)\n",
                          chunkSize);
        return {};
    }
    m_imageChunks.push_back({OwnedMemBlock(std::move(blk), storage), chunkSize, size});
    m_imageMemUsed += chunkSize;
    m_poolMemUsed  += chunkSize;
    return {m_imageChunks.back().mem.block, 0};
}

void GpuDevice::resetImagePool() {
    if (!m_imageChunks.empty()) {
        waitForTextureUploads();
        waitIdle();
        m_imageChunks.clear();
    }
    // Only subtract pool memory; individual allocations remain tracked.
    if (m_poolMemUsed <= m_imageMemUsed)
        m_imageMemUsed -= m_poolMemUsed;
    else
        m_imageMemUsed = 0;
    m_poolMemUsed = 0;
}

void GpuDevice::waitForUploadSlot(int idx) {
    auto& slot = m_uploadSlots[idx];
    if (!slot.inFlight)
        return;
    // Always flush before waiting so an unflushed fence can NEVER deadlock!
    m_queue.flush();
    slot.fence.wait();
    slot.inFlight = false;
}

void GpuDevice::flushUploadSlot(int idx) {
    auto& slot = m_uploadSlots[idx];
    // Ensure copied texels are visible to subsequent 3D/fragment texture reads
    // submitted on the same queue without requiring a CPU-side waitIdle().
    slot.cmdbuf.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    slot.cmdbuf.signalFence(slot.fence);
    m_queue.submitCommands(slot.cmdbuf.finishList());
    // Flush immediately so any later fence wait never blocks on an unflushed queue.
    m_queue.flush();
    slot.inFlight = true;
}

void GpuDevice::flushPendingUploadBatch() {
    if (!m_uploadSlotPrepared)
        return;
    m_uploadSlotPrepared = false;
    if (m_uploadBatchCount == 0)
        return;
    flushUploadSlot(m_uploadSlot);
    m_uploadSlot = (m_uploadSlot + 1) % NUM_UPLOAD_SLOTS;
    m_uploadBatchCount = 0;
}

bool GpuDevice::uploadTexture(dk::Image& dst, const void* pixels, uint32_t size,
                              uint32_t w, uint32_t h)
{
    // deko3d does not report a bad upload, it calls svcBreak: a crash report
    // resolving to dk::detail::RaiseError under ImageLayout::calcLevelOffset is
    // what that looks like, and one arrived from a 1TB card where the menu had
    // uploaded a great many icons. Nothing here checked the arguments first, so
    // a zero-sized or mismatched upload took the process with it instead of
    // failing. These are the cases that can be caught without asking deko3d.
    if (!pixels || size == 0 || w == 0 || h == 0) {
        std::fprintf(stderr,
                     "[GpuDevice] refusing texture upload %ux%u size=%u pixels=%p\n",
                     w, h, size, pixels);
        return false;
    }
    if (size < (uint64_t)w * h * 4) {
        std::fprintf(stderr,
                     "[GpuDevice] refusing texture upload %ux%u: %u bytes is short of %llu\n",
                     w, h, size, (unsigned long long)((uint64_t)w * h * 4));
        return false;
    }

    // Stream oversized textures in horizontal row strips alternating across ALL
    // pre-allocated upload slots (overlapping CPU memcpy with GPU DMA) and waiting
    // once at the end — ZERO dynamic dk::MemBlockMaker::create() calls!
    auto uploadOversizedSync = [&]() -> bool {
        const uint64_t rowBytes64 = static_cast<uint64_t>(w) * 4ull;
        if (rowBytes64 == 0) return false;
        const uint32_t rowBytes = static_cast<uint32_t>(rowBytes64);
        const auto* srcBytes    = static_cast<const uint8_t*>(pixels);
        dk::ImageView view{dst};

        uint32_t y = 0;
        while (y < h) {
            const int idx = m_uploadSlot;
            waitForUploadSlot(idx);
            auto& s = m_uploadSlots[idx];
            if (!s.stagingPool.cpuBase || rowBytes64 > s.stagingPool.size) {
                GpuDevice::logGpu("[GpuDevice] staging pool (%u B) too small for %ux%u row (%llu B)\n",
                                  s.stagingPool.size, w, h, (unsigned long long)rowBytes64);
                waitForTextureUploads();
                return false;
            }
            const uint32_t maxRows = std::max<uint32_t>(1u, s.stagingPool.size / rowBytes);
            const uint32_t stripH  = std::min<uint32_t>(maxRows, h - y);
            const size_t stripBytes = static_cast<size_t>(stripH) * static_cast<size_t>(rowBytes);

            std::memcpy(s.stagingPool.cpuBase,
                        srcBytes + static_cast<size_t>(y) * static_cast<size_t>(rowBytes),
                        stripBytes);
            s.cmdbuf.clear();
            s.cmdbuf.addMemory(s.cmdPool.block, 0, kUploadCmdBufSize);
            s.cmdbuf.copyBufferToImage(
                {s.stagingPool.gpuAddr(0), 0, 0},
                view,
                {0, y, 0, w, stripH, 1});
            if (y + stripH >= h) {
                s.cmdbuf.barrier(DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
            }
            s.cmdbuf.signalFence(s.fence);
            m_queue.submitCommands(s.cmdbuf.finishList());
            m_queue.flush();
            s.inFlight = true;

            m_uploadSlot = (idx + 1) % NUM_UPLOAD_SLOTS;
            y += stripH;
        }
        // Wait once at the end after all alternating strip copies finish.
        waitForTextureUploads();
        return true;
    };

    const bool batching = (m_uploadBatchDepth > 0 || m_frameActive);
    if (batching) {
        auto* slot = &m_uploadSlots[m_uploadSlot];
        if (size > slot->stagingPool.size) {
            flushPendingUploadBatch();
            return uploadOversizedSync();
        }

        if (!m_uploadSlotPrepared) {
            waitForUploadSlot(m_uploadSlot);
            slot = &m_uploadSlots[m_uploadSlot];
            slot->stagingPool.used = 0;
            slot->cmdbuf.clear();
            slot->cmdbuf.addMemory(slot->cmdPool.block, 0, kUploadCmdBufSize);
            m_uploadBatchCount = 0;
            m_uploadSlotPrepared = true;
        }

        constexpr unsigned kMaxCopiesPerUploadCmdBuf = 256u;
        uint32_t stagingOffset = (m_uploadBatchCount < kMaxCopiesPerUploadCmdBuf)
            ? slot->stagingPool.alloc(size, 256)
            : UINT32_MAX;
        if (stagingOffset == UINT32_MAX && m_uploadBatchCount > 0) {
            // Staging slot or cmdbuf cap reached mid-batch: flush with fence and
            // rotate to the other upload slot instead of failing or overflowing!
            flushUploadSlot(m_uploadSlot);
            m_uploadSlot = (m_uploadSlot + 1) % NUM_UPLOAD_SLOTS;
            waitForUploadSlot(m_uploadSlot);
            slot = &m_uploadSlots[m_uploadSlot];
            slot->stagingPool.used = 0;
            slot->cmdbuf.clear();
            slot->cmdbuf.addMemory(slot->cmdPool.block, 0, kUploadCmdBufSize);
            m_uploadBatchCount = 0;
            stagingOffset = slot->stagingPool.alloc(size, 256);
        }
        if (stagingOffset == UINT32_MAX) {
            GpuDevice::logGpu("[GpuDevice] upload batch staging budget exceeded (%u bytes)\n", size);
            return false;
        }

        std::memcpy(slot->stagingPool.cpuAddr(stagingOffset), pixels, size);
        dk::ImageView view{dst};
        slot->cmdbuf.copyBufferToImage(
            {slot->stagingPool.gpuAddr(stagingOffset), 0, 0},
            view,
            {0, 0, 0, w, h, 1});
        ++m_uploadBatchCount;
        return true;
    }

    // Fenced double-buffered upload ring: wait only for this slot's prior
    // fence (if still in flight), submit + flush, and rotate — avoids stalling
    // the entire graphics pipeline with m_queue.waitIdle() on every texture.
    waitForUploadSlot(m_uploadSlot);
    auto& slot = m_uploadSlots[m_uploadSlot];

    if (size <= slot.stagingPool.size && slot.stagingPool.cpuBase) {
        std::memcpy(slot.stagingPool.cpuBase, pixels, size);
        slot.cmdbuf.clear();
        slot.cmdbuf.addMemory(slot.cmdPool.block, 0, kUploadCmdBufSize);
        dk::ImageView view{dst};
        slot.cmdbuf.copyBufferToImage(
            {slot.stagingPool.gpuAddr(0), 0, 0},
            view,
            {0, 0, 0, w, h, 1});
        flushUploadSlot(m_uploadSlot);
        m_uploadSlot = (m_uploadSlot + 1) % NUM_UPLOAD_SLOTS;
        return true;
    }

    return uploadOversizedSync();
}

void GpuDevice::beginTextureUploadBatch() {
    ++m_uploadBatchDepth;
}

void GpuDevice::waitForTextureUploads() {
    flushPendingUploadBatch();
    bool any = false;
    for (int i = 0; i < NUM_UPLOAD_SLOTS; ++i) {
        if (m_uploadSlots[i].inFlight) {
            any = true;
            break;
        }
    }
    if (!any)
        return;
    // Guarantee the GPU queue has flushed all upload fences before blocking
    // (otherwise waiting on an unflushed fence deadlocks permanently!).
    m_queue.flush();
    for (int i = 0; i < NUM_UPLOAD_SLOTS; ++i) {
        if (m_uploadSlots[i].inFlight) {
            m_uploadSlots[i].fence.wait();
            m_uploadSlots[i].inFlight = false;
        }
    }
}

void GpuDevice::endTextureUploadBatch() {
    if (m_uploadBatchDepth == 0)
        return;
    --m_uploadBatchDepth;
    if (m_uploadBatchDepth == 0 && !m_frameActive) {
        flushPendingUploadBatch();
    }
}

void GpuDevice::abortTextureUploadBatch() {
    m_uploadBatchDepth = 0;
    flushPendingUploadBatch();
}

void GpuDevice::shutdown() {
    abortTextureUploadBatch();
    abortFrame();
    waitForTextureUploads();
    if (m_queue) m_queue.waitIdle();
    m_frameActive = false;
    pumpRetiredImageMemory(true);
    m_swapchain    = {};
    for (int i = 0; i < NUM_FB; ++i)
        m_cmdbuf[i] = {};
    for (int i = 0; i < NUM_UPLOAD_SLOTS; ++i) {
        m_uploadSlots[i].cmdbuf = {};
        m_uploadSlots[i].inFlight = false;
    }
    m_queue        = {};
    m_imageChunks.clear();
    m_imageMemUsed = 0;
    m_retiredMemBytes = 0;
    m_poolMemUsed  = 0;
    m_frameCount   = 0;
    m_fbPool      = {};
    m_dsPool      = {};
    m_offPool     = {};
    m_offscreenReady = false;
    for (int i = 0; i < NUM_FB; ++i)
        m_cmdPool[i] = {};
    for (int i = 0; i < NUM_UPLOAD_SLOTS; ++i) {
        m_uploadSlots[i].cmdPool = {};
        m_uploadSlots[i].stagingPool = {};
    }
    m_codePool    = {};
    m_dataPool  = {};
    m_imagePool = {};
    m_dev       = {};
}

} // namespace nxui

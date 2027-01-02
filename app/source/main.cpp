#include "core/AssetPath.hpp"
#include "core/ClockWrap.hpp"
#include "core/DisplayFit.hpp"
#include "ui/ChrysalisApp.hpp"
#include <nxui/Application.hpp>
#include <nxui/core/GpuDevice.hpp>
#include <nxui/core/Renderer.hpp>
#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <curl/curl.h>
#include <switch.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <memory>

namespace {
std::atomic<bool> g_lingeringNet{false};
std::atomic<bool> g_pendingRebootAfterExit{false};
std::atomic<int> g_liveOpMode{-1};
#ifdef CHRYSALIS_QLAUNCH
u64 g_managedLayerId = 0;
int g_lastOpMode = -1;
#endif
} // namespace

namespace chrysalis::display {

void setLingeringNetworkThreads(bool lingering) {
    if (lingering) g_lingeringNet.store(true, std::memory_order_release);
}
bool hasLingeringNetworkThreads() {
    return g_lingeringNet.load(std::memory_order_acquire);
}
void requestPendingRebootAfterExit() {
    g_pendingRebootAfterExit.store(true, std::memory_order_release);
}
bool hasPendingRebootAfterExit() {
    return g_pendingRebootAfterExit.load(std::memory_order_acquire);
}

bool notifyOmmTvSettingsChanged() {
    Service omm{};
    if (R_FAILED(smGetService(&omm, "omm"))) return false;
    Result rc = serviceDispatch(&omm, 13); // UpdateDefaultDisplayResolution
    serviceClose(&omm);
    return R_SUCCEEDED(rc);
}

bool readTvUnderscan(uint32_t& outUnderscan) {
    SetSysTvSettings tv{};
    if (R_FAILED(setsysGetTvSettings(&tv))) return false;
    outUnderscan = std::clamp<uint32_t>(tv.underscan, 0u, 20u);
    return true;
}

bool setTvUnderscanAndApply(uint32_t underscan) {
    SetSysTvSettings tv{};
    if (R_FAILED(setsysGetTvSettings(&tv))) return false;
    tv.underscan = std::clamp<uint32_t>(underscan, 0u, 20u);
    if (R_FAILED(setsysSetTvSettings(&tv))) return false;
    notifyOmmTvSettingsChanged(); // Best-effort live display refresh
    return true;
}

int queryLiveOperationMode() {
    Service* csg = appletGetServiceSession_CommonStateGetter();
    if (csg && serviceIsActive(csg)) {
        u8 mode = 0;
        if (R_SUCCEEDED(serviceDispatchOut(csg, 5, mode))) {
            const int resolved = (mode == static_cast<u8>(AppletOperationMode_Console))
                ? static_cast<int>(AppletOperationMode_Console)
                : static_cast<int>(AppletOperationMode_Handheld);
            g_liveOpMode.store(resolved, std::memory_order_release);
            return resolved;
        }
    }
    const int cached = g_liveOpMode.load(std::memory_order_acquire);
    if (cached >= 0) return cached;
    return static_cast<int>(appletGetOperationMode());
}

void setLiveOperationMode(int operationMode) {
    if (operationMode >= 0) {
        const int resolved = (operationMode == static_cast<int>(AppletOperationMode_Console))
            ? static_cast<int>(AppletOperationMode_Console)
            : static_cast<int>(AppletOperationMode_Handheld);
        g_liveOpMode.store(resolved, std::memory_order_release);
    }
}

int cachedLiveOperationMode() {
    const int cached = g_liveOpMode.load(std::memory_order_acquire);
    if (cached >= 0) return cached;
    return static_cast<int>(appletGetOperationMode());
}

bool applyScreenFit(int operationMode) {
    if (operationMode >= 0) {
        setLiveOperationMode(operationMode);
    }
#ifdef CHRYSALIS_QLAUNCH
    if (g_managedLayerId == 0) return false;
    ViLayer layer{};
    layer.initialized = true;
    layer.layer_id = g_managedLayerId;

    int resolved = operationMode;
    if (resolved < 0) resolved = queryLiveOperationMode();
    if (resolved == g_lastOpMode) return true;

    if (resolved != static_cast<int>(AppletOperationMode_Console)) {
        Result rc = viSetLayerSize(&layer, 1280, 720);
        if (R_SUCCEEDED(rc)) {
            viSetLayerPosition(&layer, 0.f, 0.f);
            g_lastOpMode = resolved;
        }
        return R_SUCCEEDED(rc);
    }

    Result rc = viSetLayerSize(&layer, 1920, 1080);
    if (R_SUCCEEDED(rc)) {
        viSetLayerPosition(&layer, 0.f, 0.f);
        g_lastOpMode = resolved;
        notifyOmmTvSettingsChanged();
    }
    return R_SUCCEEDED(rc);
#else
    (void)operationMode;
    return true;
#endif
}

} // namespace chrysalis::display

extern "C" {
    void __libnx_init_time(void);
    void __nx_win_init(void);
    void __nx_win_exit(void);
    extern char* fake_heap_start;
    extern char* fake_heap_end;

    static size_t g_chrysalisHeapSize = 0;
    static Thread* g_mainThread = nullptr;

    // Shared descending heap ladder for BOTH QLaunch and standalone NRO mode
    // (honoring hbloader/hbmenu heap override when present, adding 48/32 MiB
    // emergency rungs, and aborting cleanly via diagAbortWithResult if granted == 0).
    void __libnx_initheap(void) {
        if (envHasHeapOverride()) {
            void* addr = envGetHeapOverrideAddr();
            const size_t granted = static_cast<size_t>(envGetHeapOverrideSize());
            if (!addr || granted == 0) {
                diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
            }
            g_chrysalisHeapSize = granted;
            fake_heap_start = static_cast<char*>(addr);
            fake_heap_end   = static_cast<char*>(addr) + granted;
            return;
        }

        static constexpr size_t kLadder[] = {
            288u * 1024u * 1024u,
            256u * 1024u * 1024u,
            224u * 1024u * 1024u,
            192u * 1024u * 1024u,
            160u * 1024u * 1024u,
            128u * 1024u * 1024u,
            96u  * 1024u * 1024u,
            80u  * 1024u * 1024u,
            64u  * 1024u * 1024u,
            48u  * 1024u * 1024u,
            32u  * 1024u * 1024u,
        };
        size_t ceiling = 0;
        u64 total = 0, used = 0;
        if (R_SUCCEEDED(svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0)) &&
            R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)) &&
            total > used) {
            const size_t avail = static_cast<size_t>(total - used);
            // Adaptive kernel/GPU headroom: keeps 64 MiB on roomy OLED/boot pools
            // while still granting 48–96 MiB heap cleanly on Switch 1 + sysmodules
            // or Applet Mode with a suspended game in RAM!
            const size_t headroom = (avail >= 160u * 1024u * 1024u) ? (64u * 1024u * 1024u)
                                  : (avail >= 96u  * 1024u * 1024u) ? (32u * 1024u * 1024u)
                                  : (avail >= 64u  * 1024u * 1024u) ? (16u * 1024u * 1024u)
                                                                    : (8u  * 1024u * 1024u);
            ceiling = (avail > headroom) ? (avail - headroom) : 0;
        }
        const size_t minRung = kLadder[std::size(kLadder) - 1];
        void* addr = nullptr;
        size_t granted = 0;
        for (size_t req : kLadder) {
            if (ceiling != 0 && req > ceiling && req > minRung) continue;
            if (R_SUCCEEDED(svcSetHeapSize(&addr, req)) && addr) {
                granted = req;
                break;
            }
        }
        if (granted == 0 || !addr) {
            diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
        }
        g_chrysalisHeapSize = granted;
        fake_heap_start = static_cast<char*>(addr);
        fake_heap_end   = static_cast<char*>(addr) + granted;
    }
} // extern "C"

namespace chrysalis {
size_t chrysalisHeapSizeBytes() { return g_chrysalisHeapSize; }
} // namespace chrysalis

extern "C" {
#ifdef CHRYSALIS_QLAUNCH
    u32 __nx_applet_type = AppletType_LibraryApplet;
    u32 __nx_fs_num_sessions = 1;
    TimeServiceType __nx_time_service_type = TimeServiceType_Menu;
    extern u64 __nx_vi_layer_id;

    static bool g_okNs = false, g_okAcc = false, g_okPdm = false, g_okPsm = false;
    static bool g_okNifm = false, g_okPl = false;
    static bool g_okCapsa = false, g_okSetsys = false;
    static bool g_okSock = false;

    void __appInit(void) {
        g_mainThread = threadGetSelf();
        if (R_FAILED(smInitialize())) diagAbortWithResult(MAKERESULT(Module_Libnx, 500));
        if (R_FAILED(fsInitialize())) diagAbortWithResult(MAKERESULT(Module_Libnx, 501));
        if (R_FAILED(appletInitialize())) diagAbortWithResult(MAKERESULT(Module_Libnx, 502));
        hidInitialize();

        // Seed clock once and IMMEDIATELY close timeInitialize() (frees 5-6 global
        // glue/time IPC sessions so sysmodule-heavy Switches never hit 2021-0003!).
        // Also avoid pinning rare/unused services (set, hidsys, lbl, spsm).
        chrysalis::clock::seedFromLibnxOnce();

        g_okSetsys = R_SUCCEEDED(setsysInitialize());
        g_okPl     = R_SUCCEEDED(plInitialize(PlServiceType_User));
        g_okPsm    = R_SUCCEEDED(psmInitialize());
        g_okAcc    = R_SUCCEEDED(accountInitialize(AccountServiceType_System));
        g_okPdm    = R_SUCCEEDED(pdmqryInitialize());
        g_okNifm   = R_SUCCEEDED(nifmInitialize(NifmServiceType_User));
        g_okCapsa  = R_SUCCEEDED(capsaInitialize());

        // Mandatory in custom __appInit: populate hosversionGet() so ns/hid/vi/haze work!
        if (g_okSetsys) {
            SetSysFirmwareVersion fw{};
            if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw))) {
                hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro) | BIT(31));
            }
        }

        if (R_FAILED(fsdevMountSdmc())) {
            svcSleepThread(100'000'000ULL);
            fsdevMountSdmc();
        }

        g_okNs = R_SUCCEEDED(nsInitialize());

        // Single VI/layer probe before __nx_win_init to avoid LibnxError_BadGfxInit panic!
        {
            auto failProbe = [](const char* step, Result rc) {
                std::error_code ec;
                std::filesystem::create_directories("sdmc:/config/ChrysalisNX", ec);
                if (FILE* f = std::fopen("sdmc:/config/ChrysalisNX/last_gfx_fail.txt", "w")) {
                    std::fprintf(f, "step=%s rc=0x%X\n", step, rc);
                    std::fflush(f);
                    std::fclose(f);
                    fsdevCommitDevice("sdmc");
                }
                svcExitProcess();
            };
            Result vrc = viInitialize(ViServiceType_Default);
            if (R_FAILED(vrc)) failProbe("viInitialize", vrc);
            ViDisplay disp{};
            ViLayer lyr{};
            vrc = viOpenDefaultDisplay(&disp);
            if (R_FAILED(vrc)) { viExit(); failProbe("viOpenDefaultDisplay", vrc); }
            vrc = viCreateLayer(&disp, &lyr);
            if (R_SUCCEEDED(vrc)) viCloseLayer(&lyr);
            viCloseDisplay(&disp);
            viExit();
            if (R_FAILED(vrc)) failProbe("viCreateLayer", vrc);
        }

        u64 managedId = 0;
        if (R_SUCCEEDED(appletCreateManagedDisplayLayer(&managedId))) {
            g_managedLayerId = managedId;
            __nx_vi_layer_id = managedId;
        }
        __nx_win_init();
        if (g_managedLayerId) {
            chrysalis::display::applyScreenFit(-1);
        }
        // 6 BSD sessions instead of default 3 (SwitchU ThemeHttp.cpp pattern),
        // stepping down 6 -> 4 -> default so sysmodule-heavy Switches never fail init.
        SocketInitConfig sockCfg = *socketGetDefaultInitConfig();
        sockCfg.num_bsd_sessions = 6;
        Result sockRc = socketInitialize(&sockCfg);
        if (R_FAILED(sockRc)) {
            sockCfg.num_bsd_sessions = 4;
            sockRc = socketInitialize(&sockCfg);
        }
        if (R_FAILED(sockRc)) sockRc = socketInitializeDefault();
        g_okSock = R_SUCCEEDED(sockRc);
    }

    void __appExit(void) {
        // NEVER tear down NWindow / VI / services from a non-main thread (e.g. if a
        // third-party library ever calls abort()/_exit() on a background thread):
        // calling __nx_win_exit() off the render thread destroys NWindow mid-present
        // and triggers 2359-0001 (DkResult_Fail) in dkQueuePresentImage!
        if (g_mainThread && threadGetSelf() != g_mainThread) {
            svcExitProcess();
            return;
        }
        const bool lingering = chrysalis::display::hasLingeringNetworkThreads();
        __nx_win_exit();
        if (g_okSock && !lingering) socketExit();
        if (g_okNs)     nsExit();
        if (g_okCapsa)  capsaExit();
        if (g_okNifm && !lingering) nifmExit();
        if (g_okPdm)    pdmqryExit();
        if (g_okAcc)    accountExit();
        if (g_okPsm)    psmExit();
        if (g_okPl)     plExit();
        if (g_okSetsys) setsysExit();
        hidExit();
        appletExit();
        if (!lingering) {
            fsdevUnmountAll();
            fsExit();
            smExit();
        }
    }
#else
    u32 __nx_applet_type = AppletType_Application;

    void userAppInit(void) {
        g_mainThread = threadGetSelf();
    }

    // Guarded standalone NRO __appExit() matching QLaunch's g_mainThread and
    // lingering-thread protection so abandoned workers never hit torn-down
    // fsdev/fs/time/sm handles during exit!
    void __appExit(void) {
        if (g_mainThread && threadGetSelf() != g_mainThread) {
            svcExitProcess();
            return;
        }
        const bool lingering = chrysalis::display::hasLingeringNetworkThreads();
        __nx_win_exit();
        if (!lingering) {
            fsdevUnmountAll();
            fsExit();
            timeExit();
        }
        hidExit();
        appletExit();
        if (!lingering) {
            smExit();
        }
    }
#endif
}

namespace chrysalis {
size_t chrysalisFreeHeapBytes() {
    return nxui::GpuDevice::freeHeapBytes();
}
} // namespace chrysalis

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    if (!g_mainThread) g_mainThread = threadGetSelf();

#ifndef CHRYSALIS_QLAUNCH
    const bool okRomfs  = R_SUCCEEDED(romfsInit());
    SocketInitConfig sockCfg = *socketGetDefaultInitConfig();
    sockCfg.num_bsd_sessions = 6;
    Result sockRc = socketInitialize(&sockCfg);
    if (R_FAILED(sockRc)) {
        sockCfg.num_bsd_sessions = 4;
        sockRc = socketInitialize(&sockCfg);
    }
    if (R_FAILED(sockRc)) sockRc = socketInitializeDefault();
    const bool okSock   = R_SUCCEEDED(sockRc);
    const bool okNs     = R_SUCCEEDED(nsInitialize());
    const bool okAcc    = R_SUCCEEDED(accountInitialize(AccountServiceType_Application));
    const bool okPdm    = R_SUCCEEDED(pdmqryInitialize());
    const bool okPsm    = R_SUCCEEDED(psmInitialize());
    const bool okNifm   = R_SUCCEEDED(nifmInitialize(NifmServiceType_User));
    chrysalis::clock::seedFromLibnxOnce();
    const bool okPl     = R_SUCCEEDED(plInitialize(PlServiceType_User));
    const bool okCapsa  = R_SUCCEEDED(capsaInitialize());
    const bool okSetsys = R_SUCCEEDED(setsysInitialize());
    const bool okSpsm   = R_SUCCEEDED(spsmInitialize());
#endif

    curl_global_init(CURL_GLOBAL_DEFAULT);
    // Do NOT pass SDL_INIT_AUDIO here (CardsNX pattern): AudioService opens
    // SDL2's audout backend asynchronously after the first frames render.
    SDL_Init(0);
    TTF_Init();

    nxui::Renderer::setShaderBasePath(chrysalis::assetPath("shaders/"));
    nxui::GpuDevice::setDocked1080pAllowed(chrysalis::Config::peekDocked1080p());

    {
        nxui::Application app;
        app.setActivity(std::make_unique<chrysalis::ChrysalisApp>());
        if (app.initialize()) {
            app.run();
        }
        app.shutdown();
    }

    TTF_Quit();
    SDL_Quit();
    const bool lingering = chrysalis::display::hasLingeringNetworkThreads();
    if (!lingering) {
        curl_global_cleanup();
    }

#ifndef CHRYSALIS_QLAUNCH
    const bool pendingReboot = chrysalis::display::hasPendingRebootAfterExit();
    // Keep spsm open when pendingReboot is requested so we can promote .nro.new
    // after romfsExit() + fsdevCommitDevice("sdmc") and then call spsmShutdown(true).
    if (okSetsys) setsysExit();
    if (okCapsa)  capsaExit();
    if (okPl)     plExit();
    if (okNifm && !lingering) nifmExit();
    if (okPsm)    psmExit();
    if (okPdm)    pdmqryExit();
    if (okAcc)    accountExit();
    if (okNs)     nsExit();
    if (okSock && !lingering) socketExit();

    if (pendingReboot && lingering) {
        // Brief settle window before unmounting romfs for reboot promotion.
        svcSleepThread(150'000'000ULL);
    }
    if (okRomfs && (!lingering || pendingReboot)) romfsExit();

    // Safe atomic in-app self-updater for standalone NRO mode (supports both v2.0 .nro.new
    // and legacy v1.2.3 _update.nro, verifying NRO0 header + .bak rollback so it can never brick!)
    if (!lingering || pendingReboot) {
        namespace fs = std::filesystem;
        const fs::path target = "sdmc:/switch/ChrysalisNX/ChrysalisNX.nro";
        const fs::path backup = "sdmc:/switch/ChrysalisNX/ChrysalisNX.nro.bak";
        const fs::path candidates[2] = {
            "sdmc:/switch/ChrysalisNX/ChrysalisNX.nro.new",
            "sdmc:/switch/ChrysalisNX/ChrysalisNX_update.nro",
        };
        auto isValidNroFile = [](const fs::path& p) -> bool {
            std::error_code ec;
            if (!fs::is_regular_file(p, ec) || ec) return false;
            const auto sz = fs::file_size(p, ec);
            if (ec || sz <= 1024u * 1024u) return false;
            FILE* f = std::fopen(p.string().c_str(), "rb");
            if (!f) return false;
            uint8_t hdr[0x14]{};
            const bool ok = (std::fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr)) &&
                            (std::memcmp(hdr + 0x10, "NRO0", 4) == 0);
            std::fclose(f);
            return ok;
        };
        for (const fs::path& staged : candidates) {
            if (!isValidNroFile(staged)) continue;
            std::error_code ec;
            const bool hadTarget = fs::is_regular_file(target, ec) && !ec;
            bool backedUp = false;
            if (hadTarget) {
                fs::remove(backup, ec);
                ec.clear();
                fs::rename(target, backup, ec);
                if (ec) continue;
                backedUp = true;
            }
            ec.clear();
            fs::rename(staged, target, ec);
            if (ec) {
                if (backedUp) {
                    ec.clear();
                    fs::rename(backup, target, ec);
                }
            } else {
                if (backedUp) {
                    ec.clear();
                    fs::remove(backup, ec);
                }
                // Clean up any leftover secondary candidate after successful promotion
                for (const fs::path& other : candidates) {
                    if (other != staged) {
                        ec.clear();
                        fs::remove(other, ec);
                    }
                }
                fsdevCommitDevice("sdmc");
                break;
            }
        }
    }

    if (pendingReboot) {
        fsdevCommitDevice("sdmc");
        if (okSpsm) {
            spsmShutdown(true);
        } else if (R_SUCCEEDED(spsmInitialize())) {
            spsmShutdown(true);
            spsmExit();
        }
    }
    if (okSpsm) spsmExit();
#endif
    // Skip C++ static destructors (__call_exitprocs) if background network threads
    // are still lingering so they cannot UAF static containers on exit (C-01).
    // _Exit(0) still runs libnx's guarded __appExit() cleanly without double-exit.
    if (lingering) {
        _Exit(0);
    }
    return 0;
}

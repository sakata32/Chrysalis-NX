#include "ui/ChrysalisApp.hpp"
#include "core/DisplayFit.hpp"
#include <nxui/Application.hpp>
#include <nxui/core/Input.hpp>
#include <switch.h>
#include <switchu/find_controllers.hpp>
#include <switchu/hekate_rtc.hpp>
#include <switchu/sd_commit.hpp>
#include <malloc.h>
#include <sys/statvfs.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <unordered_set>
#include <vector>

namespace chrysalis {

extern size_t chrysalisHeapSizeBytes() __attribute__((weak));

namespace {
namespace fs = std::filesystem;

constexpr float kScreenW  = 1280.f;
constexpr float kScreenH  = 720.f;
constexpr int   kTabCount = 7;

// Cached non-blocking lock-wallpaper list & hit rects (zero 60 FPS disk I/O!)
std::vector<std::string> s_lockWallCandidates;
std::vector<nxui::Rect>  s_sliderTrackRects;
nxui::Rect               s_searchClearRect{};

struct TabMeta {
    const char* name;
    const char* subtitle;
    uint32_t glyph;
};

constexpr TabMeta kTabs[kTabCount] = {
    {"Chrysalis & Home",   "Theme, Accent, Home Layout, Polish, Artwork & Keys",     draw::icon::kSparkle},
    {"Controllers",        "Tester, HD Rumble Haptics, Grip/Order & Hardware",       draw::icon::kGamepad},
    {"Internet & BT",      "Wi-Fi Setup, Bluetooth Audio, IP & Ping Check",          draw::icon::kWifi},
    {"Display & Audio",    "Brightness, OLED, TV Size, SFX Packs, Ambient & Volume", draw::icon::kTv},
    {"Sleep Mode",         "Auto-Sleep Timers, Wake Lock Screen & AC Options",       draw::icon::kBedtime},
    {"Data & Storage",     "Segmented microSD & NAND Space, Speed Test & Art Cache", draw::icon::kStorage},
    {"System & Power",     "Power-User Tools, USB 3.0, Updates, Clock & Power",      draw::icon::kPower},
};

enum class ControlKind : uint8_t {
    Action = 0,
    Toggle,
    Slider,
    Cycle,
    ReadOnly,
};

enum class SetId : int {
    // Tab 0: Chrysalis & Home
    VisualMode = 100,
    AccentPreset,
    AdaptiveAccentGlow,
    AutoDayNight,
    ThemePack,
    CustomLockWallpaper,
    HomeLayout,
    GridColumns,
    ShelfRows,
    SortMode,
    FolderPlacement,
    CategoryPills,
    FolderPeekIcons,
    PlatformBadges,
    PlatformBadgeStyle,
    DockIconStyle,
    CustomizeDock,
    RunSetupWizard,
    GreetingBanner,
    ZlZrPageSkip,
    NowPlayingPill,
    ReturnAnimStyle,
    PortsRetroHome,
    HomebrewFolder,
    GiftWrap,
    ViewHidden,
    VaultOpen,
    VaultPinLock,
    VaultPinChange,
    ResetCustomOrder,
    WebBrowserApp,
    ZeroKeyArt,
    HeroQuality,
    FetchAllSgdb,
    AutoFetchSgdb,
    AutoImportSgdbKey,
    SetSgdbKey,
    SetRaUser,
    SetRaKey,
    SyncRa,
    DiscordRpc,
    DiscordPinLock,
    DiscordPinChange,
    DefaultUser,
    RescanAll,
    MtpToggle,
    CheckUpdate,
    AutoCheckUpdates,

    // Tab 1: Controllers
    CtrlTester = 200,
    FindControllers,
    PairWirelessCtrl,
    GripOrder,
    KeyRemap,
    TactileHaptics,
    Vibration,
    ProWired,
    NfcToggle,
    TouchMode,

    // Tab 2: Internet & BT
    NetStatus = 300,
    NetConnect,
    WifiToggle,
    BtToggle,
    BtAudioScan,
    AirplaneToggle,
    PingTest,
    RefreshNet,

    // Tab 3: Display & Audio
    Brightness = 400,
    AutoBright,
    OledIdleDim,
    Docked1080p,
    BurnIn,
    SystemTheme,
    TvRes,
    TvUnderscan,
    RgbRange,
    TvPower,
    SfxPack,
    AmbientBgmMode,
    UiSfxToggle,
    ConsoleFolderSounds,
    UiSfxVol,
    HomeBgmToggle,
    HomeBgmVol,
    MediaVol,
    FftVisualizer,
    AudioOut,
    HeadphoneMute,

    // Tab 4: Sleep Mode
    HandheldSleep = 500,
    ConsoleSleep,
    MediaSleep,
    WakeAc,
    SleepLockToggle,
    SleepLockWall,
    SleepNow,

    // Tab 5: Data & Storage
    AlbumStorage = 600,
    LibSummary,
    SdBench,
    ClearArt,
    RescanStorage,

    // Tab 6: System & Power
    ToolCompanion = 700,
    ToolSysmodules,
    ToolHbUpdater,
    ToolBackups,
    ToolPlaytimeChart,
    Usb30Force,
    SocTempPill,
    SysCheckUpdate,
    ClockFormat,
    SyncClockHttps,
    SetManualClock,
    NativeAlbum,
    MiiEditor,
    SysSleepNow,
    RebootHekate,
    RestartConsole,
    PowerOffConsole,
    DisableChrysalis,
    ExitToHbMenu,
};

struct SettingRow {
    SetId id;
    const char* section = "";
    std::string label;
    std::string value;
    std::string description;
    uint32_t glyph = draw::icon::kSettings;
    ControlKind kind = ControlKind::Action;
    bool boolState = false;
    float sliderVal = 0.f;
    bool highlight = false;
    bool destructive = false;
    int tabIndex = 0;
};

std::string toLowerAsciiSet(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool containsCaseInsensitive(std::string_view haystack, std::string_view needleLower) {
    if (needleLower.empty()) return true;
    if (haystack.size() < needleLower.size()) return false;
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needleLower.begin(), needleLower.end(),
        [](char a, char b) {
            return static_cast<char>(std::tolower(static_cast<unsigned char>(a))) == b;
        });
    return it != haystack.end();
}

bool isWallpaperImage(const std::string& p) {
    std::string ext = toLowerAsciiSet(fs::path(p).extension().string());
    return (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp");
}

void refreshLockWallpaperCandidates() {
    s_lockWallCandidates.clear();
    std::unordered_set<std::string> seen;
    auto scan = [&](const char* dir) {
        std::error_code ec;
        if (!fs::exists(dir, ec) || ec || !fs::is_directory(dir, ec) || ec) return;
        auto it = fs::recursive_directory_iterator(
            dir, fs::directory_options::skip_permission_denied, ec);
        if (ec) return;
        const fs::recursive_directory_iterator end;
        while (it != end && s_lockWallCandidates.size() < 64) {
            std::error_code fEc;
            if (it->is_regular_file(fEc) && !fEc) {
                std::string p = it->path().string();
                if (isWallpaperImage(p) && seen.insert(p).second) {
                    s_lockWallCandidates.push_back(std::move(p));
                }
            }
            ec.clear();
            it.increment(ec);
            if (ec) { ec.clear(); break; }
        }
    };
    scan(Config::kWallpapersDir);
    scan(Config::kCustomArtDir);
    std::sort(s_lockWallCandidates.begin(), s_lockWallCandidates.end());
}

std::string lockWallpaperDisplayName(const std::string& path) {
    if (path.empty()) return "None (Blurred Hero)";
    return fs::path(path).filename().string();
}

const char* handheldSleepLabel(int plan) {
    switch (plan) {
        case 0: return "1 min";
        case 1: return "3 min";
        case 2: return "5 min";
        case 3: return "10 min";
        case 4: return "30 min";
        default: return "Never";
    }
}

const char* consoleSleepLabel(int plan) {
    switch (plan) {
        case 0: return "1 hour";
        case 1: return "2 hours";
        case 2: return "3 hours";
        case 3: return "6 hours";
        case 4: return "12 hours";
        default: return "Never";
    }
}

const char* tvResLabel(int r) {
    switch (r) {
        case 0: return "Automatic";
        case 1: return "1080p";
        case 2: return "720p";
        case 3: return "480p";
        default: return "Automatic";
    }
}

const char* rgbRangeLabel(int r) {
    switch (r) {
        case 0: return "Automatic";
        case 1: return "Full Range";
        case 2: return "Limited Range";
        default: return "Automatic";
    }
}

const char* audioOutLabel(int m) {
    switch (m) {
        case 0: return "Mono";
        case 1: return "Stereo";
        case 2: return "Surround";
        default: return "Stereo";
    }
}

const char* sortModeLabel(SortMode m) {
    switch (m) {
        case SortMode::LastPlayed:     return "Last Played";
        case SortMode::Alphabetical:   return "A - Z";
        case SortMode::MostPlayed:     return "Most Played";
        case SortMode::FavoritesFirst: return "Favorites First";
        case SortMode::Custom:         return "Custom Order";
        default:                       return "Last Played";
    }
}

const char* browserChoiceLabel(BrowserChoice b) {
    switch (b) {
        case BrowserChoice::Auto:          return "Auto (Best)";
        case BrowserChoice::ChromiumNX:    return "Chromium NX";
        case BrowserChoice::BrowseNX:      return "BrowseNX";
        case BrowserChoice::NetSurf:       return "NetSurf";
        case BrowserChoice::Brewser:       return "Brewser";
        case BrowserChoice::BuiltinApplet: return "Built-in Applet";
        default:                           return "Auto (Best)";
    }
}

const char* ambientBgmLabel(int mode) {
    switch (mode) {
        case 0: return "Off";
        case 2: return "Always Cozy";
        default: return "Auto Fallback";
    }
}

const char* returnAnimLabel(int style) {
    switch (style) {
        case 1: return "Crossfade";
        case 2: return "Off";
        default: return "Smooth Shrink";
    }
}

const char* layoutShortLabel(HomeLayoutMode m) {
    switch (m) {
        case HomeLayoutMode::HeroShelf:    return "Hero + Shelf";
        case HomeLayoutMode::FullGrid:     return "Full Grid";
        case HomeLayoutMode::CinemaCovers: return "Cinema Covers";
        case HomeLayoutMode::DeckStage:    return "PlayStation (Top)";
        default:                           return "Hero + Shelf";
    }
}

const char* modelLabel(SetSysProductModel m) {
    switch (m) {
        case SetSysProductModel_Nx:     return "Nintendo Switch (Erista)";
        case SetSysProductModel_Iowa:   return "Nintendo Switch (Mariko)";
        case SetSysProductModel_Hoag:   return "Nintendo Switch Lite";
        case SetSysProductModel_Aula:   return "Nintendo Switch (OLED)";
        default:                        return "Nintendo Switch";
    }
}

uint64_t directorySizeBytes(const std::string& path, const std::atomic<bool>& stop) {
    uint64_t total = 0;
    std::error_code ec;
    if (!fs::exists(path, ec) || ec || !fs::is_directory(path, ec) || ec) return 0;
    auto it = fs::recursive_directory_iterator(
        path, fs::directory_options::skip_permission_denied, ec);
    if (ec) return 0;
    const fs::recursive_directory_iterator end;
    while (it != end && !stop.load(std::memory_order_relaxed)) {
        std::error_code fEc;
        if (it->is_regular_file(fEc) && !fEc) {
            fEc.clear();
            const uintmax_t sz = it->file_size(fEc);
            if (!fEc && sz != static_cast<uintmax_t>(-1)) {
                total += static_cast<uint64_t>(sz);
            }
        }
        ec.clear();
        it.increment(ec);
        if (ec) { ec.clear(); break; }
    }
    return total;
}

uint64_t scanMultiRootBytes(const char* directDir, const char* emuSubpath, const std::atomic<bool>& stop) {
    uint64_t total = directorySizeBytes(directDir, stop);
    if (stop.load(std::memory_order_relaxed)) return total;
    std::error_code ec;
    const char* emuRoot = "sdmc:/emuMMC";
    if (fs::exists(emuRoot, ec) && !ec && fs::is_directory(emuRoot, ec) && !ec) {
        auto it = fs::directory_iterator(emuRoot, fs::directory_options::skip_permission_denied, ec);
        if (ec) return total;
        const fs::directory_iterator end;
        while (it != end && !stop.load(std::memory_order_relaxed)) {
            std::error_code dEc;
            if (it->is_directory(dEc) && !dEc) {
                fs::path cand = it->path() / emuSubpath;
                dEc.clear();
                if (fs::exists(cand, dEc) && !dEc) {
                    total += directorySizeBytes(cand.string(), stop);
                }
            }
            ec.clear();
            it.increment(ec);
            if (ec) { ec.clear(); break; }
        }
    }
    return total;
}

std::string battBarsText(int lvl, bool chg) {
    if (lvl < 0) return "--";
    int pct = std::clamp(lvl, 0, 4) * 25;
    return std::to_string(pct) + "%" + (chg ? " (Chg)" : "");
}

void sendVibPulse(int side, float amp) {
    HidVibrationDeviceHandle handles[2]{};
    HidNpadIdType npadId = HidNpadIdType_Handheld;
    HidNpadStyleTag style = HidNpadStyleTag_NpadHandheld;

    if (hidGetNpadStyleSet(HidNpadIdType_Handheld) != 0) {
        npadId = HidNpadIdType_Handheld;
        style = HidNpadStyleTag_NpadHandheld;
    } else if (u32 s = hidGetNpadStyleSet(HidNpadIdType_No1); s != 0) {
        npadId = HidNpadIdType_No1;
        if (s & HidNpadStyleTag_NpadJoyDual)       style = HidNpadStyleTag_NpadJoyDual;
        else if (s & HidNpadStyleTag_NpadFullKey)  style = HidNpadStyleTag_NpadFullKey;
        else if (s & HidNpadStyleTag_NpadJoyLeft)  style = HidNpadStyleTag_NpadJoyLeft;
        else if (s & HidNpadStyleTag_NpadJoyRight) style = HidNpadStyleTag_NpadJoyRight;
    }

    const s32 count = (style == HidNpadStyleTag_NpadHandheld || style == HidNpadStyleTag_NpadJoyDual) ? 2 : 1;
    if (R_FAILED(hidInitializeVibrationDevices(handles, count, npadId, style))) return;

    HidVibrationValue vals[2]{};
    for (int i = 0; i < count; ++i) {
        bool active = (amp > 0.001f) && (side == 0 || (side == 1 && i == 0) || (side == 2 && (i == 1 || count == 1)));
        vals[i].amp_low   = active ? amp : 0.f;
        vals[i].freq_low  = 160.f;
        vals[i].amp_high  = active ? (amp * 0.7f) : 0.f;
        vals[i].freq_high = 320.f;
    }
    hidSendVibrationValues(handles, vals, count);
}

bool hasInstalledExefsNsp() {
    std::error_code ec;
    return fs::exists("sdmc:/atmosphere/contents/0100000000001000/exefs.nsp", ec);
}

std::string formatUpdaterValue(const UpdateSnapshot& up) {
    switch (up.state) {
        case UpdateState::Checking:
            return "Checking GitHub...";
        case UpdateState::UpToDate:
            return "Up to Date (v" + up.currentVersion + ")";
        case UpdateState::UpdateAvailable:
            return "v" + up.latestVersion + " Available — Install!";
        case UpdateState::Downloading: {
            if (up.totalBytes > 0) {
                const int pct = std::clamp(static_cast<int>((up.downloadedBytes * 100ULL) / up.totalBytes), 0, 100);
                char buf[64]{};
                std::snprintf(buf, sizeof(buf), "Downloading %d%% (%.1f/%.1f MB)",
                              pct,
                              static_cast<double>(up.downloadedBytes) / 1048576.0,
                              static_cast<double>(up.totalBytes) / 1048576.0);
                return buf;
            }
            return "Downloading...";
        }
        case UpdateState::Installing: {
            if (up.extractTotal > 0) {
                return "Installing " + std::to_string(up.extractDone) + "/" +
                       std::to_string(up.extractTotal) + " files...";
            }
            return "Installing update...";
        }
        case UpdateState::ReadyToReboot:
            return "v" + up.latestVersion + " Ready — Reboot!";
        case UpdateState::Error:
            return up.errorText.empty() ? "Update Failed (Retry)" : (up.errorText + " (Retry)");
        case UpdateState::Idle:
        default:
            return "v" + up.currentVersion + "  •  Check GitHub";
    }
}

uint32_t updaterIcon(const UpdateSnapshot& up) {
    if (up.state == UpdateState::ReadyToReboot) return draw::icon::kRestart;
    if (up.state == UpdateState::UpdateAvailable || up.state == UpdateState::Downloading ||
        up.state == UpdateState::Installing) return draw::icon::kDownload;
    if (up.state == UpdateState::UpToDate) return draw::icon::kCheckCircle;
    if (up.state == UpdateState::Error) return draw::icon::kWarning;
    return draw::icon::kRefresh;
}

} // namespace

// ═════════════════════════════════════════════════════════════════════════════
// ASYNC SYSTEM UTILITIES & SAFE POWER SHUTDOWN (SPLIT m_cacheScanBusy + SLEEP FIX)
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::invalidateSettingsRowsCache() {
    ++m_settingsRowsDirtyGen;
}

bool ChrysalisApp::hasActiveCriticalSdWrite() const {
    return m_lib.moveStatus().active || m_updater.isInstalling() || m_hbUpdater.isBusy();
}

bool ChrysalisApp::syncExternalConfigAfterMtp(bool restartServices) {
    if (restartServices) {
        m_audio.rescanConsoleAudioAsync();
    }
    if (!m_cfg.reloadIfChangedOnDisk()) return false;
    if (restartServices) {
        m_theme.scanPacks();
        m_theme.apply(m_cfg.visualMode, m_cfg.activeThemePack, app().gpu(), app().renderer());
        reloadPlatformBadgeAtlas();
        updateDynamicAccent(1.0f);
        m_heroBlurCacheValid = false;
        ++m_heroReloadGen;
        m_sgdb.reloadGameOverrides();
        m_sgdb.setOptions(m_cfg.sgdbApiKey, m_cfg.autoFetchSgdb);
        m_sgdb.setHighQuality(m_cfg.heroHighQuality);
        m_sgdb.setZeroKeyFallback(m_cfg.zeroKeyArtFallback);
        applyAudioSettings();
        m_daemon.setLockScreenConfig(m_cfg.lockScreenEnabled);
        if (m_lockScreenOpen && !m_cfg.customLockWallpaper.empty()) {
            loadLockWallpaper();
        } else {
            clearLockWallpaper();
        }
        m_ra.shutdown();
        m_ra.initialize(m_cfg.raUsername, m_cfg.raApiKey);
        m_social.updateConfig(m_cfg);
        m_cachedPillRaRev = ~0ULL;
        m_cachedDetailsRaRev = ~0ULL;
        m_cachedGlobalRaRev = ~0ULL;
        m_cachedPillKey.clear();
        syncDockedPresentation();
        {
            const std::string prevKey = selectedEntry() ? selectedEntry()->key : std::string{};
            m_visible.clear();
            m_folderPeekEntries.clear();
            m_lib.applyConsoleOverrides(m_cfg);
            invalidateSettingsRowsCache();
            rebuildVisibleList(true, prevKey);
        }
    }
    return true;
}

void ChrysalisApp::prepareForSleep() {
    if (m_movingIcon) cancelMoveIcon(true);
    m_holdAActive = false;
    m_touchHoldTileIdx = -1;
    if (m_sysSet.btAudioDiscovering && DaemonBridge::isQLaunchBuild()) {
        m_daemon.setBluetoothAudioDiscovering(false);
        m_sysSet.btAudioDiscovering = false;
        invalidateSettingsRowsCache();
    }
    if (m_sysSet.btGamepadPairing && DaemonBridge::isQLaunchBuild()) {
        m_daemon.setBluetoothGamepadPairing(false);
        m_sysSet.btGamepadPairing = false;
        invalidateSettingsRowsCache();
    }
    m_mtp.stop();
    syncExternalConfigAfterMtp(false);
    closeSnapshotsVideo();
    // #234 P2 Fix: enterSleepState() already persists m_cfg.save() — never double-save on sleep!
    const bool alreadySleeping = m_sleeping;
    enterSleepState();
    if (alreadySleeping) {
        m_cfg.saveSync();
    }
    switchu::commitSdCard("chrysalis-sleep");
}

void ChrysalisApp::rebootToHekateStandalone() {
    SetSysProductModel model = SetSysProductModel_Invalid;
    if (R_FAILED(setsysGetProductModel(&model)) || model == SetSysProductModel_Invalid) {
        showToast("Unable to detect console model — Hekate reboot cancelled", 3.0f);
        return;
    }
    if (model != SetSysProductModel_Nx) {
        switchu::hekate_rtc::requestMenuOnNextBoot();
        spsmShutdown(true);
        return;
    }
    const char* payloadPath = nullptr;
    std::error_code ec;
    for (const char* cand : {"sdmc:/bootloader/update.bin", "sdmc:/atmosphere/reboot_payload.bin"}) {
        ec.clear();
        if (fs::is_regular_file(cand, ec) && !ec) {
            ec.clear();
            const uintmax_t sz = fs::file_size(cand, ec);
            if (!ec && sz > 0 && sz != static_cast<uintmax_t>(-1) && sz <= 0x24000u) {
                payloadPath = cand;
                break;
            }
        }
    }
    if (payloadPath) {
        constexpr size_t kPayloadSize = 0x24000u;
        std::unique_ptr<u8, decltype(&std::free)> payload(
            static_cast<u8*>(::memalign(0x1000u, kPayloadSize)), &std::free);
        if (!payload) {
            showToast("Low memory — unable to load Hekate payload", 3.0f);
            return;
        }
        std::memset(payload.get(), 0, kPayloadSize);
        if (FILE* f = std::fopen(payloadPath, "rb")) {
            size_t got = std::fread(payload.get(), 1, kPayloadSize, f);
            std::fclose(f);
            if (got > 0) {
                u8* buf = payload.get();
                if (got > 0x98 && !buf[0x94] && !buf[0x95] && !buf[0x96] && !buf[0x97]) {
                    buf[0x94] = 0x01;
                    buf[0x95] = 0x00;
                }
                Handle port = 0;
                Result rc = svcConnectToNamedPort(&port, "bpc:ams");
                if (R_SUCCEEDED(rc)) {
                    Service bpcAms{};
                    serviceCreate(&bpcAms, port);
                    rc = serviceDispatch(&bpcAms, 65001,
                        .buffer_attrs = { SfBufferAttr_In | SfBufferAttr_HipcMapAlias },
                        .buffers = { { buf, kPayloadSize } });
                    serviceClose(&bpcAms);
                }
                if (R_SUCCEEDED(rc) && R_SUCCEEDED(bpcInitialize())) {
                    bpcRebootSystem();
                    bpcExit();
                    return;
                }
            }
        }
    }
    showToast("Hekate payload missing (check sdmc:/bootloader/update.bin)", 3.0f);
}

bool ChrysalisApp::prepareSafePowerAction() {
    // V1-H26: NEVER reboot/power-off while OTA install or title storage transfer is actively writing!
    if (m_updater.isInstalling() || m_lib.moveStatus().active) {
        showToast("Wait for active transfer/update to finish first!", 2.6f);
        m_audio.play(SoundId::Back);
        return false;
    }
    if (m_sysSet.btAudioDiscovering && DaemonBridge::isQLaunchBuild()) {
        m_daemon.setBluetoothAudioDiscovering(false);
        m_sysSet.btAudioDiscovering = false;
        invalidateSettingsRowsCache();
    }
    if (m_sysSet.btGamepadPairing && DaemonBridge::isQLaunchBuild()) {
        m_daemon.setBluetoothGamepadPairing(false);
        m_sysSet.btGamepadPairing = false;
        invalidateSettingsRowsCache();
    }
    m_companion.stop();
    m_hbUpdater.cancel();
    m_hbUpdater.shutdown();
    m_mtp.stop();
    syncExternalConfigAfterMtp(false);
    m_updater.cancelDownload();
    m_sgdb.cancelFetchAll();
    m_lockWallGen.fetch_add(1);
    if (m_lockWallThread.joinable()) m_lockWallThread.join();
    m_utilStop.store(true);
    if (m_utilThread.joinable()) m_utilThread.join();
    if (m_cacheScanThread.joinable()) m_cacheScanThread.join();
    m_utilStop.store(false);
    m_ytMusic.stop();
    closeSnapshotsVideo();
    triggerTestRumble(-1);
    m_cfg.saveSync();
    switchu::commitSdCard("chrysalis-power-action");
    if (DaemonBridge::isQLaunchBuild()) {
        m_daemon.notifyMenuClosing();
    }
    return true;
}

void ChrysalisApp::startAsyncCacheSizeScan() {
    // V1-C09: Dedicated m_cacheScanBusy/m_cacheScanThread with generation guard & noexcept wrapper!
    if (m_cacheScanBusy.exchange(true)) return;
    if (m_cacheScanThread.joinable()) m_cacheScanThread.join();
    uint64_t scanGen = 0;
    {
        std::lock_guard<std::mutex> lk(m_utilMutex);
        scanGen = ++m_cacheScanGen;
    }
    m_sysSet.sgdbCacheScanning = true;
    invalidateSettingsRowsCache();
    m_cacheScanThread = std::thread([this, scanGen]() {
        try {
            const uint64_t sgdbBytes  = directorySizeBytes(Config::kSgdbCacheDir, m_utilStop);
            const uint64_t albumBytes = scanMultiRootBytes("sdmc:/Nintendo/Album", "Nintendo/Album", m_utilStop);
            const uint64_t gamesBytes = scanMultiRootBytes("sdmc:/Nintendo/Contents", "Nintendo/Contents", m_utilStop);
            if (!m_utilStop.load(std::memory_order_relaxed)) {
                std::lock_guard<std::mutex> lk(m_utilMutex);
                if (scanGen == m_cacheScanGen) {
                    m_pendingCacheBytes = sgdbBytes;
                    m_pendingAlbumBytes = albumBytes;
                    m_pendingGamesBytes = gamesBytes;
                    m_pendingCacheGen   = scanGen;
                    m_pendingCacheReady = true;
                }
            }
        } catch (...) {
        }
        m_cacheScanBusy.store(false);
    });
}

void ChrysalisApp::startAsyncPingTest() {
    if (m_utilBusy.exchange(true)) {
        showToast("Another utility check is already running...", 1.8f);
        return;
    }
    if (m_utilThread.joinable()) m_utilThread.join();
    m_sysSet.pingTestResult = "Testing...";
    invalidateSettingsRowsCache();
    m_utilThread = std::thread([this]() {
        try {
            std::string res = SystemInfo::runPingTest(&m_utilStop);
            {
                std::lock_guard<std::mutex> lk(m_utilMutex);
                m_pendingPingResult = res;
                m_pendingUtilToast = "Internet Ping: " + res;
            }
        } catch (...) {
            std::lock_guard<std::mutex> lk(m_utilMutex);
            m_pendingPingResult = "Error";
            m_pendingUtilToast = "Internet Ping failed";
        }
        m_utilBusy.store(false);
    });
}

void ChrysalisApp::startAsyncSdBench() {
    if (m_utilBusy.exchange(true)) {
        showToast("Another utility check is already running...", 1.8f);
        return;
    }
    if (m_utilThread.joinable()) m_utilThread.join();
    m_sysSet.sdBenchResult = "Benchmarking 8 MiB...";
    invalidateSettingsRowsCache();
    m_utilThread = std::thread([this]() {
        try {
            std::string res = SystemInfo::runSdBenchmark(&m_utilStop);
            {
                std::lock_guard<std::mutex> lk(m_utilMutex);
                m_pendingSdBenchResult = res;
                m_pendingUtilToast = "microSD Speed: " + res;
            }
        } catch (...) {
            std::lock_guard<std::mutex> lk(m_utilMutex);
            m_pendingSdBenchResult = "Error";
            m_pendingUtilToast = "microSD Benchmark failed";
        }
        m_utilBusy.store(false);
    });
}

void ChrysalisApp::startAsyncClockSync() {
    if (m_utilBusy.exchange(true)) {
        showToast("Another utility check is already running...", 1.8f);
        return;
    }
    if (m_utilThread.joinable()) m_utilThread.join();
    showToast("Syncing clock via HTTPS...", 2.0f);
    m_utilThread = std::thread([this]() {
        try {
            std::string msg;
            SystemInfo::syncClockFromHttps(msg, &m_utilStop);
            {
                std::lock_guard<std::mutex> lk(m_utilMutex);
                m_pendingUtilToast = msg;
            }
        } catch (...) {
            std::lock_guard<std::mutex> lk(m_utilMutex);
            m_pendingUtilToast = "HTTPS clock sync failed";
        }
        m_utilBusy.store(false);
    });
}

// ═════════════════════════════════════════════════════════════════════════════
// SYSTEM SETTINGS INITIALIZATION & HARDWARE POLLING
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::openSettings(int tab) {
    m_settingsOpen = true;
    m_settingsTab = std::clamp(tab, 0, kTabCount - 1);
    m_settingsCursor = 0;
    m_settingsScroll = 0;
    m_settingsFocusContent = true;
    m_settingsSearchQuery.clear();
    refreshLockWallpaperCandidates();
    refreshSystemSettingsCache();
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::refreshSystemSettingsCache() {
    auto& s = m_sysSet;

    // 1. Firmware, Model, Nickname, Mode
    SetSysFirmwareVersion fw{};
    if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw)) && fw.display_version[0]) {
        s.firmware = std::string("HOS ") + fw.display_version;
    }
    SetSysProductModel pm = SetSysProductModel_Invalid;
    if (R_SUCCEEDED(setsysGetProductModel(&pm))) {
        s.modelName = modelLabel(pm);
    }
    SetSysDeviceNickName nick{};
    if (R_SUCCEEDED(setsysGetDeviceNickname(&nick)) && nick.nickname[0]) {
        s.nickname = nick.nickname;
    }
    SetSysSerialNumber ser{};
    if (R_SUCCEEDED(setsysGetSerialNumber(&ser)) && ser.number[0]) {
        std::string full(ser.number);
        if (full.size() > 6) s.serialPrefix = full.substr(0, 6) + "••••••";
        else s.serialPrefix = full;
    }
    const int liveOpMode = chrysalis::display::queryLiveOperationMode();
    if (liveOpMode != m_lastOpMode) {
        syncDockedPresentation(liveOpMode);
    }
    s.docked = (liveOpMode == static_cast<int>(AppletOperationMode_Console));
    s.docked1080pCapable = app().gpu().is1080pCapable();
    s.docked1080pActive  = app().gpu().is1080pActive();
    if (chrysalisHeapSizeBytes) {
        s.heapMiB = static_cast<int>(chrysalisHeapSizeBytes() / (1024u * 1024u));
    }

    // 2. Controllers & Power Info
    s.joyLeftBatt = s.joyRightBatt = s.singleBatt = -1;
    s.joyLeftChg = s.joyRightChg = s.singleChg = false;
    u32 hhStyle = hidGetNpadStyleSet(HidNpadIdType_Handheld);
    u32 p1Style = hidGetNpadStyleSet(HidNpadIdType_No1);
    if (hhStyle != 0) {
        s.controllerSummary = "Handheld (Attached Joy-Con)";
        HidPowerInfo pl{}, pr{};
        hidGetNpadPowerInfoSplit(HidNpadIdType_Handheld, &pl, &pr);
        if (pl.is_powered) { s.joyLeftBatt = static_cast<int>(pl.battery_level); s.joyLeftChg = pl.is_charging; }
        if (pr.is_powered) { s.joyRightBatt = static_cast<int>(pr.battery_level); s.joyRightChg = pr.is_charging; }
    } else if (p1Style != 0) {
        if (p1Style & HidNpadStyleTag_NpadJoyDual) {
            s.controllerSummary = "Wireless Dual Joy-Con (P1)";
            HidPowerInfo pl{}, pr{};
            hidGetNpadPowerInfoSplit(HidNpadIdType_No1, &pl, &pr);
            if (pl.is_powered) { s.joyLeftBatt = static_cast<int>(pl.battery_level); s.joyLeftChg = pl.is_charging; }
            if (pr.is_powered) { s.joyRightBatt = static_cast<int>(pr.battery_level); s.joyRightChg = pr.is_charging; }
        } else if (p1Style & HidNpadStyleTag_NpadFullKey) {
            s.controllerSummary = "Pro Controller (P1)";
            HidPowerInfo pi{};
            hidGetNpadPowerInfoSingle(HidNpadIdType_No1, &pi);
            if (pi.is_powered) { s.singleBatt = static_cast<int>(pi.battery_level); s.singleChg = pi.is_charging; }
        } else {
            s.controllerSummary = "Wireless Controller (P1)";
            HidPowerInfo pi{};
            hidGetNpadPowerInfoSingle(HidNpadIdType_No1, &pi);
            if (pi.is_powered) { s.singleBatt = static_cast<int>(pi.battery_level); s.singleChg = pi.is_charging; }
        }
    } else {
        s.controllerSummary = "No External Controller";
    }

    bool flag = false;
    if (R_SUCCEEDED(setsysGetUsbFullKeyEnableFlag(&flag))) s.usbFullKey = flag;
    float vib = 1.0f;
    if (R_SUCCEEDED(setsysGetVibrationMasterVolume(&vib))) s.vibMasterVol = vib;
    if (R_SUCCEEDED(setsysGetNfcEnableFlag(&flag))) s.nfcEnabled = flag;
    SetSysTouchScreenMode tsm = SetSysTouchScreenMode_Standard;
    if (R_SUCCEEDED(setsysGetTouchScreenMode(&tsm))) s.touchScreenMode = static_cast<int>(tsm);

    // 3. Internet & Bluetooth
    if (R_SUCCEEDED(setsysGetWirelessLanEnableFlag(&flag))) s.wifiEnabled = flag;
    if (R_SUCCEEDED(setsysGetBluetoothEnableFlag(&flag)))   s.btEnabled = flag;
    u32 ip = 0;
    if (R_SUCCEEDED(nifmGetCurrentIpAddress(&ip)) && ip != 0) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                      ip & 0xFFu, (ip >> 8) & 0xFFu, (ip >> 16) & 0xFFu, (ip >> 24) & 0xFFu);
        s.ipAddress = buf;
    } else {
        s.ipAddress = "Not Connected";
    }

    // 4. Display & Audio (V1-H25: Burn-In Reduction = bit 3 [0x8], HDMI-CEC TV Power = bit 2 [0x4] in SetSysTvSettings.flags!)
    if (R_SUCCEEDED(lblInitialize())) {
        if (R_SUCCEEDED(lblIsAutoBrightnessControlEnabled(&flag))) s.autoBrightness = flag;
        lblExit();
    }
    SetSysTvSettings tv{};
    if (R_SUCCEEDED(setsysGetTvSettings(&tv))) {
        s.tvResolution    = std::clamp(static_cast<int>(tv.tv_resolution), 0, 3);
        s.rgbRange        = std::clamp(static_cast<int>(tv.rgb_range), 0, 2);
        s.tvMatchPower    = (tv.flags & 0x4u) != 0; // AllowsCec
        s.burnInReduction = (tv.flags & 0x8u) != 0; // PreventsScreenBurnIn
    }
    uint32_t us = 0;
    if (chrysalis::display::readTvUnderscan(us)) {
        s.tvUnderscan = std::clamp(static_cast<int>(us), 0, 20);
    }
    ColorSetId csid = ColorSetId_Light;
    if (R_SUCCEEDED(setsysGetColorSetId(&csid))) {
        s.systemDarkTheme = (csid == ColorSetId_Dark);
    }
    SetSysAudioOutputMode aom = SetSysAudioOutputMode_Unknown1;
    if (R_SUCCEEDED(setsysGetAudioOutputMode(SetSysAudioOutputModeTarget_Unknown0, &aom))) {
        s.audioOutputMode = std::clamp(static_cast<int>(aom), 0, 2);
    }
    if (R_SUCCEEDED(setsysGetSpeakerAutoMuteFlag(&flag))) s.speakerAutoMute = flag;

    // 5. Sleep Mode
    SetSysSleepSettings sl{};
    if (R_SUCCEEDED(setsysGetSleepSettings(&sl))) {
        s.handheldSleepPlan = std::clamp(static_cast<int>(sl.handheld_sleep_plan), 0, 5);
        s.consoleSleepPlan  = std::clamp(static_cast<int>(sl.console_sleep_plan), 0, 5);
        s.preventMediaSleep = (sl.flags & 1u) != 0;
        s.wakeOnAcChange    = (sl.flags & 2u) != 0;
    }

    // 6. Data, Storage & Atmosphère USB 3.0 Status
    struct statvfs st{};
    if (statvfs("sdmc:/", &st) == 0) {
        s.sdTotalBytes = static_cast<uint64_t>(st.f_blocks) * static_cast<uint64_t>(st.f_frsize);
        s.sdFreeBytes  = static_cast<uint64_t>(st.f_bavail) * static_cast<uint64_t>(st.f_frsize);
    }
    s64 nTot = 0, nFree = 0;
    if (R_SUCCEEDED(nsGetStorageSize(NcmStorageId_BuiltInUser, &nTot, &nFree))) {
        s.nandTotalBytes = nTot > 0 ? static_cast<uint64_t>(nTot) : 0;
        s.nandFreeBytes  = nFree > 0 ? static_cast<uint64_t>(nFree) : 0;
    }
    SetSysPrimaryAlbumStorage pas = SetSysPrimaryAlbumStorage_SdCard;
    if (R_SUCCEEDED(setsysGetPrimaryAlbumStorage(&pas))) {
        s.primaryAlbumStorage = static_cast<int>(pas);
    }
    s.hasExefsNsp    = hasInstalledExefsNsp();
    s.usb30Enabled   = m_backup.isUsb30Enabled();
    s.usb30ActiveHos = m_backup.isUsb30ActiveInHos();
    invalidateSettingsRowsCache();
    startAsyncCacheSizeScan();
}

static std::vector<SettingRow> buildTabSettingsRows(
    int tab,
    const Config& cfg,
    const ChrysalisTheme& theme,
    const SystemInfo& sys,
    const MtpService& mtp,
    const SteamGridDbClient& sgdb,
    const LibraryManager& lib,
    const SystemSettingsCache& ss,
    const UpdateSnapshot& upSnap,
    const BackupService& backup)
{
    std::vector<SettingRow> rows;
    const bool upHighlight = (upSnap.state == UpdateState::UpdateAvailable ||
                              upSnap.state == UpdateState::Downloading ||
                              upSnap.state == UpdateState::Installing ||
                              upSnap.state == UpdateState::ReadyToReboot);

    auto addToggle = [&](SetId id, const char* sec, std::string lbl, bool state,
                         std::string desc, uint32_t glyph) {
        rows.push_back({id, sec, std::move(lbl), state ? "On" : "Off", std::move(desc), glyph,
                        ControlKind::Toggle, state, 0.f, false, false, tab});
    };
    auto addSlider = [&](SetId id, const char* sec, std::string lbl, float val01, std::string valTxt,
                         std::string desc, uint32_t glyph) {
        rows.push_back({id, sec, std::move(lbl), std::move(valTxt), std::move(desc), glyph,
                        ControlKind::Slider, false, std::clamp(val01, 0.f, 1.f), false, false, tab});
    };
    auto addCycle = [&](SetId id, const char* sec, std::string lbl, std::string val,
                        std::string desc, uint32_t glyph, bool hi = false) {
        rows.push_back({id, sec, std::move(lbl), std::move(val), std::move(desc), glyph,
                        ControlKind::Cycle, false, 0.f, hi, false, tab});
    };
    auto addAction = [&](SetId id, const char* sec, std::string lbl, std::string val,
                         std::string desc, uint32_t glyph, bool hi = false, bool danger = false) {
        rows.push_back({id, sec, std::move(lbl), std::move(val), std::move(desc), glyph,
                        ControlKind::Action, false, 0.f, hi, danger, tab});
    };
    auto addReadOnly = [&](SetId id, const char* sec, std::string lbl, std::string val,
                           std::string desc, uint32_t glyph, bool hi = false) {
        rows.push_back({id, sec, std::move(lbl), std::move(val), std::move(desc), glyph,
                        ControlKind::ReadOnly, false, 0.f, hi, false, tab});
    };

    if (tab == 0) {
        // ── Tab 0: Chrysalis & Home ──────────────────────────────────────────
        const char* modeName = (cfg.visualMode == VisualMode::Light) ? "Light Porcelain"
                             : (cfg.visualMode == VisualMode::Dark)  ? "Dark Slate" : "Frosted Glass";
        const std::string packName = theme.activePack() ? theme.activePack()->name : "Built-in Default";

        addCycle(SetId::VisualMode, "Appearance & Theme", "Visual Mode", modeName,
                 "Switch between warm Wii U Light Porcelain, Dark Slate, and real-time deko3d Frosted Glass.",
                 draw::icon::kPalette);
        addCycle(SetId::AccentPreset, "Appearance & Theme", "Accent Color Preset",
                 Config::accentPresetName(cfg.accentPreset),
                 "Pick a signature highlight tint (Chrysalis Mint, Wii U Sky, iiSU Violet, Famicom Coral, Sakura Peach, or Adaptive Game Art).",
                 draw::icon::kSparkle);
        addToggle(SetId::AdaptiveAccentGlow, "Appearance & Theme", "Adaptive Accent Glow", cfg.adaptiveAccentGlow,
                  "Dynamically tint focus halos, badges & accents from the currently focused game's Hero artwork.",
                  draw::icon::kBlur);
        addToggle(SetId::AutoDayNight, "Appearance & Theme", "Auto Day / Night Theme", cfg.autoDayNightTheme,
                  "Automatically uses Light mode from 07:00-19:00 and Dark mode from 19:00-07:00.",
                  draw::icon::kSun);
        addCycle(SetId::ThemePack, "Appearance & Theme", "SD Theme Pack", packName,
                 "Load custom wallpapers, BGM, SFX & palette overrides from sdmc:/switch/ChrysalisNX/themes/.",
                 draw::icon::kSparkle);
        addCycle(SetId::CustomLockWallpaper, "Appearance & Theme", "Custom Lock Screen Wallpaper",
                 lockWallpaperDisplayName(cfg.customLockWallpaper),
                 "Pick a custom PNG/JPG from wallpapers/ or custom_art/ (X clears back to blurred Hero; upload from phone via QR Companion).",
                 draw::icon::kLock);

        // Home & Navigation
        addCycle(SetId::HomeLayout, "Home & Navigation", "Home Layout Mode", layoutShortLabel(cfg.layoutMode),
                 "Switch between Hero + Glass Shelf, Full Squircle Grid, Cinema Cover Flow (600x900), and PlayStation (Top).",
                 draw::icon::kGridView);
        addCycle(SetId::GridColumns, "Home & Navigation", "Full Grid Columns",
                 std::to_string(std::clamp(cfg.gridColumns, 4, 7)) + " Columns",
                 "3DS-style live tile density in Full Grid layout (4 chunky tiles up to 7 compact columns).",
                 draw::icon::kApps);
        addCycle(SetId::ShelfRows, "Home & Navigation", "Hero Shelf Rows",
                 cfg.shelfRows == 1 ? "1 Row" : "2 Rows",
                 "Display 1 spacious row or 2 stacked rows of tiles beneath the Hero showcase.",
                 draw::icon::kApps);
        addCycle(SetId::SortMode, "Home & Navigation", "Sort Library", sortModeLabel(cfg.sortMode),
                 "Order games by Last Played, A-Z Alphabetical (with A-Z edge scrubber), Most Played, Favorites, or Custom Order.",
                 draw::icon::kSort);
        addCycle(SetId::FolderPlacement, "Home & Navigation", "Folder Position",
                 Config::folderPlacementName(cfg.folderPlacement),
                 "Place folders at the start of HOME, move them to the end, or hide folders completely.",
                 draw::icon::kFolder);
        addToggle(SetId::CategoryPills, "Home & Navigation", "Category Filter Pills", cfg.showCategoryPills,
                  "Show the iiSU quick-filter pill bar (All / Switch / Retro / Homebrew / Favorites / Playing / Backlog) on HOME.",
                  draw::icon::kFilter);
        addCycle(SetId::FolderPeekIcons, "Home & Navigation", "Folder Cover Icon",
                 Config::folderCoverStyleName(cfg.folderCoverStyle),
                 "Standalone folder cover choice: 2x2 Game Icons, Compact Console Icon, Full-Color HD Logo, or Minimal White.",
                 draw::icon::kFolder);
        addToggle(SetId::PlatformBadges, "Home & Navigation", "Show Logos on Game Icons", cfg.showPlatformBadges,
                  "Show or hide console logos (Switch, DS, 3DS, PSP, Homebrew & all retro systems) on game icons.",
                  draw::icon::kGamepad);
        addCycle(SetId::PlatformBadgeStyle, "Home & Navigation", "Platform Logo Style",
                 Config::platformBadgeStyleName(cfg.platformBadgeStyle),
                 "Compact Emblems (compact tile icons + HD white Switch / color retro headers), Full-Color HD, Minimal White, or Classic Text.",
                 draw::icon::kPalette);
        addCycle(SetId::DockIconStyle, "Home & Navigation", "Bottom Dock Icons",
                 Config::dockIconStyleName(cfg.dockIconStyle),
                 "Switch between the new Sculpted Glossy 3DS/Wii U pods and the classic minimal Chrysalis dock icons.",
                 draw::icon::kSparkle);
        {
            const auto defSlots = Config::defaultDockSlots();
            int customCount = 0;
            for (int i = 0; i < Config::kDockSlotCount; ++i) {
                if (cfg.dockSlots[i].action != defSlots[i].action ||
                    cfg.dockSlots[i].nroPath != defSlots[i].nroPath) {
                    ++customCount;
                }
            }
            addAction(SetId::CustomizeDock, "Home & Navigation", "Customize Bottom Dock",
                      customCount > 0 ? (std::to_string(customCount) + " Custom (Edit)") : "Edit 8 Buttons",
                      "Redirect any of the 8 bottom dock buttons to a Homebrew .nro app, swap their order, or assign actions.",
                      draw::icon::kApps, customCount > 0);
        }
        addAction(SetId::RunSetupWizard, "Home & Navigation", "First-Time Setup Wizard",
                  "Launch Setup",
                  "Re-run the clean Nintendo-style welcome setup (Profile, Discord, Layout, ROMs, Audio & Extras).",
                  draw::icon::kSparkle);
        addToggle(SetId::GreetingBanner, "Home & Navigation", "Boot & Wake Greeting Pill", cfg.showGreetingBanner,
                  "Show a brief time-of-day welcome pill with battery & title count on boot and wake from sleep.",
                  draw::icon::kSun);
        addToggle(SetId::ZlZrPageSkip, "Home & Navigation", "ZL / ZR Fast Page-Skip", cfg.zlZrPageSkip,
                  "Jump 5 tiles or a full grid page with ZL / ZR on HOME (turn Off for legacy ZL=Theme / ZR=Snapshots).",
                  draw::icon::kChevron);
        addToggle(SetId::NowPlayingPill, "Home & Navigation", "HOME Now Playing Pill", cfg.showNowPlayingPill,
                  "Display an animated Now Playing pill with live mini-FFT bars on HOME while music is active.",
                  draw::icon::kMusic);
        addCycle(SetId::ReturnAnimStyle, "Home & Navigation", "Return-from-Game Transition",
                 returnAnimLabel(cfg.returnAnimStyle),
                 "Visual animation when returning from a suspended game to HOME (zero persistent VRAM after 320ms).",
                 draw::icon::kFullscreen);
        addToggle(SetId::PortsRetroHome, "Home & Navigation", "Ports & Retro on HOME", cfg.showPortsRetroOnHome,
                  "Include Tico ROMs and retro emulators directly on the main HOME shelf instead of Folders only.",
                  draw::icon::kRetro);
        addToggle(SetId::HomebrewFolder, "Home & Navigation", "Homebrew Folder", cfg.showHomebrewFolder,
                  "Show the Homebrew .nro folder on HOME so apps in sdmc:/switch/ are one click away.",
                  draw::icon::kCode);
        addToggle(SetId::GiftWrap, "Home & Navigation", "3DS Gift Wrap New Installs", cfg.giftWrapNewInstalls,
                  "Wrap newly installed Switch games in a 3DS-style gift box that unwraps with a chime on first focus.",
                  draw::icon::kGift);
        addAction(SetId::ViewHidden, "Home & Navigation", "Hidden Titles",
                  cfg.hiddenKeys.empty() ? "None" : (std::to_string(cfg.hiddenKeys.size()) + " Hidden (Open)"),
                  "Browse hidden titles to launch or restore them back to HOME.",
                  draw::icon::kHide, !cfg.hiddenKeys.empty());
        {
            const size_t lockedN = cfg.lockedKeys.size();
            std::string vaultVal = cfg.hasVaultPin()
                ? (lockedN > 0 ? (std::to_string(lockedN) + " Locked (Open)") : "Empty (Open)")
                : "Not Set Up";
            addAction(SetId::VaultOpen, "Home & Navigation", "Locked Games Folder",
                      vaultVal,
                      "Open your PIN-protected Locked Games Vault folder (press - on any game to lock it).",
                      draw::icon::kLock, lockedN > 0 || cfg.hasVaultPin());
            addAction(SetId::VaultPinLock, "Home & Navigation", "Locked Games PIN",
                      cfg.hasVaultPin() ? "Enabled (Remove & Unlock All)" : "Off (Set 4-Digit PIN)",
                      "Protect locked games behind a 4-digit PIN. Removing the PIN unlocks all games back to HOME.",
                      draw::icon::kKey);
            if (cfg.hasVaultPin()) {
                addAction(SetId::VaultPinChange, "Home & Navigation", "Change Locked Games PIN",
                          "Update PIN",
                          "Verify your current 4-digit Locked Games PIN and choose a new one.",
                          draw::icon::kKey);
            }
        }
        if (!cfg.customOrder.empty() || !cfg.customFolderOrders.empty()) {
            addAction(SetId::ResetCustomOrder, "Home & Navigation", "Reset Custom Icon Order",
                      "Restore Default Order",
                      "Clear saved manual icon positions on HOME and inside folders.",
                      draw::icon::kMove);
        }
        addCycle(SetId::WebBrowserApp, "Home & Navigation", "Web Browser Button",
                 browserChoiceLabel(cfg.preferredBrowser),
                 "Choose which homebrew browser or Horizon Web Applet launches from Quick Drawer / Dock.",
                 draw::icon::kBrowser);

        // Artwork & Services
        const auto bulk = sgdb.bulkStatus();
        std::string bulkVal = bulk.active
            ? (std::to_string(bulk.done) + "/" + std::to_string(bulk.total) +
               " (" + std::to_string(bulk.downloaded) + " downloaded) — Cancel")
            : "Download Missing";
        std::string defUserLabel = "Ask on Launch";
        if (!cfg.defaultUserUidHex.empty()) {
            defUserLabel = "Locked Profile";
            for (const auto& u : sys.accounts()) {
                if (u.uidHex == cfg.defaultUserUidHex) { defUserLabel = u.nickname; break; }
            }
        }
        addToggle(SetId::ZeroKeyArt, "Artwork & Services", "Zero-Key Instant Art", cfg.zeroKeyArtFallback,
                  "Automatically fetch Heroes, Logos & Covers from Steam Store, nlib.cc, tinfoil.media & Libretro even with no SGDB key.",
                  draw::icon::kSparkle);
        addToggle(SetId::HeroQuality, "Artwork & Services", "High-Quality 720p Heroes", cfg.heroHighQuality,
                  "Decode Heroes at crisp 1280x720 (On) vs lightweight 640x360 fast cache (Off).",
                  draw::icon::kHeroView);
        addAction(SetId::FetchAllSgdb, "Artwork & Services", "Fetch All Missing Artwork", bulkVal,
                  "Download missing Heroes & Logos cleanly in background (select again while active to cancel).",
                  draw::icon::kDownload, bulk.active);
        addToggle(SetId::AutoFetchSgdb, "Artwork & Services", "Auto-Fetch on Browse", cfg.autoFetchSgdb,
                  "Automatically fetch missing online artwork as you scroll through games on HOME.",
                  draw::icon::kRefresh);
        addAction(SetId::AutoImportSgdbKey, "Artwork & Services", "Auto-Import SGDB Key",
                  "Scan SwitchU / CardsNX / Helium",
                  "Read-only scan of existing SwitchU, CardsNX & HeliumNX configs to import your SteamGridDB key in 1 tap.",
                  draw::icon::kKey);
        addAction(SetId::SetSgdbKey, "Artwork & Services", "SteamGridDB API Key",
                  cfg.sgdbApiKey.empty() ? "Not Set (Tap to Enter)" : "Configured ••••••",
                  "Enter your free SteamGridDB API key manually (or paste effortlessly from your phone with QR Companion!).",
                  draw::icon::kKey);
        addAction(SetId::SetRaUser, "Artwork & Services", "RetroAchievements User",
                  cfg.raUsername.empty() ? "Not Set (Tap to Enter)" : cfg.raUsername,
                  "Your RetroAchievements.org username for tracking retro game trophies.",
                  draw::icon::kTrophy);
        addAction(SetId::SetRaKey, "Artwork & Services", "RetroAchievements API Key",
                  cfg.raApiKey.empty() ? "Not Set (Tap to Enter)" : "Configured ••••••",
                  "Your RetroAchievements Web API key (paste quickly via QR Phone Companion).",
                  draw::icon::kKey);
        addAction(SetId::SyncRa, "Artwork & Services", "Sync RetroAchievements",
                  cfg.raUsername.empty() ? "Configure Above" : "Refresh Now",
                  "Refresh your RetroAchievements profile summary and console-scoped progress.",
                  draw::icon::kRefresh);
        addToggle(SetId::DiscordRpc, "Artwork & Services", "Discord Rich Presence", cfg.discordRpcEnabled,
                  "Display your active Switch game on Discord (off by default; zero background pm IPC when disabled).",
                  draw::icon::kCast);
        addAction(SetId::DiscordPinLock, "Artwork & Services", "Discord PIN Lock",
                  cfg.hasDiscordPinLock() ? "Enabled (4-Digit PIN)" : "Off (Set PIN)",
                  "Require a 4-digit PIN whenever opening Discord and hide DM previews on HOME notifications.",
                  draw::icon::kLock);
        if (cfg.hasDiscordPinLock()) {
            addAction(SetId::DiscordPinChange, "Artwork & Services", "Change Discord PIN",
                      "Update PIN",
                      "Verify your current 4-digit Discord PIN and set a new one.",
                      draw::icon::kKey);
        }
        addCycle(SetId::DefaultUser, "Artwork & Services", "Default Launch Profile", defUserLabel,
                 "Lock game launches to one Switch user profile or ask every time when multiple users exist.",
                 draw::icon::kPerson);
        addAction(SetId::RescanAll, "Artwork & Services", "Rescan Libraries",
                  "Switch / Tico / Themes / Album",
                  "Rescan installed games, Tico ROMs, SD theme packs, and Snapshots Album captures.",
                  draw::icon::kFolder);

        // Updates & Transfer
        const auto mtpSnap = mtp.snapshot();
        std::string mtpVal = "Off";
        if (mtpSnap.active) {
            if (mtpSnap.op == MtpTransferOp::Receive && mtpSnap.totalBytes > 0) {
                int pct = static_cast<int>((mtpSnap.doneBytes * 100ULL) / mtpSnap.totalBytes);
                mtpVal = "RX " + std::to_string(std::clamp(pct, 0, 100)) + "%";
            } else if (mtpSnap.op == MtpTransferOp::Send && mtpSnap.totalBytes > 0) {
                int pct = static_cast<int>((mtpSnap.doneBytes * 100ULL) / mtpSnap.totalBytes);
                mtpVal = "TX " + std::to_string(std::clamp(pct, 0, 100)) + "%";
            } else if (mtpSnap.usbConnected) {
                mtpVal = "Connected";
            } else {
                mtpVal = "Waiting USB";
            }
        }
        addAction(SetId::MtpToggle, "Updates & Transfer", "USB MTP (SD Card)", mtpVal,
                  "Mount your microSD card over USB-C to transfer files directly from PC without rebooting.",
                  draw::icon::kUsb, mtpSnap.active);
        addAction(SetId::CheckUpdate, "Updates & Transfer", "Chrysalis Update", formatUpdaterValue(upSnap),
                  "Check GitHub Releases for new Chrysalis versions (X force-reinstalls latest release).",
                  updaterIcon(upSnap), upHighlight);
        addToggle(SetId::AutoCheckUpdates, "Updates & Transfer", "Auto-Check Updates on Boot", cfg.autoCheckUpdates,
                  "Quietly check GitHub Releases in the background when Chrysalis starts.",
                  draw::icon::kRefresh);

    } else if (tab == 1) {
        // ── Tab 1: Controllers & Haptics ─────────────────────────────────────
        std::string vibStr = (ss.vibMasterVol < 0.05f) ? "Off"
                           : (ss.vibMasterVol < 0.75f) ? "Medium (50%)" : "Full (100%)";
        addAction(SetId::CtrlTester, "Testing & Pairing", "Test Input, Sticks & Rumble", "Open Live Tester",
                  "Verify every button, check analog sticks for drift, and test Left/Right HD Rumble motors.",
                  draw::icon::kGamepad, true);
        addAction(SetId::FindControllers, "Testing & Pairing", "Find Controllers", "Pulse Rumble 3x",
                  "Send 3 HD Rumble locator pulses to all currently paired wireless controllers.",
                  draw::icon::kVibration);
        addAction(SetId::PairWirelessCtrl, "Testing & Pairing", "Pair Wireless Controller (SYNC)",
                  ss.btGamepadPairing ? "Pairing... Hold SYNC (Tap to Stop)" : "Start 30s BT Pairing",
                  "Put Bluetooth directly into gamepad pairing mode (btm:sys) — hold SYNC on official, 3rd-party, or MissionControl pads.",
                  draw::icon::kBluetooth, ss.btGamepadPairing);
        addAction(SetId::GripOrder, "Testing & Pairing", "Change Grip / Order", "Controller Applet",
                  "Launch Horizon OS Controller Support to disconnect, pair, or reorder Joy-Con and Pro Controllers.",
                  draw::icon::kGroup);
        addAction(SetId::KeyRemap, "Testing & Pairing", "Change Button Mapping", "Key Remapping",
                  "Open Horizon OS system button remapping presets.",
                  draw::icon::kTune);

        addToggle(SetId::TactileHaptics, "Haptics & Hardware", "Tactile HD Rumble Haptics", cfg.tactileHaptics,
                  "Feather-light 14ms Joy-Con HD Rumble micro-ticks on UI clicks, toggles, roulette ticks & icon drops.",
                  draw::icon::kVibration);
        addCycle(SetId::Vibration, "Haptics & Hardware", "System Controller Vibration", vibStr,
                 "Master Horizon OS HD Rumble intensity across games and HOME.",
                 draw::icon::kVibration);
        addToggle(SetId::ProWired, "Haptics & Hardware", "Pro Controller Wired Comm.", ss.usbFullKey,
                  "Allow Nintendo Switch Pro Controller communication directly over USB cable.",
                  draw::icon::kUsb);
        addToggle(SetId::NfcToggle, "Haptics & Hardware", "NFC (amiibo)", ss.nfcEnabled,
                  "Enable or disable the NFC reader in the right Joy-Con / Pro Controller.",
                  draw::icon::kNfc);
        addCycle(SetId::TouchMode, "Haptics & Hardware", "Touch-Screen Sensitivity",
                 ss.touchScreenMode == 0 ? "Stylus" : "Standard",
                 "Switch capacitive touchscreen sensitivity between finger (Standard) and capacitive Stylus mode.",
                 draw::icon::kTouchApp);

    } else if (tab == 2) {
        // ── Tab 2: Internet & Bluetooth ──────────────────────────────────────
        const auto& st = sys.status();
        std::string netStat = st.wifiConnected
            ? ("Connected  •  " + ss.ipAddress)
            : (ss.wifiEnabled ? "Scanning / Not Connected" : "Wireless Disabled");
        const bool airplane = (!ss.wifiEnabled && !ss.btEnabled);

        addReadOnly(SetId::NetStatus, "Wireless & Connectivity", "Network Status", netStat,
                    "Current Switch LAN IP address and Wi-Fi connection status.",
                    st.wifiConnected ? draw::icon::kWifi : draw::icon::kWifiOff, st.wifiConnected);
        addAction(SetId::NetConnect, "Wireless & Connectivity", "Wi-Fi Network Setup", "Open NetConnect",
                  "Launch Horizon OS NetConnect applet to join or configure Wi-Fi networks.",
                  draw::icon::kWifi);
        addToggle(SetId::WifiToggle, "Wireless & Connectivity", "Wi-Fi (Wireless LAN)", ss.wifiEnabled,
                  "Enable or disable the Nintendo Switch Wireless LAN radio.",
                  draw::icon::kWifi);
        addToggle(SetId::BtToggle, "Wireless & Connectivity", "Bluetooth", ss.btEnabled,
                  "Enable or disable the Bluetooth radio for controllers and headphones.",
                  draw::icon::kBluetooth);
        addAction(SetId::BtAudioScan, "Wireless & Connectivity", "Bluetooth Audio Pairing",
                  ss.btAudioDiscovering ? "Scanning (Tap to Stop)" : "Start Pairing Scan",
                  "Scan for Bluetooth headphones & speakers in pairing mode (QLaunch mode).",
                  draw::icon::kHeadset, ss.btAudioDiscovering);
        addToggle(SetId::AirplaneToggle, "Wireless & Connectivity", "Airplane Mode", airplane,
                  "Quickly disable both Wi-Fi and Bluetooth radios to save battery.",
                  draw::icon::kAirplane);

        addAction(SetId::PingTest, "Diagnostics", "Internet Ping Check",
                  ss.pingTestResult.empty() ? "Run Check" : ss.pingTestResult,
                  "Measure live HTTPS latency to verify internet connectivity.",
                  draw::icon::kSpeed);
        addAction(SetId::RefreshNet, "Diagnostics", "Refresh Network Info", "Re-poll IP & Signal",
                  "Force an immediate poll of IP address, Wi-Fi strength, and radio toggles.",
                  draw::icon::kRefresh);

    } else if (tab == 3) {
        // ── Tab 3: Display & Audio ───────────────────────────────────────────
        char brBuf[16], sfxBuf[16], bgmBuf[16], medBuf[16], usBuf[16];
        const float br = std::clamp(sys.status().brightness, 0.f, 1.f);
        const float usFrac = std::clamp(static_cast<float>(20 - ss.tvUnderscan) / 20.f, 0.f, 1.f);
        std::snprintf(brBuf,  sizeof(brBuf),  "%d%%", static_cast<int>(std::round(br * 100.f)));
        std::snprintf(usBuf,  sizeof(usBuf),  "%d%%", std::clamp(100 - ss.tvUnderscan, 80, 100));
        std::snprintf(sfxBuf, sizeof(sfxBuf), "%d%%", static_cast<int>(std::round(cfg.sfxVolume * 100.f)));
        std::snprintf(bgmBuf, sizeof(bgmBuf), "%d%%", static_cast<int>(std::round(cfg.bgmVolume * 100.f)));
        std::snprintf(medBuf, sizeof(medBuf), "%d%%", static_cast<int>(std::round(cfg.mediaVolume * 100.f)));

        addSlider(SetId::Brightness, "Display & TV", "Screen Brightness", br, brBuf,
                  "Adjust handheld display backlight brightness (Left/Right or tap/drag the slider bar).",
                  draw::icon::kBrightness);
        addToggle(SetId::AutoBright, "Display & TV", "Auto-Brightness", ss.autoBrightness,
                  "Use the ambient light sensor to adapt screen brightness automatically.",
                  draw::icon::kSun);
        addToggle(SetId::OledIdleDim, "Display & TV", "OLED Idle Dimming (90s)", cfg.oledIdleDim,
                  "Gently dims HOME after 90 seconds of inactivity to protect Switch OLED screens (never during video).",
                  draw::icon::kMoon);
        std::string docked1080Sub;
        if (!cfg.docked1080p) {
            docked1080Sub = "Off — running 1280x720 in handheld and docked mode.";
        } else if (ss.docked1080pActive) {
            docked1080Sub = "Active now: 1920x1080 native (1.5x fonts)  •  0% handheld impact.";
        } else if (ss.docked1080pCapable) {
            docked1080Sub = "Ready: 720p handheld now, auto-switches live to 1920x1080 when docked.";
        } else {
            docked1080Sub = "720p this session (Applet Pool " + std::to_string(ss.heapMiB) +
                            " MiB < 112 MiB or toggled mid-session; activates on next menu load).";
        }
        addToggle(SetId::Docked1080p, "Display & TV", "Native 1080p Docked Mode", cfg.docked1080p,
                  std::move(docked1080Sub), draw::icon::kTv);
        addToggle(SetId::BurnIn, "Display & TV", "Screen Burn-In Reduction", ss.burnInReduction,
                  "Enable Horizon OS built-in backlight idle burn-in reduction.",
                  draw::icon::kBlur);
        addCycle(SetId::SystemTheme, "Display & TV", "Horizon OS System Theme",
                 ss.systemDarkTheme ? "Basic Black" : "Basic White",
                 "Controls the underlying Horizon OS applet theme (eShop, Album, Keyboard, Mii Maker).",
                 draw::icon::kPalette);
        addCycle(SetId::TvRes, "Display & TV", "TV Resolution", tvResLabel(ss.tvResolution),
                 "Output HDMI resolution when docked to a TV or monitor.",
                 draw::icon::kTv);
        addSlider(SetId::TvUnderscan, "Display & TV", "Adjust TV Screen Size", usFrac, usBuf,
                  "Compensate for TV overscan from 80% to 100% live via Horizon display fit.",
                  draw::icon::kFullscreen);
        addCycle(SetId::RgbRange, "Display & TV", "HDMI RGB Range", rgbRangeLabel(ss.rgbRange),
                 "Full Range (0-255) for PC monitors or Limited Range (16-235) for TVs.",
                 draw::icon::kPalette);
        addToggle(SetId::TvPower, "Display & TV", "Match TV Power State", ss.tvMatchPower,
                  "Wake or sleep your TV automatically over HDMI-CEC when docking or sleeping Switch.",
                  draw::icon::kPower);

        // Audio & Sound Packs
        addCycle(SetId::SfxPack, "Audio & Sound Packs", "SFX Sound Pack (Audition)",
                 Config::sfxPackName(cfg.sfxPack),
                 "Choose procedural retro-Nintendo SFX packs, Classic RomFS, or Custom / SD Sounds (uses your own WAVs in switch/ChrysalisNX/sounds/).",
                 draw::icon::kSparkle);
        addCycle(SetId::AmbientBgmMode, "Audio & Sound Packs", "Cozy Ambient BGM",
                 ambientBgmLabel(cfg.ambientBgmMode),
                 "Built-in day/night procedural Rhodes & chime ambient loop (Auto plays when music/ folder is empty; audout-only).",
                 draw::icon::kMusic);
        addToggle(SetId::UiSfxToggle, "Audio & Sound Packs", "UI Sound Effects", cfg.enableSfx,
                  "Enable or mute Chrysalis menu navigation & button sound effects.",
                  draw::icon::kVolume);
        addToggle(SetId::ConsoleFolderSounds, "Audio & Sound Packs", "Console Folder Sounds", cfg.consoleFolderSounds,
                  "Play main-console hover/enter chimes (and custom sounds/consoles/ or music/consoles/ files from SD).",
                  draw::icon::kRetro);
        addSlider(SetId::UiSfxVol, "Audio & Sound Packs", "SFX Volume", cfg.sfxVolume, sfxBuf,
                  "Adjust menu SFX loudness independently of BGM and YouTube Music.",
                  draw::icon::kVolume);
        addToggle(SetId::HomeBgmToggle, "Audio & Sound Packs", "HOME Background Music", cfg.enableBgm,
                  "Play custom tracks from sdmc:/switch/ChrysalisNX/music/ or Cozy Ambient BGM (X skips track).",
                  draw::icon::kMusic);
        addSlider(SetId::HomeBgmVol, "Audio & Sound Packs", "HOME BGM Volume (X: Skip)", cfg.bgmVolume, bgmBuf,
                  "Adjust HOME menu background music volume without affecting YouTube Music or video clips.",
                  draw::icon::kMusic);
        addSlider(SetId::MediaVol, "Audio & Sound Packs", "Media & YouTube Music Volume", cfg.mediaVolume, medBuf,
                  "Dedicated loudness control for YouTube Music streaming and Snapshots MP4 video playback.",
                  draw::icon::kHeadset);
        addToggle(SetId::FftVisualizer, "Audio & Sound Packs", "Live FFT Audio Visualizer", cfg.showFftVisualizer,
                  "Render real-time 32-band logarithmic spectrum bars in YouTube Music, Quick Drawer & HOME pill.",
                  draw::icon::kBarChart);
        addCycle(SetId::AudioOut, "Audio & Sound Packs", "TV Sound Output", audioOutLabel(ss.audioOutputMode),
                 "Configure docked HDMI audio channel output (Mono, Stereo, or Surround).",
                 draw::icon::kVolume);
        addToggle(SetId::HeadphoneMute, "Audio & Sound Packs", "Mute When Headphones Unplug", ss.speakerAutoMute,
                  "Automatically mute speakers when 3.5mm headphones are unplugged.",
                  draw::icon::kHeadset);

    } else if (tab == 4) {
        // ── Tab 4: Sleep Mode ────────────────────────────────────────────────
        addCycle(SetId::HandheldSleep, "Auto-Sleep & Wake", "Auto-Sleep (Playing on Console)",
                 handheldSleepLabel(ss.handheldSleepPlan),
                 "Time before the Switch automatically sleeps while undocked in handheld/tabletop mode.",
                 draw::icon::kBedtime);
        addCycle(SetId::ConsoleSleep, "Auto-Sleep & Wake", "Auto-Sleep (Connected to TV)",
                 consoleSleepLabel(ss.consoleSleepPlan),
                 "Time before the Switch automatically sleeps while docked to a TV.",
                 draw::icon::kTv);
        addToggle(SetId::MediaSleep, "Auto-Sleep & Wake", "Suspend Auto-Sleep for Media", ss.preventMediaSleep,
                  "Prevent automatic sleep while playing videos or media content.",
                  draw::icon::kMusic);
        addToggle(SetId::WakeAc, "Auto-Sleep & Wake", "Wake When AC Adapter Unplugged", ss.wakeOnAcChange,
                  "Wake the screen briefly when unplugging the USB-C charger.",
                  draw::icon::kBatteryChg);
        addToggle(SetId::SleepLockToggle, "Auto-Sleep & Wake", "Show Lock Screen on Wake", cfg.lockScreenEnabled,
                  "Require 3 taps of the same button when waking from sleep (supports [X] quick-resume & custom wallpaper).",
                  draw::icon::kLock);
        addCycle(SetId::SleepLockWall, "Auto-Sleep & Wake", "Lock Screen Wallpaper",
                 lockWallpaperDisplayName(cfg.customLockWallpaper),
                 "Cycle custom Lock Screen images from wallpapers/ or custom_art/ (X resets to blurred Hero).",
                 draw::icon::kHeroView);
        addAction(SetId::SleepNow, "Auto-Sleep & Wake", "Enter Sleep Mode Now", "Put Console to Sleep",
                  "Safely commit microSD writes and put your Nintendo Switch into standby.",
                  draw::icon::kMoon, true);

    } else if (tab == 5) {
        // ── Tab 5: Data & Storage ────────────────────────────────────────────
        std::string libSummary = std::to_string(lib.totalSwitchCount()) + " Switch  •  " +
                                 std::to_string(lib.totalTicoCount()) + " Tico  •  " +
                                 std::to_string(lib.totalHomebrewCount()) + " HB";
        std::string cacheSzStr = ss.sgdbCacheScanning
            ? "Scanning..."
            : LibraryManager::formatBytes(ss.sgdbCacheBytes);

        addCycle(SetId::AlbumStorage, "Storage & Cache", "Primary Album Save Location",
                 ss.primaryAlbumStorage == 1 ? "microSD Card" : "System Memory",
                 "Choose whether screenshots and 30-second video clips save to microSD or internal NAND.",
                 draw::icon::kSnapshots);
        addReadOnly(SetId::LibSummary, "Storage & Cache", "Installed Library Summary", libSummary,
                    "Total discovered Switch titles, Tico retro ROMs, and Homebrew .nro apps.",
                    draw::icon::kApps);
        addAction(SetId::SdBench, "Storage & Cache", "microSD Speed Benchmark",
                  ss.sdBenchResult.empty() ? "Run 8 MiB Test" : ss.sdBenchResult,
                  "Run a safe non-blocking 8 MiB read/write throughput test on your microSD card.",
                  draw::icon::kSpeed);
        addAction(SetId::ClearArt, "Storage & Cache", "Clear Chrysalis SGDB Art Cache", cacheSzStr,
                  "Safely clear generated art cache files (preserves custom_art/, kept/ & manual game overrides).",
                  draw::icon::kDelete, false, true);
        addAction(SetId::RescanStorage, "Storage & Cache", "Rescan Storage & Libraries",
                  "Refresh Space, Games & Album",
                  "Recalculate microSD / NAND breakdown and rescan installed titles and Album captures.",
                  draw::icon::kRefresh);

    } else if (tab == 6) {
        // ── Tab 6: System & Power ────────────────────────────────────────────
        std::string usbVal = ss.usb30Enabled
            ? (ss.usb30ActiveHos ? "Enabled (Active in HOS)" : "Enabled (Reboot to Apply)")
            : (backup.usb30RebootNeeded() ? "Off (Reboot to Apply)" : "Off");

        addAction(SetId::ToolCompanion, "Power-User Tools", "QR Phone-to-Switch Companion", "Scan QR on Phone",
                  "Start temporary LAN companion to paste API keys, upload Wallpapers/Heroes & download Snapshots captures.",
                  draw::icon::kCast, true);
        addAction(SetId::ToolSysmodules, "Power-User Tools", "Atmosphère Sysmodules Manager", "Manage boot2.flag",
                  "Inspect live running sysmodules and safely toggle boot flags (critical system IDs protected).",
                  draw::icon::kTune);
        addAction(SetId::ToolHbUpdater, "Power-User Tools", "HB App Store .nro Updater", "Check Homebrew Updates",
                  "Scan /switch/**/*.nro against HB App Store and update apps atomically with CRC & NRO0 verification.",
                  draw::icon::kDownload);
        addAction(SetId::ToolBackups, "Power-User Tools", "Config Backup & Restore", "Snapshots & Recovery",
                  "Create timestamped snapshots of config.json & SGDB overrides, or restore anytime with auto pre_restore safety.",
                  draw::icon::kSave);
        addAction(SetId::ToolPlaytimeChart, "Power-User Tools", "Playtime Insights & Bar Chart", "Top 20 Most Played",
                  "Explore visual playtime bar rankings (All-Time & Last 7 Days) and jump directly to any game.",
                  draw::icon::kBarChart);
        addToggle(SetId::Usb30Force, "Power-User Tools", "Force USB 3.0 (Atmosphère)", ss.usb30Enabled,
                  "Safely edits [usb] usb30_force_enabled in system_settings.ini (preserves comments & backs up original; reboot to apply).",
                  draw::icon::kUsb);
        rows.back().value = usbVal;
        addToggle(SetId::SocTempPill, "Power-User Tools", "SoC Temp & GPU MHz Pill", cfg.showSocTempPill,
                  "Show live SoC temperature and GPU frequency in the top-right status pill on HOME.",
                  draw::icon::kSpeed);

        addAction(SetId::SysCheckUpdate, "Updates & Clock", "Chrysalis Update (GitHub)", formatUpdaterValue(upSnap),
                  "Check GitHub Releases for Chrysalis updates (X force-reinstalls latest version).",
                  updaterIcon(upSnap), upHighlight);
        addCycle(SetId::ClockFormat, "Updates & Clock", "Clock Format",
                 cfg.use24HourClock ? "24-Hour" : "12-Hour",
                 "Choose 12-hour AM/PM or 24-hour clock format on HOME and Lock Screen.",
                 draw::icon::kClock);
        addAction(SetId::SyncClockHttps, "Updates & Clock", "Sync Clock via Internet", "Public HTTPS Time Sync",
                  "Sync console clock cleanly via HTTPS Date header without Nintendo servers.",
                  draw::icon::kRefresh);
        addAction(SetId::SetManualClock, "Updates & Clock", "Set Date & Time Manually", "YYYY-MM-DD HH:MM",
                  "Enter an exact system date and time using Chrysalis's native keyboard.",
                  draw::icon::kEdit);

        if (DaemonBridge::isQLaunchBuild()) {
            addAction(SetId::NativeAlbum, "System Applets & Power", "Horizon Native Album", "System Album Applet",
                      "Open Nintendo Switch's built-in Album applet.",
                      draw::icon::kSnapshots);
            addAction(SetId::MiiEditor, "System Applets & Power", "Mii Editor", "System Mii Maker",
                      "Open Nintendo Switch's built-in Mii Maker applet.",
                      draw::icon::kPerson);
        }
        addAction(SetId::SysSleepNow, "System Applets & Power", "Sleep Mode", "Put Switch to Sleep",
                  "Commit SD writes and put your console into sleep standby.",
                  draw::icon::kBedtime);
        addAction(SetId::RebootHekate, "System Applets & Power", "Reboot to Hekate", "Payload / Mariko RTC",
                  "Safely flush microSD writes and boot straight into Hekate's menu.",
                  draw::icon::kRestart, true);
        addAction(SetId::RestartConsole, "System Applets & Power", "Restart Console", "Reboot Horizon OS",
                  "Safely commit SD writes and perform an AutoRCM-safe restart.",
                  draw::icon::kRefresh, false, true);
        addAction(SetId::PowerOffConsole, "System Applets & Power", "Power Off Console", "Full Shutdown",
                  "Safely commit SD writes and power off your Switch completely.",
                  draw::icon::kPower, false, true);
        if (DaemonBridge::isQLaunchBuild() || ss.hasExefsNsp) {
            addAction(SetId::DisableChrysalis, "System Applets & Power", "Disable Custom HOME (Stock)",
                      "Revert 0100000000001000",
                      "Rename Chrysalis's exefs.nsp to .disabled and reboot into stock Horizon HOME.",
                      draw::icon::kWarning, false, true);
        }
        if (!DaemonBridge::isQLaunchBuild()) {
            addAction(SetId::ExitToHbMenu, "System Applets & Power", "Exit Chrysalis", "Return to Homebrew Menu",
                      "Close Chrysalis cleanly and return to hbmenu.",
                      draw::icon::kBack);
        }
    }
    return rows;
}

namespace {
struct SettingsSectionSpan {
    const char* title = "";
    int firstRow = 0;
    int count = 0;
    float y = 0.f;
    float height = 0.f;
};

struct CachedSettingsView {
    int tab = -1;
    std::string searchQuery;
    uint64_t dirtyGen = ~0ULL;
    uint64_t updaterRev = ~0ULL;
    bool mtpActive = false;
    bool mtpUsb = false;
    int mtpOp = 0;
    uint64_t mtpDone = 0;
    bool bulkActive = false;
    int bulkDone = 0;
    int bulkDownloaded = 0;
    bool cacheScanning = false;
    uint64_t cacheBytes = 0;
    std::string pingRes;
    std::string sdRes;
    int brightPct = -1;
    bool wifiConn = false;
    std::string ipAddr;
    int libSwitch = -1;
    int libTico = -1;
    int libHb = -1;
    bool usb30Reboot = false;

    std::vector<SettingRow> rows;
    std::vector<SettingsSectionSpan> sections;
    std::vector<float> rowVirtY;
    float totalContentH = 0.f;
};

const CachedSettingsView& getCachedActiveSettingsView(
    int activeTab,
    const std::string& searchQuery,
    uint64_t dirtyGen,
    const Config& cfg,
    const ChrysalisTheme& theme,
    const SystemInfo& sys,
    const MtpService& mtp,
    const SteamGridDbClient& sgdb,
    const LibraryManager& lib,
    const SystemSettingsCache& ss,
    const UpdaterService& updater,
    const BackupService& backup)
{
    static CachedSettingsView s_cache;
    const bool searching = !searchQuery.empty();
    const bool needsTab0Live = searching || (activeTab == 0);
    const uint64_t upRev = updater.revision();

    bool mtpActive = false, mtpUsb = false;
    int mtpOp = 0;
    uint64_t mtpDone = 0;
    if (needsTab0Live) {
        const auto ms = mtp.snapshot();
        mtpActive = ms.active;
        mtpUsb = ms.usbConnected;
        mtpOp = static_cast<int>(ms.op);
        mtpDone = ms.doneBytes;
    }

    bool bulkActive = false;
    int bulkDone = 0, bulkDownloaded = 0;
    if (needsTab0Live) {
        const auto bs = sgdb.bulkStatus();
        bulkActive = bs.active;
        bulkDone = bs.done;
        bulkDownloaded = bs.downloaded;
    }

    const int brightPct = static_cast<int>(std::round(std::clamp(sys.status().brightness, 0.f, 1.f) * 100.f));
    const bool wifiConn = sys.status().wifiConnected;
    const int libSw = lib.totalSwitchCount();
    const int libTi = lib.totalTicoCount();
    const int libHb = lib.totalHomebrewCount();
    const bool usb30Reb = backup.usb30RebootNeeded();

    const bool hit =
        s_cache.tab == activeTab &&
        s_cache.searchQuery == searchQuery &&
        s_cache.dirtyGen == dirtyGen &&
        s_cache.updaterRev == upRev &&
        s_cache.mtpActive == mtpActive &&
        s_cache.mtpUsb == mtpUsb &&
        s_cache.mtpOp == mtpOp &&
        s_cache.mtpDone == mtpDone &&
        s_cache.bulkActive == bulkActive &&
        s_cache.bulkDone == bulkDone &&
        s_cache.bulkDownloaded == bulkDownloaded &&
        s_cache.cacheScanning == ss.sgdbCacheScanning &&
        s_cache.cacheBytes == ss.sgdbCacheBytes &&
        s_cache.pingRes == ss.pingTestResult &&
        s_cache.sdRes == ss.sdBenchResult &&
        s_cache.brightPct == brightPct &&
        s_cache.wifiConn == wifiConn &&
        s_cache.ipAddr == ss.ipAddress &&
        s_cache.libSwitch == libSw &&
        s_cache.libTico == libTi &&
        s_cache.libHb == libHb &&
        s_cache.usb30Reboot == usb30Reb;

    if (hit) return s_cache;

    s_cache.tab = activeTab;
    s_cache.searchQuery = searchQuery;
    s_cache.dirtyGen = dirtyGen;
    s_cache.updaterRev = upRev;
    s_cache.mtpActive = mtpActive;
    s_cache.mtpUsb = mtpUsb;
    s_cache.mtpOp = mtpOp;
    s_cache.mtpDone = mtpDone;
    s_cache.bulkActive = bulkActive;
    s_cache.bulkDone = bulkDone;
    s_cache.bulkDownloaded = bulkDownloaded;
    s_cache.cacheScanning = ss.sgdbCacheScanning;
    s_cache.cacheBytes = ss.sgdbCacheBytes;
    s_cache.pingRes = ss.pingTestResult;
    s_cache.sdRes = ss.sdBenchResult;
    s_cache.brightPct = brightPct;
    s_cache.wifiConn = wifiConn;
    s_cache.ipAddr = ss.ipAddress;
    s_cache.libSwitch = libSw;
    s_cache.libTico = libTi;
    s_cache.libHb = libHb;
    s_cache.usb30Reboot = usb30Reb;

    // V1-H32: Snapshot updater ONCE per rebuild (not 7x during search!)
    const UpdateSnapshot upSnap = updater.snapshot();
    if (!searching) {
        s_cache.rows = buildTabSettingsRows(activeTab, cfg, theme, sys, mtp, sgdb, lib, ss, upSnap, backup);
    } else {
        const std::string qLower = toLowerAsciiSet(searchQuery);
        s_cache.rows.clear();
        for (int t = 0; t < kTabCount; ++t) {
            auto tabRows = buildTabSettingsRows(t, cfg, theme, sys, mtp, sgdb, lib, ss, upSnap, backup);
            for (auto& r : tabRows) {
                if (containsCaseInsensitive(r.label, qLower) ||
                    containsCaseInsensitive(r.value, qLower) ||
                    containsCaseInsensitive(r.section, qLower) ||
                    containsCaseInsensitive(r.description, qLower) ||
                    containsCaseInsensitive(kTabs[t].name, qLower)) {
                    r.section = kTabs[t].name;
                    s_cache.rows.push_back(std::move(r));
                }
            }
        }
    }

    // Precompute section spans & virtual Y offsets once per cache miss!
    const int n = static_cast<int>(s_cache.rows.size());
    s_cache.sections.clear();
    s_cache.rowVirtY.assign(static_cast<size_t>(n), 0.f);
    constexpr float kSecHdrH  = 38.f;
    constexpr float kRowH     = 48.f;
    constexpr float kCardPadB = 8.f;
    constexpr float kSecGap   = 12.f;

    float cursorY = 0.f;
    for (int i = 0; i < n; ) {
        const char* secTitle = s_cache.rows[i].section;
        int j = i;
        while (j < n && std::strcmp(s_cache.rows[j].section, secTitle) == 0) ++j;
        const int cnt = j - i;
        SettingsSectionSpan sp{secTitle, i, cnt, cursorY, kSecHdrH + cnt * kRowH + kCardPadB};
        for (int k = 0; k < cnt; ++k) {
            s_cache.rowVirtY[static_cast<size_t>(i + k)] = cursorY + kSecHdrH + k * kRowH;
        }
        s_cache.sections.push_back(sp);
        cursorY += sp.height + kSecGap;
        i = j;
    }
    s_cache.totalContentH = std::max(0.f, cursorY - kSecGap);
    return s_cache;
}
} // namespace

// ═════════════════════════════════════════════════════════════════════════════
// SYSTEM SETTINGS INPUT
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::triggerChrysalisUpdateAction(bool forceReinstall) {
    const auto up = m_updater.snapshot();
    if (up.state == UpdateState::Checking) {
        showToast("Already checking GitHub for updates...", 2.0f);
        m_audio.play(SoundId::Back);
        return;
    }
    if (up.state == UpdateState::Installing) {
        showToast("Installing update — please do not power off!", 2.5f);
        m_audio.play(SoundId::Back);
        return;
    }
    if (up.state == UpdateState::Downloading) {
        m_updater.cancelDownload();
        showToast("Cancelling update download...", 2.0f);
        m_audio.play(SoundId::Back);
        return;
    }
    if (up.state == UpdateState::ReadyToReboot) {
        // H-18: In standalone NRO mode, schedule reboot via display::requestPendingRebootAfterExit() + clean exit!
        const bool qlaunch = DaemonBridge::isQLaunchBuild();
        openConfirmModal(
            "Restart to Apply v" + up.latestVersion + "?",
            qlaunch
                ? ("Chrysalis v" + up.latestVersion + " is installed on your microSD card.\n\nReboot now to launch the updated HOME menu?")
                : ("Chrysalis v" + up.latestVersion + " is installed on your microSD card.\n\nChrysalis will shut down cleanly and reboot to finish applying the update."),
            "Restart Now", false,
            [this]() {
                if (!prepareSafePowerAction()) return;
                if (DaemonBridge::isQLaunchBuild()) {
                    m_daemon.rebootConsole();
                } else {
                    chrysalis::display::requestPendingRebootAfterExit();
                    app().requestExit();
                }
            });
        return;
    }
    if (up.state == UpdateState::UpdateAvailable ||
        (forceReinstall && up.hasCheckedOnce && (!up.assetApiUrl.empty() || !up.assetBrowserUrl.empty()))) {
        if (hasActiveCriticalSdWrite()) {
            showToast("Wait for active transfer/update to finish first!", 2.5f);
            m_audio.play(SoundId::Back);
            return;
        }
        std::string sizeStr;
        if (up.assetSize > 0) {
            char b[32]{};
            std::snprintf(b, sizeof(b), "%.1f MB", static_cast<double>(up.assetSize) / 1048576.0);
            sizeStr = b;
        }
        std::string title = forceReinstall
            ? ("Reinstall Chrysalis v" + up.latestVersion + "?")
            : ("Update to Chrysalis v" + up.latestVersion + "?");
        std::string body = "Current: v" + up.currentVersion + "  ->  Latest: v" + up.latestVersion;
        if (!sizeStr.empty()) body += "  (" + sizeStr + ")";
        body += "\n\nYour settings, accounts, music, themes & caches are preserved.";
        if (!up.releaseNotes.empty()) {
            body += "\n\n" + up.releaseNotes;
        }
        openConfirmModal(
            title, body,
            forceReinstall ? "Download & Reinstall" : "Download & Install",
            false,
            [this]() {
                if (m_mtp.snapshot().active) {
                    m_mtp.stop();
                    syncExternalConfigAfterMtp(false);
                }
                m_updateRebootPrompted = false;
                m_updater.startInstall();
                showToast("Downloading Chrysalis update from GitHub...", 2.6f);
            });
        return;
    }
    m_updateAvailNotified = false;
    m_updater.checkNow(true);
    showToast("Checking GitHub for Chrysalis updates...", 2.2f);
    m_audio.play(SoundId::Select);
}

void ChrysalisApp::handleSettingsInput(const NavDirs& nav, float dt) {
    (void)dt;
    auto& in = app().input();

    // Backspace / Close: if a search filter is active, B clears search first; second B closes Settings!
    if (in.isDown(nxui::Button::B)) {
        if (!m_settingsSearchQuery.empty()) {
            m_settingsSearchQuery.clear();
            m_settingsCursor = 0;
            m_settingsScroll = 0;
            m_audio.play(SoundId::Back);
            return;
        }
        if (m_ctrlRumbleTimer > 0.f) {
            m_ctrlRumbleTimer = 0.f;
            sendVibPulse(0, 0.f);
        }
        if (m_sysSet.btGamepadPairing && DaemonBridge::isQLaunchBuild()) {
            m_daemon.setBluetoothGamepadPairing(false);
            m_sysSet.btGamepadPairing = false;
            invalidateSettingsRowsCache();
        }
        m_settingsOpen = false;
        m_cfg.save();
        m_audio.play(SoundId::Back);
        return;
    }
    if (in.isDown(nxui::Button::Plus)) {
        if (m_ctrlRumbleTimer > 0.f) {
            m_ctrlRumbleTimer = 0.f;
            sendVibPulse(0, 0.f);
        }
        if (m_sysSet.btGamepadPairing && DaemonBridge::isQLaunchBuild()) {
            m_daemon.setBluetoothGamepadPairing(false);
            m_sysSet.btGamepadPairing = false;
            invalidateSettingsRowsCache();
        }
        m_settingsOpen = false;
        m_cfg.save();
        m_audio.play(SoundId::Back);
        return;
    }

    auto openSettingsSearch = [&]() {
        openKeyboard("Search Settings (empty to clear)", [this](const std::string& q) {
            m_settingsSearchQuery = q;
            m_settingsCursor = 0;
            m_settingsScroll = 0;
            m_audio.play(SoundId::Select);
        }, true);
        m_kbdText = m_settingsSearchQuery;
    };

    // [Y] opens live cross-tab Settings Search!
    if (in.isDown(nxui::Button::Y)) {
        openSettingsSearch();
        return;
    }

    // L / R (and ZL / ZR) switch between the 7 System Settings tabs smoothly
    if (in.isDown(nxui::Button::L) || in.isDown(nxui::Button::ZL)) {
        m_settingsSearchQuery.clear();
        m_settingsTab = (m_settingsTab + kTabCount - 1) % kTabCount;
        m_settingsCursor = 0;
        m_settingsScroll = 0;
        m_audio.play(SoundId::Tab);
        return;
    }
    if (in.isDown(nxui::Button::R) || in.isDown(nxui::Button::ZR)) {
        m_settingsSearchQuery.clear();
        m_settingsTab = (m_settingsTab + 1) % kTabCount;
        m_settingsCursor = 0;
        m_settingsScroll = 0;
        m_audio.play(SoundId::Tab);
        return;
    }

    const auto& cachedView = getCachedActiveSettingsView(
        m_settingsTab, m_settingsSearchQuery, m_settingsRowsDirtyGen, m_cfg, m_theme,
        m_sys, m_mtp, m_sgdb, m_lib, m_sysSet, m_updater, m_backup);
    const auto& rows = cachedView.rows;
    const int n = static_cast<int>(rows.size());
    if (n > 0) m_settingsCursor = std::clamp(m_settingsCursor, 0, n - 1);

    // Touch handling (tabs, search pill, clear chip, slider direct scrub, & rows)
    bool touchActivate = false;
    float touchSliderFrac = -1.f;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (!m_settingsSearchQuery.empty() && s_searchClearRect.width > 0.f && s_searchClearRect.contains(tx, ty)) {
            m_settingsSearchQuery.clear();
            m_settingsCursor = 0;
            m_settingsScroll = 0;
            m_audio.play(SoundId::Back);
            return;
        }
        if (m_settingsSearchRect.width > 0.f && m_settingsSearchRect.contains(tx, ty)) {
            openSettingsSearch();
            return;
        }
        for (int t = 0; t < kTabCount; ++t) {
            if (m_settingsTabRects[t].contains(tx, ty)) {
                m_settingsSearchQuery.clear();
                m_settingsTab = t;
                m_settingsCursor = 0;
                m_settingsScroll = 0;
                m_audio.play(SoundId::Tab);
                return;
            }
        }
        for (size_t i = 0; i < m_settingsRowRects.size() && i < rows.size(); ++i) {
            if (m_settingsRowRects[i].width > 0.f && m_settingsRowRects[i].contains(tx, ty)) {
                m_settingsCursor = static_cast<int>(i);
                touchActivate = true;
                if (i < s_sliderTrackRects.size() && s_sliderTrackRects[i].width > 12.f &&
                    s_sliderTrackRects[i].expanded(6.f).contains(tx, ty)) {
                    const float trackW = std::max(24.f, s_sliderTrackRects[i].width - 68.f);
                    touchSliderFrac = std::clamp((tx - (s_sliderTrackRects[i].x + 9.f)) / trackW, 0.f, 1.f);
                }
                break;
            }
        }
    }

    if (n > 0) {
        if (nav.up) {
            m_settingsCursor = (m_settingsCursor + n - 1) % n;
            m_audio.play(SoundId::Move);
            return;
        }
        if (nav.down) {
            m_settingsCursor = (m_settingsCursor + 1) % n;
            m_audio.play(SoundId::Move);
            return;
        }
    }
    if (n == 0) {
        if (in.isDown(nxui::Button::X) && !m_settingsSearchQuery.empty()) {
            m_settingsSearchQuery.clear();
            m_settingsCursor = 0;
            m_settingsScroll = 0;
            m_audio.play(SoundId::Back);
        }
        return;
    }

    const SetId act = rows[m_settingsCursor].id;

    // Contextual [X] shortcuts
    if (in.isDown(nxui::Button::X)) {
        if (act == SetId::HomeBgmToggle || act == SetId::HomeBgmVol) {
            std::string track = m_audio.nextTrack();
            if (!track.empty()) showToast("Now Playing: " + track, 2.0f);
            return;
        }
        if (act == SetId::CheckUpdate || act == SetId::SysCheckUpdate) {
            triggerChrysalisUpdateAction(true);
            return;
        }
        if (act == SetId::CustomLockWallpaper || act == SetId::SleepLockWall) {
            if (!m_cfg.customLockWallpaper.empty()) {
                m_cfg.customLockWallpaper.clear();
                clearLockWallpaper();
                m_cfg.save();
                invalidateSettingsRowsCache();
                m_audio.play(SoundId::ToggleOff);
                triggerHapticTick();
                showToast("Lock Screen Wallpaper cleared", 2.0f);
            }
            return;
        }
        if (!m_settingsSearchQuery.empty()) {
            m_settingsSearchQuery.clear();
            m_settingsCursor = 0;
            m_settingsScroll = 0;
            invalidateSettingsRowsCache();
            m_audio.play(SoundId::Back);
            return;
        }
    }

    const int delta = nav.right ? 1 : (nav.left ? -1 : 0);
    const bool pressA = in.isDown(nxui::Button::A) || touchActivate;
    if (!pressA && delta == 0) return;

    const int step = delta != 0 ? delta : 1;
    invalidateSettingsRowsCache();

    auto applyAccentLive = [&]() {
        nxui::Color sgdbAcc = m_sgdb.focusedAccentColor();
        bool hasSgdb = m_sgdb.hasFocusedAccentColor();
        const bool allowAdaptive = hasSgdb && m_cfg.adaptiveAccentGlow;
        const int effPreset = (m_cfg.accentPreset == 5 && !m_cfg.adaptiveAccentGlow) ? 0 : m_cfg.accentPreset;
        m_theme.applyAccentColor(ChrysalisTheme::accentColorForPreset(effPreset, &sgdbAcc, allowAdaptive));
    };

    switch (act) {
        // ── Tab 0: Appearance & Theme ────────────────────────────────────────
        case SetId::VisualMode: {
            int m = (static_cast<int>(m_cfg.visualMode) + step + 3) % 3;
            m_cfg.visualMode = static_cast<VisualMode>(m);
            m_cfg.autoDayNightTheme = false;
            m_theme.apply(m_cfg.visualMode, m_cfg.activeThemePack, app().gpu(), app().renderer());
            applyAccentLive();
            m_audio.play(SoundId::Select);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        }
        case SetId::AccentPreset: {
            m_cfg.accentPreset = (m_cfg.accentPreset + step + 6) % 6;
            applyAccentLive();
            m_audio.play(SoundId::Select);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            showToast(std::string("Accent: ") + Config::accentPresetName(m_cfg.accentPreset), 1.8f);
            return;
        }
        case SetId::AdaptiveAccentGlow:
            m_cfg.adaptiveAccentGlow = !m_cfg.adaptiveAccentGlow;
            applyAccentLive();
            m_audio.play(m_cfg.adaptiveAccentGlow ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::AutoDayNight:
            m_cfg.autoDayNightTheme = !m_cfg.autoDayNightTheme;
            m_lastAutoThemeHour = -1;
            if (m_cfg.autoDayNightTheme) updateAutoDayNightTheme();
            m_audio.play(m_cfg.autoDayNightTheme ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::ThemePack:
            cycleThemePack(step);
            applyAccentLive();
            m_audio.play(SoundId::Select);
            return;
        case SetId::CustomLockWallpaper:
        case SetId::SleepLockWall: {
            if (s_lockWallCandidates.empty()) refreshLockWallpaperCandidates();
            const int total = static_cast<int>(s_lockWallCandidates.size()) + 1;
            if (total <= 1) {
                if (!m_cfg.customLockWallpaper.empty()) {
                    m_cfg.customLockWallpaper.clear();
                    clearLockWallpaper();
                    m_cfg.save();
                    showToast("Lock Screen Wallpaper cleared", 2.0f);
                } else {
                    showToast("No images in wallpapers/ — upload from phone via QR Companion!", 2.8f);
                }
                m_audio.play(SoundId::Back);
                return;
            }
            int cur = 0;
            for (size_t i = 0; i < s_lockWallCandidates.size(); ++i) {
                if (s_lockWallCandidates[i] == m_cfg.customLockWallpaper) {
                    cur = static_cast<int>(i) + 1;
                    break;
                }
            }
            const int next = (cur + step + total) % total;
            if (next == 0) {
                m_cfg.customLockWallpaper.clear();
                clearLockWallpaper();
                showToast("Lock Screen Wallpaper: Blurred Hero (Default)", 2.0f);
            } else {
                m_cfg.customLockWallpaper = s_lockWallCandidates[next - 1];
                // V1-M14: Defer GPU upload until lock screen is actually open!
                if (m_lockScreenOpen) loadLockWallpaper();
                else clearLockWallpaper();
                showToast("Lock Screen Wallpaper: " + lockWallpaperDisplayName(m_cfg.customLockWallpaper), 2.2f);
            }
            m_cfg.save();
            m_audio.play(SoundId::Select);
            triggerHapticTick(0.06f, 12);
            return;
        }

        // ── Tab 0: Home & Navigation ─────────────────────────────────────────
        case SetId::HomeLayout:
            cycleHomeLayout(step);
            m_audio.play(SoundId::Select);
            return;
        case SetId::GridColumns: {
            int nextCols = m_cfg.gridColumns + step;
            if (nextCols > 7) nextCols = 4;
            if (nextCols < 4) nextCols = 7;
            applyGridColumns(nextCols);
            return;
        }
        case SetId::ShelfRows:
            m_cfg.shelfRows = (m_cfg.shelfRows == 1) ? 2 : 1;
            m_audio.play(SoundId::Select);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::SortMode: {
            int sm = (static_cast<int>(m_cfg.sortMode) + step + 5) % 5;
            m_cfg.sortMode = static_cast<SortMode>(sm);
            rebuildVisibleList(true);
            m_audio.play(SoundId::Select);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        }
        case SetId::FolderPlacement: {
            m_cfg.folderPlacement = (m_cfg.folderPlacement + step + 3) % 3;
            m_cfg.save();
            rebuildVisibleList(true);
            m_audio.play(SoundId::Tab);
            triggerHapticTick();
            showToast(std::string("Folder Position: ") + Config::folderPlacementName(m_cfg.folderPlacement), 1.8f);
            return;
        }
        case SetId::CategoryPills:
            m_cfg.showCategoryPills = !m_cfg.showCategoryPills;
            if (!m_cfg.showCategoryPills && m_categoryFilter != CategoryFilter::All) {
                setCategoryFilter(CategoryFilter::All, false);
            }
            m_audio.play(m_cfg.showCategoryPills ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::FolderPeekIcons:
            m_cfg.folderCoverStyle = (m_cfg.folderCoverStyle + step + 4) % 4;
            m_cfg.folderPeekIcons = (m_cfg.folderCoverStyle == 0);
            reloadPlatformBadgeAtlas();
            m_audio.play(SoundId::Select);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::PlatformBadges:
            m_cfg.showPlatformBadges = !m_cfg.showPlatformBadges;
            m_audio.play(m_cfg.showPlatformBadges ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::PlatformBadgeStyle: {
            m_cfg.platformBadgeStyle = (m_cfg.platformBadgeStyle + step + 4) % 4;
            reloadPlatformBadgeAtlas();
            m_audio.play(SoundId::Select);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            showToast(std::string("Platform Logos: ") + Config::platformBadgeStyleName(m_cfg.platformBadgeStyle), 1.8f);
            return;
        }
        case SetId::DockIconStyle:
            m_cfg.dockIconStyle = (m_cfg.dockIconStyle == 0) ? 1 : 0;
            draw::setDockIconStyle(m_cfg.dockIconStyle);
            m_audio.play(SoundId::Select);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            showToast(std::string("Bottom Dock Icons: ") + Config::dockIconStyleName(m_cfg.dockIconStyle), 1.8f);
            return;
        case SetId::CustomizeDock:
            if (!pressA) return;
            openDockEditorModal();
            return;
        case SetId::RunSetupWizard:
            if (!pressA) return;
            openSetupWizard(true);
            return;
        case SetId::GreetingBanner:
            m_cfg.showGreetingBanner = !m_cfg.showGreetingBanner;
            m_audio.play(m_cfg.showGreetingBanner ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::ZlZrPageSkip:
            m_cfg.zlZrPageSkip = !m_cfg.zlZrPageSkip;
            m_audio.play(m_cfg.zlZrPageSkip ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::NowPlayingPill:
            m_cfg.showNowPlayingPill = !m_cfg.showNowPlayingPill;
            m_audio.play(m_cfg.showNowPlayingPill ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::ReturnAnimStyle:
            m_cfg.returnAnimStyle = (m_cfg.returnAnimStyle + step + 3) % 3;
            m_audio.play(SoundId::Select);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::PortsRetroHome:
            m_cfg.showPortsRetroOnHome = !m_cfg.showPortsRetroOnHome;
            rebuildVisibleList(true);
            showToast(m_cfg.showPortsRetroOnHome
                          ? "Ports & Retro games now appear on HOME"
                          : "Ports & Retro games kept inside Folders only", 2.2f);
            m_audio.play(m_cfg.showPortsRetroOnHome ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::HomebrewFolder:
            m_cfg.showHomebrewFolder = !m_cfg.showHomebrewFolder;
            if (m_cfg.showHomebrewFolder) m_lib.startScan(m_cfg);
            rebuildVisibleList(true);
            m_audio.play(m_cfg.showHomebrewFolder ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::GiftWrap:
            m_cfg.giftWrapNewInstalls = !m_cfg.giftWrapNewInstalls;
            m_audio.play(m_cfg.giftWrapNewInstalls ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::ViewHidden:
            if (!pressA) return;
            if (m_cfg.hiddenKeys.empty()) {
                showToast("No hidden titles", 1.8f);
                m_audio.play(SoundId::Back);
                return;
            }
            m_activeFolder = "hidden";
            m_searchQuery.clear();
            m_settingsOpen = false;
            m_screen = ActiveScreen::Home;
            m_dockFocused = false;
            rebuildVisibleList(false);
            m_audio.play(SoundId::Select);
            return;
        case SetId::VaultOpen:
            if (!pressA) return;
            if (m_cfg.hasVaultPin()) {
                openDiscordPinModal(DiscordPinMode::VaultUnlock);
            } else if (!m_cfg.lockedKeys.empty()) {
                openVaultFolderUnlocked();
            } else {
                openDiscordPinModal(DiscordPinMode::VaultSetNew);
            }
            return;
        case SetId::VaultPinLock:
            if (!pressA) return;
            if (m_cfg.hasVaultPin()) {
                openDiscordPinModal(DiscordPinMode::VaultDisable);
            } else {
                openDiscordPinModal(DiscordPinMode::VaultSetNew);
            }
            return;
        case SetId::VaultPinChange:
            if (!pressA) return;
            if (m_cfg.hasVaultPin()) {
                openDiscordPinModal(DiscordPinMode::VaultChangeOld);
            }
            return;
        case SetId::ResetCustomOrder:
            if (!pressA) return;
            openConfirmModal(
                "Reset Custom Icon Order?",
                "Clear your saved manual icon positions on Home and inside folders?\n\nYou can reorder icons anytime by holding A (or long-pressing) on any tile.",
                "Reset Order", true,
                [this]() {
                    m_cfg.customOrder.clear();
                    m_cfg.customFolderOrders.clear();
                    if (m_cfg.sortMode == SortMode::Custom) {
                        m_cfg.sortMode = SortMode::LastPlayed;
                    }
                    m_cfg.save();
                    rebuildVisibleList(true);
                    showToast("Custom icon order reset", 2.0f);
                    m_audio.play(SoundId::Select);
                });
            return;
        case SetId::WebBrowserApp: {
            int bc = (static_cast<int>(m_cfg.preferredBrowser) + step + 6) % 6;
            m_cfg.preferredBrowser = static_cast<BrowserChoice>(bc);
            showToast(std::string("Web Browser button: ") + browserChoiceLabel(m_cfg.preferredBrowser), 2.0f);
            m_audio.play(SoundId::Select);
            m_cfg.save();
            return;
        }

        // ── Tab 0: Artwork & Services ────────────────────────────────────────
        case SetId::ZeroKeyArt:
            m_cfg.zeroKeyArtFallback = !m_cfg.zeroKeyArtFallback;
            m_sgdb.setZeroKeyFallback(m_cfg.zeroKeyArtFallback);
            m_autoArtCacheTriggered = false;
            m_lastArtKey.clear();
            m_audio.play(m_cfg.zeroKeyArtFallback ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::HeroQuality:
            m_cfg.heroHighQuality = !m_cfg.heroHighQuality;
            m_sgdb.setHighQuality(m_cfg.heroHighQuality);
            m_lastArtKey.clear();
            m_audio.play(m_cfg.heroHighQuality ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            showToast(m_cfg.heroHighQuality ? "Hero Quality: High (1280x720)" : "Hero Quality: Fast (640x360)", 2.0f);
            return;
        case SetId::FetchAllSgdb: {
            if (!pressA) return;
            auto st = m_sgdb.bulkStatus();
            if (st.active) {
                m_sgdb.cancelFetchAll();
                showToast("Cancelled artwork bulk download", 2.0f);
            } else {
                auto targets = m_lib.allArtTargets();
                m_sgdb.startFetchAll(std::move(targets));
                showToast("Downloading missing Heroes, Logos & Covers...", 2.5f);
            }
            m_audio.play(SoundId::Select);
            return;
        }
        case SetId::AutoFetchSgdb:
            m_cfg.autoFetchSgdb = !m_cfg.autoFetchSgdb;
            m_sgdb.setOptions(m_cfg.sgdbApiKey, m_cfg.autoFetchSgdb);
            m_autoArtCacheTriggered = false;
            m_audio.play(m_cfg.autoFetchSgdb ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::AutoImportSgdbKey: {
            if (!pressA) return;
            std::string foundKey = SteamGridDbClient::autoImportApiKey();
            if (!foundKey.empty()) {
                m_cfg.sgdbApiKey = foundKey;
                m_cfg.save();
                m_sgdb.setOptions(m_cfg.sgdbApiKey, m_cfg.autoFetchSgdb);
                m_autoArtCacheTriggered = false;
                m_lastArtKey.clear();
                m_audio.play(SoundId::Select);
                triggerHapticTick();
                showToast("Auto-imported SteamGridDB API key!", 2.4f);
            } else {
                m_audio.play(SoundId::Back);
                showToast("No SGDB key found in SwitchU / CardsNX / HeliumNX", 2.6f);
            }
            return;
        }
        case SetId::SetSgdbKey:
            if (pressA) {
                openKeyboard("SteamGridDB API Key", [this](const std::string& v) {
                    m_cfg.sgdbApiKey = v;
                    m_cfg.save();
                    m_sgdb.setOptions(m_cfg.sgdbApiKey, m_cfg.autoFetchSgdb);
                    m_autoArtCacheTriggered = false;
                    m_lastArtKey.clear();
                    invalidateSettingsRowsCache();
                    showToast(v.empty() ? "SteamGridDB API key cleared" : "SteamGridDB API key saved!", 2.2f);
                }, true);
                m_kbdText = m_cfg.sgdbApiKey;
            }
            return;
        case SetId::SetRaUser:
            if (pressA) {
                openKeyboard("RetroAchievements Username", [this](const std::string& v) {
                    m_cfg.raUsername = v;
                    m_cfg.save();
                    m_ra.shutdown();
                    m_ra.initialize(m_cfg.raUsername, m_cfg.raApiKey);
                    m_social.updateConfig(m_cfg);
                    m_cachedDetailsRaRev = ~0ULL;
                    m_cachedGlobalRaRev = ~0ULL;
                    showToast(v.empty() ? "RetroAchievements username cleared" : "RetroAchievements username updated", 2.0f);
                }, true);
                m_kbdText = m_cfg.raUsername;
            }
            return;
        case SetId::SetRaKey:
            if (pressA) {
                openKeyboard("RetroAchievements Web API Key", [this](const std::string& v) {
                    m_cfg.raApiKey = v;
                    m_cfg.save();
                    m_ra.shutdown();
                    m_ra.initialize(m_cfg.raUsername, m_cfg.raApiKey);
                    m_social.updateConfig(m_cfg);
                    m_cachedDetailsRaRev = ~0ULL;
                    m_cachedGlobalRaRev = ~0ULL;
                    showToast(v.empty() ? "RA API key cleared" : "RetroAchievements API key saved!", 2.2f);
                }, true);
                m_kbdText = m_cfg.raApiKey;
            }
            return;
        case SetId::SyncRa:
            if (pressA) {
                m_ra.refreshUserSummary();
                showToast("Refreshing RetroAchievements...", 2.0f);
                m_audio.play(SoundId::Select);
            }
            return;
        case SetId::DiscordRpc:
            m_cfg.discordRpcEnabled = !m_cfg.discordRpcEnabled;
            m_cfg.save();
            m_social.updateConfig(m_cfg);
            showToast(m_cfg.discordRpcEnabled
                          ? "Discord Rich Presence Enabled (shows Playing status in-game)"
                          : "Discord Rich Presence Disabled", 2.4f);
            m_audio.play(m_cfg.discordRpcEnabled ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            return;
        case SetId::DiscordPinLock:
            if (!pressA) return;
            if (m_cfg.hasDiscordPinLock()) {
                openDiscordPinModal(DiscordPinMode::Disable);
            } else {
                openDiscordPinModal(DiscordPinMode::SetNew);
            }
            return;
        case SetId::DiscordPinChange:
            if (!pressA) return;
            if (m_cfg.hasDiscordPinLock()) {
                openDiscordPinModal(DiscordPinMode::ChangeOld);
            }
            return;
        case SetId::DefaultUser: {
            const auto& accs = m_sys.accounts();
            if (accs.empty()) return;
            int cur = 0;
            if (!m_cfg.defaultUserUidHex.empty()) {
                for (size_t i = 0; i < accs.size(); ++i) {
                    if (accs[i].uidHex == m_cfg.defaultUserUidHex) { cur = static_cast<int>(i) + 1; break; }
                }
            }
            const int total = static_cast<int>(accs.size()) + 1;
            int next = (cur + step + total) % total;
            if (next == 0) {
                m_cfg.defaultUserUidHex.clear();
            } else {
                m_cfg.defaultUserUidHex = accs[next - 1].uidHex;
                m_sys.setActiveAccount(next - 1);
            }
            m_audio.play(SoundId::Select);
            m_cfg.save();
            return;
        }
        case SetId::RescanAll:
            if (pressA) {
                m_theme.scanPacks();
                m_theme.apply(m_cfg.visualMode, m_cfg.activeThemePack, app().gpu(), app().renderer());
                applyAccentLive();
                m_lib.startScan(m_cfg);
                m_album.startScan();
                refreshLockWallpaperCandidates();
                showToast("Rescanning Switch, Tico, Themes & Album...", 2.2f);
                m_audio.play(SoundId::Select);
            }
            return;
        case SetId::MtpToggle: {
            if (!pressA) return;
            if (!m_mtp.isActive() && hasActiveCriticalSdWrite()) {
                showToast("Wait for active transfer/update to finish first!", 2.5f);
                m_audio.play(SoundId::Back);
                return;
            }
            bool on = m_mtp.toggle();
            m_audio.play(on ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick();
            if (on) showToast("USB MTP Active — plug Switch into PC!", 2.4f);
            else {
                const bool reloaded = syncExternalConfigAfterMtp(true);
                auto snap = m_mtp.snapshot();
                if (!snap.errorText.empty()) showToast(snap.errorText, 2.2f);
                else if (reloaded) showToast("USB MTP Stopped — Config reloaded from SD!", 2.4f);
                else showToast("USB MTP Stopped", 2.2f);
            }
            return;
        }
        case SetId::CheckUpdate:
        case SetId::SysCheckUpdate:
            if (pressA) triggerChrysalisUpdateAction(false);
            return;
        case SetId::AutoCheckUpdates:
            m_cfg.autoCheckUpdates = !m_cfg.autoCheckUpdates;
            m_audio.play(m_cfg.autoCheckUpdates ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;

        // ── Tab 1: Controllers & Haptics ─────────────────────────────────────
        case SetId::CtrlTester:
            if (pressA) openControllerTester();
            return;
        case SetId::FindControllers:
            if (pressA) {
                if (!m_utilBusy.exchange(true)) {
                    if (m_utilThread.joinable()) m_utilThread.join();
                    showToast("Pulsing HD Rumble on all paired controllers...", 1.8f);
                    m_audio.play(SoundId::Select);
                    m_utilThread = std::thread([this]() {
                        try {
                            switchu::findControllers();
                        } catch (...) {
                        }
                        m_utilBusy.store(false);
                    });
                } else {
                    showToast("Another utility check is already running...", 1.8f);
                }
            }
            return;
        case SetId::PairWirelessCtrl: {
            if (!pressA) return;
            if (!DaemonBridge::isQLaunchBuild()) {
                showToast("Direct SYNC pairing requires QLaunch mode — use Change Grip / Order", 2.8f);
                m_audio.play(SoundId::Back);
                return;
            }
            const bool wantOn = !m_sysSet.btGamepadPairing;
            if (wantOn) {
                bool btOn = m_sysSet.btEnabled;
                if (R_SUCCEEDED(setsysGetBluetoothEnableFlag(&btOn)))
                    m_sysSet.btEnabled = btOn;
                if (!btOn) {
                    showToast("Bluetooth is off — enable Bluetooth in Internet & BT first", 2.8f);
                    m_audio.play(SoundId::Back);
                    return;
                }
            }
            if (m_daemon.setBluetoothGamepadPairing(wantOn)) {
                m_sysSet.btGamepadPairing = wantOn;
                if (wantOn) m_sysSet.btAudioDiscovering = false;
                showToast(wantOn
                              ? "Hold SYNC on your controller (30s)... Tap again to stop"
                              : "Wireless controller pairing stopped", 3.2f);
                m_audio.play(wantOn ? SoundId::ToggleOn : SoundId::ToggleOff);
                triggerHapticTick(0.06f, 12);
            } else {
                showToast("Failed to toggle Bluetooth gamepad pairing", 2.4f);
                m_audio.play(SoundId::Back);
            }
            return;
        }
        case SetId::GripOrder: {
            if (!pressA) return;
            if (DaemonBridge::isQLaunchBuild()) {
                if (m_sysSet.btGamepadPairing) {
                    m_daemon.setBluetoothGamepadPairing(false);
                    m_sysSet.btGamepadPairing = false;
                }
                if (m_sysSet.btAudioDiscovering) {
                    m_daemon.setBluetoothAudioDiscovering(false);
                    m_sysSet.btAudioDiscovering = false;
                }
                m_audio.play(SoundId::Select);
                if (m_daemon.launchControllers()) app().requestExit();
                else showToast("Failed to launch Controllers applet", 2.4f);
                return;
            }
            AppletType at = appletGetAppletType();
            if (at != AppletType_Application && at != AppletType_SystemApplication) {
                showToast("Launch via Title Takeover or QLaunch for Grip Applet", 3.0f);
                m_audio.play(SoundId::Back);
                return;
            }
            HidLaControllerSupportArg arg{};
            hidLaCreateControllerSupportArg(&arg);
            arg.hdr.player_count_max = 8;
            arg.hdr.enable_take_over_connection = 0;
            HidLaControllerSupportResultInfo res{};
            Result rc = hidLaShowControllerSupport(&res, &arg);
            refreshSystemSettingsCache();
            showToast(R_SUCCEEDED(rc) ? "Controller Grip / Order Updated" : "Controller Support closed", 2.0f);
            m_audio.play(SoundId::Select);
            return;
        }
        case SetId::KeyRemap: {
            if (!pressA) return;
            if (DaemonBridge::isQLaunchBuild()) {
                m_audio.play(SoundId::Select);
                if (m_daemon.launchControllerRemapping()) app().requestExit();
                else showToast("Failed to launch Key Remapping applet", 2.4f);
                return;
            }
            AppletType at = appletGetAppletType();
            if (at != AppletType_Application && at != AppletType_SystemApplication) {
                showToast("Launch via Title Takeover or QLaunch for Key Remapping", 3.0f);
                m_audio.play(SoundId::Back);
                return;
            }
            HidLaControllerKeyRemappingArg arg{};
            hidLaCreateControllerKeyRemappingArg(&arg);
            Result rc = hidLaShowControllerKeyRemappingForSystem(&arg, HidLaControllerSupportCaller_System);
            showToast(R_SUCCEEDED(rc) ? "Button Remapping Updated" : "Key Remapping requires QLaunch privilege", 2.4f);
            m_audio.play(SoundId::Select);
            return;
        }
        case SetId::TactileHaptics:
            m_cfg.tactileHaptics = !m_cfg.tactileHaptics;
            m_cfg.save();
            m_audio.play(m_cfg.tactileHaptics ? SoundId::ToggleOn : SoundId::ToggleOff);
            if (m_cfg.tactileHaptics) {
                triggerHapticTick(0.10f, 18);
                showToast("Tactile HD Rumble Haptics Enabled", 1.8f);
            }
            return;
        case SetId::Vibration: {
            int lvl = (m_sysSet.vibMasterVol < 0.05f) ? 0 : (m_sysSet.vibMasterVol < 0.75f ? 1 : 2);
            lvl = (lvl + step + 3) % 3;
            float nv = (lvl == 0) ? 0.0f : (lvl == 1 ? 0.5f : 1.0f);
            if (R_SUCCEEDED(setsysSetVibrationMasterVolume(nv))) {
                m_sysSet.vibMasterVol = nv;
                if (nv > 0.f) {
                    sendVibPulse(0, 0.35f * nv);
                    m_ctrlRumbleTimer = 0.14f;
                }
                m_audio.play(nv > 0.f ? SoundId::ToggleOn : SoundId::ToggleOff);
            } else {
                showToast("Unable to update vibration setting", 2.0f);
            }
            return;
        }
        case SetId::ProWired: {
            bool nv = !m_sysSet.usbFullKey;
            Result rc1 = setsysSetUsbFullKeyEnableFlag(nv);
            Result rc2 = MAKERESULT(Module_Libnx, 1);
            if (R_SUCCEEDED(hidsysInitialize())) {
                rc2 = hidsysEnableUsbFullKeyController(nv);
                hidsysExit();
            }
            if (R_SUCCEEDED(rc1) || R_SUCCEEDED(rc2)) {
                m_sysSet.usbFullKey = nv;
                m_audio.play(nv ? SoundId::ToggleOn : SoundId::ToggleOff);
                triggerHapticTick(0.06f, 12);
            } else {
                showToast("Failed to update Pro Controller Wired setting", 2.0f);
            }
            return;
        }
        case SetId::NfcToggle: {
            bool nv = !m_sysSet.nfcEnabled;
            if (R_SUCCEEDED(setsysSetNfcEnableFlag(nv))) {
                m_sysSet.nfcEnabled = nv;
                m_audio.play(nv ? SoundId::ToggleOn : SoundId::ToggleOff);
                triggerHapticTick(0.06f, 12);
            }
            return;
        }
        case SetId::TouchMode: {
            SetSysTouchScreenMode nm = (m_sysSet.touchScreenMode == 0)
                ? SetSysTouchScreenMode_Standard : SetSysTouchScreenMode_Stylus;
            if (R_SUCCEEDED(setsysSetTouchScreenMode(nm))) {
                m_sysSet.touchScreenMode = static_cast<int>(nm);
                m_audio.play(SoundId::Select);
            }
            return;
        }

        // ── Tab 2: Internet & Bluetooth ──────────────────────────────────────
        case SetId::NetConnect:
            if (!pressA) return;
            if (DaemonBridge::isQLaunchBuild()) {
                m_audio.play(SoundId::Select);
                if (m_daemon.launchNetConnect()) app().requestExit();
                else showToast("Failed to launch NetConnect applet", 2.4f);
            } else {
                showToast("Wi-Fi NetConnect Applet opens automatically when running as QLaunch HOME", 2.8f);
                m_audio.play(SoundId::Back);
            }
            return;
        case SetId::WifiToggle: {
            bool nv = !m_sysSet.wifiEnabled;
            if (R_SUCCEEDED(setsysSetWirelessLanEnableFlag(nv))) {
                m_sysSet.wifiEnabled = nv;
                showToast(nv ? "Wi-Fi Enabled" : "Wi-Fi Disabled", 1.8f);
                m_audio.play(nv ? SoundId::ToggleOn : SoundId::ToggleOff);
                triggerHapticTick(0.06f, 12);
            }
            return;
        }
        case SetId::BtToggle: {
            bool nv = !m_sysSet.btEnabled;
            if (!nv && DaemonBridge::isQLaunchBuild()) {
                if (m_sysSet.btGamepadPairing) {
                    m_daemon.setBluetoothGamepadPairing(false);
                    m_sysSet.btGamepadPairing = false;
                }
                if (m_sysSet.btAudioDiscovering) {
                    m_daemon.setBluetoothAudioDiscovering(false);
                    m_sysSet.btAudioDiscovering = false;
                }
            }
            if (R_SUCCEEDED(setsysSetBluetoothEnableFlag(nv))) {
                m_sysSet.btEnabled = nv;
                showToast(nv ? "Bluetooth Enabled" : "Bluetooth Disabled", 1.8f);
                m_audio.play(nv ? SoundId::ToggleOn : SoundId::ToggleOff);
                triggerHapticTick(0.06f, 12);
            }
            return;
        }
        case SetId::BtAudioScan:
            if (!pressA) return;
            if (DaemonBridge::isQLaunchBuild()) {
                const bool wantOn = !m_sysSet.btAudioDiscovering;
                if (m_daemon.setBluetoothAudioDiscovering(wantOn)) {
                    m_sysSet.btAudioDiscovering = wantOn;
                    if (wantOn) m_sysSet.btGamepadPairing = false;
                    showToast(m_sysSet.btAudioDiscovering
                                  ? "Bluetooth Audio discovery active — put headphones in pairing mode"
                                  : "Bluetooth Audio discovery stopped", 2.6f);
                    m_audio.play(m_sysSet.btAudioDiscovering ? SoundId::ToggleOn : SoundId::ToggleOff);
                } else {
                    showToast("Failed to toggle Bluetooth Audio discovery", 2.4f);
                    m_audio.play(SoundId::Back);
                }
            } else {
                showToast("Bluetooth Audio pairing requires QLaunch daemon mode", 2.6f);
                m_audio.play(SoundId::Back);
            }
            return;
        case SetId::AirplaneToggle: {
            bool airplaneOn = (!m_sysSet.wifiEnabled && !m_sysSet.btEnabled);
            bool enableRadios = airplaneOn;
            if (!enableRadios && DaemonBridge::isQLaunchBuild()) {
                if (m_sysSet.btGamepadPairing) {
                    m_daemon.setBluetoothGamepadPairing(false);
                    m_sysSet.btGamepadPairing = false;
                }
                if (m_sysSet.btAudioDiscovering) {
                    m_daemon.setBluetoothAudioDiscovering(false);
                    m_sysSet.btAudioDiscovering = false;
                }
            }
            const Result rcWifi = setsysSetWirelessLanEnableFlag(enableRadios);
            const Result rcBt   = setsysSetBluetoothEnableFlag(enableRadios);
            if (R_SUCCEEDED(rcWifi)) m_sysSet.wifiEnabled = enableRadios;
            if (R_SUCCEEDED(rcBt))   m_sysSet.btEnabled = enableRadios;
            if (R_SUCCEEDED(rcWifi) || R_SUCCEEDED(rcBt)) {
                const bool nowAir = (!m_sysSet.wifiEnabled && !m_sysSet.btEnabled);
                showToast(nowAir ? "Airplane Mode On" : "Airplane Mode Off", 1.8f);
                m_audio.play(nowAir ? SoundId::ToggleOn : SoundId::ToggleOff);
                triggerHapticTick(0.06f, 12);
            } else {
                showToast("Unable to update radio state", 2.0f);
                m_audio.play(SoundId::Back);
            }
            return;
        }
        case SetId::PingTest:
            if (pressA) { startAsyncPingTest(); m_audio.play(SoundId::Select); }
            return;
        case SetId::RefreshNet:
            if (pressA) {
                refreshSystemSettingsCache();
                showToast("Network status refreshed", 1.6f);
                m_audio.play(SoundId::Select);
            }
            return;

        // ── Tab 3: Display & Audio ───────────────────────────────────────────
        case SetId::Brightness: {
            float nb = (touchSliderFrac >= 0.f)
                ? std::clamp(touchSliderFrac, 0.05f, 1.0f)
                : std::clamp(m_sys.status().brightness + step * 0.1f, 0.05f, 1.0f);
            if (DaemonBridge::isQLaunchBuild()) m_daemon.setBrightness(nb);
            m_sys.setBrightness(nb);
            m_audio.play(step > 0 ? SoundId::SliderUp : SoundId::SliderDown);
            return;
        }
        case SetId::AutoBright: {
            bool nv = !m_sysSet.autoBrightness;
            Result rc = MAKERESULT(Module_Libnx, 1);
            if (R_SUCCEEDED(lblInitialize())) {
                rc = nv ? lblEnableAutoBrightnessControl() : lblDisableAutoBrightnessControl();
                lblExit();
            }
            if (R_SUCCEEDED(rc)) {
                m_sysSet.autoBrightness = nv;
                m_audio.play(nv ? SoundId::ToggleOn : SoundId::ToggleOff);
                triggerHapticTick(0.06f, 12);
            }
            return;
        }
        case SetId::OledIdleDim:
            m_cfg.oledIdleDim = !m_cfg.oledIdleDim;
            m_idleSeconds = 0.f;
            m_oledDimAlpha = 0.f;
            m_audio.play(m_cfg.oledIdleDim ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::Docked1080p:
            m_cfg.docked1080p = !m_cfg.docked1080p;
            m_audio.play(m_cfg.docked1080p ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            syncDockedPresentation();
            invalidateSettingsRowsCache();
            if (m_cfg.docked1080p && !app().gpu().is1080pCapable()) {
                showToast("Native 1080p Docked enabled — activates on next menu load", 2.8f);
            } else if (!m_cfg.docked1080p) {
                showToast("Docked 1080p disabled (running at 720p)", 2.2f);
            } else if (app().gpu().is1080pActive()) {
                showToast("Switched live to Native 1080p Docked!", 2.2f);
            } else {
                showToast("Native 1080p ready — activates automatically when docked", 2.4f);
            }
            return;
        case SetId::BurnIn: {
            // V1-H25: PreventsScreenBurnIn is bit 3 (0x8) in SetSysTvSettings.flags!
            SetSysTvSettings tv{};
            if (R_SUCCEEDED(setsysGetTvSettings(&tv))) {
                tv.flags ^= 0x8u;
                if (R_SUCCEEDED(setsysSetTvSettings(&tv))) {
                    m_sysSet.burnInReduction = (tv.flags & 0x8u) != 0;
                    chrysalis::display::notifyOmmTvSettingsChanged();
                    m_audio.play(m_sysSet.burnInReduction ? SoundId::ToggleOn : SoundId::ToggleOff);
                    triggerHapticTick(0.06f, 12);
                }
            }
            return;
        }
        case SetId::SystemTheme: {
            bool dark = !m_sysSet.systemDarkTheme;
            if (R_SUCCEEDED(setsysSetColorSetId(dark ? ColorSetId_Dark : ColorSetId_Light))) {
                m_sysSet.systemDarkTheme = dark;
                m_audio.play(SoundId::Select);
                showToast(dark ? "Horizon System Theme: Basic Black" : "Horizon System Theme: Basic White", 2.0f);
            }
            return;
        }
        case SetId::TvRes: {
            SetSysTvSettings tv{};
            if (R_SUCCEEDED(setsysGetTvSettings(&tv))) {
                tv.tv_resolution = (m_sysSet.tvResolution + step + 4) % 4;
                if (R_SUCCEEDED(setsysSetTvSettings(&tv))) {
                    m_sysSet.tvResolution = tv.tv_resolution;
                    chrysalis::display::notifyOmmTvSettingsChanged();
                    m_audio.play(SoundId::Select);
                }
            }
            return;
        }
        case SetId::TvUnderscan: {
            int nu = (touchSliderFrac >= 0.f)
                ? std::clamp(20 - static_cast<int>(std::round(touchSliderFrac * 20.f)), 0, 20)
                : std::clamp(m_sysSet.tvUnderscan - step, 0, 20);
            if (chrysalis::display::setTvUnderscanAndApply(static_cast<uint32_t>(nu))) {
                m_sysSet.tvUnderscan = nu;
                m_audio.play(step > 0 ? SoundId::SliderUp : SoundId::SliderDown);
            }
            return;
        }
        case SetId::RgbRange: {
            SetSysTvSettings tv{};
            if (R_SUCCEEDED(setsysGetTvSettings(&tv))) {
                tv.rgb_range = (m_sysSet.rgbRange + step + 3) % 3;
                if (R_SUCCEEDED(setsysSetTvSettings(&tv))) {
                    m_sysSet.rgbRange = tv.rgb_range;
                    chrysalis::display::notifyOmmTvSettingsChanged();
                    m_audio.play(SoundId::Select);
                }
            }
            return;
        }
        case SetId::TvPower: {
            // V1-H25: AllowsCec (Match TV Power State) is bit 2 (0x4) in SetSysTvSettings.flags!
            SetSysTvSettings tv{};
            if (R_SUCCEEDED(setsysGetTvSettings(&tv))) {
                tv.flags ^= 0x4u;
                if (R_SUCCEEDED(setsysSetTvSettings(&tv))) {
                    m_sysSet.tvMatchPower = (tv.flags & 0x4u) != 0;
                    chrysalis::display::notifyOmmTvSettingsChanged();
                    m_audio.play(m_sysSet.tvMatchPower ? SoundId::ToggleOn : SoundId::ToggleOff);
                    triggerHapticTick(0.06f, 12);
                }
            }
            return;
        }
        case SetId::SfxPack: {
            m_cfg.sfxPack = (m_cfg.sfxPack + step + 6) % 6;
            m_cfg.save();
            m_audio.previewSfxPack(m_cfg.sfxPack);
            triggerHapticTick(0.06f, 12);
            showToast(std::string("SFX Pack: ") + Config::sfxPackName(m_cfg.sfxPack), 1.8f);
            return;
        }
        case SetId::AmbientBgmMode: {
            m_cfg.ambientBgmMode = (m_cfg.ambientBgmMode + step + 3) % 3;
            m_audio.setAmbientBgmMode(m_safeModeRecovery ? 0 : m_cfg.ambientBgmMode);
            m_cfg.save();
            m_audio.play(SoundId::Select);
            triggerHapticTick(0.06f, 12);
            showToast(std::string("Cozy Ambient BGM: ") + ambientBgmLabel(m_cfg.ambientBgmMode), 2.0f);
            return;
        }
        case SetId::UiSfxToggle:
            m_cfg.enableSfx = !m_cfg.enableSfx;
            m_audio.setVolumes(m_cfg.enableSfx, m_cfg.sfxVolume, m_cfg.enableBgm, m_cfg.bgmVolume);
            m_audio.play(m_cfg.enableSfx ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::ConsoleFolderSounds:
            m_cfg.consoleFolderSounds = !m_cfg.consoleFolderSounds;
            if (!m_cfg.consoleFolderSounds) {
                m_audio.stopConsoleSfx();
                m_audio.setConsoleFolderBgm("");
                m_consoleBgmActiveSlug.clear();
                m_consoleHoverTimer = 0.f;
            }
            m_audio.play(m_cfg.consoleFolderSounds ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::UiSfxVol:
            m_cfg.sfxVolume = (touchSliderFrac >= 0.f)
                ? std::clamp(touchSliderFrac, 0.f, 1.f)
                : std::clamp(m_cfg.sfxVolume + step * 0.1f, 0.f, 1.f);
            m_audio.setVolumes(m_cfg.enableSfx, m_cfg.sfxVolume, m_cfg.enableBgm, m_cfg.bgmVolume);
            m_audio.play(step > 0 ? SoundId::SliderUp : SoundId::SliderDown);
            m_cfg.save();
            return;
        case SetId::HomeBgmToggle:
            m_cfg.enableBgm = !m_cfg.enableBgm;
            m_audio.setVolumes(m_cfg.enableSfx, m_cfg.sfxVolume, m_cfg.enableBgm, m_cfg.bgmVolume);
            m_audio.play(m_cfg.enableBgm ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::HomeBgmVol:
            m_cfg.bgmVolume = (touchSliderFrac >= 0.f)
                ? std::clamp(touchSliderFrac, 0.f, 1.f)
                : std::clamp(m_cfg.bgmVolume + step * 0.1f, 0.f, 1.f);
            m_audio.setVolumes(m_cfg.enableSfx, m_cfg.sfxVolume, m_cfg.enableBgm, m_cfg.bgmVolume);
            m_audio.play(step > 0 ? SoundId::SliderUp : SoundId::SliderDown);
            m_cfg.save();
            return;
        case SetId::MediaVol:
            m_cfg.mediaVolume = (touchSliderFrac >= 0.f)
                ? std::clamp(touchSliderFrac, 0.f, 1.f)
                : std::clamp(m_cfg.mediaVolume + step * 0.1f, 0.f, 1.f);
            m_audio.setMediaVolume(m_cfg.mediaVolume);
            m_videoPlayer.setVolume(m_cfg.mediaVolume);
            m_audio.play(step > 0 ? SoundId::SliderUp : SoundId::SliderDown);
            m_cfg.save();
            return;
        case SetId::FftVisualizer:
            m_cfg.showFftVisualizer = !m_cfg.showFftVisualizer;
            m_audio.play(m_cfg.showFftVisualizer ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::AudioOut: {
            int nm = (m_sysSet.audioOutputMode + step + 3) % 3;
            if (R_SUCCEEDED(setsysSetAudioOutputMode(
                    SetSysAudioOutputModeTarget_Unknown0, static_cast<SetSysAudioOutputMode>(nm)))) {
                m_sysSet.audioOutputMode = nm;
                m_audio.play(SoundId::Select);
            }
            return;
        }
        case SetId::HeadphoneMute: {
            bool nv = !m_sysSet.speakerAutoMute;
            if (R_SUCCEEDED(setsysSetSpeakerAutoMuteFlag(nv))) {
                m_sysSet.speakerAutoMute = nv;
                m_audio.play(nv ? SoundId::ToggleOn : SoundId::ToggleOff);
                triggerHapticTick(0.06f, 12);
            }
            return;
        }

        // ── Tab 4: Sleep Mode ────────────────────────────────────────────────
        case SetId::HandheldSleep: {
            SetSysSleepSettings sl{};
            if (R_SUCCEEDED(setsysGetSleepSettings(&sl))) {
                sl.handheld_sleep_plan = (m_sysSet.handheldSleepPlan + step + 6) % 6;
                if (R_SUCCEEDED(setsysSetSleepSettings(&sl))) {
                    m_sysSet.handheldSleepPlan = sl.handheld_sleep_plan;
                    m_audio.play(SoundId::Select);
                }
            }
            return;
        }
        case SetId::ConsoleSleep: {
            SetSysSleepSettings sl{};
            if (R_SUCCEEDED(setsysGetSleepSettings(&sl))) {
                sl.console_sleep_plan = (m_sysSet.consoleSleepPlan + step + 6) % 6;
                if (R_SUCCEEDED(setsysSetSleepSettings(&sl))) {
                    m_sysSet.consoleSleepPlan = sl.console_sleep_plan;
                    m_audio.play(SoundId::Select);
                }
            }
            return;
        }
        case SetId::MediaSleep: {
            SetSysSleepSettings sl{};
            if (R_SUCCEEDED(setsysGetSleepSettings(&sl))) {
                sl.flags ^= 1u;
                if (R_SUCCEEDED(setsysSetSleepSettings(&sl))) {
                    m_sysSet.preventMediaSleep = (sl.flags & 1u) != 0;
                    m_audio.play(m_sysSet.preventMediaSleep ? SoundId::ToggleOn : SoundId::ToggleOff);
                    triggerHapticTick(0.06f, 12);
                }
            }
            return;
        }
        case SetId::WakeAc: {
            SetSysSleepSettings sl{};
            if (R_SUCCEEDED(setsysGetSleepSettings(&sl))) {
                sl.flags ^= 2u;
                if (R_SUCCEEDED(setsysSetSleepSettings(&sl))) {
                    m_sysSet.wakeOnAcChange = (sl.flags & 2u) != 0;
                    m_audio.play(m_sysSet.wakeOnAcChange ? SoundId::ToggleOn : SoundId::ToggleOff);
                    triggerHapticTick(0.06f, 12);
                }
            }
            return;
        }
        case SetId::SleepLockToggle:
            m_cfg.lockScreenEnabled = !m_cfg.lockScreenEnabled;
            m_daemon.setLockScreenConfig(m_cfg.lockScreenEnabled);
            m_audio.play(m_cfg.lockScreenEnabled ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::SleepNow:
        case SetId::SysSleepNow:
            if (pressA) {
                m_audio.play(SoundId::Select);
                requestSystemSleep();
            }
            return;

        // ── Tab 5: Data & Storage ────────────────────────────────────────────
        case SetId::AlbumStorage: {
            SetSysPrimaryAlbumStorage np = (m_sysSet.primaryAlbumStorage == 1)
                ? SetSysPrimaryAlbumStorage_Nand : SetSysPrimaryAlbumStorage_SdCard;
            if (R_SUCCEEDED(setsysSetPrimaryAlbumStorage(np))) {
                m_sysSet.primaryAlbumStorage = static_cast<int>(np);
                m_audio.play(SoundId::Select);
            }
            return;
        }
        case SetId::SdBench:
            if (pressA) { startAsyncSdBench(); m_audio.play(SoundId::Select); }
            return;
        case SetId::ClearArt:
            if (pressA) {
                openConfirmModal(
                    "Clear Chrysalis Art Cache?",
                    "This removes Chrysalis's cached Hero, Logo & Cover files (" +
                        LibraryManager::formatBytes(m_sysSet.sgdbCacheBytes) +
                        ") from sdmc:/switch/ChrysalisNX/cache/sgdb.\n\nYour custom_art/, kept/ backups & SGDB game overrides will NOT be touched.",
                    "Clear Cache", true,
                    [this]() {
                        m_sgdb.clearAllLocalCache();
                        m_lastArtKey.clear();
                        ++m_heroReloadGen;
                        m_heroBlurCacheValid = false;
                        {
                            std::lock_guard<std::mutex> lk(m_utilMutex);
                            ++m_cacheScanGen;
                            m_pendingCacheReady = false;
                        }
                        m_sysSet.sgdbCacheBytes = 0;
                        m_sysSet.sgdbCacheScanning = true;
                        m_rescanArtCacheAfterClear = true;
                        m_artClearRescanTimer = 1.6f;
                        invalidateSettingsRowsCache();
                        if (const LibraryEntry* sel = selectedEntry(); sel && sel->kind != EntryKind::Folder) {
                            m_sgdb.setFocused(ArtRequest::fromEntry(*sel));
                        }
                        showToast("Chrysalis art cache cleared & refreshed", 2.2f);
                    });
            }
            return;
        case SetId::RescanStorage:
            if (pressA) {
                m_lib.startScan(m_cfg);
                m_album.startScan();
                refreshSystemSettingsCache();
                showToast("Rescanning Storage, Games & Album...", 2.2f);
                m_audio.play(SoundId::Select);
            }
            return;

        // ── Tab 6: System, Power-User Tools & Power ──────────────────────────
        case SetId::ToolCompanion:
            if (pressA) openCompanionModal();
            return;
        case SetId::ToolSysmodules:
            if (pressA) openSysmodulesModal();
            return;
        case SetId::ToolHbUpdater:
            if (pressA) openHbUpdaterModal();
            return;
        case SetId::ToolBackups:
            if (pressA) openBackupsModal();
            return;
        case SetId::ToolPlaytimeChart:
            if (pressA) openPlaytimeChartModal();
            return;
        case SetId::Usb30Force: {
            const bool wantOn = !m_sysSet.usb30Enabled;
            std::string err;
            if (m_backup.setUsb30Enabled(wantOn, &err)) {
                m_sysSet.usb30Enabled = m_backup.isUsb30Enabled();
                m_sysSet.usb30ActiveHos = m_backup.isUsb30ActiveInHos();
                m_audio.play(m_sysSet.usb30Enabled ? SoundId::ToggleOn : SoundId::ToggleOff);
                triggerHapticTick();
                showToast(m_sysSet.usb30Enabled
                              ? "USB 3.0 Force Enabled in system_settings.ini — Reboot to apply!"
                              : "USB 3.0 Force Disabled in system_settings.ini — Reboot to apply!", 3.0f);
            } else {
                m_audio.play(SoundId::Back);
                showToast(err.empty() ? "Failed to update system_settings.ini" : err, 3.0f);
            }
            return;
        }
        case SetId::SocTempPill:
            m_cfg.showSocTempPill = !m_cfg.showSocTempPill;
            m_audio.play(m_cfg.showSocTempPill ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            m_cfg.save();
            return;
        case SetId::ClockFormat:
            m_cfg.use24HourClock = !m_cfg.use24HourClock;
            m_cfg.save();
            m_audio.play(SoundId::Select);
            return;
        case SetId::SyncClockHttps:
            if (pressA) { startAsyncClockSync(); m_audio.play(SoundId::Select); }
            return;
        case SetId::SetManualClock:
            if (pressA) {
                const auto& st = m_sys.status();
                char curBuf[32]{};
                std::snprintf(curBuf, sizeof(curBuf), "%04d-%02d-%02d %02d:%02d",
                              st.localYear, st.localMonth, st.localDay, st.localHour, st.localMinute);
                openKeyboard("Date & Time (YYYY-MM-DD HH:MM)", [this](const std::string& v) {
                    int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0;
                    if (std::sscanf(v.c_str(), "%d-%d-%d %d:%d", &yr, &mo, &dy, &hr, &mn) == 5) {
                        static constexpr int kDaysInMonth[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
                        const bool leap = ((yr % 4 == 0) && (yr % 100 != 0)) || (yr % 400 == 0);
                        const int maxDy = (mo >= 1 && mo <= 12)
                            ? (kDaysInMonth[mo - 1] + ((mo == 2 && leap) ? 1 : 0))
                            : 0;
                        if (yr < 2000 || yr > 2060 || mo < 1 || mo > 12 ||
                            dy < 1 || dy > maxDy || hr < 0 || hr > 23 || mn < 0 || mn > 59) {
                            showToast("Invalid date/time (year 2000-2060, valid calendar date)", 2.6f);
                            return;
                        }
                        if (DaemonBridge::isQLaunchBuild()) {
                            if (m_daemon.setManualDateTime(static_cast<uint32_t>(yr), static_cast<uint32_t>(mo),
                                                           static_cast<uint32_t>(dy), static_cast<uint32_t>(hr),
                                                           static_cast<uint32_t>(mn))) {
                                m_sys.forcePollNow();
                                showToast("System clock updated via daemon", 2.2f);
                            } else {
                                showToast("Daemon rejected manual clock update", 2.4f);
                            }
                        } else {
                            std::string msg;
                            SystemInfo::setManualClock(yr, mo, dy, hr, mn, msg);
                            m_sys.forcePollNow();
                            showToast(msg, 2.4f);
                        }
                    } else {
                        showToast("Format must be YYYY-MM-DD HH:MM", 2.4f);
                    }
                });
                m_kbdText = curBuf;
            }
            return;
        case SetId::NativeAlbum:
            if (pressA) {
                if (DaemonBridge::isQLaunchBuild()) {
                    m_audio.play(SoundId::Select);
                    if (m_daemon.launchNativeAlbum()) app().requestExit();
                    else showToast("Failed to launch Native Album", 2.4f);
                } else {
                    showToast("Native Album opens when running as QLaunch HOME", 2.6f);
                    m_audio.play(SoundId::Back);
                }
            }
            return;
        case SetId::MiiEditor:
            if (pressA) {
                if (DaemonBridge::isQLaunchBuild()) {
                    m_audio.play(SoundId::Select);
                    if (m_daemon.launchMiiEditor()) app().requestExit();
                    else showToast("Failed to launch Mii Editor", 2.4f);
                } else {
                    showToast("Mii Editor opens when running as QLaunch HOME", 2.6f);
                    m_audio.play(SoundId::Back);
                }
            }
            return;
        case SetId::RebootHekate:
            if (pressA) {
                if (hasActiveCriticalSdWrite()) {
                    showToast("Wait for active transfer/update to finish first!", 2.5f);
                    m_audio.play(SoundId::Back);
                    return;
                }
                openConfirmModal(
                    "Reboot to Hekate?",
                    "This safely commits your microSD card and boots directly into Hekate's menu (works on both Erista and Mariko/OLED modchips).",
                    "Reboot to Hekate", false,
                    [this]() {
                        if (!prepareSafePowerAction()) return;
                        if (DaemonBridge::isQLaunchBuild()) m_daemon.rebootToHekate();
                        else rebootToHekateStandalone();
                    });
            }
            return;
        case SetId::RestartConsole:
            if (pressA) {
                if (hasActiveCriticalSdWrite()) {
                    showToast("Wait for active transfer/update to finish first!", 2.5f);
                    m_audio.play(SoundId::Back);
                    return;
                }
                openConfirmModal(
                    "Restart Nintendo Switch?",
                    "This will safely stop USB MTP, flush microSD writes, and reboot your Nintendo Switch (AutoRCM-safe).",
                    "Restart Now", true,
                    [this]() {
                        if (!prepareSafePowerAction()) return;
                        if (DaemonBridge::isQLaunchBuild()) m_daemon.rebootConsole();
                        else spsmShutdown(true);
                    });
            }
            return;
        case SetId::PowerOffConsole:
            if (pressA) {
                if (hasActiveCriticalSdWrite()) {
                    showToast("Wait for active transfer/update to finish first!", 2.5f);
                    m_audio.play(SoundId::Back);
                    return;
                }
                openConfirmModal(
                    "Power Off Nintendo Switch?",
                    "This will safely flush microSD writes and shut down your console completely.",
                    "Power Off", true,
                    [this]() {
                        if (!prepareSafePowerAction()) return;
                        if (DaemonBridge::isQLaunchBuild()) m_daemon.shutdownConsole();
                        else spsmShutdown(false);
                    });
            }
            return;
        case SetId::DisableChrysalis:
            if (pressA) {
                if (hasActiveCriticalSdWrite()) {
                    showToast("Wait for active transfer/update to finish first!", 2.5f);
                    m_audio.play(SoundId::Back);
                    return;
                }
                openConfirmModal(
                    "Return to Stock HOME Menu?",
                    "This disables sdmc:/atmosphere/contents/0100000000001000/exefs.nsp and reboots into stock Horizon OS.\n\nYou can re-enable Chrysalis anytime using Chrysalis Manager.",
                    "Disable & Reboot", true,
                    [this]() {
                        if (!prepareSafePowerAction()) return;
                        std::error_code ec;
                        const std::string active = "sdmc:/atmosphere/contents/0100000000001000/exefs.nsp";
                        const std::string disabled = "sdmc:/atmosphere/contents/0100000000001000/exefs.nsp.disabled";
                        fs::remove(disabled, ec);
                        ec.clear();
                        fs::rename(active, disabled, ec);
                        if (ec) {
                            m_sysSet.hasExefsNsp = hasInstalledExefsNsp();
                            showToast("Failed to disable exefs.nsp: " + ec.message(), 3.2f);
                            return;
                        }
                        m_sysSet.hasExefsNsp = false;
                        switchu::commitSdCard("disable-chrysalis-qlaunch");
                        if (DaemonBridge::isQLaunchBuild()) m_daemon.rebootConsole();
                        else spsmShutdown(true);
                    });
            }
            return;
        case SetId::ExitToHbMenu:
            if (pressA) {
                if (!prepareSafePowerAction()) return;
                app().requestExit();
            }
            return;
        default:
            break;
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// SYSTEM SETTINGS RENDERER (v2.0 MODERN CARD-GROUPED UX + SEARCH + TOGGLES)
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::renderSettingsDrawer(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();

    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.54f * m_settingsSlide));

    const float slideY = (1.f - m_settingsSlide) * 70.f;
    const nxui::Rect frame{24.f, 20.f + slideY, kScreenW - 48.f, kScreenH - 40.f};
    draw::drawShadow(ren, frame, 28.f, 0.34f * m_settingsSlide);
    ren.drawRoundedRect(frame, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(frame, pal.surfacePillBorder, 28.f, 1.5f);

    // ── Left Sidebar Rail ────────────────────────────────────────────────────
    const nxui::Rect rail{frame.x, frame.y, 286.f, frame.height};
    const nxui::Color railBg = pal.isDark ? nxui::Color(0x181B22FFu) : nxui::Color(0xF1F4F9FFu);
    ren.drawRoundedRect(rail, railBg, 28.f);
    ren.drawRect({rail.right() - 24.f, rail.y + 1.f, 24.f, rail.height - 2.f}, railBg);
    ren.drawRect({rail.right() - 1.f, rail.y + 12.f, 1.5f, rail.height - 24.f}, pal.cardDivider);

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSettings,
                            {rail.x + 34.f, rail.y + 38.f}, pal.accentMint, 26.f);
    ren.drawText("System Settings", {rail.x + 56.f, rail.y + 24.f}, &m_fonts.heading, pal.textPrimary);
    std::string subHdr = m_sysSet.firmware + (m_sysSet.docked ? "  •  Docked" : "  •  Handheld");
    ren.drawText(draw::ellipsize(subHdr, m_fonts.small, rail.width - 42.f),
                 {rail.x + 22.f, rail.y + 55.f}, &m_fonts.small, pal.textMuted);
    ren.drawRect({rail.x + 18.f, rail.y + 84.f, rail.width - 36.f, 1.f}, pal.cardDivider);

    float ty = rail.y + 98.f;
    constexpr float tabH = 66.f;
    const bool searching = !m_settingsSearchQuery.empty();
    for (int t = 0; t < kTabCount; ++t) {
        const nxui::Rect tr{rail.x + 14.f, ty, rail.width - 28.f, tabH - 8.f};
        m_settingsTabRects[t] = tr;
        const bool active = (!searching && t == m_settingsTab);

        if (active) {
            ren.drawRoundedRect(tr, pal.accentMint.withAlpha(0.20f), 16.f);
            ren.drawRoundedRectOutline(tr, pal.accentMint, 16.f, 2.0f);
            ren.drawRoundedRect({tr.x + 4.f, tr.y + 12.f, 5.f, tr.height - 24.f}, pal.accentMint, 2.5f);
        }
        draw::drawGlyphCentered(ren, m_fonts.icons, kTabs[t].glyph,
                                {tr.x + 30.f, tr.center().y},
                                active ? pal.accentMint : pal.textSecondary, 22.f);
        ren.drawText(kTabs[t].name, {tr.x + 54.f, tr.center().y - 10.f},
                     &m_fonts.body, active ? pal.textPrimary : pal.textSecondary);
        ty += tabH;
    }

    // Native Switch button hint footer at bottom of Settings sidebar
    {
        float fx = rail.x + 14.f;
        const float fy = rail.bottom() - 26.f;
        fx += draw::drawButtonChip(ren, fx, fy, "L/R", pal, m_fonts) + 4.f;
        ren.drawText("Tabs", {fx, fy - 7.f}, &m_fonts.micro, pal.textMuted);
        fx += m_fonts.micro.measure("Tabs").x + 10.f;
        fx += draw::drawButtonChip(ren, fx, fy, "Y", pal, m_fonts) + 4.f;
        ren.drawText("Search", {fx, fy - 7.f}, &m_fonts.micro, pal.textMuted);
        fx += m_fonts.micro.measure("Search").x + 10.f;
        fx += draw::drawButtonChip(ren, fx, fy, "B", pal, m_fonts) + 4.f;
        ren.drawText("Close", {fx, fy - 7.f}, &m_fonts.micro, pal.textMuted);
    }

    // ── Right Content Pane ───────────────────────────────────────────────────
    const nxui::Rect pane{rail.right() + 18.f, frame.y + 16.f, frame.width - rail.width - 34.f, frame.height - 32.f};

    if (searching) {
        ren.drawText("Search Results", {pane.x + 10.f, pane.y + 4.f}, &m_fonts.title, pal.accentMint);
        ren.drawText("Matching settings across all 7 categories",
                     {pane.x + 10.f, pane.y + 40.f}, &m_fonts.small, pal.textSecondary);
    } else {
        ren.drawText(kTabs[m_settingsTab].name, {pane.x + 10.f, pane.y + 4.f}, &m_fonts.title, pal.accentMint);
        ren.drawText(kTabs[m_settingsTab].subtitle, {pane.x + 10.f, pane.y + 40.f}, &m_fonts.small, pal.textSecondary);
    }

    // Top-right Search Pill (Y / Tap) + Clear chip when active
    s_searchClearRect = {};
    const float srchW = searching ? 260.f : 238.f;
    m_settingsSearchRect = {pane.right() - srchW - 8.f, pane.y + 10.f, srchW, 38.f};
    ren.drawRoundedRect(m_settingsSearchRect,
                        searching ? pal.accentMint.withAlpha(0.18f) : pal.cardSubtle, 19.f);
    ren.drawRoundedRectOutline(m_settingsSearchRect,
                               searching ? pal.accentMint : pal.cardDivider, 19.f, searching ? 1.5f : 1.0f);
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSearch,
                            {m_settingsSearchRect.x + 20.f, m_settingsSearchRect.center().y},
                            searching ? pal.accentMint : pal.textMuted, 18.f);
    if (searching) {
        ren.drawText(draw::ellipsize(m_settingsSearchQuery, m_fonts.small, m_settingsSearchRect.width - 78.f),
                     {m_settingsSearchRect.x + 38.f, m_settingsSearchRect.center().y - 8.f},
                     &m_fonts.small, pal.textPrimary);
        s_searchClearRect = {m_settingsSearchRect.right() - 34.f, m_settingsSearchRect.y + 5.f, 28.f, 28.f};
        ren.drawCircle(s_searchClearRect.center(), 11.f, pal.accentMint.withAlpha(0.24f));
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kClose, s_searchClearRect.center(), pal.accentMint, 14.f);
    } else {
        const float cw = draw::drawButtonChip(ren, m_settingsSearchRect.x + 34.f,
                                              m_settingsSearchRect.center().y, "Y", pal, m_fonts);
        ren.drawText("Search settings...",
                     {m_settingsSearchRect.x + 40.f + cw, m_settingsSearchRect.center().y - 8.f},
                     &m_fonts.small, pal.textMuted);
    }

    ren.drawRect({pane.x + 8.f, pane.y + 64.f, pane.width - 16.f, 1.f}, pal.cardDivider);

    float listTopY = pane.y + 74.f;

    // Context Summary Header Cards on Tabs 1 (Live Colored Switch/Joy-Con Graphic!), 5 (Segmented Storage!), and 6
    if (!searching && m_settingsTab == 1) {
        const nxui::Rect card{pane.x + 8.f, listTopY, pane.width - 16.f, 70.f};
        draw::drawSectionCard(ren, m_fonts.micro, m_theme, card, nullptr);
        draw::drawControllerIcon(ren, card.x + 18.f, card.center().y, m_sys.status(), pal, 1.38f);
        ren.drawText(m_sysSet.controllerSummary, {card.x + 68.f, card.y + 13.f}, &m_fonts.heading, pal.textPrimary);
        std::string battLine;
        if (m_sysSet.joyLeftBatt >= 0 || m_sysSet.joyRightBatt >= 0) {
            battLine = "Joy-Con (L): " + battBarsText(m_sysSet.joyLeftBatt, m_sysSet.joyLeftChg) +
                       "    •    Joy-Con (R): " + battBarsText(m_sysSet.joyRightBatt, m_sysSet.joyRightChg);
        } else if (m_sysSet.singleBatt >= 0) {
            battLine = "Controller Battery: " + battBarsText(m_sysSet.singleBatt, m_sysSet.singleChg);
        } else {
            battLine = "Console Battery: " + std::to_string(m_sys.status().batteryPercent) + "%" +
                       (m_sys.status().charging ? " (Charging)" : "");
        }
        ren.drawText(battLine, {card.x + 68.f, card.y + 41.f}, &m_fonts.small, pal.textSecondary);
        listTopY += 80.f;
    } else if (!searching && m_settingsTab == 5) {
        // Upgraded Multi-Segment Wii U / Switch Storage Breakdown Card
        const nxui::Rect card{pane.x + 8.f, listTopY, pane.width - 16.f, 152.f};
        draw::drawSectionCard(ren, m_fonts.micro, m_theme, card, "Storage Breakdown");

        // microSD segmented bar
        const uint64_t sdTot = m_sysSet.sdTotalBytes;
        const uint64_t sdFree = m_sysSet.sdFreeBytes;
        const uint64_t sdUsed = (sdTot > sdFree) ? (sdTot - sdFree) : 0;
        const uint64_t cacheB = std::min(sdUsed, m_sysSet.sgdbCacheBytes);
        const uint64_t albumB = std::min(sdUsed - cacheB, m_sysSet.albumBytes);
        const uint64_t gamesB = std::min(sdUsed - cacheB - albumB, m_sysSet.gamesEstBytes);
        const uint64_t otherB = (sdUsed > cacheB + albumB + gamesB) ? (sdUsed - cacheB - albumB - gamesB) : 0;
        const float invSd = (sdTot > 0) ? (1.f / static_cast<float>(sdTot)) : 0.f;

        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSdStorage,
                                {card.x + 26.f, card.y + 52.f}, pal.accentMint, 19.f);
        ren.drawText("microSD Card", {card.x + 44.f, card.y + 42.f}, &m_fonts.body, pal.textPrimary);
        std::string sdRight = LibraryManager::formatBytes(sdFree) + " free / " + LibraryManager::formatBytes(sdTot);
        nxui::Vec2 rsz = m_fonts.small.measure(sdRight);
        ren.drawText(sdRight, {card.right() - rsz.x - 18.f, card.y + 44.f}, &m_fonts.small, pal.textSecondary);

        draw::drawSegmentedStorageBar(ren, m_fonts.micro, m_theme,
                                      {card.x + 18.f, card.y + 66.f, card.width - 36.f, 40.f},
                                      static_cast<float>(gamesB) * invSd,
                                      static_cast<float>(albumB) * invSd,
                                      static_cast<float>(cacheB) * invSd,
                                      static_cast<float>(otherB) * invSd);

        // Compact NAND bar below
        const uint64_t nTot = m_sysSet.nandTotalBytes;
        const uint64_t nFree = m_sysSet.nandFreeBytes;
        const uint64_t nUsed = (nTot > nFree) ? (nTot - nFree) : 0;
        const float nFrac = (nTot > 0) ? std::clamp(static_cast<float>(nUsed) / static_cast<float>(nTot), 0.f, 1.f) : 0.f;

        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kStorage,
                                {card.x + 26.f, card.y + 124.f}, pal.badgeTime, 18.f);
        ren.drawText("System NAND", {card.x + 44.f, card.y + 114.f}, &m_fonts.small, pal.textPrimary);
        const nxui::Rect nBg{card.x + 158.f, card.y + 119.f, card.width - 356.f, 10.f};
        ren.drawRoundedRect(nBg, pal.cardDivider, 5.f);
        if (nFrac > 0.005f) {
            ren.drawRoundedRect({nBg.x, nBg.y, std::max(10.f, nBg.width * nFrac), nBg.height}, pal.badgeTime, 5.f);
        }
        std::string nRight = LibraryManager::formatBytes(nFree) + " free / " + LibraryManager::formatBytes(nTot);
        nxui::Vec2 nsz = m_fonts.micro.measure(nRight);
        ren.drawText(nRight, {card.right() - nsz.x - 18.f, card.y + 117.f}, &m_fonts.micro, pal.textSecondary);
        listTopY += 162.f;
    } else if (!searching && m_settingsTab == 6) {
        const auto& st = m_sys.status();
        const nxui::Rect card{pane.x + 8.f, listTopY, pane.width - 16.f, 88.f};
        draw::drawSectionCard(ren, m_fonts.micro, m_theme, card, nullptr);
        ren.drawText(m_sysSet.nickname + "   •   " + m_sysSet.modelName,
                     {card.x + 20.f, card.y + 10.f}, &m_fonts.heading, pal.textPrimary);

        std::string info2 = m_sysSet.firmware;
        if (!st.atmosphereVersion.empty()) {
            info2 += "   •   " + st.atmosphereVersion + (st.isEmuNand ? " (EmuMMC)" : " (SysMMC)");
        }
        info2 += DaemonBridge::isQLaunchBuild() ? "   •   QLaunch HOME" : "   •   NRO Mode";
        ren.drawText(draw::ellipsize(info2, m_fonts.small, card.width - 40.f),
                     {card.x + 20.f, card.y + 38.f}, &m_fonts.small, pal.textSecondary);

        std::string info3 = std::string(m_sysSet.docked ? "TV / Docked" : "Handheld") +
                            "   •   Battery: " + std::to_string(st.batteryPercent) + "%";
        const float liveSoc = m_sys.socTempC();
        if (liveSoc > 0.f) {
            char tb[32]{};
            std::snprintf(tb, sizeof(tb), "   •   SoC: %.1f°C", liveSoc);
            info3 += tb;
        } else if (st.socTempC > 0) {
            info3 += "   •   SoC: " + std::to_string(st.socTempC) + "°C";
        }
        if (st.gpuMhz > 0) info3 += "   •   GPU: " + std::to_string(st.gpuMhz) + " MHz";
        if (!m_sysSet.serialPrefix.empty()) info3 += "   •   SN: " + m_sysSet.serialPrefix;
        ren.drawText(draw::ellipsize(info3, m_fonts.micro, card.width - 40.f),
                     {card.x + 20.f, card.y + 62.f}, &m_fonts.micro, pal.textMuted);
        listTopY += 98.f;
    }

    const auto& cachedView = getCachedActiveSettingsView(
        m_settingsTab, m_settingsSearchQuery, m_settingsRowsDirtyGen, m_cfg, m_theme,
        m_sys, m_mtp, m_sgdb, m_lib, m_sysSet, m_updater, m_backup);
    const auto& rows = cachedView.rows;
    const auto& sections = cachedView.sections;
    const auto& rowVirtY = cachedView.rowVirtY;
    const int n = static_cast<int>(rows.size());
    m_settingsRowRects.assign(rows.size(), nxui::Rect{});
    s_sliderTrackRects.assign(rows.size(), nxui::Rect{});

    // Reserve Bottom Live Context Description Strip + compact footer hint
    constexpr float kDescH = 54.f;
    constexpr float kFootH = 22.f;
    const float descY = pane.bottom() - kFootH - kDescH - 6.f;
    const float listBotY = descY - 8.f;
    const float availH = std::max(80.f, listBotY - listTopY);

    if (n == 0) {
        draw::drawEmptyStateCard(ren, m_fonts.body, m_theme,
                                 {pane.x + 70.f, listTopY + 40.f, pane.width - 140.f, 260.f},
                                 "No Matching Settings",
                                 "Try a different keyword or press X to clear the search filter.",
                                 "X  Clear Search");
    } else {
        m_settingsCursor = std::clamp(m_settingsCursor, 0, n - 1);

        constexpr float kSecHdrH  = 38.f;
        constexpr float kRowH     = 48.f;
        const float totalContentH = cachedView.totalContentH;
        const float maxScrollPx = std::max(0.f, totalContentH - availH);

        // Keep selected row comfortably visible inside [listTopY, listBotY]
        float scrollPx = std::clamp(static_cast<float>(m_settingsScroll), 0.f, maxScrollPx);
        const float selTop = rowVirtY[m_settingsCursor];
        const float selBot = selTop + kRowH;
        if (selTop - 44.f < scrollPx) {
            scrollPx = std::max(0.f, selTop - 44.f);
        } else if (selBot + 16.f > scrollPx + availH) {
            scrollPx = std::min(maxScrollPx, selBot + 16.f - availH);
        }
        m_settingsScroll = static_cast<int>(std::round(scrollPx));

        const bool hasScroll = (totalContentH > availH + 2.f);
        const float cardX = pane.x + 8.f;
        const float cardW = pane.width - 16.f - (hasScroll ? 14.f : 0.f);

        const nxui::Rect listClip{pane.x, listTopY, pane.width, availH};
        ren.pushClipRect(listClip);

        const nxui::Color dangerCol(0xF25C68FFu);
        for (const auto& sec : sections) {
            const float sy = listTopY + sec.y - scrollPx;
            if (sy + sec.height < listTopY - 8.f || sy > listBotY + 8.f) continue;

            draw::drawSectionCard(ren, m_fonts.micro, m_theme, {cardX, sy, cardW, sec.height}, sec.title);

            for (int k = 0; k < sec.count; ++k) {
                const int i = sec.firstRow + k;
                const auto& r = rows[i];
                const float ry = sy + kSecHdrH + k * kRowH;
                if (ry + kRowH < listTopY - 4.f || ry > listBotY + 4.f) continue;

                const nxui::Rect rr{cardX + 10.f, ry + 2.f, cardW - 20.f, kRowH - 4.f};
                // V1-M28: Intersect stored touch hit-rects with listClip [listTopY, listBotY]!
                const float clipY0 = std::max(rr.y, listTopY);
                const float clipY1 = std::min(rr.bottom(), listBotY);
                if (clipY1 > clipY0 + 1.f) {
                    m_settingsRowRects[i] = {rr.x, clipY0, rr.width, clipY1 - clipY0};
                }
                const bool sel = (i == m_settingsCursor);

                if (sel) {
                    const nxui::Color hi = r.destructive ? dangerCol : pal.accentMint;
                    ren.drawRoundedRect(rr, hi.withAlpha(0.18f), 13.f);
                    ren.drawRoundedRectOutline(rr, hi, 13.f, 2.0f);
                } else if (r.highlight) {
                    ren.drawRoundedRect(rr, pal.accentMint.withAlpha(0.09f), 13.f);
                    ren.drawRoundedRectOutline(rr, pal.accentMint.withAlpha(0.35f), 13.f, 1.0f);
                } else if (k > 0) {
                    ren.drawRect({rr.x + 40.f, ry, rr.width - 52.f, 1.f}, pal.cardDivider.withAlpha(0.55f));
                }

                const nxui::Color icCol = r.destructive
                    ? dangerCol
                    : ((sel || r.highlight) ? pal.accentMint : pal.textSecondary);
                draw::drawGlyphCentered(ren, m_fonts.icons, r.glyph, {rr.x + 22.f, rr.center().y}, icCol, 20.f);
                ren.drawText(draw::ellipsize(r.label, m_fonts.body, rr.width - 380.f),
                             {rr.x + 46.f, rr.center().y - 9.5f}, &m_fonts.body,
                             r.destructive ? dangerCol : pal.textPrimary);

                // Control-Specific Right-Side Widget
                if (r.kind == ControlKind::Toggle) {
                    const int animKey = static_cast<int>(r.id);
                    const float target = r.boolState ? 1.f : 0.f;
                    auto it = m_settingsToggleAnim.find(animKey);
                    float cur = (it != m_settingsToggleAnim.end()) ? it->second : target;
                    if (std::abs(target - cur) > 0.004f) {
                        cur += (target - cur) * std::min(1.f, std::max(0.001f, m_lastDt) * 18.f);
                        app().requestRedraw();
                    } else {
                        cur = target;
                    }
                    m_settingsToggleAnim[animKey] = cur;

                    const float togX = rr.right() - 60.f;
                    const float togY = rr.center().y - 12.f;
                    draw::drawPillToggle(ren, m_theme, togX, togY, r.boolState, cur, sel);
                    if (r.id == SetId::Usb30Force && !r.value.empty()) {
                        nxui::Vec2 vsz = m_fonts.micro.measure(r.value);
                        ren.drawText(r.value, {togX - vsz.x - 12.f, rr.center().y - vsz.y * 0.5f},
                                     &m_fonts.micro, r.boolState ? pal.accentMint : pal.textMuted);
                    }
                } else if (r.kind == ControlKind::Slider) {
                    const nxui::Rect slRect{rr.right() - 252.f, rr.center().y - 13.f, 238.f, 26.f};
                    const float sY0 = std::max(slRect.y, listTopY);
                    const float sY1 = std::min(slRect.bottom(), listBotY);
                    if (sY1 > sY0 + 1.f) {
                        s_sliderTrackRects[i] = {slRect.x, sY0, slRect.width, sY1 - sY0};
                    }
                    draw::drawSliderBar(ren, m_fonts.small, m_theme, slRect, r.sliderVal, r.value.c_str(), sel);
                } else {
                    std::string valStr = r.value;
                    if (sel && r.kind == ControlKind::Cycle) valStr = "<  " + valStr + "  >";
                    valStr = draw::ellipsize(valStr, m_fonts.small, 330.f);
                    nxui::Vec2 vsz = m_fonts.small.measure(valStr);
                    const nxui::Color valCol = r.destructive
                        ? dangerCol
                        : ((sel || r.highlight) ? pal.accentMint : pal.textSecondary);
                    const float vx = rr.right() - vsz.x - 16.f;
                    if (r.id == SetId::AccentPreset) {
                        ren.drawCircle({vx - 14.f, rr.center().y}, 6.5f, pal.accentMint);
                        ren.drawRoundedRectOutline({vx - 20.5f, rr.center().y - 6.5f, 13.f, 13.f},
                                                   nxui::Color::white().withAlpha(0.7f), 6.5f, 1.f);
                    }
                    ren.drawText(valStr, {vx, rr.center().y - vsz.y * 0.5f - 1.f}, &m_fonts.small, valCol);
                }
            }
        }
        ren.popClipRect();

        if (hasScroll) {
            const float scrollFrac = (maxScrollPx > 0.f) ? (scrollPx / maxScrollPx) : 0.f;
            const float visFrac = std::clamp(availH / std::max(1.f, totalContentH), 0.08f, 1.f);
            draw::drawScrollbar(ren, m_theme, {pane.right() - 10.f, listTopY + 2.f, 6.f, availH - 4.f},
                                scrollFrac, visFrac);
        }
    }

    // ── Bottom Live Context Description Strip ────────────────────────────────
    const nxui::Rect descCard{pane.x + 8.f, descY, pane.width - 16.f, kDescH};
    ren.drawRoundedRect(descCard, pal.cardSubtle, 14.f);
    ren.drawRoundedRectOutline(descCard, pal.cardDivider, 14.f, 1.0f);
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kInfo,
                            {descCard.x + 24.f, descCard.center().y}, pal.accentMint, 19.f);
    if (n > 0 && m_settingsCursor >= 0 && m_settingsCursor < n) {
        const auto& cur = rows[m_settingsCursor];
        std::string descTxt = !cur.description.empty()
            ? cur.description
            : (cur.label + " (" + cur.value + ")");
        if (searching) {
            descTxt = std::string("[") + kTabs[cur.tabIndex].name + "]  " + descTxt;
        }
        auto lines = draw::wrapLines(descTxt, m_fonts.small, descCard.width - 62.f, 2);
        float ly = (lines.size() <= 1) ? (descCard.center().y - 8.f) : (descCard.y + 9.f);
        for (const auto& ln : lines) {
            ren.drawText(ln, {descCard.x + 44.f, ly}, &m_fonts.small, pal.textSecondary);
            ly += 19.f;
        }
    } else {
        ren.drawText("Press Y to search any setting across all 7 categories.",
                     {descCard.x + 44.f, descCard.center().y - 8.f}, &m_fonts.small, pal.textMuted);
    }

    // Bottom Footer Hint Strip
    std::string hint = searching
        ? "A / Left / Right / Tap: Adjust   •   X / B: Clear Search   •   Y: Edit Search"
        : (m_settingsTab == 5
            ? "Tip: Press Y on any game -> Manage tab to set Completion Status, open Artwork Studio, Move or Delete"
            : "A / Left / Right / Tap: Adjust   •   Y: Search Settings   •   L / R: Switch Tab   •   B: Close");
    ren.drawText(draw::ellipsize(hint, m_fonts.micro, pane.width - 96.f),
                 {pane.x + 12.f, pane.bottom() - 18.f}, &m_fonts.micro, pal.textMuted);

    if (n > 0) {
        std::string sc = std::to_string(m_settingsCursor + 1) + " / " + std::to_string(n);
        nxui::Vec2 scsz = m_fonts.micro.measure(sc);
        ren.drawText(sc, {pane.right() - scsz.x - 10.f, pane.bottom() - 18.f}, &m_fonts.micro, pal.textMuted);
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// BUILT-IN LIVE CONTROLLER, STICK & HD RUMBLE TESTER MODAL
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::openControllerTester() {
    m_ctrlTestOpen = true;
    m_ctrlExitHoldSec = 0.f;
    m_ctrlRumbleTimer = 0.f;
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::triggerTestRumble(int side) {
    if (side < 0) {
        m_ctrlRumbleTimer = 0.f;
        sendVibPulse(0, 0.f);
        return;
    }
    sendVibPulse(side, 0.45f);
    m_ctrlRumbleTimer = 0.22f;
}

void ChrysalisApp::handleControllerTesterInput(float dt) {
    auto& in = app().input();

    if (in.isHeld(nxui::Button::B)) {
        m_ctrlExitHoldSec += dt;
        if (m_ctrlExitHoldSec >= 0.80f) {
            triggerTestRumble(-1);
            m_ctrlTestOpen = false;
            m_ctrlExitHoldSec = 0.f;
            m_audio.play(SoundId::Back);
            return;
        }
    } else {
        m_ctrlExitHoldSec = 0.f;
    }

    if ((in.isHeld(nxui::Button::L) && in.isDown(nxui::Button::ZL)) ||
        (in.isHeld(nxui::Button::ZL) && in.isDown(nxui::Button::L))) {
        triggerTestRumble(1);
    }
    if ((in.isHeld(nxui::Button::R) && in.isDown(nxui::Button::ZR)) ||
        (in.isHeld(nxui::Button::ZR) && in.isDown(nxui::Button::R))) {
        triggerTestRumble(2);
    }

    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (m_ctrlTestExitRect.contains(tx, ty)) {
            triggerTestRumble(-1);
            m_ctrlTestOpen = false;
            m_audio.play(SoundId::Back);
            return;
        }
        if (m_ctrlTestRumbleLRect.contains(tx, ty)) {
            triggerTestRumble(1);
            return;
        }
        if (m_ctrlTestRumbleRRect.contains(tx, ty)) {
            triggerTestRumble(2);
            return;
        }
    }
}

void ChrysalisApp::renderControllerTester(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    auto& in = app().input();

    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.68f));

    const nxui::Rect card{110.f, 52.f, kScreenW - 220.f, kScreenH - 104.f};
    draw::drawShadow(ren, card, 28.f, 0.38f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 2.0f);

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kGamepad,
                            {card.x + 40.f, card.y + 42.f}, pal.accentMint, 28.f);
    ren.drawText("Controller, Stick & HD Rumble Tester", {card.x + 64.f, card.y + 26.f},
                 &m_fonts.heading, pal.textPrimary);
    ren.drawText(m_sysSet.controllerSummary + "   •   Press any button or move sticks to verify live",
                 {card.x + 64.f, card.y + 54.f}, &m_fonts.small, pal.textSecondary);

    m_ctrlTestExitRect = {card.right() - 188.f, card.y + 24.f, 162.f, 42.f};
    ren.drawRoundedRect(m_ctrlTestExitRect, pal.cardSubtle, 21.f);
    ren.drawRoundedRectOutline(m_ctrlTestExitRect, pal.cardDivider, 21.f, 1.2f);
    if (m_ctrlExitHoldSec > 0.01f) {
        float pf = std::clamp(m_ctrlExitHoldSec / 0.80f, 0.f, 1.f);
        ren.drawRoundedRect({m_ctrlTestExitRect.x, m_ctrlTestExitRect.y,
                             std::max(14.f, m_ctrlTestExitRect.width * pf), m_ctrlTestExitRect.height},
                            pal.accentMint.withAlpha(0.38f), 21.f);
    }
    const std::string exLbl = "Hold B / Tap Exit";
    nxui::Vec2 exsz = m_fonts.small.measure(exLbl);
    ren.drawText(exLbl, {m_ctrlTestExitRect.center().x - exsz.x * 0.5f,
                         m_ctrlTestExitRect.center().y - exsz.y * 0.5f - 0.5f},
                 &m_fonts.small, pal.textPrimary);

    ren.drawRect({card.x + 24.f, card.y + 84.f, card.width - 48.f, 1.f}, pal.cardDivider);

    auto drawKey = [&](float x, float y, float w, float h, const char* lbl, nxui::Button btn) {
        const bool held = in.isHeld(btn);
        const nxui::Rect r{x, y, w, h};
        ren.drawRoundedRect(r, held ? pal.accentMint : pal.cardSubtle, h * 0.45f);
        ren.drawRoundedRectOutline(r, held ? pal.accentMint : pal.cardDivider, h * 0.45f, held ? 2.f : 1.2f);
        nxui::Vec2 lsz = m_fonts.small.measure(lbl);
        ren.drawText(lbl, {r.center().x - lsz.x * 0.5f, r.center().y - lsz.y * 0.5f - 0.5f},
                     &m_fonts.small, held ? nxui::Color::white() : pal.textPrimary);
    };

    const float topRowY = card.y + 104.f;
    drawKey(card.x + 44.f,  topRowY, 108.f, 40.f, "ZL", nxui::Button::ZL);
    drawKey(card.x + 164.f, topRowY, 108.f, 40.f, "L",  nxui::Button::L);
    drawKey(card.center().x - 104.f, topRowY, 92.f, 40.f, "-", nxui::Button::Minus);
    drawKey(card.center().x + 12.f,  topRowY, 92.f, 40.f, "+", nxui::Button::Plus);
    drawKey(card.right() - 272.f, topRowY, 108.f, 40.f, "R",  nxui::Button::R);
    drawKey(card.right() - 152.f, topRowY, 108.f, 40.f, "ZR", nxui::Button::ZR);

    auto drawStickPad = [&](float cx, float cy, const char* title, float sx, float sy, nxui::Button clickBtn) {
        constexpr float rad = 74.f;
        const nxui::Rect outer{cx - rad, cy - rad, rad * 2.f, rad * 2.f};
        ren.drawRoundedRect(outer, pal.cardSubtle, rad);
        ren.drawRoundedRectOutline(outer, in.isHeld(clickBtn) ? pal.accentMint : pal.cardDivider, rad,
                                   in.isHeld(clickBtn) ? 3.f : 1.5f);
        ren.drawRect({cx - rad + 10.f, cy - 0.5f, rad * 2.f - 20.f, 1.f}, pal.cardDivider);
        ren.drawRect({cx - 0.5f, cy - rad + 10.f, 1.f, rad * 2.f - 20.f}, pal.cardDivider);

        const float dx = std::clamp(sx, -1.f, 1.f) * (rad - 16.f);
        const float dy = -std::clamp(sy, -1.f, 1.f) * (rad - 16.f);
        const bool moved = (std::abs(sx) > 0.08f || std::abs(sy) > 0.08f || in.isHeld(clickBtn));
        ren.drawRoundedRect({cx + dx - 14.f, cy + dy - 14.f, 28.f, 28.f},
                            moved ? pal.accentMint : pal.textSecondary, 14.f);

        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "%s  (%+.2f, %+.2f)%s", title, sx, sy,
                      in.isHeld(clickBtn) ? " [CLICK]" : "");
        nxui::Vec2 sz = m_fonts.small.measure(buf);
        ren.drawText(buf, {cx - sz.x * 0.5f, cy + rad + 14.f}, &m_fonts.small,
                     moved ? pal.accentMint : pal.textSecondary);
    };

    const float stickY = card.y + 256.f;
    drawStickPad(card.x + 170.f, stickY, "Left Stick", in.leftStickX(), in.leftStickY(), nxui::Button::LStick);
    drawStickPad(card.right() - 170.f, stickY, "Right Stick", in.rightStickX(), in.rightStickY(), nxui::Button::RStick);

    const float dpX = card.center().x - 134.f;
    const float dpY = stickY - 22.f;
    drawKey(dpX - 24.f, dpY - 52.f, 48.f, 44.f, "U", nxui::Button::DUp);
    drawKey(dpX - 24.f, dpY + 52.f, 48.f, 44.f, "D", nxui::Button::DDown);
    drawKey(dpX - 78.f, dpY,        48.f, 44.f, "L", nxui::Button::DLeft);
    drawKey(dpX + 30.f, dpY,        48.f, 44.f, "R", nxui::Button::DRight);

    const float abX = card.center().x + 134.f;
    const float abY = stickY - 22.f;
    drawKey(abX - 24.f, abY - 52.f, 48.f, 44.f, "X", nxui::Button::X);
    drawKey(abX - 24.f, abY + 52.f, 48.f, 44.f, "B", nxui::Button::B);
    drawKey(abX - 78.f, abY,        48.f, 44.f, "Y", nxui::Button::Y);
    drawKey(abX + 30.f, abY,        48.f, 44.f, "A", nxui::Button::A);

    const float botY = card.bottom() - 104.f;
    m_ctrlTestRumbleLRect = {card.x + 44.f, botY, 276.f, 48.f};
    m_ctrlTestRumbleRRect = {card.x + 340.f, botY, 276.f, 48.f};

    auto drawRumbleBtn = [&](const nxui::Rect& r, const char* lbl) {
        ren.drawRoundedRect(r, pal.accentMint.withAlpha(0.18f), 24.f);
        ren.drawRoundedRectOutline(r, pal.accentMint, 24.f, 1.6f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kVibration,
                                {r.x + 26.f, r.center().y}, pal.accentMint, 20.f);
        ren.drawText(lbl, {r.x + 48.f, r.center().y - 8.f}, &m_fonts.small, pal.textPrimary);
    };
    drawRumbleBtn(m_ctrlTestRumbleLRect, "L+ZL / Tap: Left HD Rumble");
    drawRumbleBtn(m_ctrlTestRumbleRRect, "R+ZR / Tap: Right HD Rumble");

    const nxui::Rect tpRect{card.x + 638.f, botY, card.right() - 44.f - (card.x + 638.f), 48.f};
    ren.drawRoundedRect(tpRect, pal.cardSubtle, 24.f);
    char tpBuf[64]{};
    if (in.isTouching()) {
        std::snprintf(tpBuf, sizeof(tpBuf), "Touch Active: (%.0f, %.0f)", in.touchX(), in.touchY());
    } else {
        std::snprintf(tpBuf, sizeof(tpBuf), "Touch Screen: Ready");
    }
    nxui::Vec2 tpsz = m_fonts.small.measure(tpBuf);
    ren.drawText(tpBuf, {tpRect.center().x - tpsz.x * 0.5f, tpRect.center().y - tpsz.y * 0.5f - 0.5f},
                 &m_fonts.small, in.isTouching() ? pal.accentMint : pal.textSecondary);

    ren.drawText("Move sticks slowly to check for stick drift   •   Hold B (0.8s) or tap Exit to return",
                 {card.x + 44.f, card.bottom() - 32.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// GAME DETAILS TAB 4: SWITCH-STYLE MANAGE SOFTWARE TAB
// (Non-blocking SoftwareStorageInfo + Status Cycler + Art Studio + Safe Delete)
// ═════════════════════════════════════════════════════════════════════════════

namespace {
enum class ManageAct {
    Launch,
    Resume,
    CloseApp,
    GameStatus,
    ArtStudio,
    CropHero,
    Favorite,
    MoveIcon,
    MoveStorage,
    RenameTitle,
    ChangeConsole,
    AssignFolder,
    ToggleLock,
    ToggleHide,
    RefreshArt,
    ClearArt,
    DeleteSave,
    DeleteSoft,
};

struct ManageRow {
    ManageAct act;
    std::string lbl;
    std::string sub;
    uint32_t glyph;
    bool danger = false;
    bool cyclable = false;
};

std::vector<ManageRow> buildManageRows(
    const LibraryEntry& ent,
    const SoftwareStorageInfo& info,
    const SoftwareMoveStatus& mv,
    const Config& cfg,
    bool isSuspended)
{
    std::vector<ManageRow> opts;
    const std::string dispTitle = LibraryManager::displayTitle(ent, cfg);

    if (isSuspended) {
        opts.push_back({ManageAct::Resume,   "Resume Software", "Return immediately to " + dispTitle, draw::icon::kPlay, false, false});
        opts.push_back({ManageAct::CloseApp, "Close Software",  "Terminate suspended session safely", draw::icon::kClose, true, false});
    } else {
        opts.push_back({ManageAct::Launch, "Launch Software", "Start " + dispTitle + " now", draw::icon::kGamepad, false, false});
    }

    const uint8_t st = cfg.getGameStatus(ent.key);
    opts.push_back({ManageAct::GameStatus,
                    "Completion Status Tag",
                    std::string("Current: ") + Config::gameStatusLabel(st) + "   •   Left / Right / A to cycle",
                    draw::icon::kBookmark, false, true});

    opts.push_back({ManageAct::ArtStudio,
                    "4-Part Artwork Studio",
                    "Pick Hero, Logo, Portrait Cover, Local SD art or fix Wrong Game match",
                    draw::icon::kPalette, false, false});

    opts.push_back({ManageAct::CropHero, "Customize Hero Crop / Zoom / Dim",
                    "Adjust Pan, Zoom & Background Dimness live",
                    draw::icon::kCrop, false, false});

    if (ent.titleId != 0) {
        const bool fav = cfg.isFavorite(ent.titleId);
        opts.push_back({ManageAct::Favorite,
                        fav ? "Remove from Favorites" : "Add to Favorites",
                        fav ? "Pinned in Favorites folder & filter" : "Pin to Favorites folder & filter",
                        draw::icon::kFavorite, false, false});
    }

    opts.push_back({ManageAct::MoveIcon, "Move Icon Position",
                    "Pick up and reposition this tile on Home (or hold A on any tile)",
                    draw::icon::kMove, false, false});

    if (ent.kind == EntryKind::SwitchTitle && ent.titleId != 0 && info.valid && !info.isGameCard) {
        if (mv.active && mv.titleId == ent.titleId) {
            opts.push_back({ManageAct::MoveStorage, "Moving Software...", mv.message, draw::icon::kStorage, false, false});
        } else {
            const bool toSd = !info.isOnSd;
            opts.push_back({ManageAct::MoveStorage,
                            toSd ? "Move Data to microSD Card" : "Move Data to System Memory",
                            "Transfer game data between System NAND and microSD",
                            draw::icon::kSdStorage, false, false});
        }
    }

    opts.push_back({ManageAct::RenameTitle, "Rename Title",
                    cfg.customNames.count(ent.key) ? ("Custom: " + dispTitle) : "Set custom display title",
                    draw::icon::kEdit, false, false});
    opts.push_back({ManageAct::ChangeConsole, "Change Console / Platform",
                    "Current: " + ent.platform + "   •   Auto-creates console folder & logo",
                    draw::icon::kRetro, false, false});
    opts.push_back({ManageAct::AssignFolder, "Assign to Custom Folder",
                    "Organize into your custom Chrysalis folders",
                    draw::icon::kMoveFolder, false, false});

    const bool locked = cfg.isLocked(ent.key);
    opts.push_back({ManageAct::ToggleLock,
                    locked ? "Unlock Game (Remove from Vault)" : "Lock Game in Vault (PIN)",
                    locked ? "Restore back onto Home & console folders"
                           : "Move into your PIN-protected Locked Games folder",
                    draw::icon::kLock, false, false});

    const bool hidden = cfg.isHidden(ent.key);
    opts.push_back({ManageAct::ToggleHide,
                    hidden ? "Unhide Title" : "Hide Title from Home",
                    hidden ? "Restore back onto Home shelf" : "Hide from main shelf (still in Settings/Search)",
                    draw::icon::kHide, false, false});

    opts.push_back({ManageAct::RefreshArt, "Refresh SteamGridDB Artwork",
                    "Re-download Hero, Logo & Cover using canonical title",
                    draw::icon::kRefresh, false, false});
    opts.push_back({ManageAct::ClearArt, "Clear Local Art Cache",
                    "Immediately remove cached Hero/Logo/Cover for this game",
                    draw::icon::kSparkle, false, false});

    if (ent.kind == EntryKind::SwitchTitle && ent.titleId != 0) {
        opts.push_back({ManageAct::DeleteSave, "Delete Save Data",
                        "Erase active user's save data for this title (keeps game)",
                        draw::icon::kSave, true, false});
    }
    // V1-M21: Only expose DeleteSoft on Switch titles once SoftwareStorageInfo confirms it isn't a Game Card!
    if (ent.kind != EntryKind::SwitchTitle || (info.valid && !info.isGameCard)) {
        std::string delSub = isSuspended
            ? "Close this software before deleting it"
            : (ent.kind == EntryKind::SwitchTitle
                ? ("Uninstall software from " + info.location + " (keeps save data)")
                : "Remove file from microSD card");
        opts.push_back({ManageAct::DeleteSoft, "Delete Software", std::move(delSub), draw::icon::kDelete, true, false});
    }
    return opts;
}
} // namespace

void ChrysalisApp::handleDetailsManageInput(const NavDirs& nav, const LibraryEntry* sel) {
    auto& in = app().input();
    if (!sel || sel->kind == EntryKind::Folder) return;

    // #234 P1 Fix: Strictly non-blocking SoftwareStorageInfo polling (zero sync ns/fs IPC on UI thread!)
    if (m_cachedSoftInfoKey != sel->key) {
        m_cachedSoftInfoKey = sel->key;
        if (!m_lib.pollSoftwareInfo(sel->key, m_cachedSoftInfo)) {
            m_cachedSoftInfo = {};
            m_cachedSoftInfo.location = "Checking...";
            m_lib.requestSoftwareInfoAsync(*sel);
        }
    } else if (!m_cachedSoftInfo.valid) {
        SoftwareStorageInfo ready{};
        if (m_lib.pollSoftwareInfo(sel->key, ready)) {
            m_cachedSoftInfo = std::move(ready);
        }
    }

    auto rows = buildManageRows(*sel, m_cachedSoftInfo, m_lib.moveStatus(), m_cfg, isEntrySuspended(*sel));
    const int n = static_cast<int>(rows.size());
    if (n == 0) return;
    m_gameManageCursor = std::clamp(m_gameManageCursor, 0, n - 1);

    constexpr int kMaxVis = 5;
    bool touchActivate = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        for (int vis = 0; vis < kMaxVis && (m_gameManageScroll + vis) < n; ++vis) {
            if (m_gameManageRowRects[vis].width > 0.f && m_gameManageRowRects[vis].contains(tx, ty)) {
                m_gameManageCursor = m_gameManageScroll + vis;
                touchActivate = true;
                break;
            }
        }
    }

    if (nav.up) {
        m_gameManageCursor = (m_gameManageCursor + n - 1) % n;
        m_audio.play(SoundId::Move);
        return;
    }
    if (nav.down) {
        m_gameManageCursor = (m_gameManageCursor + 1) % n;
        m_audio.play(SoundId::Move);
        return;
    }

    const ManageAct chosen = rows[m_gameManageCursor].act;

    // Inline Left / Right cycling for Completion Status Tag (V1-M21: defer filter-evicting rebuild until leaving Details!)
    if (chosen == ManageAct::GameStatus && (nav.left || nav.right)) {
        const int dir = nav.right ? 1 : -1;
        const uint8_t cur = m_cfg.getGameStatus(sel->key);
        const uint8_t nxt = static_cast<uint8_t>((static_cast<int>(cur) + dir + 6) % 6);
        m_cfg.setGameStatus(sel->key, nxt);
        m_cfg.save();
        triggerHapticTick(0.06f, 12);
        m_audio.play(SoundId::Select);
        showToast(std::string("Status: ") + Config::gameStatusLabel(nxt), 1.8f);
        if (m_categoryFilter == CategoryFilter::Playing || m_categoryFilter == CategoryFilter::Backlog) {
            m_detailsNeedsVisibleRebuild = true;
        }
        return;
    }

    if (!in.isDown(nxui::Button::A) && !touchActivate) return;

    auto snap = std::make_shared<LibraryEntry>();
    snap->kind            = sel->kind;
    snap->key             = sel->key;
    snap->title           = sel->title;
    snap->englishTitle    = sel->englishTitle;
    snap->platform        = sel->platform;
    snap->titleId         = sel->titleId;
    snap->nroPath         = sel->nroPath;
    snap->romPath         = sel->romPath;
    snap->ticoSystem      = sel->ticoSystem;
    snap->customHeroPath  = sel->customHeroPath;
    snap->customLogoPath  = sel->customLogoPath;
    snap->customCoverPath = sel->customCoverPath;
    const std::string dispTitle = LibraryManager::displayTitle(*sel, m_cfg);

    switch (chosen) {
        case ManageAct::Launch:
            launchSelectedEntry(*snap);
            break;
        case ManageAct::Resume:
            m_audio.play(SoundId::Launch);
            if (m_daemon.resumeApplication()) app().requestExit();
            else showToast("Failed to resume suspended software", 2.4f);
            break;
        case ManageAct::CloseApp:
            openConfirmModal(
                "Close Suspended Software?",
                "Any unsaved progress in " + dispTitle + " will be lost.",
                "Close Software", true,
                [this]() {
                    if (m_daemon.terminateApplication(false)) {
                        showToast("Closing software...", 2.0f);
                        app().requestExit();
                    } else {
                        showToast("Failed to close suspended software", 2.4f);
                    }
                });
            break;
        case ManageAct::GameStatus: {
            const uint8_t cur = m_cfg.getGameStatus(snap->key);
            const uint8_t nxt = static_cast<uint8_t>((static_cast<int>(cur) + 1) % 6);
            m_cfg.setGameStatus(snap->key, nxt);
            m_cfg.save();
            triggerHapticTick(0.06f, 12);
            m_audio.play(SoundId::Select);
            showToast(std::string("Status: ") + Config::gameStatusLabel(nxt), 1.8f);
            if (m_categoryFilter == CategoryFilter::Playing || m_categoryFilter == CategoryFilter::Backlog) {
                m_detailsNeedsVisibleRebuild = true;
            }
            break;
        }
        case ManageAct::ArtStudio:
            openArtStudioModal(*snap, 0);
            break;
        case ManageAct::CropHero:
            openHeroCropEditor(snap->key, dispTitle);
            break;
        case ManageAct::MoveIcon:
            m_screen = ActiveScreen::Home;
            m_dockFocused = false;
            if (!m_searchQuery.empty() || m_categoryFilter != CategoryFilter::All || m_detailsNeedsVisibleRebuild) {
                const std::string targetKey = snap->key;
                m_searchQuery.clear();
                m_categoryFilter = CategoryFilter::All;
                m_detailsNeedsVisibleRebuild = false;
                rebuildVisibleList(true, targetKey);
            }
            beginMoveSelectedIcon();
            break;
        case ManageAct::Favorite:
            m_cfg.toggleFavorite(snap->titleId);
            if (m_activeFolder == "fav" || m_categoryFilter == CategoryFilter::Favorites ||
                m_cfg.sortMode == SortMode::FavoritesFirst) {
                m_detailsNeedsVisibleRebuild = true;
            }
            showToast(m_cfg.isFavorite(snap->titleId) ? "Added to Favorites" : "Removed from Favorites", 1.8f);
            triggerHapticTick(0.06f, 12);
            m_audio.play(SoundId::Select);
            break;
        case ManageAct::MoveStorage: {
            auto mv = m_lib.moveStatus();
            if (mv.active) {
                showToast("Software transfer already in progress...", 2.0f);
                break;
            }
            const bool toSd = !m_cachedSoftInfo.isOnSd;
            openConfirmModal(
                toSd ? "Move to microSD Card?" : "Move to System Memory?",
                "Transfer " + dispTitle + " (" + LibraryManager::formatBytes(m_cachedSoftInfo.sizeBytes) + ") to " +
                    (toSd ? "microSD Card" : "System Memory") + "?\n\nDo not power off while moving.",
                "Move Now", false,
                [this, snap, toSd]() {
                    m_lib.startMoveSoftware(snap->titleId, toSd);
                    showToast("Moving " + snap->title + " in background...", 2.6f);
                });
            break;
        }
        case ManageAct::RenameTitle:
            openKeyboard("Rename Title (empty to reset)", [this, snap](const std::string& v) {
                if (v.empty()) m_cfg.customNames.erase(snap->key);
                else m_cfg.customNames[snap->key] = v;
                m_cfg.save();
                rebuildVisibleList(true);
                showToast(v.empty() ? "Reset title to default" : ("Renamed to " + v), 2.0f);
            }, true);
            m_kbdText = dispTitle;
            break;
        case ManageAct::ChangeConsole:
            openConsolePickerForEntry(snap->key, dispTitle);
            break;
        case ManageAct::AssignFolder:
            openFolderPickerForEntry(snap->key, dispTitle);
            break;
        case ManageAct::ToggleLock:
            requestToggleLockForEntry(snap->key, dispTitle);
            break;
        case ManageAct::ToggleHide:
            m_cfg.toggleHidden(snap->key);
            m_screen = ActiveScreen::Home;
            m_cachedSoftInfoKey.clear();
            rebuildVisibleList(false);
            showToast(m_cfg.isHidden(snap->key) ? ("Hidden " + dispTitle) : ("Restored " + dispTitle), 2.0f);
            m_audio.play(SoundId::Select);
            break;
        case ManageAct::RefreshArt:
            m_sgdb.forceRefresh(ArtRequest::fromEntry(*snap));
            showToast("Refreshing SteamGridDB Hero, Logo & Cover...", 2.2f);
            triggerHapticTick(0.06f, 12);
            m_audio.play(SoundId::Select);
            break;
        case ManageAct::ClearArt:
            // #234 P2 Fix: Immediately clear local cache AND re-focus current title so art refreshes right away!
            m_sgdb.clearLocalCacheForKey(snap->key);
            ++m_heroReloadGen;
            m_heroBlurCacheValid = false;
            m_lastArtKey.clear();
            m_sgdb.setFocused(ArtRequest::fromEntry(*snap));
            showToast("Cleared local art cache for " + dispTitle, 2.0f);
            triggerHapticTick(0.06f, 12);
            m_audio.play(SoundId::Select);
            break;
        case ManageAct::DeleteSave:
            openConfirmModal(
                "Delete Save Data?",
                "Permanently delete save data for:\n" + dispTitle +
                    "\n(User: " + m_sys.profileName() + ")\n\nThe game itself will stay installed, but your save cannot be recovered!",
                "Delete Save Data", true,
                [this, snap]() {
                    AccountUid uid = m_sys.activeAccountUid();
                    std::string err = LibraryManager::deleteSaveData(
                        snap->titleId, accountUidIsValid(&uid) ? &uid : nullptr);
                    if (err.empty()) {
                        m_lib.invalidateSoftwareInfo(snap->key);
                        m_cachedSoftInfo = {};
                        m_cachedSoftInfo.location = "Checking...";
                        m_cachedSoftInfoKey = snap->key;
                        m_lib.requestSoftwareInfoAsync(*snap);
                        showToast("Save data deleted for " + snap->title, 2.5f);
                    } else {
                        showToast(err, 3.0f);
                    }
                });
            break;
        case ManageAct::DeleteSoft: {
            // V1-M21: NEVER delete software while suspended or while a storage move is active!
            if (isEntrySuspended(*snap)) {
                m_audio.play(SoundId::Back);
                showToast("Close this software before deleting it!", 3.0f);
                break;
            }
            if (m_lib.moveStatus().active) {
                m_audio.play(SoundId::Back);
                showToast("Wait for active software transfer to finish first!", 3.0f);
                break;
            }
            std::string kindDesc = (snap->kind == EntryKind::SwitchTitle)
                ? "Uninstall this Nintendo Switch title (" + LibraryManager::formatBytes(m_cachedSoftInfo.sizeBytes) + ") from " + m_cachedSoftInfo.location + "? Save data will NOT be deleted."
                : (snap->kind == EntryKind::TicoRom)
                    ? "Delete this Tico ROM file from your microSD card?\n" + snap->romPath
                    : "Delete this homebrew .nro file from your microSD card?\n" + snap->nroPath;
            openConfirmModal(
                "Delete Software?",
                dispTitle + "\n\n" + kindDesc,
                "Delete Software", true,
                [this, snap]() {
                    if (isEntrySuspended(*snap)) {
                        showToast("Close this software before deleting it!", 3.0f);
                        return;
                    }
                    if (m_lib.moveStatus().active) {
                        showToast("Wait for active software transfer to finish first!", 3.0f);
                        return;
                    }
                    std::string err = m_lib.deleteSoftware(*snap);
                    if (err.empty()) {
                        m_lib.invalidateSoftwareInfo(snap->key);
                        m_cachedSoftInfoKey.clear();
                        m_screen = ActiveScreen::Home;
                        rebuildVisibleList(false);
                        showToast("Deleted " + snap->title, 2.5f);
                    } else {
                        showToast(err, 3.2f);
                    }
                });
            break;
        }
    }
}

void ChrysalisApp::renderDetailsManageTab(nxui::Renderer& ren, const nxui::Rect& area, const LibraryEntry& ent) {
    const auto& pal = m_theme.palette();

    draw::drawShadow(ren, area, pal.cardRadius, 0.22f);
    ren.drawRoundedRect(area, pal.cardBg, pal.cardRadius);
    ren.drawRoundedRectOutline(area, pal.surfacePillBorder, pal.cardRadius, 1.f);

    ren.drawText("Manage Software", {area.x + 28.f, area.y + 22.f}, &m_fonts.title, pal.accentMint);

    // Top-right version/TID pill + optional live Completion Status badge
    {
        char tagBuf[64]{};
        if (ent.titleId != 0) {
            std::snprintf(tagBuf, sizeof(tagBuf), "v%s  •  %016lX",
                          ent.version.empty() ? "1.0" : ent.version.c_str(),
                          static_cast<unsigned long>(ent.titleId));
        } else {
            std::snprintf(tagBuf, sizeof(tagBuf), "%s", ent.platform.c_str());
        }
        nxui::Vec2 tsz = m_fonts.small.measure(tagBuf);
        nxui::Rect tr{area.right() - tsz.x - 52.f, area.y + 25.f, tsz.x + 26.f, 32.f};
        ren.drawRoundedRect(tr, pal.cardSubtle, 16.f);
        ren.drawText(tagBuf, {tr.x + 13.f, tr.y + 7.f}, &m_fonts.small, pal.textSecondary);

        const uint8_t gst = m_cfg.getGameStatus(ent.key);
        if (gst >= 1 && gst <= 5 && ent.kind != EntryKind::Folder) {
            const float bw = draw::measureGameStatusStatPill(gst, m_fonts);
            draw::drawGameStatusStatPill(ren, tr.x - bw - 10.f, area.y + 25.f, 32.f, gst, m_fonts);
        }
    }

    if (ent.kind == EntryKind::Folder) {
        for (auto& r : m_gameManageRowRects) r = {};
        draw::drawEmptyStateCard(ren, m_fonts.body, m_theme,
                                 {area.x + 60.f, area.y + 110.f, area.width - 120.f, 290.f},
                                 "Folder Selected",
                                 "Open a game or app to set completion status, customize artwork, move storage, or manage data.");
        return;
    }

    // #234 P1 Fix: Non-blocking async poll (zero UI-thread freeze!)
    if (m_cachedSoftInfoKey != ent.key) {
        m_cachedSoftInfoKey = ent.key;
        if (!m_lib.pollSoftwareInfo(ent.key, m_cachedSoftInfo)) {
            m_cachedSoftInfo = {};
            m_cachedSoftInfo.location = "Checking...";
            m_lib.requestSoftwareInfoAsync(ent);
        }
    } else if (!m_cachedSoftInfo.valid) {
        SoftwareStorageInfo ready{};
        if (m_lib.pollSoftwareInfo(ent.key, ready)) {
            m_cachedSoftInfo = std::move(ready);
        }
    }

    const nxui::Rect infoStrip{area.x + 26.f, area.y + 72.f, area.width - 52.f, 58.f};
    ren.drawRoundedRect(infoStrip, pal.cardSubtle, 16.f);
    ren.drawRoundedRectOutline(infoStrip, pal.cardDivider, 16.f, 1.f);
    const float colW = infoStrip.width / 3.f;
    auto drawInfoCol = [&](int c, const char* hdr, const std::string& val, const nxui::Color& col) {
        float x = infoStrip.x + 18.f + c * colW;
        ren.drawText(hdr, {x, infoStrip.y + 10.f}, &m_fonts.micro, pal.textMuted);
        ren.drawText(draw::ellipsize(val, m_fonts.body, colW - 26.f),
                     {x, infoStrip.y + 28.f}, &m_fonts.body, col);
    };
    drawInfoCol(0, "SOFTWARE SIZE",
                m_cachedSoftInfo.valid ? LibraryManager::formatBytes(m_cachedSoftInfo.sizeBytes) : "Checking...",
                pal.textPrimary);
    drawInfoCol(1, "STORAGE LOCATION", m_cachedSoftInfo.location, pal.accentMint);
    drawInfoCol(2, "SAVE DATA",
                ent.kind == EntryKind::SwitchTitle
                    ? (!m_cachedSoftInfo.valid ? "Checking..."
                                               : (m_cachedSoftInfo.hasSaveData ? "Present on Console" : "None"))
                    : "Managed by Core",
                m_cachedSoftInfo.hasSaveData ? pal.badgeTime : pal.textSecondary);

    const bool isSus = isEntrySuspended(ent);
    auto opts = buildManageRows(ent, m_cachedSoftInfo, m_lib.moveStatus(), m_cfg, isSus);
    for (auto& r : m_gameManageRowRects) r = {};

    const int n = static_cast<int>(opts.size());
    constexpr int kMaxVis = 5;
    m_gameManageCursor = std::clamp(m_gameManageCursor, 0, std::max(0, n - 1));
    if (m_gameManageCursor < m_gameManageScroll) m_gameManageScroll = m_gameManageCursor;
    if (m_gameManageCursor >= m_gameManageScroll + kMaxVis) m_gameManageScroll = m_gameManageCursor - kMaxVis + 1;
    m_gameManageScroll = std::clamp(m_gameManageScroll, 0, std::max(0, n - kMaxVis));

    const float listTopY = infoStrip.bottom() + 14.f;
    float y = listTopY;
    constexpr float rowH = 56.f;
    const nxui::Color dangerCol(0xF25C68FFu);
    const float rowW = area.width - 52.f - (n > kMaxVis ? 14.f : 0.f);
    const uint8_t curStatus = m_cfg.getGameStatus(ent.key);

    for (int vis = 0; vis < kMaxVis; ++vis) {
        int i = m_gameManageScroll + vis;
        if (i >= n) break;
        const nxui::Rect rr{area.x + 26.f, y, rowW, rowH - 6.f};
        m_gameManageRowRects[vis] = rr;
        const bool foc = (i == m_gameManageCursor);
        const bool blockedDel = (opts[i].act == ManageAct::DeleteSoft && isSus);
        const nxui::Color hi = opts[i].danger ? dangerCol : pal.accentMint;

        if (foc) {
            ren.drawRoundedRect(rr, hi.withAlpha(0.18f), 14.f);
            ren.drawRoundedRectOutline(rr, hi, 14.f, 2.0f);
        } else {
            ren.drawRoundedRect(rr, pal.isDark ? nxui::Color(0x222630AAu) : nxui::Color(0xF7F9FCFFu), 14.f);
        }

        draw::drawGlyphCentered(ren, m_fonts.icons, opts[i].glyph, {rr.x + 26.f, rr.center().y},
                                blockedDel ? pal.textMuted
                                           : (opts[i].danger ? dangerCol : (foc ? pal.accentMint : pal.textSecondary)),
                                21.f);
        ren.drawText(opts[i].lbl, {rr.x + 52.f, rr.y + 6.f}, &m_fonts.body,
                     blockedDel ? pal.textMuted : (opts[i].danger ? dangerCol : pal.textPrimary));
        ren.drawText(draw::ellipsize(opts[i].sub, m_fonts.micro, rr.width - 210.f),
                     {rr.x + 52.f, rr.y + 28.f}, &m_fonts.micro, pal.textMuted);

        if (opts[i].act == ManageAct::GameStatus) {
            if (curStatus >= 1 && curStatus <= 5) {
                const float bw = draw::measureGameStatusStatPill(curStatus, m_fonts);
                draw::drawGameStatusStatPill(ren, rr.right() - bw - 16.f, rr.center().y - 14.f, 28.f, curStatus, m_fonts);
            } else {
                const std::string noneLbl = foc ? "<  None  >" : "None";
                nxui::Vec2 nsz = m_fonts.small.measure(noneLbl);
                ren.drawText(noneLbl, {rr.right() - nsz.x - 18.f, rr.center().y - nsz.y * 0.5f},
                             &m_fonts.small, foc ? pal.accentMint : pal.textMuted);
            }
        } else if (opts[i].act == ManageAct::ChangeConsole) {
            const std::string pLbl = draw::ellipsize(ent.platform, m_fonts.micro, 148.f);
            const nxui::Vec2 psz = m_fonts.micro.measure(pLbl);
            const nxui::Rect pill{rr.right() - psz.x - 32.f, rr.center().y - 12.f, psz.x + 20.f, 24.f};
            ren.drawRoundedRect(pill, foc ? pal.accentMint.withAlpha(0.24f) : pal.cardSubtle, 12.f);
            ren.drawRoundedRectOutline(pill, foc ? pal.accentMint : pal.cardDivider, 12.f, 1.1f);
            ren.drawText(pLbl, {pill.x + 10.f, pill.center().y - psz.y * 0.5f - 0.5f},
                         &m_fonts.micro, foc ? pal.accentMint : pal.textSecondary);
        }
        y += rowH;
    }

    if (n > kMaxVis) {
        const float scrollFrac = static_cast<float>(m_gameManageScroll) /
                                 static_cast<float>(std::max(1, n - kMaxVis));
        const float visFrac = static_cast<float>(kMaxVis) / static_cast<float>(n);
        draw::drawScrollbar(ren, m_theme,
                            {area.right() - 28.f, listTopY, 6.f, kMaxVis * rowH - 6.f},
                            scrollFrac, visFrac);

        std::string sc = std::to_string(m_gameManageCursor + 1) + " / " + std::to_string(n);
        nxui::Vec2 scsz = m_fonts.micro.measure(sc);
        ren.drawText(sc, {area.right() - scsz.x - 28.f, area.bottom() - 24.f}, &m_fonts.micro, pal.textMuted);
    }

    ren.drawText("Up / Down: Scroll   •   Left / Right: Status   •   A / Tap: Select   •   L / R: Tab   •   B: Back",
                 {area.x + 28.f, area.bottom() - 24.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// REUSABLE 2-STEP SAFETY CONFIRMATION MODAL
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::openConfirmModal(const std::string& title, const std::string& body,
                                 const std::string& yesLabel, bool destructive,
                                 std::function<void()> onConfirm) {
    m_confirmOpen = true;
    m_confirmTitle = title;
    m_confirmBody = body;
    m_confirmBtnLabel = yesLabel;
    m_confirmDestructive = destructive;
    m_confirmFocusYes = false;
    m_confirmAction = std::move(onConfirm);
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::handleConfirmInput(const NavDirs& nav, float dt) {
    (void)dt;
    auto& in = app().input();

    if (in.isDown(nxui::Button::B)) {
        m_confirmOpen = false;
        m_confirmAction = nullptr;
        m_audio.play(SoundId::Back);
        return;
    }

    if (nav.left || nav.right) {
        m_confirmFocusYes = !m_confirmFocusYes;
        m_audio.play(SoundId::Move);
        return;
    }

    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (m_confirmCancelRect.contains(tx, ty)) {
            m_confirmOpen = false;
            m_confirmAction = nullptr;
            m_audio.play(SoundId::Back);
            return;
        }
        if (m_confirmYesRect.contains(tx, ty)) {
            auto fn = std::move(m_confirmAction);
            m_confirmOpen = false;
            m_confirmAction = nullptr;
            triggerHapticTick();
            m_audio.play(SoundId::Select);
            if (fn) fn();
            return;
        }
    }

    if (in.isDown(nxui::Button::A)) {
        if (m_confirmFocusYes) {
            auto fn = std::move(m_confirmAction);
            m_confirmOpen = false;
            m_confirmAction = nullptr;
            triggerHapticTick();
            m_audio.play(SoundId::Select);
            if (fn) fn();
        } else {
            m_confirmOpen = false;
            m_confirmAction = nullptr;
            m_audio.play(SoundId::Back);
        }
    }
}

void ChrysalisApp::renderConfirmModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const nxui::Color dangerCol(0xF25C68FFu);
    const nxui::Color accent = m_confirmDestructive ? dangerCol : pal.accentMint;

    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.72f));

    const nxui::Rect card{340.f, 186.f, 600.f, 348.f};
    draw::drawShadow(ren, card, 26.f, 0.40f);
    ren.drawRoundedRect(card, pal.cardBg, 26.f);
    ren.drawRoundedRectOutline(card, accent, 26.f, 2.2f);

    draw::drawGlyphCentered(ren, m_fonts.icons,
                            m_confirmDestructive ? draw::icon::kWarning : draw::icon::kInfo,
                            {card.center().x, card.y + 46.f}, accent, 38.f);

    nxui::Vec2 tsz = m_fonts.heading.measure(m_confirmTitle);
    ren.drawText(m_confirmTitle, {card.center().x - tsz.x * 0.5f, card.y + 78.f},
                 &m_fonts.heading, pal.textPrimary);

    auto lines = draw::wrapLines(m_confirmBody, m_fonts.body, card.width - 72.f, 5);
    float ly = card.y + 122.f;
    for (const auto& ln : lines) {
        nxui::Vec2 lsz = m_fonts.body.measure(ln);
        ren.drawText(ln, {card.center().x - lsz.x * 0.5f, ly}, &m_fonts.body, pal.textSecondary);
        ly += 24.f;
    }

    const float btnW = 248.f;
    const float btnY = card.bottom() - 78.f;
    m_confirmCancelRect = {card.x + 36.f, btnY, btnW, 48.f};
    m_confirmYesRect    = {card.right() - 36.f - btnW, btnY, btnW, 48.f};

    ren.drawRoundedRect(m_confirmCancelRect,
                        !m_confirmFocusYes ? pal.accentMint.withAlpha(0.22f) : pal.cardSubtle, 24.f);
    ren.drawRoundedRectOutline(m_confirmCancelRect,
                               !m_confirmFocusYes ? pal.accentMint : pal.cardDivider,
                               24.f, !m_confirmFocusYes ? 2.2f : 1.0f);
    nxui::Vec2 csz = m_fonts.body.measure("Cancel");
    ren.drawText("Cancel", {m_confirmCancelRect.center().x - csz.x * 0.5f,
                            m_confirmCancelRect.center().y - csz.y * 0.5f - 0.5f},
                 &m_fonts.body, pal.textPrimary);

    ren.drawRoundedRect(m_confirmYesRect,
                        m_confirmFocusYes ? accent : accent.withAlpha(0.18f), 24.f);
    ren.drawRoundedRectOutline(m_confirmYesRect, accent, 24.f, m_confirmFocusYes ? 2.2f : 1.2f);
    nxui::Vec2 ysz = m_fonts.body.measure(m_confirmBtnLabel);
    ren.drawText(m_confirmBtnLabel, {m_confirmYesRect.center().x - ysz.x * 0.5f,
                                     m_confirmYesRect.center().y - ysz.y * 0.5f - 0.5f},
                 &m_fonts.body, m_confirmFocusYes ? nxui::Color::white() : accent);
}

} // namespace chrysalis

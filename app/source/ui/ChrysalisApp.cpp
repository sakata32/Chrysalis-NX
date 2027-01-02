#include "ui/ChrysalisApp.hpp"
#include "core/AssetPath.hpp"
#include "core/ClockWrap.hpp"
#include "core/DisplayFit.hpp"
#include <nxui/Application.hpp>
#include <nxui/core/SharedFonts.hpp>
#include <switchu/sd_commit.hpp>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_set>

namespace chrysalis {

extern size_t chrysalisHeapSizeBytes() __attribute__((weak));

namespace {
constexpr float kScreenW = 1280.f;
constexpr float kScreenH = 720.f;

float expSmooth(float cur, float target, float speed, float dt) {
    return cur + (target - cur) * (1.f - std::exp(-speed * dt));
}

std::string fmtSecMmSs(float sec) {
    int s = std::max(0, static_cast<int>(sec));
    char buf[24]{};
    std::snprintf(buf, sizeof(buf), "%d:%02d", s / 60, s % 60);
    return buf;
}

std::string toLowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

int activeGridCols(const Config& cfg) {
    return std::clamp(cfg.gridColumns, 4, 7);
}

// Switch titles use TrophyNX unless the user reassigned them to a retro console or Homebrew.
bool entryUsesTrophyNx(const LibraryEntry& e) {
    return e.kind == EntryKind::SwitchTitle &&
           e.ticoSystem.empty() &&
           !(e.hasConsoleOverride && e.platform == "Homebrew");
}

struct GridLayoutMetrics {
    int   cols = 5;
    float tileSz = 166.f;
    float gapX = 26.f;
    float gapY = 22.f;
    float startX = 0.f;
    float stepY = 188.f;
};

GridLayoutMetrics computeGridMetrics(int cols) {
    GridLayoutMetrics m{};
    m.cols = std::clamp(cols, 4, 7);
    switch (m.cols) {
        case 4: m.tileSz = 200.f; m.gapX = 32.f; m.gapY = 24.f; break;
        case 5: m.tileSz = 164.f; m.gapX = 26.f; m.gapY = 22.f; break;
        case 6: m.tileSz = 138.f; m.gapX = 22.f; m.gapY = 20.f; break;
        case 7:
        default: m.tileSz = 118.f; m.gapX = 18.f; m.gapY = 18.f; break;
    }
    const float totalW = static_cast<float>(m.cols) * m.tileSz + static_cast<float>(m.cols - 1) * m.gapX;
    m.startX = (kScreenW - totalW) * 0.5f;
    m.stepY  = m.tileSz + m.gapY;
    return m;
}

// Reuses the exact existing libnx HID vibration path (ZERO new Switch IPC sessions!)
void sendTactileVibPulse(float amp) {
#ifdef __SWITCH__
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
        else return;
    } else {
        return;
    }

    const s32 count = (style == HidNpadStyleTag_NpadHandheld || style == HidNpadStyleTag_NpadJoyDual) ? 2 : 1;
    if (R_FAILED(hidInitializeVibrationDevices(handles, count, npadId, style))) return;

    HidVibrationValue vals[2]{};
    const bool active = (amp > 0.001f);
    for (int i = 0; i < count; ++i) {
        vals[i].amp_low   = active ? (amp * 0.45f) : 0.f;
        vals[i].freq_low  = 160.f;
        vals[i].amp_high  = active ? amp : 0.f;
        vals[i].freq_high = 320.f;
    }
    hidSendVibrationValues(handles, vals, count);
#else
    (void)amp;
#endif
}

bool copyFileAtomicSimple(const std::string& src, const std::string& dst) {
    std::error_code ec;
    const std::filesystem::path dstPath(dst);
    if (dstPath.has_parent_path()) {
        std::filesystem::create_directories(dstPath.parent_path(), ec);
    }
    const std::string tmp = dst + ".tmp";
    std::ifstream in(src, std::ios::binary);
    if (!in.is_open()) return false;
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return false;
    out << in.rdbuf();
    out.flush();
    if (!out.good()) {
        out.close();
        std::filesystem::remove(tmp, ec);
        return false;
    }
    out.close();
    std::filesystem::remove(dst, ec);
    std::filesystem::rename(tmp, dst, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

} // namespace

bool ChrysalisApp::onCreate() {
    auto& gpu = app().gpu();
    auto& ren = app().renderer();

    nxui::GpuDevice::setLogSink([](const char* msg) {
        if (msg) SteamGridDbClient::logDiag("[gpu] %s", msg);
    });
#ifdef CHRYSALIS_DEBUG_PERF_LOG
    app().setFrameStatsSink([](const nxui::FrameStats& st) {
        // Debug-only perf log (disabled in release builds to avoid 10s SD write wear!)
        static int s_perfLines = 0;
        static bool s_started = false;
        static std::string s_buf;
        if (s_perfLines >= 160) return;
        char line[160]{};
        if (st.slowFrame) {
            std::snprintf(line, sizeof(line), "[HITCH] dt=%.1fms upd=%.1fms ren=%.1fms\n",
                          st.maxMs, st.maxUpdateMs, st.maxRenderMs);
            s_buf += line;
            ++s_perfLines;
            return;
        }
        const float fps = st.avgMs > 0.1f ? (1000.f / st.avgMs) : 0.f;
        std::snprintf(line, sizeof(line),
                      "[10s] fps=%.1f avg=%.1fms max=%.1fms maxUpd=%.1fms maxRen=%.1fms missed=%u idle=%u/%u\n",
                      fps, st.avgMs, st.maxMs, st.maxUpdateMs, st.maxRenderMs,
                      st.missed, st.idleFrames, st.frames);
        s_buf += line;
        ++s_perfLines;
        const char* mode = s_started ? "a" : "w";
        if (std::FILE* f = std::fopen("sdmc:/switch/ChrysalisNX/perf.log", mode)) {
            std::fwrite(s_buf.data(), 1, s_buf.size(), f);
            std::fclose(f);
            s_started = true;
            s_buf.clear();
        }
    });
#endif

    // Safe Mode detection (created manually or by 3-strike boot recovery)
    {
        std::error_code ec;
        m_safeModeRecovery = std::filesystem::exists("sdmc:/config/ChrysalisNX/recovery.flag", ec);
    }

    m_daemon.initialize();
    if (m_daemon.timeSeed().posix_utc > 0) {
        chrysalis::clock::seedTime(m_daemon.timeSeed().posix_utc, m_daemon.timeSeed().tz_offset_sec);
    }

    m_cfg.load();
    m_configLoaded = true;
    // Auto-import SteamGridDB API key once from SwitchU/CardsNX/HeliumNX if user has none configured yet
    if (m_cfg.sgdbApiKey.empty()) {
        std::string importedKey = SteamGridDbClient::autoImportApiKey();
        if (!importedKey.empty()) {
            m_cfg.sgdbApiKey = std::move(importedKey);
            m_cfg.save();
        }
    }

    m_theme.scanPacks();
    m_theme.apply(m_cfg.visualMode, m_cfg.activeThemePack, gpu, ren);
    m_theme.applyAccentColor(ChrysalisTheme::accentColorForPreset(
        (m_cfg.accentPreset == 5 && !m_cfg.adaptiveAccentGlow) ? 0 : m_cfg.accentPreset));

    nxui::shared_fonts::ensureLoaded();
    // Preload bundled DejaVuSans.ttf once as an extended-Latin/Vietnamese fallback for Poppins
    // (covers U+1E00..U+1EFF precomposed Vietnamese & U+0300..U+036F combining marks cleanly).
    m_dejavuFallbackData.clear();
    {
        const std::string djPath = assetPath("fonts/DejaVuSans.ttf");
        if (std::FILE* fp = std::fopen(djPath.c_str(), "rb")) {
            if (std::fseek(fp, 0, SEEK_END) == 0) {
                const long sz = std::ftell(fp);
                if (sz > 0 && sz <= 4L * 1024L * 1024L) {
                    std::rewind(fp);
                    m_dejavuFallbackData.resize(static_cast<size_t>(sz));
                    if (std::fread(m_dejavuFallbackData.data(), 1, m_dejavuFallbackData.size(), fp) != m_dejavuFallbackData.size()) {
                        m_dejavuFallbackData.clear();
                    }
                }
            }
            std::fclose(fp);
        }
    }
    auto loadFont = [&](nxui::Font& f, const char* relPath, int pt, bool attachFallbacks) {
        const std::string primary = assetPath(relPath);
        const bool loadedPrimary = f.load(gpu, ren, primary, pt);
        if (!loadedPrimary)
            f.load(gpu, ren, assetPath("fonts/DejaVuSans.ttf"), pt);
        if (attachFallbacks) {
            if (loadedPrimary && !m_dejavuFallbackData.empty()) {
                f.addFallbackFromMemory(m_dejavuFallbackData.data(), m_dejavuFallbackData.size());
            }
            nxui::shared_fonts::attachFallbacks(f);
        }
    };

    loadFont(m_fonts.title,    "fonts/Poppins-Bold.ttf",          30, true);
    loadFont(m_fonts.heading,  "fonts/Poppins-SemiBold.ttf",      21, true);
    loadFont(m_fonts.body,     "fonts/Poppins-Medium.ttf",        16, true);
    loadFont(m_fonts.small,    "fonts/Poppins-SemiBold.ttf",      13, true);
    loadFont(m_fonts.micro,    "fonts/Poppins-Bold.ttf",          11, true);
    loadFont(m_fonts.icons,    "fonts/MaterialIcons-Regular.ttf", 26, false);
    // Load Nintendo Switch button glyphs directly from Horizon's shared system font (zero bundled Nintendo TTF!)
    {
        PlFontData extFont{};
        if (R_SUCCEEDED(plGetSharedFontByType(&extFont, PlSharedFontType_NintendoExt)) &&
            extFont.address && extFont.size > 0 &&
            m_fonts.swGlyphs.loadFromMemory(gpu, ren, extFont.address, extFont.size, 22)) {
            m_fonts.swGlyphsNative = true;
        }
        if (!m_fonts.swGlyphs.valid()) {
            m_fonts.swGlyphsNative = false;
            loadFont(m_fonts.swGlyphs, "fonts/DejaVuSans.ttf", 22, false);
        }
        draw::setNativeSwitchGlyphFont(m_fonts.swGlyphsNative ? &m_fonts.swGlyphs : nullptr);
    }
    // Sync native 1080p Docked presentation + crisp 1.5x font scale before Frame 0 (0% handheld impact!)
    syncDockedPresentation();

    // Load compact 2x Retina UI/Dock icon atlas & active platform logo atlas (~1.4 MiB total VRAM)
    if (m_uiIconAtlas.loadFromFile(gpu, ren, assetPath("icons/ui_icons_atlas.png"), /*maxSide=*/0)) {
        draw::setUiIconAtlas(&m_uiIconAtlas);
    }
    reloadPlatformBadgeAtlas();

    // CardsNX pattern: defer SDL2 audout opening until after first frames & unlock
    // Wire SFX Pack, Cozy Ambient BGM, and decoupled Media Volume up front!
    applyAudioSettings();
    if (auto* pack = m_theme.activePack()) {
        m_audio.reloadThemeAudio(pack->sfxDir, pack->bgmPath);
    } else {
        m_audio.reloadThemeAudio("", "");
    }

    m_sys.initialize(gpu, ren, m_cfg.defaultUserUidHex);
    if (m_cfg.autoDayNightTheme) {
        updateAutoDayNightTheme();
    }

    m_lib.startScan(m_cfg);
    m_sgdb.setZeroKeyFallback(m_cfg.zeroKeyArtFallback);
    m_sgdb.initialize(m_cfg.sgdbApiKey, m_safeModeRecovery ? false : m_cfg.autoFetchSgdb);
    m_sgdb.setHighQuality(m_cfg.heroHighQuality);
    m_sgdb.setCoverPreloadEnabled(m_cfg.layoutMode == HomeLayoutMode::CinemaCovers);
    m_ra.initialize(m_cfg.raUsername, m_cfg.raApiKey);
    m_lastTrophyAccountHex = m_sys.activeAccountUidHex();
    m_trophy.initialize(m_sys.activeAccountUid());
    m_social.initialize(m_cfg);
    m_updater.initialize(!m_safeModeRecovery && m_cfg.autoCheckUpdates);
    m_hbUpdater.initialize();
    m_musicService = std::clamp(m_cfg.musicService, 0, 1);
    if (!m_safeModeRecovery) {
        m_spotify.initialize();
    }
    if (!m_safeModeRecovery && m_discord.hasSavedAccount()) {
        m_discord.activate();
    }
    m_albumScanStarted = false;

    if (m_daemon.lockWakeRequested() && m_cfg.lockScreenEnabled) {
        m_lockScreenOpen = true;
    }
    m_daemon.setLockScreenConfig(m_cfg.lockScreenEnabled);

    // V1-M14: Defer custom lock wallpaper decode/GPU upload unless Lock Screen is actually open now!
    if (m_lockScreenOpen && !m_cfg.customLockWallpaper.empty()) {
        loadLockWallpaper();
    }

    if (m_safeModeRecovery) {
        showToast("Safe Mode active (recovery.flag) — Auto-Discord & BGM paused", 5.0f);
    }

    m_bootChimePending = true;
    triggerGreetingBanner();

    if (DaemonBridge::isQLaunchBuild() && m_daemon.hasSuspendedApp() && m_cfg.returnAnimStyle != 2) {
        if (m_lockScreenOpen) {
            m_returnCapPendingOnUnlock = true;
        } else {
            beginReturnFromGameCapture();
        }
    }

    m_dockLayout = draw::computeDockLayout(kScreenW, kScreenH);
    rebuildVisibleList(false);

    // Launch serene Setup Wizard once on fresh installs and pre-2.3.0 upgrades (never during Safe Mode or suspended app)
    if (!m_cfg.setupCompleted && !m_safeModeRecovery && !m_daemon.hasSuspendedApp()) {
        m_lockScreenOpen = false;
        openSetupWizard(false);
    }
    return true;
}

void ChrysalisApp::onDestroy() {
#ifdef CHRYSALIS_DEBUG_PERF_LOG
    const auto tTotal0 = std::chrono::steady_clock::now();
    auto measure = [](auto&& fn) -> long long {
        const auto a = std::chrono::steady_clock::now();
        fn();
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - a)
            .count();
    };
#else
    auto measure = [](auto&& fn) -> long long {
        fn();
        return 0;
    };
#endif

    // Signal EVERY background worker across all services in parallel BEFORE
    // waiting on any join so scans, PDM, art, music, MTP, and network tasks
    // wind down simultaneously instead of sequentially.
    m_lockWallGen.fetch_add(1);
    m_utilStop.store(true);
    m_theme.requestStop();
    m_mtp.requestStop();
    m_companion.requestStop();
    m_hbUpdater.requestStop();
    m_discord.beginShutdown();
    m_ytMusic.requestStop();
    m_spotify.requestStop();
    m_sgdb.requestStop();
    m_ra.requestStop();
    m_trophy.requestStop();
    m_social.requestStop();
    m_updater.requestStop();
    m_album.requestStop();
    m_lib.requestStop();
    m_sys.requestStop();
    m_audio.requestStop();

    if (DaemonBridge::isQLaunchBuild()) {
        if (m_sysSet.btGamepadPairing) {
            m_daemon.setBluetoothGamepadPairing(false);
            m_sysSet.btGamepadPairing = false;
        }
        if (m_sysSet.btAudioDiscovering) {
            m_daemon.setBluetoothAudioDiscovering(false);
            m_sysSet.btAudioDiscovering = false;
        }
        m_daemon.notifyMenuClosing();
    }

    const long long msVid = measure([&] {
        closeSnapshotsVideo();
        clearReturnCaptureTex();
        if (m_hapticTimer > 0.f || m_ctrlRumbleTimer > 0.f) {
            m_hapticTimer = 0.f;
            m_ctrlRumbleTimer = 0.f;
            sendTactileVibPulse(0.f);
        }
    });
    const long long msWall = measure([&] {
        if (m_lockWallThread.joinable()) m_lockWallThread.join();
        m_lockWallpaperTex.reset();
        draw::setPlatformBadgeAtlases(nullptr, nullptr, nullptr, 3, -1);
        draw::setUiIconAtlas(nullptr);
        draw::setNativeSwitchGlyphFont(nullptr);
        for (auto& t : m_badgeAtlases) t = nxui::Texture{};
        m_uiIconAtlas = nxui::Texture{};
        m_theme.shutdown();
    });
    const long long msUtil = measure([&] {
        if (m_utilThread.joinable()) m_utilThread.join();
        if (m_cacheScanThread.joinable()) m_cacheScanThread.join();
    });

    const long long msComp = measure([&] { m_companion.shutdown(); });
    const long long msHb   = measure([&] { m_hbUpdater.shutdown(); });
    const long long msMtp  = measure([&] {
        const bool wasMtpActive = m_mtp.isActive();
        m_mtp.stop();
        if (wasMtpActive) {
            syncExternalConfigAfterMtp(false);
        }
    });
    const long long msYt   = measure([&] { m_ytMusic.shutdown(); });
    const long long msAud  = measure([&] { m_audio.shutdown(); });
    const long long msSpot = measure([&] {
        m_spotify.shutdown();
        m_spotifyCoverTex = nxui::Texture{};
    });
    const long long msCfg  = measure([&] {
        if (m_configLoaded) {
            m_cfg.saveSync();
        }
        Config::shutdownWriter();
    });
    const long long msSgdb = measure([&] { m_sgdb.shutdown(); });
    const long long msRa   = measure([&] {
        m_ra.shutdown();
        m_trophy.shutdown();
    });
    const long long msSoc  = measure([&] { m_social.shutdown(); });
    const long long msUpd  = measure([&] { m_updater.shutdown(); });
    const long long msDisc = measure([&] {
        m_discord.shutdown();
        // C5 fix: tell main() whether any Discord network thread is still lingering
        chrysalis::display::setLingeringNetworkThreads(m_discord.lingering());
    });
    const long long msAlb  = measure([&] { m_album.shutdown(); });
    const long long msLib  = measure([&] { m_lib.shutdown(); });
    const long long msSys  = measure([&] { m_sys.shutdown(); });

#ifdef CHRYSALIS_DEBUG_PERF_LOG
    const long long msTotal = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - tTotal0)
                                  .count();
    {
        constexpr const char* kExitLogPath = "sdmc:/switch/ChrysalisNX/exit_timing.log";
        std::error_code ec;
        const bool truncate = (std::filesystem::file_size(kExitLogPath, ec) > 65536u && !ec);
        if (std::FILE* lf = std::fopen(kExitLogPath, truncate ? "w" : "a")) {
            std::fprintf(lf,
                         "[exit] total=%lldms susp=%d vid=%lld wall=%lld util=%lld comp=%lld hb=%lld "
                         "mtp=%lld yt=%lld spot=%lld cfg=%lld sgdb=%lld ra=%lld soc=%lld upd=%lld "
                         "disc=%lld alb=%lld lib=%lld sys=%lld aud=%lld linger=%d\n",
                         msTotal, m_daemon.hasSuspendedApp() ? 1 : 0,
                         msVid, msWall, msUtil, msComp, msHb, msMtp, msYt, msSpot,
                         msCfg, msSgdb, msRa, msSoc, msUpd, msDisc, msAlb, msLib, msSys, msAud,
                         chrysalis::display::hasLingeringNetworkThreads() ? 1 : 0);
            std::fclose(lf);
        }
    }
#else
    (void)msVid; (void)msWall; (void)msUtil; (void)msComp; (void)msHb; (void)msMtp;
    (void)msYt; (void)msAud; (void)msSpot; (void)msCfg; (void)msSgdb; (void)msRa;
    (void)msSoc; (void)msUpd; (void)msDisc; (void)msAlb; (void)msLib; (void)msSys;
#endif
}

const LibraryEntry* ChrysalisApp::selectedEntry() const {
    if (m_visible.empty()) return nullptr;
    int idx = std::clamp(m_selectedIndex, 0, static_cast<int>(m_visible.size()) - 1);
    return m_visible[idx];
}

void ChrysalisApp::reloadPlatformBadgeAtlas() {
    static constexpr const char* kAtlasFiles[3] = {
        "icons/platform_badges_emblem.png",
        "icons/platform_badges_color.png",
        "icons/platform_badges_white.png",
    };

    const int tileStyle   = std::clamp(m_cfg.platformBadgeStyle, 0, 3);
    const int folderCover = std::clamp(m_cfg.folderCoverStyle, 0, 3);
    const int folderAtlas = (folderCover >= 1 && folderCover <= 3) ? (folderCover - 1) : -1;

    // Determine which of the 3 atlases are actively needed right now:
    // - Style 0 (Compact default): Emblem for tile badges + Full-Color HD for retro headers + White HD for Switch header!
    // - Style 1 (Full-Color HD): Color HD atlas
    // - Style 2 (Minimal White HD): White HD atlas
    // - Standalone Folder Cover Icon (1..3): adds its chosen atlas if different
    bool need[3] = {false, false, false};
    if (tileStyle == 0) {
        need[0] = true;
        need[1] = true;
        need[2] = true;
    } else if (tileStyle == 1) {
        need[1] = true;
    } else if (tileStyle == 2) {
        need[2] = true;
    }
    if (folderAtlas >= 0 && folderAtlas <= 2) {
        need[folderAtlas] = true;
    }

    draw::setPlatformBadgeAtlases(nullptr, nullptr, nullptr, tileStyle, folderAtlas);

    // Pass 1: Unload unneeded atlases FIRST and immediately reclaim their GPU memory
    // so switching between two ~4.4 MiB HD atlases (e.g. White -> Full-Color) never hits m_imageBudget!
    bool unloadedAny = false;
    bool needAnyLoad = false;
    for (int i = 0; i < 3; ++i) {
        if (!need[i] && m_badgeAtlases[i].valid()) {
            m_badgeAtlases[i] = nxui::Texture{};
            unloadedAny = true;
        } else if (need[i] && !m_badgeAtlases[i].valid()) {
            needAnyLoad = true;
        }
    }
    if (unloadedAny && needAnyLoad) {
#ifdef NXUI_BACKEND_DEKO3D
        app().gpu().waitForTextureUploads();
        app().gpu().waitIdle();
        app().gpu().pumpRetiredImageMemory(true);
        app().renderer().reclaimReleasedTextureSlotsAfterIdle();
#endif
    }

    // Pass 2: Load needed atlases; if VRAM is tight mid-session (e.g. 1080p fonts + icons),
    // trim font caches & reclaim retired GPU memory once and retry so logos never silently fall back to text.
    bool trimmedForRetry = false;
    for (int i = 0; i < 3; ++i) {
        if (!need[i] || m_badgeAtlases[i].valid()) continue;
        const std::string path = assetPath(kAtlasFiles[i]);
        nxui::Texture nextTex;
        bool ok = nextTex.loadFromFile(app().gpu(), app().renderer(), path, /*maxSide=*/0);
        if (!ok && !trimmedForRetry) {
            trimmedForRetry = true;
            auto trimFont = [](nxui::Font& f) { f.trimCache(48, 1024u * 1024u); };
            trimFont(m_fonts.title);
            trimFont(m_fonts.heading);
            trimFont(m_fonts.body);
            trimFont(m_fonts.small);
            trimFont(m_fonts.micro);
            trimFont(m_fonts.icons);
            trimFont(m_fonts.swGlyphs);
#ifdef NXUI_BACKEND_DEKO3D
            app().gpu().waitForTextureUploads();
            app().gpu().waitIdle();
            app().gpu().pumpRetiredImageMemory(true);
            app().renderer().reclaimReleasedTextureSlotsAfterIdle();
#endif
            ok = nextTex.loadFromFile(app().gpu(), app().renderer(), path, /*maxSide=*/0);
        }
        if (ok) {
            m_badgeAtlases[i] = std::move(nextTex);
        } else {
            SteamGridDbClient::logDiag("[badges] FAILED to load atlas %s", path.c_str());
        }
    }

    draw::setPlatformBadgeAtlases(&m_badgeAtlases[0], &m_badgeAtlases[1], &m_badgeAtlases[2],
                                  tileStyle, folderAtlas);
    draw::setDockIconStyle(m_cfg.dockIconStyle);
}

void ChrysalisApp::openFolderEntry(const LibraryEntry& folder) {
    const std::string folderId = folder.folderId;
    if (folderId == "locked" && m_cfg.hasVaultPin()) {
        openDiscordPinModal(DiscordPinMode::VaultUnlock);
        return;
    }
    m_activeFolder = folderId;
    // Mark current folder tile as already hovered so returning via B doesn't re-fire hover immediately
    m_consoleHoverKey = folder.key;
    m_consoleHoverSlug.clear();
    m_consoleHoverTimer = 0.f;
    m_consoleHoverFired = true;

    rebuildVisibleList(false);
    m_targetScrollX = 0.f;
    m_targetGridScrollY = 0.f;
    m_deckTargetScrollX = 0.f;

    bool playedConsole = false;
    if (m_cfg.consoleFolderSounds && !m_safeModeRecovery) {
        const std::string slug = m_audio.resolveConsoleSlugForFolder(folderId);
        if (!slug.empty()) {
            playedConsole = m_audio.playConsoleSound(slug, /*isEnter=*/true);
            m_audio.setConsoleFolderBgm(slug);
            m_consoleBgmActiveSlug = slug;
        }
    }
    if (!playedConsole) {
        m_audio.play(SoundId::Folder);
    }
    triggerHapticTick(0.08f, 14);
}

void ChrysalisApp::openVaultFolderUnlocked() {
    m_settingsOpen = false;
    m_screen = ActiveScreen::Home;
    m_dockFocused = false;
    m_searchQuery.clear();
    m_activeFolder = "locked";
    m_consoleHoverKey = "fld:locked";
    m_consoleHoverSlug.clear();
    m_consoleHoverTimer = 0.f;
    m_consoleHoverFired = true;
    rebuildVisibleList(false);
    m_targetScrollX = 0.f;
    m_targetGridScrollY = 0.f;
    m_deckTargetScrollX = 0.f;
    m_audio.play(SoundId::Folder);
    triggerHapticTick(0.08f, 14);
    app().requestRedraw();
}

void ChrysalisApp::requestToggleLockForEntry(const std::string& key, const std::string& dispTitle) {
    if (key.empty()) return;
    if (m_cfg.isLocked(key)) {
        m_cfg.setLocked(key, false);
        if (m_screen == ActiveScreen::GameDetails) {
            m_screen = ActiveScreen::Home;
            m_cachedSoftInfoKey.clear();
        }
        invalidateSettingsRowsCache();
        rebuildVisibleList(false);
        m_audio.play(SoundId::ToggleOff);
        triggerHapticTick(0.07f, 14);
        showToast("Unlocked " + dispTitle, 2.2f);
        return;
    }
    if (!m_cfg.hasVaultPin()) {
        m_pinPendingLockKey = key;
        m_pinPendingLockTitle = dispTitle;
        openDiscordPinModal(DiscordPinMode::VaultSetNew);
        return;
    }
    m_cfg.setLocked(key, true);
    if (m_screen == ActiveScreen::GameDetails) {
        m_screen = ActiveScreen::Home;
        m_cachedSoftInfoKey.clear();
    }
    invalidateSettingsRowsCache();
    rebuildVisibleList(false);
    m_audio.play(SoundId::ToggleOn);
    triggerHapticTick(0.08f, 16);
    showToast("Locked " + dispTitle + " in Vault", 2.2f);
}

void ChrysalisApp::relockVaultIfOpen() {
    if (m_activeFolder != "locked") return;
    m_activeFolder.clear();
    if (m_screen == ActiveScreen::GameDetails) {
        m_screen = ActiveScreen::Home;
        m_cachedSoftInfoKey.clear();
    }
    rebuildVisibleList(false);
}

void ChrysalisApp::updateConsoleFolderAudio(float dt) {
    // 1. Keep per-folder custom BGM 100% synchronized with m_activeFolder on EVERY exit path!
    std::string desiredBgmSlug;
    if (m_cfg.consoleFolderSounds && !m_safeModeRecovery && !m_activeFolder.empty()) {
        desiredBgmSlug = m_audio.resolveConsoleSlugForFolder(m_activeFolder);
    }
    if (desiredBgmSlug != m_consoleBgmActiveSlug) {
        const bool exitedFolder = (!m_consoleBgmActiveSlug.empty() && desiredBgmSlug.empty());
        m_consoleBgmActiveSlug = desiredBgmSlug;
        m_audio.setConsoleFolderBgm(desiredBgmSlug);
        if (exitedFolder) {
            m_audio.stopConsoleSfx();
            if (const LibraryEntry* sel = selectedEntry()) {
                m_consoleHoverKey = sel->key;
                m_consoleHoverFired = true;
            }
            m_consoleHoverTimer = 0.f;
            m_consoleHoverSlug.clear();
        }
    }

    // 2. Debounced Outside (Hover) signature sound when highlighting a main-console folder tile on HOME root
    const bool eligible =
        m_cfg.consoleFolderSounds && !m_safeModeRecovery && m_audio.isReady() &&
        !m_sleeping && !m_lockScreenOpen && !m_bootChimePending &&
        m_screen == ActiveScreen::Home && m_activeFolder.empty() && m_searchQuery.empty() &&
        !m_dockFocused && !m_categoryBarFocused && !m_movingIcon &&
        m_overlay == OverlayScreen::None && !m_settingsOpen && !m_socialOpen && !m_musicOpen;

    if (!eligible) {
        if (m_consoleHoverTimer > 0.f) {
            m_consoleHoverTimer = 0.f;
            m_consoleHoverSlug.clear();
        }
        return;
    }

    const LibraryEntry* sel = selectedEntry();
    const std::string curKey = sel ? sel->key : std::string{};
    if (!m_consoleHoverPrimed) {
        // Don't auto-fire on boot frame 0 before user actually navigates!
        m_consoleHoverPrimed = true;
        m_consoleHoverKey = curKey;
        m_consoleHoverFired = true;
        m_consoleHoverTimer = 0.f;
        m_consoleHoverSlug.clear();
        return;
    }

    if (curKey != m_consoleHoverKey) {
        m_consoleHoverKey = curKey;
        m_consoleHoverFired = false;
        m_consoleHoverTimer = 0.f;
        m_consoleHoverSlug.clear();
        m_audio.stopConsoleSfx();

        if (sel && sel->kind == EntryKind::Folder) {
            const std::string slug = m_audio.resolveConsoleSlugForFolder(sel->folderId);
            if (!slug.empty()) {
                m_consoleHoverSlug = slug;
                m_consoleHoverTimer = 0.20f; // Crisp 200ms debounce so fast scrolling stays silent!
            }
        }
        return;
    }

    if (!m_consoleHoverFired && m_consoleHoverTimer > 0.f) {
        m_consoleHoverTimer -= dt;
        if (m_consoleHoverTimer <= 0.f) {
            m_consoleHoverTimer = 0.f;
            m_consoleHoverFired = true;
            if (!m_consoleHoverSlug.empty()) {
                m_audio.playConsoleSound(m_consoleHoverSlug, /*isEnter=*/false);
            }
        }
    }
}

bool ChrysalisApp::isEntrySuspended(const LibraryEntry& e) const {
    if (!m_daemon.hasSuspendedApp()) return false;
    if (m_daemon.suspendedIsHomebrew()) {
        return !m_daemon.suspendedHomebrewKey().empty() &&
               e.key == m_daemon.suspendedHomebrewKey();
    }
    return e.kind == EntryKind::SwitchTitle && e.titleId != 0 &&
           m_daemon.suspendedAppId() == e.titleId;
}

std::string ChrysalisApp::suspendedDisplayName() const {
    if (!m_daemon.hasSuspendedApp()) return {};
    if (m_daemon.suspendedIsHomebrew()) {
        if (!m_daemon.suspendedHomebrewKey().empty() &&
            m_cfg.isLocked(m_daemon.suspendedHomebrewKey()) && m_activeFolder != "locked") {
            return "Locked Software";
        }
        return m_daemon.suspendedHomebrewTitle().empty()
            ? "Homebrew App"
            : m_daemon.suspendedHomebrewTitle();
    }
    if (const LibraryEntry* ent = m_lib.findByTitleId(m_daemon.suspendedAppId())) {
        if (m_cfg.isLocked(ent->key) && m_activeFolder != "locked") {
            return "Locked Software";
        }
        return LibraryManager::displayTitle(*ent, m_cfg);
    }
    return "Current Software";
}

bool ChrysalisApp::wantsActiveFrameRate() const {
    if (m_snapshotsVideoOpen && m_videoPlayer.isOpen() && !m_videoPlayer.isPaused()) return true;
    if (m_updater.isBusy() || m_hbUpdater.isBusy()) return true;

    // Slide / fade transitions (always stay active while opening from 0.0f or closing to 0.0f!)
    if (m_settingsOpen ? (m_settingsSlide < 0.995f) : (m_settingsSlide > 0.005f)) return true;
    if (m_socialOpen   ? (m_socialSlide   < 0.995f) : (m_socialSlide   > 0.005f)) return true;
    if ((m_socialOpen && m_chatOpen) ? (m_chatSlide < 0.995f) : (m_chatSlide > 0.005f)) return true;
    if (m_musicOpen    ? (m_musicSlide    < 0.995f) : (m_musicSlide    > 0.005f)) return true;
    if ((m_overlay == OverlayScreen::QuickDrawer)  ? (m_quickDrawerSlide < 0.995f) : (m_quickDrawerSlide > 0.005f)) return true;
    if ((m_overlay == OverlayScreen::QuickActions) ? (m_quickActAnim     < 0.995f) : (m_quickActAnim     > 0.005f)) return true;
    if (m_screen == ActiveScreen::GameDetails && m_detailsFade < 0.995f) return true;

    // Keep 60 Hz while Discord drawer is actively connecting / draining READY burst / QR login
    if (m_socialOpen) {
        const auto dcSt = m_discord.state();
        if (dcSt == DiscordService::State::Connecting ||
            dcSt == DiscordService::State::QrLogin ||
            dcSt == DiscordService::State::TokenLogin) {
            return true;
        }
    }

    // Scroll & cover-flow glide animations
    if (std::abs(m_scrollX - m_targetScrollX) > 0.5f) return true;
    if (std::abs(m_gridScrollY - m_targetGridScrollY) > 0.5f) return true;
    if (std::abs(m_cinemaScroll - m_cinemaTarget) > 0.002f) return true;
    if (std::abs(m_deckScrollX - m_deckTargetScrollX) > 0.5f) return true;

    // Spring-physics tile pop & gliding focus ring (V1-M16: only while HOME tile focus is active!)
    if (std::abs(m_tileSpringVal - 1.f) > 0.003f || std::abs(m_tileSpringVel) > 0.02f) return true;
    const bool homeTileFocusActive =
        (m_screen == ActiveScreen::Home && !m_dockFocused && !m_categoryBarFocused && !m_movingIcon &&
         m_overlay == OverlayScreen::None && !m_settingsOpen && !m_socialOpen &&
         !m_musicOpen && !m_lockScreenOpen);
    if (homeTileFocusActive && m_focusRingValid && m_focusRingTargetValid) {
        if (std::abs(m_focusRingRect.x - m_focusRingTarget.x) > 0.6f ||
            std::abs(m_focusRingRect.y - m_focusRingTarget.y) > 0.6f ||
            std::abs(m_focusRingRect.width - m_focusRingTarget.width) > 0.6f) {
            return true;
        }
    }

    // Hero artwork crossfade / opacity fade & Artwork Studio live thumbnail loading
    if (m_sgdb.heroFade() < 0.995f) return true;
    const float artOp = m_sgdb.artworkOpacity();
    if (artOp > 0.005f && artOp < 0.995f) return true;
    if (m_artPickerOpen && (m_sgdb.candidateSearchLoading() || m_sgdb.hasPendingThumbs())) return true;
    if (m_musicOpen && m_musicService == 1 && m_spotifySnap.now.active && m_spotifySnap.now.playing) return true;

    // Live FFT spectrum visualizer whenever visible & audio is active
    // (HOME mini-FFT drops to Calm/Deep Idle after 25s untouched so battery stays great!)
    if (m_cfg.showFftVisualizer && m_fftActive && !m_lockScreenOpen) {
        if (m_musicOpen || m_overlay == OverlayScreen::QuickDrawer) return true;
        if (m_screen == ActiveScreen::Home && m_cfg.showNowPlayingPill &&
            m_idleSeconds < 25.f &&
            m_overlay == OverlayScreen::None && !m_settingsOpen && !m_socialOpen) {
            return true;
        }
    }

    // Pick-for-Me roulette & First-Time Setup Wizard ambient motion / live QR polling
    if (m_overlay == OverlayScreen::SetupWizard) return true;
    if (m_overlay == OverlayScreen::PickForMe && (m_pickSpinning || (m_pickWinnerIdx >= 0 && m_pickRevealAnim < 0.99f))) {
        return true;
    }

    // Return-from-game capture animation
    if (m_returnCapTex && m_returnCapTimer > 0.f) return true;

    // OLED idle dim fading transition
    if (m_cfg.oledIdleDim && m_idleSeconds > 90.f && m_oledDimAlpha < 0.515f) return true;
    if (m_oledDimAlpha > 0.005f && m_idleSeconds < 90.f) return true;

    // Active temporary banners, move mode bob, charge rings, haptic pulse, console hover debounce/synth, gleam/folder anim
    if (m_toastTimer > 0.f || m_greetingTimer > 0.f || m_discordAlertTimer > 0.f ||
        m_discordPinShake > 0.f || m_companionEventFlash > 0.f || m_consoleHoverTimer > 0.f ||
        m_audio.hasPendingAsyncWork() ||
        m_tileGleamTimer > 0.005f || m_folderTransAnim < 0.995f ||
        m_movingIcon || m_holdAActive || m_touchHoldTileIdx >= 0 ||
        m_hapticTimer > 0.f || m_ctrlRumbleTimer > 0.f) {
        return true;
    }

    return false;
}

const char* ChrysalisApp::layoutModeLabel(HomeLayoutMode m) {
    switch (m) {
        case HomeLayoutMode::HeroShelf:    return "Hero + Glass Shelf";
        case HomeLayoutMode::FullGrid:     return "Full Squircle Grid";
        case HomeLayoutMode::CinemaCovers: return "Cinema Cover Flow";
        case HomeLayoutMode::DeckStage:    return "PlayStation (Top)";
        default:                           return "Hero + Glass Shelf";
    }
}

const char* ChrysalisApp::categoryFilterLabel(CategoryFilter f) {
    switch (f) {
        case CategoryFilter::All:       return "All";
        case CategoryFilter::Switch:    return "Switch";
        case CategoryFilter::Retro:     return "Retro";
        case CategoryFilter::Homebrew:  return "Homebrew";
        case CategoryFilter::Favorites: return "Favorites";
        case CategoryFilter::Playing:   return "Playing";
        case CategoryFilter::Backlog:   return "Backlog";
        default:                        return "All";
    }
}

const char* ChrysalisApp::pickForMeFilterLabel(PickForMeFilter f) {
    switch (f) {
        case PickForMeFilter::All:       return "All Games";
        case PickForMeFilter::Unplayed:  return "Unplayed";
        case PickForMeFilter::Under5h:   return "Under 5h";
        case PickForMeFilter::Switch:    return "Switch";
        case PickForMeFilter::Retro:     return "Retro";
        case PickForMeFilter::Favorites: return "Favorites";
        case PickForMeFilter::Backlog:   return "Backlog";
        default:                         return "All Games";
    }
}

void ChrysalisApp::triggerHapticTick(float amp, int durationMs) {
    if (!m_cfg.tactileHaptics || m_sleeping) return;
    if (m_ctrlTestOpen && m_ctrlRumbleTimer > 0.f) return;
    const float clampedAmp = std::clamp(amp, 0.02f, 0.35f);
    const int clampedMs = std::clamp(durationMs, 8, 60);
    sendTactileVibPulse(clampedAmp);
    m_hapticTimer = static_cast<float>(clampedMs) * 0.001f;
}

void ChrysalisApp::applyAudioSettings() {
    m_audio.setSfxPack(m_cfg.sfxPack);
    m_audio.setAmbientBgmMode(m_safeModeRecovery ? 0 : m_cfg.ambientBgmMode);
    m_audio.setMediaVolume(m_cfg.mediaVolume);
    m_videoPlayer.setVolume(m_cfg.mediaVolume);
    if (m_safeModeRecovery) {
        m_audio.setVolumes(m_cfg.enableSfx, m_cfg.sfxVolume, false, 0.f);
    } else {
        m_audio.setVolumes(m_cfg.enableSfx, m_cfg.sfxVolume, m_cfg.enableBgm, m_cfg.bgmVolume);
    }
}

void ChrysalisApp::updateDynamicAccent(float dt) {
    nxui::Color sgdbAcc = m_sgdb.focusedAccentColor();
    bool hasSgdb = m_sgdb.hasFocusedAccentColor();
    if (!hasSgdb) {
        if (const LibraryEntry* sel = selectedEntry(); sel && sel->kind != EntryKind::Folder) {
            sgdbAcc = m_sgdb.getAccentColor(sel->key);
            hasSgdb = (sgdbAcc.a > 0.01f);
        }
    }
    const bool allowAdaptive = hasSgdb && m_cfg.adaptiveAccentGlow;
    const int effPreset = (m_cfg.accentPreset == 5 && !m_cfg.adaptiveAccentGlow) ? 0 : m_cfg.accentPreset;
    const nxui::Color target = ChrysalisTheme::accentColorForPreset(effPreset, &sgdbAcc, allowAdaptive);
    m_theme.lerpAccentToward(target, dt, 7.5f);
}

void ChrysalisApp::resetTileSpring(bool snapFocusRing) {
    m_springLastIdx = m_selectedIndex;
    m_tileSpringVal = 0.35f;
    m_tileSpringVel = 4.6f;
    if (snapFocusRing) {
        m_focusRingValid = false;
        m_focusRingTargetValid = false;
    }
}

void ChrysalisApp::applyGridColumns(int cols) {
    const int clamped = std::clamp(cols, 4, 7);
    if (clamped == m_cfg.gridColumns) return;
    const bool zoomedIn = clamped < m_cfg.gridColumns;
    m_cfg.gridColumns = clamped;
    m_cfg.save();
    resetTileSpring(true);
    m_audio.play(zoomedIn ? SoundId::SliderUp : SoundId::SliderDown);
    triggerHapticTick(0.06f, 12);
    showToast("Grid Density: " + std::to_string(clamped) + " Columns", 1.4f);
}

void ChrysalisApp::cycleHomeLayout(int delta) {
    const int next = (static_cast<int>(m_cfg.layoutMode) + delta + 4) % 4;
    m_cfg.layoutMode = static_cast<HomeLayoutMode>(next);
    m_cfg.save();
    m_cinemaScroll = static_cast<float>(m_selectedIndex);
    m_cinemaTarget = static_cast<float>(m_selectedIndex);
    resetTileSpring(true);
    triggerHapticTick(0.08f, 14);
    showToast(std::string("Layout: ") + layoutModeLabel(m_cfg.layoutMode), 1.8f);
    app().requestRedraw();
}

void ChrysalisApp::setCategoryFilter(CategoryFilter filter, bool playSfx) {
    if (filter == m_categoryFilter) return;
    m_categoryFilter = filter;
    m_targetScrollX = 0.f;
    m_targetGridScrollY = 0.f;
    m_deckTargetScrollX = 0.f;
    rebuildVisibleList(false);
    m_cinemaScroll = static_cast<float>(m_selectedIndex);
    m_cinemaTarget = static_cast<float>(m_selectedIndex);
    resetTileSpring(true);
    if (playSfx) {
        m_audio.play(SoundId::Tab);
        triggerHapticTick(0.06f, 12);
    }
    app().requestRedraw();
}

void ChrysalisApp::cycleCategoryFilter(int delta) {
    const int n = static_cast<int>(CategoryFilter::Count);
    const int next = (static_cast<int>(m_categoryFilter) + delta + n) % n;
    setCategoryFilter(static_cast<CategoryFilter>(next), true);
}

void ChrysalisApp::triggerGreetingBanner() {
    if (!m_cfg.showGreetingBanner) return;
    const auto& st = m_sys.status();
    const char* sal = "Good evening";
    if (st.localHour >= 5 && st.localHour < 12)       sal = "Good morning";
    else if (st.localHour >= 12 && st.localHour < 18) sal = "Good afternoon";
    else if (st.localHour >= 18 && st.localHour < 22) sal = "Good evening";
    else                                              sal = "Good night";

    const int titles = m_lib.totalSwitchCount() + m_lib.totalTicoCount() + m_lib.totalHomebrewCount();
    const std::string& prof = m_sys.profileName();
    char buf[160]{};
    if (!prof.empty() && prof != "Player") {
        if (titles > 0) {
            std::snprintf(buf, sizeof(buf), "%s, %s  •  Battery %d%%  •  %d Titles",
                          sal, prof.c_str(), st.batteryPercent, titles);
        } else {
            std::snprintf(buf, sizeof(buf), "%s, %s  •  Battery %d%%",
                          sal, prof.c_str(), st.batteryPercent);
        }
    } else {
        if (titles > 0) {
            std::snprintf(buf, sizeof(buf), "%s  •  Battery %d%%  •  %d Titles",
                          sal, st.batteryPercent, titles);
        } else {
            std::snprintf(buf, sizeof(buf), "%s  •  Battery %d%%", sal, st.batteryPercent);
        }
    }
    m_greetingText = buf;
    m_greetingTimer = 3.2f;
}

void ChrysalisApp::clearLockWallpaper() {
    m_lockWallGen.fetch_add(1);
    if (m_lockWallThread.joinable()) m_lockWallThread.join();
    {
        std::lock_guard<std::mutex> lk(m_lockWallMutex);
        m_lockWallReady = false;
        m_lockWallDecoded = {};
    }
    m_lockWallpaperTex.reset();
    m_lockWallpaperLoadedPath.clear();
}

void ChrysalisApp::loadLockWallpaper() {
    const std::string path = m_cfg.customLockWallpaper;
    m_lockWallGen.fetch_add(1);
    if (m_lockWallThread.joinable()) m_lockWallThread.join();
    {
        std::lock_guard<std::mutex> lk(m_lockWallMutex);
        m_lockWallReady = false;
        m_lockWallDecoded = {};
    }
    m_lockWallpaperLoadedPath = path;
    if (path.empty()) {
        m_lockWallpaperTex.reset();
        return;
    }
    const uint64_t gen = m_lockWallGen.load();
    m_lockWallThread = std::thread([this, path, gen]() {
        try {
#ifdef __SWITCH__
            svcSetThreadCoreMask(CUR_THREAD_HANDLE, -1, 0x6);
#endif
            auto decoded = img::decodeFile(path, 1280);
            if (m_lockWallGen.load() != gen || !decoded.valid()) return;
            std::lock_guard<std::mutex> lk(m_lockWallMutex);
            if (m_lockWallGen.load() != gen) return;
            m_lockWallDecoded = std::move(decoded);
            m_lockWallReadyGen = gen;
            m_lockWallReady = true;
        } catch (...) {
        }
    });
}

void ChrysalisApp::pumpLockWallpaperUpload(nxui::GpuDevice& gpu, nxui::Renderer& ren) {
    img::DecodedImage img;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(m_lockWallMutex);
        if (!m_lockWallReady) return;
        m_lockWallReady = false;
        gen = m_lockWallReadyGen;
        img = std::move(m_lockWallDecoded);
    }
    if (gen != m_lockWallGen.load() || !img.valid()) return;
    auto tex = std::make_unique<nxui::Texture>();
    if (tex->loadFromPixels(gpu, ren, img.rgba.data(), img.width, img.height)) {
        m_lockWallpaperTex = std::move(tex);
        app().requestRedraw();
    }
}

void ChrysalisApp::clearReturnCaptureTex() {
    if (m_returnCapTex) {
        app().gpu().waitIdle();
        m_returnCapTex.reset();
    }
    m_returnCapTimer = 0.f;
}

void ChrysalisApp::beginReturnFromGameCapture() {
    if (m_cfg.returnAnimStyle == 2) return;
    // Skip the ~11 MiB Frame-0 1280x720 screenshot capture & GPU upload on tight
    // Switch 1 Applet Pools (< 160 MiB heap) so returning from a game never OOMs.
    if (chrysalisHeapSizeBytes && chrysalisHeapSizeBytes() > 0 &&
        chrysalisHeapSizeBytes() < 160u * 1024u * 1024u) {
        return;
    }
    clearReturnCaptureTex();
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    if (!app().gpu().captureLastApplicationRgba(rgba, w, h) || w <= 0 || h <= 0 || rgba.empty()) {
        return;
    }
    auto tex = std::make_unique<nxui::Texture>();
    if (tex->loadFromPixels(app().gpu(), app().renderer(), rgba.data(), w, h)) {
        m_returnCapTex = std::move(tex);
        m_returnCapDuration = 0.32f;
        m_returnCapTimer = m_returnCapDuration;
        app().requestRedraw();
    }
}

void ChrysalisApp::pollCompanionEvents() {
    auto events = m_companion.pollEvents();
    if (events.empty()) return;

    bool cfgDirty = false;
    for (const auto& ev : events) {
        switch (ev.type) {
            case CompanionEvent::Type::KeysUpdated: {
                if (ev.hasSgdbApiKey) {
                    m_cfg.sgdbApiKey = ev.sgdbApiKey;
                    m_sgdb.setOptions(m_cfg.sgdbApiKey, m_cfg.autoFetchSgdb);
                    m_lastArtKey.clear();
                    m_autoArtCacheTriggered = false;
                    cfgDirty = true;
                }
                if (ev.hasRaUsername) {
                    m_cfg.raUsername = ev.raUsername;
                    cfgDirty = true;
                }
                if (ev.hasRaApiKey) {
                    m_cfg.raApiKey = ev.raApiKey;
                    cfgDirty = true;
                }
                if (ev.hasRaUsername || ev.hasRaApiKey) {
                    m_ra.shutdown();
                    m_ra.initialize(m_cfg.raUsername, m_cfg.raApiKey);
                    m_cachedDetailsRaRev = ~0ULL;
                    m_cachedGlobalRaRev = ~0ULL;
                    m_cachedPillRaRev = ~0ULL;
                }
                if (ev.hasDiscordToken) {
                    m_discord.activate();
                    m_discord.signInWithUserToken(ev.discordToken);
                }
                break;
            }
            case CompanionEvent::Type::WallpaperUploaded: {
                if (!ev.savedPath.empty()) {
                    const std::string packDir = std::string(Config::kThemesDir) + "/PhoneWallpaper";
                    std::error_code ec;
                    std::filesystem::create_directories(packDir, ec);
                    const bool isPng = (ev.savedPath.size() >= 4 &&
                                        toLowerAscii(ev.savedPath.substr(ev.savedPath.size() - 4)) == ".png");
                    const std::string dstWall = packDir + (isPng ? "/wallpaper.png" : "/wallpaper.jpg");
                    const std::string staleWall = packDir + (isPng ? "/wallpaper.jpg" : "/wallpaper.png");
                    std::filesystem::remove(staleWall, ec);
                    if (copyFileAtomicSimple(ev.savedPath, dstWall)) {
                        std::ofstream mf(packDir + "/theme.json", std::ios::binary | std::ios::trunc);
                        if (mf.is_open()) {
                            mf << "{\"name\":\"Phone Wallpaper\",\"author\":\"Companion\"}\n";
                            mf.close();
                        }
                        switchu::commitSdCard("companion-wall");
                        m_cfg.activeThemePack = "PhoneWallpaper";
                        cfgDirty = true;
                        // Reset loaded path first so uploading a new image with same filename always reloads!
                        m_theme.apply(m_cfg.visualMode, "", app().gpu(), app().renderer());
                        m_theme.scanPacks();
                        m_theme.apply(m_cfg.visualMode, m_cfg.activeThemePack, app().gpu(), app().renderer());
                        ++m_heroReloadGen;
                        m_heroBlurCacheValid = false;
                    }
                }
                break;
            }
            case CompanionEvent::Type::LockScreenUploaded: {
                if (!ev.savedPath.empty()) {
                    m_cfg.customLockWallpaper = ev.savedPath;
                    cfgDirty = true;
                    if (m_lockScreenOpen) loadLockWallpaper();
                    else clearLockWallpaper();
                }
                break;
            }
            case CompanionEvent::Type::GameHeroUploaded:
            case CompanionEvent::Type::GameLogoUploaded: {
                if (!ev.gameKey.empty()) {
                    m_sgdb.clearLocalCacheForKey(ev.gameKey);
                    ++m_heroReloadGen;
                    m_heroBlurCacheValid = false;
                    if (m_lastArtKey == ev.gameKey) {
                        m_lastArtKey.clear();
                    }
                    if (const LibraryEntry* sel = selectedEntry(); sel && sel->key == ev.gameKey) {
                        m_sgdb.setFocused(ArtRequest::fromEntry(*sel));
                    }
                }
                break;
            }
            case CompanionEvent::Type::ServerStopped:
                break;
        }

        if (!ev.summary.empty()) {
            m_companionLastEvent = ev.summary;
            m_companionEventFlash = 3.5f;
            showToast(ev.summary, 3.0f);
        }
        m_audio.play(ev.type == CompanionEvent::Type::ServerStopped ? SoundId::Back : SoundId::Select);
        triggerHapticTick(0.08f, 14);
        app().requestRedraw();
    }

    if (cfgDirty) {
        m_cfg.save();
    }
}

void ChrysalisApp::rebuildFolderPeekCache() {
    m_folderPeekEntries.clear();
    if (m_visible.empty()) return;

    std::vector<const LibraryEntry*> folders;
    for (const auto* e : m_visible) {
        if (e && e->kind == EntryKind::Folder && !e->folderId.empty()) {
            folders.push_back(e);
        }
    }
    if (folders.empty()) return;

    for (const auto* f : folders) {
        const std::string& fid = f->folderId;
        if (fid == "locked") continue; // Privacy: never expose locked game icons on HOME folder cover!
        auto& vec = m_folderPeekEntries[fid];
        vec.reserve(4);

        if (fid.rfind("custom:", 0) == 0) {
            int idx = -1;
            try { idx = std::stoi(fid.substr(7)); } catch (...) {}
            if (idx >= 0 && idx < static_cast<int>(m_cfg.customFolders.size())) {
                for (const auto& k : m_cfg.customFolders[idx].keys) {
                    if (m_cfg.isLocked(k)) continue;
                    if (const LibraryEntry* cp = m_lib.findByKey(k)) {
                        if (cp->kind != EntryKind::Folder) {
                            vec.push_back(const_cast<LibraryEntry*>(cp));
                            if (vec.size() >= 4) break;
                        }
                    }
                }
            }
            continue;
        }

        const bool isTico = (fid.rfind("tico:", 0) == 0);
        const std::string ticoSys = isTico ? fid.substr(5) : std::string{};
        for (const auto& up : m_lib.allItems()) {
            if (!up || up->kind == EntryKind::Folder || m_cfg.isPubliclyExcluded(up->key)) continue;
            bool match = false;
            if (fid == "fav") {
                match = (up->titleId != 0 && m_cfg.isFavorite(up->titleId));
            } else if (fid == "switch") {
                match = up->hasConsoleOverride
                    ? (up->ticoSystem.empty() && up->platform == "Switch")
                    : (up->kind == EntryKind::SwitchTitle);
            } else if (fid == "hb") {
                match = up->hasConsoleOverride
                    ? (up->ticoSystem.empty() && up->platform == "Homebrew")
                    : (up->kind == EntryKind::HomebrewNro);
            } else if (fid == "retro") {
                match = m_lib.isRetroEntry(*up);
            } else if (isTico) {
                match = (!(up->kind == EntryKind::HomebrewNro && up->hasForwarder) &&
                         up->ticoSystem == ticoSys);
            }
            if (!match) continue;
            vec.push_back(up.get());
            if (vec.size() >= 4) break;
        }
    }
}

std::vector<const nxui::Texture*> ChrysalisApp::collectFolderPeekIcons(const LibraryEntry& folder) {
    std::vector<const nxui::Texture*> out;
    if (m_cfg.folderCoverStyle != 0 || folder.kind != EntryKind::Folder ||
        folder.folderId.empty() || folder.folderId == "locked") {
        return out;
    }
    auto it = m_folderPeekEntries.find(folder.folderId);
    if (it == m_folderPeekEntries.end()) return out;
    out.reserve(4);
    for (LibraryEntry* ent : it->second) {
        if (ent && ent->iconTex && ent->iconTex->valid()) {
            out.push_back(ent->iconTex.get());
            if (out.size() >= 4) break;
        }
    }
    return out;
}

int ChrysalisApp::cachedShotCountForTitle(uint64_t titleId) {
    if (titleId == 0) return 0;
    const int tot = m_album.totalCount();
    if (titleId != m_cachedShotCountTid || tot != m_cachedAlbumTotal) {
        m_cachedShotCountTid = titleId;
        m_cachedAlbumTotal = tot;
        m_cachedSelShotCnt = m_album.shotCountForTitle(titleId);
    }
    return m_cachedSelShotCnt;
}

const std::vector<int>& ChrysalisApp::cachedDetailsShotsForTitle(uint64_t titleId) {
    if (titleId == 0) {
        static const std::vector<int> kEmpty;
        return kEmpty;
    }
    const int tot = m_album.totalCount();
    if (titleId != m_cachedDetailsShotsTid || tot != m_cachedDetailsShotsAlbumTotal) {
        m_cachedDetailsShotsTid = titleId;
        m_cachedDetailsShotsAlbumTotal = tot;
        m_cachedDetailsGameShots = m_album.shotIndicesForTitle(titleId);
    }
    return m_cachedDetailsGameShots;
}

const GameActivityStats& ChrysalisApp::cachedDetailsStatsForEntry(const LibraryEntry& ent) {
    if (ent.titleId == 0 && ent.kind != EntryKind::TicoRom) {
        static const GameActivityStats kEmpty{};
        return kEmpty;
    }
    const uint64_t rev = m_sys.statsRevision();
    if (ent.key != m_cachedDetailsStatsKey || rev != m_cachedDetailsStatsRev) {
        m_cachedDetailsStatsKey = ent.key;
        m_cachedDetailsStatsRev = rev;
        if (ent.titleId != 0) {
            m_cachedDetailsStats = m_sys.getGameActivity(ent.titleId);
        } else {
            m_cachedDetailsStats = m_sys.getTicoActivity(ent.key);
        }
    }
    return m_cachedDetailsStats;
}

const GameActivityStats& ChrysalisApp::cachedOverallStats() {
    const uint64_t rev = m_sys.statsRevision();
    if (rev != m_cachedOverallStatsRev) {
        m_cachedOverallStatsRev = rev;
        m_cachedOverallStats = m_sys.getOverallActivity();
    }
    return m_cachedOverallStats;
}

void ChrysalisApp::updateHomeScrollTargets() {
    const int count = static_cast<int>(m_visible.size());
    if (count <= 0) {
        m_targetScrollX = 0.f;
        m_targetGridScrollY = 0.f;
        m_deckTargetScrollX = 0.f;
        m_cinemaTarget = 0.f;
        return;
    }
    const int selIdx = std::clamp(m_selectedIndex, 0, count - 1);
    m_cinemaTarget = static_cast<float>(selIdx);

    if (m_cfg.layoutMode == HomeLayoutMode::HeroShelf) {
        const int rows = m_cfg.shelfRows;
        const float tileSz = (rows == 1) ? 136.f : 96.f;
        const float gapX = 20.f;
        const float padLeft = 44.f;
        const float stepX = tileSz + gapX;
        const int selCol = (rows == 1) ? selIdx : (selIdx / 2);
        const float selCenterX = padLeft + selCol * stepX + tileSz * 0.5f;
        const int totalCols = (count + rows - 1) / rows;
        const float maxScroll = std::max(0.f, padLeft * 2.f + totalCols * stepX - gapX - kScreenW);
        m_targetScrollX = std::clamp(selCenterX - kScreenW * 0.42f, 0.f, maxScroll);
    } else if (m_cfg.layoutMode == HomeLayoutMode::FullGrid) {
        const auto gm = computeGridMetrics(activeGridCols(m_cfg));
        constexpr float gridTop = 106.f + 18.f;
        constexpr float gridBottom = 636.f - 12.f;
        const int selRow = selIdx / gm.cols;
        const int totalRows = (count + gm.cols - 1) / gm.cols;
        const float viewH = gridBottom - gridTop;
        const float contentH = totalRows > 0 ? (totalRows * gm.stepY - gm.gapY) : 0.f;
        const float maxScrollY = std::max(0.f, contentH - (viewH - 12.f));
        const float focusY = selRow * gm.stepY;
        if (focusY - m_targetGridScrollY > (viewH - gm.tileSz - 12.f))
            m_targetGridScrollY = focusY - (viewH - gm.tileSz - 12.f);
        if (focusY - m_targetGridScrollY < 0.f)
            m_targetGridScrollY = focusY;
        m_targetGridScrollY = std::clamp(m_targetGridScrollY, 0.f, maxScrollY);
    } else if (m_cfg.layoutMode == HomeLayoutMode::DeckStage) {
        constexpr float kTileSz  = 76.f;
        constexpr float kFocusSz = 114.f;
        constexpr float kGapX    = 12.f;
        constexpr float kStepX   = kTileSz + kGapX;
        constexpr float kStartX  = 52.f;
        constexpr float kAnchorX = 128.f;
        const float maxRight = kStartX + static_cast<float>(count - 1) * kStepX + kFocusSz + 14.f;
        const float maxScroll = std::max(0.f, maxRight - (kScreenW - 44.f));
        const float focusedBaseX = kStartX + static_cast<float>(selIdx) * kStepX;
        m_deckTargetScrollX = (maxScroll > 0.f)
            ? std::clamp(focusedBaseX - kAnchorX, 0.f, maxScroll)
            : 0.f;
    }
}

ChrysalisApp::HeroBlurCacheKey ChrysalisApp::makeHeroBlurKey(int modeTag, const LibraryEntry* sel,
                                                             float blurRadius, int passes,
                                                             int shelfRows) const {
    const auto& pal = m_theme.palette();
    const nxui::Texture* curHero  = m_sgdb.currentHero();
    const nxui::Texture* prevHero = m_sgdb.prevHero();
    const float artAlpha = m_sgdb.artworkOpacity();
    const float fade     = m_sgdb.heroFade();
    const nxui::Texture* wall = m_theme.wallpaper();

    HeroBlurCacheKey k{};
    k.modeTag       = modeTag;
    k.shelfRows     = shelfRows;
    k.visualMode    = static_cast<int>(m_cfg.visualMode);
    k.blurRadiusQ   = static_cast<int>(std::lround(blurRadius * 100.f));
    k.blurPasses    = passes;
    k.curHeroTex    = curHero;
    k.prevHeroTex   = prevHero;
    k.wallTex       = wall;
    k.iconTex       = (sel && sel->iconTex && sel->iconTex->valid()) ? sel->iconTex.get() : nullptr;
    k.selKey        = sel ? sel->key : std::string{};
    k.prevHeroKey   = m_sgdb.prevHeroKey();
    k.heroFadeQ     = static_cast<int>(std::lround(fade * 100.f));
    k.artAlphaQ     = static_cast<int>(std::lround(artAlpha * 100.f));
    k.isFolder      = (sel && sel->kind == EntryKind::Folder);
    if (k.isFolder) {
        auto packCol = [](const nxui::Color& c) -> uint32_t {
            const uint32_t r = static_cast<uint32_t>(std::clamp(c.r, 0.f, 1.f) * 255.f);
            const uint32_t g = static_cast<uint32_t>(std::clamp(c.g, 0.f, 1.f) * 255.f);
            const uint32_t b = static_cast<uint32_t>(std::clamp(c.b, 0.f, 1.f) * 255.f);
            const uint32_t a = static_cast<uint32_t>(std::clamp(c.a, 0.f, 1.f) * 255.f);
            return (r << 24) | (g << 16) | (b << 8) | a;
        };
        k.folderTopRgba = packCol(sel->folderColorTop);
        k.folderBotRgba = packCol(sel->folderColorBot);
    }
    HeroCrop crop{};
    if (sel) {
        if (auto it = m_cfg.heroCrops.find(sel->key); it != m_cfg.heroCrops.end()) crop = it->second;
    }
    HeroCrop prevCrop{};
    if (!k.prevHeroKey.empty()) {
        if (auto pit = m_cfg.heroCrops.find(k.prevHeroKey); pit != m_cfg.heroCrops.end()) prevCrop = pit->second;
    }
    k.cropZoomQ     = static_cast<int>(std::lround(crop.zoom * 1000.f));
    k.cropPanXQ     = static_cast<int>(std::lround(crop.panX * 1000.f));
    k.cropPanYQ     = static_cast<int>(std::lround(crop.panY * 1000.f));
    k.cropDimQ      = static_cast<int>(std::lround(crop.dim * 1000.f));
    k.prevCropZoomQ = static_cast<int>(std::lround(prevCrop.zoom * 1000.f));
    k.prevCropPanXQ = static_cast<int>(std::lround(prevCrop.panX * 1000.f));
    k.prevCropPanYQ = static_cast<int>(std::lround(prevCrop.panY * 1000.f));
    k.prevCropDimQ  = static_cast<int>(std::lround(prevCrop.dim * 1000.f));
    k.adaptiveGlow  = m_cfg.adaptiveAccentGlow && (modeTag == 0 || modeTag == 2 || modeTag == 3);
    if (k.adaptiveGlow) {
        const uint32_t r = static_cast<uint32_t>(std::clamp(pal.accentMint.r, 0.f, 1.f) * 63.f);
        const uint32_t g = static_cast<uint32_t>(std::clamp(pal.accentMint.g, 0.f, 1.f) * 63.f);
        const uint32_t b = static_cast<uint32_t>(std::clamp(pal.accentMint.b, 0.f, 1.f) * 63.f);
        k.accentRgba = (r << 16) | (g << 8) | b;
    }
    k.accentVer     = m_sgdb.accentVersion();
    k.heroReloadGen = m_heroReloadGen;
    const bool opaqueHeroCovers = curHero && artAlpha >= 0.99f && (!prevHero || fade >= 0.99f);
    k.patternBucket = (!opaqueHeroCovers && !wall) ? static_cast<int>(m_time * 4.f) : 0;
    return k;
}

void ChrysalisApp::rebuildVisibleList(bool preserveSelection, const std::string& explicitPrevKey) {
    m_lastArtKey.clear();
    m_neighborsSeeded = false;
    // Always invalidate Discord friend-playing pointer cache so raw LibraryEntry* pointers NEVER dangle!
    m_cachedFriendPlayingEnt.clear();
    m_cachedSocialUiVer = ~0ULL;

    std::string prevKey = explicitPrevKey;
    if (prevKey.empty() && preserveSelection && selectedEntry())
        prevKey = selectedEntry()->key;

    std::unordered_map<uint64_t, uint64_t> playSecByTid;
    std::unordered_map<std::string, uint64_t> ticoPlaySecByKey;
    if (m_cfg.sortMode == SortMode::MostPlayed) {
        playSecByTid = m_sys.playSecondsSnapshot();
        ticoPlaySecByKey = m_sys.ticoPlaySecondsSnapshot();
        m_lastMostPlayedStatsRev = m_sys.statsRevision();
    }
    const auto* playPtr = playSecByTid.empty() ? nullptr : &playSecByTid;
    const auto* ticoPlayPtr = ticoPlaySecByKey.empty() ? nullptr : &ticoPlaySecByKey;

    auto sortCategoryGames = [&](std::vector<LibraryEntry*>& list) {
        if (m_cfg.sortMode == SortMode::LastPlayed) {
            LibraryManager::applyLastPlayedOrder(list, m_cfg);
        } else if (m_cfg.sortMode == SortMode::Alphabetical) {
            std::stable_sort(list.begin(), list.end(), [&](const LibraryEntry* a, const LibraryEntry* b) {
                return toLowerAscii(LibraryManager::displayTitle(*a, m_cfg)) <
                       toLowerAscii(LibraryManager::displayTitle(*b, m_cfg));
            });
        } else if (m_cfg.sortMode == SortMode::MostPlayed && (playPtr || ticoPlayPtr)) {
            auto getSec = [&](const LibraryEntry* e) -> uint64_t {
                if (!e) return 0;
                if (e->titleId != 0 && playPtr) {
                    auto it = playPtr->find(e->titleId);
                    return (it != playPtr->end()) ? it->second : 0;
                }
                if (e->kind == EntryKind::TicoRom && ticoPlayPtr) {
                    auto it = ticoPlayPtr->find(e->key);
                    return (it != ticoPlayPtr->end()) ? it->second : 0;
                }
                return 0;
            };
            std::stable_sort(list.begin(), list.end(), [&](const LibraryEntry* a, const LibraryEntry* b) {
                uint64_t sa = getSec(a), sb = getSec(b);
                if (sa != sb) return sa > sb;
                return toLowerAscii(LibraryManager::displayTitle(*a, m_cfg)) <
                       toLowerAscii(LibraryManager::displayTitle(*b, m_cfg));
            });
        } else if (m_cfg.sortMode == SortMode::FavoritesFirst) {
            std::stable_sort(list.begin(), list.end(), [&](const LibraryEntry* a, const LibraryEntry* b) {
                bool fa = (a && a->titleId != 0 && m_cfg.isFavorite(a->titleId));
                bool fb = (b && b->titleId != 0 && m_cfg.isFavorite(b->titleId));
                return fa > fb;
            });
        }
    };

    if (m_activeFolder.empty() && m_searchQuery.empty() && m_categoryFilter != CategoryFilter::All) {
        switch (m_categoryFilter) {
            case CategoryFilter::Switch:
                m_visible = m_lib.buildView("switch", m_cfg, "", playPtr, ticoPlayPtr);
                break;
            case CategoryFilter::Retro: {
                m_visible = m_lib.buildView("retro", m_cfg, "", playPtr, ticoPlayPtr);
                std::unordered_set<std::string> seen;
                seen.reserve(m_visible.size() + 64);
                for (const auto* e : m_visible) if (e) seen.insert(e->key);
                for (const auto& up : m_lib.allItems()) {
                    if (!up || up->kind == EntryKind::Folder || m_cfg.isPubliclyExcluded(up->key)) continue;
                    if (!m_lib.isRetroEntry(*up)) continue;
                    if (seen.insert(up->key).second) m_visible.push_back(up.get());
                }
                sortCategoryGames(m_visible);
                break;
            }
            case CategoryFilter::Homebrew:
                m_visible = m_lib.buildView("hb", m_cfg, "", playPtr, ticoPlayPtr);
                break;
            case CategoryFilter::Favorites:
                m_visible = m_lib.buildView("fav", m_cfg, "", playPtr, ticoPlayPtr);
                break;
            case CategoryFilter::Playing: {
                m_visible.clear();
                for (const auto& up : m_lib.allItems()) {
                    if (!up || up->kind == EntryKind::Folder || m_cfg.isPubliclyExcluded(up->key)) continue;
                    if (up->kind == EntryKind::HomebrewNro && up->hasForwarder) continue;
                    if (m_cfg.getGameStatus(up->key) == static_cast<uint8_t>(GameStatus::Playing) ||
                        isEntrySuspended(*up)) {
                        m_visible.push_back(up.get());
                    }
                }
                sortCategoryGames(m_visible);
                break;
            }
            case CategoryFilter::Backlog: {
                m_visible.clear();
                for (const auto& up : m_lib.allItems()) {
                    if (!up || up->kind == EntryKind::Folder || m_cfg.isPubliclyExcluded(up->key)) continue;
                    if (up->kind == EntryKind::HomebrewNro && up->hasForwarder) continue;
                    if (m_cfg.getGameStatus(up->key) == static_cast<uint8_t>(GameStatus::Backlog)) {
                        m_visible.push_back(up.get());
                    }
                }
                sortCategoryGames(m_visible);
                break;
            }
            default:
                m_visible = m_lib.buildView(m_activeFolder, m_cfg, m_searchQuery, playPtr, ticoPlayPtr);
                break;
        }
    } else {
        m_visible = m_lib.buildView(m_activeFolder, m_cfg, m_searchQuery, playPtr, ticoPlayPtr);
    }

    // Always pin the currently playing/suspended game (or Full-RAM homebrew/Tico ROM)
    // to the very first slot of the library regardless of sort mode (A-Z, Most Played,
    // Favorites First, Custom, etc.) — except while actively reordering icons in Move Mode.
    if (!m_movingIcon && m_searchQuery.empty() && m_daemon.hasSuspendedApp()) {
        size_t runIdx = m_visible.size();
        for (size_t i = 0; i < m_visible.size(); ++i) {
            if (m_visible[i] && isEntrySuspended(*m_visible[i])) {
                runIdx = i;
                break;
            }
        }
        if (runIdx < m_visible.size()) {
            if (runIdx > 0) {
                LibraryEntry* running = m_visible[runIdx];
                m_visible.erase(m_visible.begin() + static_cast<std::ptrdiff_t>(runIdx));
                m_visible.insert(m_visible.begin(), running);
            }
        } else if (m_activeFolder.empty() && m_categoryFilter == CategoryFilter::All) {
            for (const auto& up : m_lib.allItems()) {
                if (up && isEntrySuspended(*up) && !m_cfg.isLocked(up->key)) {
                    m_visible.insert(m_visible.begin(), up.get());
                    break;
                }
            }
        }
    }

    ++m_visibleRev;
    rebuildFolderPeekCache();
    rebuildNormLibTitles();

    if (m_visible.empty()) {
        m_selectedIndex = 0;
        m_cinemaTarget = 0.f;
        m_cinemaScroll = 0.f;
        updateHomeScrollTargets();
        return;
    }

    bool matchedSel = false;
    if (!prevKey.empty()) {
        for (size_t i = 0; i < m_visible.size(); ++i) {
            if (m_visible[i]->key == prevKey) {
                m_selectedIndex = static_cast<int>(i);
                matchedSel = true;
                break;
            }
        }
    }
    if (!matchedSel && !preserveSelection && m_activeFolder.empty() &&
        m_searchQuery.empty() && m_categoryFilter == CategoryFilter::All) {
        for (size_t i = 0; i < m_visible.size(); ++i) {
            if (m_visible[i]->kind != EntryKind::Folder) {
                m_selectedIndex = static_cast<int>(i);
                matchedSel = true;
                break;
            }
        }
    }
    if (!matchedSel) {
        m_selectedIndex = std::clamp(m_selectedIndex, 0, static_cast<int>(m_visible.size()) - 1);
    }
    updateHomeScrollTargets();
}

void ChrysalisApp::showToast(const std::string& msg, float duration) {
    m_toastMsg = msg;
    m_toastTimer = duration;
}

ChrysalisApp::NavDirs ChrysalisApp::pollNavDirs(float dt) {
    auto& in = app().input();
    NavDirs out{};

    const bool hL = in.isHeld(nxui::Button::DLeft)  || in.leftStickX() < -0.55f;
    const bool hR = in.isHeld(nxui::Button::DRight) || in.leftStickX() >  0.55f;
    const bool hU = in.isHeld(nxui::Button::DUp)    || in.leftStickY() >  0.55f;
    const bool hD = in.isHeld(nxui::Button::DDown)  || in.leftStickY() < -0.55f;

    int curDir = 0;
    if (hL) curDir = 1;
    else if (hR) curDir = 2;
    else if (hU) curDir = 3;
    else if (hD) curDir = 4;

    bool fire = false;
    if (curDir == 0) {
        m_heldDir = 0;
        m_repeatTimer = 0.f;
        m_repeatStarted = false;
    } else if (curDir != m_heldDir) {
        m_heldDir = curDir;
        m_repeatTimer = 0.f;
        m_repeatStarted = false;
        fire = true;
    } else {
        m_repeatTimer += dt;
        const float thresh = m_repeatStarted ? 0.095f : 0.30f;
        if (m_repeatTimer >= thresh) {
            m_repeatTimer = 0.f;
            m_repeatStarted = true;
            fire = true;
        }
    }

    if (fire) {
        out.left  = (curDir == 1);
        out.right = (curDir == 2);
        out.up    = (curDir == 3);
        out.down  = (curDir == 4);
    }
    return out;
}

void ChrysalisApp::cycleVisualMode() {
    int next = (static_cast<int>(m_cfg.visualMode) + 1) % 3;
    m_cfg.visualMode = static_cast<VisualMode>(next);
    m_cfg.autoDayNightTheme = false;
    m_theme.apply(m_cfg.visualMode, m_cfg.activeThemePack, app().gpu(), app().renderer());
    ++m_heroReloadGen;
    m_heroBlurCacheValid = false;
    m_cfg.save();
    const char* names[3] = {"Chrysalis Light Mode", "Chrysalis Dark Mode", "Chrysalis Frosted Glass"};
    showToast(names[next], 1.8f);
}

void ChrysalisApp::cycleThemePack(int delta) {
    const auto& packs = m_theme.packs();
    if (packs.empty()) return;
    int cur = 0;
    for (size_t i = 0; i < packs.size(); ++i) {
        if (packs[i].id == m_cfg.activeThemePack) { cur = static_cast<int>(i); break; }
    }
    int next = (cur + delta + static_cast<int>(packs.size())) % static_cast<int>(packs.size());
    m_cfg.activeThemePack = packs[next].id;
    m_theme.apply(m_cfg.visualMode, m_cfg.activeThemePack, app().gpu(), app().renderer());
    ++m_heroReloadGen;
    m_heroBlurCacheValid = false;
    if (auto* p = m_theme.activePack()) {
        m_audio.reloadThemeAudio(p->sfxDir, p->bgmPath);
        showToast("Theme: " + p->name, 2.0f);
    }
    m_cfg.save();
}

void ChrysalisApp::cycleSortMode() {
    int next = (static_cast<int>(m_cfg.sortMode) + 1) % 5;
    m_cfg.sortMode = static_cast<SortMode>(next);
    m_cfg.save();
    rebuildVisibleList(true);
    const char* names[5] = {
        "Sort: Last Played",
        "Sort: A – Z",
        "Sort: Most Played",
        "Sort: Favorites First",
        "Sort: Custom Order",
    };
    showToast(names[next], 1.8f);
    m_audio.play(SoundId::Tab);
}

void ChrysalisApp::syncActiveCustomOrderFromVisible() {
    std::vector<std::string>* targetVec = nullptr;
    if (m_activeFolder.empty()) {
        targetVec = &m_cfg.customOrder;
    } else if (m_activeFolder.rfind("custom:", 0) == 0) {
        int idx = -1;
        try { idx = std::stoi(m_activeFolder.substr(7)); } catch (...) {}
        if (idx >= 0 && idx < static_cast<int>(m_cfg.customFolders.size())) {
            targetVec = &m_cfg.customFolders[idx].keys;
        }
    } else {
        targetVec = &m_cfg.customFolderOrders[m_activeFolder];
    }
    if (!targetVec) return;

    std::vector<std::string> merged;
    merged.reserve(m_visible.size() + targetVec->size());
    std::unordered_set<std::string> seen;
    seen.reserve(m_visible.size() + targetVec->size());
    for (const auto* e : m_visible) {
        if (e && !e->key.empty() && seen.insert(e->key).second) {
            merged.push_back(e->key);
        }
    }
    for (const auto& k : *targetVec) {
        if (!k.empty() && seen.insert(k).second) {
            merged.push_back(k);
        }
    }
    *targetVec = std::move(merged);
}

bool ChrysalisApp::beginMoveSelectedIcon() {
    if (!m_searchQuery.empty()) {
        showToast("Clear search (L3) to move icons", 2.0f);
        m_audio.play(SoundId::Back);
        return false;
    }
    if (m_categoryFilter != CategoryFilter::All) {
        showToast("Switch to All filter to reorder icons", 1.8f);
        m_audio.play(SoundId::Back);
        return false;
    }
    if (m_visible.size() <= 1) {
        showToast("Need at least 2 icons to move", 1.8f);
        m_audio.play(SoundId::Back);
        return false;
    }
    const LibraryEntry* sel = selectedEntry();
    if (!sel || sel->key.empty()) return false;

    m_moveBackupSortMode = m_cfg.sortMode;
    m_moveFolderId = m_activeFolder;
    m_moveKey = sel->key;
    m_moveBackupOrder.clear();
    m_moveBackupHadFolderOrder = false;

    if (m_activeFolder.empty()) {
        m_moveBackupOrder = m_cfg.customOrder;
    } else if (m_activeFolder.rfind("custom:", 0) == 0) {
        int idx = -1;
        try { idx = std::stoi(m_activeFolder.substr(7)); } catch (...) {}
        if (idx >= 0 && idx < static_cast<int>(m_cfg.customFolders.size())) {
            m_moveBackupOrder = m_cfg.customFolders[idx].keys;
        } else {
            return false;
        }
    } else {
        auto it = m_cfg.customFolderOrders.find(m_activeFolder);
        if (it != m_cfg.customFolderOrders.end()) {
            m_moveBackupHadFolderOrder = true;
            m_moveBackupOrder = it->second;
        }
    }

    m_movingIcon = true;
    m_cfg.sortMode = SortMode::Custom;
    // Rebuild unpinned view while reordering so a temporarily pinned running game
    // doesn't get baked into slot 0 of the user's saved custom order!
    rebuildVisibleList(true, m_moveKey);
    if (!selectedEntry() || selectedEntry()->key != m_moveKey) {
        cancelMoveIcon(true);
        showToast("Open its folder to reorder this running app", 2.0f);
        m_audio.play(SoundId::Back);
        return false;
    }
    syncActiveCustomOrderFromVisible();

    m_dockFocused = false;
    m_holdAActive = false;
    m_holdATimer = 0.f;
    m_touchHoldTileIdx = -1;
    m_touchHoldTimer = 0.f;
    m_moveTouchDragging = false;
    m_moveTouchDragged = false;
    m_moveTouchCooldown = 0.f;
    m_moveWaitARelease = app().input().isHeld(nxui::Button::A);
    m_audio.play(SoundId::OpenModal);
    return true;
}

void ChrysalisApp::moveSelectedIconTo(int targetIdx) {
    if (!m_movingIcon || m_visible.empty()) return;
    const int count = static_cast<int>(m_visible.size());
    const int cur = std::clamp(m_selectedIndex, 0, count - 1);
    const int dst = std::clamp(targetIdx, 0, count - 1);
    if (dst == cur) return;

    if (cur < dst) {
        std::rotate(m_visible.begin() + cur, m_visible.begin() + cur + 1, m_visible.begin() + dst + 1);
    } else {
        std::rotate(m_visible.begin() + dst, m_visible.begin() + cur, m_visible.begin() + cur + 1);
    }
    m_selectedIndex = dst;
    syncActiveCustomOrderFromVisible();
    m_audio.play(SoundId::Move);
}

void ChrysalisApp::commitMoveIcon() {
    if (!m_movingIcon) return;
    syncActiveCustomOrderFromVisible();
    std::string movedName;
    std::string movedKey;
    if (const LibraryEntry* sel = selectedEntry()) {
        movedName = LibraryManager::displayTitle(*sel, m_cfg);
        movedKey = sel->key;
    }
    m_movingIcon = false;
    m_moveWaitARelease = false;
    m_moveTouchDragging = false;
    m_moveTouchDragged = false;
    m_moveKey.clear();
    m_moveFolderId.clear();
    m_moveBackupOrder.clear();
    m_cfg.save();
    rebuildVisibleList(true, movedKey);
    resetTileSpring(true);
    m_audio.play(SoundId::Select);
    triggerHapticTick(0.10f, 18);
    showToast(movedName.empty() ? "Icon order saved" : ("Placed " + movedName), 1.8f);
}

void ChrysalisApp::cancelMoveIcon(bool silent) {
    if (!m_movingIcon) return;
    m_cfg.sortMode = m_moveBackupSortMode;
    if (m_moveFolderId.empty()) {
        m_cfg.customOrder = m_moveBackupOrder;
    } else if (m_moveFolderId.rfind("custom:", 0) == 0) {
        int idx = -1;
        try { idx = std::stoi(m_moveFolderId.substr(7)); } catch (...) {}
        if (idx >= 0 && idx < static_cast<int>(m_cfg.customFolders.size())) {
            m_cfg.customFolders[idx].keys = m_moveBackupOrder;
        }
    } else {
        if (m_moveBackupHadFolderOrder) {
            m_cfg.customFolderOrders[m_moveFolderId] = m_moveBackupOrder;
        } else {
            m_cfg.customFolderOrders.erase(m_moveFolderId);
        }
    }
    const std::string restoreKey = m_moveKey;
    m_movingIcon = false;
    m_moveWaitARelease = false;
    m_moveTouchDragging = false;
    m_moveTouchDragged = false;
    m_moveKey.clear();
    m_moveFolderId.clear();
    m_moveBackupOrder.clear();
    rebuildVisibleList(true, restoreKey);
    resetTileSpring(true);
    if (!silent) {
        m_audio.play(SoundId::Back);
        showToast("Move cancelled", 1.5f);
    }
}

void ChrysalisApp::updateAutoDayNightTheme() {
    if (!m_cfg.autoDayNightTheme) return;
    const int hr = m_sys.status().localHour;
    if (hr == m_lastAutoThemeHour) return;
    m_lastAutoThemeHour = hr;
    const VisualMode desired = (hr >= 7 && hr < 19) ? VisualMode::Light : VisualMode::Dark;
    if (m_cfg.visualMode != desired) {
        m_cfg.visualMode = desired;
        m_theme.apply(m_cfg.visualMode, m_cfg.activeThemePack, app().gpu(), app().renderer());
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// UNIFIED LAUNCH PIPELINE (FIXES C4 + QLAUNCH + MULTI-USER + TICO FULL-RAM)
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::launchSelectedEntry(const LibraryEntry& entry, const AccountUid* forcedUid) {
    m_audio.stopConsoleSfx();
    m_consoleHoverTimer = 0.f;
    // 1. 3DS Gift Wrap unwrap on first open
    if (m_cfg.giftWrapNewInstalls && entry.kind == EntryKind::SwitchTitle && !m_cfg.isGiftSeen(entry.key)) {
        m_cfg.markGiftSeen(entry.key);
        m_audio.play(SoundId::GiftUnwrap);
        triggerHapticTick(0.10f, 20);
        showToast("Unwrapped " + LibraryManager::displayTitle(entry, m_cfg) + "!", 2.2f);
        return;
    }

    // 2. Switch Title path
    if (entry.kind == EntryKind::SwitchTitle && entry.titleId != 0) {
        // Already suspended in daemon (and NOT a Full-RAM homebrew takeover on this donor)? Instant resume!
        if (DaemonBridge::isQLaunchBuild() && isEntrySuspended(entry)) {
            m_audio.play(SoundId::Launch);
            if (m_daemon.resumeApplication()) {
                m_cfg.recordRecentLaunch(entry.key, chrysalis::clock::nowUtcSec());
                app().requestExit();
            }
            return;
        }

        // Multi-user prompt when >1 account exists and no default profile locked
        if (!forcedUid && m_cfg.defaultUserUidHex.empty() && m_sys.accounts().size() > 1) {
            openAccountPickerForLaunch(entry);
            return;
        }

        AccountUid uid = forcedUid ? *forcedUid : m_sys.activeAccountUid();

        if (DaemonBridge::isQLaunchBuild()) {
            // If a DIFFERENT game or Full-RAM homebrew is currently suspended, confirm before closing it!
            if (m_daemon.hasSuspendedApp() && !isEntrySuspended(entry)) {
                uint64_t tid = entry.titleId;
                std::string key = entry.key;
                std::string tname = LibraryManager::displayTitle(entry, m_cfg);
                std::string curName = suspendedDisplayName();
                openConfirmModal(
                    "Close Current Software?",
                    curName + " is currently suspended. Close it and start " + tname + "?",
                    "Close & Start", true,
                    [this, tid, uid, key]() {
                        m_daemon.clearFullRamLaunch();
                        m_audio.play(SoundId::Launch);
                        if (m_daemon.launchApplication(tid, uid)) {
                            m_cfg.recordRecentLaunch(key, chrysalis::clock::nowUtcSec());
                            app().requestExit();
                        } else {
                            showToast("Failed to send launch command to daemon", 2.6f);
                        }
                    });
                return;
            }
            m_daemon.clearFullRamLaunch();
            m_audio.play(SoundId::Launch);
            if (m_daemon.launchApplication(entry.titleId, uid)) {
                m_cfg.recordRecentLaunch(entry.key, chrysalis::clock::nowUtcSec());
                app().requestExit();
            } else {
                showToast("Failed to send launch command to daemon", 2.6f);
            }
            return;
        }
    }

    // 3. Tico Retro ROM path under QLaunch -> Full-RAM donor chainloader with 3-arg argv!
    if (entry.kind == EntryKind::TicoRom && DaemonBridge::isQLaunchBuild()) {
        if (isEntrySuspended(entry)) {
            m_audio.play(SoundId::Launch);
            if (m_daemon.resumeApplication()) {
                m_cfg.recordRecentLaunch(entry.key, chrysalis::clock::nowUtcSec());
                app().requestExit();
            }
            return;
        }
        if (entry.nroPath.empty()) {
            showToast("Missing Tico emulator core (.nro) for " + entry.ticoSystem, 2.8f);
            return;
        }
        std::string safeTitle = LibraryManager::displayTitle(entry, m_cfg);
        for (char& c : safeTitle) { if (c == '"' || c == '\n' || c == '\r') c = ' '; }
        std::string nro = entry.nroPath;
        std::string key = entry.key;
        std::string argv = "\"" + nro + "\" \"" + entry.romPath + "\" \"" + safeTitle + "\"";
        auto doTicoLaunch = [this, nro, argv, key, safeTitle]() {
            m_daemon.recordFullRamLaunch(key, safeTitle);
            m_audio.play(SoundId::Launch);
            if (m_daemon.launchHomebrewWithArgs(nro, argv, true)) {
                m_cfg.recordRecentLaunch(key, chrysalis::clock::nowUtcSec());
                app().requestExit();
            } else {
                m_daemon.clearFullRamLaunch();
                showToast("Failed to launch Tico core via daemon", 2.8f);
            }
        };
        if (m_daemon.hasSuspendedApp()) {
            std::string curName = suspendedDisplayName();
            openConfirmModal(
                "Close Current Software?",
                curName + " is currently suspended. Close it to launch " + safeTitle + " in Full-RAM?",
                "Close & Start", true, std::move(doTicoLaunch));
            return;
        }
        doTicoLaunch();
        return;
    }

    // 4. Homebrew .nro path under QLaunch -> Full-RAM when idle, Applet mode if a game is suspended!
    //    (Apps needing a 39-bit address space like Chromium NX require Full-RAM + loader_app_39bit.)
    if (entry.kind == EntryKind::HomebrewNro && DaemonBridge::isQLaunchBuild()) {
        if (isEntrySuspended(entry)) {
            m_audio.play(SoundId::Launch);
            if (m_daemon.resumeApplication()) app().requestExit();
            return;
        }
        if (entry.nroPath.empty()) {
            showToast("Homebrew path is empty", 2.2f);
            return;
        }
        std::string lowPath = entry.nroPath;
        for (char& c : lowPath) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const bool needs39Bit = (lowPath.find("chromium-nx") != std::string::npos);
        std::string nro = entry.nroPath;
        std::string key = entry.key;
        std::string disp = LibraryManager::displayTitle(entry, m_cfg);
        std::string argv = "\"" + nro + "\"";
        if (needs39Bit) {
            auto doLaunch39 = [this, nro, argv, key, disp]() {
                m_daemon.recordFullRamLaunch(key, disp);
                m_audio.play(SoundId::Launch);
                if (m_daemon.launchHomebrewWithArgs(nro, argv, true, true)) {
                    app().requestExit();
                } else {
                    m_daemon.clearFullRamLaunch();
                    showToast("Failed to launch Chromium NX via daemon", 2.8f);
                }
            };
            if (m_daemon.hasSuspendedApp()) {
                std::string curName = suspendedDisplayName();
                openConfirmModal(
                    "Close Current Software?",
                    curName + " is currently suspended. Close it to launch Chromium NX in 39-bit Full-RAM?",
                    "Close & Start", true, std::move(doLaunch39));
                return;
            }
            doLaunch39();
            return;
        }
        const bool useFullRam = !m_daemon.hasSuspendedApp();
        if (useFullRam) m_daemon.recordFullRamLaunch(key, disp);
        m_audio.play(SoundId::Launch);
        if (m_daemon.launchHomebrewWithArgs(nro, argv, useFullRam, false)) {
            app().requestExit();
        } else {
            if (useFullRam) m_daemon.clearFullRamLaunch();
            showToast("Failed to launch Homebrew via daemon", 2.8f);
        }
        return;
    }

    // 5. NRO / Standalone fallback (Fix C4: ONLY tear down MTP/Discord if launch succeeds!)
    bool shouldExit = false;
    std::string msg = m_lib.launchEntry(entry, shouldExit);
    if (shouldExit) {
        const uint64_t nowUtc = chrysalis::clock::nowUtcSec();
        if (entry.kind == EntryKind::SwitchTitle || entry.kind == EntryKind::TicoRom) {
            m_cfg.recordRecentLaunch(entry.key, nowUtc);
        }
        if (entry.kind == EntryKind::TicoRom) {
            m_sys.recordTicoLaunchOnlyAsync(entry.key, nowUtc);
        }
        prepareSafePowerAction();
        m_discord.beginShutdown();
        m_audio.play(SoundId::Launch);
        app().requestExit();
    } else {
        m_audio.play(SoundId::Back);
        if (!msg.empty()) showToast(msg, 3.2f);
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// DAEMON NOTIFICATIONS & SLEEP / WAKE LIFECYCLE (FIXES C6 + QLAUNCH EVENTS)
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::closeSnapshotsVideo() {
    const bool wasOpen = m_snapshotsVideoOpen || m_videoPlayer.isOpen() || m_videoTexAt >= 0;
    m_videoPlayer.close();
    m_snapshotsVideoOpen = false;
    if (wasOpen) {
        app().gpu().waitForTextureUploads();
        app().gpu().waitIdle(); // Ensure deko3d finishes reading in-flight video textures before freeing!
    }
    for (auto& tex : m_videoTex) tex.reset();
    m_videoTexAt = -1;
    m_videoRingCap = 3;
    m_videoFrameBuf.clear();
    m_videoFrameBuf.shrink_to_fit();
    if (m_videoPausedYtMusic) {
        m_videoPausedYtMusic = false;
        m_ytMusic.setPaused(false);
    }
}

void ChrysalisApp::enterSleepState() {
    if (m_sleeping) return;
    m_heroBlurCacheValid = false;
    if (m_movingIcon) cancelMoveIcon(true);
    m_companion.stop();
    if (m_overlay == OverlayScreen::Companion || m_overlay == OverlayScreen::QuickDrawer ||
        m_overlay == OverlayScreen::QuickActions) {
        m_overlay = OverlayScreen::None;
        m_quickDrawerSlide = 0.f;
        m_quickActAnim = 0.f;
    } else if (m_overlay == OverlayScreen::SetupWizard &&
               m_discord.state() == DiscordService::State::QrLogin) {
        m_discord.cancelQrLogin();
        m_setupQrStarted = false;
    }
    m_holdAActive = false;
    m_touchHoldTileIdx = -1;
    if (m_discordPinOpen) {
        m_discordPinOpen = false;
        m_discordPinDigits.clear();
        m_discordPinFirstEntry.clear();
        m_discordPinError.clear();
        m_pinPendingLockKey.clear();
        m_pinPendingLockTitle.clear();
    }
    if (m_cfg.hasDiscordPinLock() && m_socialOpen) {
        m_socialOpen = false;
        m_chatOpen = false;
        m_socialFocus = 0;
        m_socialSlide = 0.f;
        m_chatSlide = 0.f;
    }
    relockVaultIfOpen();
    m_idleSeconds = 0.f;
    m_oledDimAlpha = 0.f;
    m_sleeping = true;
    app().setSleeping(true);
    closeSnapshotsVideo();
    clearReturnCaptureTex();
    if (m_ctrlRumbleTimer > 0.f || m_hapticTimer > 0.f) {
        m_ctrlRumbleTimer = 0.f;
        m_hapticTimer = 0.f;
        triggerTestRumble(-1);
        sendTactileVibPulse(0.f);
    }
    const auto ytNow = m_ytMusic.nowPlayingSummary();
    m_ytPausedForSleep = (ytNow.playing && !ytNow.paused);
    if (m_ytPausedForSleep) {
        m_ytMusic.setPaused(true);
    }
    m_mtp.stop();
    syncExternalConfigAfterMtp(false);
    m_audio.pauseForSleep();
    m_discord.sleep();
    m_spotify.setSleeping(true);
    // Shed idle RAM/VRAM caches before sleep so wake-time Discord READY reconnect
    // and GPU resume always have plenty of unfragmented heap headroom.
    m_sgdb.trimForSleep();
    m_album.trimTextures();
    auto trimSleepFont = [](nxui::Font& f) { f.trimCache(64, 1536u * 1024u); };
    trimSleepFont(m_fonts.title);
    trimSleepFont(m_fonts.heading);
    trimSleepFont(m_fonts.body);
    trimSleepFont(m_fonts.small);
    trimSleepFont(m_fonts.micro);
    trimSleepFont(m_fonts.icons);
    trimSleepFont(m_fonts.swGlyphs);
#ifdef NXUI_BACKEND_DEKO3D
    app().gpu().waitIdle();
    app().gpu().pumpRetiredImageMemory(true);
#endif
    m_cfg.saveSync();
}

void ChrysalisApp::wakeFromSleepState() {
    if (!m_sleeping) return;
    m_sleeping = false;
    m_idleSeconds = 0.f;
    m_oledDimAlpha = 0.f;
    m_heroBlurCacheValid = false;
    // Do NOT tear down/recreate the deko3d swapchain or poke VI layer size on wake
    // (CardsNX pattern): destroying the live NWindow swapchain across sleep desyncs
    // Horizon's binder queue and causes 2359-0001 (DkResult_Fail) in presentImage!
    app().setSleeping(false);
    // Sync live dock/undock state before the first wake frame renders (in case docked/undocked while asleep)
    syncDockedPresentation();
    // V1-H17: Re-sync cached UTC/TZ clock immediately after console wake!
    chrysalis::clock::reseedFromLibnx();
    m_sys.forcePollNow();
    m_audio.resumeFromSleep();
    if (m_ytPausedForSleep) {
        m_ytPausedForSleep = false;
        m_ytMusic.setPaused(false);
    }
    m_discord.wake();
    m_spotify.setSleeping(false);
    if (m_cfg.lockScreenEnabled) {
        m_lockScreenOpen = true;
        m_lockUnlockTaps = 0;
        m_lockTapTimer = 0.f;
        m_lockLastButtonMask = 0;
        m_bootChimePending = true;
        if (!m_cfg.customLockWallpaper.empty()) {
            loadLockWallpaper();
        }
    } else {
        m_audio.play(SoundId::BootChime);
    }
    triggerGreetingBanner();
    app().requestRedraw();
}

void ChrysalisApp::requestSystemSleep() {
    if (DaemonBridge::isQLaunchBuild()) {
        prepareForSleep();
        if (!m_daemon.enterSleep()) {
            // V1-C10: Never remain trapped in m_sleeping if daemon sleep request failed!
            wakeFromSleepState();
            showToast("Unable to enter sleep mode", 2.4f);
        }
        return;
    }

    // V1-C10: Standalone .nro builds have no SwitchU daemon WakeUp message — never leave
    // m_sleeping / app().setSleeping(true) armed across appletRequestToSleep(), or
    // nxui::Application parks permanently in waitWhileAsleep() after Horizon wakes!
    if (m_movingIcon) cancelMoveIcon(true);
    m_holdAActive = false;
    m_touchHoldTileIdx = -1;
    m_mtp.stop();
    syncExternalConfigAfterMtp(false);
    closeSnapshotsVideo();
    if (m_ctrlRumbleTimer > 0.f || m_hapticTimer > 0.f) {
        m_ctrlRumbleTimer = 0.f;
        m_hapticTimer = 0.f;
        triggerTestRumble(-1);
        sendTactileVibPulse(0.f);
    }
    if (m_discordPinOpen) {
        m_discordPinOpen = false;
        m_discordPinDigits.clear();
        m_discordPinFirstEntry.clear();
        m_discordPinError.clear();
        m_pinPendingLockKey.clear();
        m_pinPendingLockTitle.clear();
    }
    if (m_socialOpen && m_cfg.hasDiscordPinLock()) {
        m_socialOpen = false;
        m_socialSlide = 0.f;
        resetDiscordSessionUiState();
    }
    relockVaultIfOpen();
    if (m_configLoaded) {
        m_cfg.saveSync();
    }
    switchu::commitSdCard("chrysalis-sleep");
    const Result rc = appletRequestToSleep();
    if (R_FAILED(rc)) {
        showToast("Unable to enter sleep mode", 2.4f);
    } else {
        chrysalis::clock::reseedFromLibnx();
        m_sys.forcePollNow();
        app().requestRedraw();
    }
}

void ChrysalisApp::processDaemonNotifications() {
    if (!DaemonBridge::isQLaunchBuild()) return;
    auto notifs = m_daemon.pollNotifications();
    for (const auto& n : notifs) {
        using M = switchu::smi::MenuMessage;
        switch (n.msg) {
            case M::HomeRequest:
                if (m_lockScreenOpen) break;
                // #234 P1 fix: always cancel Move Icon Mode cleanly before returning home / focusing slot 0!
                if (m_movingIcon) {
                    cancelMoveIcon(true);
                    m_selectedIndex = 0;
                    m_targetScrollX = 0.f;
                    m_targetGridScrollY = 0.f;
                    m_deckTargetScrollX = 0.f;
                    m_cinemaTarget = 0.f;
                    resetTileSpring(true);
                    app().requestRedraw();
                    break;
                }
                if (m_settingsOpen || m_socialOpen || m_musicOpen || m_screen != ActiveScreen::Home ||
                    m_overlay != OverlayScreen::None || m_quickDrawerSlide > 0.05f ||
                    m_confirmOpen || m_discordPinOpen || m_kbdOpen || m_ctrlTestOpen || m_powerMenuOpen ||
                    m_accPickerOpen || m_artPickerOpen || m_heroCropOpen || m_folderPickerOpen || m_consolePickerOpen ||
                    m_snapshotsVideoOpen || m_playlistPickerOpen || m_socialQrModal || m_quickReplyOpen ||
                    m_dockFocused || m_categoryBarFocused || m_categoryFilter != CategoryFilter::All ||
                    !m_activeFolder.empty() || !m_searchQuery.empty()) {
                    closeSnapshotsVideo();
                    if (m_screen == ActiveScreen::Snapshots) m_album.trimTextures();
                    if (m_discord.state() == DiscordService::State::QrLogin) {
                        m_discord.cancelQrLogin();
                    }
                    if (m_ctrlTestOpen || m_ctrlRumbleTimer > 0.f) {
                        m_ctrlRumbleTimer = 0.f;
                        triggerTestRumble(-1);
                    }
                    if (m_sysSet.btGamepadPairing && DaemonBridge::isQLaunchBuild()) {
                        m_daemon.setBluetoothGamepadPairing(false);
                        m_sysSet.btGamepadPairing = false;
                        invalidateSettingsRowsCache();
                    }
                    if (m_overlay == OverlayScreen::SetupWizard) {
                        closeSetupWizard(true);
                    }
                    m_companion.stop();
                    m_overlay = OverlayScreen::None;
                    m_quickDrawerSlide = 0.f;
                    m_quickActAnim = 0.f;
                    m_confirmOpen = false;
                    m_confirmAction = nullptr;
                    m_discordPinOpen = false;
                    m_discordPinDigits.clear();
                    m_discordPinFirstEntry.clear();
                    m_discordPinError.clear();
                    m_kbdOpen = false;
                    m_kbdOnSubmit = nullptr;
                    m_kbdAllowEmpty = false;
                    m_ctrlTestOpen = false;
                    m_powerMenuOpen = false;
                    m_accPickerOpen = false;
                    m_accPickerEntry.reset();
                    m_artPickerOpen = false;
                    m_artGameSearchOpen = false;
                    m_heroCropOpen = false;
                    m_folderPickerOpen = false;
                    m_consolePickerOpen = false;
                    m_playlistPickerOpen = false;
                    m_socialQrModal = false;
                    m_quickReplyOpen = false;
                    m_dockFocused = false;
                    m_categoryBarFocused = false;
                    m_settingsOpen = false;
                    m_socialOpen = false;
                    resetDiscordSessionUiState();
                    m_musicOpen = false;
                    m_screen = ActiveScreen::Home;
                    const bool filterReset = (!m_activeFolder.empty() || !m_searchQuery.empty() ||
                                              m_categoryFilter != CategoryFilter::All);
                    const bool needRebuild = filterReset || m_detailsNeedsVisibleRebuild;
                    m_detailsNeedsVisibleRebuild = false;
                    if (filterReset) {
                        m_activeFolder.clear();
                        m_searchQuery.clear();
                        m_categoryFilter = CategoryFilter::All;
                    }
                    if (needRebuild) {
                        rebuildVisibleList(false);
                    }
                    if (!filterReset) {
                        m_selectedIndex = 0;
                    }
                    m_targetScrollX = 0.f;
                    m_targetGridScrollY = 0.f;
                    m_deckTargetScrollX = 0.f;
                    m_cinemaTarget = 0.f;
                    updateHomeScrollTargets();
                    resetTileSpring(true);
                    app().requestRedraw();
                } else if (m_daemon.hasSuspendedApp()) {
                    m_audio.play(SoundId::Launch);
                    if (m_daemon.resumeApplication()) {
                        app().requestExit();
                    }
                }
                break;
            case M::ApplicationSuspended:
                m_daemon.setSuspendedAppId(n.app_id);
                m_sys.refreshTicoPlaytimeAsync();
                m_trophy.refreshAsync(m_sys.activeAccountUid());
                rebuildVisibleList(false);
                if (m_cfg.returnAnimStyle != 2) {
                    if (m_lockScreenOpen) m_returnCapPendingOnUnlock = true;
                    else beginReturnFromGameCapture();
                }
                app().requestRedraw();
                break;
            case M::ApplicationExited:
                m_daemon.setSuspendedAppId(0);
                m_sys.refreshTicoPlaytimeAsync();
                m_trophy.refreshAsync(m_sys.activeAccountUid());
                rebuildVisibleList(true);
                app().requestRedraw();
                break;
            case M::AppRecordsChanged:
                m_lib.startScan(m_cfg);
                break;
            case M::AppViewFlagsUpdate: {
                m_lib.updateViewFlags(n.app_id, n.payload);
                const LibraryEntry* card = m_lib.findByTitleId(n.app_id);
                if (card && card->isGameCard && card->gameCardInserted) {
                    showToast("Game Card Inserted: " + LibraryManager::displayTitle(*card, m_cfg), 2.8f);
                    // Focus newly inserted GameCard automatically on Home (never clobber Move Icon Mode!)
                    if (!m_movingIcon) {
                        for (size_t i = 0; i < m_visible.size(); ++i) {
                            if (m_visible[i]->titleId == n.app_id) {
                                m_selectedIndex = static_cast<int>(i);
                                updateHomeScrollTargets();
                                break;
                            }
                        }
                    }
                }
                break;
            }
            case M::GameCardMountFailure:
                showToast("Unable to read Game Card — try reinserting it", 3.2f);
                break;
            case M::SdCardEjected:
                showToast("microSD Card removed — reinsert and restart console", 4.5f);
                break;
            case M::SleepSequence:
                enterSleepState();
                break;
            case M::WakeUp:
                wakeFromSleepState();
                break;
            case M::ShowLock:
                if (m_movingIcon) cancelMoveIcon(true);
                closeSnapshotsVideo();
                if (m_discordPinOpen) {
                    m_discordPinOpen = false;
                    m_discordPinDigits.clear();
                    m_discordPinFirstEntry.clear();
                    m_discordPinError.clear();
                    m_pinPendingLockKey.clear();
                    m_pinPendingLockTitle.clear();
                }
                if (m_socialOpen && m_cfg.hasDiscordPinLock()) {
                    m_socialOpen = false;
                    m_socialSlide = 0.f;
                    resetDiscordSessionUiState();
                }
                relockVaultIfOpen();
                if (m_ctrlRumbleTimer > 0.f || m_hapticTimer > 0.f) {
                    m_ctrlRumbleTimer = 0.f;
                    m_hapticTimer = 0.f;
                    triggerTestRumble(-1);
                    sendTactileVibPulse(0.f);
                }
                m_lockScreenOpen = true;
                m_lockUnlockTaps = 0;
                m_lockTapTimer = 0.f;
                m_lockLastButtonMask = 0;
                if (!m_cfg.customLockWallpaper.empty()) {
                    loadLockWallpaper();
                }
                app().requestRedraw();
                break;
            case M::OperationModeChanged:
                chrysalis::display::applyScreenFit(static_cast<int>(n.payload));
                syncDockedPresentation(static_cast<int>(n.payload));
                break;
            case M::OperationFailed:
                showToast("Horizon operation failed (error 0x" +
                          ([](uint32_t rc) { char b[16]; std::snprintf(b, sizeof(b), "%X", rc); return std::string(b); })(n.payload) + ")", 3.2f);
                break;
            case M::GamepadPairingStatus: {
                const bool wasPairing = m_sysSet.btGamepadPairing;
                m_sysSet.btGamepadPairing = false;
                invalidateSettingsRowsCache();
                if (n.payload == 1u) {
                    m_audio.play(SoundId::ToggleOn);
                    showToast("Wireless controller paired!", 2.8f);
                } else if (n.payload == 2u) {
                    m_audio.play(SoundId::Back);
                    char hexBuf[24];
                    std::snprintf(hexBuf, sizeof(hexBuf), "0x%X",
                                  static_cast<unsigned>(n.app_id & 0xFFFFFFFFu));
                    showToast(std::string("Bluetooth pairing failed (") + hexBuf + ")", 3.2f);
                } else if (wasPairing) {
                    showToast("Pairing timed out — if LEDs stopped flashing, it's already paired", 3.2f);
                }
                app().requestRedraw();
                break;
            }
            default:
                break;
        }
    }
}

void ChrysalisApp::refreshDetailsRaCache(const LibraryEntry* sel) {
    const uint64_t rev = m_ra.revision();
    const std::string key = sel ? sel->key : std::string{};
    if (m_detailsGlobalRa) {
        const int gcnt = m_ra.globalGameCount();
        if (gcnt > 0) m_globalRaGameIdx = std::clamp(m_globalRaGameIdx, 0, gcnt - 1);
        else m_globalRaGameIdx = 0;
        if (m_cachedGlobalRaRev != rev || m_cachedGlobalRaIdx != m_globalRaGameIdx) {
            m_cachedGlobalRaRev = rev;
            m_cachedGlobalRaIdx = m_globalRaGameIdx;
            m_cachedGlobalRaCount = gcnt;
            m_cachedGlobalRaProg = m_ra.getGlobalGame(m_globalRaGameIdx);
        }
    } else {
        if (m_cachedDetailsRaKey != key || m_cachedDetailsRaRev != rev) {
            m_cachedDetailsRaKey = key;
            m_cachedDetailsRaRev = rev;
            m_cachedDetailsRaMatched = false;
            m_cachedDetailsRaProg = {};
            if (sel && sel->kind != EntryKind::Folder) {
                m_cachedDetailsRaProg = m_ra.getProgressForGame(sel->title, sel->platform,
                                                                m_cachedDetailsRaMatched, sel->ticoSystem);
            }
        }
    }
}

void ChrysalisApp::refreshDetailsTrophyCache(const LibraryEntry* sel) {
    const uint64_t rev = m_trophy.revision();
    const uint64_t tid = (sel && entryUsesTrophyNx(*sel)) ? sel->titleId : 0ULL;
    const int gcnt = m_trophy.globalGameCount();
    m_cachedGlobalTrophyCount = gcnt;
    if (m_detailsGlobalTrophy) {
        if (gcnt > 0) m_globalTrophyGameIdx = std::clamp(m_globalTrophyGameIdx, 0, gcnt - 1);
        else m_globalTrophyGameIdx = 0;
        if (m_cachedGlobalTrophyRev != rev || m_cachedGlobalTrophyIdx != m_globalTrophyGameIdx) {
            m_cachedGlobalTrophyRev = rev;
            m_cachedGlobalTrophyIdx = m_globalTrophyGameIdx;
            m_cachedGlobalTrophyProg = m_trophy.getGlobalGame(m_globalTrophyGameIdx);
        }
    } else {
        if (m_cachedDetailsTrophyTid != tid || m_cachedDetailsTrophyRev != rev) {
            m_cachedDetailsTrophyTid = tid;
            m_cachedDetailsTrophyRev = rev;
            m_cachedDetailsTrophyFound = false;
            m_cachedDetailsTrophyProg = {};
            if (tid != 0) {
                m_cachedDetailsTrophyProg = m_trophy.getForTitle(tid, m_cachedDetailsTrophyFound);
            }
        }
    }
}

void ChrysalisApp::syncDockedPresentation(int operationMode) {
    int resolved = operationMode;
    if (resolved >= 0) {
        chrysalis::display::setLiveOperationMode(resolved);
    } else {
        resolved = chrysalis::display::queryLiveOperationMode();
    }
    m_lastOpMode = resolved;
    chrysalis::display::applyScreenFit(resolved);

    const bool isDocked = (resolved == static_cast<int>(AppletOperationMode_Console));
    const bool want1080 = isDocked && m_cfg.docked1080p && app().gpu().is1080pCapable();
    bool changed = app().gpu().setDockedPresentation(want1080);

    const float targetScale = app().gpu().is1080pActive() ? 1.5f : 1.0f;
    changed = m_fonts.title.setRasterScale(targetScale)    || changed;
    changed = m_fonts.heading.setRasterScale(targetScale)  || changed;
    changed = m_fonts.body.setRasterScale(targetScale)     || changed;
    changed = m_fonts.small.setRasterScale(targetScale)    || changed;
    changed = m_fonts.micro.setRasterScale(targetScale)    || changed;
    changed = m_fonts.icons.setRasterScale(targetScale)    || changed;
    changed = m_fonts.swGlyphs.setRasterScale(targetScale) || changed;

    m_sysSet.docked = isDocked;
    m_sysSet.docked1080pCapable = app().gpu().is1080pCapable();
    m_sysSet.docked1080pActive  = app().gpu().is1080pActive();
    if (chrysalisHeapSizeBytes) {
        m_sysSet.heapMiB = static_cast<int>(chrysalisHeapSizeBytes() / (1024u * 1024u));
    }

    if (changed) {
        m_heroBlurCacheValid = false;
        invalidateSettingsRowsCache();
        app().requestRedraw();
    }
}

void ChrysalisApp::launchTrophyNxApp() {
    const std::string nro = m_trophy.nroPath();
    if (nro.empty()) {
        showToast("TrophyNX.nro not found in sdmc:/switch/", 2.6f);
        m_audio.play(SoundId::Back);
        return;
    }
    LibraryEntry tmp{};
    tmp.kind = EntryKind::HomebrewNro;
    tmp.key = "hb:" + nro;
    tmp.title = "TrophyNX";
    tmp.platform = "Homebrew";
    tmp.nroPath = nro;
    launchSelectedEntry(tmp);
}

void ChrysalisApp::openDetailsForSelected(DetailsTab tab, bool globalRa) {
    m_albumScanStarted = true;
    m_album.startScan(); // Always pick up newly captured screenshots/clips in the background!
    if (!m_cfg.raUsername.empty() && !m_cfg.raApiKey.empty() &&
        m_ra.globalGameCount() == 0 && !m_ra.isFetching()) {
        m_ra.refreshUserSummary();
    }
    m_detailsTab = tab;
    m_detailsGlobalActivity = (tab == DetailsTab::ActivityLog &&
                               (!selectedEntry() || selectedEntry()->kind == EntryKind::Folder));
    m_detailsGlobalRa = globalRa;
    m_detailsGlobalTrophy = false;
    m_infoShotIdx = 0;
    m_achFocusIdx = 0;
    m_achScrollRow = 0;
    m_detailsFade = 0.f;
    m_gameManageCursor = 0;
    m_gameManageScroll = 0;
    if (const LibraryEntry* sel = selectedEntry(); sel && sel->kind != EntryKind::Folder) {
        if (entryUsesTrophyNx(*sel)) {
            m_trophy.refreshAsync(m_sys.activeAccountUid());
        }
        m_lib.enrichEntryMetadata(sel->key);
        if (m_cachedSoftInfoKey != sel->key) {
            // Non-blocking async SoftwareStorageInfo query (fixes #234 P1 UI-thread stall!)
            m_cachedSoftInfoKey = sel->key;
            if (!m_lib.pollSoftwareInfo(sel->key, m_cachedSoftInfo)) {
                m_cachedSoftInfo = {};
                m_cachedSoftInfo.location = "Checking...";
                m_lib.requestSoftwareInfoAsync(*sel);
            }
        }
        refreshDetailsRaCache(sel);
        refreshDetailsTrophyCache(sel);
    } else {
        m_cachedSoftInfo = {};
        m_cachedSoftInfoKey.clear();
        refreshDetailsRaCache(nullptr);
        refreshDetailsTrophyCache(nullptr);
    }
    m_screen = ActiveScreen::GameDetails;
    m_audio.play(SoundId::OpenModal);
    triggerHapticTick(0.06f, 12);
}

void ChrysalisApp::openSnapshots(int startIndex, bool fullscreen) {
    // Always trigger a fresh non-blocking Album scan on open so newly taken screenshots/videos appear!
    m_albumScanStarted = true;
    m_album.startScan();
    const int n = m_album.totalCount();
    m_snapshotsReturnToDetails = (m_screen == ActiveScreen::GameDetails && startIndex >= 0);
    if (startIndex >= 0 && startIndex < n) {
        m_snapshotsIndex = startIndex;
    } else {
        m_snapshotsIndex = std::clamp(m_snapshotsIndex, 0, std::max(0, n - 1));
    }
    m_snapshotsFullscreen = fullscreen;
    if (m_snapshotsFullscreen) {
        m_album.prioritizeFullscreen(m_snapshotsIndex);
    }
    m_screen = ActiveScreen::Snapshots;
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::buildDockRenderSlots(draw::DockRenderSlot out[Config::kDockSlotCount]) {
    for (int i = 0; i < Config::kDockSlotCount; ++i) {
        const auto& cfgSlot = m_cfg.dockSlots[i];
        out[i].action = cfgSlot.action;
        out[i].label  = cfgSlot.label;
        out[i].customIcon = nullptr;
        if (cfgSlot.action == DockAction::HomebrewApp && !cfgSlot.nroPath.empty()) {
            const std::string key = "nro:" + cfgSlot.nroPath;
            if (LibraryEntry* ent = m_lib.findMutableByKey(key)) {
                if (ent->iconTex && ent->iconTex->valid()) {
                    out[i].customIcon = ent->iconTex.get();
                } else if (!ent->iconRequested && !ent->iconFailed) {
                    m_lib.requestIcon(*ent);
                }
                if (out[i].label.empty()) {
                    out[i].label = LibraryManager::displayTitle(*ent, m_cfg);
                }
            }
            if (out[i].label.empty()) {
                out[i].label = std::filesystem::path(cfgSlot.nroPath).stem().string();
            }
        }
    }
}

void ChrysalisApp::renderCustomBottomDock(nxui::Renderer& ren, const ChrysalisPalette& pal, int glassTarget) {
    draw::DockRenderSlot slots[Config::kDockSlotCount]{};
    buildDockRenderSlots(slots);
    const bool updateBadge = m_updater.hasUpdateAvailable() || m_updater.isReadyToReboot();
    draw::drawBottomDock(ren, m_dockLayout, m_dockIndex, m_dockFocused,
                         m_cfg.layoutMode, m_cfg.visualMode, pal, m_fonts, glassTarget,
                         &m_dockIcons, updateBadge, slots);
}

void ChrysalisApp::activateDockItem(int idx) {
    if (idx < 0 || idx >= Config::kDockSlotCount) return;
    const DockSlotConfig slot = m_cfg.dockSlots[idx];
    m_audio.play(SoundId::Select);
    triggerHapticTick(0.07f, 14);

    switch (slot.action) {
        case DockAction::Home:
            if (!m_activeFolder.empty() || !m_searchQuery.empty() || m_categoryFilter != CategoryFilter::All) {
                m_activeFolder.clear();
                m_searchQuery.clear();
                m_categoryFilter = CategoryFilter::All;
                m_categoryBarFocused = false;
                rebuildVisibleList(false);
            }
            m_dockFocused = false;
            showToast("All Games", 1.4f);
            break;
        case DockAction::LayoutCycle:
            cycleHomeLayout(1);
            break;
        case DockAction::Snapshots:
            openSnapshots();
            break;
        case DockAction::Eshop: {
            AccountUid uid = m_sys.activeAccountUid();
            if (DaemonBridge::isQLaunchBuild()) {
                if (m_daemon.launchShop(uid)) {
                    m_audio.play(SoundId::Launch);
                    app().requestExit();
                } else {
                    showToast("Failed to open Nintendo eShop", 2.4f);
                }
            } else {
                if (!m_daemon.launchShop(uid)) {
                    showToast("Nintendo eShop requires QLaunch or supported host", 2.6f);
                }
            }
            break;
        }
        case DockAction::Browser: {
            // Configurable Web Browser dock button (Settings -> Web Browser Button):
            // Supports Auto, Chromium NX (39-bit Full-RAM), BrowseNX, NetSurf, Brewser, or Built-in Applet.
            auto launchBuiltinBrowser = [&]() {
                if (DaemonBridge::isQLaunchBuild()) {
                    if (m_daemon.launchWebBrowser("https://www.google.com")) {
                        m_audio.play(SoundId::Launch);
                        app().requestExit();
                    } else {
                        showToast("Failed to open Web Browser", 2.4f);
                    }
                } else {
                    if (!m_daemon.launchWebBrowser("https://www.google.com")) {
                        showToast("Web Browser failed to launch", 2.6f);
                    }
                }
            };

            if (m_cfg.preferredBrowser == BrowserChoice::BuiltinApplet ||
                (m_cfg.preferredBrowser == BrowserChoice::Auto &&
                 DaemonBridge::isQLaunchBuild() && m_daemon.hasSuspendedApp())) {
                launchBuiltinBrowser();
                break;
            }

            namespace fs = std::filesystem;
            std::error_code ec;
            auto findBrowserNro = [&](std::initializer_list<const char*> paths, const char* needle) -> std::string {
                for (const char* cand : paths) {
                    ec.clear();
                    if (fs::is_regular_file(cand, ec)) return cand;
                }
                for (const auto& up : m_lib.allItems()) {
                    if (!up || up->kind != EntryKind::HomebrewNro || up->nroPath.empty()) continue;
                    std::string low = up->title + " " + up->nroPath;
                    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    ec.clear();
                    if (low.find(needle) != std::string::npos && fs::is_regular_file(up->nroPath, ec)) {
                        return up->nroPath;
                    }
                }
                return {};
            };

            auto findChromium = [&]() {
                return findBrowserNro({
                    "sdmc:/switch/chromium-nx/chromium-nx.nro",
                    "sdmc:/switch/chromium-nx.nro",
                }, "chromium-nx");
            };
            auto findNetSurf = [&]() {
                return findBrowserNro({
                    "sdmc:/switch/netsurf/netsurf.nro",
                    "sdmc:/switch/netsurf-switch/netsurf.nro",
                    "sdmc:/switch/netsurf.nro",
                }, "netsurf");
            };
            auto findBrewser = [&]() {
                return findBrowserNro({
                    "sdmc:/switch/brewser/brewser.nro",
                    "sdmc:/switch/brewser.nro",
                }, "brewser");
            };
            auto findBrowseNX = [&]() {
                return findBrowserNro({
                    "sdmc:/switch/BrowseNX/BrowseNX.nro",
                    "sdmc:/switch/BrowseNX.nro",
                }, "browsenx");
            };

            std::string browserPath;
            std::string browserName = "Web Browser";
            std::string missingHint;
            bool browser39Bit = false;

            switch (m_cfg.preferredBrowser) {
                case BrowserChoice::ChromiumNX:
                    browserPath = findChromium();
                    browserName = "Chromium NX";
                    browser39Bit = true;
                    missingHint = "/switch/chromium-nx/chromium-nx.nro";
                    break;
                case BrowserChoice::BrowseNX:
                    browserPath = findBrowseNX();
                    browserName = "BrowseNX";
                    missingHint = "/switch/BrowseNX/BrowseNX.nro";
                    break;
                case BrowserChoice::NetSurf:
                    browserPath = findNetSurf();
                    browserName = "NetSurf";
                    missingHint = "/switch/netsurf/netsurf.nro";
                    break;
                case BrowserChoice::Brewser:
                    browserPath = findBrewser();
                    browserName = "Brewser";
                    missingHint = "/switch/brewser/brewser.nro";
                    break;
                case BrowserChoice::Auto:
                default:
                    if (!(browserPath = findChromium()).empty()) {
                        browserName = "Chromium NX";
                        browser39Bit = true;
                    } else if (!(browserPath = findNetSurf()).empty()) {
                        browserName = "NetSurf";
                    } else if (!(browserPath = findBrewser()).empty()) {
                        browserName = "Brewser";
                    } else if (!(browserPath = findBrowseNX()).empty()) {
                        browserName = "BrowseNX";
                    }
                    break;
            }

            auto findBrowserTitle = [&](const char* needle) -> const LibraryEntry* {
                for (const auto& up : m_lib.allItems()) {
                    if (!up || up->kind != EntryKind::SwitchTitle || up->titleId == 0) continue;
                    std::string low = up->title;
                    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    if (low.find(needle) != std::string::npos) return up.get();
                }
                return nullptr;
            };

            if (browserPath.empty()) {
                // Check if the chosen browser is installed as a Switch forwarder title (NSP)
                const LibraryEntry* fwd = nullptr;
                switch (m_cfg.preferredBrowser) {
                    case BrowserChoice::ChromiumNX: fwd = findBrowserTitle("chromium"); break;
                    case BrowserChoice::BrowseNX:   fwd = findBrowserTitle("browsenx"); break;
                    case BrowserChoice::NetSurf:    fwd = findBrowserTitle("netsurf");  break;
                    case BrowserChoice::Brewser:    fwd = findBrowserTitle("brewser");  break;
                    case BrowserChoice::Auto:
                    default:
                        if (!(fwd = findBrowserTitle("chromium")))
                            if (!(fwd = findBrowserTitle("netsurf")))
                                if (!(fwd = findBrowserTitle("brewser")))
                                    fwd = findBrowserTitle("browsenx");
                        break;
                }
                if (fwd) {
                    launchSelectedEntry(*fwd);
                    break;
                }
                if (m_cfg.preferredBrowser == BrowserChoice::Auto) {
                    launchBuiltinBrowser();
                } else {
                    showToast(browserName + " not found (" + missingHint + ") — change in Settings", 3.0f);
                }
                break;
            }

            if (DaemonBridge::isQLaunchBuild()) {
                const std::string browserKey = "nro:" + browserPath;
                if (m_daemon.suspendedIsHomebrew() && m_daemon.suspendedHomebrewKey() == browserKey) {
                    m_audio.play(SoundId::Launch);
                    if (m_daemon.resumeApplication()) app().requestExit();
                    break;
                }
                std::string argv = "\"" + browserPath + "\"";
                auto doLaunchBrowser = [this, browserPath, argv, browser39Bit, browserName, browserKey]() {
                    m_daemon.recordFullRamLaunch(browserKey, browserName);
                    m_audio.play(SoundId::Launch);
                    if (m_daemon.launchHomebrewWithArgs(browserPath, argv, true, browser39Bit)) {
                        app().requestExit();
                    } else {
                        m_daemon.clearFullRamLaunch();
                        showToast("Failed to launch " + browserName, 2.6f);
                    }
                };
                if (m_daemon.hasSuspendedApp()) {
                    openConfirmModal(
                        "Close Current Software?",
                        suspendedDisplayName() + " is currently suspended. Close it to launch " + browserName + "?",
                        "Close & Start", true, std::move(doLaunchBrowser));
                } else {
                    doLaunchBrowser();
                }
            } else {
                LibraryEntry tmp{};
                tmp.kind = EntryKind::HomebrewNro;
                tmp.title = browserName;
                tmp.nroPath = browserPath;
                launchSelectedEntry(tmp);
            }
            break;
        }
        case DockAction::Music:
            openMusicOverlay();
            break;
        case DockAction::VisualMode:
            cycleVisualMode();
            break;
        case DockAction::Settings:
            openSettings(0);
            break;
        case DockAction::HomebrewApp: {
            if (slot.nroPath.empty()) {
                showToast("No Homebrew app assigned — configure in Dock Editor", 2.6f);
                break;
            }
            const std::string key = "nro:" + slot.nroPath;
            if (const LibraryEntry* existing = m_lib.findByKey(key)) {
                launchSelectedEntry(*existing);
                break;
            }
            std::error_code ec;
            if (!std::filesystem::is_regular_file(slot.nroPath, ec) || ec) {
                showToast("Homebrew app not found on SD — edit in Dock Editor", 2.8f);
                break;
            }
            LibraryEntry tmp{};
            tmp.kind    = EntryKind::HomebrewNro;
            tmp.key     = key;
            tmp.nroPath = slot.nroPath;
            tmp.title   = slot.label.empty()
                ? std::filesystem::path(slot.nroPath).stem().string()
                : slot.label;
            tmp.platform = "Homebrew";
            launchSelectedEntry(tmp);
            break;
        }
        case DockAction::PowerMenu:
            openPowerMenu();
            break;
        case DockAction::PickForMe:
            openPickForMe();
            break;
        case DockAction::ActivityLog:
            openPlaytimeChartModal();
            break;
        case DockAction::QuickDrawer:
            openQuickDrawer();
            break;
        default: break;
    }
}

void ChrysalisApp::onUpdate(float dt) {
    dt = std::clamp(dt, 0.001f, 0.05f);
    m_lastDt = dt;

    // Signal daemon MenuReady right after first boot frame (clears 3-strike counter & restores clocks!)
    if (!m_menuReadySent) {
        m_menuReadySent = true;
        m_daemon.notifyMenuReady();
    }

    // Always process daemon notifications first — even while sleeping so WakeUp wakes us!
    processDaemonNotifications();
#ifdef CHRYSALIS_QLAUNCH
    // Honor daemon-initiated AppletMessage_ExitRequest (e.g., Close Software / shutdown handoff!)
    {
        u32 amMsg = 0;
        while (R_SUCCEEDED(appletGetMessage(&amMsg))) {
            if (amMsg == AppletMessage_ExitRequest) {
                app().requestExit();
                return;
            }
        }
    }
#endif
    if (m_sleeping) return;

    m_time += dt;

    auto& gpu = app().gpu();
    auto& ren = app().renderer();

    // Stop tactile HD Rumble micro-tick & controller tester rumble once their duration completes
    if (m_hapticTimer > 0.f) {
        m_hapticTimer = std::max(0.f, m_hapticTimer - dt);
        if (m_hapticTimer <= 0.f && m_ctrlRumbleTimer <= 0.f) {
            sendTactileVibPulse(0.f);
        }
    }
    if (m_ctrlRumbleTimer > 0.f) {
        m_ctrlRumbleTimer = std::max(0.f, m_ctrlRumbleTimer - dt);
        if (m_ctrlRumbleTimer <= 0.f) {
            triggerTestRumble(-1);
        }
    }

    // Track user idle time for gentle OLED protection dimming (NEVER dims during video playback!)
    const bool hasInputNow = app().input().hasUserActivity();
    if (hasInputNow || m_snapshotsVideoOpen || m_lockScreenOpen) {
        if (m_oledDimAlpha > 0.01f) app().requestRedraw();
        m_idleSeconds = 0.f;
    } else {
        m_idleSeconds += dt;
    }
    const bool shouldOledDim = m_cfg.oledIdleDim && m_idleSeconds > 90.f &&
                               !m_snapshotsVideoOpen && !m_lockScreenOpen &&
                               m_screen == ActiveScreen::Home &&
                               m_overlay == OverlayScreen::None &&
                               !m_settingsOpen && !m_socialOpen && !m_musicOpen;
    const float oledTarget = shouldOledDim ? 0.52f : 0.0f;
    m_oledDimAlpha = expSmooth(m_oledDimAlpha, oledTarget, shouldOledDim ? 2.0f : 16.0f, dt);
    if (m_oledDimAlpha < 0.004f && !shouldOledDim) m_oledDimAlpha = 0.f;

    // Drain completed async utility results cleanly on UI thread
    {
        bool anyUtilReady = false;
        std::lock_guard<std::mutex> lk(m_utilMutex);
        if (m_pendingCacheReady) {
            if (m_pendingCacheGen == m_cacheScanGen) {
                m_sysSet.sgdbCacheBytes = m_pendingCacheBytes;
                m_sysSet.albumBytes = m_pendingAlbumBytes;
                m_sysSet.gamesEstBytes = m_pendingGamesBytes;
                m_sysSet.sgdbCacheScanning = false;
                invalidateSettingsRowsCache();
            }
            m_pendingCacheReady = false;
            anyUtilReady = true;
        }
        if (!m_pendingPingResult.empty()) {
            m_sysSet.pingTestResult = std::move(m_pendingPingResult);
            m_pendingPingResult.clear();
            invalidateSettingsRowsCache();
            anyUtilReady = true;
        }
        if (!m_pendingSdBenchResult.empty()) {
            m_sysSet.sdBenchResult = std::move(m_pendingSdBenchResult);
            m_pendingSdBenchResult.clear();
            invalidateSettingsRowsCache();
            anyUtilReady = true;
        }
        if (!m_pendingUtilToast.empty()) {
            showToast(m_pendingUtilToast, 3.0f);
            m_pendingUtilToast.clear();
            anyUtilReady = true;
        }
        if (anyUtilReady) app().requestRedraw();
    }
    if (m_rescanArtCacheAfterClear) {
        m_artClearRescanTimer = std::max(0.f, m_artClearRescanTimer - dt);
        if (m_artClearRescanTimer <= 0.f && !m_cacheScanBusy.load()) {
            m_rescanArtCacheAfterClear = false;
            startAsyncCacheSizeScan();
        }
    }

    // Poll background software move completion (SD <-> NAND)
    {
        auto mv = m_lib.moveStatus();
        if (mv.finished) {
            showToast(mv.message, 3.2f);
            if (!m_cachedSoftInfoKey.empty()) m_lib.invalidateSoftwareInfo(m_cachedSoftInfoKey);
            m_cachedSoftInfoKey.clear();
            m_lib.clearMoveFinished();
            app().requestRedraw();
        }
    }

    // Poll non-blocking SoftwareStorageInfo while on Game Details
    if (m_screen == ActiveScreen::GameDetails && !m_cachedSoftInfoKey.empty() && !m_cachedSoftInfo.valid) {
        SoftwareStorageInfo readyInfo{};
        if (m_lib.pollSoftwareInfo(m_cachedSoftInfoKey, readyInfo)) {
            m_cachedSoftInfo = std::move(readyInfo);
            app().requestRedraw();
        }
    }

    const bool wantThermal = m_cfg.showSocTempPill ||
                             (m_settingsOpen && m_settingsTab == 6) ||
                             (m_overlay == OverlayScreen::QuickDrawer);
    m_sys.update(dt, m_cfg.use24HourClock, wantThermal);
    {
        const auto& st = m_sys.status();
        if (st.localMinute != m_lastClockMinute || st.batteryPercent != m_lastBatteryPct) {
            m_lastClockMinute = st.localMinute;
            m_lastBatteryPct = st.batteryPercent;
            app().requestRedraw();
        }
    }
    if (m_cfg.autoDayNightTheme) {
        updateAutoDayNightTheme();
    }

    // CardsNX pattern: open audout audio asynchronously after first frames settle
    // (and wait until Lock Screen is dismissed so wake -> [X] resume stays instant!)
    if (!m_audioStartTriggered && !m_sleeping && !m_lockScreenOpen && m_time >= 0.75f) {
        m_audioStartTriggered = true;
        m_audio.startAsync();
    }
    m_ytMusic.update();
    {
        const bool wantSpotifyWatch = (m_musicOpen && m_musicService == 1) ||
                                      (m_overlay == OverlayScreen::QuickDrawer && m_spotify.signedIn());
        const int wantWatchInt = wantSpotifyWatch ? 1 : 0;
        if (wantWatchInt != m_lastSpotifyWatching) {
            m_lastSpotifyWatching = wantWatchInt;
            m_spotify.setWatching(wantSpotifyWatch);
        }
    }
    if (m_spotify.signedIn() || (m_musicOpen && m_musicService == 1)) {
        const uint64_t prevSpRev = m_spotifySnapRev;
        m_spotify.refreshSnapshot(m_spotifySnap, m_spotifySnapRev);
        if (m_spotifySnapRev != prevSpRev) {
            app().requestRedraw();
        }
        img::DecodedImage spCov;
        if (m_spotify.takeDecodedCover(spCov) && spCov.valid()) {
            m_spotifyCoverTex.loadFromPixels(gpu, ren, spCov.rgba.data(), spCov.width, spCov.height);
            app().requestRedraw();
        }
        if (std::string spErr = m_spotify.takeError(); !spErr.empty()) {
            showToast(spErr, 3.0f);
        }
    }
    if (m_spotifyVolPending >= 0) {
        m_spotifyVolSendTimer -= dt;
        if (m_spotifyVolSendTimer <= 0.f) {
            m_spotify.setVolume(m_spotifyVolPending);
            m_spotifyVolPending = -1;
        }
    }
    m_audio.setExternalMusicActive(m_ytMusic.isActive() || m_snapshotsVideoOpen);
    m_audio.update();
    updateConsoleFolderAudio(dt);

    // Play Boot / Wake Chime once audout finishes async initialization & Lock Screen is dismissed
    if (m_bootChimePending && m_audio.isReady() && !m_lockScreenOpen && !m_sleeping) {
        m_bootChimePending = false;
        m_audio.play(SoundId::BootChime);
    }

    // Trigger deferred return-from-game capture once Lock Screen unlocks
    if (m_returnCapPendingOnUnlock && !m_lockScreenOpen) {
        m_returnCapPendingOnUnlock = false;
        beginReturnFromGameCapture();
    }

    // Animate & immediately free transient return-from-game capture texture (0 persistent VRAM!)
    if (m_returnCapTex) {
        m_returnCapTimer = std::max(0.f, m_returnCapTimer - dt);
        if (m_returnCapTimer <= 0.f) {
            clearReturnCaptureTex();
            app().requestRedraw();
        }
    }

    // Live QR Phone Companion events (keys, home wallpaper, lock wallpaper, custom hero/logo)
    pollCompanionEvents();

    // Detect live dock/undock transitions via ICommonStateGetter::GetOperationMode (cmd 5)
    // because libnx's appletGetOperationMode() cache is stale in QLaunch (daemon owns appletMainLoop).
    m_opModePollTimer += dt;
    if (m_opModePollTimer >= 0.35f) {
        m_opModePollTimer = 0.f;
        const int curOpMode = chrysalis::display::queryLiveOperationMode();
        if (curOpMode != m_lastOpMode) {
            syncDockedPresentation(curOpMode);
        }
    }

    // Snapshot selection key BEFORE m_lib.update() may replace/free m_items & m_folders (prevents UAF!)
    std::string prevSelKey;
    bool hadGameSelected = false;
    if (m_movingIcon && !m_moveKey.empty()) {
        hadGameSelected = true;
        prevSelKey = m_moveKey;
    } else if (const LibraryEntry* curSel = selectedEntry()) {
        hadGameSelected = (curSel->kind != EntryKind::Folder);
        if (hadGameSelected) prevSelKey = curSel->key;
    }
    const bool libScanningBefore = m_lib.scanning();
    if (m_lib.update(gpu, ren, 6)) {
        // Clear stale raw pointers immediately before any rebuild!
        m_visible.clear();
        m_folderPeekEntries.clear();
        m_normLibTitles.clear();
        m_cachedFriendPlayingEnt.clear();
        m_cachedSocialUiVer = ~0ULL;
        // On very first boot when seenGiftKeys is empty, seed all currently installed games as seen
        // so ONLY newly installed future games arrive gift-wrapped!
        if (m_cfg.seenGiftKeys.empty() && m_lib.totalSwitchCount() > 0) {
            for (const auto& up : m_lib.allItems()) {
                if (up && up->kind == EntryKind::SwitchTitle) {
                    m_cfg.seenGiftKeys.push_back(up->key);
                    m_cfg.seenGiftSet.insert(up->key);
                }
            }
            m_cfg.save();
        }
        rebuildVisibleList(hadGameSelected, prevSelKey);
        if (m_movingIcon) {
            const LibraryEntry* nowSel = selectedEntry();
            if (!nowSel || nowSel->key != m_moveKey || m_visible.size() <= 1) {
                cancelMoveIcon(true);
            }
        }
        if (m_greetingTimer > 0.f && m_cfg.showGreetingBanner) {
            triggerGreetingBanner();
        }
        app().requestRedraw();
    }

    // #234 P1 Fix: Re-sort m_visible automatically when async pdm:qry stats arrive in MostPlayed mode
    // (always preserving the v1.2.3 currently-playing/suspended game pinned to slot #1!)
    {
        const uint64_t curStatsRev = m_sys.statsRevision();
        if (m_cfg.sortMode == SortMode::MostPlayed && !m_movingIcon &&
            curStatsRev != m_lastMostPlayedStatsRev && !m_visible.empty()) {
            m_lastMostPlayedStatsRev = curStatsRev;
            rebuildVisibleList(true);
            app().requestRedraw();
        }
    }

    m_theme.pumpWallpaperUpload(gpu, ren);
    const bool wallValidNow = (m_theme.wallpaper() != nullptr);
    if (wallValidNow != m_lastThemeWallValid) {
        m_lastThemeWallValid = wallValidNow;
        app().requestRedraw();
    }
    pumpLockWallpaperUpload(gpu, ren);
    m_ra.pumpUploads(gpu, ren, 3);
    m_social.pumpUploads(gpu, ren, 2);
    {
        auto showOtaRebootConfirm = [this](const std::string& ver) {
            openConfirmModal(
                "Chrysalis v" + ver + " Installed!",
                "The update has been verified and safely committed to your microSD card.\n\nReboot now to launch the new version?",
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
        };
        const uint64_t urev = m_updater.revision();
        if (urev != m_lastUpdateRev) {
            m_lastUpdateRev = urev;
            invalidateSettingsRowsCache();
            app().requestRedraw();
            const auto up = m_updater.snapshot();
            if (up.state == UpdateState::UpdateAvailable && !m_updateAvailNotified) {
                m_updateAvailNotified = true;
                showToast("Chrysalis v" + up.latestVersion + " available! Open Settings to update", 4.5f);
                m_audio.play(SoundId::Select);
            } else if (up.state == UpdateState::UpToDate && up.lastCheckManual) {
                showToast("Chrysalis is up to date (v" + up.currentVersion + ")", 2.8f);
            } else if (up.state == UpdateState::Error && !up.errorText.empty()) {
                showToast("Update error: " + up.errorText, 3.6f);
            } else if (up.state == UpdateState::ReadyToReboot && !m_updateRebootPrompted) {
                m_updateRebootPrompted = true;
                m_audio.play(SoundId::Select);
                showToast("Chrysalis v" + up.latestVersion + " installed!", 3.2f);
                if (m_confirmOpen) {
                    m_pendingOtaRebootPrompt = true;
                    m_pendingOtaVersion = up.latestVersion;
                } else {
                    showOtaRebootConfirm(up.latestVersion);
                }
            }
        }
        if (m_pendingOtaRebootPrompt && !m_confirmOpen) {
            m_pendingOtaRebootPrompt = false;
            showOtaRebootConfirm(m_pendingOtaVersion);
        }
    }
    {
        const uint64_t hbrev = m_hbUpdater.revision();
        if (hbrev != m_hbLastRev) {
            m_hbLastRev = hbrev;
            if (m_overlay == OverlayScreen::HbUpdater) {
                m_hbPkgList = m_hbUpdater.packages();
            }
            app().requestRedraw();
        }
    }
    m_discord.update();
    {
        DiscordService::Alert alert;
        if (m_discord.takeAlert(alert)) {
            m_alertHistory.push_front(alert);
            if (m_alertHistory.size() > 12) m_alertHistory.pop_back();
            if (!m_socialOpen || !m_chatOpen || m_activeChannelId != alert.channelId) {
                m_discordAlert = std::move(alert);
                m_discordAlertTimer = 6.5f;
                m_audio.play(SoundId::Select);
                app().requestRedraw();
            }
        }
    }
    // Defer the uninterruptible background caps:a album scan so quick game
    // resumes/launches don't wait 1-3.6s on exit; opening Snapshots or Details
    // still kicks off m_album.startScan() immediately on demand.
    const float albumDelay = m_daemon.hasSuspendedApp() ? 15.0f : 6.0f;
    if (!m_albumScanStarted && m_time >= albumDelay && m_lib.ready()) {
        m_albumScanStarted = true;
        m_album.startScan();
    }
    m_album.pumpUploads(gpu, ren, (m_screen == ActiveScreen::Snapshots) ? 4 : 2);

    // CardsNX 3-texture deko3d ring buffer + in-place uploadTexture() (zero flicker / zero VRAM thrashing!)
    if (m_snapshotsVideoOpen && m_videoPlayer.isOpen()) {
        int vw = 0, vh = 0;
        if (m_videoPlayer.takeFrame(m_videoFrameBuf, vw, vh) && vw > 0 && vh > 0) {
            const bool isFirstFrame = (m_videoTexAt < 0);
            const int ringCap = std::clamp(m_videoRingCap, 1, 3);
            const int nextSlot = (m_videoTexAt < 0) ? 0 : ((m_videoTexAt + 1) % ringCap);
            int usedSlot = nextSlot;
            auto& tex = m_videoTex[nextSlot];
            bool ok = false;
            if (tex && tex->valid() && tex->width() == vw && tex->height() == vh) {
                if (ringCap == 1) {
                    gpu.waitForTextureUploads();
                    gpu.waitIdle();
                }
                ok = gpu.uploadTexture(tex->image(), m_videoFrameBuf.data(),
                                       static_cast<uint32_t>(m_videoFrameBuf.size()),
                                       static_cast<uint32_t>(vw), static_cast<uint32_t>(vh));
            } else {
                auto fresh = std::make_unique<nxui::Texture>();
                ok = fresh->loadFromPixels(gpu, ren, m_videoFrameBuf.data(), vw, vh);
                if (!ok && m_videoTexAt < 0) {
                    // Tight VRAM recovery on first frame: free cached full-res Album shots & reclaim retired GPU blocks.
                    m_album.trimTextures();
                    gpu.waitForTextureUploads();
                    gpu.waitIdle();
                    gpu.pumpRetiredImageMemory(true);
                    ren.reclaimReleasedTextureSlotsAfterIdle();
                    ok = fresh->loadFromPixels(gpu, ren, m_videoFrameBuf.data(), vw, vh);
                }
                if (ok) {
                    tex = std::move(fresh);
                } else if (m_videoTexAt >= 0 && m_videoTex[m_videoTexAt] &&
                           m_videoTex[m_videoTexAt]->valid() &&
                           m_videoTex[m_videoTexAt]->width() == vw &&
                           m_videoTex[m_videoTexAt]->height() == vh) {
                    // VRAM too tight for 3 ring slots (e.g. heavy suspended game): latch ring cap and reuse active slot.
                    if (nextSlot > 0) m_videoRingCap = std::min(m_videoRingCap, nextSlot);
                    gpu.waitForTextureUploads();
                    gpu.waitIdle();
                    usedSlot = m_videoTexAt;
                    ok = gpu.uploadTexture(m_videoTex[usedSlot]->image(), m_videoFrameBuf.data(),
                                           static_cast<uint32_t>(m_videoFrameBuf.size()),
                                           static_cast<uint32_t>(vw), static_cast<uint32_t>(vh));
                }
            }
            if (ok) {
                m_videoTexAt = usedSlot;
                app().requestRedraw();
                if (isFirstFrame) {
                    SteamGridDbClient::logDiag("[video] first frame ok %dx%d slot=%d desc=%d",
                                               vw, vh, usedSlot,
                                               m_videoTex[usedSlot] ? m_videoTex[usedSlot]->descriptorSlot() : -1);
                }
            } else if (isFirstFrame) {
                SteamGridDbClient::logDiag("[video] first frame upload FAIL %dx%d bytes=%u",
                                           vw, vh, static_cast<unsigned>(m_videoFrameBuf.size()));
            }
        }
        if (m_videoPlayer.hasFailed()) {
            const std::string err = m_videoPlayer.lastError();
            SteamGridDbClient::logDiag("[video] decoder failed: %s", err.c_str());
            closeSnapshotsVideo();
            showToast(err.empty() ? "Unable to play video clip" : err, 2.8f);
        }
    }

    if (m_heldDir == 0) {
        auto maintainFont = [](nxui::Font& f) {
            const std::size_t trimBytes = (f.rasterScale() > 1.05f) ? (5120u * 1024u) : (2560u * 1024u);
            if (f.maintenanceRequested() || f.cacheEntryCount() > 148)
                f.trimCache(128, trimBytes);
        };
        maintainFont(m_fonts.title);
        maintainFont(m_fonts.heading);
        maintainFont(m_fonts.body);
        maintainFont(m_fonts.small);
        maintainFont(m_fonts.micro);
        maintainFont(m_fonts.icons);
        maintainFont(m_fonts.swGlyphs);
    }

    m_pillRefreshTimer += dt;
    {
        const DiscordService::State dcSt = m_discord.state();
        const bool dcNow = (dcSt == DiscordService::State::Ready);
        const uint64_t dcVer = m_discord.version();
        if (dcSt != m_cachedDcState || dcNow != m_cachedDcOnline || dcVer != m_cachedDcStoreVer) {
            m_cachedDcState = dcSt;
            m_cachedDcOnline = dcNow;
            m_cachedDcStoreVer = dcVer;
            if (dcNow) {
                m_cachedDcFriends = m_discord.friendsOnline();
                m_cachedDcUnread = std::max(m_discord.unreadDms(), m_discord.dmMentions());
                m_cachedDcAvatarUrl = m_discord.myAvatarUrl();
                m_cachedDcMyStatus = m_discord.myStatus();
            } else {
                m_cachedDcFriends = 0;
                m_cachedDcUnread = 0;
                m_cachedDcAvatarUrl.clear();
                m_cachedDcMyStatus.clear();
            }
            app().requestRedraw();
        }
        if (m_socialOpen) {
            m_socialSnapTimer -= dt;
            if (m_socialSnapTimer <= 0.f) {
                m_socialSnapTimer = 1.0f;
                m_cachedSocialSnap = m_social.snapshot();
            }
        } else {
            m_socialSnapTimer = 0.f;
        }
    }

    // Live FFT spectrum sample (only computed when enabled and an FFT widget is visible!)
    m_fftActive = m_audio.isAudioActive();
    const bool fftVisibleNow = m_cfg.showFftVisualizer && !m_lockScreenOpen &&
                               (m_musicOpen || m_musicSlide > 0.05f ||
                                m_overlay == OverlayScreen::QuickDrawer || m_quickDrawerSlide > 0.05f ||
                                (m_screen == ActiveScreen::Home && m_cfg.showNowPlayingPill));
    if (fftVisibleNow) {
        m_audio.getSpectrum(m_fftBands);
    }

    m_detailsFade = std::min(1.f, m_detailsFade + dt * 5.0f);
    m_settingsSlide = expSmooth(m_settingsSlide, m_settingsOpen ? 1.f : 0.f, 14.f, dt);
    m_socialSlide = expSmooth(m_socialSlide, m_socialOpen ? 1.f : 0.f, 14.f, dt);
    m_chatSlide = expSmooth(m_chatSlide, (m_socialOpen && m_chatOpen) ? 1.f : 0.f, 14.f, dt);
    m_musicSlide = expSmooth(m_musicSlide, m_musicOpen ? 1.f : 0.f, 14.f, dt);
    m_quickDrawerSlide = expSmooth(m_quickDrawerSlide,
                                   (m_overlay == OverlayScreen::QuickDrawer) ? 1.f : 0.f, 16.f, dt);
    m_quickActAnim = expSmooth(m_quickActAnim,
                               (m_overlay == OverlayScreen::QuickActions) ? 1.f : 0.f, 18.f, dt);

    if (m_toastTimer > 0.f) m_toastTimer = std::max(0.f, m_toastTimer - dt);
    if (m_greetingTimer > 0.f) m_greetingTimer = std::max(0.f, m_greetingTimer - dt);
    if (m_discordAlertTimer > 0.f) m_discordAlertTimer = std::max(0.f, m_discordAlertTimer - dt);
    if (m_discordPinShake > 0.f) m_discordPinShake = std::max(0.f, m_discordPinShake - dt);
    if (m_companionEventFlash > 0.f) m_companionEventFlash = std::max(0.f, m_companionEventFlash - dt);
    if (m_rStickZoomCooldown > 0.f) m_rStickZoomCooldown = std::max(0.f, m_rStickZoomCooldown - dt);

    // Exact reverse-Z-order input dispatch — Lock Screen ALWAYS sits on top!
    NavDirs nav = pollNavDirs(dt);
    const bool homeInteractive =
        !m_lockScreenOpen && !m_confirmOpen && !m_discordPinOpen && !m_kbdOpen && !m_ctrlTestOpen &&
        !m_powerMenuOpen && !m_accPickerOpen && !m_artPickerOpen && !m_heroCropOpen &&
        !m_folderPickerOpen && !m_consolePickerOpen && m_overlay == OverlayScreen::None &&
        !m_musicOpen && !m_settingsOpen && !m_socialOpen &&
        !m_snapshotsVideoOpen && m_screen == ActiveScreen::Home;
    if (!homeInteractive) {
        m_holdAActive = false;
        m_holdATimer = 0.f;
        m_touchHoldTileIdx = -1;
        m_touchHoldTimer = 0.f;
        m_moveTouchDragging = false;
    }
    if (m_lockScreenOpen) {
        handleLockScreenInput(dt);
    } else if (m_confirmOpen) {
        handleConfirmInput(nav, dt);
    } else if (m_discordPinOpen) {
        handleDiscordPinInput(nav, dt);
    } else if (m_kbdOpen) {
        handleKeyboardInput(nav, dt);
    } else if (m_ctrlTestOpen) {
        handleControllerTesterInput(dt);
    } else if (m_powerMenuOpen) {
        handlePowerMenuInput(nav);
    } else if (m_accPickerOpen) {
        handleAccountPickerInput(nav);
    } else if (m_artPickerOpen) {
        handleArtPickerInput(nav);
    } else if (m_heroCropOpen) {
        handleHeroCropInput(nav, dt);
    } else if (m_folderPickerOpen) {
        handleFolderPickerInput(nav);
    } else if (m_consolePickerOpen) {
        handleConsolePickerInput(nav);
    } else if (m_overlay != OverlayScreen::None) {
        switch (m_overlay) {
            case OverlayScreen::QuickDrawer:   handleQuickDrawerInput(nav, dt);   break;
            case OverlayScreen::QuickActions:  handleQuickActionsInput(nav);      break;
            case OverlayScreen::Companion:     handleCompanionInput(nav, dt);     break;
            case OverlayScreen::PickForMe:     handlePickForMeInput(nav, dt);     break;
            case OverlayScreen::Sysmodules:    handleSysmodulesInput(nav, dt);    break;
            case OverlayScreen::HbUpdater:     handleHbUpdaterInput(nav, dt);     break;
            case OverlayScreen::Backups:       handleBackupsInput(nav, dt);       break;
            case OverlayScreen::PlaytimeChart: handlePlaytimeChartInput(nav, dt); break;
            case OverlayScreen::DockEditor:    handleDockEditorInput(nav, dt);    break;
            case OverlayScreen::SetupWizard:   handleSetupWizardInput(nav, dt);   break;
            default: m_overlay = OverlayScreen::None; break;
        }
    } else if (m_musicOpen) {
        handleMusicInput(nav, dt);
    } else if (m_settingsOpen) {
        handleSettingsInput(nav, dt);
    } else if (m_socialOpen) {
        handleSocialInput(nav, dt);
    } else if (m_snapshotsVideoOpen) {
        handleSnapshotsVideoInput(dt);
    } else if (m_screen == ActiveScreen::Home) {
        handleHomeInput(nav, dt);
    } else if (m_screen == ActiveScreen::GameDetails) {
        handleDetailsInput(nav, dt);
    } else if (m_screen == ActiveScreen::Snapshots) {
        handleSnapshotsInput(nav, dt);
    }

    // Spring-physics tile pop (underdamped: zeta=0.72, omega=22) + specular gloss gleam on focus change!
    if (m_selectedIndex != m_springLastIdx) {
        m_springLastIdx = m_selectedIndex;
        m_tileSpringVal = 0.35f;
        m_tileSpringVel = 4.6f;
        m_tileGleamTimer = 0.26f;
    }
    if (m_tileGleamTimer > 0.f) {
        m_tileGleamTimer = std::max(0.f, m_tileGleamTimer - dt);
    }
    if (m_activeFolder != m_lastTrackedFolder) {
        m_folderTransEntering = !m_activeFolder.empty();
        m_folderTransAnim = 0.f;
        m_lastTrackedFolder = m_activeFolder;
    }
    if (m_folderTransAnim < 1.f) {
        m_folderTransAnim = std::min(1.f, m_folderTransAnim + dt * 5.8f);
    }
    {
        constexpr float kZeta = 0.72f;
        constexpr float kOmega = 22.f;
        const float disp = m_tileSpringVal - 1.f;
        const float acc = -2.f * kZeta * kOmega * m_tileSpringVel - kOmega * kOmega * disp;
        m_tileSpringVel += acc * dt;
        m_tileSpringVal += m_tileSpringVel * dt;
        if (std::abs(m_tileSpringVal - 1.f) < 0.0005f && std::abs(m_tileSpringVel) < 0.005f) {
            m_tileSpringVal = 1.f;
            m_tileSpringVel = 0.f;
        }
    }
    // V1-L05: Compute HOME scroll targets AFTER input dispatch and smooth on the SAME frame!
    updateHomeScrollTargets();
    m_scrollX     = expSmooth(m_scrollX,     m_targetScrollX,     12.f, dt);
    m_gridScrollY = expSmooth(m_gridScrollY, m_targetGridScrollY, 12.f, dt);
    m_cinemaScroll = expSmooth(m_cinemaScroll, m_cinemaTarget,    12.f, dt);
    m_deckScrollX = expSmooth(m_deckScrollX, m_deckTargetScrollX, 12.f, dt);

    // V1-H21 & V1-H08: Dispatch shelf/grid icon + folder peek + CinemaCover requests ONLY when
    // cursor, visible list revision, layout, or active screen changes — zero 60 FPS lock churn!
    {
        const int totalVis = static_cast<int>(m_visible.size());
        if (totalVis > 0) {
            const int center = std::clamp(m_selectedIndex, 0, totalVis - 1);
            if (center != m_lastWinCenter || m_visibleRev != m_lastWinVisRev ||
                m_cfg.layoutMode != m_lastWinLayout || m_screen != m_lastWinScreen) {
                m_lastWinCenter = center;
                m_lastWinVisRev = m_visibleRev;
                m_lastWinLayout = m_cfg.layoutMode;
                m_lastWinScreen = m_screen;

                const bool tightHeap =
                    (gpu.imageMemoryBudget() <= 28u * 1024u * 1024u) ||
                    (chrysalisHeapSizeBytes && chrysalisHeapSizeBytes() > 0 &&
                     chrysalisHeapSizeBytes() < 128u * 1024u * 1024u);
                const int iconRadius  = tightHeap ? 8 : 16;
                const int coverRadius = tightHeap ? 4 : 6;
                const bool wantCovers = (m_screen == ActiveScreen::Home &&
                                         m_cfg.layoutMode == HomeLayoutMode::CinemaCovers);

                auto requestAt = [&](int idx, bool reqCover) {
                    LibraryEntry* ent = m_visible[idx];
                    if (!ent) return;
                    if (ent->kind == EntryKind::Folder) {
                        if (m_cfg.folderPeekIcons && !ent->folderId.empty()) {
                            if (auto fit = m_folderPeekEntries.find(ent->folderId);
                                fit != m_folderPeekEntries.end()) {
                                for (LibraryEntry* pe : fit->second) {
                                    if (pe) m_lib.requestIcon(*pe);
                                }
                            }
                        }
                    } else {
                        m_lib.requestIcon(*ent);
                        if (reqCover) {
                            m_sgdb.requestCover(ArtRequest::fromEntry(*ent));
                        }
                    }
                };

                requestAt(center, wantCovers);
                for (int d = 1; d <= iconRadius; ++d) {
                    if (center + d < totalVis) {
                        requestAt(center + d, wantCovers && d <= coverRadius);
                    }
                    if (center - d >= 0) {
                        requestAt(center - d, wantCovers && d <= coverRadius);
                    }
                }
            }
        }
    }

    // Sync Hero+Logo+Cover focus & upload AFTER input dispatch using full ArtRequest::fromEntry(e)!
    const bool heroVisible = (m_screen == ActiveScreen::GameDetails)
                          || (m_cfg.layoutMode == HomeLayoutMode::HeroShelf)
                          || (m_cfg.layoutMode == HomeLayoutMode::CinemaCovers)
                          || (m_cfg.layoutMode == HomeLayoutMode::DeckStage)
                          || m_theme.palette().useLiquidGlass
                          || (m_cfg.adaptiveAccentGlow && m_cfg.accentPreset == 5)
                          || m_lockScreenOpen;
    m_sgdb.setCoverPreloadEnabled(m_cfg.layoutMode == HomeLayoutMode::CinemaCovers);
    m_sgdb.setArtPickerActive(m_artPickerOpen);
    m_sgdb.setPreloadPaused(!heroVisible || m_heldDir != 0 || !m_lib.ready() ||
                            m_settingsOpen || m_socialOpen || m_musicOpen ||
                            m_artPickerOpen || m_overlay != OverlayScreen::None);

    // Trigger full-library background auto-cache immediately once library is ready on HOME entry,
    // and automatically re-trigger whenever libraries are rescanned (Settings / AppRecordsChanged)!
    {
        const bool libReadyNow = m_lib.ready();
        if (libReadyNow && !m_wasLibReady) {
            m_autoArtCacheTriggered = false;
        }
        if (m_wasLibScanning && !libScanningBefore && libReadyNow) {
            if (!m_initialScanFinished) {
                m_initialScanFinished = true;
                // If Stage 2 added Tico ROMs / extra titles after Stage 1A first fired, re-trigger with full list!
                if (m_autoArtCacheTriggered && m_lib.allArtTargets().size() != m_lastAutoCacheTargets) {
                    m_autoArtCacheTriggered = false;
                }
            } else {
                // Subsequent Rescan Libraries completed -> re-trigger full-library auto-cache cleanly!
                m_autoArtCacheTriggered = false;
            }
        }
        m_wasLibReady = libReadyNow;
        m_wasLibScanning = libScanningBefore || m_lib.scanning();

        const bool deferAutoCacheForLowRamGame =
            m_daemon.hasSuspendedApp() &&
            chrysalisHeapSizeBytes && chrysalisHeapSizeBytes() > 0 &&
            chrysalisHeapSizeBytes() < 192u * 1024u * 1024u;
        if (libReadyNow && !m_autoArtCacheTriggered && !m_safeModeRecovery &&
            !deferAutoCacheForLowRamGame &&
            (!m_cfg.sgdbApiKey.empty() || m_cfg.zeroKeyArtFallback || m_cfg.autoFetchSgdb)) {
            m_autoArtCacheTriggered = true;
            auto targets = m_lib.allArtTargets();
            m_lastAutoCacheTargets = targets.size();
            if (!targets.empty()) {
                m_sgdb.startAutoLibraryCache(std::move(targets));
            }
        }
    }

    constexpr size_t kMaxPreloadNeighbors = 36;
    if (heroVisible) {
        if (const LibraryEntry* sel = selectedEntry(); sel && sel->kind != EntryKind::Folder) {
            if (sel->key != m_lastArtKey) {
                m_lastArtKey = sel->key;
                m_sgdb.setFocused(ArtRequest::fromEntry(*sel));
                if (m_companion.isRunning()) {
                    m_companion.setActiveGame(sel->key, sel->titleId,
                                              LibraryManager::displayTitle(*sel, m_cfg));
                }
                std::vector<ArtRequest> neighbors;
                const int total = static_cast<int>(m_visible.size());
                neighbors.reserve(std::min<size_t>(static_cast<size_t>(total), kMaxPreloadNeighbors));
                for (int dist = 1; dist < total && neighbors.size() < kMaxPreloadNeighbors; ++dist) {
                    for (int dir : {1, -1}) {
                        const int ni = m_selectedIndex + dir * dist;
                        if (ni < 0 || ni >= total) continue;
                        const LibraryEntry* nb = m_visible[ni];
                        if (!nb || nb->kind == EntryKind::Folder || nb->key.empty()) continue;
                        neighbors.push_back(ArtRequest::fromEntry(*nb));
                        if (neighbors.size() >= kMaxPreloadNeighbors) break;
                    }
                }
                m_sgdb.setPreloadNeighbors(std::move(neighbors));
                m_neighborsSeeded = true;
            }
        } else if (!m_lastArtKey.empty()) {
            m_lastArtKey.clear();
            m_sgdb.clearFocus();
        }
        if (!m_neighborsSeeded && !m_visible.empty()) {
            std::vector<ArtRequest> allArt;
            const int total = static_cast<int>(m_visible.size());
            allArt.reserve(std::min<size_t>(static_cast<size_t>(total), kMaxPreloadNeighbors));
            for (int i = 0; i < total && allArt.size() < kMaxPreloadNeighbors; ++i) {
                const LibraryEntry* nb = m_visible[i];
                if (!nb || nb->kind == EntryKind::Folder || nb->key.empty()) continue;
                allArt.push_back(ArtRequest::fromEntry(*nb));
            }
            if (!allArt.empty()) m_sgdb.setPreloadNeighbors(std::move(allArt));
            m_neighborsSeeded = true;
        }
    } else if (!m_lastArtKey.empty()) {
        m_lastArtKey.clear();
        m_sgdb.clearFocus();
        m_sgdb.setPreloadNeighbors({});
        m_neighborsSeeded = false;
    }
    m_sgdb.update(dt, gpu, ren);
    for (const auto& iconKey : m_sgdb.takeAppliedIconKeys()) {
        m_lib.reloadIconForKey(iconKey);
        if (iconKey == m_artKey) {
            m_artHasCustomTileIcon = true;
        }
        ++m_heroReloadGen;
        m_heroBlurCacheValid = false;
        showToast("Applied new Tile Cover!", 2.2f);
    }

    // Wake Deep Idle immediately whenever background art, extracted accent, or Art Studio thumbs arrive!
    {
        const uint64_t accVer = m_sgdb.accentVersion();
        const uint64_t tVer = m_sgdb.thumbVersion();
        const bool heroPendNow = m_sgdb.isFocusedArtPending();
        if (accVer != m_lastAccentVer || (m_lastHeroPending && !heroPendNow)) {
            m_lastAccentVer = accVer;
            app().requestRedraw();
        }
        if (tVer != m_lastThumbVer) {
            m_lastThumbVer = tVer;
            app().requestRedraw();
        }
        const uint64_t cVer = m_sgdb.candidateVersion();
        if (cVer != m_lastCandVer) {
            m_lastCandVer = cVer;
            app().requestRedraw();
        }
        m_lastHeroPending = heroPendNow;

        const auto pp = m_sgdb.preloadProgress();
        if (pp.active != m_lastPreloadActive ||
            (pp.active && (pp.loaded != m_lastPreloadDone || pp.total != m_lastPreloadTotal))) {
            m_lastPreloadActive = pp.active;
            m_lastPreloadDone = pp.loaded;
            m_lastPreloadTotal = pp.total;
            app().requestRedraw();
        }

        const auto bulkSt = m_sgdb.bulkStatus();
        static bool s_lastBulkAct = false;
        static int s_lastBulkDone = -1;
        static int s_lastBulkDl = -1;
        if (bulkSt.active != s_lastBulkAct ||
            (bulkSt.active && (bulkSt.done != s_lastBulkDone || bulkSt.downloaded != s_lastBulkDl))) {
            s_lastBulkAct = bulkSt.active;
            s_lastBulkDone = bulkSt.done;
            s_lastBulkDl = bulkSt.downloaded;
            app().requestRedraw();
        }
    }

    // Smoothly breathe dynamic accent color + 6 presets every frame!
    updateDynamicAccent(dt);

    // Refresh stat pills & details RA/TrophyNX cache AFTER input so Hero pills match the newly selected game on Frame 0!
    {
        const std::string curAccHex = m_sys.activeAccountUidHex();
        if (curAccHex != m_lastTrophyAccountHex) {
            m_lastTrophyAccountHex = curAccHex;
            m_trophy.refreshAsync(m_sys.activeAccountUid());
        }
        const LibraryEntry* sel = selectedEntry();
        const std::string curKey = sel ? sel->key : std::string{};
        const uint64_t stRev = m_sys.statsRevision();
        const uint64_t raRev = m_ra.revision();
        const uint64_t trRev = m_trophy.revision();
        if (curKey != m_cachedPillKey || stRev != m_cachedStatsRev ||
            raRev != m_cachedPillRaRev || trRev != m_cachedPillTrophyRev) {
            m_cachedPillKey = curKey;
            m_cachedStatsRev = stRev;
            m_cachedPillRaRev = raRev;
            m_cachedPillTrophyRev = trRev;
            m_pillRefreshTimer = 0.f;
            m_cachedRaPoints = m_ra.totalPoints() + m_trophy.totalPoints(); // Atomic reads, zero locks!
            m_cachedSelRaMatched = false;
            m_cachedSelRaUnlocked = 0;
            m_cachedSelRaTotal = 0;
            m_cachedSelPlaySec = 0;
            m_cachedSelLaunches = 0;
            if (sel && sel->kind != EntryKind::Folder) {
                if (entryUsesTrophyNx(*sel)) {
                    bool found = false;
                    auto tprog = m_trophy.getForTitle(sel->titleId, found);
                    m_cachedSelRaMatched = found && tprog.numTotal > 0;
                    m_cachedSelRaUnlocked = tprog.numUnlocked;
                    m_cachedSelRaTotal = tprog.numTotal;
                } else {
                    bool matched = false;
                    auto prog = m_ra.getProgressForGame(sel->title, sel->platform, matched, sel->ticoSystem);
                    m_cachedSelRaMatched = matched && prog.numTotal > 0;
                    m_cachedSelRaUnlocked = prog.numUnlocked;
                    m_cachedSelRaTotal = prog.numTotal;
                }
                if (sel->titleId != 0) {
                    auto st = m_sys.getGameActivity(sel->titleId);
                    m_cachedSelPlaySec = st.totalPlaySec;
                    m_cachedSelLaunches = st.timesPlayed;
                } else if (sel->kind == EntryKind::TicoRom) {
                    auto st = m_sys.getTicoActivity(sel->key);
                    m_cachedSelPlaySec = st.totalPlaySec;
                    m_cachedSelLaunches = st.timesPlayed;
                }
            }
            app().requestRedraw();
        }
    }

    if (m_screen == ActiveScreen::GameDetails) {
        const LibraryEntry* sel = selectedEntry();
        refreshDetailsRaCache(sel);
        refreshDetailsTrophyCache(sel);
    }
}

void ChrysalisApp::handleHomeInput(const NavDirs& nav, float dt) {
    auto& in = app().input();
    const int gridCols = activeGridCols(m_cfg);
    const bool showCatBar = m_cfg.showCategoryPills && m_activeFolder.empty() &&
                            m_searchQuery.empty() && !m_movingIcon;

    float clipTop = 82.f;
    float clipBot = 636.f;
    if (m_cfg.layoutMode == HomeLayoutMode::HeroShelf) {
        clipTop = (m_cfg.shelfRows == 2) ? 404.f : 448.f;
        clipBot = kScreenH - 68.f;
    } else if (m_cfg.layoutMode == HomeLayoutMode::FullGrid) {
        clipTop = showCatBar ? 108.f : 82.f;
        clipBot = 636.f;
    } else if (m_cfg.layoutMode == HomeLayoutMode::CinemaCovers) {
        clipTop = 104.f;
        clipBot = 520.f;
    } else if (m_cfg.layoutMode == HomeLayoutMode::DeckStage) {
        const float railY = showCatBar ? 106.f : 76.f;
        clipTop = railY - 14.f;
        clipBot = railY + 132.f;
    }

    auto playMoveForIndex = [&](int idx) {
        float normX = 0.5f;
        if (idx >= 0 && idx < static_cast<int>(m_tileHitRects.size()) && m_tileHitRects[idx].width > 1.f) {
            normX = std::clamp(m_tileHitRects[idx].center().x / kScreenW, 0.f, 1.f);
        } else if (m_cfg.layoutMode == HomeLayoutMode::FullGrid && gridCols > 1) {
            normX = static_cast<float>(idx % gridCols) / static_cast<float>(gridCols - 1);
        }
        m_audio.playMovePan(normX);
    };

    // ── Interactive Icon Move Mode ───────────────────────────────────────────
    if (m_movingIcon) {
        const int count = static_cast<int>(m_visible.size());
        if (count <= 1) {
            cancelMoveIcon(true);
            return;
        }
        m_moveTouchCooldown = std::max(0.f, m_moveTouchCooldown - dt);
        if (m_moveWaitARelease && !in.isHeld(nxui::Button::A)) {
            m_moveWaitARelease = false;
        }

        if (in.isDown(nxui::Button::B)) {
            cancelMoveIcon(false);
            return;
        }
        if (!m_moveWaitARelease && in.isDown(nxui::Button::A)) {
            commitMoveIcon();
            return;
        }

        // Fast page jumps with L / R while carrying an icon
        const int jumpStep = (m_cfg.layoutMode == HomeLayoutMode::FullGrid)
            ? (gridCols * 2)
            : ((m_cfg.layoutMode == HomeLayoutMode::HeroShelf && m_cfg.shelfRows == 2) ? 6 : 5);
        if (in.isDown(nxui::Button::L)) {
            moveSelectedIconTo(std::max(0, m_selectedIndex - jumpStep));
            return;
        }
        if (in.isDown(nxui::Button::R)) {
            moveSelectedIconTo(std::min(count - 1, m_selectedIndex + jumpStep));
            return;
        }

        // D-Pad / Stick directional reordering (layout-aware across all 4 layouts)
        int targetIdx = -1;
        if (m_cfg.layoutMode == HomeLayoutMode::HeroShelf) {
            if (m_cfg.shelfRows == 1) {
                if (nav.left && m_selectedIndex > 0) targetIdx = m_selectedIndex - 1;
                else if (nav.right && m_selectedIndex + 1 < count) targetIdx = m_selectedIndex + 1;
            } else {
                if (nav.left && m_selectedIndex - 2 >= 0) {
                    targetIdx = m_selectedIndex - 2;
                } else if (nav.right) {
                    if (m_selectedIndex + 2 < count) targetIdx = m_selectedIndex + 2;
                    else if (m_selectedIndex + 1 < count && (m_selectedIndex % 2) == 1) targetIdx = count - 1;
                } else if (nav.up && (m_selectedIndex % 2) == 1) {
                    targetIdx = m_selectedIndex - 1;
                } else if (nav.down && (m_selectedIndex % 2) == 0 && m_selectedIndex + 1 < count) {
                    targetIdx = m_selectedIndex + 1;
                }
            }
        } else if (m_cfg.layoutMode == HomeLayoutMode::FullGrid) {
            if (nav.left && m_selectedIndex > 0) {
                targetIdx = m_selectedIndex - 1;
            } else if (nav.right && m_selectedIndex + 1 < count) {
                targetIdx = m_selectedIndex + 1;
            } else if (nav.up && m_selectedIndex - gridCols >= 0) {
                targetIdx = m_selectedIndex - gridCols;
            } else if (nav.down) {
                if (m_selectedIndex + gridCols < count) targetIdx = m_selectedIndex + gridCols;
                else if ((m_selectedIndex / gridCols) < ((count - 1) / gridCols)) targetIdx = count - 1;
            }
        } else {
            // CinemaCovers & DeckStage: linear horizontal strip
            if (nav.left && m_selectedIndex > 0) targetIdx = m_selectedIndex - 1;
            else if (nav.right && m_selectedIndex + 1 < count) targetIdx = m_selectedIndex + 1;
        }
        if (targetIdx >= 0 && targetIdx != m_selectedIndex) {
            moveSelectedIconTo(targetIdx);
            return;
        }

        // Touch drag-to-reorder AND tap-to-place while in Move Mode
        if (m_moveTouchDragging) {
            if (in.isTouching()) {
                const float tx = in.touchX();
                const float ty = in.touchY();
                if (m_moveTouchCooldown <= 0.f && ty >= clipTop - 16.f && ty <= clipBot + 16.f) {
                    bool moved = false;
                    if (m_cfg.layoutMode == HomeLayoutMode::FullGrid) {
                        if (ty < clipTop + 36.f && m_selectedIndex >= gridCols) {
                            moveSelectedIconTo(m_selectedIndex - gridCols);
                            m_moveTouchDragged = true;
                            m_moveTouchCooldown = 0.22f;
                            moved = true;
                        } else if (ty > clipBot - 36.f && m_selectedIndex + gridCols < count) {
                            moveSelectedIconTo(m_selectedIndex + gridCols);
                            m_moveTouchDragged = true;
                            m_moveTouchCooldown = 0.22f;
                            moved = true;
                        }
                    } else {
                        const int step = (m_cfg.layoutMode == HomeLayoutMode::HeroShelf && m_cfg.shelfRows == 2) ? 2 : 1;
                        if (tx < 68.f && m_selectedIndex >= step) {
                            moveSelectedIconTo(m_selectedIndex - step);
                            m_moveTouchDragged = true;
                            m_moveTouchCooldown = 0.22f;
                            moved = true;
                        } else if (tx > kScreenW - 68.f && m_selectedIndex + step < count) {
                            moveSelectedIconTo(m_selectedIndex + step);
                            m_moveTouchDragged = true;
                            m_moveTouchCooldown = 0.22f;
                            moved = true;
                        }
                    }
                    if (!moved) {
                        for (int i = 0; i < static_cast<int>(m_tileHitRects.size()) && i < count; ++i) {
                            if (i == m_selectedIndex) continue;
                            const auto& r = m_tileHitRects[i];
                            if (r.right() <= 0.f || r.x >= kScreenW || r.bottom() <= clipTop || r.y >= clipBot)
                                continue;
                            if (r.shrunk(4.f).contains(tx, ty)) {
                                moveSelectedIconTo(i);
                                m_moveTouchDragged = true;
                                m_moveTouchCooldown = 0.08f;
                                break;
                            }
                        }
                    }
                }
            } else {
                m_moveTouchDragging = false;
                if (m_moveTouchDragged) {
                    commitMoveIcon();
                }
            }
            return;
        }

        // Start a fresh drag if finger touches down directly on the currently lifted tile
        if (in.touchDown() && m_selectedIndex >= 0 &&
            m_selectedIndex < static_cast<int>(m_tileHitRects.size()) &&
            m_tileHitRects[m_selectedIndex].expanded(10.f).contains(in.touchX(), in.touchY())) {
            m_moveTouchDragging = true;
            m_moveTouchDragged = false;
            return;
        }

        // Quick tap on Done / Cancel banner buttons OR tap any slot to move there (tap lifted tile to place!)
        if (in.touchUp() && in.touchDuration() < 0.35f &&
            std::abs(in.touchDeltaX()) < 22.f && std::abs(in.touchDeltaY()) < 22.f) {
            const float tx = in.touchX();
            const float ty = in.touchY();
            if (m_moveDoneRect.expanded(4.f).contains(tx, ty)) {
                commitMoveIcon();
                return;
            }
            if (m_moveCancelRect.expanded(4.f).contains(tx, ty)) {
                cancelMoveIcon(false);
                return;
            }
            if (ty >= clipTop && ty <= clipBot) {
                for (int i = 0; i < static_cast<int>(m_tileHitRects.size()) && i < count; ++i) {
                    const auto& r = m_tileHitRects[i];
                    if (r.right() <= 0.f || r.x >= kScreenW || r.bottom() <= clipTop || r.y >= clipBot)
                        continue;
                    if (r.contains(tx, ty)) {
                        if (i == m_selectedIndex) commitMoveIcon();
                        else moveSelectedIconTo(i);
                        return;
                    }
                }
            }
        }
        return;
    }

    auto resetHoldState = [&]() {
        m_holdAActive = false;
        m_holdATimer = 0.f;
        m_touchHoldTileIdx = -1;
        m_touchHoldTimer = 0.f;
    };

    // ── Full Grid 3DS-Style Live Zoom via Right Stick Up/Down ────────────────
    if (m_cfg.layoutMode == HomeLayoutMode::FullGrid && !m_dockFocused && m_rStickZoomCooldown <= 0.f) {
        const float rsy = in.rightStickY();
        if (rsy > 0.65f && m_cfg.gridColumns > 4) {
            applyGridColumns(m_cfg.gridColumns - 1);
            m_rStickZoomCooldown = 0.28f;
            return;
        }
        if (rsy < -0.65f && m_cfg.gridColumns < 7) {
            applyGridColumns(m_cfg.gridColumns + 1);
            m_rStickZoomCooldown = 0.28f;
            return;
        }
    }

    // [R] -> Quick Control Center Slide-Out Drawer!
    if (in.isDown(nxui::Button::R)) {
        resetHoldState();
        openQuickDrawer();
        return;
    }
    if (in.isDown(nxui::Button::Plus)) {
        resetHoldState();
        openPowerMenu();
        return;
    }
    // [-] -> Instant Game Quick-Actions Popover on any focused game tile (Sort cycle on folders/empty)
    if (in.isDown(nxui::Button::Minus)) {
        resetHoldState();
        if (const LibraryEntry* sel = selectedEntry(); sel && sel->kind != EntryKind::Folder && !m_dockFocused) {
            openQuickActionsForSelected();
        } else {
            cycleSortMode();
        }
        return;
    }
    if (in.isDown(nxui::Button::LStick)) {
        resetHoldState();
        m_dockFocused = false;
        m_categoryBarFocused = false;
        // Clicking L3 while a search filter is active clears it immediately!
        if (!m_searchQuery.empty()) {
            m_searchQuery.clear();
            rebuildVisibleList(false);
            m_targetScrollX = 0.f;
            m_targetGridScrollY = 0.f;
            m_deckTargetScrollX = 0.f;
            showToast("Search cleared", 1.5f);
            m_audio.play(SoundId::Back);
            return;
        }
        openKeyboard("Search Library", [this](const std::string& q) {
            m_searchQuery = q;
            rebuildVisibleList(false);
            m_targetScrollX = 0.f;
            m_targetGridScrollY = 0.f;
            m_deckTargetScrollX = 0.f;
            if (!q.empty()) showToast("Filtered: \"" + q + "\" (" + std::to_string(m_visible.size()) + ")", 2.0f);
            else showToast("Search cleared", 1.5f);
        }, true);
        return;
    }
    if (in.isDown(nxui::Button::X)) {
        resetHoldState();
        // If focused title is currently suspended in QLaunch, offer Close Software cleanly!
        if (const LibraryEntry* sel = selectedEntry(); sel && isEntrySuspended(*sel)) {
            std::string disp = LibraryManager::displayTitle(*sel, m_cfg);
            openConfirmModal(
                "Close Suspended Software?",
                "Terminate " + disp + "? Any unsaved progress will be lost.",
                "Close Software", true,
                [this]() {
                    if (m_daemon.terminateApplication(false)) {
                        showToast("Closing software...", 2.0f);
                        app().requestExit();
                    } else {
                        showToast("Failed to close software", 2.4f);
                    }
                });
            return;
        }
        m_audio.play(SoundId::Select);
        triggerHapticTick(0.07f, 14);
        cycleHomeLayout(1);
        return;
    }
    if (in.isDown(nxui::Button::Y)) {
        resetHoldState();
        openDetailsForSelected(DetailsTab::Info, false);
        return;
    }
    // [L] -> Always open Discord Social Drawer (jump to alert if active; categories stay on D-Up / touch)
    if (in.isDown(nxui::Button::L)) {
        resetHoldState();
        openSocialDrawer(m_discordAlertTimer > 0.f);
        return;
    }
    // [ZL] / [ZR] -> Fast Page-Skip (5 tiles / 1 page) OR legacy Theme / Snapshots when zlZrPageSkip is false
    if (in.isDown(nxui::Button::ZL)) {
        resetHoldState();
        if (m_cfg.zlZrPageSkip && !m_dockFocused && !m_visible.empty()) {
            const int step = (m_cfg.layoutMode == HomeLayoutMode::FullGrid)
                ? (gridCols * 3)
                : ((m_cfg.layoutMode == HomeLayoutMode::HeroShelf && m_cfg.shelfRows == 2) ? 10 : 5);
            const int next = std::max(0, m_selectedIndex - step);
            if (next != m_selectedIndex) {
                m_selectedIndex = next;
                m_audio.play(SoundId::PageSkip);
                triggerHapticTick(0.06f, 12);
            }
        } else if (!m_cfg.zlZrPageSkip) {
            cycleVisualMode();
            m_audio.play(SoundId::Tab);
        }
        return;
    }
    if (in.isDown(nxui::Button::ZR)) {
        resetHoldState();
        if (m_cfg.zlZrPageSkip && !m_dockFocused && !m_visible.empty()) {
            const int count = static_cast<int>(m_visible.size());
            const int step = (m_cfg.layoutMode == HomeLayoutMode::FullGrid)
                ? (gridCols * 3)
                : ((m_cfg.layoutMode == HomeLayoutMode::HeroShelf && m_cfg.shelfRows == 2) ? 10 : 5);
            const int next = std::min(count - 1, m_selectedIndex + step);
            if (next != m_selectedIndex) {
                m_selectedIndex = next;
                m_audio.play(SoundId::PageSkip);
                triggerHapticTick(0.06f, 12);
            }
        } else if (!m_cfg.zlZrPageSkip) {
            openSnapshots();
        }
        return;
    }
    if (in.isDown(nxui::Button::RStick)) {
        resetHoldState();
        if (m_ytMusic.isActive()) {
            m_ytMusic.next();
            showToast("YouTube Music: Next track", 1.8f);
        } else {
            std::string track = m_audio.nextTrack();
            if (!track.empty()) showToast("Now Playing: " + track, 2.0f);
        }
        triggerHapticTick(0.05f, 10);
        return;
    }

    // Touch long-press (0.35s) on any tile lifts it directly into Move + Drag Mode!
    if (in.touchDown()) {
        m_touchHoldTileIdx = -1;
        m_touchHoldTimer = 0.f;
        const float tx = in.touchX();
        const float ty = in.touchY();
        if (m_searchQuery.empty() && m_categoryFilter == CategoryFilter::All &&
            m_visible.size() > 1 && ty >= clipTop && ty <= clipBot) {
            for (int i = 0; i < static_cast<int>(m_tileHitRects.size()) && i < static_cast<int>(m_visible.size()); ++i) {
                const auto& r = m_tileHitRects[i];
                if (r.right() <= 0.f || r.x >= kScreenW || r.bottom() <= clipTop || r.y >= clipBot)
                    continue;
                if (r.contains(tx, ty)) {
                    m_touchHoldTileIdx = i;
                    break;
                }
            }
        }
    } else if (in.isTouching() && m_touchHoldTileIdx >= 0) {
        if (std::abs(in.touchDeltaX()) > 24.f || std::abs(in.touchDeltaY()) > 24.f) {
            m_touchHoldTileIdx = -1;
            m_touchHoldTimer = 0.f;
        } else {
            m_touchHoldTimer += dt;
            if (m_touchHoldTimer >= 0.35f) {
                const int idx = m_touchHoldTileIdx;
                m_touchHoldTileIdx = -1;
                m_touchHoldTimer = 0.f;
                if (idx >= 0 && idx < static_cast<int>(m_visible.size())) {
                    m_dockFocused = false;
                    m_categoryBarFocused = false;
                    m_selectedIndex = idx;
                    if (beginMoveSelectedIcon()) {
                        m_moveTouchDragging = true;
                        m_moveTouchDragged = false;
                        return;
                    }
                }
            }
        }
    } else if (!in.isTouching()) {
        m_touchHoldTileIdx = -1;
        m_touchHoldTimer = 0.f;
    }

    if (in.touchUp() && in.touchDuration() < 0.35f &&
        std::abs(in.touchDeltaX()) < 22.f && std::abs(in.touchDeltaY()) < 22.f) {
        const float tx = in.touchX();
        const float ty = in.touchY();

        // Bottom Dock taps
        for (int i = 0; i < 8; ++i) {
            if (m_dockLayout.itemRects[i].expanded(4.f).contains(tx, ty)) {
                resetHoldState();
                m_dockIndex = i;
                activateDockItem(i);
                return;
            }
        }
        // Floating Now Playing Pill tap -> YouTube Music / Spotify (if active) or Quick Drawer (if HOME BGM)
        if (m_nowPlayingPillRect.width > 10.f && m_nowPlayingPillRect.expanded(4.f).contains(tx, ty)) {
            resetHoldState();
            if (m_ytMusic.isActive()) {
                openMusicOverlay(0);
            } else if (m_spotifySnap.signedIn && m_spotifySnap.now.active) {
                openMusicOverlay(1);
            } else {
                openQuickDrawer();
            }
            return;
        }
        // Per-Game Screenshot Quick-Badge tap -> jumps straight to Snapshots at that game's newest shot!
        if (m_heroShotsPillRect.width > 10.f && m_heroShotsPillRect.expanded(4.f).contains(tx, ty)) {
            if (const LibraryEntry* sel = selectedEntry(); sel && sel->titleId != 0) {
                const auto& shots = cachedDetailsShotsForTitle(sel->titleId);
                if (!shots.empty()) {
                    resetHoldState();
                    openSnapshots(shots[0], false);
                    return;
                }
            }
        }
        // Full Grid live zoom buttons & Jump Back In chip
        if (m_cfg.layoutMode == HomeLayoutMode::FullGrid) {
            if (m_gridZoomOutRect.width > 4.f && m_gridZoomOutRect.expanded(4.f).contains(tx, ty)) {
                resetHoldState();
                applyGridColumns(m_cfg.gridColumns + 1);
                return;
            }
            if (m_gridZoomInRect.width > 4.f && m_gridZoomInRect.expanded(4.f).contains(tx, ty)) {
                resetHoldState();
                applyGridColumns(m_cfg.gridColumns - 1);
                return;
            }
            if (m_jumpBackInRect.width > 10.f && m_jumpBackInRect.expanded(4.f).contains(tx, ty)) {
                resetHoldState();
                if (m_daemon.hasSuspendedApp()) {
                    // V1-H28: Check suspended homebrew key FIRST so Full-RAM HB/Tico resumes properly!
                    const LibraryEntry* sus = nullptr;
                    if (m_daemon.suspendedIsHomebrew() && !m_daemon.suspendedHomebrewKey().empty()) {
                        sus = m_lib.findByKey(m_daemon.suspendedHomebrewKey());
                    } else if (!m_daemon.suspendedIsHomebrew()) {
                        sus = m_lib.findByTitleId(m_daemon.suspendedAppId());
                    }
                    if (sus && m_cfg.isLocked(sus->key) && m_activeFolder != "locked") {
                        openDiscordPinModal(DiscordPinMode::VaultUnlock);
                        return;
                    }
                    if (sus) {
                        launchSelectedEntry(*sus);
                        return;
                    }
                    m_audio.play(SoundId::Launch);
                    if (m_daemon.resumeApplication()) app().requestExit();
                    return;
                }
                for (auto* e : m_visible) {
                    if (e && e->kind != EntryKind::Folder) {
                        launchSelectedEntry(*e);
                        return;
                    }
                }
            }
        }
        // iiSU Category Filter Pills bar taps
        if (showCatBar) {
            for (int c = 0; c < static_cast<int>(CategoryFilter::Count); ++c) {
                const auto& pr = m_categoryPillRects[c];
                const nxui::Rect prHit{pr.x - 2.f, pr.y - 4.f, pr.width + 4.f, pr.height + 8.f};
                if (pr.width > 4.f && prHit.contains(tx, ty)) {
                    resetHoldState();
                    m_categoryBarFocused = false;
                    setCategoryFilter(static_cast<CategoryFilter>(c), true);
                    return;
                }
            }
        }
        // HeroShelf / DeckStage action pills (plus PlayStation primary Play/Resume pill)
        if (m_cfg.layoutMode == HomeLayoutMode::HeroShelf || m_cfg.layoutMode == HomeLayoutMode::DeckStage) {
            if (m_cfg.layoutMode == HomeLayoutMode::DeckStage &&
                m_deckPlayBtnRect.width > 0.f && m_deckPlayBtnRect.contains(tx, ty)) {
                resetHoldState();
                m_dockFocused = false;
                m_categoryBarFocused = false;
                if (const LibraryEntry* sel = selectedEntry()) {
                    if (sel->kind == EntryKind::Folder) {
                        openFolderEntry(*sel);
                    } else {
                        launchSelectedEntry(*sel);
                    }
                }
                return;
            }
            if (m_heroMoveBtnRect.width > 0.f && m_heroMoveBtnRect.contains(tx, ty)) {
                resetHoldState();
                beginMoveSelectedIcon();
                return;
            }
            if (m_heroInfoBtnRect.width > 0.f && m_heroInfoBtnRect.contains(tx, ty)) {
                resetHoldState();
                openDetailsForSelected(DetailsTab::Info, false);
                return;
            }
            if (m_heroLayoutBtnRect.width > 0.f && m_heroLayoutBtnRect.contains(tx, ty)) {
                resetHoldState();
                m_audio.play(SoundId::Select);
                triggerHapticTick(0.07f, 14);
                cycleHomeLayout(1);
                return;
            }
        }
        if (m_discordAlertTimer > 0.f && m_discordAlertRect.contains(tx, ty)) {
            resetHoldState();
            openSocialDrawer(true);
            return;
        }
        if (tx > 940.f && ty < 72.f) {
            resetHoldState();
            openQuickDrawer();
            return;
        }
        if (tx < 360.f && ty < 72.f) {
            resetHoldState();
            openSocialDrawer(false);
            return;
        }
        if (tx >= 360.f && tx <= 940.f && ty < 72.f && (!m_searchQuery.empty() || !m_activeFolder.empty())) {
            resetHoldState();
            if (!m_searchQuery.empty()) {
                m_searchQuery.clear();
                showToast("Search cleared", 1.5f);
            } else {
                m_activeFolder.clear();
            }
            rebuildVisibleList(false);
            m_targetScrollX = 0.f;
            m_targetGridScrollY = 0.f;
            m_deckTargetScrollX = 0.f;
            m_audio.play(SoundId::Back);
            return;
        }

        // Only test tiles that are actually visible inside the clipped shelf/grid/cover viewport!
        if (ty >= clipTop && ty <= clipBot) {
            // In CinemaCovers, check focused center card FIRST so overlap favors center!
            auto tryTapTile = [&](int idx) -> bool {
                if (idx < 0 || idx >= static_cast<int>(m_tileHitRects.size()) ||
                    idx >= static_cast<int>(m_visible.size())) return false;
                const auto& r = m_tileHitRects[idx];
                if (r.width <= 1.f || r.right() <= 0.f || r.x >= kScreenW || r.bottom() <= clipTop || r.y >= clipBot)
                    return false;
                if (!r.contains(tx, ty)) return false;
                resetHoldState();
                m_dockFocused = false;
                m_categoryBarFocused = false;
                if (m_selectedIndex == idx) {
                    auto* ent = m_visible[idx];
                    if (ent->kind == EntryKind::Folder) {
                        openFolderEntry(*ent);
                    } else {
                        launchSelectedEntry(*ent);
                    }
                } else {
                    m_selectedIndex = idx;
                    playMoveForIndex(idx);
                }
                return true;
            };
            if ((m_cfg.layoutMode == HomeLayoutMode::CinemaCovers ||
                 m_cfg.layoutMode == HomeLayoutMode::DeckStage) && tryTapTile(m_selectedIndex)) {
                return;
            }
            for (int i = 0; i < static_cast<int>(m_tileHitRects.size()) && i < static_cast<int>(m_visible.size()); ++i) {
                if (tryTapTile(i)) return;
            }
        }
    }

    if (in.isDown(nxui::Button::B)) {
        resetHoldState();
        if (m_dockFocused) {
            m_dockFocused = false;
            m_audio.play(SoundId::Back);
        } else if (m_categoryBarFocused) {
            m_categoryBarFocused = false;
            m_audio.play(SoundId::Back);
        } else if (!m_searchQuery.empty()) {
            m_searchQuery.clear();
            rebuildVisibleList(false);
            m_targetScrollX = 0.f;
            m_targetGridScrollY = 0.f;
            m_deckTargetScrollX = 0.f;
            showToast("Search cleared", 1.5f);
            m_audio.play(SoundId::Back);
        } else if (!m_activeFolder.empty()) {
            m_activeFolder.clear();
            rebuildVisibleList(false);
            m_targetScrollX = 0.f;
            m_targetGridScrollY = 0.f;
            m_deckTargetScrollX = 0.f;
            m_audio.play(SoundId::Back);
        } else if (m_categoryFilter != CategoryFilter::All) {
            setCategoryFilter(CategoryFilter::All, false);
            m_audio.play(SoundId::Back);
        }
        return;
    }

    // Category Pill Bar keyboard focus (entered via D-Up from top row when shown!)
    if (m_categoryBarFocused) {
        if (!showCatBar) {
            m_categoryBarFocused = false;
        } else {
            if (nav.left) {
                cycleCategoryFilter(-1);
                return;
            }
            if (nav.right) {
                cycleCategoryFilter(1);
                return;
            }
            if (nav.down || in.isDown(nxui::Button::A)) {
                m_categoryBarFocused = false;
                m_audio.play(SoundId::Move);
                return;
            }
            return;
        }
    }

    if (m_dockFocused) {
        m_holdAActive = false;
        m_holdATimer = 0.f;
        if (nav.left) {
            m_dockIndex = (m_dockIndex + 7) % 8;
            m_audio.playMovePan(static_cast<float>(m_dockIndex) / 7.f);
        } else if (nav.right) {
            m_dockIndex = (m_dockIndex + 1) % 8;
            m_audio.playMovePan(static_cast<float>(m_dockIndex) / 7.f);
        } else if (nav.up) {
            m_dockFocused = false;
            m_audio.play(SoundId::Move);
        } else if (in.isDown(nxui::Button::A)) {
            activateDockItem(m_dockIndex);
        }
        return;
    }

    const int count = static_cast<int>(m_visible.size());
    if (count == 0) {
        m_holdAActive = false;
        m_holdATimer = 0.f;
        if (nav.up && showCatBar) { m_categoryBarFocused = true; m_audio.play(SoundId::Move); }
        else if (nav.down) { m_dockFocused = true; m_audio.play(SoundId::Move); }
        return;
    }

    const bool anyNav = nav.left || nav.right || nav.up || nav.down;
    if (anyNav) {
        m_holdAActive = false;
        m_holdATimer = 0.f;
    }

    if (m_cfg.layoutMode == HomeLayoutMode::HeroShelf) {
        const int rows = m_cfg.shelfRows;
        if (rows == 1) {
            if (nav.left && m_selectedIndex > 0) {
                --m_selectedIndex;
                playMoveForIndex(m_selectedIndex);
            } else if (nav.right && m_selectedIndex + 1 < count) {
                ++m_selectedIndex;
                playMoveForIndex(m_selectedIndex);
            } else if (nav.up && showCatBar) {
                m_categoryBarFocused = true;
                m_audio.play(SoundId::Move);
            } else if (nav.down) {
                m_dockFocused = true;
                m_audio.play(SoundId::Move);
            }
        } else {
            if (nav.left && m_selectedIndex - 2 >= 0) {
                m_selectedIndex -= 2;
                playMoveForIndex(m_selectedIndex);
            } else if (nav.right) {
                if (m_selectedIndex + 2 < count) {
                    m_selectedIndex += 2;
                    playMoveForIndex(m_selectedIndex);
                } else if (m_selectedIndex + 1 < count && (m_selectedIndex % 2) == 1) {
                    m_selectedIndex = count - 1;
                    playMoveForIndex(m_selectedIndex);
                }
            } else if (nav.up) {
                if ((m_selectedIndex % 2) == 1) {
                    --m_selectedIndex;
                    playMoveForIndex(m_selectedIndex);
                } else if (showCatBar) {
                    m_categoryBarFocused = true;
                    m_audio.play(SoundId::Move);
                }
            } else if (nav.down) {
                if ((m_selectedIndex % 2) == 0 && m_selectedIndex + 1 < count) {
                    ++m_selectedIndex;
                    playMoveForIndex(m_selectedIndex);
                } else {
                    m_dockFocused = true;
                    m_audio.play(SoundId::Move);
                }
            }
        }
    } else if (m_cfg.layoutMode == HomeLayoutMode::FullGrid) {
        if (nav.left && m_selectedIndex > 0) {
            --m_selectedIndex;
            playMoveForIndex(m_selectedIndex);
        } else if (nav.right && m_selectedIndex + 1 < count) {
            ++m_selectedIndex;
            playMoveForIndex(m_selectedIndex);
        } else if (nav.up) {
            if (m_selectedIndex - gridCols >= 0) {
                m_selectedIndex -= gridCols;
                playMoveForIndex(m_selectedIndex);
            } else if (showCatBar) {
                m_categoryBarFocused = true;
                m_audio.play(SoundId::Move);
            }
        } else if (nav.down) {
            if (m_selectedIndex + gridCols < count) {
                m_selectedIndex += gridCols;
                playMoveForIndex(m_selectedIndex);
            } else if ((m_selectedIndex / gridCols) < ((count - 1) / gridCols)) {
                // V1-L04: Jump to last item on a short final row instead of skipping straight to dock!
                m_selectedIndex = count - 1;
                playMoveForIndex(m_selectedIndex);
            } else {
                m_dockFocused = true;
                m_audio.play(SoundId::Move);
            }
        }
    } else {
        // CinemaCovers & DeckStage: sleek horizontal showcase
        if (nav.left && m_selectedIndex > 0) {
            --m_selectedIndex;
            playMoveForIndex(m_selectedIndex);
        } else if (nav.right && m_selectedIndex + 1 < count) {
            ++m_selectedIndex;
            playMoveForIndex(m_selectedIndex);
        } else if (nav.up && showCatBar) {
            m_categoryBarFocused = true;
            m_audio.play(SoundId::Move);
        } else if (nav.down) {
            m_dockFocused = true;
            m_audio.play(SoundId::Move);
        }
    }

    // Tap A = Launch / Open Folder  |  Hold A (0.35s) = Pick Up & Move Icon!
    if (in.isDown(nxui::Button::A) && !m_dockFocused && !m_categoryBarFocused) {
        if (const LibraryEntry* sel = selectedEntry()) {
            m_holdAActive = true;
            m_holdATimer = 0.f;
            m_holdAKey = sel->key;
        }
    }
    if (m_holdAActive) {
        if (in.isHeld(nxui::Button::A)) {
            m_holdATimer += dt;
            if (m_holdATimer >= 0.35f) {
                m_holdAActive = false;
                m_holdATimer = 0.f;
                if (m_categoryFilter != CategoryFilter::All) {
                    showToast("Switch to All filter to reorder icons", 1.8f);
                    m_audio.play(SoundId::Back);
                } else {
                    beginMoveSelectedIcon();
                }
                return;
            }
        } else {
            const std::string key = m_holdAKey;
            m_holdAActive = false;
            m_holdATimer = 0.f;
            m_holdAKey.clear();
            if (const LibraryEntry* sel = selectedEntry(); sel && sel->key == key) {
                if (sel->kind == EntryKind::Folder) {
                    openFolderEntry(*sel);
                } else {
                    triggerHapticTick(0.08f, 14);
                    launchSelectedEntry(*sel);
                }
            }
        }
    }
}

void ChrysalisApp::handleDetailsInput(const NavDirs& nav, float dt) {
    (void)dt;
    auto& in = app().input();

    auto closeDetailsToHome = [&]() {
        m_screen = ActiveScreen::Home;
        if (m_detailsNeedsVisibleRebuild) {
            m_detailsNeedsVisibleRebuild = false;
            rebuildVisibleList(true);
        }
        m_audio.play(SoundId::Back);
    };

    if (in.isDown(nxui::Button::B) || in.isDown(nxui::Button::Y)) {
        closeDetailsToHome();
        return;
    }

    if (in.isDown(nxui::Button::L)) {
        int t = (static_cast<int>(m_detailsTab) + 3) % 4;
        m_detailsTab = static_cast<DetailsTab>(t);
        m_gameManageCursor = 0;
        m_gameManageScroll = 0;
        m_audio.play(SoundId::Tab);
        return;
    }
    if (in.isDown(nxui::Button::R)) {
        int t = (static_cast<int>(m_detailsTab) + 1) % 4;
        m_detailsTab = static_cast<DetailsTab>(t);
        m_gameManageCursor = 0;
        m_gameManageScroll = 0;
        m_audio.play(SoundId::Tab);
        return;
    }

    const LibraryEntry* sel = selectedEntry();

    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (m_detailsTabRects[0].contains(tx, ty)) {
            closeDetailsToHome();
            return;
        }
        for (int i = 0; i < 4; ++i) {
            if (m_detailsTabRects[i + 1].contains(tx, ty)) {
                m_detailsTab = static_cast<DetailsTab>(i);
                m_gameManageCursor = 0;
                m_gameManageScroll = 0;
                m_audio.play(SoundId::Tab);
                return;
            }
        }
        if (m_detailsTab == DetailsTab::Info && sel && sel->titleId != 0) {
            const auto& gameShots = cachedDetailsShotsForTitle(sel->titleId);
            for (int i = 0; i < 4 && i < static_cast<int>(gameShots.size()); ++i) {
                if (m_infoShotRects[i].contains(tx, ty)) {
                    openSnapshots(gameShots[i], true);
                    return;
                }
            }
        } else if (m_detailsTab == DetailsTab::Achievements && sel && entryUsesTrophyNx(*sel)) {
            if (m_trophyLaunchBtnRect.width > 1.f && m_trophyLaunchBtnRect.contains(tx, ty)) {
                launchTrophyNxApp();
                return;
            }
            if (m_trophyGlobalBtnRect.width > 1.f && m_trophyGlobalBtnRect.contains(tx, ty) &&
                m_cachedGlobalTrophyCount > 0) {
                m_detailsGlobalTrophy = !m_detailsGlobalTrophy;
                m_achFocusIdx = 0;
                m_achScrollRow = 0;
                refreshDetailsTrophyCache(sel);
                m_audio.play(SoundId::Tab);
                return;
            }
        }
    }

    if (m_detailsTab == DetailsTab::Info) {
        const auto& gameShots = cachedDetailsShotsForTitle(sel ? sel->titleId : 0);
        const int maxShots = std::min(4, static_cast<int>(gameShots.size()));
        if (maxShots > 0) {
            m_infoShotIdx = std::clamp(m_infoShotIdx, 0, maxShots - 1);
            if (nav.left && m_infoShotIdx > 0) { --m_infoShotIdx; m_audio.play(SoundId::Move); }
            else if (nav.right && m_infoShotIdx + 1 < maxShots) { ++m_infoShotIdx; m_audio.play(SoundId::Move); }
            if (in.isDown(nxui::Button::ZR)) {
                openSnapshots(gameShots[m_infoShotIdx], true);
                return;
            }
        }
        if (in.isDown(nxui::Button::X) && sel && sel->kind != EntryKind::Folder) {
            m_sgdb.forceRefresh(ArtRequest::fromEntry(*sel));
            showToast("Refreshing Artwork...", 2.2f);
            m_audio.play(SoundId::Select);
            triggerHapticTick(0.06f, 12);
        }
        if (in.isDown(nxui::Button::Plus) && sel && sel->titleId != 0) {
            m_cfg.toggleFavorite(sel->titleId);
            showToast(m_cfg.isFavorite(sel->titleId) ? "Added to Favorites" : "Removed from Favorites", 1.8f);
            m_audio.play(SoundId::Select);
        }
        if (in.isDown(nxui::Button::A) && sel && sel->kind != EntryKind::Folder) {
            launchSelectedEntry(*sel);
        }
    } else if (m_detailsTab == DetailsTab::Achievements) {
        if (sel && entryUsesTrophyNx(*sel)) {
            if (in.isDown(nxui::Button::A) && m_trophy.hasNro()) {
                launchTrophyNxApp();
                return;
            }
            if (in.isDown(nxui::Button::X) && m_cachedGlobalTrophyCount > 0) {
                m_detailsGlobalTrophy = !m_detailsGlobalTrophy;
                m_achFocusIdx = 0;
                m_achScrollRow = 0;
                refreshDetailsTrophyCache(sel);
                m_audio.play(SoundId::Tab);
                return;
            }
            if (m_detailsGlobalTrophy && m_cachedGlobalTrophyCount > 1) {
                if (in.isDown(nxui::Button::ZL)) {
                    m_globalTrophyGameIdx = (m_globalTrophyGameIdx + m_cachedGlobalTrophyCount - 1) % m_cachedGlobalTrophyCount;
                    m_achFocusIdx = 0;
                    m_achScrollRow = 0;
                    refreshDetailsTrophyCache(sel);
                    m_audio.play(SoundId::Move);
                    return;
                }
                if (in.isDown(nxui::Button::ZR)) {
                    m_globalTrophyGameIdx = (m_globalTrophyGameIdx + 1) % m_cachedGlobalTrophyCount;
                    m_achFocusIdx = 0;
                    m_achScrollRow = 0;
                    refreshDetailsTrophyCache(sel);
                    m_audio.play(SoundId::Move);
                    return;
                }
            }
            const TrophyGameProgress& tp = m_detailsGlobalTrophy ? m_cachedGlobalTrophyProg : m_cachedDetailsTrophyProg;
            const int n = static_cast<int>(tp.trophies.size());
            if (n > 0) {
                if (nav.left && m_achFocusIdx > 0) { --m_achFocusIdx; m_audio.play(SoundId::Move); }
                else if (nav.right && m_achFocusIdx + 1 < n) { ++m_achFocusIdx; m_audio.play(SoundId::Move); }
                else if (nav.up && m_achFocusIdx - 2 >= 0) { m_achFocusIdx -= 2; m_audio.play(SoundId::Move); }
                else if (nav.down && m_achFocusIdx + 2 < n) { m_achFocusIdx += 2; m_audio.play(SoundId::Move); }
                else if (nav.down && (m_achFocusIdx / 2) < ((n - 1) / 2)) { m_achFocusIdx = n - 1; m_audio.play(SoundId::Move); }
            }
            return;
        }

        if (in.isDown(nxui::Button::X)) {
            m_detailsGlobalRa = !m_detailsGlobalRa;
            m_achFocusIdx = 0;
            m_achScrollRow = 0;
            refreshDetailsRaCache(sel);
            m_audio.play(SoundId::Tab);
            return;
        }

        if (m_detailsGlobalRa) {
            int gcnt = m_cachedGlobalRaCount;
            if (gcnt > 1) {
                if (in.isDown(nxui::Button::ZL)) {
                    m_globalRaGameIdx = (m_globalRaGameIdx + gcnt - 1) % gcnt;
                    m_achFocusIdx = 0;
                    m_achScrollRow = 0;
                    refreshDetailsRaCache(sel);
                    m_audio.play(SoundId::Move);
                    return;
                }
                if (in.isDown(nxui::Button::ZR)) {
                    m_globalRaGameIdx = (m_globalRaGameIdx + 1) % gcnt;
                    m_achFocusIdx = 0;
                    m_achScrollRow = 0;
                    refreshDetailsRaCache(sel);
                    m_audio.play(SoundId::Move);
                    return;
                }
            }
        }

        const RaGameProgress& gp = m_detailsGlobalRa ? m_cachedGlobalRaProg : m_cachedDetailsRaProg;
        const int n = static_cast<int>(gp.achievements.size());
        if (n > 0) {
            if (nav.left && m_achFocusIdx > 0) { --m_achFocusIdx; m_audio.play(SoundId::Move); }
            else if (nav.right && m_achFocusIdx + 1 < n) { ++m_achFocusIdx; m_audio.play(SoundId::Move); }
            else if (nav.up && m_achFocusIdx - 7 >= 0) { m_achFocusIdx -= 7; m_audio.play(SoundId::Move); }
            else if (nav.down && m_achFocusIdx + 7 < n) { m_achFocusIdx += 7; m_audio.play(SoundId::Move); }
        }
    } else if (m_detailsTab == DetailsTab::ActivityLog) {
        if (in.isDown(nxui::Button::X)) {
            m_detailsGlobalActivity = !m_detailsGlobalActivity;
            m_audio.play(SoundId::Tab);
        }
    } else if (m_detailsTab == DetailsTab::Manage) {
        handleDetailsManageInput(nav, sel);
    }
}

void ChrysalisApp::handleSnapshotsInput(const NavDirs& nav, float dt) {
    (void)dt;
    auto& in = app().input();
    const int count = m_album.totalCount();
    if (count > 0) m_snapshotsIndex = std::clamp(m_snapshotsIndex, 0, count - 1);

    if (in.isDown(nxui::Button::B)) {
        if (m_snapshotsFullscreen && !m_snapshotsReturnToDetails) {
            m_snapshotsFullscreen = false;
        } else {
            m_album.trimTextures();
            m_screen = m_snapshotsReturnToDetails ? ActiveScreen::GameDetails : ActiveScreen::Home;
            m_snapshotsReturnToDetails = false;
            m_snapshotsFullscreen = false;
        }
        m_audio.play(SoundId::Back);
        return;
    }

    auto openCurrentCapture = [&]() {
        AlbumShot cur{};
        if (!m_album.getShot(m_snapshotsIndex, cur)) return;
        if (cur.isVideo) {
            m_audioStartTriggered = true;
            m_audio.ensureReadyNow();
            closeSnapshotsVideo();
            m_album.trimTextures(); // Free cached full-res 1280x720 screenshots before allocating video ring!
            const auto ytNow = m_ytMusic.nowPlayingSummary();
            if (ytNow.playing && !ytNow.paused) {
                m_ytMusic.setPaused(true);
                m_videoPausedYtMusic = true;
            }
            bool opened = false;
#ifdef __SWITCH__
            if (cur.useCapsa) {
                opened = m_videoPlayer.openCapsa(cur.fileId);
            }
#endif
            if (!opened) {
                std::string vp = m_album.resolveVideoPath(m_snapshotsIndex);
                if (!vp.empty()) opened = m_videoPlayer.open(vp);
            }
            SteamGridDbClient::logDiag("[video] open idx=%d capsa=%d opened=%d",
                                       m_snapshotsIndex, cur.useCapsa ? 1 : 0, opened ? 1 : 0);
            if (opened) {
                const LibraryEntry* ge = m_lib.findByTitleId(cur.titleId);
                m_snapshotsVideoTitle = ge ? LibraryManager::displayTitle(*ge, m_cfg) : "Switch Video Clip";
                m_snapshotsVideoOpen = true;
                m_audio.play(SoundId::OpenModal);
            } else {
                if (m_videoPausedYtMusic) {
                    m_videoPausedYtMusic = false;
                    m_ytMusic.setPaused(false);
                }
                const std::string err = m_videoPlayer.lastError();
                showToast(err.empty() ? "Could not open MP4 video clip" : err, 2.6f);
                m_audio.play(SoundId::Back);
            }
        } else {
            m_snapshotsFullscreen = !m_snapshotsFullscreen;
            if (m_snapshotsFullscreen) {
                m_album.prioritizeFullscreen(m_snapshotsIndex);
            }
            m_audio.play(SoundId::Select);
        }
    };

    if (count > 0) {
        if (nav.left || in.isDown(nxui::Button::L)) {
            m_snapshotsIndex = (m_snapshotsIndex - 1 + count) % count;
            if (m_snapshotsFullscreen) m_album.prioritizeFullscreen(m_snapshotsIndex);
            m_audio.play(SoundId::Move);
        } else if (nav.right || in.isDown(nxui::Button::R)) {
            m_snapshotsIndex = (m_snapshotsIndex + 1) % count;
            if (m_snapshotsFullscreen) m_album.prioritizeFullscreen(m_snapshotsIndex);
            m_audio.play(SoundId::Move);
        } else if (in.isDown(nxui::Button::A)) {
            openCurrentCapture();
        } else if (in.isDown(nxui::Button::X)) {
            AlbumShot cur{};
            if (!m_album.getShot(m_snapshotsIndex, cur) || cur.uniqueKey.empty()) return;
            const std::string delKey = cur.uniqueKey;
            openConfirmModal(
                cur.isVideo ? "Delete Video Clip?" : "Delete Screenshot?",
                "Permanently delete this capture from your Switch Album?",
                "Delete Capture", true,
                [this, delKey]() {
                    // V1-M19: Re-resolve live index by uniqueKey in case Album rescanned while confirm modal was open!
                    int liveIdx = -1;
                    const auto shots = m_album.shotsSnapshot();
                    for (int i = 0; i < static_cast<int>(shots.size()); ++i) {
                        if (shots[i].uniqueKey == delKey) { liveIdx = i; break; }
                    }
                    if (liveIdx < 0) {
                        showToast("Capture already removed", 2.0f);
                        return;
                    }
                    std::string err = m_album.deleteShot(liveIdx);
                    if (err.empty()) {
                        m_cachedAlbumTotal = -1;
                        m_cachedDetailsShotsAlbumTotal = -1;
                        int rem = m_album.totalCount();
                        m_snapshotsIndex = std::clamp(m_snapshotsIndex, 0, std::max(0, rem - 1));
                        if (rem == 0) {
                            m_snapshotsFullscreen = false;
                        } else if (m_snapshotsFullscreen) {
                            m_album.prioritizeFullscreen(m_snapshotsIndex);
                        }
                        showToast("Capture deleted", 1.8f);
                    } else {
                        showToast(err, 2.6f);
                    }
                });
        }
    }

    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (m_snapshotsFullscreen) {
            // M6 Fix: tapping top-left exits fullscreen cleanly instead of going Home
            if (tx < 180.f && ty < 90.f) {
                m_snapshotsFullscreen = false;
                m_audio.play(SoundId::Back);
                return;
            }
        } else if (tx < 220.f && ty < 78.f) {
            // #234 P1 Fix: trim fullscreen Snapshots textures on touch-Back too (prevents VRAM leak!)
            m_album.trimTextures();
            m_screen = m_snapshotsReturnToDetails ? ActiveScreen::GameDetails : ActiveScreen::Home;
            m_snapshotsReturnToDetails = false;
            m_audio.play(SoundId::Back);
            return;
        }
        if (count > 0) {
            if (tx > 860.f) {
                m_snapshotsIndex = (m_snapshotsIndex + 1) % count;
                if (m_snapshotsFullscreen) m_album.prioritizeFullscreen(m_snapshotsIndex);
                m_audio.play(SoundId::Move);
            } else if (tx < 320.f) {
                m_snapshotsIndex = (m_snapshotsIndex - 1 + count) % count;
                if (m_snapshotsFullscreen) m_album.prioritizeFullscreen(m_snapshotsIndex);
                m_audio.play(SoundId::Move);
            } else {
                openCurrentCapture();
            }
        }
    }
}

void ChrysalisApp::handleSnapshotsVideoInput(float dt) {
    (void)dt;
    auto& in = app().input();
    if (in.isDown(nxui::Button::B)) {
        closeSnapshotsVideo();
        m_audio.play(SoundId::Back);
        return;
    }
    if (in.isDown(nxui::Button::A) || (in.touchUp() && in.touchDuration() < 0.35f && in.touchY() < 620.f)) {
        if (m_videoPlayer.hasEnded()) {
            m_videoPlayer.setPaused(false);
            m_videoPlayer.skip(-(m_videoPlayer.durationSec() + 10.f));
        } else {
            m_videoPlayer.togglePause();
        }
        m_audio.play(SoundId::Select);
        return;
    }
    if (in.isDown(nxui::Button::DLeft) || in.isDown(nxui::Button::L)) {
        m_videoPlayer.skip(-5.f);
    } else if (in.isDown(nxui::Button::DRight) || in.isDown(nxui::Button::R)) {
        m_videoPlayer.skip(5.f);
    }
}

void ChrysalisApp::renderSnapshotsVideoOverlay(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color::black());

    const nxui::Texture* vt = (m_videoTexAt >= 0 && m_videoTex[m_videoTexAt] && m_videoTex[m_videoTexAt]->valid())
        ? m_videoTex[m_videoTexAt].get() : nullptr;
    if (vt) {
        draw::drawTextureContain(ren, vt, {0.f, 0.f, kScreenW, kScreenH}, false);
    } else if (const auto* thumb = m_album.getTexture(m_snapshotsIndex, false)) {
        draw::drawTextureContain(ren, thumb, {0.f, 0.f, kScreenW, kScreenH}, false);
    } else {
        std::string ld = "Loading video...";
        nxui::Vec2 sz = m_fonts.heading.measure(ld);
        ren.drawText(ld, {(kScreenW - sz.x) * 0.5f, (kScreenH - sz.y) * 0.5f},
                     &m_fonts.heading, nxui::Color::white());
    }

    if (m_videoPlayer.isPaused() || m_videoPlayer.hasEnded()) {
        const nxui::Rect midPill{kScreenW * 0.5f - 44.f, kScreenH * 0.5f - 44.f, 88.f, 88.f};
        ren.drawRoundedRect(midPill, nxui::Color(0.f, 0.f, 0.f, 0.58f), 44.f);
        draw::drawGlyphCentered(ren, m_fonts.icons,
                                m_videoPlayer.hasEnded() ? draw::icon::kRefresh : draw::icon::kPlay,
                                midPill.center(), nxui::Color::white(), 42.f);
    }

    // Floating Chrysalis playback HUD pill
    const nxui::Rect bar{120.f, kScreenH - 96.f, kScreenW - 240.f, 68.f};
    ren.drawRoundedRect(bar, nxui::Color(0x121620DCu), 24.f);
    ren.drawRoundedRectOutline(bar, pal.accentMint.withAlpha(0.55f), 24.f, 1.4f);

    draw::drawGlyphCentered(ren, m_fonts.icons,
                            m_videoPlayer.isPaused() ? draw::icon::kPlay : draw::icon::kPause,
                            {bar.x + 34.f, bar.center().y}, pal.accentMint, 26.f);

    ren.drawText(draw::ellipsize(m_snapshotsVideoTitle, m_fonts.body, 420.f),
                 {bar.x + 62.f, bar.y + 10.f}, &m_fonts.body, nxui::Color::white());

    const float pos = m_videoPlayer.positionSec();
    const float dur = m_videoPlayer.durationSec();
    const std::string tStr = fmtSecMmSs(pos) + " / " + fmtSecMmSs(dur) + "   •   A: Play/Pause  L/R: ±5s  B: Close";
    nxui::Vec2 tsz = m_fonts.micro.measure(tStr);
    ren.drawText(tStr, {bar.right() - tsz.x - 22.f, bar.y + 14.f}, &m_fonts.micro, nxui::Color(0xCBD4E4FFu));

    const nxui::Rect progBg{bar.x + 62.f, bar.bottom() - 20.f, bar.width - 84.f, 8.f};
    ren.drawRoundedRect(progBg, nxui::Color(1.f, 1.f, 1.f, 0.22f), 4.f);
    if (dur > 0.1f) {
        float f = std::clamp(pos / dur, 0.f, 1.f);
        ren.drawRoundedRect({progBg.x, progBg.y, std::max(8.f, progBg.width * f), progBg.height},
                            pal.accentMint, 4.f);
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// RENDERING
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::drawHeroLayer(nxui::Renderer& ren, const nxui::Rect& area,
                              const LibraryEntry* ent, float radius) {
    const auto& pal = m_theme.palette();

    const nxui::Texture* curHero  = m_sgdb.currentHero();
    const nxui::Texture* prevHero = m_sgdb.prevHero();
    const float artAlpha = m_sgdb.artworkOpacity();
    const float fade     = m_sgdb.heroFade();

    HeroCrop crop{};
    if (ent) {
        auto it = m_cfg.heroCrops.find(ent->key);
        if (it != m_cfg.heroCrops.end()) crop = it->second;
    }
    // #234 P2 Fix: remember the fading-out previous hero's own HeroCrop via prevHeroKey()!
    HeroCrop prevCrop{};
    const std::string& prevKey = m_sgdb.prevHeroKey();
    if (!prevKey.empty()) {
        auto pit = m_cfg.heroCrops.find(prevKey);
        if (pit != m_cfg.heroCrops.end()) prevCrop = pit->second;
    }

    const bool opaqueHeroCovers = curHero && artAlpha >= 0.99f && (!prevHero || fade >= 0.99f);
    if (!opaqueHeroCovers) {
        if (const auto* wall = m_theme.wallpaper()) {
            draw::drawTextureCoverRounded(ren, wall, area, radius);
        } else {
            draw::drawChrysalisPatternBg(ren, pal, m_time);
        }
        if (ent && ent->kind == EntryKind::Folder) {
            ren.drawGradientRect(area, ent->folderColorTop.withAlpha(0.85f),
                                 ent->folderColorBot.withAlpha(0.92f));
        } else if (ent && ent->iconTex && ent->iconTex->valid()) {
            draw::drawTextureCoverRounded(ren, ent->iconTex.get(), area, radius,
                                          nxui::Color(0.85f, 0.90f, 0.95f, 0.35f));
        }
    }

    if (artAlpha > 0.004f) {
        if (prevHero && fade < 0.999f) {
            draw::drawTextureCoverRoundedCropped(ren, prevHero, area, radius, prevCrop,
                                                 nxui::Color::white().withAlpha(artAlpha));
        }
        if (curHero) {
            const float curA = (prevHero && fade < 0.999f) ? (artAlpha * fade) : artAlpha;
            draw::drawTextureCoverRoundedCropped(ren, curHero, area, radius, crop,
                                                 nxui::Color::white().withAlpha(curA));
        }
    }
    const float effDim = (prevHero && fade < 0.999f)
        ? (prevCrop.dim * (1.f - fade) + crop.dim * fade)
        : crop.dim;
    if (effDim > 0.005f) {
        ren.drawRoundedRect(area, nxui::Color(0.f, 0.f, 0.f, effDim), radius);
    }
}

void ChrysalisApp::onRender(nxui::Renderer& ren) {
    m_nowPlayingPillRect = {};
    m_heroShotsPillRect  = {};
    m_heroMoveBtnRect    = {};
    m_heroInfoBtnRect    = {};
    m_heroLayoutBtnRect  = {};
    m_deckPlayBtnRect    = {};
    m_gridZoomOutRect    = {};
    m_gridZoomInRect     = {};
    m_jumpBackInRect     = {};
    for (auto& r : m_categoryPillRects) r = {};

    switch (m_screen) {
        case ActiveScreen::Home:
            switch (m_cfg.layoutMode) {
                case HomeLayoutMode::HeroShelf:    renderHeroShelfHome(ren);    break;
                case HomeLayoutMode::FullGrid:     renderFullGridHome(ren);     break;
                case HomeLayoutMode::CinemaCovers: renderCinemaCoversHome(ren); break;
                case HomeLayoutMode::DeckStage:    renderDeckStageHome(ren);    break;
                default:                           renderHeroShelfHome(ren);    break;
            }
            break;
        case ActiveScreen::GameDetails:
            renderGameDetails(ren);
            break;
        case ActiveScreen::Snapshots:
            renderSnapshots(ren);
            break;
    }

    if (m_snapshotsVideoOpen) {
        renderSnapshotsVideoOverlay(ren);
    } else {
        renderFloatingStatusPills(ren);
        if (m_screen == ActiveScreen::Home && !m_lockScreenOpen) {
            renderGreetingPill(ren, m_theme.palette().useLiquidGlass ? 0 : -1);
            renderNowPlayingHomePill(ren, m_theme.palette().useLiquidGlass ? 0 : -1);
        }
        if (m_discordAlertTimer > 0.f && !m_socialOpen && !m_lockScreenOpen) {
            renderDiscordAlertBanner(ren);
        }
    }

    // Seamless Return-from-Game Capture & Gentle OLED Idle Dimming (above HOME, below active overlays!)
    if (m_returnCapTex && m_returnCapTimer > 0.f && !m_lockScreenOpen) {
        renderReturnCaptureOverlay(ren);
    }
    if (m_oledDimAlpha > 0.004f && !m_snapshotsVideoOpen && !m_lockScreenOpen) {
        renderOledIdleDimOverlay(ren);
    }

    if (m_socialSlide > 0.01f) {
        renderSocialDrawer(ren);
    }
    const bool settingsOccluded =
        m_ctrlTestOpen ||
        m_overlay == OverlayScreen::Companion ||
        m_overlay == OverlayScreen::Sysmodules ||
        m_overlay == OverlayScreen::HbUpdater ||
        m_overlay == OverlayScreen::Backups ||
        m_overlay == OverlayScreen::PlaytimeChart ||
        m_overlay == OverlayScreen::DockEditor ||
        m_overlay == OverlayScreen::SetupWizard;
    if (m_settingsSlide > 0.01f && !settingsOccluded) {
        renderSettingsDrawer(ren);
    }
    if (m_musicSlide > 0.01f) {
        renderMusicOverlay(ren);
    }

    // v2.0 Slide-Out Quick Control Center Drawer & Quick-Actions Popover + Feature Modals
    if (m_quickDrawerSlide > 0.01f) {
        renderQuickDrawer(ren);
    }
    if (m_quickActAnim > 0.01f) {
        renderQuickActionsPopover(ren);
    }
    switch (m_overlay) {
        case OverlayScreen::Companion:     renderCompanionModal(ren);     break;
        case OverlayScreen::PickForMe:     renderPickForMeModal(ren);     break;
        case OverlayScreen::Sysmodules:    renderSysmodulesModal(ren);    break;
        case OverlayScreen::HbUpdater:     renderHbUpdaterModal(ren);     break;
        case OverlayScreen::Backups:       renderBackupsModal(ren);       break;
        case OverlayScreen::PlaytimeChart: renderPlaytimeChartModal(ren); break;
        case OverlayScreen::DockEditor:    renderDockEditorModal(ren);    break;
        case OverlayScreen::SetupWizard:   renderSetupWizardModal(ren);   break;
        default: break;
    }

    if (m_consolePickerOpen) {
        renderConsolePickerModal(ren);
    }
    if (m_folderPickerOpen) {
        renderFolderPickerModal(ren);
    }
    if (m_heroCropOpen) {
        renderHeroCropModal(ren);
    }
    if (m_artPickerOpen) {
        renderArtPickerModal(ren);
    }
    if (m_accPickerOpen) {
        renderAccountPickerModal(ren);
    }
    if (m_powerMenuOpen) {
        renderPowerMenuModal(ren);
    }
    if (m_ctrlTestOpen) {
        renderControllerTester(ren);
    }
    if (m_kbdOpen) {
        renderKeyboardOverlay(ren);
    }
    if (m_discordPinOpen) {
        renderDiscordPinModal(ren);
    }
    if (m_confirmOpen) {
        renderConfirmModal(ren);
    }
    if (m_lockScreenOpen) {
        renderLockScreen(ren);
    }
    if (m_toastTimer > 0.f && !m_toastMsg.empty()) {
        renderToast(ren);
    }
}

void ChrysalisApp::renderCategoryPillsBar(nxui::Renderer& ren, float y, int glassTarget) {
    if (!m_cfg.showCategoryPills || !m_activeFolder.empty() || !m_searchQuery.empty() || m_movingIcon) {
        return;
    }
    const auto& pal = m_theme.palette();
    constexpr int kCount = static_cast<int>(CategoryFilter::Count);
    const float h = 28.f;
    const float gap = 7.f;

    float x = 28.f;
    for (int i = 0; i < kCount; ++i) {
        const auto cat = static_cast<CategoryFilter>(i);
        const bool active = (m_categoryFilter == cat);
        std::string lbl = categoryFilterLabel(cat);
        if (active) {
            lbl += " (" + std::to_string(m_visible.size()) + ")";
        }
        const nxui::Vec2 tsz = m_fonts.micro.measure(lbl);
        const float w = tsz.x + (active ? 22.f : 18.f);
        const nxui::Rect pill{x, y, w, h};
        m_categoryPillRects[i] = pill;

        if (active) {
            ren.drawRoundedRect(pill, pal.accentMint, h * 0.5f);
            ren.drawRoundedRect({pill.x + 8.f, pill.y + 2.f, std::max(0.f, pill.width - 16.f), 2.f},
                                nxui::Color(1.f, 1.f, 1.f, 0.34f), 1.f);
            if (m_categoryBarFocused) {
                ren.drawRoundedRectOutline(pill.expanded(2.5f), nxui::Color::white(), h * 0.5f + 2.5f, 2.0f);
            }
            ren.drawText(lbl, {pill.center().x - tsz.x * 0.5f, pill.center().y - tsz.y * 0.5f - 0.5f},
                         &m_fonts.micro, nxui::Color::white());
        } else {
            const nxui::Color bg = pal.isDark ? nxui::Color(0x161B24C0u) : pal.surfacePill;
            draw::drawSurface(ren, pill, h * 0.5f, pal, glassTarget, pal.useLiquidGlass ? nullptr : &bg);
            ren.drawText(lbl, {pill.center().x - tsz.x * 0.5f, pill.center().y - tsz.y * 0.5f - 0.5f},
                         &m_fonts.micro, pal.textSecondary);
        }
        x += w + gap;
    }

    // Subtle D-Up navigation hint (only the top-left Discord pill displays [L])
    if (!m_categoryBarFocused && x + 48.f < 900.f) {
        const char* hint = "D-Up";
        const nxui::Vec2 hsz = m_fonts.micro.measure(hint);
        const nxui::Rect hr{x + 2.f, y + 3.f, hsz.x + 14.f, h - 6.f};
        const nxui::Color hbg = pal.isDark ? nxui::Color(0x161B2496u) : pal.surfacePill.withAlpha(0.72f);
        ren.drawRoundedRect(hr, hbg, hr.height * 0.5f);
        ren.drawText(hint, {hr.center().x - hsz.x * 0.5f, hr.center().y - hsz.y * 0.5f - 0.5f},
                     &m_fonts.micro, pal.textMuted);
    }
}

void ChrysalisApp::renderNowPlayingHomePill(nxui::Renderer& ren, int glassTarget) {
    if (!m_cfg.showNowPlayingPill || m_musicOpen || m_overlay != OverlayScreen::None ||
        m_settingsOpen || m_socialOpen || m_lockScreenOpen || m_movingIcon) {
        return;
    }
    const bool ytActive = m_ytMusic.isActive();
    const bool spActive = !ytActive && m_spotifySnap.signedIn && m_spotifySnap.now.active && !m_spotifySnap.now.track.empty();
    std::string trackLabel;
    if (ytActive) {
        const auto yt = m_ytMusic.nowPlayingSummary();
        trackLabel = yt.title.empty() ? "YouTube Music" : yt.title;
        if (!yt.artist.empty()) trackLabel += " • " + yt.artist;
    } else if (spActive) {
        trackLabel = m_spotifySnap.now.track;
        if (!m_spotifySnap.now.artist.empty()) trackLabel += " • " + m_spotifySnap.now.artist;
    } else if (m_cfg.enableBgm && !m_safeModeRecovery && m_audio.isReady()) {
        trackLabel = m_audio.currentTrackName();
    }
    if (trackLabel.empty()) return;

    const auto& pal = m_theme.palette();
    const bool showMiniFft = m_cfg.showFftVisualizer && m_fftActive && !spActive;
    const float fftW = showMiniFft ? 48.f : 0.f;
    const std::string ell = draw::ellipsize(trackLabel, m_fonts.micro, showMiniFft ? 190.f : 230.f);
    const nxui::Vec2 tsz = m_fonts.micro.measure(ell);

    const float pillH = 30.f;
    const float pillW = 32.f + tsz.x + (showMiniFft ? (10.f + fftW + 10.f) : 14.f);
    // Right-aligned cleanly underneath top-right status bar (shifts left in FullGrid to clear Zoom pill!)
    float pillX = kScreenW - 26.f - pillW;
    if (m_cfg.layoutMode == HomeLayoutMode::FullGrid && m_gridZoomOutRect.width > 4.f) {
        pillX = std::min(pillX, m_gridZoomOutRect.x - 16.f - pillW);
    }
    float pillY = 70.f;
    if (m_cfg.layoutMode == HomeLayoutMode::DeckStage) {
        const bool showCatBar = m_cfg.showCategoryPills && m_activeFolder.empty() &&
                                m_searchQuery.empty() && !m_movingIcon;
        pillY = showCatBar ? 68.f : 204.f;
    }
    const nxui::Rect pill{pillX, pillY, pillW, pillH};
    m_nowPlayingPillRect = pill;

    const nxui::Color pillBg = pal.isDark ? nxui::Color(0x161B24DCu) : pal.surfacePill;
    draw::drawSurface(ren, pill, pillH * 0.5f, pal, glassTarget, pal.useLiquidGlass ? nullptr : &pillBg);
    const nxui::Color accent = ytActive ? nxui::Color(0xFF4258FFu)
                             : (spActive ? nxui::Color(0x1ED760FFu) : pal.accentMint);
    ren.drawRoundedRectOutline(pill, accent.withAlpha(0.70f), pillH * 0.5f, 1.3f);

    bool drewBrand = false;
    if (ytActive) {
        drewBrand = draw::drawUiIconContain(ren, draw::UiIconId::BrandYtMusic,
                                            {pill.x + 9.f, pill.center().y - 8.f, 16.f, 16.f}, accent);
    } else if (spActive) {
        drewBrand = draw::drawUiIconContain(ren, draw::UiIconId::BrandSpotify,
                                            {pill.x + 9.f, pill.center().y - 8.f, 16.f, 16.f}, accent);
    }
    if (!drewBrand) {
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kMusic,
                                {pill.x + 17.f, pill.center().y}, accent, 16.f);
    }
    ren.drawText(ell, {pill.x + 30.f, pill.center().y - tsz.y * 0.5f - 0.5f},
                 &m_fonts.micro, pal.textPrimary);

    if (showMiniFft) {
        const nxui::Rect fftR{pill.right() - fftW - 10.f, pill.y + 6.f, fftW, pillH - 12.f};
        draw::drawFftVisualizer(ren, m_theme, fftR, m_fftBands, 10, 0.95f, false);
    }
}

void ChrysalisApp::renderGreetingPill(nxui::Renderer& ren, int glassTarget) {
    if (!m_cfg.showGreetingBanner || m_greetingTimer <= 0.f || m_greetingText.empty() ||
        m_toastTimer > 0.f || m_movingIcon || m_overlay != OverlayScreen::None || m_settingsOpen ||
        m_socialOpen || m_musicOpen || m_lockScreenOpen) {
        return;
    }
    const auto& pal = m_theme.palette();
    // Smooth fade-in (first 0.35s) and fade-out (last 0.55s)
    const float elapsed = 3.2f - m_greetingTimer;
    const float fadeIn  = std::clamp(elapsed / 0.35f, 0.f, 1.f);
    const float fadeOut = std::clamp(m_greetingTimer / 0.55f, 0.f, 1.f);
    const float alpha   = std::min(fadeIn, fadeOut);
    if (alpha <= 0.02f) return;

    const std::string txt = draw::ellipsize(m_greetingText, m_fonts.small, 520.f);
    const nxui::Vec2 tsz = m_fonts.small.measure(txt);
    const float pw = tsz.x + 54.f;
    const bool showCatBar = m_cfg.showCategoryPills && m_activeFolder.empty() && m_searchQuery.empty();
    float py = showCatBar ? 104.f : 74.f;
    if (m_cfg.layoutMode == HomeLayoutMode::DeckStage) {
        py = showCatBar ? 252.f : 222.f;
    }
    const float slideY = (1.f - fadeIn) * -10.f;
    const nxui::Rect pill{(kScreenW - pw) * 0.5f, py + slideY, pw, 36.f};

    (void)glassTarget;
    draw::drawShadow(ren, pill, 18.f, 0.18f * alpha);
    const nxui::Color bg = (pal.isDark ? nxui::Color(0x161B24EAu) : nxui::Color(0xFCFDFFF2u)).withAlpha(0.92f * alpha);
    ren.drawRoundedRect(pill, bg, 18.f);
    ren.drawRoundedRectOutline(pill, pal.accentMint.withAlpha(0.75f * alpha), 18.f, 1.4f);
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSparkle,
                            {pill.x + 21.f, pill.center().y}, pal.accentMint.withAlpha(alpha), 17.f);
    ren.drawText(txt, {pill.x + 36.f, pill.center().y - tsz.y * 0.5f - 0.5f},
                 &m_fonts.small, pal.textPrimary.withAlpha(alpha));
}

void ChrysalisApp::renderReturnCaptureOverlay(nxui::Renderer& ren) {
    if (!m_returnCapTex || !m_returnCapTex->valid() || m_returnCapDuration <= 0.001f) return;
    const float p = std::clamp(1.f - (m_returnCapTimer / m_returnCapDuration), 0.f, 1.f);
    const float ease = 1.f - (1.f - p) * (1.f - p) * (1.f - p);

    if (m_cfg.returnAnimStyle == 1) {
        // Crossfade style
        const float alpha = 1.f - ease;
        const float inset = ease * 18.f;
        const nxui::Rect r{inset, inset * 0.5625f, kScreenW - inset * 2.f, kScreenH - inset * 1.125f};
        draw::drawTextureCoverRounded(ren, m_returnCapTex.get(), r, ease * 18.f,
                                      nxui::Color::white().withAlpha(alpha));
    } else {
        // Smooth Shrink-to-Slot style (style == 0)
        nxui::Rect target{48.f, 470.f, 136.f, 136.f};
        if (m_selectedIndex >= 0 && m_selectedIndex < static_cast<int>(m_tileHitRects.size()) &&
            m_tileHitRects[m_selectedIndex].width > 10.f) {
            target = m_tileHitRects[m_selectedIndex];
        } else if (!m_tileHitRects.empty() && m_tileHitRects[0].width > 10.f) {
            target = m_tileHitRects[0];
        }
        const nxui::Rect cur{
            nxui::lerpf(0.f, target.x, ease),
            nxui::lerpf(0.f, target.y, ease),
            nxui::lerpf(kScreenW, target.width, ease),
            nxui::lerpf(kScreenH, target.height, ease),
        };
        const float rad = ease * 22.f;
        const float alpha = (p < 0.65f) ? 1.f : std::clamp((1.f - p) / 0.35f, 0.f, 1.f);
        draw::drawShadow(ren, cur, rad, 0.32f * alpha);
        draw::drawTextureCoverRounded(ren, m_returnCapTex.get(), cur, rad,
                                      nxui::Color::white().withAlpha(alpha));
    }
}

void ChrysalisApp::renderOledIdleDimOverlay(nxui::Renderer& ren) {
    if (m_oledDimAlpha <= 0.004f) return;
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, m_oledDimAlpha));
}

void ChrysalisApp::renderMoveBanner(nxui::Renderer& ren, int glassTarget) {
    const auto& pal = m_theme.palette();
    const LibraryEntry* sel = selectedEntry();
    const std::string title = sel ? LibraryManager::displayTitle(*sel, m_cfg) : "Icon";
    const std::string label = "Moving: " + draw::ellipsize(title, m_fonts.small, 165.f);
    const nxui::Vec2 lsz = m_fonts.small.measure(label);

    const float doneW = 62.f;
    const float cancelW = 68.f;
    const float pillW = std::min(540.f, 14.f + 24.f + lsz.x + 14.f + doneW + 8.f + cancelW + 10.f);
    const nxui::Rect pill{(kScreenW - pillW) * 0.5f, 18.f, pillW, 46.f};
    const nxui::Color gold(0xFFB830FFu);

    draw::drawSurface(ren, pill, 23.f, pal, glassTarget);
    ren.drawRoundedRectOutline(pill, gold, 23.f, 2.0f);

    const float cy = pill.center().y;
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kMove, {pill.x + 22.f, cy}, gold, 19.f);
    ren.drawText(label, {pill.x + 38.f, cy - lsz.y * 0.5f - 0.5f}, &m_fonts.small, pal.textPrimary);

    m_moveCancelRect = {pill.right() - cancelW - 8.f, pill.y + 8.f, cancelW, 30.f};
    m_moveDoneRect   = {m_moveCancelRect.x - doneW - 6.f, pill.y + 8.f, doneW, 30.f};

    ren.drawRoundedRect(m_moveDoneRect, pal.accentMint, 15.f);
    nxui::Vec2 dsz = m_fonts.micro.measure("Done");
    ren.drawText("Done", {m_moveDoneRect.center().x - dsz.x * 0.5f, m_moveDoneRect.center().y - dsz.y * 0.5f - 0.5f},
                 &m_fonts.micro, nxui::Color::white());

    ren.drawRoundedRect(m_moveCancelRect, pal.cardSubtle, 15.f);
    ren.drawRoundedRectOutline(m_moveCancelRect, pal.surfacePillBorder, 15.f, 1.f);
    nxui::Vec2 csz = m_fonts.micro.measure("Cancel");
    ren.drawText("Cancel", {m_moveCancelRect.center().x - csz.x * 0.5f, m_moveCancelRect.center().y - csz.y * 0.5f - 0.5f},
                 &m_fonts.micro, pal.textSecondary);
}

void ChrysalisApp::renderMoveDockHints(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const float pillY = m_dockLayout.pillRect.center().y - 14.f;
    float w1 = 0.f, w2 = 0.f;
    draw::drawButtonHintPill(ren, m_fonts.small, pal, m_dockLayout.pillRect.x - 242.f, pillY, "D-Pad", "Move", &w1);
    draw::drawButtonHintPill(ren, m_fonts.small, pal, m_dockLayout.pillRect.x - 242.f + w1 + 8.f, pillY, "L/R", "Jump", &w2);

    float rx = m_dockLayout.pillRect.right() + 14.f;
    float rw1 = 0.f;
    draw::drawButtonHintPill(ren, m_fonts.small, pal, rx, pillY, "A", "Place", &rw1);
    draw::drawButtonHintPill(ren, m_fonts.small, pal, rx + rw1 + 8.f, pillY, "B", "Cancel");
}

void ChrysalisApp::renderTopFolderOrSearchPill(nxui::Renderer& ren, int glassTarget) {
    const auto& pal = m_theme.palette();
    if (!m_searchQuery.empty()) {
        std::string label = "Search: \"" + m_searchQuery + "\"";
        label = draw::ellipsize(label, m_fonts.body, 330.f);
        nxui::Vec2 sz = m_fonts.body.measure(label);
        const float w = std::min(440.f, sz.x + 96.f);
        const nxui::Rect pill{(kScreenW - w) * 0.5f, 18.f, w, 46.f};
        draw::drawSurface(ren, pill, 23.f, pal, glassTarget);
        ren.drawRoundedRectOutline(pill, pal.accentMint.withAlpha(0.70f), 23.f, 1.4f);
        float cx = pill.x + 12.f;
        const float cy = pill.center().y;
        cx += draw::drawButtonChip(ren, cx, cy, "B", pal, m_fonts) + 8.f;
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSearch, {cx + 8.f, cy}, pal.accentMint, 18.f);
        cx += 22.f;
        ren.drawText(label, {cx, cy - sz.y * 0.5f - 0.5f}, &m_fonts.body, pal.textPrimary);
        return;
    }
    if (!m_activeFolder.empty()) {
        draw::drawBrandedFolderPill(ren, m_activeFolder,
                                    m_lib.folderTitleForId(m_activeFolder, &m_cfg),
                                    static_cast<int>(m_visible.size()),
                                    pal, m_fonts, glassTarget);
    }
}

void ChrysalisApp::renderHeroShelfHome(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const LibraryEntry* sel = selectedEntry();
    m_heroMoveBtnRect   = {};
    m_heroLayoutBtnRect = {};
    m_heroInfoBtnRect   = {};
    m_moveDoneRect      = {};
    m_moveCancelRect    = {};

    const float shelfY = (m_cfg.shelfRows == 2) ? 404.f : 448.f;
    drawHeroLayer(ren, {0.f, 0.f, kScreenW, pal.useLiquidGlass ? kScreenH : (shelfY + 26.f)}, sel, 0.f);

    // Atmospheric top vignette + dynamic game-accent glow behind hero/shelf transition!
    ren.drawGradientRect({0.f, 0.f, kScreenW, 130.f},
                         nxui::Color(0.f, 0.f, 0.f, 0.30f), nxui::Color(0.f, 0.f, 0.f, 0.f));
    ren.drawGradientRect({0.f, shelfY - 196.f, kScreenW, 216.f},
                         nxui::Color(0.f, 0.f, 0.f, 0.f), nxui::Color(0.f, 0.f, 0.f, 0.64f));
    if (m_cfg.adaptiveAccentGlow) {
        ren.drawGradientRect({0.f, shelfY - 120.f, kScreenW, 124.f},
                             pal.accentMint.withAlpha(0.f), pal.accentMint.withAlpha(0.18f));
    }

    int glassTarget = -1;
    if (pal.useLiquidGlass) {
        const auto blurKey = makeHeroBlurKey(0, sel, pal.glassBlur, 3, m_cfg.shelfRows);
        if (!app().gpu().offscreenReady() || !m_heroBlurCacheValid || !(m_heroBlurKey == blurKey)) {
            ren.captureToOffscreen();
            ren.applyBlur(pal.glassBlur, 3);
            m_heroBlurKey = blurKey;
            m_heroBlurCacheValid = app().gpu().offscreenReady();
        }
        glassTarget = 0;
    }

    const int totalCount = m_lib.totalSwitchCount() + m_lib.totalTicoCount();
    const nxui::Texture* dcAv = (m_cachedDcOnline && !m_cachedDcAvatarUrl.empty())
                                    ? m_social.getAvatarTexture(m_cachedDcAvatarUrl) : nullptr;
    const nxui::Texture* topAv = dcAv ? dcAv : m_sys.profileAvatar();
    draw::drawTopStatusPills(ren, m_sys.status(), m_sys.profileName(), topAv,
                             totalCount, m_cachedRaPoints, pal, m_fonts, glassTarget,
                             m_cachedDcOnline, m_cachedDcFriends, m_cachedDcUnread,
                             m_cfg.showSocTempPill);

    // Center Top Pill: Move Mode Banner OR Console-Branded Folder / Instant Search pill!
    if (m_movingIcon) {
        renderMoveBanner(ren, glassTarget);
    } else if (!m_searchQuery.empty() || !m_activeFolder.empty()) {
        renderTopFolderOrSearchPill(ren, glassTarget);
    }

    // iiSU Quick Category Filter Pill Bar
    renderCategoryPillsBar(ren, 70.f, glassTarget);

    if (sel) {
        const std::string dispTitle = LibraryManager::displayTitle(*sel, m_cfg);
        const float logoTop = (m_cfg.showCategoryPills && m_activeFolder.empty() && m_searchQuery.empty()) ? 106.f : 92.f;
        const float logoBottom = shelfY - 70.f;
        const nxui::Texture* curLogo = m_sgdb.currentLogoFor(sel->key);
        if (curLogo && curLogo->valid() && sel->kind != EntryKind::Folder) {
            draw::drawTextureContain(ren, curLogo,
                                     {38.f, logoTop, 470.f, std::max(80.f, logoBottom - logoTop - 10.f)}, true);
        } else if (sel->kind == EntryKind::Folder || !m_sgdb.isFocusedArtPending()) {
            std::string displayTitle = draw::ellipsize(dispTitle, m_fonts.title, 760.f);
            float ty = logoBottom - 78.f;
            ren.drawText(displayTitle, {40.f, ty + 2.f}, &m_fonts.title, nxui::Color(0.f, 0.f, 0.f, 0.52f));
            ren.drawText(displayTitle, {38.f, ty}, &m_fonts.title, nxui::Color::white());

            std::string sub = (sel->kind == EntryKind::Folder)
                ? (std::to_string(sel->folderItemCount) + " items in folder")
                : sel->publisher;
            if (!sub.empty()) {
                ren.drawText(sub, {40.f, ty + 41.f}, &m_fonts.body, nxui::Color(1.f, 1.f, 1.f, 0.85f));
            }
        }

        float px = 36.f;
        const float py = shelfY - 56.f;
        const float ph = 34.f;

        if (sel->kind == EntryKind::Folder) {
            px += draw::drawStatPill(ren, px, py, ph, sel->folderColorTop,
                                     sel->folderGlyphCp,
                                     std::to_string(sel->folderItemCount) + " Titles", m_fonts) + 10.f;
            draw::drawStatPill(ren, px, py, ph, pal.badgePlatform,
                               draw::icon::kFolder, "Press A to Open", m_fonts);
        } else {
            if (isEntrySuspended(*sel)) {
                px += draw::drawStatPill(ren, px, py, ph, pal.accentMint,
                                         draw::icon::kPlay, "A Resume  •  X Close", m_fonts) + 10.f;
            }
            const uint8_t gameSt = m_cfg.getGameStatus(sel->key);
            if (gameSt >= 1 && gameSt <= 5) {
                px += draw::drawGameStatusStatPill(ren, px, py, ph, gameSt, m_fonts) + 10.f;
            }
            if (m_cachedSelRaMatched && m_cachedSelRaTotal > 0) {
                std::string raStr = std::to_string(m_cachedSelRaUnlocked) + "/" + std::to_string(m_cachedSelRaTotal);
                px += draw::drawStatPill(ren, px, py, ph, pal.badgeTrophy,
                                         draw::icon::kTrophy, raStr, m_fonts) + 10.f;
            }
            if (sel->titleId != 0 || sel->kind == EntryKind::TicoRom) {
                px += draw::drawStatPill(ren, px, py, ph, pal.badgeTime,
                                         draw::icon::kClock, SystemInfo::formatDuration(m_cachedSelPlaySec), m_fonts) + 10.f;
                std::string sessStr = m_cachedSelLaunches > 0
                    ? (std::to_string(m_cachedSelLaunches) + (m_cachedSelLaunches == 1 ? " play" : " plays"))
                    : (sel->kind == EntryKind::TicoRom ? "0 plays" : ("v" + sel->version));
                px += draw::drawStatPill(ren, px, py, ph, pal.badgeSessions,
                                         draw::icon::kHistory, sessStr, m_fonts) + 10.f;
                // Per-game screenshot quick-badge (Switch titles only; tapping jumps straight into Snapshots!)
                const int shotCnt = (sel->titleId != 0) ? cachedShotCountForTitle(sel->titleId) : 0;
                if (shotCnt > 0 && px < 860.f) {
                    const float sw = draw::drawStatPill(ren, px, py, ph, nxui::Color(0xFF6B8BFFu),
                                                        draw::icon::kSnapshots, std::to_string(shotCnt), m_fonts);
                    m_heroShotsPillRect = {px, py, sw, ph};
                    px += sw + 10.f;
                }
            }
            if (px < 880.f) {
                const bool isRetro = !sel->ticoSystem.empty();
                const bool isHb = !isRetro && (sel->hasConsoleOverride
                                               ? (sel->platform == "Homebrew")
                                               : (sel->kind == EntryKind::HomebrewNro));
                const std::string& ptag = !sel->ticoSystem.empty() ? sel->ticoSystem : sel->platform;
                draw::drawPlatformStatPill(ren, px, py, ph, pal.badgePlatform,
                                           ptag, isHb, isRetro, sel->platform, m_fonts);
            }
        }

        const bool showMoveBtn = !m_movingIcon && m_searchQuery.empty() &&
                                 m_categoryFilter == CategoryFilter::All && m_visible.size() > 1;
        const float actW = showMoveBtn ? 160.f : 114.f;
        const nxui::Rect actPill{kScreenW - 28.f - actW, py - 5.f, actW, 44.f};
        draw::drawSurface(ren, actPill, 22.f, pal, glassTarget);
        if (showMoveBtn) {
            m_heroMoveBtnRect   = {actPill.x + 8.f,   actPill.y + 4.f, 44.f, 36.f};
            m_heroLayoutBtnRect = {actPill.x + 58.f,  actPill.y + 4.f, 44.f, 36.f};
            m_heroInfoBtnRect   = {actPill.x + 108.f, actPill.y + 4.f, 44.f, 36.f};
            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kMove,
                                    m_heroMoveBtnRect.center(), pal.textSecondary, 21.f);
        } else {
            m_heroLayoutBtnRect = {actPill.x + 8.f, actPill.y + 4.f, 46.f, 36.f};
            m_heroInfoBtnRect   = {actPill.x + 60.f, actPill.y + 4.f, 46.f, 36.f};
        }

        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kGridView,
                                m_heroLayoutBtnRect.center(), pal.textSecondary, 22.f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kInfo,
                                m_heroInfoBtnRect.center(), pal.accentMint, 24.f);

        const auto pp = m_sgdb.preloadProgress();
        if (pp.active && pp.total > 0 && pp.loaded < pp.total) {
            std::string pt = "Caching Art " + std::to_string(pp.loaded) + "/" + std::to_string(pp.total);
            nxui::Vec2 psz = m_fonts.micro.measure(pt);
            const float pw = psz.x + 34.f;
            const nxui::Rect prePill{actPill.x - pw - 10.f, py + 2.f, pw, 30.f};
            draw::drawSurface(ren, prePill, 15.f, pal, glassTarget);
            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSparkle,
                                    {prePill.x + 15.f, prePill.center().y}, pal.accentMint, 14.f);
            ren.drawText(pt, {prePill.x + 26.f, prePill.center().y - psz.y * 0.5f},
                         &m_fonts.micro, pal.textSecondary);
        }
    }

    const nxui::Rect shelfDeck{0.f, shelfY, kScreenW, kScreenH - shelfY};
    if (pal.useLiquidGlass && glassTarget >= 0) {
        ren.drawLiquidGlass(glassTarget, shelfDeck, 0.f, pal.surfacePill, 0.72f, 0.25f);
        ren.drawRect(shelfDeck, nxui::Color(0x10151C7Au));
        ren.drawRect({0.f, shelfY, kScreenW, 2.f}, pal.accentMint.withAlpha(0.35f));
    } else {
        const nxui::Color deckBg = pal.isDark ? nxui::Color(0x1B1E24FFu) : nxui::Color(0xE8ECF4FFu);
        ren.drawRoundedRect({-8.f, shelfY, kScreenW + 16.f, kScreenH - shelfY + 24.f}, deckBg, 26.f);
        ren.drawRect({0.f, shelfY, kScreenW, 1.5f}, pal.specularTop);
        ren.drawRect({0.f, shelfY + 1.5f, kScreenW, 1.f}, pal.surfacePillBorder);
    }

    m_tileHitRects.clear();
    m_tileHitRects.resize(m_visible.size());

    if (m_visible.empty() && !m_lib.scanning()) {
        const nxui::Rect ec{(kScreenW - 520.f) * 0.5f, shelfY + 26.f, 520.f, 162.f};
        if (!m_searchQuery.empty()) {
            draw::drawEmptyStateCard(ren, m_fonts.body, m_theme, ec, "No Matching Titles",
                                     ("No games matched \"" + m_searchQuery + "\".").c_str(),
                                     "Press B or L3 to Clear Search");
        } else if (m_categoryFilter != CategoryFilter::All) {
            draw::drawEmptyStateCard(ren, m_fonts.body, m_theme, ec,
                                     (std::string("Nothing in ") + categoryFilterLabel(m_categoryFilter)).c_str(),
                                     "Use [-] Quick Actions on any game to tag Playing or Backlog.",
                                     "Press B or D-Up to Show All");
        } else {
            draw::drawEmptyStateCard(ren, m_fonts.body, m_theme, ec, "Folder Is Empty",
                                     "Add titles using [-] Quick Actions or Manage Software.",
                                     "Press B to Go Back");
        }
    }

    const int rows = m_cfg.shelfRows;
    const float tileSz = (rows == 1) ? 136.f : 96.f;
    const float gapX = 20.f;
    const float gapY = 14.f;
    const float padLeft = 44.f;
    const float topPad = (rows == 1) ? 28.f : 18.f;
    const float stepX = tileSz + gapX;

    const int selCol = (rows == 1) ? m_selectedIndex : (m_selectedIndex / 2);
    const float selCenterX = padLeft + selCol * stepX + tileSz * 0.5f;
    const int totalCols = (static_cast<int>(m_visible.size()) + rows - 1) / rows;
    const float maxScroll = std::max(0.f, padLeft * 2.f + totalCols * stepX - gapX - kScreenW);
    m_targetScrollX = std::clamp(selCenterX - kScreenW * 0.42f, 0.f, maxScroll);

    ren.pushClipRect({0.f, shelfY, kScreenW, kScreenH - shelfY - 68.f});

    // Smooth 180ms cubic ease-out folder enter/exit dive offset
    const float fInv = 1.f - m_folderTransAnim;
    const float folderSlideY = (fInv > 0.002f) ? ((m_folderTransEntering ? 18.f : -12.f) * fInv * fInv * fInv) : 0.f;

    int focusedDrawIdx = -1;
    for (int i = 0; i < static_cast<int>(m_visible.size()); ++i) {
        const int col = (rows == 1) ? i : (i / 2);
        const int row = (rows == 1) ? 0 : (i % 2);
        const float tx = padLeft + col * stepX - m_scrollX;
        const float ty = shelfY + topPad + row * (tileSz + gapY) + folderSlideY;
        const nxui::Rect r{tx, ty, tileSz, tileSz};
        m_tileHitRects[i] = r;

        if (tx + tileSz < -40.f || tx > kScreenW + 40.f) continue;

        if (!m_dockFocused && !m_categoryBarFocused && i == m_selectedIndex) {
            focusedDrawIdx = i;
            continue;
        }
        const auto& e = *m_visible[i];
        if (e.kind == EntryKind::Folder) {
            auto peek = collectFolderPeekIcons(e);
            draw::drawChrysalisFolder(ren, r, e, false, m_time, pal, m_fonts, glassTarget, peek);
        } else {
            const bool isPlaying = isEntrySuspended(e);
            const bool isGift = m_cfg.giftWrapNewInstalls && e.kind == EntryKind::SwitchTitle && !m_cfg.isGiftSeen(e.key);
            draw::drawChrysalisGameTile(ren, r, e, false, m_time, pal, m_fonts,
                                     m_cfg.isFavorite(e.titleId), glassTarget, isPlaying, isGift,
                                     m_cfg.showPlatformBadges, m_cfg.getGameStatus(e.key));
        }
        if (!m_movingIcon && m_touchHoldTileIdx == i && m_touchHoldTimer > 0.08f) {
            const float prog = (m_touchHoldTimer - 0.08f) / 0.27f;
            const float rad = std::min(pal.tileRadius, r.width * 0.22f);
            draw::drawMoveChargeRing(ren, r, rad, prog);
        }
    }

    if (focusedDrawIdx >= 0 && !m_movingIcon) {
        const auto& e = *m_visible[focusedDrawIdx];
        float liftProg = 0.f;
        if (m_holdAActive && m_holdATimer > 0.08f) {
            liftProg = std::clamp((m_holdATimer - 0.08f) / 0.27f, 0.f, 1.f);
        } else if (m_touchHoldTileIdx == focusedDrawIdx && m_touchHoldTimer > 0.08f) {
            liftProg = std::clamp((m_touchHoldTimer - 0.08f) / 0.27f, 0.f, 1.f);
        }
        const float expandPx = tileSz * (0.035f * m_tileSpringVal) + liftProg * 3.5f;
        nxui::Rect r = m_tileHitRects[focusedDrawIdx].expanded(expandPx);
        r.y -= (4.0f * std::max(0.f, m_tileSpringVal) + liftProg * 5.f);

        // Smoothly gliding focus ring across tiles!
        m_focusRingTarget = r;
        m_focusRingTargetValid = true;
        if (!m_focusRingValid) {
            m_focusRingRect = r;
            m_focusRingValid = true;
        } else {
            m_focusRingRect.x      = expSmooth(m_focusRingRect.x,      r.x,      20.f, m_lastDt);
            m_focusRingRect.y      = expSmooth(m_focusRingRect.y,      r.y,      20.f, m_lastDt);
            m_focusRingRect.width  = expSmooth(m_focusRingRect.width,  r.width,  20.f, m_lastDt);
            m_focusRingRect.height = expSmooth(m_focusRingRect.height, r.height, 20.f, m_lastDt);
        }
        const float ringRad = std::min(pal.tileRadius, m_focusRingRect.width * 0.22f);
        draw::drawMintGlowRing(ren, m_focusRingRect, ringRad, m_time, pal);

        if (e.kind == EntryKind::Folder) {
            auto peek = collectFolderPeekIcons(e);
            draw::drawChrysalisFolder(ren, r, e, false, m_time, pal, m_fonts, glassTarget, peek);
        } else {
            const bool isPlaying = isEntrySuspended(e);
            const bool isGift = m_cfg.giftWrapNewInstalls && e.kind == EntryKind::SwitchTitle && !m_cfg.isGiftSeen(e.key);
            draw::drawChrysalisGameTile(ren, r, e, false, m_time, pal, m_fonts,
                                     m_cfg.isFavorite(e.titleId), glassTarget, isPlaying, isGift,
                                     m_cfg.showPlatformBadges, m_cfg.getGameStatus(e.key));
        }
        if (m_tileGleamTimer > 0.005f) {
            draw::drawTileGlossGleam(ren, r, 1.f - (m_tileGleamTimer / 0.26f));
        }
        if (liftProg > 0.01f) {
            const float rad = std::min(pal.tileRadius, r.width * 0.22f);
            draw::drawMoveChargeRing(ren, r, rad, liftProg);
        }
    }

    ren.popClipRect();

    // Draw picked-up tile UNCLIPPED above the shelf so glow, badge & directional arrows pop cleanly!
    if (m_movingIcon && focusedDrawIdx >= 0 && focusedDrawIdx < static_cast<int>(m_visible.size())) {
        const auto& e = *m_visible[focusedDrawIdx];
        const float bob = std::sin(m_time * 6.0f) * 2.5f;
        nxui::Rect r = m_tileHitRects[focusedDrawIdx].expanded(8.f);
        r.y -= (7.f + bob);
        const float rad = std::min(pal.tileRadius, r.width * 0.22f);
        draw::drawShadow(ren, {r.x, r.y + 10.f, r.width, r.height}, rad, 0.36f);
        if (e.kind == EntryKind::Folder) {
            auto peek = collectFolderPeekIcons(e);
            draw::drawChrysalisFolder(ren, r, e, false, m_time, pal, m_fonts, glassTarget, peek);
        } else {
            const bool isPlaying = isEntrySuspended(e);
            const bool isGift = m_cfg.giftWrapNewInstalls && e.kind == EntryKind::SwitchTitle && !m_cfg.isGiftSeen(e.key);
            draw::drawChrysalisGameTile(ren, r, e, false, m_time, pal, m_fonts,
                                     m_cfg.isFavorite(e.titleId), glassTarget, isPlaying, isGift,
                                     m_cfg.showPlatformBadges, m_cfg.getGameStatus(e.key));
        }
        const int count = static_cast<int>(m_visible.size());
        const bool canL = (rows == 1) ? (focusedDrawIdx > 0) : (focusedDrawIdx - 2 >= 0);
        const bool canR = (rows == 1) ? (focusedDrawIdx + 1 < count)
                                      : (focusedDrawIdx + 2 < count || (focusedDrawIdx + 1 < count && (focusedDrawIdx % 2) == 1));
        const bool canU = (rows == 2) && ((focusedDrawIdx % 2) == 1);
        const bool canD = (rows == 2) && ((focusedDrawIdx % 2) == 0 && focusedDrawIdx + 1 < count);
        draw::drawMoveTileOverlay(ren, r, rad, m_time, focusedDrawIdx + 1, canL, canR, canU, canD, m_fonts);
    }

    if (m_lib.scanning() && m_visible.size() <= 4) {
        const std::string s = "Scanning Switch & Tico libraries...";
        nxui::Vec2 sz = m_fonts.body.measure(s);
        ren.drawText(s, {(kScreenW - sz.x) * 0.5f, shelfY + 95.f}, &m_fonts.body, pal.textSecondary);
    }

    renderCustomBottomDock(ren, pal, glassTarget);
    if (m_movingIcon) {
        renderMoveDockHints(ren);
    } else {
        const float pillY = m_dockLayout.pillRect.center().y - 14.f;
        float w1 = 0.f;
        draw::drawButtonHintPill(ren, m_fonts.small, pal, m_dockLayout.pillRect.x - 216.f, pillY, "-", "Actions", &w1);
        draw::drawButtonHintPill(ren, m_fonts.small, pal, m_dockLayout.pillRect.x - 216.f + w1 + 8.f, pillY, "Y", "Info");
        float rw1 = 0.f;
        draw::drawButtonHintPill(ren, m_fonts.small, pal, m_dockLayout.pillRect.right() + 14.f, pillY, "R", "Quick", &rw1);
        draw::drawButtonHintPill(ren, m_fonts.small, pal, m_dockLayout.pillRect.right() + 14.f + rw1 + 8.f, pillY, "+", "Power");
    }
}

void ChrysalisApp::renderFullGridHome(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const LibraryEntry* sel = selectedEntry();
    m_moveDoneRect   = {};
    m_moveCancelRect = {};

    int glassTarget = -1;
    if (pal.useLiquidGlass) {
        const auto blurKey = makeHeroBlurKey(1, sel, pal.glassBlur, 3, 1);
        if (!app().gpu().offscreenReady() || !m_heroBlurCacheValid || !(m_heroBlurKey == blurKey)) {
            drawHeroLayer(ren, {0.f, 0.f, kScreenW, kScreenH}, sel, 0.f);
            ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.25f));
            ren.captureToOffscreen();
            ren.applyBlur(pal.glassBlur, 3);
            m_heroBlurKey = blurKey;
            m_heroBlurCacheValid = app().gpu().offscreenReady();
        }
        ren.drawOffscreen(0, {0.f, 0.f, kScreenW, kScreenH});
        glassTarget = 0;
    } else if (const auto* wall = m_theme.wallpaper()) {
        draw::drawTextureCoverRounded(ren, wall, {0.f, 0.f, kScreenW, kScreenH}, 0.f);
        ren.drawRect({0.f, 0.f, kScreenW, kScreenH},
                     pal.isDark ? nxui::Color(0x14171CB8u) : nxui::Color(0xEEF0F4CCu));
    } else {
        draw::drawChrysalisPatternBg(ren, pal, m_time);
    }

    const nxui::Texture* dcAv = (m_cachedDcOnline && !m_cachedDcAvatarUrl.empty())
                                    ? m_social.getAvatarTexture(m_cachedDcAvatarUrl) : nullptr;
    const nxui::Texture* topAv = dcAv ? dcAv : m_sys.profileAvatar();
    draw::drawTopStatusPills(ren, m_sys.status(), m_sys.profileName(), topAv,
                             m_lib.totalSwitchCount() + m_lib.totalTicoCount(),
                             m_cachedRaPoints, pal, m_fonts, glassTarget,
                             m_cachedDcOnline, m_cachedDcFriends, m_cachedDcUnread,
                             m_cfg.showSocTempPill);

    // Center Top Pill: Move Banner OR Console-Branded Folder / Search pill OR Title Pill!
    if (m_movingIcon) {
        renderMoveBanner(ren, glassTarget);
    } else if (!m_searchQuery.empty() || !m_activeFolder.empty()) {
        renderTopFolderOrSearchPill(ren, glassTarget);
    } else if (sel) {
        std::string titleText = draw::ellipsize(LibraryManager::displayTitle(*sel, m_cfg), m_fonts.body, 380.f);
        nxui::Vec2 sz = m_fonts.body.measure(titleText);
        const float pw = std::max(180.f, sz.x + 42.f);
        const nxui::Rect pill{(kScreenW - pw) * 0.5f, 18.f, pw, 46.f};
        draw::drawSurface(ren, pill, 23.f, pal, glassTarget);
        ren.drawText(titleText, {pill.center().x - sz.x * 0.5f, pill.center().y - sz.y * 0.5f - 1.f},
                     &m_fonts.body, pal.textPrimary);
    }

    // iiSU Category Filter Pills + 3DS-Style Live Grid Zoom Pill ([- 5x +]) + "Jump Back In" Chip!
    const bool showCatBar = m_cfg.showCategoryPills && m_activeFolder.empty() &&
                            m_searchQuery.empty() && !m_movingIcon;
    if (showCatBar) {
        renderCategoryPillsBar(ren, 70.f, glassTarget);
    }

    // 3DS-style Live Grid Zoom Pill at top-right (y=70)
    if (!m_movingIcon) {
        const float zpW = 104.f;
        const float zpH = 28.f;
        const nxui::Rect zoomPill{kScreenW - 26.f - zpW, 70.f, zpW, zpH};
        draw::drawSurface(ren, zoomPill, 14.f, pal, glassTarget);
        m_gridZoomOutRect = {zoomPill.x + 4.f, zoomPill.y + 3.f, 28.f, 22.f};
        m_gridZoomInRect  = {zoomPill.right() - 32.f, zoomPill.y + 3.f, 28.f, 22.f};
        ren.drawRoundedRect(m_gridZoomOutRect, pal.cardSubtle, 11.f);
        ren.drawRoundedRect(m_gridZoomInRect, pal.cardSubtle, 11.f);
        ren.drawText("-", {m_gridZoomOutRect.center().x - 3.5f, m_gridZoomOutRect.center().y - 8.f},
                     &m_fonts.small, m_cfg.gridColumns < 7 ? pal.textPrimary : pal.textMuted);
        ren.drawText("+", {m_gridZoomInRect.center().x - 4.5f, m_gridZoomInRect.center().y - 8.f},
                     &m_fonts.small, m_cfg.gridColumns > 4 ? pal.accentMint : pal.textMuted);
        const std::string zLbl = std::to_string(activeGridCols(m_cfg)) + "x";
        const nxui::Vec2 zsz = m_fonts.micro.measure(zLbl);
        ren.drawText(zLbl, {zoomPill.center().x - zsz.x * 0.5f, zoomPill.center().y - zsz.y * 0.5f - 0.5f},
                     &m_fonts.micro, pal.textPrimary);

        // Sleek "Jump Back In" suspended / recent chip (V1-H28: resolves suspended homebrew too!)
        if (!showCatBar) {
            const LibraryEntry* jumpEnt = nullptr;
            bool jumpIsSuspended = false;
            std::string jumpTitle;
            if (m_daemon.hasSuspendedApp()) {
                jumpIsSuspended = true;
                if (m_daemon.suspendedIsHomebrew() && !m_daemon.suspendedHomebrewKey().empty()) {
                    jumpEnt = m_lib.findByKey(m_daemon.suspendedHomebrewKey());
                } else if (!m_daemon.suspendedIsHomebrew()) {
                    jumpEnt = m_lib.findByTitleId(m_daemon.suspendedAppId());
                }
                const bool susLockedHidden = (jumpEnt && m_cfg.isLocked(jumpEnt->key) && m_activeFolder != "locked");
                if (!susLockedHidden) {
                    jumpTitle = jumpEnt ? LibraryManager::displayTitle(*jumpEnt, m_cfg) : suspendedDisplayName();
                }
            } else {
                for (auto* e : m_visible) {
                    if (e && e->kind != EntryKind::Folder) {
                        jumpEnt = e;
                        jumpTitle = LibraryManager::displayTitle(*e, m_cfg);
                        break;
                    }
                }
            }
            if (!jumpTitle.empty()) {
                std::string jTxt = (jumpIsSuspended ? "Resume: " : "Jump Back In: ") +
                                   draw::ellipsize(jumpTitle, m_fonts.micro, 180.f);
                const nxui::Vec2 jsz = m_fonts.micro.measure(jTxt);
                const nxui::Rect jp{28.f, 70.f, jsz.x + 42.f, 28.f};
                m_jumpBackInRect = jp;
                draw::drawSurface(ren, jp, 14.f, pal, glassTarget);
                ren.drawRoundedRectOutline(jp, pal.accentMint.withAlpha(jumpIsSuspended ? 0.85f : 0.45f), 14.f, 1.3f);
                ren.drawCircle({jp.x + 15.f, jp.center().y}, 4.5f, pal.accentMint);
                ren.drawText(jTxt, {jp.x + 28.f, jp.center().y - jsz.y * 0.5f - 0.5f},
                             &m_fonts.micro, pal.textPrimary);
            }
        }
    }

    // iiSU / Chrysalis Frosted Rounded Grid Tray
    const float trayTop = 106.f;
    const float trayBot = 636.f;
    const nxui::Rect tray{24.f, trayTop, kScreenW - 48.f, trayBot - trayTop};
    const nxui::Color trayBg = pal.useLiquidGlass ? pal.surfacePill
                             : (pal.isDark ? nxui::Color(0x1A1D24D8u) : nxui::Color(0xFAFDFEE4u));
    draw::drawSurface(ren, tray, 26.f, pal, glassTarget, pal.useLiquidGlass ? nullptr : &trayBg);

    if (m_visible.empty() && !m_lib.scanning()) {
        const nxui::Rect ec{tray.center().x - 270.f, tray.center().y - 105.f, 540.f, 210.f};
        if (!m_searchQuery.empty()) {
            draw::drawEmptyStateCard(ren, m_fonts.body, m_theme, ec, "No Matching Titles",
                                     ("No titles matched \"" + m_searchQuery + "\".").c_str(),
                                     "Press B or L3 to Clear Search");
        } else if (m_categoryFilter != CategoryFilter::All) {
            draw::drawEmptyStateCard(ren, m_fonts.body, m_theme, ec,
                                     (std::string("No Titles in ") + categoryFilterLabel(m_categoryFilter)).c_str(),
                                     "Tag games with [-] Quick Actions or pick another filter pill.",
                                     "Press B or D-Up to Show All");
        } else {
            draw::drawEmptyStateCard(ren, m_fonts.body, m_theme, ec, "This Folder Is Empty",
                                     "Assign games via [-] Quick Actions or Game Details -> Manage.",
                                     "Press B to Go Back");
        }
    }

    m_tileHitRects.clear();
    m_tileHitRects.resize(m_visible.size());

    const auto gm = computeGridMetrics(activeGridCols(m_cfg));
    const float gridTop = trayTop + 18.f;
    const float gridBottom = trayBot - 12.f;

    const int selRow = m_selectedIndex / gm.cols;
    const int totalRows = (static_cast<int>(m_visible.size()) + gm.cols - 1) / gm.cols;
    const float viewH = gridBottom - gridTop;
    const float contentH = totalRows > 0 ? (totalRows * gm.stepY - gm.gapY) : 0.f;
    const float maxScrollY = std::max(0.f, contentH - (viewH - 12.f));
    const float focusY = selRow * gm.stepY;
    if (focusY - m_targetGridScrollY > (viewH - gm.tileSz - 12.f))
        m_targetGridScrollY = focusY - (viewH - gm.tileSz - 12.f);
    if (focusY - m_targetGridScrollY < 0.f)
        m_targetGridScrollY = focusY;
    m_targetGridScrollY = std::clamp(m_targetGridScrollY, 0.f, maxScrollY);

    ren.pushClipRect({tray.x + 4.f, trayTop + 4.f, tray.width - 8.f, tray.height - 8.f});

    // Smooth 180ms cubic ease-out folder enter/exit dive offset
    const float fInv = 1.f - m_folderTransAnim;
    const float folderSlideY = (fInv > 0.002f) ? ((m_folderTransEntering ? 20.f : -14.f) * fInv * fInv * fInv) : 0.f;

    int focusedDrawIdx = -1;
    nxui::Rect focusedCalloutTileRect{};
    bool hasFocusedCallout = false;
    for (int i = 0; i < static_cast<int>(m_visible.size()); ++i) {
        const int col = i % gm.cols;
        const int row = i / gm.cols;
        const float tx = gm.startX + col * (gm.tileSz + gm.gapX);
        const float ty = gridTop + row * gm.stepY - m_gridScrollY + folderSlideY;
        const nxui::Rect r{tx, ty, gm.tileSz, gm.tileSz};
        m_tileHitRects[i] = r;

        if (ty + gm.tileSz < trayTop - 20.f || ty > trayBot + 20.f) continue;

        if (!m_dockFocused && !m_categoryBarFocused && i == m_selectedIndex) {
            focusedDrawIdx = i;
            continue;
        }
        const auto& e = *m_visible[i];
        if (e.kind == EntryKind::Folder) {
            auto peek = collectFolderPeekIcons(e);
            draw::drawChrysalisFolder(ren, r, e, false, m_time, pal, m_fonts, glassTarget, peek);
        } else {
            const bool isPlaying = isEntrySuspended(e);
            const bool isGift = m_cfg.giftWrapNewInstalls && e.kind == EntryKind::SwitchTitle && !m_cfg.isGiftSeen(e.key);
            draw::drawChrysalisGameTile(ren, r, e, false, m_time, pal, m_fonts,
                                     m_cfg.isFavorite(e.titleId), glassTarget, isPlaying, isGift,
                                     m_cfg.showPlatformBadges, m_cfg.getGameStatus(e.key));
        }
        if (!m_movingIcon && m_touchHoldTileIdx == i && m_touchHoldTimer > 0.08f) {
            const float prog = (m_touchHoldTimer - 0.08f) / 0.27f;
            const float rad = std::min(pal.tileRadius, r.width * 0.22f);
            draw::drawMoveChargeRing(ren, r, rad, prog);
        }
    }

    if (focusedDrawIdx >= 0 && !m_movingIcon) {
        const auto& e = *m_visible[focusedDrawIdx];
        float liftProg = 0.f;
        if (m_holdAActive && m_holdATimer > 0.08f) {
            liftProg = std::clamp((m_holdATimer - 0.08f) / 0.27f, 0.f, 1.f);
        } else if (m_touchHoldTileIdx == focusedDrawIdx && m_touchHoldTimer > 0.08f) {
            liftProg = std::clamp((m_touchHoldTimer - 0.08f) / 0.27f, 0.f, 1.f);
        }
        const float expandPx = gm.tileSz * (0.035f * m_tileSpringVal) + liftProg * 3.5f;
        nxui::Rect r = m_tileHitRects[focusedDrawIdx].expanded(expandPx);
        r.y -= (4.0f * std::max(0.f, m_tileSpringVal) + liftProg * 5.f);

        m_focusRingTarget = r;
        m_focusRingTargetValid = true;
        if (!m_focusRingValid) {
            m_focusRingRect = r;
            m_focusRingValid = true;
        } else {
            m_focusRingRect.x      = expSmooth(m_focusRingRect.x,      r.x,      20.f, m_lastDt);
            m_focusRingRect.y      = expSmooth(m_focusRingRect.y,      r.y,      20.f, m_lastDt);
            m_focusRingRect.width  = expSmooth(m_focusRingRect.width,  r.width,  20.f, m_lastDt);
            m_focusRingRect.height = expSmooth(m_focusRingRect.height, r.height, 20.f, m_lastDt);
        }
        const float ringRad = std::min(pal.tileRadius, m_focusRingRect.width * 0.22f);
        draw::drawMintGlowRing(ren, m_focusRingRect, ringRad, m_time, pal);

        if (e.kind == EntryKind::Folder) {
            auto peek = collectFolderPeekIcons(e);
            draw::drawChrysalisFolder(ren, r, e, false, m_time, pal, m_fonts, glassTarget, peek);
        } else {
            const bool isPlaying = isEntrySuspended(e);
            const bool isGift = m_cfg.giftWrapNewInstalls && e.kind == EntryKind::SwitchTitle && !m_cfg.isGiftSeen(e.key);
            draw::drawChrysalisGameTile(ren, r, e, false, m_time, pal, m_fonts,
                                     m_cfg.isFavorite(e.titleId), glassTarget, isPlaying, isGift,
                                     m_cfg.showPlatformBadges, m_cfg.getGameStatus(e.key));
        }
        if (m_tileGleamTimer > 0.005f) {
            draw::drawTileGlossGleam(ren, r, 1.f - (m_tileGleamTimer / 0.26f));
        }
        if (liftProg > 0.01f) {
            const float rad = std::min(pal.tileRadius, r.width * 0.22f);
            draw::drawMoveChargeRing(ren, r, rad, liftProg);
        }
        if (r.bottom() > trayTop && r.y < trayBot) {
            focusedCalloutTileRect = r;
            hasFocusedCallout = true;
        }
    }

    ren.popClipRect();

    // Horizon OS Floating Game-Title Callout Bubble right above (or below on row 0) focused Full Grid tile!
    if (hasFocusedCallout && focusedDrawIdx >= 0 && focusedDrawIdx < static_cast<int>(m_visible.size())) {
        const auto& e = *m_visible[focusedDrawIdx];
        const bool flipBelow = (focusedCalloutTileRect.y < trayTop + 48.f);
        const bool playing = (e.kind != EntryKind::Folder) && isEntrySuspended(e);
        draw::drawFloatingTileCallout(ren, focusedCalloutTileRect,
                                      tray.x + 14.f, tray.right() - 14.f, flipBelow,
                                      LibraryManager::displayTitle(e, m_cfg), playing, pal, m_fonts);
    }

    // Vertical scrollbar inside tray right edge
    if (maxScrollY > 2.f && contentH > 1.f) {
        const nxui::Rect sbTrack{tray.right() - 10.f, tray.y + 18.f, 5.f, tray.height - 36.f};
        draw::drawScrollbar(ren, m_theme, sbTrack, m_gridScrollY / maxScrollY, viewH / contentH);
    }

    // Draw lifted moving tile UNCLIPPED above grid so golden glow, badge & arrows pop cleanly!
    if (m_movingIcon && focusedDrawIdx >= 0 && focusedDrawIdx < static_cast<int>(m_visible.size())) {
        const auto& e = *m_visible[focusedDrawIdx];
        const float bob = std::sin(m_time * 6.0f) * 2.5f;
        nxui::Rect r = m_tileHitRects[focusedDrawIdx].expanded(9.f);
        r.y -= (7.f + bob);
        const float rad = std::min(pal.tileRadius, r.width * 0.22f);
        draw::drawShadow(ren, {r.x, r.y + 10.f, r.width, r.height}, rad, 0.36f);
        if (e.kind == EntryKind::Folder) {
            auto peek = collectFolderPeekIcons(e);
            draw::drawChrysalisFolder(ren, r, e, false, m_time, pal, m_fonts, glassTarget, peek);
        } else {
            const bool isPlaying = isEntrySuspended(e);
            const bool isGift = m_cfg.giftWrapNewInstalls && e.kind == EntryKind::SwitchTitle && !m_cfg.isGiftSeen(e.key);
            draw::drawChrysalisGameTile(ren, r, e, false, m_time, pal, m_fonts,
                                     m_cfg.isFavorite(e.titleId), glassTarget, isPlaying, isGift,
                                     m_cfg.showPlatformBadges, m_cfg.getGameStatus(e.key));
        }
        const int count = static_cast<int>(m_visible.size());
        const bool canL = (focusedDrawIdx > 0);
        const bool canR = (focusedDrawIdx + 1 < count);
        const bool canU = (focusedDrawIdx - gm.cols >= 0);
        const bool canD = (focusedDrawIdx + gm.cols < count) ||
                          ((focusedDrawIdx / gm.cols) < ((count - 1) / gm.cols));
        draw::drawMoveTileOverlay(ren, r, rad, m_time, focusedDrawIdx + 1, canL, canR, canU, canD, m_fonts);
    }

    renderCustomBottomDock(ren, pal, glassTarget);

    // Pill-wrapped bottom button hints (iiSU / Chrysalis frosted mini-pills!)
    if (m_movingIcon) {
        renderMoveDockHints(ren);
    } else {
        const float pillY = m_dockLayout.pillRect.center().y - 14.f;
        float w1 = 0.f, w2 = 0.f;
        float lx = 26.f;
        draw::drawButtonHintPill(ren, m_fonts.small, pal, lx, pillY, "L3", "Search", &w1);
        lx += w1 + 8.f;
        draw::drawButtonHintPill(ren, m_fonts.small, pal, lx, pillY, "-", "Actions", &w2);
        lx += w2 + 8.f;
        draw::drawButtonHintPill(ren, m_fonts.small, pal, lx, pillY, "RS", "Zoom");

        float rx = m_dockLayout.pillRect.right() + 14.f;
        float rw1 = 0.f, rw2 = 0.f;
        draw::drawButtonHintPill(ren, m_fonts.small, pal, rx, pillY, "Y", "Info", &rw1);
        rx += rw1 + 8.f;
        draw::drawButtonHintPill(ren, m_fonts.small, pal, rx, pillY, "R", "Quick", &rw2);
        rx += rw2 + 8.f;
        draw::drawButtonHintPill(ren, m_fonts.small, pal, rx, pillY, "+", "Power");
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// LAYOUT 2: CINEMA COVER FLOW (600x900 VERTICAL PORTRAIT COVER SHOWCASE)
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::renderCinemaCoversHome(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const LibraryEntry* sel = selectedEntry();
    m_moveDoneRect   = {};
    m_moveCancelRect = {};

    // Full-bleed atmospheric Hero backdrop + dynamic accent wash
    drawHeroLayer(ren, {0.f, 0.f, kScreenW, kScreenH}, sel, 0.f);
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0x090C14A8u));
    if (m_cfg.adaptiveAccentGlow) {
        ren.drawGradientRect({0.f, 120.f, kScreenW, 440.f},
                             pal.accentMint.withAlpha(0.18f), pal.accentMint.withAlpha(0.02f));
    }
    ren.drawGradientRect({0.f, 0.f, kScreenW, 130.f},
                         nxui::Color(0.f, 0.f, 0.f, 0.45f), nxui::Color(0.f, 0.f, 0.f, 0.f));
    ren.drawGradientRect({0.f, 440.f, kScreenW, 280.f},
                         nxui::Color(0.f, 0.f, 0.f, 0.f), nxui::Color(0.f, 0.f, 0.f, 0.78f));

    int glassTarget = -1;
    if (pal.useLiquidGlass) {
        const auto blurKey = makeHeroBlurKey(2, sel, pal.glassBlur, 3, 1);
        if (!app().gpu().offscreenReady() || !m_heroBlurCacheValid || !(m_heroBlurKey == blurKey)) {
            ren.captureToOffscreen();
            ren.applyBlur(pal.glassBlur, 3);
            m_heroBlurKey = blurKey;
            m_heroBlurCacheValid = app().gpu().offscreenReady();
        }
        glassTarget = 0;
    }

    const int totalCount = m_lib.totalSwitchCount() + m_lib.totalTicoCount();
    const nxui::Texture* dcAv = (m_cachedDcOnline && !m_cachedDcAvatarUrl.empty())
                                    ? m_social.getAvatarTexture(m_cachedDcAvatarUrl) : nullptr;
    const nxui::Texture* topAv = dcAv ? dcAv : m_sys.profileAvatar();
    draw::drawTopStatusPills(ren, m_sys.status(), m_sys.profileName(), topAv,
                             totalCount, m_cachedRaPoints, pal, m_fonts, glassTarget,
                             m_cachedDcOnline, m_cachedDcFriends, m_cachedDcUnread,
                             m_cfg.showSocTempPill);

    if (m_movingIcon) {
        renderMoveBanner(ren, glassTarget);
    } else if (!m_searchQuery.empty() || !m_activeFolder.empty()) {
        renderTopFolderOrSearchPill(ren, glassTarget);
    }

    renderCategoryPillsBar(ren, 70.f, glassTarget);

    m_tileHitRects.clear();
    m_tileHitRects.resize(m_visible.size());

    if (m_visible.empty() && !m_lib.scanning()) {
        const nxui::Rect ec{(kScreenW - 540.f) * 0.5f, 220.f, 540.f, 210.f};
        draw::drawEmptyStateCard(ren, m_fonts.body, m_theme, ec, "No Titles to Showcase",
                                 "Clear your active filter or folder to browse your full library.",
                                 "Press B or L to Reset");
    } else if (!m_visible.empty()) {
        const int count = static_cast<int>(m_visible.size());
        const int centerIdx = std::clamp(static_cast<int>(std::round(m_cinemaScroll)), 0, count - 1);
        const float baseW = 224.f;
        const float baseH = 336.f; // Crisp 2:3 portrait cover ratio (600x900)
        const float centerX = kScreenW * 0.5f;
        const float centerY = 304.f;

        // Draw back-to-front so center focused cover cleanly layers above side cards!
        std::vector<int> drawOrder;
        drawOrder.reserve(11);
        for (int dist = 4; dist >= 1; --dist) {
            if (centerIdx - dist >= 0) drawOrder.push_back(centerIdx - dist);
            if (centerIdx + dist < count) drawOrder.push_back(centerIdx + dist);
        }
        drawOrder.push_back(centerIdx);

        for (int idx : drawOrder) {
            const float rel = static_cast<float>(idx) - m_cinemaScroll;
            const float absRel = std::abs(rel);
            const float sign = (rel < 0.f) ? -1.f : 1.f;

            // Smooth perspective curve: center pops big, side cards scale down & tuck cleanly
            const float scale = std::clamp(1.0f - absRel * 0.145f, 0.48f, 1.0f);
            const bool isCenter = (idx == m_selectedIndex && !m_dockFocused && !m_categoryBarFocused);
            const float springMul = isCenter ? (1.0f + 0.065f * m_tileSpringVal) : 1.0f;
            const float w = baseW * scale * springMul;
            const float h = baseH * scale * springMul;

            // Non-linear X fan so adjacent cards don't overlap harshly while outer cards pack neatly
            const float offsetX = sign * (absRel * 218.f - absRel * absRel * 15.f);
            const float liftY = isCenter ? (-10.f - 4.f * std::max(0.f, m_tileSpringVal)) : (absRel * 12.f);
            const nxui::Rect r{centerX + offsetX - w * 0.5f, centerY - h * 0.5f + liftY, w, h};
            m_tileHitRects[idx] = r;

            const auto& e = *m_visible[idx];
            const float focusAnim = std::clamp(1.f - absRel, 0.f, 1.f);
            if (e.kind == EntryKind::Folder) {
                const float sq = std::min(r.width, r.height * 0.72f);
                const nxui::Rect fr{r.center().x - sq * 0.5f, r.center().y - sq * 0.5f, sq, sq};
                auto peek = collectFolderPeekIcons(e);
                draw::drawChrysalisFolder(ren, fr, e, isCenter, m_time, pal, m_fonts, glassTarget, peek);
            } else {
                const nxui::Texture* coverTex = m_sgdb.getCoverTexture(e.key);
                const nxui::Texture* iconTex = (e.iconTex && e.iconTex->valid()) ? e.iconTex.get() : nullptr;
                const std::string& ptag = !e.ticoSystem.empty() ? e.ticoSystem : e.platform;
                draw::drawPortraitCoverTile(ren, m_fonts.small, m_theme, r, coverTex, iconTex,
                                            LibraryManager::displayTitle(e, m_cfg),
                                            isCenter, isCenter ? focusAnim : 0.f,
                                            isEntrySuspended(e), m_cfg.getGameStatus(e.key),
                                            ptag, m_cfg.showPlatformBadges);
            }

            // Soft depth dimming on side cards so center cover shines
            if (absRel > 0.25f) {
                const float dimA = std::clamp((absRel - 0.25f) * 0.14f, 0.f, 0.44f);
                const float rad = std::min(pal.tileRadius, r.width * 0.12f);
                ren.drawRoundedRect(r, nxui::Color(0.f, 0.f, 0.f, dimA), rad);
            }
        }
    }

    // Sleek Hero Info Bar beneath the Cover Flow (y=516..630)
    if (sel) {
        const nxui::Rect infoBar{56.f, 514.f, kScreenW - 112.f, 114.f};
        const nxui::Color infoBg = pal.useLiquidGlass ? pal.surfacePill
                                 : (pal.isDark ? nxui::Color(0x181C24E8u) : nxui::Color(0xFCFDFFF0u));
        draw::drawSurface(ren, infoBar, 24.f, pal, glassTarget, pal.useLiquidGlass ? nullptr : &infoBg);
        ren.drawRoundedRectOutline(infoBar, pal.accentMint.withAlpha(0.45f), 24.f, 1.4f);

        const std::string dispTitle = LibraryManager::displayTitle(*sel, m_cfg);
        ren.drawText(draw::ellipsize(dispTitle, m_fonts.heading, infoBar.width - 280.f),
                     {infoBar.x + 24.f, infoBar.y + 14.f}, &m_fonts.heading, pal.textPrimary);

        std::string sub = (sel->kind == EntryKind::Folder)
            ? (std::to_string(sel->folderItemCount) + " titles inside folder")
            : (sel->publisher.empty() ? sel->platform : (sel->publisher + "  •  " + sel->platform));
        ren.drawText(draw::ellipsize(sub, m_fonts.small, infoBar.width - 280.f),
                     {infoBar.x + 24.f, infoBar.y + 42.f}, &m_fonts.small, pal.textSecondary);

        // Live counter badge top-right inside info bar
        char idxBuf[32]{};
        std::snprintf(idxBuf, sizeof(idxBuf), "%d / %d",
                      m_visible.empty() ? 0 : (m_selectedIndex + 1),
                      static_cast<int>(m_visible.size()));
        const nxui::Vec2 isz = m_fonts.micro.measure(idxBuf);
        const nxui::Rect idxPill{infoBar.right() - isz.x - 36.f, infoBar.y + 14.f, isz.x + 20.f, 24.f};
        ren.drawRoundedRect(idxPill, pal.accentMint.withAlpha(0.20f), 12.f);
        ren.drawText(idxBuf, {idxPill.center().x - isz.x * 0.5f, idxPill.center().y - isz.y * 0.5f - 0.5f},
                     &m_fonts.micro, pal.accentMint);

        // Bottom metadata pills row inside info bar
        float px = infoBar.x + 24.f;
        const float py = infoBar.bottom() - 40.f;
        const float ph = 30.f;
        if (sel->kind != EntryKind::Folder) {
            if (isEntrySuspended(*sel)) {
                px += draw::drawStatPill(ren, px, py, ph, pal.accentMint, draw::icon::kPlay, "A Resume", m_fonts) + 8.f;
            }
            const uint8_t gameSt = m_cfg.getGameStatus(sel->key);
            if (gameSt >= 1 && gameSt <= 5) {
                px += draw::drawGameStatusStatPill(ren, px, py, ph, gameSt, m_fonts) + 8.f;
            }
            if (sel->titleId != 0 || sel->kind == EntryKind::TicoRom) {
                px += draw::drawStatPill(ren, px, py, ph, pal.badgeTime, draw::icon::kClock,
                                         SystemInfo::formatDuration(m_cachedSelPlaySec), m_fonts) + 8.f;
                const int shotCnt = (sel->titleId != 0) ? cachedShotCountForTitle(sel->titleId) : 0;
                if (shotCnt > 0) {
                    const float sw = draw::drawStatPill(ren, px, py, ph, nxui::Color(0xFF6B8BFFu),
                                                        draw::icon::kSnapshots, std::to_string(shotCnt), m_fonts);
                    m_heroShotsPillRect = {px, py, sw, ph};
                    px += sw + 8.f;
                }
            }
            if (m_cachedSelRaMatched && m_cachedSelRaTotal > 0) {
                std::string raStr = std::to_string(m_cachedSelRaUnlocked) + "/" + std::to_string(m_cachedSelRaTotal);
                draw::drawStatPill(ren, px, py, ph, pal.badgeTrophy, draw::icon::kTrophy, raStr, m_fonts);
            }
        }

        // Right-side quick hint pills inside info bar
        float rw1 = 0.f, rw2 = 0.f;
        const float hy = infoBar.bottom() - 38.f;
        draw::drawButtonHintPill(ren, m_fonts.small, pal, infoBar.right() - 294.f, hy, "A",
                                 (sel->kind == EntryKind::Folder) ? "Open"
                                 : (isEntrySuspended(*sel) ? "Resume" : "Launch"), &rw1);
        draw::drawButtonHintPill(ren, m_fonts.small, pal, infoBar.right() - 294.f + rw1 + 8.f, hy, "-", "Actions", &rw2);
        draw::drawButtonHintPill(ren, m_fonts.small, pal, infoBar.right() - 294.f + rw1 + rw2 + 16.f, hy, "Y", "Info");
    }

    renderCustomBottomDock(ren, pal, glassTarget);
    if (m_movingIcon) renderMoveDockHints(ren);
}

// ═════════════════════════════════════════════════════════════════════════════
// LAYOUT 3: PLAYSTATION (TOP) — FULL-BLEED HERO + TOP-LEFT PS5/PS4/PSP RIBBON
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::renderDeckStageHome(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const LibraryEntry* sel = selectedEntry();
    m_heroMoveBtnRect   = {};
    m_heroLayoutBtnRect = {};
    m_heroInfoBtnRect   = {};
    m_deckPlayBtnRect   = {};
    m_moveDoneRect      = {};
    m_moveCancelRect    = {};

    // Full-bleed cinematic Hero artwork across the entire 1280x720 canvas
    drawHeroLayer(ren, {0.f, 0.f, kScreenW, kScreenH}, sel, 0.f);

    // Sleek PlayStation atmospheric scrims: top ribbon fade + soft feathered left-side vignette
    // (keeps the right ~58% Hero artwork bright & wide open while lower-left Logo & Play pill pop!)
    ren.drawGradientRect({0.f, 0.f, kScreenW, 224.f},
                         nxui::Color(0x060910D8u), nxui::Color(0x06091000u));
    {
        constexpr int kStrips = 24;
        constexpr float kStripW = 24.f; // 576px smooth horizontal feather on left showcase
        for (int s = 0; s < kStrips; ++s) {
            const float t = (static_cast<float>(s) + 0.5f) / static_cast<float>(kStrips);
            const float falloff = 0.5f * (1.f + std::cos(t * 3.14159265f));
            const float a = 0.28f * falloff;
            ren.drawGradientRect({static_cast<float>(s) * kStripW, 140.f, kStripW + 0.5f, kScreenH - 140.f},
                                 nxui::Color(0.02f, 0.03f, 0.06f, 0.f),
                                 nxui::Color(0.02f, 0.03f, 0.06f, a));
        }
    }
    ren.drawGradientRect({0.f, 390.f, kScreenW, 330.f},
                         nxui::Color(0x070A1200u), nxui::Color(0x070A12E8u));
    if (m_cfg.adaptiveAccentGlow) {
        ren.drawGradientRect({0.f, 410.f, 640.f, 310.f},
                             pal.accentMint.withAlpha(0.f), pal.accentMint.withAlpha(0.18f));
    }

    int glassTarget = -1;
    if (pal.useLiquidGlass) {
        const auto blurKey = makeHeroBlurKey(3, sel, pal.glassBlur, 3, 1);
        if (!app().gpu().offscreenReady() || !m_heroBlurCacheValid || !(m_heroBlurKey == blurKey)) {
            ren.captureToOffscreen();
            ren.applyBlur(pal.glassBlur, 3);
            m_heroBlurKey = blurKey;
            m_heroBlurCacheValid = app().gpu().offscreenReady();
        }
        glassTarget = 0;
    }

    // Top Status Pills (y = 18px)
    const int totalCount = m_lib.totalSwitchCount() + m_lib.totalTicoCount();
    const nxui::Texture* dcAv = (m_cachedDcOnline && !m_cachedDcAvatarUrl.empty())
                                    ? m_social.getAvatarTexture(m_cachedDcAvatarUrl) : nullptr;
    const nxui::Texture* topAv = dcAv ? dcAv : m_sys.profileAvatar();
    draw::drawTopStatusPills(ren, m_sys.status(), m_sys.profileName(), topAv,
                             totalCount, m_cachedRaPoints, pal, m_fonts, glassTarget,
                             m_cachedDcOnline, m_cachedDcFriends, m_cachedDcUnread,
                             m_cfg.showSocTempPill);

    if (m_movingIcon) {
        renderMoveBanner(ren, glassTarget);
    } else if (!m_searchQuery.empty() || !m_activeFolder.empty()) {
        renderTopFolderOrSearchPill(ren, glassTarget);
    }

    // Category Filter Pill Bar (if enabled, y = 68px)
    const bool showCatBar = m_cfg.showCategoryPills && m_activeFolder.empty() &&
                            m_searchQuery.empty() && !m_movingIcon;
    renderCategoryPillsBar(ren, 68.f, glassTarget);

    // ── Top-Left-Anchored PlayStation (PS5 / PS4 / PSP) Floating Game Ribbon ─
    // Zero background rail bar: each game floats independently over the full-bleed Hero!
    const float railY = showCatBar ? 106.f : 76.f;

    m_tileHitRects.clear();
    m_tileHitRects.resize(m_visible.size());

    if (m_visible.empty() && !m_lib.scanning()) {
        const nxui::Rect ec{(kScreenW - 520.f) * 0.5f, railY + 178.f, 520.f, 182.f};
        if (!m_searchQuery.empty()) {
            draw::drawEmptyStateCard(ren, m_fonts.body, m_theme, ec, "No Matching Titles",
                                     ("No games matched \"" + m_searchQuery + "\".").c_str(),
                                     "Press B or L3 to Clear Search");
        } else if (m_categoryFilter != CategoryFilter::All) {
            draw::drawEmptyStateCard(ren, m_fonts.body, m_theme, ec,
                                     (std::string("Nothing in ") + categoryFilterLabel(m_categoryFilter)).c_str(),
                                     "Use [-] Quick Actions on any game to tag Playing or Backlog.",
                                     "Press B or D-Up to Reset");
        } else {
            draw::drawEmptyStateCard(ren, m_fonts.body, m_theme, ec, "Folder Is Empty",
                                     "Add titles using [-] Quick Actions or Game Details -> Manage.",
                                     "Press B to Go Back");
        }
    } else if (!m_visible.empty()) {
        constexpr float kTileSz   = 76.f;  // sleek compact 76x76 unfocused PlayStation tiles
        constexpr float kFocusSz  = 114.f; // bold 114x114 top-aligned focused PlayStation card
        constexpr float kGapX     = 12.f;  // crisp spacing between unfocused tiles
        constexpr float kStepX    = kTileSz + kGapX; // 88px horizontal step
        constexpr float kStartX   = 52.f;  // aligned cleanly with lower-left Logo & Play button
        constexpr float kAnchorX  = 128.f; // PlayStation upper-left scroll anchor (1 prev tile peeks left)

        const int visCount = static_cast<int>(m_visible.size());
        const bool tileFocusActive = (!m_dockFocused && !m_categoryBarFocused);
        const float extraW = (kFocusSz - kTileSz) * std::max(0.f, m_tileSpringVal);
        const float shiftExtra = m_movingIcon ? (kFocusSz - kTileSz) : extraW;

        const float maxRight = kStartX + static_cast<float>(visCount - 1) * kStepX + kFocusSz + 14.f;
        const float maxScroll = std::max(0.f, maxRight - (kScreenW - 44.f));
        const float focusedBaseX = kStartX + static_cast<float>(m_selectedIndex) * kStepX;
        m_deckTargetScrollX = (maxScroll > 0.f)
            ? std::clamp(focusedBaseX - kAnchorX, 0.f, maxScroll)
            : 0.f;

        // Generous clip height (y = railY - 18 .. railY + 150) so PS5 white frame & shadow NEVER clip!
        ren.pushClipRect({16.f, railY - 18.f, kScreenW - 32.f, 168.f});

        int focusedDrawIdx = -1;
        nxui::Rect focusedDrawRect{};
        bool hasFocusedDrawRect = false;

        for (int i = 0; i < visCount; ++i) {
            if (tileFocusActive && i == m_selectedIndex) {
                const float ftx = kStartX + static_cast<float>(i) * kStepX - m_deckScrollX;
                const float fsz = m_movingIcon ? kFocusSz : (kTileSz + extraW);
                m_tileHitRects[i] = {ftx, railY, fsz, fsz};
                if (ftx + kFocusSz >= -24.f && ftx <= kScreenW + 24.f) {
                    focusedDrawIdx = i;
                }
                continue;
            }

            const float rightShift = (tileFocusActive && i > m_selectedIndex) ? (shiftExtra + 10.f) : 0.f;
            const float tx = kStartX + static_cast<float>(i) * kStepX + rightShift - m_deckScrollX;
            const nxui::Rect r{tx, railY + 4.f, kTileSz, kTileSz};
            if (tx + kTileSz > 16.f && tx < kScreenW - 16.f) {
                m_tileHitRects[i] = r;
            }
            if (tx + kTileSz < -24.f || tx > kScreenW + 24.f) continue;

            const auto& e = *m_visible[i];
            const float tileRad = std::min(pal.tileRadius, 15.f);
            // Individual soft drop shadow floating directly over the Hero backdrop
            draw::drawShadow(ren, {r.x, r.y + 3.f, r.width, r.height}, 15.f, 0.28f);
            if (e.kind == EntryKind::Folder) {
                auto peek = collectFolderPeekIcons(e);
                draw::drawChrysalisFolder(ren, r, e, false, m_time, pal, m_fonts, glassTarget, peek);
            } else {
                const bool isPlaying = isEntrySuspended(e);
                const bool isGift = m_cfg.giftWrapNewInstalls && e.kind == EntryKind::SwitchTitle && !m_cfg.isGiftSeen(e.key);
                // Keep PlayStation Top ribbon ultra-clean: pure game icons only (no platform badges or status/BEAT pills!)
                draw::drawChrysalisGameTile(ren, r, e, false, m_time, pal, m_fonts,
                                         m_cfg.isFavorite(e.titleId), glassTarget, isPlaying, isGift,
                                         false, 0);
                // Subtle 0.92f subdued contrast on unfocused game tiles so the 114x114 active card pops cleanly
                ren.drawRoundedRect(r, nxui::Color(0.f, 0.f, 0.f, 0.08f), tileRad);
            }
            if (!m_movingIcon && m_touchHoldTileIdx == i && m_touchHoldTimer > 0.08f) {
                const float prog = (m_touchHoldTimer - 0.08f) / 0.27f;
                draw::drawMoveChargeRing(ren, r, tileRad, prog);
            }
        }

        if (focusedDrawIdx >= 0 && !m_movingIcon) {
            const auto& e = *m_visible[focusedDrawIdx];
            float liftProg = 0.f;
            if (m_holdAActive && m_holdATimer > 0.08f) {
                liftProg = std::clamp((m_holdATimer - 0.08f) / 0.27f, 0.f, 1.f);
            } else if (m_touchHoldTileIdx == focusedDrawIdx && m_touchHoldTimer > 0.08f) {
                liftProg = std::clamp((m_touchHoldTimer - 0.08f) / 0.27f, 0.f, 1.f);
            }
            const float ftx = kStartX + static_cast<float>(focusedDrawIdx) * kStepX - m_deckScrollX;
            const float focSz = kTileSz + extraW + liftProg * 4.f;
            // Top-aligned at railY so it expands downward & outward like PS5/PS4!
            nxui::Rect r{ftx - liftProg * 2.f, railY - liftProg * 2.f, focSz, focSz};
            m_tileHitRects[focusedDrawIdx] = r;
            focusedDrawRect = r;
            hasFocusedDrawRect = true;

            m_focusRingTarget = r;
            m_focusRingTargetValid = true;
            if (!m_focusRingValid) {
                m_focusRingRect = r;
                m_focusRingValid = true;
            } else {
                m_focusRingRect.x      = expSmooth(m_focusRingRect.x,      r.x,      20.f, m_lastDt);
                m_focusRingRect.y      = expSmooth(m_focusRingRect.y,      r.y,      20.f, m_lastDt);
                m_focusRingRect.width  = expSmooth(m_focusRingRect.width,  r.width,  20.f, m_lastDt);
                m_focusRingRect.height = expSmooth(m_focusRingRect.height, r.height, 20.f, m_lastDt);
            }

            // Deep PlayStation floating shadow + signature 4px air-gapped luminous white outer frame!
            const float focRad  = std::min(pal.tileRadius, r.width * 0.22f);
            const float ringRad = std::min(pal.tileRadius, m_focusRingRect.width * 0.22f);
            draw::drawShadow(ren, {r.x - 2.f, r.y + 8.f, r.width + 4.f, r.height + 2.f}, focRad + 2.f, 0.48f);

            const nxui::Rect psFrame = m_focusRingRect.expanded(4.f);
            ren.drawRoundedRectOutline(psFrame.expanded(3.f), pal.accentMint.withAlpha(0.35f), ringRad + 7.f, 4.5f);
            ren.drawRoundedRectOutline(psFrame, nxui::Color(0xFFFFFFF0u), ringRad + 4.f, 2.6f);

            if (e.kind == EntryKind::Folder) {
                auto peek = collectFolderPeekIcons(e);
                draw::drawChrysalisFolder(ren, r, e, false, m_time, pal, m_fonts, glassTarget, peek);
            } else {
                const bool isPlaying = isEntrySuspended(e);
                const bool isGift = m_cfg.giftWrapNewInstalls && e.kind == EntryKind::SwitchTitle && !m_cfg.isGiftSeen(e.key);
                draw::drawChrysalisGameTile(ren, r, e, false, m_time, pal, m_fonts,
                                         m_cfg.isFavorite(e.titleId), glassTarget, isPlaying, isGift,
                                         false, 0);
            }
            if (m_tileGleamTimer > 0.005f) {
                draw::drawTileGlossGleam(ren, r, 1.f - (m_tileGleamTimer / 0.26f));
            }
            if (liftProg > 0.01f) {
                draw::drawMoveChargeRing(ren, r, focRad, liftProg);
            }
        }
        ren.popClipRect();

        // Clean PS5-style focused game title label right beneath the enlarged 114x114 card!
        if (hasFocusedDrawRect && !m_movingIcon && sel) {
            const std::string psTitle = draw::ellipsize(LibraryManager::displayTitle(*sel, m_cfg), m_fonts.small, 380.f);
            const float lblX = std::clamp(focusedDrawRect.x, 48.f, 520.f);
            const float lblY = railY + 122.f;
            ren.drawText(psTitle, {lblX + 1.f, lblY + 1.f}, &m_fonts.small, nxui::Color(0.f, 0.f, 0.f, 0.72f));
            ren.drawText(psTitle, {lblX, lblY}, &m_fonts.small, nxui::Color::white());
        }

        if (m_movingIcon && focusedDrawIdx >= 0 && focusedDrawIdx < visCount) {
            const auto& e = *m_visible[focusedDrawIdx];
            const float bob = std::sin(m_time * 6.0f) * 2.5f;
            const float ftx = kStartX + static_cast<float>(focusedDrawIdx) * kStepX - m_deckScrollX;
            nxui::Rect r{ftx, railY + 2.f + bob, kFocusSz, kFocusSz};
            m_tileHitRects[focusedDrawIdx] = r;
            const float rad = std::min(pal.tileRadius, r.width * 0.22f);
            draw::drawShadow(ren, {r.x - 2.f, r.y + 10.f, r.width + 4.f, r.height + 2.f}, rad + 2.f, 0.48f);
            if (e.kind == EntryKind::Folder) {
                auto peek = collectFolderPeekIcons(e);
                draw::drawChrysalisFolder(ren, r, e, false, m_time, pal, m_fonts, glassTarget, peek);
            } else {
                const bool isPlaying = isEntrySuspended(e);
                const bool isGift = m_cfg.giftWrapNewInstalls && e.kind == EntryKind::SwitchTitle && !m_cfg.isGiftSeen(e.key);
                draw::drawChrysalisGameTile(ren, r, e, false, m_time, pal, m_fonts,
                                         m_cfg.isFavorite(e.titleId), glassTarget, isPlaying, isGift,
                                         false, 0);
            }
            draw::drawMoveTileOverlay(ren, r, rad, m_time, focusedDrawIdx + 1,
                                      focusedDrawIdx > 0, focusedDrawIdx + 1 < visCount, false, false, m_fonts);
        }
    }

    // ── Authentic PlayStation Lower-Left Hero Showcase (right ~58% wide open!) ─
    if (sel) {
        const std::string dispTitle = LibraryManager::displayTitle(*sel, m_cfg);
        const nxui::Texture* curLogo = m_sgdb.currentLogoFor(sel->key);
        if (curLogo && curLogo->valid() && sel->kind != EntryKind::Folder) {
            draw::drawTextureContain(ren, curLogo, {52.f, 338.f, 460.f, 134.f}, true);
        } else if (sel->kind == EntryKind::Folder || !m_sgdb.isFocusedArtPending()) {
            const std::string bigTitle = draw::ellipsize(dispTitle, m_fonts.title, 520.f);
            ren.drawText(bigTitle, {54.f, 402.f}, &m_fonts.title, nxui::Color(0.f, 0.f, 0.f, 0.62f), 1.15f);
            ren.drawText(bigTitle, {52.f, 400.f}, &m_fonts.title, nxui::Color::white(), 1.15f);
            std::string sub = (sel->kind == EntryKind::Folder)
                ? (std::to_string(sel->folderItemCount) + " titles in folder")
                : (sel->publisher.empty() ? sel->platform : sel->publisher);
            if (!sub.empty()) {
                ren.drawText(draw::ellipsize(sub, m_fonts.body, 500.f), {54.f, 446.f},
                             &m_fonts.body, nxui::Color(1.f, 1.f, 1.f, 0.88f));
            }
        }

        // PlayStation Primary "Play Game" / "Resume" / "Open" Frosted-White Pill + Dark "Y  Info" Pill (y = 488px)
        {
            const char* playLabel = (sel->kind == EntryKind::Folder)
                ? "Open"
                : (isEntrySuspended(*sel) ? "Resume" : "Play Game");
            const nxui::Vec2 pSz = m_fonts.body.measure(playLabel);
            const float playW = std::max(186.f, 56.f + pSz.x + 24.f);
            m_deckPlayBtnRect = {52.f, 488.f, playW, 44.f};

            draw::drawShadow(ren, m_deckPlayBtnRect, 22.f, 0.34f);
            ren.drawRoundedRect(m_deckPlayBtnRect, nxui::Color(0xF5F7FCEEu), 22.f);
            ren.drawRoundedRectOutline(m_deckPlayBtnRect, nxui::Color(0xFFFFFFFFu), 22.f, 1.2f);

            const nxui::Rect aChip{m_deckPlayBtnRect.x + 14.f, m_deckPlayBtnRect.center().y - 11.f, 24.f, 22.f};
            ren.drawRoundedRect(aChip, nxui::Color(0x101420EEu), 8.f);
            const nxui::Vec2 aSz = m_fonts.micro.measure("A");
            ren.drawText("A", {aChip.center().x - aSz.x * 0.5f, aChip.center().y - aSz.y * 0.5f - 0.5f},
                         &m_fonts.micro, nxui::Color::white());

            const float textAreaX = aChip.right() + 12.f;
            const float textAreaW = m_deckPlayBtnRect.right() - 16.f - textAreaX;
            ren.drawText(playLabel,
                         {textAreaX + std::max(0.f, (textAreaW - pSz.x) * 0.5f),
                          m_deckPlayBtnRect.center().y - pSz.y * 0.5f - 1.f},
                         &m_fonts.body, nxui::Color(0x101420FFu));

            // Sleek dark frosted "Y  Info" pill right beside Play button
            m_heroInfoBtnRect = {m_deckPlayBtnRect.right() + 12.f, 488.f, 112.f, 44.f};
            const nxui::Color infoBg(0x101420CCu);
            draw::drawSurface(ren, m_heroInfoBtnRect, 22.f, pal, glassTarget, pal.useLiquidGlass ? nullptr : &infoBg);
            ren.drawRoundedRectOutline(m_heroInfoBtnRect, nxui::Color(1.f, 1.f, 1.f, 0.28f), 22.f, 1.2f);

            const nxui::Rect yChip{m_heroInfoBtnRect.x + 14.f, m_heroInfoBtnRect.center().y - 11.f, 24.f, 22.f};
            ren.drawRoundedRect(yChip, nxui::Color(1.f, 1.f, 1.f, 0.22f), 8.f);
            const nxui::Vec2 ySz = m_fonts.micro.measure("Y");
            ren.drawText("Y", {yChip.center().x - ySz.x * 0.5f, yChip.center().y - ySz.y * 0.5f - 0.5f},
                         &m_fonts.micro, nxui::Color::white());

            const nxui::Vec2 infoSz = m_fonts.body.measure("Info");
            ren.drawText("Info",
                         {yChip.right() + 12.f, m_heroInfoBtnRect.center().y - infoSz.y * 0.5f - 1.f},
                         &m_fonts.body, nxui::Color::white());
        }

        // Compute right-side pill reserve first so left stat pills never collide with "Caching Art X/93"
        const bool showMoveBtn = !m_movingIcon && m_searchQuery.empty() &&
                                 m_categoryFilter == CategoryFilter::All && m_visible.size() > 1;
        const float actW = showMoveBtn ? 114.f : 62.f; // Move + Layout (Info sits beside Play!)
        const float py = 548.f;
        const float ph = 34.f;
        const nxui::Rect actPill{kScreenW - 28.f - actW, py - 5.f, actW, 44.f};

        const auto pp = m_sgdb.preloadProgress();
        const bool showCachePill = (pp.active && pp.total > 0 && pp.loaded < pp.total);
        std::string cachePillText;
        nxui::Vec2 cacheTextSz{};
        float cachePillW = 0.f;
        if (showCachePill) {
            cachePillText = "Caching Art " + std::to_string(pp.loaded) + "/" + std::to_string(pp.total);
            cacheTextSz = m_fonts.micro.measure(cachePillText);
            cachePillW = cacheTextSz.x + 34.f;
        }
        const float rightGuardX = showCachePill ? (actPill.x - cachePillW - 22.f) : (actPill.x - 16.f);

        // Stat Pills row (y = 548px, x = 52px): Playtime / Plays / Screenshots / RA / Status / Platform
        float px = 52.f;
        if (sel->kind == EntryKind::Folder) {
            px += draw::drawStatPill(ren, px, py, ph, sel->folderColorTop, sel->folderGlyphCp,
                                     std::to_string(sel->folderItemCount) + " Titles", m_fonts) + 10.f;
            draw::drawStatPill(ren, px, py, ph, pal.badgePlatform, draw::icon::kFolder, "Press A to Open", m_fonts);
        } else {
            if (isEntrySuspended(*sel)) {
                px += draw::drawStatPill(ren, px, py, ph, pal.accentMint, draw::icon::kPlay,
                                         "Suspended  •  X Close", m_fonts) + 10.f;
            }
            const uint8_t gameSt = m_cfg.getGameStatus(sel->key);
            if (gameSt >= 1 && gameSt <= 5) {
                px += draw::drawGameStatusStatPill(ren, px, py, ph, gameSt, m_fonts) + 10.f;
            }
            if (m_cachedSelRaMatched && m_cachedSelRaTotal > 0) {
                std::string raStr = std::to_string(m_cachedSelRaUnlocked) + "/" + std::to_string(m_cachedSelRaTotal);
                px += draw::drawStatPill(ren, px, py, ph, pal.badgeTrophy, draw::icon::kTrophy, raStr, m_fonts) + 10.f;
            }
            if (sel->titleId != 0 || sel->kind == EntryKind::TicoRom) {
                px += draw::drawStatPill(ren, px, py, ph, pal.badgeTime, draw::icon::kClock,
                                         SystemInfo::formatDuration(m_cachedSelPlaySec), m_fonts) + 10.f;
                std::string sessStr = m_cachedSelLaunches > 0
                    ? (std::to_string(m_cachedSelLaunches) + (m_cachedSelLaunches == 1 ? " play" : " plays"))
                    : (sel->kind == EntryKind::TicoRom ? "0 plays" : ("v" + sel->version));
                px += draw::drawStatPill(ren, px, py, ph, pal.badgeSessions, draw::icon::kHistory,
                                         sessStr, m_fonts) + 10.f;
                const int shotCnt = (sel->titleId != 0) ? cachedShotCountForTitle(sel->titleId) : 0;
                if (shotCnt > 0 && px + 76.f < rightGuardX) {
                    const float sw = draw::drawStatPill(ren, px, py, ph, nxui::Color(0xFF6B8BFFu),
                                                        draw::icon::kSnapshots, std::to_string(shotCnt), m_fonts);
                    m_heroShotsPillRect = {px, py, sw, ph};
                    px += sw + 10.f;
                }
            }
            if (px + 185.f < rightGuardX) {
                const bool isRetro = !sel->ticoSystem.empty();
                const bool isHb = !isRetro && (sel->hasConsoleOverride
                                               ? (sel->platform == "Homebrew")
                                               : (sel->kind == EntryKind::HomebrewNro));
                const std::string& ptag = !sel->ticoSystem.empty() ? sel->ticoSystem : sel->platform;
                draw::drawPlatformStatPill(ren, px, py, ph, pal.badgePlatform,
                                           ptag, isHb, isRetro, sel->platform, m_fonts);
            }
        }

        // Right-aligned Quick Action Pills (Move / Layout) + index counter + "Caching Art X/93" pill
        draw::drawSurface(ren, actPill, 22.f, pal, glassTarget);
        if (showMoveBtn) {
            m_heroMoveBtnRect   = {actPill.x + 8.f,  actPill.y + 4.f, 46.f, 36.f};
            m_heroLayoutBtnRect = {actPill.x + 60.f, actPill.y + 4.f, 46.f, 36.f};
            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kMove,
                                    m_heroMoveBtnRect.center(), pal.textSecondary, 21.f);
        } else {
            m_heroLayoutBtnRect = {actPill.x + 8.f, actPill.y + 4.f, 46.f, 36.f};
        }
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kGridView,
                                m_heroLayoutBtnRect.center(), pal.textSecondary, 22.f);

        char idxBuf[32]{};
        std::snprintf(idxBuf, sizeof(idxBuf), "%d / %d",
                      m_visible.empty() ? 0 : (m_selectedIndex + 1),
                      static_cast<int>(m_visible.size()));
        const nxui::Vec2 isz = m_fonts.micro.measure(idxBuf);
        const float cntW = isz.x + 24.f;
        const nxui::Rect cntPill{kScreenW - 28.f - cntW, actPill.y - 36.f, cntW, 28.f};
        draw::drawSurface(ren, cntPill, 14.f, pal, glassTarget);
        ren.drawText(idxBuf, {cntPill.center().x - isz.x * 0.5f, cntPill.center().y - isz.y * 0.5f - 0.5f},
                     &m_fonts.micro, pal.accentMint);

        if (showCachePill) {
            const nxui::Rect prePill{actPill.x - cachePillW - 10.f, py + 2.f, cachePillW, 30.f};
            draw::drawSurface(ren, prePill, 15.f, pal, glassTarget);
            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSparkle,
                                    {prePill.x + 15.f, prePill.center().y}, pal.accentMint, 14.f);
            ren.drawText(cachePillText, {prePill.x + 26.f, prePill.center().y - cacheTextSz.y * 0.5f},
                         &m_fonts.micro, pal.textSecondary);
        }
    }

    // Bottom Dock tucked cleanly at y ≈ 650px with compact pill button hints
    renderCustomBottomDock(ren, pal, glassTarget);
    if (m_movingIcon) {
        renderMoveDockHints(ren);
    } else {
        const float pillY = m_dockLayout.pillRect.center().y - 14.f;
        float w1 = 0.f;
        draw::drawButtonHintPill(ren, m_fonts.small, pal, m_dockLayout.pillRect.x - 216.f, pillY, "-", "Actions", &w1);
        draw::drawButtonHintPill(ren, m_fonts.small, pal, m_dockLayout.pillRect.x - 216.f + w1 + 8.f, pillY, "Y", "Info");
        float rw1 = 0.f;
        draw::drawButtonHintPill(ren, m_fonts.small, pal, m_dockLayout.pillRect.right() + 14.f, pillY, "R", "Quick", &rw1);
        draw::drawButtonHintPill(ren, m_fonts.small, pal, m_dockLayout.pillRect.right() + 14.f + rw1 + 8.f, pillY, "+", "Power");
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// 4-TAB GAME DETAILS (INFO / ACHIEVEMENTS / ACTIVITY LOG / MANAGE)
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::renderGameDetails(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const LibraryEntry* sel = selectedEntry();

    const auto blurKey = makeHeroBlurKey(4, sel, 2.3f, 4, 1);
    if (!app().gpu().offscreenReady() || !m_heroBlurCacheValid || !(m_heroBlurKey == blurKey)) {
        drawHeroLayer(ren, {0.f, 0.f, kScreenW, kScreenH}, sel, 0.f);
        ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.28f));
        ren.captureToOffscreen();
        ren.applyBlur(2.3f, 4);
        m_heroBlurKey = blurKey;
        m_heroBlurCacheValid = app().gpu().offscreenReady();
    }
    ren.drawOffscreen(0, {0.f, 0.f, kScreenW, kScreenH});
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.24f));

    const nxui::Texture* dcAv = (m_cachedDcOnline && !m_cachedDcAvatarUrl.empty())
                                    ? m_social.getAvatarTexture(m_cachedDcAvatarUrl) : nullptr;
    const nxui::Texture* topAv = dcAv ? dcAv : m_sys.profileAvatar();
    draw::drawTopStatusPills(ren, m_sys.status(), m_sys.profileName(), topAv,
                             m_lib.totalSwitchCount() + m_lib.totalTicoCount(),
                             m_cachedRaPoints, pal, m_fonts, 0,
                             m_cachedDcOnline, m_cachedDcFriends, m_cachedDcUnread,
                             m_cfg.showSocTempPill);

    const nxui::Rect leftZone{32.f, 110.f, 386.f, 500.f};
    const nxui::Texture* curLogo = sel ? m_sgdb.currentLogoFor(sel->key) : nullptr;
    if (sel && curLogo && curLogo->valid() && sel->kind != EntryKind::Folder) {
        draw::drawTextureContain(ren, curLogo,
                                 {leftZone.x + 12.f, leftZone.y + 90.f, leftZone.width - 24.f, 300.f},
                                 false);
    } else if (sel && (sel->kind == EntryKind::Folder || !m_sgdb.isFocusedArtPending())) {
        const float ic = 200.f;
        const nxui::Rect ir{leftZone.center().x - ic * 0.5f, leftZone.center().y - ic * 0.65f, ic, ic};
        if (sel->kind == EntryKind::Folder) {
            draw::drawChrysalisFolder(ren, ir, *sel, false, m_time, pal, m_fonts, 0);
        } else {
            draw::drawChrysalisGameTile(ren, ir, *sel, false, m_time, pal, m_fonts,
                                     m_cfg.isFavorite(sel->titleId), 0);
        }
        auto lines = draw::wrapLines(LibraryManager::displayTitle(*sel, m_cfg), m_fonts.heading, leftZone.width - 16.f, 2);
        float ty = ir.bottom() + 20.f;
        for (const auto& ln : lines) {
            nxui::Vec2 sz = m_fonts.heading.measure(ln);
            ren.drawText(ln, {leftZone.center().x - sz.x * 0.5f, ty}, &m_fonts.heading, nxui::Color::white());
            ty += 28.f;
        }
    }

    LibraryEntry dummy{};
    dummy.title = "Console Overview";
    dummy.platform = "Nintendo Switch";
    dummy.publisher = m_sys.profileName();
    const LibraryEntry& active = sel ? *sel : dummy;

    const nxui::Rect mainCard{446.f, 96.f, 798.f, 514.f};

    switch (m_detailsTab) {
        case DetailsTab::Info:
            renderDetailsInfoTab(ren, mainCard, active);
            break;
        case DetailsTab::Achievements:
            renderDetailsAchievementsTab(ren, mainCard, active);
            break;
        case DetailsTab::ActivityLog:
            renderDetailsActivityTab(ren, mainCard, active);
            break;
        case DetailsTab::Manage:
            renderDetailsManageTab(ren, mainCard, active);
            break;
    }

    // Bottom Floating 4-Tab Switcher Pill using cached stats & TrophyNX / RA progress (ZERO per-frame mutex/copy!)
    const auto& stats = cachedDetailsStatsForEntry(active);
    bool achHasData = false;
    std::string achText = "None";
    if (entryUsesTrophyNx(active)) {
        const TrophyGameProgress& tp = m_detailsGlobalTrophy ? m_cachedGlobalTrophyProg : m_cachedDetailsTrophyProg;
        const bool trFound = m_detailsGlobalTrophy ? (tp.numTotal > 0) : m_cachedDetailsTrophyFound;
        achHasData = (trFound && tp.numTotal > 0);
        if (achHasData) {
            achText = std::to_string(tp.numUnlocked) + "/" + std::to_string(tp.numTotal);
        } else {
            achText = "TrophyNX";
        }
    } else {
        const RaGameProgress& raProg = m_detailsGlobalRa ? m_cachedGlobalRaProg : m_cachedDetailsRaProg;
        const bool raMatched = m_detailsGlobalRa ? (raProg.gameId > 0) : m_cachedDetailsRaMatched;
        achHasData = (raMatched && raProg.numTotal > 0);
        achText = achHasData
            ? (std::to_string(raProg.numUnlocked) + "/" + std::to_string(raProg.numTotal))
            : "None";
    }
    const std::string timeText = SystemInfo::formatDuration(stats.totalPlaySec);

    const float infoW = (m_detailsTab == DetailsTab::Info) ? 106.f : 44.f;
    const float achW  = (m_detailsTab == DetailsTab::Achievements)
                            ? std::max(106.f, m_fonts.small.measure(achText).x + 56.f) : 44.f;
    const float logW  = (m_detailsTab == DetailsTab::ActivityLog)
                            ? std::max(114.f, m_fonts.small.measure(timeText).x + 56.f) : 44.f;
    const float mngW  = (m_detailsTab == DetailsTab::Manage) ? 124.f : 44.f;
    const float backW = 44.f;
    const float totalW = 14.f + backW + 8.f + infoW + 8.f + achW + 8.f + logW + 8.f + mngW + 14.f;
    const nxui::Rect tabPill{1244.f - totalW, 634.f, totalW, 56.f};
    draw::drawSurface(ren, tabPill, 28.f, pal, 0);

    float tx = tabPill.x + 14.f;
    const float ty = tabPill.y + 7.f;
    const float th = 42.f;

    m_detailsTabRects[0] = {tx, ty, backW, th};
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kBack,
                            m_detailsTabRects[0].center(), pal.textSecondary, 22.f);
    tx += backW + 8.f;

    m_detailsTabRects[1] = {tx, ty, infoW, th};
    if (m_detailsTab == DetailsTab::Info) {
        ren.drawRoundedRect(m_detailsTabRects[1], nxui::Color(0x636B7BFFu), th * 0.5f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kInfo,
                                {tx + 24.f, ty + th * 0.5f}, nxui::Color::white(), 21.f);
        ren.drawText("Info", {tx + 44.f, ty + 11.f}, &m_fonts.small, nxui::Color::white());
    } else {
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kInfo,
                                m_detailsTabRects[1].center(), pal.textMuted, 22.f);
    }
    tx += infoW + 8.f;

    m_detailsTabRects[2] = {tx, ty, achW, th};
    if (m_detailsTab == DetailsTab::Achievements) {
        ren.drawRoundedRect(m_detailsTabRects[2], pal.badgeTrophy, th * 0.5f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kTrophy,
                                {tx + 24.f, ty + th * 0.5f}, nxui::Color::white(), 21.f);
        ren.drawText(achText, {tx + 44.f, ty + 11.f}, &m_fonts.small, nxui::Color::white());
    } else {
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kTrophy,
                                m_detailsTabRects[2].center(),
                                achHasData ? pal.badgeTrophy.withAlpha(0.85f) : pal.textMuted, 22.f);
    }
    tx += achW + 8.f;

    m_detailsTabRects[3] = {tx, ty, logW, th};
    if (m_detailsTab == DetailsTab::ActivityLog) {
        ren.drawRoundedRect(m_detailsTabRects[3], pal.badgeTime, th * 0.5f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kClock,
                                {tx + 24.f, ty + th * 0.5f}, nxui::Color::white(), 21.f);
        ren.drawText(timeText, {tx + 44.f, ty + 11.f}, &m_fonts.small, nxui::Color::white());
    } else {
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kClock,
                                m_detailsTabRects[3].center(), pal.badgeTime.withAlpha(0.75f), 22.f);
    }
    tx += logW + 8.f;

    m_detailsTabRects[4] = {tx, ty, mngW, th};
    if (m_detailsTab == DetailsTab::Manage) {
        ren.drawRoundedRect(m_detailsTabRects[4], nxui::Color(0xE85D75FFu), th * 0.5f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSettings,
                                {tx + 24.f, ty + th * 0.5f}, nxui::Color::white(), 21.f);
        ren.drawText("Manage", {tx + 44.f, ty + 11.f}, &m_fonts.small, nxui::Color::white());
    } else {
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSettings,
                                m_detailsTabRects[4].center(), pal.textSecondary, 22.f);
    }
}

void ChrysalisApp::renderDetailsInfoTab(nxui::Renderer& ren, const nxui::Rect& area, const LibraryEntry& ent) {
    const auto& pal = m_theme.palette();

    const nxui::Rect infoCard{area.x, area.y, area.width, 344.f};
    draw::drawShadow(ren, infoCard, pal.cardRadius, 0.22f);
    ren.drawRoundedRect(infoCard, pal.cardBg, pal.cardRadius);
    ren.drawRoundedRectOutline(infoCard, pal.surfacePillBorder, pal.cardRadius, 1.f);

    const auto& stats = cachedDetailsStatsForEntry(ent);

    std::string shortTitle = draw::ellipsize(LibraryManager::displayTitle(ent, m_cfg), m_fonts.title, 440.f);
    ren.drawText(shortTitle, {infoCard.x + 28.f, infoCard.y + 24.f}, &m_fonts.title, pal.accentMint);

    auto drawMiniPill = [&](float rightX, uint32_t cp, const nxui::Color& icCol, const std::string& txt) -> float {
        nxui::Vec2 sz = m_fonts.small.measure(txt);
        float w = sz.x + 48.f;
        nxui::Rect r{rightX - w, infoCard.y + 24.f, w, 36.f};
        ren.drawRoundedRect(r, pal.cardSubtle, 18.f);
        draw::drawGlyphCentered(ren, m_fonts.icons, cp, {r.x + 20.f, r.center().y}, icCol, 18.f);
        ren.drawText(txt, {r.x + 36.f, r.center().y - sz.y * 0.5f - 1.f}, &m_fonts.small, pal.textPrimary);
        return r.x - 10.f;
    };
    float pillRight = infoCard.right() - 24.f;
    pillRight = drawMiniPill(pillRight, draw::icon::kSparkle, pal.badgeTrophy,
                             (ent.kind == EntryKind::TicoRom || ent.hasConsoleOverride)
                                 ? ent.platform : ("v" + ent.version));
    if (ent.titleId != 0 || ent.kind == EntryKind::TicoRom)
        drawMiniPill(pillRight, draw::icon::kClock, pal.badgeSessions, SystemInfo::formatDuration(stats.totalPlaySec));

    char metaBuf[256]{};
    if (ent.titleId != 0) {
        std::snprintf(metaBuf, sizeof(metaBuf), "%s   •   %s   •   %016lX",
                      ent.platform.c_str(), ent.publisher.c_str(),
                      static_cast<unsigned long>(ent.titleId));
    } else {
        std::snprintf(metaBuf, sizeof(metaBuf), "%s   •   %s",
                      ent.platform.c_str(), ent.publisher.c_str());
    }
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kGamepad,
                            {infoCard.x + 38.f, infoCard.y + 82.f}, pal.textPrimary, 19.f);
    ren.drawText(draw::ellipsize(metaBuf, m_fonts.body, infoCard.width - 84.f),
                 {infoCard.x + 56.f, infoCard.y + 72.f}, &m_fonts.body, pal.textSecondary);

    ren.drawRect({infoCard.x + 28.f, infoCard.y + 106.f, infoCard.width - 56.f, 1.f}, pal.cardDivider);

    std::string desc;
    if (ent.kind == EntryKind::SwitchTitle) {
        desc = "Installed Nintendo Switch title";
        if (m_cachedSoftInfo.valid && m_cachedSoftInfoKey == ent.key) {
            desc += " (" + LibraryManager::formatBytes(m_cachedSoftInfo.sizeBytes) + " on " +
                    m_cachedSoftInfo.location + (m_cachedSoftInfo.hasSaveData ? ", Save Data present" : "") + "). ";
        } else {
            desc += " managed by Horizon OS. ";
        }
        if (stats.hasData) {
            desc += "Played for " + SystemInfo::formatDuration(stats.totalPlaySec) + " across " +
                    std::to_string(stats.timesPlayed) + " sessions (last played " +
                    SystemInfo::formatDate(stats.lastPlayedPosix) + ").\n\n";
        } else {
            desc += "Ready to play — Horizon Activity Log tracks playtime and daily sessions automatically.\n\n";
        }
        desc += "Switch tabs with [L]/[R] for Achievements, Activity Log & Manage Software (Move, Rename, Alternate Art, Crop).";
    } else if (ent.kind == EntryKind::TicoRom) {
        desc = "Tico " + ent.platform + " game";
        if (m_cachedSoftInfo.valid && m_cachedSoftInfoKey == ent.key) {
            desc += " (" + LibraryManager::formatBytes(m_cachedSoftInfo.sizeBytes) + " on " + m_cachedSoftInfo.location + ")";
        }
        desc += " at " + ent.romPath + ". ";
        if (stats.hasData) {
            desc += "Played for " + SystemInfo::formatDuration(stats.totalPlaySec) + " across " +
                    std::to_string(stats.timesPlayed) + (stats.timesPlayed == 1 ? " session" : " sessions") +
                    " (last played " + SystemInfo::formatDate(stats.lastPlayedPosix) + ").\n\n";
        } else {
            desc += "Playtime and daily sessions are tracked automatically when launched in Full-RAM.\n\n";
        }
        const std::string& coreSys = !ent.origTicoSystem.empty() ? ent.origTicoSystem : ent.ticoSystem;
        desc += "Launches through Tico's native " + coreSys + " emulator core. Switch tabs with [L]/[R] for Achievements, Activity Log & Manage.";
    } else if (ent.kind == EntryKind::HomebrewNro) {
        desc = "Homebrew application at " + ent.nroPath;
        if (m_cachedSoftInfo.valid && m_cachedSoftInfoKey == ent.key) {
            desc += " (" + LibraryManager::formatBytes(m_cachedSoftInfo.sizeBytes) + ")";
        }
        desc += ".\n\nAuthor: " + ent.publisher + " (v" + ent.version + "). Press [A] to launch or use the Manage tab for options.";
    } else {
        desc = "Chrysalis Folder containing " + std::to_string(ent.folderItemCount) + " titles.";
    }

    auto lines = draw::wrapLines(desc, m_fonts.body, infoCard.width - 56.f, 6);
    float ly = infoCard.y + 122.f;
    for (const auto& ln : lines) {
        ren.drawText(ln, {infoCard.x + 28.f, ly}, &m_fonts.body, pal.textPrimary);
        ly += 25.f;
    }

    float ax = infoCard.x + 28.f;
    const float ay = infoCard.bottom() - 48.f;
    const bool isSus = isEntrySuspended(ent);
    ax += draw::drawStatPill(ren, ax, ay, 34.f, pal.accentMint,
                             isSus ? draw::icon::kPlay : draw::icon::kGamepad,
                             isSus ? "A  Resume" : "A  Launch", m_fonts) + 10.f;
    ax += draw::drawStatPill(ren, ax, ay, 34.f, pal.badgeSessions, draw::icon::kRefresh,
                             "X  Refresh Art", m_fonts) + 10.f;
    if (ent.titleId != 0) {
        const bool fav = m_cfg.isFavorite(ent.titleId);
        draw::drawStatPill(ren, ax, ay, 34.f, fav ? nxui::Color(0xFF5A7EFFu) : pal.badgeTrophy,
                           draw::icon::kFavorite, fav ? "+  Favorited" : "+  Favorite", m_fonts);
    }

    const nxui::Rect stripCard{area.x, infoCard.bottom() + 18.f, area.width, 152.f};
    draw::drawShadow(ren, stripCard, pal.cardRadius, 0.20f);
    ren.drawRoundedRect(stripCard, pal.cardBg, pal.cardRadius);

    const auto& gameShots = cachedDetailsShotsForTitle(ent.titleId);
    for (auto& r : m_infoShotRects) r = {};

    if (gameShots.empty()) {
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSnapshots,
                                {stripCard.center().x, stripCard.y + 52.f}, pal.textMuted, 34.f);
        std::string emptyMsg = (ent.titleId != 0)
            ? "No Switch Album screenshots captured for this game yet"
            : "Switch Album screenshots are tracked per Nintendo Switch title";
        nxui::Vec2 sz = m_fonts.body.measure(emptyMsg);
        ren.drawText(emptyMsg, {stripCard.center().x - sz.x * 0.5f, stripCard.y + 88.f},
                     &m_fonts.body, pal.textSecondary);
        return;
    }

    constexpr float pad = 14.f;
    constexpr float gap = 12.f;
    const float thumbW = (stripCard.width - pad * 2.f - gap * 3.f) / 4.f;
    const float thumbH = stripCard.height - pad * 2.f;

    const int showN = std::min(4, static_cast<int>(gameShots.size()));
    m_infoShotIdx = std::clamp(m_infoShotIdx, 0, showN - 1);

    for (int i = 0; i < 4; ++i) {
        const nxui::Rect tr{stripCard.x + pad + i * (thumbW + gap), stripCard.y + pad, thumbW, thumbH};
        if (i < showN) {
            m_infoShotRects[i] = tr;
            if (const auto* tex = m_album.getTexture(gameShots[i], false)) {
                draw::drawTextureCoverRounded(ren, tex, tr, 14.f);
            } else {
                ren.drawRoundedRect(tr, pal.cardSubtle, 14.f);
                draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSnapshots, tr.center(), pal.textMuted, 26.f);
            }
            if (i == m_infoShotIdx) {
                ren.drawRoundedRectOutline(tr.expanded(1.5f), pal.accentMint, 15.5f, 3.2f);
                const nxui::Rect exPill{tr.right() - 48.f, tr.bottom() - 28.f, 40.f, 22.f};
                ren.drawRoundedRect(exPill, nxui::Color(0x14171EC8u), 11.f);
                ren.drawText("ZR", {exPill.x + 11.f, exPill.y + 3.f}, &m_fonts.micro, nxui::Color::white());
            }
        } else {
            ren.drawRoundedRect(tr, pal.cardSubtle.withAlpha(0.55f), 14.f);
        }
    }
}

void ChrysalisApp::renderDetailsAchievementsTab(nxui::Renderer& ren, const nxui::Rect& area, const LibraryEntry& ent) {
    if (entryUsesTrophyNx(ent)) {
        renderDetailsTrophyNxTab(ren, area, ent);
        return;
    }

    const auto& pal = m_theme.palette();

    draw::drawShadow(ren, area, pal.cardRadius, 0.22f);
    ren.drawRoundedRect(area, pal.cardBg, pal.cardRadius);
    ren.drawRoundedRectOutline(area, pal.surfacePillBorder, pal.cardRadius, 1.f);

    // H9 Fix: use cached RaGameProgress — zero per-frame deep copies!
    const RaGameProgress& gp = m_detailsGlobalRa ? m_cachedGlobalRaProg : m_cachedDetailsRaProg;
    const bool matched = m_detailsGlobalRa ? (gp.gameId > 0) : m_cachedDetailsRaMatched;

    std::string header = m_detailsGlobalRa
        ? (gp.title.empty() ? ("RetroAchievements • " + m_cfg.raUsername) : gp.title)
        : "Achievements";
    ren.drawText(draw::ellipsize(header, m_fonts.title, 540.f),
                 {area.x + 28.f, area.y + 24.f}, &m_fonts.title, pal.accentMint);

    if (!m_cfg.raUsername.empty()) {
        std::string tLbl = m_detailsGlobalRa ? "X  This Game" : ("X  " + m_cfg.raUsername + " RA");
        nxui::Vec2 tsz = m_fonts.small.measure(tLbl);
        nxui::Rect tr{area.right() - tsz.x - 52.f, area.y + 26.f, tsz.x + 26.f, 32.f};
        ren.drawRoundedRect(tr, pal.cardSubtle, 16.f);
        ren.drawText(tLbl, {tr.x + 13.f, tr.y + 7.f}, &m_fonts.small, pal.textSecondary);
    }

    if (!matched) {
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kTrophy,
                                {area.center().x, area.center().y - 54.f}, pal.textMuted, 56.f);
        const bool unconfigured = m_cfg.raUsername.empty() || m_cfg.raApiKey.empty();
        const bool loading = !unconfigured && m_ra.isFetching();
        std::string h = unconfigured ? "RetroAchievements Not Linked"
                      : (loading ? "Syncing RetroAchievements..." : "No RetroAchievements");
        nxui::Vec2 hsz = m_fonts.heading.measure(h);
        ren.drawText(h, {area.center().x - hsz.x * 0.5f, area.center().y - 6.f},
                     &m_fonts.heading, pal.textPrimary);

        std::string sub = unconfigured
            ? "Add your RetroAchievements Username & API Key in Settings → Chrysalis & Home"
            : (loading
                ? ("Loading " + m_cfg.raUsername + "'s RetroAchievements library...")
                : (LibraryManager::displayTitle(ent, m_cfg) + " does not have a RetroAchievements set."));
        sub = draw::ellipsize(sub, m_fonts.body, area.width - 80.f);
        nxui::Vec2 ssz = m_fonts.body.measure(sub);
        ren.drawText(sub, {area.center().x - ssz.x * 0.5f, area.center().y + 28.f},
                     &m_fonts.body, pal.textSecondary);

        if (!unconfigured) {
            std::string hint = "Press [X] to browse your " + m_cfg.raUsername + " RetroAchievements profile";
            nxui::Vec2 xsz = m_fonts.small.measure(hint);
            ren.drawText(hint, {area.center().x - xsz.x * 0.5f, area.center().y + 68.f},
                         &m_fonts.small, pal.accentMint);
        }
        return;
    }

    if (m_detailsGlobalRa && m_cachedGlobalRaCount > 1) {
        std::string sub = gp.consoleName + "   •   Game " + std::to_string(m_globalRaGameIdx + 1) +
                          "/" + std::to_string(m_cachedGlobalRaCount) + "   •   ZL / ZR: Switch Game";
        ren.drawText(sub, {area.x + 28.f, area.y + 62.f}, &m_fonts.small, pal.textSecondary);
    }

    if (gp.achievements.empty()) {
        std::string msg = m_ra.isFetching()
            ? ("Loading badges for " + gp.title + "...")
            : ("No achievements earned yet for " + gp.title + ".");
        nxui::Vec2 sz = m_fonts.body.measure(msg);
        ren.drawText(msg, {area.center().x - sz.x * 0.5f, area.center().y - 12.f},
                     &m_fonts.body, pal.textSecondary);
        return;
    }

    const int n = static_cast<int>(gp.achievements.size());
    m_achFocusIdx = std::clamp(m_achFocusIdx, 0, n - 1);

    const float padX = 32.f;
    const float startY = area.y + 88.f;
    const float cell = 82.f;
    const float gap = 16.f;

    const auto& foc = gp.achievements[m_achFocusIdx];
    const nxui::Rect focusCard{area.x + padX, startY, area.width - padX * 2.f, 90.f};
    draw::drawShadow(ren, focusCard, 18.f, 0.14f);
    ren.drawRoundedRect(focusCard, pal.isDark ? pal.cardSubtle : nxui::Color(0xF6F8FBFFu), 18.f);
    ren.drawRoundedRectOutline(focusCard, foc.unlocked ? pal.badgeTrophy : pal.accentMint, 18.f, 2.2f);

    const nxui::Rect fBadge{focusCard.x + 12.f, focusCard.y + 11.f, 68.f, 68.f};
    if (const auto* tex = m_ra.getBadgeTexture(foc.badgeName, foc.unlocked)) {
        draw::drawTextureCoverRounded(ren, tex, fBadge, 12.f);
    } else {
        ren.drawRoundedRect(fBadge, pal.cardDivider, 12.f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kTrophy, fBadge.center(),
                                foc.unlocked ? pal.badgeTrophy : pal.textMuted, 28.f);
    }
    if (foc.unlocked) {
        ren.drawRoundedRectOutline(fBadge, pal.badgeTrophy, 12.f, 2.5f);
    }

    ren.drawText(draw::ellipsize(foc.title, m_fonts.heading, focusCard.width - 175.f),
                 {fBadge.right() + 16.f, focusCard.y + 15.f}, &m_fonts.heading, pal.textPrimary);
    ren.drawText(draw::ellipsize(foc.description, m_fonts.body, focusCard.width - 175.f),
                 {fBadge.right() + 16.f, focusCard.y + 47.f}, &m_fonts.body, pal.textSecondary);

    std::string fp = std::to_string(foc.points) + " pts";
    draw::drawStatPill(ren, focusCard.right() - 96.f, focusCard.y + 28.f, 32.f,
                       foc.unlocked ? pal.badgeTrophy : pal.textMuted,
                       draw::icon::kStar, fp, m_fonts);

    constexpr int kCols = 7;
    const float gridY = focusCard.bottom() + 18.f;
    const int focusRow = m_achFocusIdx / kCols;
    if (focusRow < m_achScrollRow) m_achScrollRow = focusRow;
    if (focusRow >= m_achScrollRow + 3) m_achScrollRow = focusRow - 2;

    const float gridW = kCols * cell + (kCols - 1) * gap;
    const float gx0 = area.x + (area.width - gridW) * 0.5f;

    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < kCols; ++c) {
            int idx = (m_achScrollRow + r) * kCols + c;
            if (idx >= n) break;
            const auto& ach = gp.achievements[idx];
            const nxui::Rect br{gx0 + c * (cell + gap), gridY + r * (cell + gap), cell, cell};
            const bool isFoc = (idx == m_achFocusIdx);

            if (isFoc) draw::drawMintGlowRing(ren, br, 16.f, m_time, pal);
            else draw::drawShadow(ren, br, 16.f, 0.12f);

            ren.drawRoundedRect(br, pal.isDark ? pal.cardSubtle : nxui::Color::white(), 16.f);
            const nxui::Rect inner = br.shrunk(6.f);
            if (const auto* tex = m_ra.getBadgeTexture(ach.badgeName, ach.unlocked)) {
                draw::drawTextureCoverRounded(ren, tex, inner, 10.f,
                                              ach.unlocked ? nxui::Color::white()
                                                           : nxui::Color(0.75f, 0.75f, 0.78f, 0.55f));
            } else {
                ren.drawRoundedRect(inner, pal.cardSubtle, 10.f);
                draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kTrophy, inner.center(),
                                        ach.unlocked ? pal.badgeTrophy : pal.textMuted, 26.f);
            }
            if (ach.unlocked) {
                ren.drawRoundedRectOutline(inner, pal.badgeTrophy, 10.f, 2.2f);
            }
        }
    }
}

void ChrysalisApp::renderDetailsTrophyNxTab(nxui::Renderer& ren, const nxui::Rect& area, const LibraryEntry& ent) {
    const auto& pal = m_theme.palette();
    m_trophyLaunchBtnRect = {};
    m_trophyGlobalBtnRect = {};

    draw::drawShadow(ren, area, pal.cardRadius, 0.22f);
    ren.drawRoundedRect(area, pal.cardBg, pal.cardRadius);
    ren.drawRoundedRectOutline(area, pal.surfacePillBorder, pal.cardRadius, 1.f);

    auto tierColor = [&](TrophyTier tier) -> nxui::Color {
        switch (tier) {
            case TrophyTier::Platinum: return nxui::Color(0x63D7FFFFu);
            case TrophyTier::Gold:     return nxui::Color(0xF5B942FFu);
            case TrophyTier::Silver:   return nxui::Color(0xC2D0E0FFu);
            case TrophyTier::Bronze:   return nxui::Color(0xD48A55FFu);
        }
        return pal.badgeTrophy;
    };

    const bool installed = m_trophy.isInstalled();
    const bool hasNro = m_trophy.hasNro();
    const TrophyGameProgress& tp = m_detailsGlobalTrophy ? m_cachedGlobalTrophyProg : m_cachedDetailsTrophyProg;
    const bool matched = m_detailsGlobalTrophy ? (tp.numTotal > 0) : (m_cachedDetailsTrophyFound && tp.numTotal > 0);

    // Top-right action chips ([X] All Switch / This Game, [A] Open TrophyNX)
    float rightX = area.right() - 24.f;
    if (installed && m_cachedGlobalTrophyCount > 0) {
        const std::string gLbl = m_detailsGlobalTrophy ? "X  This Game" : "X  All Switch";
        const nxui::Vec2 gsz = m_fonts.small.measure(gLbl);
        const float gw = gsz.x + 26.f;
        m_trophyGlobalBtnRect = {rightX - gw, area.y + 22.f, gw, 30.f};
        ren.drawRoundedRect(m_trophyGlobalBtnRect, pal.cardSubtle, 15.f);
        ren.drawRoundedRectOutline(m_trophyGlobalBtnRect, pal.cardDivider, 15.f, 1.f);
        ren.drawText(gLbl, {m_trophyGlobalBtnRect.x + 13.f, m_trophyGlobalBtnRect.y + 6.f},
                     &m_fonts.small, pal.textSecondary);
        rightX = m_trophyGlobalBtnRect.x - 10.f;
    }
    if (installed && hasNro && matched) {
        const char* oLbl = "A  TrophyNX";
        const nxui::Vec2 osz = m_fonts.small.measure(oLbl);
        const float ow = osz.x + 26.f;
        m_trophyLaunchBtnRect = {rightX - ow, area.y + 22.f, ow, 30.f};
        ren.drawRoundedRect(m_trophyLaunchBtnRect, pal.accentMint.withAlpha(pal.isDark ? 0.24f : 0.16f), 15.f);
        ren.drawRoundedRectOutline(m_trophyLaunchBtnRect, pal.accentMint.withAlpha(0.75f), 15.f, 1.1f);
        ren.drawText(oLbl, {m_trophyLaunchBtnRect.x + 13.f, m_trophyLaunchBtnRect.y + 6.f},
                     &m_fonts.small, pal.isDark ? nxui::Color::white() : pal.accentMint.darker(0.65f));
        rightX = m_trophyLaunchBtnRect.x - 10.f;
    }

    const float maxTitleW = std::max(180.f, rightX - (area.x + 28.f));
    std::string header = "TrophyNX";
    if (m_detailsGlobalTrophy) {
        header = tp.name.empty() ? "TrophyNX  •  All Switch Games" : tp.name;
    }
    ren.drawText(draw::ellipsize(header, m_fonts.title, maxTitleW),
                 {area.x + 28.f, area.y + 18.f}, &m_fonts.title, pal.accentMint);

    // ── Empty State 1: TrophyNX not installed on SD ──────────────────────────
    if (!installed) {
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kTrophy,
                                {area.center().x, area.center().y - 70.f}, pal.textMuted, 56.f);
        const char* h = "TrophyNX Not Installed";
        const nxui::Vec2 hsz = m_fonts.heading.measure(h);
        ren.drawText(h, {area.center().x - hsz.x * 0.5f, area.center().y - 22.f},
                     &m_fonts.heading, pal.textPrimary);

        const std::string sub1 = draw::ellipsize(
            "Switch achievements are powered by TrophyNX (github.com/Imp3r1us/TrophyNX).",
            m_fonts.body, area.width - 72.f);
        const nxui::Vec2 s1 = m_fonts.body.measure(sub1);
        ren.drawText(sub1, {area.center().x - s1.x * 0.5f, area.center().y + 14.f},
                     &m_fonts.body, pal.textSecondary);

        const std::string sub2 = draw::ellipsize(
            "Once TrophyNX is installed on your SD card, your Switch trophies will show here automatically.",
            m_fonts.small, area.width - 72.f);
        const nxui::Vec2 s2 = m_fonts.small.measure(sub2);
        ren.drawText(sub2, {area.center().x - s2.x * 0.5f, area.center().y + 44.f},
                     &m_fonts.small, pal.textMuted);

        const nxui::Rect raNote{area.center().x - 244.f, area.center().y + 84.f, 488.f, 34.f};
        ren.drawRoundedRect(raNote, pal.cardSubtle, 17.f);
        ren.drawRoundedRectOutline(raNote, pal.cardDivider, 17.f, 1.f);
        const char* raTxt = "Retro ROMs use RetroAchievements  •  Link your RA key in Settings";
        const nxui::Vec2 rsz = m_fonts.micro.measure(raTxt);
        ren.drawText(raTxt, {raNote.center().x - rsz.x * 0.5f, raNote.center().y - rsz.y * 0.5f - 0.5f},
                     &m_fonts.micro, pal.accentMint);
        return;
    }

    // ── Empty State 2: TrophyNX installed, no scan snapshot for this game yet ─
    if (!matched) {
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kTrophy,
                                {area.center().x, area.center().y - 68.f}, pal.badgeTrophy.withAlpha(0.75f), 54.f);
        const char* h = "No TrophyNX Data for This Game Yet";
        const nxui::Vec2 hsz = m_fonts.heading.measure(h);
        ren.drawText(h, {area.center().x - hsz.x * 0.5f, area.center().y - 20.f},
                     &m_fonts.heading, pal.textPrimary);

        const std::string sub = draw::ellipsize(
            "Open TrophyNX once to scan " + LibraryManager::displayTitle(ent, m_cfg) +
            " — unlocked trophies and live progress will appear here automatically.",
            m_fonts.body, area.width - 72.f);
        const nxui::Vec2 ssz = m_fonts.body.measure(sub);
        ren.drawText(sub, {area.center().x - ssz.x * 0.5f, area.center().y + 16.f},
                     &m_fonts.body, pal.textSecondary);

        if (hasNro) {
            const nxui::Rect btn{area.center().x - 122.f, area.center().y + 62.f, 244.f, 40.f};
            m_trophyLaunchBtnRect = btn;
            draw::drawShadow(ren, btn, 20.f, 0.22f);
            ren.drawRoundedRect(btn, pal.accentMint, 20.f);
            const char* bl = "A  Open TrophyNX";
            const nxui::Vec2 bsz = m_fonts.body.measure(bl);
            ren.drawText(bl, {btn.center().x - bsz.x * 0.5f, btn.center().y - bsz.y * 0.5f - 0.5f},
                         &m_fonts.body, nxui::Color::white());
        }
        if (m_cachedGlobalTrophyCount > 0) {
            const std::string gHint = "Press [X] to browse your " + std::to_string(m_cachedGlobalTrophyCount) +
                                      " TrophyNX Switch games";
            const nxui::Vec2 gsz = m_fonts.small.measure(gHint);
            ren.drawText(gHint, {area.center().x - gsz.x * 0.5f, area.center().y + 116.f},
                         &m_fonts.small, pal.accentMint);
        }
        return;
    }

    // ── Summary Subtitle + Thin Completion Progress Bar ──────────────────────
    const int pct = (tp.numTotal > 0) ? ((tp.numUnlocked * 100) / tp.numTotal) : 0;
    std::string subLine = std::to_string(tp.numUnlocked) + " / " + std::to_string(tp.numTotal) +
                          " Trophies (" + std::to_string(pct) + "%)   •   " +
                          std::to_string(tp.pointsEarned) + " / " + std::to_string(tp.pointsTotal) + " pts";
    if (m_detailsGlobalTrophy && m_cachedGlobalTrophyCount > 1) {
        subLine += "   •   Game " + std::to_string(m_globalTrophyGameIdx + 1) + "/" +
                   std::to_string(m_cachedGlobalTrophyCount) + "  (ZL / ZR)";
    }
    ren.drawText(draw::ellipsize(subLine, m_fonts.small, area.width - 56.f),
                 {area.x + 28.f, area.y + 56.f}, &m_fonts.small, pal.textSecondary);

    const nxui::Rect barBg{area.x + 28.f, area.y + 80.f, area.width - 56.f, 6.f};
    ren.drawRoundedRect(barBg, pal.cardDivider, 3.f);
    if (tp.numTotal > 0 && tp.numUnlocked > 0) {
        const float frac = std::clamp(static_cast<float>(tp.numUnlocked) / static_cast<float>(tp.numTotal), 0.f, 1.f);
        const nxui::Color barCol = tp.hasPlatinum ? tierColor(TrophyTier::Platinum) : pal.badgeTrophy;
        ren.drawRoundedRect({barBg.x, barBg.y, std::max(8.f, barBg.width * frac), barBg.height}, barCol, 3.f);
    }

    // ── Focused Trophy Detail Card ───────────────────────────────────────────
    const int n = static_cast<int>(tp.trophies.size());
    m_achFocusIdx = std::clamp(m_achFocusIdx, 0, n - 1);
    const auto& foc = tp.trophies[static_cast<size_t>(m_achFocusIdx)];
    const nxui::Color focCol = tierColor(foc.tier);

    const nxui::Rect focusCard{area.x + 28.f, area.y + 96.f, area.width - 56.f, 88.f};
    draw::drawShadow(ren, focusCard, 18.f, 0.14f);
    ren.drawRoundedRect(focusCard, pal.isDark ? pal.cardSubtle : nxui::Color(0xF6F8FBFFu), 18.f);
    ren.drawRoundedRectOutline(focusCard, foc.unlocked ? focCol : pal.accentMint, 18.f, 2.0f);

    const nxui::Rect fBadge{focusCard.x + 13.f, focusCard.y + 13.f, 62.f, 62.f};
    ren.drawRoundedRect(fBadge, foc.unlocked ? focCol.withAlpha(0.24f) : pal.cardBg, 14.f);
    ren.drawRoundedRectOutline(fBadge, foc.unlocked ? focCol : pal.cardDivider, 14.f, foc.unlocked ? 2.0f : 1.1f);
    draw::drawGlyphCentered(ren, m_fonts.icons,
                            (foc.hidden && !foc.unlocked) ? draw::icon::kLock : draw::icon::kTrophy,
                            fBadge.center(), foc.unlocked ? focCol : pal.textMuted, 28.f);

    const std::string tierPts = std::string(TrophyNxService::tierLabel(foc.tier)) +
                                "  •  " + std::to_string(foc.points) + " pts";
    const nxui::Vec2 tpsz = m_fonts.micro.measure(tierPts);
    const float tpW = std::max(108.f, tpsz.x + 24.f);
    const nxui::Rect tpRect{focusCard.right() - tpW - 14.f, focusCard.y + 14.f, tpW, 26.f};
    ren.drawRoundedRect(tpRect, focCol.withAlpha(foc.unlocked ? 0.28f : 0.14f), 13.f);
    ren.drawRoundedRectOutline(tpRect, focCol.withAlpha(foc.unlocked ? 0.85f : 0.45f), 13.f, 1.f);
    ren.drawText(tierPts, {tpRect.center().x - tpsz.x * 0.5f, tpRect.center().y - tpsz.y * 0.5f - 0.5f},
                 &m_fonts.micro, foc.unlocked ? (pal.isDark ? nxui::Color::white() : focCol.darker(0.55f)) : pal.textSecondary);

    const float textX = fBadge.right() + 14.f;
    const float maxFocusTextW = std::max(160.f, tpRect.x - textX - 12.f);
    ren.drawText(draw::ellipsize(foc.name, m_fonts.heading, maxFocusTextW),
                 {textX, focusCard.y + 11.f}, &m_fonts.heading, pal.textPrimary);
    ren.drawText(draw::ellipsize(TrophyNxService::visibleDesc(foc), m_fonts.small, focusCard.width - 104.f),
                 {textX, focusCard.y + 39.f}, &m_fonts.small, pal.textSecondary);

    if (foc.unlocked) {
        const std::string uDate = TrophyNxService::formatUnlockDate(foc.unlockTime);
        const std::string uTxt = uDate.empty() ? "Unlocked" : ("Unlocked  •  " + uDate);
        ren.drawText(uTxt, {textX, focusCard.y + 62.f}, &m_fonts.micro, pal.accentMint);
    } else if (foc.showProgress && !foc.hidden && foc.target > 0.0) {
        const float ratio = static_cast<float>(TrophyNxService::progressRatio(foc));
        const nxui::Rect pbg{textX, focusCard.y + 67.f, 160.f, 7.f};
        ren.drawRoundedRect(pbg, pal.cardDivider, 3.5f);
        if (ratio > 0.005f) {
            ren.drawRoundedRect({pbg.x, pbg.y, std::max(7.f, pbg.width * ratio), pbg.height}, pal.accentMint, 3.5f);
        }
        ren.drawText(TrophyNxService::formatProgress(foc), {pbg.right() + 10.f, focusCard.y + 62.f},
                     &m_fonts.micro, pal.textSecondary);
    } else {
        ren.drawText(foc.hidden ? "Hidden Trophy" : "Locked", {textX, focusCard.y + 62.f},
                     &m_fonts.micro, pal.textMuted);
    }

    // ── Scrollable 2-Column × 4-Row Trophy Card Grid ─────────────────────────
    constexpr int kCols = 2;
    constexpr int kVisRows = 4;
    const int totalRows = (n + kCols - 1) / kCols;
    const int focusRow = m_achFocusIdx / kCols;
    if (focusRow < m_achScrollRow) m_achScrollRow = focusRow;
    if (focusRow >= m_achScrollRow + kVisRows) m_achScrollRow = focusRow - kVisRows + 1;
    m_achScrollRow = std::clamp(m_achScrollRow, 0, std::max(0, totalRows - kVisRows));

    const bool hasScroll = (totalRows > kVisRows);
    const float gridX = area.x + 28.f;
    const float gridY = focusCard.bottom() + 14.f;
    const float gridW = area.width - 56.f - (hasScroll ? 12.f : 0.f);
    constexpr float colGap = 14.f;
    constexpr float rowGap = 10.f;
    constexpr float cardH = 68.f;
    const float colW = (gridW - colGap) * 0.5f;

    for (int r = 0; r < kVisRows; ++r) {
        for (int c = 0; c < kCols; ++c) {
            const int idx = (m_achScrollRow + r) * kCols + c;
            if (idx >= n) break;
            const auto& item = tp.trophies[static_cast<size_t>(idx)];
            const nxui::Rect cr{gridX + c * (colW + colGap), gridY + r * (cardH + rowGap), colW, cardH};
            const bool isFoc = (idx == m_achFocusIdx);
            const nxui::Color tc = tierColor(item.tier);

            if (isFoc) draw::drawMintGlowRing(ren, cr, 14.f, m_time, pal);
            ren.drawRoundedRect(cr, isFoc ? pal.accentMint.withAlpha(pal.isDark ? 0.20f : 0.12f)
                                          : (item.unlocked ? pal.cardSubtle : pal.cardSubtle.withAlpha(0.55f)), 14.f);
            ren.drawRoundedRectOutline(cr, isFoc ? pal.accentMint
                                                 : (item.unlocked ? tc.withAlpha(0.65f) : pal.cardDivider),
                                       14.f, isFoc ? 1.8f : 1.f);

            // Circular tier medal
            const nxui::Vec2 mc{cr.x + 28.f, cr.center().y};
            ren.drawCircle(mc, 18.f, item.unlocked ? tc.withAlpha(0.24f) : pal.cardBg);
            draw::drawGlyphCentered(ren, m_fonts.icons,
                                    (item.hidden && !item.unlocked) ? draw::icon::kLock : draw::icon::kTrophy,
                                    mc, item.unlocked ? tc : pal.textMuted.withAlpha(0.65f), 20.f);

            // Right points label
            const std::string ptsStr = std::to_string(item.points) + "p";
            const nxui::Vec2 psz = m_fonts.micro.measure(ptsStr);
            ren.drawText(ptsStr, {cr.right() - psz.x - 12.f, cr.y + 13.f},
                         &m_fonts.micro, item.unlocked ? tc : pal.textMuted);

            const float cx = cr.x + 54.f;
            const float maxNameW = std::max(80.f, (cr.right() - psz.x - 20.f) - cx);
            ren.drawText(draw::ellipsize(item.name, m_fonts.small, maxNameW),
                         {cx, cr.y + 11.f}, &m_fonts.small,
                         item.unlocked ? pal.textPrimary : pal.textSecondary);

            // Bottom row: unlock date OR live progress bar OR short desc
            if (item.unlocked) {
                const std::string uDate = TrophyNxService::formatUnlockDate(item.unlockTime);
                ren.drawText(uDate.empty() ? "Unlocked" : ("Unlocked  •  " + uDate),
                             {cx, cr.y + 39.f}, &m_fonts.micro, pal.accentMint);
            } else if (item.showProgress && !item.hidden && item.target > 0.0) {
                const float ratio = static_cast<float>(TrophyNxService::progressRatio(item));
                const nxui::Rect mbg{cx, cr.y + 44.f, 118.f, 6.f};
                ren.drawRoundedRect(mbg, pal.cardDivider, 3.f);
                if (ratio > 0.005f) {
                    ren.drawRoundedRect({mbg.x, mbg.y, std::max(6.f, mbg.width * ratio), mbg.height},
                                        pal.accentMint, 3.f);
                }
                ren.drawText(draw::ellipsize(TrophyNxService::formatProgress(item), m_fonts.micro,
                                             cr.right() - mbg.right() - 18.f),
                             {mbg.right() + 8.f, cr.y + 39.f}, &m_fonts.micro, pal.textSecondary);
            } else {
                ren.drawText(draw::ellipsize(TrophyNxService::visibleDesc(item), m_fonts.micro, cr.width - 68.f),
                             {cx, cr.y + 39.f}, &m_fonts.micro, pal.textMuted);
            }
        }
    }

    if (hasScroll) {
        const float trackH = kVisRows * cardH + (kVisRows - 1) * rowGap;
        const nxui::Rect track{area.right() - 22.f, gridY, 4.f, trackH};
        ren.drawRoundedRect(track, pal.cardDivider, 2.f);
        const float thumbH = std::max(28.f, trackH * (static_cast<float>(kVisRows) / static_cast<float>(totalRows)));
        const float maxOff = static_cast<float>(std::max(1, totalRows - kVisRows));
        const float thumbY = track.y + (trackH - thumbH) * (static_cast<float>(m_achScrollRow) / maxOff);
        ren.drawRoundedRect({track.x, thumbY, track.width, thumbH}, pal.accentMint, 2.f);
    }
}

void ChrysalisApp::renderDetailsActivityTab(nxui::Renderer& ren, const nxui::Rect& area, const LibraryEntry& ent) {
    const auto& pal = m_theme.palette();

    draw::drawShadow(ren, area, pal.cardRadius, 0.22f);
    ren.drawRoundedRect(area, pal.cardBg, pal.cardRadius);
    ren.drawRoundedRectOutline(area, pal.surfacePillBorder, pal.cardRadius, 1.f);

    const GameActivityStats& stats = m_detailsGlobalActivity
        ? cachedOverallStats()
        : cachedDetailsStatsForEntry(ent);

    ren.drawText(m_detailsGlobalActivity ? "Activity Log  •  All Games" : "Activity Log",
                 {area.x + 32.f, area.y + 24.f}, &m_fonts.title, pal.accentMint);

    // Native Switch [X] toggle pill (This Game / All Games)
    {
        const char* toggleLbl = m_detailsGlobalActivity ? "This Game" : "All Games";
        const nxui::Vec2 sz = m_fonts.small.measure(toggleLbl);
        const float pillW = sz.x + 54.f;
        const nxui::Rect tr{area.right() - pillW - 28.f, area.y + 26.f, pillW, 34.f};
        ren.drawRoundedRect(tr, pal.surfacePill, 17.f);
        ren.drawRoundedRectOutline(tr, pal.surfacePillBorder, 17.f, 1.1f);
        const float cw = draw::drawButtonChip(ren, tr.x + 10.f, tr.center().y, "X", pal, m_fonts);
        ren.drawText(toggleLbl, {tr.x + 16.f + cw, tr.center().y - sz.y * 0.5f - 0.5f},
                     &m_fonts.small, pal.textPrimary);
    }

    // Left Column: 5 frosted mini-stat cards with crisp icons (balanced to 514px mainCard height!)
    const float tblX = area.x + 28.f;
    const float tblW = 342.f;
    float rowY = area.y + 88.f;
    constexpr float rowH = 66.f;
    constexpr float rowGap = 12.f;

    struct StatRow { const char* label; std::string value; uint32_t glyph; nxui::Color col; };
    const StatRow rows[5] = {
        {"Play Time",         SystemInfo::formatDuration(stats.totalPlaySec), draw::icon::kClock, pal.accentMint},
        {"Times Played",      stats.timesPlayed > 0
                                  ? (std::to_string(stats.timesPlayed) + (stats.timesPlayed == 1 ? " session" : " sessions"))
                                  : "0 sessions", draw::icon::kHistory, pal.badgeSessions},
        {"Average Session",   SystemInfo::formatDuration(stats.avgPlaySec), draw::icon::kSpeed, pal.badgeTime},
        {"First Played",      SystemInfo::formatDate(stats.firstPlayedPosix), draw::icon::kSparkle, pal.badgeTrophy},
        {"Last Played",       SystemInfo::formatDate(stats.lastPlayedPosix), draw::icon::kCheckCircle, pal.badgePlatform},
    };

    for (int i = 0; i < 5; ++i) {
        const nxui::Rect rc{tblX, rowY, tblW, rowH};
        ren.drawRoundedRect(rc, pal.cardSubtle, 15.f);
        ren.drawRoundedRectOutline(rc, pal.cardDivider, 15.f, 1.f);
        ren.drawCircle({rc.x + 25.f, rc.center().y}, 16.f, rows[i].col.withAlpha(0.18f));
        draw::drawGlyphCentered(ren, m_fonts.icons, rows[i].glyph, {rc.x + 25.f, rc.center().y}, rows[i].col, 18.f);
        ren.drawText(rows[i].label, {rc.x + 50.f, rc.center().y - 8.f}, &m_fonts.small, pal.textSecondary);
        const nxui::Vec2 vsz = m_fonts.body.measure(rows[i].value);
        ren.drawText(rows[i].value, {rc.right() - vsz.x - 16.f, rc.center().y - vsz.y * 0.5f - 0.5f},
                     &m_fonts.body, pal.textPrimary);
        rowY += rowH + rowGap;
    }

    // Right Column: Wii U / 3DS-style 7-Day Activity Bar Graph inside a recessed rounded well
    const nxui::Rect chartCard{tblX + tblW + 20.f, area.y + 88.f,
                               area.right() - (tblX + tblW + 20.f) - 26.f, 378.f};
    ren.drawRoundedRect(chartCard, pal.cardSubtle, 18.f);
    ren.drawRoundedRectOutline(chartCard, pal.cardDivider, 18.f, 1.f);
    ren.drawText("Last 7 Days", {chartCard.x + 18.f, chartCard.y + 14.f}, &m_fonts.small, pal.textSecondary);

    const float chartX = chartCard.x + 46.f;
    const float chartY = chartCard.y + 48.f;
    const float chartW = chartCard.width - 62.f;
    const float chartH = 274.f;

    float maxHr = 1.f;
    for (float h : stats.dailyHours) maxHr = std::max(maxHr, h);
    const int maxTick = std::max(3, static_cast<int>(std::ceil(maxHr)));

    for (int t = 0; t <= maxTick; ++t) {
        const float frac = static_cast<float>(t) / static_cast<float>(maxTick);
        const float gy = chartY + chartH * (1.f - frac);
        const nxui::Color gridCol = (t == 0) ? pal.surfacePillBorder : pal.cardDivider.withAlpha(0.75f);
        ren.drawRect({chartX, gy, chartW, (t == 0) ? 1.8f : 1.0f}, gridCol);
        if (t > 0) {
            const std::string lbl = std::to_string(t) + "h";
            const nxui::Vec2 lsz = m_fonts.micro.measure(lbl);
            ren.drawText(lbl, {chartX - lsz.x - 10.f, gy - lsz.y * 0.5f}, &m_fonts.micro, pal.textMuted);
        }
    }

    const float slotW = chartW / 7.f;
    const float barW = std::min(34.f, slotW * 0.54f);
    const auto& dayLabels = m_sys.status().dayLabels;

    for (int d = 0; d < 7; ++d) {
        const float cx = chartX + slotW * (d + 0.5f);
        const bool isToday = (d == 6);
        const float hrs = stats.dailyHours[d];
        const float barH = std::clamp((hrs / static_cast<float>(maxTick)) * chartH, 0.f, chartH);

        if (isToday) {
            // Subtle vertical column highlight for Today
            const nxui::Rect colBg{cx - slotW * 0.42f, chartY - 6.f, slotW * 0.84f, chartH + 8.f};
            ren.drawRoundedRect(colBg, pal.accentMint.withAlpha(pal.isDark ? 0.12f : 0.08f), 10.f);
        }

        if (barH > 5.f) {
            const nxui::Rect br{cx - barW * 0.5f, chartY + chartH - barH, barW, barH};
            const float brad = std::min(10.f, barW * 0.45f);
            if (isToday) {
                ren.drawRoundedRect(br.expanded(2.5f), pal.accentMint.withAlpha(0.24f), brad + 2.f);
            }
            const nxui::Color topCol = isToday ? pal.accentMint : nxui::Color(0x36E298FFu);
            const nxui::Color botCol = isToday ? pal.accentMint.darker(0.75f) : nxui::Color(0x16BFA0D0u);
            ren.drawRoundedRect(br, topCol, brad);
            ren.drawRoundedRect({br.x, br.y + br.height * 0.45f, br.width, br.height * 0.55f}, botCol, brad);
            // Crisp top specular highlight pill on capsule cap
            if (br.height > 14.f) {
                ren.drawRoundedRect({br.x + 5.f, br.y + 3.f, br.width - 10.f, 3.f},
                                    nxui::Color(1.f, 1.f, 1.f, 0.42f), 1.5f);
            }
            // Crisp exact duration micro-label floating above bar
            char hbuf[16]{};
            if (hrs >= 1.f) std::snprintf(hbuf, sizeof(hbuf), "%.1fh", hrs);
            else            std::snprintf(hbuf, sizeof(hbuf), "%dm", std::max(1, static_cast<int>(std::round(hrs * 60.f))));
            const nxui::Vec2 hsz = m_fonts.micro.measure(hbuf);
            ren.drawText(hbuf, {cx - hsz.x * 0.5f, std::max(chartY - 14.f, br.y - hsz.y - 4.f)},
                         &m_fonts.micro, isToday ? pal.accentMint : pal.textSecondary);
        } else {
            ren.drawRoundedRect({cx - barW * 0.5f, chartY + chartH - 5.f, barW, 5.f},
                                pal.cardDivider, 2.5f);
        }

        const nxui::Vec2 dsz = m_fonts.micro.measure(dayLabels[d]);
        if (isToday) {
            const nxui::Rect tp{cx - dsz.x * 0.5f - 8.f, chartY + chartH + 8.f, dsz.x + 16.f, 20.f};
            ren.drawRoundedRect(tp, pal.accentMint, 10.f);
            ren.drawText(dayLabels[d], {tp.center().x - dsz.x * 0.5f, tp.center().y - dsz.y * 0.5f - 0.5f},
                         &m_fonts.micro, nxui::Color::white());
        } else {
            ren.drawText(dayLabels[d], {cx - dsz.x * 0.5f, chartY + chartH + 11.f},
                         &m_fonts.micro, pal.textSecondary);
        }
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// SNAPSHOTS SCREENSHOT & VIDEO CLIP VIEWER
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::renderSnapshots(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const int n = m_album.totalCount();

    AlbumShot curShot{};
    const bool hasShot = (n > 0) && m_album.getShot(m_snapshotsIndex, curShot);
    const LibraryEntry* gameEnt = hasShot ? m_lib.findByTitleId(curShot.titleId) : nullptr;
    const std::string gameTitle = gameEnt ? LibraryManager::displayTitle(*gameEnt, m_cfg) : "Switch Capture";

    if (m_snapshotsFullscreen && hasShot) {
        ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color::black());
        if (const auto* tex = m_album.getTexture(m_snapshotsIndex, !curShot.isVideo)) {
            draw::drawTextureContain(ren, tex, {0.f, 0.f, kScreenW, kScreenH}, false);
        }
        if (curShot.isVideo) {
            const nxui::Vec2 c{kScreenW * 0.5f, kScreenH * 0.5f};
            ren.drawCircle(c, 42.f, nxui::Color(0x121620CCu));
            ren.drawRoundedRectOutline({c.x - 42.f, c.y - 42.f, 84.f, 84.f}, pal.accentMint, 42.f, 2.5f);
            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPlay, c, nxui::Color::white(), 44.f);
        }
        // Subtle top-left back pill matching touch hitbox (M6)
        const nxui::Rect bp{24.f, 22.f, 98.f, 40.f};
        ren.drawRoundedRect(bp, nxui::Color(0x14171EC8u), 20.f);
        draw::drawButtonChip(ren, bp.x + 10.f, bp.center().y, "B", pal, m_fonts);
        ren.drawText("Back", {bp.x + 42.f, bp.y + 10.f}, &m_fonts.small, nxui::Color::white());

        std::string info = gameTitle + "  •  " + curShot.dateLabel +
                           (curShot.timeLabel.empty() ? "" : (" " + curShot.timeLabel)) +
                           "  (" + std::to_string(m_snapshotsIndex + 1) + "/" + std::to_string(n) + ")" +
                           (curShot.isVideo ? "  •  A: Play  •  X: Delete" : "  •  X: Delete");
        nxui::Vec2 sz = m_fonts.body.measure(info);
        const float w = std::min(960.f, sz.x + 44.f);
        const nxui::Rect pill{(kScreenW - w) * 0.5f, kScreenH - 64.f, w, 44.f};
        ren.drawRoundedRect(pill, nxui::Color(0x14171ED8u), 22.f);
        ren.drawText(draw::ellipsize(info, m_fonts.body, w - 36.f),
                     {pill.x + 22.f, pill.y + 11.f}, &m_fonts.body, nxui::Color::white());
        return;
    }

    draw::drawSnapshotsGinghamBg(ren, pal.isDark);

    const nxui::Rect backPill{28.f, 22.f, 92.f, 44.f};
    ren.drawRoundedRect(backPill, pal.isDark ? nxui::Color(0x2E323DFFu) : nxui::Color(0xD8DCE4FFu), 22.f);
    draw::drawButtonChip(ren, backPill.x + 12.f, backPill.center().y, "B", pal, m_fonts);
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kHome,
                            {backPill.x + 62.f, backPill.center().y}, pal.textPrimary, 22.f);
    ren.drawText("Snapshots", {backPill.right() + 14.f, 28.f}, &m_fonts.title, pal.textPrimary);

    std::string cntText = !hasShot
        ? "No Captures"
        : (std::to_string(m_snapshotsIndex + 1) + " / " + std::to_string(n));
    draw::drawStatPill(ren, kScreenW - 190.f, 24.f, 42.f, nxui::Color(0xFF6B8BFFu),
                       draw::icon::kFullscreen, cntText, m_fonts);

    if (!hasShot) {
        const std::string emptyMsg = m_album.scanning()
            ? "Scanning Switch Album screenshots & videos..."
            : "No captures found in Switch Album yet!";
        nxui::Vec2 sz = m_fonts.body.measure(emptyMsg);
        const nxui::Rect card{(kScreenW - 720.f) * 0.5f, 260.f, 720.f, 180.f};
        draw::drawShadow(ren, card, 24.f, 0.16f);
        ren.drawRoundedRect(card, pal.cardBg, 24.f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSnapshots,
                                {card.center().x, card.y + 62.f}, nxui::Color(0xFF6B8BFFu), 44.f);
        ren.drawText(emptyMsg, {card.center().x - sz.x * 0.5f, card.y + 114.f},
                     &m_fonts.body, pal.textSecondary);
        return;
    }

    for (int offset = 2; offset >= 1; --offset) {
        if (offset >= n) continue;
        int idx = (m_snapshotsIndex + offset) % n;
        const float w = 520.f - offset * 52.f;
        const float h = w * 9.f / 16.f;
        const nxui::Rect fr{560.f + offset * 175.f, 195.f + offset * 34.f, w, h};
        draw::drawShadow(ren, fr, 22.f, 0.18f);
        ren.drawRoundedRect(fr, nxui::Color::white(), 22.f);
        if (const auto* tex = m_album.getTexture(idx, false)) {
            draw::drawTextureCoverRounded(ren, tex, fr.shrunk(9.f), 14.f);
        } else {
            ren.drawRoundedRect(fr.shrunk(9.f), pal.cardSubtle, 14.f);
        }
    }

    const nxui::Rect mainFrame{74.f, 128.f, 736.f, 434.f};
    draw::drawShadow(ren, mainFrame, 24.f, 0.24f);
    ren.drawRoundedRect(mainFrame, nxui::Color::white(), 24.f);
    if (const auto* tex = m_album.getTexture(m_snapshotsIndex, !curShot.isVideo)) {
        draw::drawTextureCoverRounded(ren, tex, mainFrame.shrunk(11.f), 15.f);
    } else {
        ren.drawRoundedRect(mainFrame.shrunk(11.f), pal.cardSubtle, 15.f);
        draw::drawGlyphCentered(ren, m_fonts.icons,
                                curShot.isVideo ? draw::icon::kVideocam : draw::icon::kSnapshots,
                                mainFrame.center(), pal.textMuted, 48.f);
    }

    // Playable Video Clip badge overlay on MP4 captures!
    if (curShot.isVideo) {
        ren.drawCircle(mainFrame.center(), 38.f, nxui::Color(0x121620CCu));
        ren.drawRoundedRectOutline({mainFrame.center().x - 38.f, mainFrame.center().y - 38.f, 76.f, 76.f},
                                   pal.accentMint, 38.f, 2.5f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPlay,
                                mainFrame.center(), nxui::Color::white(), 40.f);
        draw::drawStatPill(ren, mainFrame.x + 26.f, mainFrame.y + 26.f, 32.f,
                           nxui::Color(0xFF4258FFu), draw::icon::kVideocam, "VIDEO  •  A Play", m_fonts);
    }

    const nxui::Rect metaPill{mainFrame.x + 56.f, mainFrame.bottom() - 44.f, 590.f, 94.f};
    draw::drawShadow(ren, metaPill, 22.f, 0.20f);
    ren.drawRoundedRect(metaPill, pal.cardBg, 22.f);

    const nxui::Rect badgeRect{metaPill.x + 20.f, metaPill.y + 18.f, 58.f, 58.f};
    if (gameEnt && gameEnt->iconTex && gameEnt->iconTex->valid()) {
        draw::drawTextureCoverRounded(ren, gameEnt->iconTex.get(), badgeRect, 14.f);
    } else {
        ren.drawRoundedRect(badgeRect, nxui::Color(0xFF6B8BFFu), 14.f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSnapshots, badgeRect.center(),
                                nxui::Color::white(), 30.f);
    }

    ren.drawText(draw::ellipsize(gameTitle, m_fonts.heading, metaPill.width - 114.f),
                 {badgeRect.right() + 16.f, metaPill.y + 18.f}, &m_fonts.heading, pal.textPrimary);
    std::string dtStr = curShot.dateLabel + (curShot.timeLabel.empty() ? "" : ("   •   " + curShot.timeLabel)) +
                        (curShot.isVideo ? "   •   A: Play   •   X: Delete" : "   •   A: Fullscreen   •   X: Delete");
    ren.drawText(draw::ellipsize(dtStr, m_fonts.small, metaPill.width - 114.f),
                 {badgeRect.right() + 16.f, metaPill.y + 54.f}, &m_fonts.small, pal.textSecondary);
}

// ═════════════════════════════════════════════════════════════════════════════
// R-BUTTON QUICK CONTROL CENTER SLIDE-OUT DRAWER (OVERLAYSCREEN::QUICKDRAWER)
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::openQuickDrawer() {
    // Refresh Wi-Fi / BT radio flags quickly (single lightweight setsys read)
    bool flag = false;
    if (R_SUCCEEDED(setsysGetWirelessLanEnableFlag(&flag))) m_sysSet.wifiEnabled = flag;
    if (R_SUCCEEDED(setsysGetBluetoothEnableFlag(&flag)))   m_sysSet.btEnabled = flag;

    m_overlay = OverlayScreen::QuickDrawer;
    m_quickDrawerCursor = 0;
    m_quickDrawerSubCol = 0;
    m_audio.play(SoundId::OpenModal);
    triggerHapticTick(0.06f, 12);
    app().requestRedraw();
}

void ChrysalisApp::closeQuickDrawer(bool silent) {
    if (m_overlay == OverlayScreen::QuickDrawer) {
        m_overlay = OverlayScreen::None;
    }
    if (!silent) {
        m_audio.play(SoundId::Back);
    }
    app().requestRedraw();
}

void ChrysalisApp::handleQuickDrawerInput(const NavDirs& nav, float dt) {
    if (m_quickBrightThrottle > 0.f) {
        m_quickBrightThrottle = std::max(0.f, m_quickBrightThrottle - dt);
    }
    auto& in = app().input();

    if (in.isDown(nxui::Button::B) || in.isDown(nxui::Button::R)) {
        closeQuickDrawer(false);
        return;
    }

    // 13 logical rows:
    //  0: Brightness slider
    //  1: HOME BGM volume slider (A toggles mute/enable)
    //  2: Media / YT Music volume slider
    //  3: Radios (0=Wi-Fi, 1=Airplane, 2=Bluetooth)
    //  4: Layout switcher (HeroShelf / FullGrid / CinemaCovers / DeckStage)
    //  5: SFX Sound Pack cycler (live previewSfxPack!)
    //  6: Accent / Adaptive Glow cycler
    //  7: Now Playing controls (0=Prev, 1=Play/Pause, 2=Next)
    //  8: Quick Launch row 0 (0=QR Companion, 1=Pick for Me)
    //  9: Quick Launch row 1 (0=Playtime Insights, 1=Sysmodules)
    // 10: Quick Launch row 2 (0=HB Updater, 1=USB MTP)
    // 11: Quick Launch row 3 (0=Backups, 1=All Settings)
    // 12: Power Bar (0=Sleep, 1=Reboot, 2=Hekate, 3=Shutdown)
    constexpr int kRows = 13;
    auto maxColsForRow = [](int r) -> int {
        if (r == 3 || r == 7) return 3;
        if (r >= 8 && r <= 11) return 2;
        if (r == 12) return 4;
        return 1;
    };

    if (nav.up) {
        m_quickDrawerCursor = (m_quickDrawerCursor + kRows - 1) % kRows;
        m_quickDrawerSubCol = std::clamp(m_quickDrawerSubCol, 0, maxColsForRow(m_quickDrawerCursor) - 1);
        m_audio.play(SoundId::Move);
        return;
    }
    if (nav.down) {
        m_quickDrawerCursor = (m_quickDrawerCursor + 1) % kRows;
        m_quickDrawerSubCol = std::clamp(m_quickDrawerSubCol, 0, maxColsForRow(m_quickDrawerCursor) - 1);
        m_audio.play(SoundId::Move);
        return;
    }

    auto adjustSlider = [&](int which, float newVal, bool playUp) {
        newVal = std::clamp(newVal, 0.f, 1.f);
        if (which == 0) {
            float nb = std::clamp(newVal, 0.05f, 1.f);
            if (DaemonBridge::isQLaunchBuild()) m_daemon.setBrightness(nb);
            m_sys.setBrightness(nb);
        } else if (which == 1) {
            m_cfg.bgmVolume = newVal;
            if (newVal > 0.01f && !m_cfg.enableBgm) m_cfg.enableBgm = true;
            applyAudioSettings();
            m_cfg.save();
        } else {
            m_cfg.mediaVolume = newVal;
            m_audio.setMediaVolume(m_cfg.mediaVolume);
            m_videoPlayer.setVolume(m_cfg.mediaVolume);
            m_cfg.save();
        }
        m_audio.play(playUp ? SoundId::SliderUp : SoundId::SliderDown);
        triggerHapticTick(0.05f, 10);
    };

    auto toggleRadio = [&](int col) {
        if (col == 0) {
            bool nv = !m_sysSet.wifiEnabled;
            if (R_SUCCEEDED(setsysSetWirelessLanEnableFlag(nv))) {
                m_sysSet.wifiEnabled = nv;
                showToast(nv ? "Wi-Fi Enabled" : "Wi-Fi Disabled", 1.6f);
                m_audio.play(nv ? SoundId::ToggleOn : SoundId::ToggleOff);
                triggerHapticTick(0.08f, 14);
            }
        } else if (col == 1) {
            bool airOn = (!m_sysSet.wifiEnabled && !m_sysSet.btEnabled);
            bool enableRadios = airOn;
            if (!enableRadios && DaemonBridge::isQLaunchBuild()) {
                if (m_sysSet.btGamepadPairing) {
                    m_daemon.setBluetoothGamepadPairing(false);
                    m_sysSet.btGamepadPairing = false;
                    invalidateSettingsRowsCache();
                }
                if (m_sysSet.btAudioDiscovering) {
                    m_daemon.setBluetoothAudioDiscovering(false);
                    m_sysSet.btAudioDiscovering = false;
                    invalidateSettingsRowsCache();
                }
            }
            const Result rcWifi = setsysSetWirelessLanEnableFlag(enableRadios);
            const Result rcBt   = setsysSetBluetoothEnableFlag(enableRadios);
            if (R_SUCCEEDED(rcWifi)) m_sysSet.wifiEnabled = enableRadios;
            if (R_SUCCEEDED(rcBt))   m_sysSet.btEnabled = enableRadios;
            if (R_SUCCEEDED(rcWifi) || R_SUCCEEDED(rcBt)) {
                showToast(enableRadios ? "Airplane Mode Off" : "Airplane Mode On", 1.6f);
                m_audio.play(enableRadios ? SoundId::ToggleOff : SoundId::ToggleOn);
                triggerHapticTick(0.08f, 14);
            } else {
                showToast("Unable to change Airplane Mode", 2.0f);
                m_audio.play(SoundId::Back);
            }
        } else {
            bool nv = !m_sysSet.btEnabled;
            if (!nv && DaemonBridge::isQLaunchBuild()) {
                if (m_sysSet.btGamepadPairing) {
                    m_daemon.setBluetoothGamepadPairing(false);
                    m_sysSet.btGamepadPairing = false;
                    invalidateSettingsRowsCache();
                }
                if (m_sysSet.btAudioDiscovering) {
                    m_daemon.setBluetoothAudioDiscovering(false);
                    m_sysSet.btAudioDiscovering = false;
                    invalidateSettingsRowsCache();
                }
            }
            if (R_SUCCEEDED(setsysSetBluetoothEnableFlag(nv))) {
                m_sysSet.btEnabled = nv;
                showToast(nv ? "Bluetooth Enabled" : "Bluetooth Disabled", 1.6f);
                m_audio.play(nv ? SoundId::ToggleOn : SoundId::ToggleOff);
                triggerHapticTick(0.08f, 14);
            }
        }
    };

    auto cycleQuickSetting = [&](int row, int delta) {
        if (row == 4) {
            cycleHomeLayout(delta);
        } else if (row == 5) {
            m_cfg.sfxPack = (m_cfg.sfxPack + delta + 6) % 6;
            m_audio.previewSfxPack(m_cfg.sfxPack);
            m_cfg.save();
            triggerHapticTick(0.07f, 12);
            showToast(std::string("SFX Pack: ") + Config::sfxPackName(m_cfg.sfxPack), 1.6f);
        } else if (row == 6) {
            m_cfg.accentPreset = (m_cfg.accentPreset + delta + 6) % 6;
            if (m_cfg.accentPreset == 5) m_cfg.adaptiveAccentGlow = true;
            m_cfg.save();
            m_audio.play(SoundId::Tab);
            triggerHapticTick(0.07f, 12);
            showToast(std::string("Accent: ") + Config::accentPresetName(m_cfg.accentPreset), 1.6f);
        }
    };

    auto activateMediaBtn = [&](int col) {
        if (m_ytMusic.isActive()) {
            if (col == 0)      { m_ytMusic.prev(); m_audio.play(SoundId::Tab); }
            else if (col == 1) { m_ytMusic.togglePause(); m_audio.play(SoundId::Select); }
            else               { m_ytMusic.next(); m_audio.play(SoundId::Tab); }
        } else if (m_spotifySnap.signedIn && m_spotifySnap.now.active) {
            if (col == 0)      { m_spotify.prevTrack(); m_audio.play(SoundId::Tab); }
            else if (col == 1) { m_spotify.togglePlayPause(); m_audio.play(SoundId::Select); }
            else               { m_spotify.nextTrack(); m_audio.play(SoundId::Tab); }
        } else {
            if (col == 1) {
                m_cfg.enableBgm = !m_cfg.enableBgm;
                applyAudioSettings();
                m_cfg.save();
                m_audio.play(m_cfg.enableBgm ? SoundId::ToggleOn : SoundId::ToggleOff);
                showToast(m_cfg.enableBgm ? "HOME BGM Playing" : "HOME BGM Muted", 1.5f);
            } else {
                std::string tr = m_audio.nextTrack();
                m_audio.play(SoundId::Tab);
                if (!tr.empty()) showToast("Now Playing: " + tr, 1.8f);
            }
        }
        triggerHapticTick(0.06f, 12);
    };

    auto activateLaunchTile = [&](int idx) {
        triggerHapticTick(0.08f, 14);
        switch (idx) {
            case 0: // QR Phone Companion
                closeQuickDrawer(true);
                openCompanionModal();
                break;
            case 1: // Pick for Me
                closeQuickDrawer(true);
                openPickForMe();
                break;
            case 2: // Playtime Insights
                closeQuickDrawer(true);
                openPlaytimeChartModal();
                break;
            case 3: // Sysmodules
                closeQuickDrawer(true);
                openSysmodulesModal();
                break;
            case 4: // HB Updater
                closeQuickDrawer(true);
                openHbUpdaterModal();
                break;
            case 5: { // USB MTP live toggle
                if (m_mtp.isActive()) {
                    m_mtp.stop();
                    const bool synced = syncExternalConfigAfterMtp(true);
                    showToast(synced ? "USB MTP Stopped — Config synced" : "USB MTP Stopped", 2.2f);
                    m_audio.play(SoundId::ToggleOff);
                } else {
                    if (hasActiveCriticalSdWrite()) {
                        showToast("Wait for active SD write / install to finish before starting MTP!", 2.8f);
                        m_audio.play(SoundId::Back);
                        break;
                    }
                    if (m_mtp.start()) {
                        showToast("USB MTP Ready — Connect USB-C to PC", 2.4f);
                        m_audio.play(SoundId::ToggleOn);
                    } else {
                        showToast("Failed to start USB MTP", 2.4f);
                        m_audio.play(SoundId::Back);
                    }
                }
                break;
            }
            case 6: // Config Backups
                closeQuickDrawer(true);
                openBackupsModal();
                break;
            case 7: // All Settings
                closeQuickDrawer(true);
                openSettings(0);
                break;
            default: break;
        }
    };

    auto activatePowerTile = [&](int idx) {
        closeQuickDrawer(true);
        if (idx == 0) {
            m_audio.play(SoundId::Select);
            requestSystemSleep();
        } else if (idx == 1) {
            if (hasActiveCriticalSdWrite()) {
                showToast("Wait for active SD write / install to finish!", 2.6f);
                m_audio.play(SoundId::Back);
                return;
            }
            openConfirmModal("Restart Nintendo Switch?",
                             "Safely flushes microSD writes and reboots Horizon OS (AutoRCM-safe).",
                             "Restart Now", true, [this]() {
                                 if (!prepareSafePowerAction()) return;
                                 if (DaemonBridge::isQLaunchBuild()) m_daemon.rebootConsole();
                                 else spsmShutdown(true);
                             });
        } else if (idx == 2) {
            if (hasActiveCriticalSdWrite()) {
                showToast("Wait for active SD write / install to finish!", 2.6f);
                m_audio.play(SoundId::Back);
                return;
            }
            openConfirmModal("Reboot to Hekate?",
                             "Boots directly into Hekate's menu (Erista payload / Mariko & OLED RTC).",
                             "Reboot to Hekate", false, [this]() {
                                 if (!prepareSafePowerAction()) return;
                                 if (DaemonBridge::isQLaunchBuild()) m_daemon.rebootToHekate();
                                 else rebootToHekateStandalone();
                             });
        } else if (idx == 3) {
            if (hasActiveCriticalSdWrite()) {
                showToast("Wait for active SD write / install to finish!", 2.6f);
                m_audio.play(SoundId::Back);
                return;
            }
            openConfirmModal("Power Off Nintendo Switch?",
                             "Safely flushes microSD writes and shuts down your console completely.",
                             "Power Off", true, [this]() {
                                 if (!prepareSafePowerAction()) return;
                                 if (DaemonBridge::isQLaunchBuild()) m_daemon.shutdownConsole();
                                 else spsmShutdown(false);
                             });
        }
    };

    if (nav.left || nav.right) {
        const int delta = nav.right ? 1 : -1;
        if (m_quickDrawerCursor == 0) {
            adjustSlider(0, m_sys.status().brightness + delta * 0.1f, delta > 0);
        } else if (m_quickDrawerCursor == 1) {
            adjustSlider(1, m_cfg.bgmVolume + delta * 0.1f, delta > 0);
        } else if (m_quickDrawerCursor == 2) {
            adjustSlider(2, m_cfg.mediaVolume + delta * 0.1f, delta > 0);
        } else if (m_quickDrawerCursor >= 4 && m_quickDrawerCursor <= 6) {
            cycleQuickSetting(m_quickDrawerCursor, delta);
        } else {
            const int cols = maxColsForRow(m_quickDrawerCursor);
            m_quickDrawerSubCol = (m_quickDrawerSubCol + delta + cols) % cols;
            m_audio.play(SoundId::Move);
        }
        return;
    }

    if (in.isDown(nxui::Button::A)) {
        if (m_quickDrawerCursor == 1) {
            m_cfg.enableBgm = !m_cfg.enableBgm;
            applyAudioSettings();
            m_cfg.save();
            m_audio.play(m_cfg.enableBgm ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.07f, 12);
            showToast(m_cfg.enableBgm ? "HOME BGM Enabled" : "HOME BGM Muted", 1.5f);
        } else if (m_quickDrawerCursor == 3) {
            toggleRadio(m_quickDrawerSubCol);
        } else if (m_quickDrawerCursor == 4 || m_quickDrawerCursor == 5) {
            cycleQuickSetting(m_quickDrawerCursor, 1);
        } else if (m_quickDrawerCursor == 6) {
            if (m_cfg.accentPreset == 5) {
                m_cfg.adaptiveAccentGlow = !m_cfg.adaptiveAccentGlow;
                m_cfg.save();
                m_audio.play(m_cfg.adaptiveAccentGlow ? SoundId::ToggleOn : SoundId::ToggleOff);
                triggerHapticTick(0.07f, 12);
                showToast(m_cfg.adaptiveAccentGlow ? "Adaptive Game Glow: ON" : "Adaptive Game Glow: OFF", 1.6f);
            } else {
                cycleQuickSetting(6, 1);
            }
        } else if (m_quickDrawerCursor == 7) {
            activateMediaBtn(m_quickDrawerSubCol);
        } else if (m_quickDrawerCursor >= 8 && m_quickDrawerCursor <= 11) {
            activateLaunchTile((m_quickDrawerCursor - 8) * 2 + m_quickDrawerSubCol);
        } else if (m_quickDrawerCursor == 12) {
            activatePowerTile(m_quickDrawerSubCol);
        }
        return;
    }

    // Live finger scrubbing on the 3 Quick Drawer sliders (saves config cleanly on touchUp!)
    if (in.isTouching()) {
        const float tx = in.touchX(), ty = in.touchY();
        for (int s = 0; s < 3; ++s) {
            const auto& sr = m_quickDrawerSliderRects[s];
            const nxui::Rect srHit{sr.x - 6.f, sr.y - 8.f, sr.width + 12.f, sr.height + 16.f};
            if (sr.width > 10.f && srHit.contains(tx, ty)) {
                m_quickDrawerCursor = s;
                const float trackX = sr.x + 9.f;
                const float trackW = std::max(24.f, sr.width - 74.f);
                const float nv = std::clamp((tx - trackX) / trackW, 0.f, 1.f);
                if (s == 0) {
                    const float nb = std::clamp(nv, 0.05f, 1.f);
                    if (m_quickBrightThrottle <= 0.f && std::abs(nb - m_sys.status().brightness) > 0.012f) {
                        m_quickBrightThrottle = 0.055f;
                        if (DaemonBridge::isQLaunchBuild()) m_daemon.setBrightness(nb);
                        m_sys.setBrightness(nb);
                    }
                } else if (s == 1) {
                    if (std::abs(nv - m_cfg.bgmVolume) > 0.008f) {
                        m_cfg.bgmVolume = nv;
                        if (nv > 0.01f && !m_cfg.enableBgm) m_cfg.enableBgm = true;
                        applyAudioSettings();
                    }
                } else {
                    if (std::abs(nv - m_cfg.mediaVolume) > 0.008f) {
                        m_cfg.mediaVolume = nv;
                        m_audio.setMediaVolume(m_cfg.mediaVolume);
                        m_videoPlayer.setVolume(m_cfg.mediaVolume);
                    }
                }
                return;
            }
        }
    }

    // Direct touch support (slider commit for any drag duration; outside tap closes; pill/tile taps!)
    if (in.touchUp()) {
        const float tx = in.touchX(), ty = in.touchY();
        for (int s = 0; s < 3; ++s) {
            const auto& sr = m_quickDrawerSliderRects[s];
            const nxui::Rect srHit{sr.x - 6.f, sr.y - 8.f, sr.width + 12.f, sr.height + 16.f};
            if (sr.width > 10.f && srHit.contains(tx, ty)) {
                m_quickDrawerCursor = s;
                const float trackX = sr.x + 9.f;
                const float trackW = std::max(24.f, sr.width - 74.f);
                const float nv = std::clamp((tx - trackX) / trackW, 0.f, 1.f);
                const float cur = (s == 0) ? m_sys.status().brightness
                                : (s == 1 ? m_cfg.bgmVolume : m_cfg.mediaVolume);
                adjustSlider(s, nv, nv >= cur);
                return;
            }
        }
        if (in.touchDuration() >= 0.40f) return;
        if (!m_quickDrawerRect.contains(tx, ty)) {
            closeQuickDrawer(false);
            return;
        }
        for (int i = 0; i < 3; ++i) {
            if (m_quickDrawerRadioRects[i].contains(tx, ty)) {
                m_quickDrawerCursor = 3;
                m_quickDrawerSubCol = i;
                toggleRadio(i);
                return;
            }
        }
        for (int i = 0; i < 3; ++i) {
            if (m_quickDrawerCycleRects[i].contains(tx, ty)) {
                m_quickDrawerCursor = 4 + i;
                const bool goLeft = (tx < m_quickDrawerCycleRects[i].center().x);
                cycleQuickSetting(4 + i, goLeft ? -1 : 1);
                return;
            }
        }
        for (int i = 0; i < 3; ++i) {
            if (m_quickDrawerMediaRects[i].contains(tx, ty)) {
                m_quickDrawerCursor = 7;
                m_quickDrawerSubCol = i;
                activateMediaBtn(i);
                return;
            }
        }
        for (int i = 0; i < 8; ++i) {
            if (m_quickDrawerTileRects[i].contains(tx, ty)) {
                m_quickDrawerCursor = 8 + (i / 2);
                m_quickDrawerSubCol = i % 2;
                activateLaunchTile(i);
                return;
            }
        }
        for (int i = 0; i < 4; ++i) {
            if (m_quickDrawerPowerRects[i].contains(tx, ty)) {
                m_quickDrawerCursor = 12;
                m_quickDrawerSubCol = i;
                activatePowerTile(i);
                return;
            }
        }
    }
}

void ChrysalisApp::renderQuickDrawer(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const float slide = m_quickDrawerSlide;
    if (slide <= 0.01f) return;

    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.44f * slide));

    constexpr float kDrawerW = 434.f;
    const float dx = kScreenW - (kDrawerW + 12.f) * slide;
    const nxui::Rect panel{dx, 12.f, kDrawerW, kScreenH - 24.f};
    m_quickDrawerRect = panel;

    draw::drawShadow(ren, panel, 28.f, 0.36f * slide);
    const nxui::Color panelBg = pal.useLiquidGlass ? pal.cardBg
                              : (pal.isDark ? nxui::Color(0x1B1F28F4u) : nxui::Color(0xF8FAFEF6u));
    draw::drawSurface(ren, panel, 28.f, pal, pal.useLiquidGlass ? 0 : -1, &panelBg);
    ren.drawRoundedRectOutline(panel, pal.accentMint.withAlpha(0.55f), 28.f, 1.5f);

    const float px = panel.x + 16.f;
    const float pw = panel.width - 32.f;

    // ── Header + Live SoC Temperature Pill ───────────────────────────────────
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kTune, {px + 14.f, panel.y + 30.f}, pal.accentMint, 22.f);
    ren.drawText("Quick Controls", {px + 32.f, panel.y + 18.f}, &m_fonts.heading, pal.textPrimary);

    const float tempC = m_sys.socTempC();
    const bool hot = m_sys.isOverheating();
    char tempBuf[32]{};
    if (tempC > 0.5f) std::snprintf(tempBuf, sizeof(tempBuf), "SoC %.0f°C", tempC);
    else if (m_sys.status().socTempC > 0) std::snprintf(tempBuf, sizeof(tempBuf), "SoC %d°C", m_sys.status().socTempC);
    else std::snprintf(tempBuf, sizeof(tempBuf), "%d%%", m_sys.status().batteryPercent);

    const nxui::Color tempCol = hot ? nxui::Color(0xFF5D6CFFu)
                              : ((tempC >= 48.f || m_sys.status().socTempC >= 48) ? pal.badgeTrophy : pal.accentMint);
    const nxui::Vec2 tsz = m_fonts.micro.measure(tempBuf);
    const nxui::Rect tempPill{panel.right() - 16.f - (tsz.x + 22.f), panel.y + 18.f, tsz.x + 22.f, 24.f};
    ren.drawRoundedRect(tempPill, tempCol.withAlpha(hot ? 0.28f : 0.16f), 12.f);
    ren.drawRoundedRectOutline(tempPill, tempCol.withAlpha(hot ? 0.95f : 0.60f), 12.f, hot ? 1.6f : 1.0f);
    ren.drawText(tempBuf, {tempPill.center().x - tsz.x * 0.5f, tempPill.center().y - tsz.y * 0.5f - 0.5f},
                 &m_fonts.micro, tempCol);

    // ── Section 1: Live Sliders (Brightness, HOME BGM, Media/YT Volume) ──────
    float y = panel.y + 52.f;
    const nxui::Rect slidersBox{px, y, pw, 114.f};
    ren.drawRoundedRect(slidersBox, pal.cardSubtle.withAlpha(0.75f), 18.f);
    ren.drawRoundedRectOutline(slidersBox, pal.cardDivider, 18.f, 1.f);

    struct SliderSpec { const char* lbl; uint32_t glyph; float val; bool muted; };
    const SliderSpec sliders[3] = {
        {"Bright",  draw::icon::kBrightness, m_sys.status().brightness, false},
        {"BGM",     draw::icon::kMusic,      m_cfg.enableBgm ? m_cfg.bgmVolume : 0.f, !m_cfg.enableBgm},
        {"Media",   draw::icon::kVolume,     m_cfg.mediaVolume, false},
    };
    for (int i = 0; i < 3; ++i) {
        const nxui::Rect row{slidersBox.x + 8.f, slidersBox.y + 6.f + i * 35.f, slidersBox.width - 16.f, 32.f};
        const bool foc = (m_quickDrawerCursor == i);
        if (foc) {
            ren.drawRoundedRect(row, pal.accentMint.withAlpha(0.14f), 12.f);
            ren.drawRoundedRectOutline(row, pal.accentMint.withAlpha(0.80f), 12.f, 1.4f);
        }
        draw::drawGlyphCentered(ren, m_fonts.icons, sliders[i].glyph,
                                {row.x + 16.f, row.center().y},
                                foc ? pal.accentMint : pal.textSecondary, 17.f);
        ren.drawText(sliders[i].lbl, {row.x + 30.f, row.center().y - 7.5f},
                     &m_fonts.micro, foc ? pal.textPrimary : pal.textSecondary);
        const nxui::Rect sRect{row.x + 76.f, row.y + 4.f, row.width - 82.f, row.height - 8.f};
        m_quickDrawerSliderRects[i] = sRect;
        draw::drawSliderBar(ren, m_fonts.micro, m_theme, sRect, sliders[i].val,
                            sliders[i].muted ? "Mute" : nullptr, foc);
    }

    // ── Section 2: Connectivity Row (Wi-Fi / Airplane / Bluetooth) ───────────
    y = slidersBox.bottom() + 8.f;
    const float radioGap = 8.f;
    const float radioW = (pw - radioGap * 2.f) / 3.f;
    const bool airOn = (!m_sysSet.wifiEnabled && !m_sysSet.btEnabled);
    struct RadioSpec { const char* lbl; uint32_t glyph; bool on; nxui::Color col; };
    const RadioSpec radios[3] = {
        {m_sysSet.wifiEnabled ? "Wi-Fi On" : "Wi-Fi Off", m_sysSet.wifiEnabled ? draw::icon::kWifi : draw::icon::kWifiOff, m_sysSet.wifiEnabled, pal.badgeTime},
        {airOn ? "Airplane" : "Radios On",                draw::icon::kAirplane, airOn, pal.badgeTrophy},
        {m_sysSet.btEnabled ? "BT On" : "BT Off",         draw::icon::kBluetooth, m_sysSet.btEnabled, pal.badgeSessions},
    };
    for (int i = 0; i < 3; ++i) {
        const nxui::Rect r{px + i * (radioW + radioGap), y, radioW, 38.f};
        m_quickDrawerRadioRects[i] = r;
        const bool foc = (m_quickDrawerCursor == 3 && m_quickDrawerSubCol == i);
        const nxui::Color bg = radios[i].on ? radios[i].col.withAlpha(0.22f) : pal.cardSubtle;
        ren.drawRoundedRect(r, bg, 14.f);
        ren.drawRoundedRectOutline(r, foc ? pal.accentMint : (radios[i].on ? radios[i].col.withAlpha(0.7f) : pal.cardDivider),
                                   14.f, foc ? 2.0f : 1.0f);
        draw::drawGlyphCentered(ren, m_fonts.icons, radios[i].glyph,
                                {r.x + 19.f, r.center().y},
                                radios[i].on ? radios[i].col : pal.textMuted, 17.f);
        ren.drawText(draw::ellipsize(radios[i].lbl, m_fonts.micro, r.width - 34.f),
                     {r.x + 32.f, r.center().y - 6.5f}, &m_fonts.micro,
                     radios[i].on ? pal.textPrimary : pal.textSecondary);
    }

    // ── Section 3: Quick Customizers (Layout, SFX Pack, Accent / Glow) ───────
    y += 46.f;
    const nxui::Rect custBox{px, y, pw, 108.f};
    ren.drawRoundedRect(custBox, pal.cardSubtle.withAlpha(0.75f), 18.f);
    ren.drawRoundedRectOutline(custBox, pal.cardDivider, 18.f, 1.f);

    std::string accentVal = Config::accentPresetName(m_cfg.accentPreset);
    if (m_cfg.accentPreset == 5 && !m_cfg.adaptiveAccentGlow) accentVal += " (Off)";
    struct CycleSpec { const char* lbl; std::string val; uint32_t glyph; };
    const CycleSpec cycles[3] = {
        {"Layout",   layoutModeLabel(m_cfg.layoutMode),           draw::icon::kGridView},
        {"SFX Pack", Config::sfxPackName(m_cfg.sfxPack),          draw::icon::kVolume},
        {"Accent",   accentVal,                                   draw::icon::kPalette},
    };
    for (int i = 0; i < 3; ++i) {
        const nxui::Rect row{custBox.x + 8.f, custBox.y + 6.f + i * 33.f, custBox.width - 16.f, 30.f};
        m_quickDrawerCycleRects[i] = row;
        const bool foc = (m_quickDrawerCursor == 4 + i);
        if (foc) {
            ren.drawRoundedRect(row, pal.accentMint.withAlpha(0.16f), 12.f);
            ren.drawRoundedRectOutline(row, pal.accentMint, 12.f, 1.5f);
        }
        draw::drawGlyphCentered(ren, m_fonts.icons, cycles[i].glyph,
                                {row.x + 15.f, row.center().y},
                                foc ? pal.accentMint : pal.textSecondary, 16.f);
        ren.drawText(cycles[i].lbl, {row.x + 29.f, row.center().y - 7.f}, &m_fonts.micro, pal.textSecondary);
        std::string v = "< " + draw::ellipsize(cycles[i].val, m_fonts.micro, row.width - 125.f) + " >";
        const nxui::Vec2 vsz = m_fonts.micro.measure(v);
        ren.drawText(v, {row.right() - vsz.x - 10.f, row.center().y - vsz.y * 0.5f - 0.5f},
                     &m_fonts.micro, foc ? pal.accentMint : pal.textPrimary);
    }

    // ── Section 4: Now Playing Mini-Card with Live Mini FFT Bars ─────────────
    y = custBox.bottom() + 8.f;
    const nxui::Rect npBox{px, y, pw, 78.f};
    ren.drawRoundedRect(npBox, pal.cardSubtle.withAlpha(0.82f), 18.f);
    const bool npFoc = (m_quickDrawerCursor == 7);
    ren.drawRoundedRectOutline(npBox, npFoc ? pal.accentMint.withAlpha(0.8f) : pal.cardDivider, 18.f, npFoc ? 1.5f : 1.0f);

    const bool ytAct = m_ytMusic.isActive();
    const bool spAct = !ytAct && m_spotifySnap.signedIn && m_spotifySnap.now.active;
    std::string npTitle = "No Music Playing";
    bool npPaused = false;
    if (ytAct) {
        const auto yt = m_ytMusic.nowPlayingSummary();
        npTitle = yt.title.empty() ? "YouTube Music" : yt.title;
        npPaused = yt.paused;
    } else if (spAct) {
        npTitle = m_spotifySnap.now.track.empty() ? "Spotify Connect" : m_spotifySnap.now.track;
        npPaused = !m_spotifySnap.now.playing;
    } else if (m_cfg.enableBgm && !m_safeModeRecovery) {
        std::string tr = m_audio.currentTrackName();
        if (!tr.empty()) npTitle = tr;
        else npTitle = "HOME Ambient BGM";
    } else {
        npPaused = true;
    }
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kMusic,
                            {npBox.x + 18.f, npBox.y + 20.f},
                            ytAct ? nxui::Color(0xFF4258FFu)
                                  : (spAct ? nxui::Color(0x1ED760FFu) : pal.accentMint), 17.f);
    ren.drawText(draw::ellipsize(npTitle, m_fonts.small, npBox.width - 116.f),
                 {npBox.x + 32.f, npBox.y + 11.f}, &m_fonts.small, pal.textPrimary);
    if (m_cfg.showFftVisualizer && m_fftActive) {
        const nxui::Rect fftR{npBox.right() - 74.f, npBox.y + 10.f, 62.f, 20.f};
        draw::drawFftVisualizer(ren, m_theme, fftR, m_fftBands, 12, 0.95f, false);
    }

    const float mbGap = 8.f;
    const float mbW = (npBox.width - 20.f - mbGap * 2.f) / 3.f;
    const char* mbLbls[3] = {"Prev", npPaused ? "Play" : "Pause", "Next"};
    for (int i = 0; i < 3; ++i) {
        const nxui::Rect br{npBox.x + 10.f + i * (mbW + mbGap), npBox.bottom() - 34.f, mbW, 26.f};
        m_quickDrawerMediaRects[i] = br;
        const bool bf = (npFoc && m_quickDrawerSubCol == i);
        ren.drawRoundedRect(br, bf ? pal.accentMint : (i == 1 ? pal.accentMint.withAlpha(0.22f) : pal.cardBg), 13.f);
        ren.drawRoundedRectOutline(br, bf ? nxui::Color::white() : pal.cardDivider, 13.f, bf ? 1.5f : 1.f);
        const nxui::Vec2 lsz = m_fonts.micro.measure(mbLbls[i]);
        ren.drawText(mbLbls[i], {br.center().x - lsz.x * 0.5f, br.center().y - lsz.y * 0.5f - 0.5f},
                     &m_fonts.micro, bf ? nxui::Color::white() : pal.textPrimary);
    }

    // ── Section 5: 2×4 Quick Launch Tiles Grid ───────────────────────────────
    y = npBox.bottom() + 10.f;
    const float tileGapX = 8.f;
    const float tileGapY = 7.f;
    const float tileW = (pw - tileGapX) * 0.5f;
    const float tileH = 36.f;
    const bool mtpOn = m_mtp.isActive();
    const int hbUpdCnt = m_hbUpdater.availableUpdateCount();

    struct LaunchSpec { const char* lbl; uint32_t glyph; nxui::Color col; bool active; };
    const LaunchSpec launches[8] = {
        {"QR Companion",   draw::icon::kCast,     pal.badgeTime,     m_companion.isRunning()},
        {"Pick for Me",    draw::icon::kShuffle,  pal.badgeTrophy,   false},
        {"Playtime",       draw::icon::kBarChart, pal.badgeSessions, false},
        {"Sysmodules",     draw::icon::kCode,     nxui::Color(0x9C6BFFFFu), false},
        {hbUpdCnt > 0 ? "HB Updates!" : "HB Updater", draw::icon::kDownload, pal.accentMint, hbUpdCnt > 0},
        {mtpOn ? "USB MTP: ON" : "USB MTP",       draw::icon::kUsb,  mtpOn ? pal.accentMint : pal.badgeTime, mtpOn},
        {"Backups",        draw::icon::kSave,     pal.badgePlatform, false},
        {"All Settings",   draw::icon::kSettings, pal.accentMint,    false},
    };
    for (int i = 0; i < 8; ++i) {
        const int rIdx = i / 2;
        const int cIdx = i % 2;
        const nxui::Rect tr{px + cIdx * (tileW + tileGapX), y + rIdx * (tileH + tileGapY), tileW, tileH};
        m_quickDrawerTileRects[i] = tr;
        const bool foc = (m_quickDrawerCursor == 8 + rIdx && m_quickDrawerSubCol == cIdx);
        const nxui::Color bg = foc ? pal.accentMint.withAlpha(0.22f)
                             : (launches[i].active ? launches[i].col.withAlpha(0.18f) : pal.cardSubtle);
        ren.drawRoundedRect(tr, bg, 13.f);
        ren.drawRoundedRectOutline(tr, foc ? pal.accentMint : (launches[i].active ? launches[i].col.withAlpha(0.75f) : pal.cardDivider),
                                   13.f, foc ? 2.0f : 1.0f);
        draw::drawGlyphCentered(ren, m_fonts.icons, launches[i].glyph,
                                {tr.x + 19.f, tr.center().y},
                                foc ? pal.accentMint : launches[i].col, 17.f);
        ren.drawText(draw::ellipsize(launches[i].lbl, m_fonts.small, tr.width - 38.f),
                     {tr.x + 34.f, tr.center().y - 8.f}, &m_fonts.small, pal.textPrimary);
    }

    // ── Section 6: Bottom 4-Tile Power Bar (Sleep / Reboot / Hekate / Shutdown)
    const float powY = panel.bottom() - 68.f;
    const float powGap = 7.f;
    const float powW = (pw - powGap * 3.f) / 4.f;
    struct PowBtn { const char* lbl; uint32_t glyph; nxui::Color col; };
    const PowBtn pows[4] = {
        {"Sleep",    draw::icon::kBedtime, pal.badgeTime},
        {"Reboot",   draw::icon::kRefresh, pal.accentMint},
        {"Hekate",   draw::icon::kRestart, pal.badgeTrophy},
        {"Shutdown", draw::icon::kPower,   nxui::Color(0xF25C68FFu)},
    };
    for (int i = 0; i < 4; ++i) {
        const nxui::Rect pr{px + i * (powW + powGap), powY, powW, 54.f};
        m_quickDrawerPowerRects[i] = pr;
        const bool foc = (m_quickDrawerCursor == 12 && m_quickDrawerSubCol == i);
        ren.drawRoundedRect(pr, foc ? pows[i].col.withAlpha(0.26f) : pal.cardSubtle, 15.f);
        ren.drawRoundedRectOutline(pr, foc ? pows[i].col : pal.cardDivider, 15.f, foc ? 2.0f : 1.0f);
        draw::drawGlyphCentered(ren, m_fonts.icons, pows[i].glyph,
                                {pr.center().x, pr.y + 20.f}, pows[i].col, 20.f);
        const nxui::Vec2 lsz = m_fonts.micro.measure(pows[i].lbl);
        ren.drawText(pows[i].lbl, {pr.center().x - lsz.x * 0.5f, pr.bottom() - 18.f},
                     &m_fonts.micro, foc ? pal.textPrimary : pal.textSecondary);
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// MINUS-BUTTON INSTANT GAME QUICK-ACTIONS POPOVER (OVERLAYSCREEN::QUICKACTIONS)
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::openQuickActionsForSelected() {
    const LibraryEntry* sel = selectedEntry();
    if (!sel || sel->kind == EntryKind::Folder) return;
    m_quickActKey = sel->key;
    m_quickActCursor = 0;
    if (m_selectedIndex >= 0 && m_selectedIndex < static_cast<int>(m_tileHitRects.size()) &&
        m_tileHitRects[m_selectedIndex].width > 10.f) {
        m_quickActAnchorRect = m_tileHitRects[m_selectedIndex];
    } else {
        m_quickActAnchorRect = {kScreenW * 0.5f - 70.f, 340.f, 140.f, 140.f};
    }
    m_overlay = OverlayScreen::QuickActions;
    m_audio.play(SoundId::OpenModal);
    triggerHapticTick(0.06f, 12);
    app().requestRedraw();
}

void ChrysalisApp::closeQuickActions(bool silent) {
    if (m_overlay == OverlayScreen::QuickActions) {
        m_overlay = OverlayScreen::None;
    }
    if (!silent) m_audio.play(SoundId::Back);
    app().requestRedraw();
}

void ChrysalisApp::handleQuickActionsInput(const NavDirs& nav) {
    auto& in = app().input();
    if (in.isDown(nxui::Button::B) || in.isDown(nxui::Button::Minus)) {
        closeQuickActions(false);
        return;
    }

    const LibraryEntry* ent = m_lib.findByKey(m_quickActKey);
    if (!ent) {
        closeQuickActions(true);
        return;
    }

    constexpr int kCount = 10;
    if (nav.up)   { m_quickActCursor = (m_quickActCursor + kCount - 1) % kCount; m_audio.play(SoundId::Move); return; }
    if (nav.down) { m_quickActCursor = (m_quickActCursor + 1) % kCount;          m_audio.play(SoundId::Move); return; }

    auto cycleStatus = [&](int delta) {
        const int cur = static_cast<int>(m_cfg.getGameStatus(ent->key));
        const int next = (cur + delta + 6) % 6;
        m_cfg.setGameStatus(ent->key, static_cast<uint8_t>(next));
        m_cfg.save();
        m_audio.play(next == 0 ? SoundId::ToggleOff : SoundId::ToggleOn);
        triggerHapticTick(0.06f, 12);
        if (m_categoryFilter == CategoryFilter::Playing || m_categoryFilter == CategoryFilter::Backlog) {
            rebuildVisibleList(true);
        }
        showToast(std::string("Status: ") + Config::gameStatusLabel(static_cast<uint8_t>(next)), 1.6f);
    };

    auto cycleSortDelta = [&](int delta) {
        const int next = (static_cast<int>(m_cfg.sortMode) + delta + 5) % 5;
        m_cfg.sortMode = static_cast<SortMode>(next);
        m_cfg.save();
        rebuildVisibleList(true);
        m_audio.play(SoundId::Tab);
        triggerHapticTick(0.06f, 12);
        static constexpr const char* kSortNames[5] = {
            "Last Played", "A – Z", "Most Played", "Favorites First", "Custom Order"
        };
        showToast(std::string("Sort: ") + kSortNames[next], 1.6f);
    };

    if (nav.left || nav.right) {
        const int delta = nav.right ? 1 : -1;
        if (m_quickActCursor == 2) {
            cycleStatus(delta);
            return;
        }
        if (m_quickActCursor == 9) {
            cycleSortDelta(delta);
            return;
        }
    }

    auto executeRow = [&](int row) {
        const std::string dispTitle = LibraryManager::displayTitle(*ent, m_cfg);
        switch (row) {
            case 0: // Launch / Resume
                closeQuickActions(true);
                triggerHapticTick(0.08f, 14);
                launchSelectedEntry(*ent);
                break;
            case 1: // Favorite toggle
                if (ent->titleId != 0) {
                    m_cfg.toggleFavorite(ent->titleId);
                    const bool fav = m_cfg.isFavorite(ent->titleId);
                    m_audio.play(fav ? SoundId::ToggleOn : SoundId::ToggleOff);
                    triggerHapticTick(0.08f, 14);
                    showToast(fav ? ("Favorited " + dispTitle) : ("Unfavorited " + dispTitle), 1.8f);
                    if (m_categoryFilter == CategoryFilter::Favorites || m_cfg.sortMode == SortMode::FavoritesFirst) {
                        rebuildVisibleList(true);
                    }
                } else {
                    showToast("Favorites apply to Nintendo Switch titles", 1.8f);
                    m_audio.play(SoundId::Back);
                }
                break;
            case 2: // Status inline cycle
                cycleStatus(1);
                break;
            case 3: // 4-Part Artwork Studio
                closeQuickActions(true);
                openArtStudioModal(*ent, 0);
                break;
            case 4: { // Move Icon
                const std::string targetKey = ent->key;
                closeQuickActions(true);
                if (m_categoryFilter != CategoryFilter::All) {
                    m_categoryFilter = CategoryFilter::All;
                    rebuildVisibleList(true, targetKey);
                } else {
                    for (size_t i = 0; i < m_visible.size(); ++i) {
                        if (m_visible[i] && m_visible[i]->key == targetKey) {
                            m_selectedIndex = static_cast<int>(i);
                            updateHomeScrollTargets();
                            break;
                        }
                    }
                }
                if (selectedEntry() && selectedEntry()->key == targetKey) {
                    beginMoveSelectedIcon();
                }
                break;
            }
            case 5: // Change Console / Platform (auto-creates console folder!)
                closeQuickActions(true);
                openConsolePickerForEntry(ent->key, dispTitle);
                break;
            case 6: // Add to Folder
                closeQuickActions(true);
                openFolderPickerForEntry(ent->key, dispTitle);
                break;
            case 7: // Lock / Unlock Game (Vault PIN)
                closeQuickActions(true);
                requestToggleLockForEntry(ent->key, dispTitle);
                break;
            case 8: { // Game Details
                const std::string targetKey = ent->key;
                closeQuickActions(true);
                bool found = false;
                for (size_t i = 0; i < m_visible.size(); ++i) {
                    if (m_visible[i] && m_visible[i]->key == targetKey) {
                        m_selectedIndex = static_cast<int>(i);
                        updateHomeScrollTargets();
                        found = true;
                        break;
                    }
                }
                if (!found && m_categoryFilter != CategoryFilter::All) {
                    m_categoryFilter = CategoryFilter::All;
                    rebuildVisibleList(true, targetKey);
                }
                if (selectedEntry() && selectedEntry()->key == targetKey) {
                    openDetailsForSelected(DetailsTab::Info, false);
                }
                break;
            }
            case 9: // Sort Mode
                cycleSortDelta(1);
                break;
            default: break;
        }
    };

    if (in.isDown(nxui::Button::A)) {
        executeRow(m_quickActCursor);
        return;
    }

    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (!m_quickActCardRect.contains(tx, ty)) {
            closeQuickActions(false);
            return;
        }
        for (int i = 0; i < kCount; ++i) {
            if (m_quickActRowRects[i].contains(tx, ty)) {
                m_quickActCursor = i;
                executeRow(i);
                return;
            }
        }
    }
}

void ChrysalisApp::renderQuickActionsPopover(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const float anim = m_quickActAnim;
    if (anim <= 0.01f) return;

    const LibraryEntry* ent = m_lib.findByKey(m_quickActKey);
    if (!ent) return;

    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.36f * anim));

    constexpr float kCardW = 348.f;
    constexpr float kCardH = 432.f;

    // Position cleanly beside the focused tile (right side if room, else left side, clamped on-screen!)
    float cx = m_quickActAnchorRect.right() + 16.f;
    if (cx + kCardW > kScreenW - 22.f) {
        cx = m_quickActAnchorRect.x - kCardW - 16.f;
    }
    cx = std::clamp(cx, 22.f, kScreenW - kCardW - 22.f);
    float cy = m_quickActAnchorRect.center().y - kCardH * 0.5f;
    cy = std::clamp(cy, 74.f, kScreenH - kCardH - 22.f);

    const float slideOffset = (1.f - anim) * 14.f;
    const nxui::Rect card{cx, cy + slideOffset, kCardW, kCardH};
    m_quickActCardRect = card;

    draw::drawShadow(ren, card, 22.f, 0.36f * anim);
    const nxui::Color bg = pal.useLiquidGlass ? pal.cardBg
                         : (pal.isDark ? nxui::Color(0x1D212CF5u) : nxui::Color(0xFAFDFEF8u));
    draw::drawSurface(ren, card, 22.f, pal, pal.useLiquidGlass ? 0 : -1, &bg);
    ren.drawRoundedRectOutline(card, pal.accentMint.withAlpha(0.75f * anim), 22.f, 1.6f);

    // Compact game header inside popover
    const std::string dispTitle = LibraryManager::displayTitle(*ent, m_cfg);
    const nxui::Rect th{card.x + 14.f, card.y + 12.f, 34.f, 34.f};
    if (ent->iconTex && ent->iconTex->valid()) {
        draw::drawTextureCoverRounded(ren, ent->iconTex.get(), th, 9.f);
    } else {
        ren.drawRoundedRect(th, pal.accentMint.withAlpha(0.3f), 9.f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kGamepad, th.center(), pal.accentMint, 18.f);
    }
    ren.drawText(draw::ellipsize(dispTitle, m_fonts.small, card.width - 68.f),
                 {th.right() + 10.f, card.y + 13.f}, &m_fonts.small, pal.textPrimary);
    ren.drawText("Quick Actions  •  L/R to cycle", {th.right() + 10.f, card.y + 31.f},
                 &m_fonts.micro, pal.textMuted);
    ren.drawRect({card.x + 14.f, card.y + 54.f, card.width - 28.f, 1.f}, pal.cardDivider);

    const bool sus = isEntrySuspended(*ent);
    const bool fav = (ent->titleId != 0 && m_cfg.isFavorite(ent->titleId));
    const bool locked = m_cfg.isLocked(ent->key);
    const uint8_t st = m_cfg.getGameStatus(ent->key);
    static constexpr const char* kSortShort[5] = {
        "Last Played", "A – Z", "Most Played", "Favorites", "Custom"
    };
    const int sortIdx = std::clamp(static_cast<int>(m_cfg.sortMode), 0, 4);

    struct QaRow { const char* lbl; std::string right; uint32_t glyph; nxui::Color col; };
    const QaRow rows[10] = {
        {sus ? "Resume Software" : "Launch Software", "A", draw::icon::kPlay, pal.accentMint},
        {fav ? "Favorited" : "Add to Favorites", fav ? "ON" : "OFF", draw::icon::kFavorite,
         fav ? nxui::Color(0xFF5A7EFFu) : pal.textSecondary},
        {"Status", std::string("< ") + Config::gameStatusLabel(st) + " >", draw::icon::kBookmark, pal.badgeTime},
        {"Artwork Studio", "Hero / Logo / Cover", draw::icon::kHeroView, pal.badgeTrophy},
        {"Move Icon", "Reorder", draw::icon::kMove, pal.textSecondary},
        {"Change Console", draw::ellipsize(ent->platform, m_fonts.micro, 128.f), draw::icon::kRetro, pal.badgePlatform},
        {"Add to Folder", "Organize", draw::icon::kMoveFolder, pal.badgePlatform},
        {locked ? "Unlock Game" : "Lock Game (PIN)", locked ? "Restore" : "Vault", draw::icon::kLock, nxui::Color(0xF5B041FFu)},
        {"Game Details", "Info / Manage", draw::icon::kInfo, pal.badgeSessions},
        {"Sort Mode", std::string("< ") + kSortShort[sortIdx] + " >", draw::icon::kSort, pal.textSecondary},
    };

    float ry = card.y + 62.f;
    constexpr float rowH = 36.f;
    for (int i = 0; i < 10; ++i) {
        const nxui::Rect rr{card.x + 12.f, ry, card.width - 24.f, rowH - 4.f};
        m_quickActRowRects[i] = rr;
        const bool foc = (i == m_quickActCursor);
        if (foc) {
            ren.drawRoundedRect(rr, pal.accentMint.withAlpha(0.18f), 11.f);
            ren.drawRoundedRectOutline(rr, pal.accentMint, 11.f, 1.5f);
        }
        draw::drawGlyphCentered(ren, m_fonts.icons, rows[i].glyph,
                                {rr.x + 18.f, rr.center().y},
                                foc ? pal.accentMint : rows[i].col, 18.f);
        ren.drawText(rows[i].lbl, {rr.x + 36.f, rr.center().y - 8.f}, &m_fonts.small, pal.textPrimary);

        const nxui::Vec2 rsz = m_fonts.micro.measure(rows[i].right);
        ren.drawText(rows[i].right, {rr.right() - rsz.x - 10.f, rr.center().y - rsz.y * 0.5f - 0.5f},
                     &m_fonts.micro, foc ? pal.accentMint : pal.textSecondary);
        ry += rowH;
    }
}

void ChrysalisApp::renderFloatingStatusPills(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const float availW = kScreenW;
    const bool catVisibleOnHome = (m_screen == ActiveScreen::Home && m_cfg.showCategoryPills &&
                                   m_activeFolder.empty() && m_searchQuery.empty() && !m_movingIcon);
    float pillY = catVisibleOnHome ? 104.f : 74.f;

    // 1. Live USB MTP Pill
    const auto snap = m_mtp.snapshot();
    if (snap.active) {
        std::string label;
        nxui::Color badgeCol = snap.usbConnected ? pal.accentMint : pal.badgeTrophy;
        if (snap.op == MtpTransferOp::Receive) {
            std::string fn = snap.currentFile.empty() ? "file" : snap.currentFile;
            if (snap.totalBytes > 0) {
                int pct = static_cast<int>((snap.doneBytes * 100ULL) / snap.totalBytes);
                label = "MTP Receiving " + fn + " (" + std::to_string(std::clamp(pct, 0, 100)) + "%)";
            } else {
                label = "MTP Receiving " + fn;
            }
        } else if (snap.op == MtpTransferOp::Send) {
            label = "MTP Sending " + (snap.currentFile.empty() ? "file" : snap.currentFile);
        } else if (snap.usbConnected) {
            label = "USB MTP Connected";
            if (snap.receivedCount > 0 || snap.sentCount > 0) {
                label += "  •  " + std::to_string(snap.receivedCount) + " in / " + std::to_string(snap.sentCount) + " out";
            }
        } else {
            label = "USB MTP Ready  •  Connect Cable";
        }

        label = draw::ellipsize(label, m_fonts.small, 390.f);
        nxui::Vec2 sz = m_fonts.small.measure(label);
        const float w = sz.x + 56.f;
        const nxui::Rect pill{(availW - w) * 0.5f, pillY, w, 36.f};
        draw::drawShadow(ren, pill, 18.f, 0.22f);
        ren.drawRoundedRect(pill, nxui::Color(0x161B24EBu), 18.f);
        ren.drawRoundedRectOutline(pill, badgeCol, 18.f, 1.8f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kUsb,
                                {pill.x + 22.f, pill.center().y}, badgeCol, 18.f);
        ren.drawText(label, {pill.x + 38.f, pill.center().y - sz.y * 0.5f - 1.f},
                     &m_fonts.small, nxui::Color::white());
        pillY += 44.f;
    }

    // 2. Live Bulk SteamGridDB Fetch Progress Pill
    const auto bulk = m_sgdb.bulkStatus();
    if (bulk.active) {
        std::string label = "SteamGridDB " + std::to_string(bulk.done) + "/" +
                            std::to_string(bulk.total);
        if (bulk.downloaded > 0) {
            label += " (" + std::to_string(bulk.downloaded) + " downloaded)";
        }
        if (!bulk.currentTitle.empty()) {
            label += "  •  " + bulk.currentTitle;
        }
        label = draw::ellipsize(label, m_fonts.small, 420.f);
        nxui::Vec2 sz = m_fonts.small.measure(label);
        const float w = sz.x + 56.f;
        const nxui::Rect pill{(availW - w) * 0.5f, pillY, w, 36.f};
        draw::drawShadow(ren, pill, 18.f, 0.22f);
        ren.drawRoundedRect(pill, nxui::Color(0x161B24EBu), 18.f);
        ren.drawRoundedRectOutline(pill, pal.badgeTime, 18.f, 1.8f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kHeroView,
                                {pill.x + 22.f, pill.center().y}, pal.badgeTime, 18.f);
        ren.drawText(label, {pill.x + 38.f, pill.center().y - sz.y * 0.5f - 1.f},
                     &m_fonts.small, nxui::Color::white());
        pillY += 44.f;
    }

    // 3. Live YouTube Music Mini Now-Playing Pill (on non-HOME screens; HOME uses renderNowPlayingHomePill with FFT!)
    const bool homeNowPlayingHandlesIt = (m_screen == ActiveScreen::Home && m_cfg.showNowPlayingPill);
    if (!m_musicOpen && !homeNowPlayingHandlesIt && m_ytMusic.isActive()) {
        const auto yt = m_ytMusic.nowPlayingSummary();
        std::string label = yt.title.empty() ? "YouTube Music" : yt.title;
        if (!yt.artist.empty()) label += "  •  " + yt.artist;
        if (yt.offline) label += "  •  Offline";
        if (yt.repeatMode == YtRepeatMode::One) label += "  •  Repeat 1";
        else if (yt.repeatMode == YtRepeatMode::All) label += "  •  Repeat All";
        if (yt.shuffle) label += "  •  Shuffle";
        label = draw::ellipsize(label, m_fonts.small, 430.f);
        nxui::Vec2 sz = m_fonts.small.measure(label);
        const float w = sz.x + 62.f;
        const nxui::Rect pill{(availW - w) * 0.5f, pillY, w, 36.f};
        draw::drawShadow(ren, pill, 18.f, 0.22f);
        ren.drawRoundedRect(pill, nxui::Color(0x161B24EBu), 18.f);
        ren.drawRoundedRectOutline(pill, nxui::Color(0xFF4258DDu), 18.f, 1.6f);
        if (!draw::drawUiIconContain(ren, draw::UiIconId::BrandYtMusic,
                                     {pill.x + 13.f, pill.center().y - 9.f, 18.f, 18.f},
                                     nxui::Color(0xFF4258FFu))) {
            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kMusic,
                                    {pill.x + 22.f, pill.center().y}, nxui::Color(0xFF4258FFu), 18.f);
        }
        ren.drawText(label, {pill.x + 38.f, pill.center().y - sz.y * 0.5f - 1.f},
                     &m_fonts.small, nxui::Color::white());
    }
}

void ChrysalisApp::renderToast(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const float alpha = std::clamp(m_toastTimer * 2.5f, 0.f, 1.f);
    nxui::Vec2 sz = m_fonts.body.measure(m_toastMsg);
    const float w = std::min(760.f, sz.x + 44.f);
    const nxui::Rect r{(kScreenW - w) * 0.5f, 122.f, w, 44.f};

    ren.drawRoundedRect(r, nxui::Color(0x161A22E6u).withAlpha(0.90f * alpha), 22.f);
    ren.drawRoundedRectOutline(r, pal.accentMint.withAlpha(0.85f * alpha), 22.f, 1.5f);
    ren.drawText(draw::ellipsize(m_toastMsg, m_fonts.body, w - 36.f),
                 {r.center().x - std::min(sz.x, w - 36.f) * 0.5f, r.center().y - sz.y * 0.5f - 1.f},
                 &m_fonts.body, nxui::Color::white().withAlpha(alpha));
}

} // namespace chrysalis

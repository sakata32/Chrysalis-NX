#pragma once
#include "core/ChrysalisTheme.hpp"
#include "core/Config.hpp"
#include "services/AlbumManager.hpp"
#include "services/AudioService.hpp"
#include "services/BackupService.hpp"
#include "services/CompanionServer.hpp"
#include "services/DaemonBridge.hpp"
#include "services/HbUpdaterService.hpp"
#include "services/LibraryManager.hpp"
#include "services/MtpService.hpp"
#include "services/RetroAchievementsClient.hpp"
#include "services/TrophyNxService.hpp"
#include "services/SocialClient.hpp"
#include "services/SpotifyService.hpp"
#include "services/SteamGridDbClient.hpp"
#include "services/SysmoduleManager.hpp"
#include "services/SystemInfo.hpp"
#include "services/UpdaterService.hpp"
#include "services/VideoPlayer.hpp"
#include "services/YtMusicService.hpp"
#include "social/DiscordService.hpp"
#include "ui/ChrysalisDraw.hpp"
#include <nxui/Activity.hpp>
#include <array>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace chrysalis {

enum class ActiveScreen {
    Home,
    GameDetails,
    Snapshots,
};

enum class DetailsTab : int {
    Info = 0,
    Achievements = 1,
    ActivityLog = 2,
    Manage = 3,
};

// v2.0 Modal / Drawer Overlay Screens (managed cleanly alongside existing modals)
enum class OverlayScreen : int {
    None = 0,
    QuickDrawer,
    QuickActions,
    Companion,
    PickForMe,
    Sysmodules,
    HbUpdater,
    Backups,
    PlaytimeChart,
    DockEditor,
    SetupWizard,
};

// iiSU Quick Category Filter Pills on HOME
enum class CategoryFilter : int {
    All = 0,
    Switch = 1,
    Retro = 2,
    Homebrew = 3,
    Favorites = 4,
    Playing = 5,
    Backlog = 6,
    Count = 7,
};

// "Pick for Me" Weighted Backlog Roulette filter modes
enum class PickForMeFilter : int {
    All = 0,
    Unplayed = 1,
    Under5h = 2,
    Switch = 3,
    Retro = 4,
    Favorites = 5,
    Backlog = 6,
    Count = 7,
};

struct SystemSettingsCache {
    std::string firmware = "Unknown";
    std::string modelName = "Nintendo Switch";
    std::string nickname = "Nintendo Switch";
    std::string serialPrefix = "";
    bool docked = false;
    bool docked1080pCapable = false;
    bool docked1080pActive = false;
    int  heapMiB = 0;

    // Controllers & Sensors
    std::string controllerSummary = "Handheld";
    int joyLeftBatt = -1;
    int joyRightBatt = -1;
    int singleBatt = -1;
    bool joyLeftChg = false;
    bool joyRightChg = false;
    bool singleChg = false;
    bool usbFullKey = false;
    float vibMasterVol = 1.0f;
    bool nfcEnabled = true;
    int touchScreenMode = 1; // 0 = Stylus, 1 = Standard

    // Internet & Bluetooth
    bool wifiEnabled = true;
    bool btEnabled = true;
    std::string ipAddress = "Not Connected";

    // Display & Audio
    bool autoBrightness = false;
    bool burnInReduction = false;
    int tvResolution = 0;     // 0=Auto, 1=1080p, 2=720p, 3=480p
    int rgbRange = 0;         // 0=Auto, 1=Full, 2=Limited
    int tvUnderscan = 0;      // 0..20 (100%..80% screen size)
    bool tvMatchPower = true;
    int audioOutputMode = 1;  // 0=Mono, 1=Stereo, 2=Surround
    bool speakerAutoMute = true;
    bool systemDarkTheme = false; // Horizon OS Basic Black vs Basic White

    // Bluetooth discovery / pairing state (daemon-owned btm:sys)
    bool btAudioDiscovering = false;
    bool btGamepadPairing = false;
    std::string pingTestResult;
    std::string sdBenchResult;

    // Sleep Mode
    int handheldSleepPlan = 2; // 0=1m, 1=3m, 2=5m, 3=10m, 4=30m, 5=Never
    int consoleSleepPlan = 0;  // 0=1h, 1=2h, 2=3h, 3=6h, 4=12h, 5=Never
    bool preventMediaSleep = true;
    bool wakeOnAcChange = true;

    // Data & Storage
    uint64_t sdTotalBytes = 0;
    uint64_t sdFreeBytes = 0;
    uint64_t nandTotalBytes = 0;
    uint64_t nandFreeBytes = 0;
    int primaryAlbumStorage = 1; // 0=NAND, 1=microSD
    uint64_t sgdbCacheBytes = 0;
    bool sgdbCacheScanning = false;
    bool hasExefsNsp = false;

    // v2.0 Storage breakdown & Atmosphère USB 3.0 status
    uint64_t albumBytes = 0;
    uint64_t gamesEstBytes = 0;
    bool usb30Enabled = false;
    bool usb30ActiveHos = false;
};

class ChrysalisApp : public nxui::Activity {
public:
    bool onCreate() override;
    void onDestroy() override;
    void onUpdate(float dt) override;
    void onRender(nxui::Renderer& ren) override;
    nxui::Widget* focusRoot() override { return nullptr; }
    bool wantsActiveFrameRate() const override;

private:
    struct NavDirs {
        bool left = false, right = false, up = false, down = false;
    };
    NavDirs pollNavDirs(float dt);

    // Core screen & legacy modal input handlers
    void handleHomeInput(const NavDirs& nav, float dt);
    void handleDetailsInput(const NavDirs& nav, float dt);
    void handleSnapshotsInput(const NavDirs& nav, float dt);
    void handleSettingsInput(const NavDirs& nav, float dt);
    void handleSocialInput(const NavDirs& nav, float dt);
    void handleMusicInput(const NavDirs& nav, float dt);
    void handleSpotifyInput(const NavDirs& nav, float dt);
    void switchMusicService(int service);
    void handleKeyboardInput(const NavDirs& nav, float dt);
    void handleControllerTesterInput(float dt);
    void handleDetailsManageInput(const NavDirs& nav, const LibraryEntry* sel);
    void handleConfirmInput(const NavDirs& nav, float dt);
    void handleLockScreenInput(float dt);
    void handlePowerMenuInput(const NavDirs& nav);
    void handleAccountPickerInput(const NavDirs& nav);
    void handleArtPickerInput(const NavDirs& nav);
    void handleHeroCropInput(const NavDirs& nav, float dt);
    void handleFolderPickerInput(const NavDirs& nav);
    void handleConsolePickerInput(const NavDirs& nav);
    void handleSnapshotsVideoInput(float dt);

    // v2.0 Overlay & Drawer input handlers
    void handleQuickDrawerInput(const NavDirs& nav, float dt);
    void handleQuickActionsInput(const NavDirs& nav);
    void handleCompanionInput(const NavDirs& nav, float dt);
    void handlePickForMeInput(const NavDirs& nav, float dt);
    void handleSysmodulesInput(const NavDirs& nav, float dt);
    void handleHbUpdaterInput(const NavDirs& nav, float dt);
    void handleBackupsInput(const NavDirs& nav, float dt);
    void handlePlaytimeChartInput(const NavDirs& nav, float dt);
    void handleDockEditorInput(const NavDirs& nav, float dt);
    void handleSetupWizardInput(const NavDirs& nav, float dt);

    // Modal / Overlay openers
    void openSettings(int tab = 0);
    void refreshSystemSettingsCache();
    void startAsyncCacheSizeScan();
    void startAsyncPingTest();
    void startAsyncSdBench();
    void startAsyncClockSync();
    bool hasActiveCriticalSdWrite() const;
    bool prepareSafePowerAction();
    void prepareForSleep();
    void requestSystemSleep();
    void invalidateSettingsRowsCache();
    bool syncExternalConfigAfterMtp(bool restartServices);
    void reloadPlatformBadgeAtlas();
    void openFolderEntry(const LibraryEntry& folder);
    void updateConsoleFolderAudio(float dt);
    void triggerChrysalisUpdateAction(bool forceReinstall = false);
    bool isEntrySuspended(const LibraryEntry& e) const;
    std::string suspendedDisplayName() const;
    void rebootToHekateStandalone();
    void closeSnapshotsVideo();
    void openControllerTester();
    void triggerTestRumble(int side);
    void openConfirmModal(const std::string& title, const std::string& body,
                          const std::string& yesLabel, bool destructive,
                          std::function<void()> onConfirm);
    void openPowerMenu();
    void openAccountPickerForLaunch(const LibraryEntry& entry);
    void openAccountPickerForSwitch();
    void openArtPickerModal(const std::string& key, uint64_t titleId, const std::string& title, bool isLogo);
    void openArtStudioModal(const LibraryEntry& entry, int initialTab = 0);
    void openArtStudioModal(const ArtRequest& req, int initialTab = 0);
    void openHeroCropEditor(const std::string& key, const std::string& title);
    void openFolderPickerForEntry(const std::string& key, const std::string& title);
    void openConsolePickerForEntry(const std::string& key, const std::string& title);
    void applyConsoleOverrideForEntry(const std::string& key, const std::string& slug);

    // v2.0 Overlay openers & shared helpers (ChrysalisApp.cpp + ChrysalisModals.cpp)
    void openQuickDrawer();
    void closeQuickDrawer(bool silent = false);
    void openQuickActionsForSelected();
    void closeQuickActions(bool silent = false);
    void openCompanionModal();
    void openPickForMe();
    void openSysmodulesModal();
    void openHbUpdaterModal();
    void openBackupsModal();
    void openPlaytimeChartModal();
    void openDockEditorModal();
    void openSetupWizard(bool fromSettings = false);
    void closeSetupWizard(bool markCompleted);
    void buildDockRenderSlots(draw::DockRenderSlot out[Config::kDockSlotCount]);
    void renderCustomBottomDock(nxui::Renderer& ren, const ChrysalisPalette& pal, int glassTarget);

    // v2.0 Live Companion, Lock Wallpaper, Tactile Haptics, Audio & Accent helpers (implemented in ChrysalisApp.cpp)
    void pollCompanionEvents();
    void loadLockWallpaper();
    void clearLockWallpaper();
    void pumpLockWallpaperUpload(nxui::GpuDevice& gpu, nxui::Renderer& ren);
    void triggerHapticTick(float amp = 0.08f, int durationMs = 14);
    void applyAudioSettings();
    void updateDynamicAccent(float dt);
    void resetTileSpring(bool snapFocusRing = false);
    void applyGridColumns(int cols);
    void cycleHomeLayout(int delta = 1);
    void setCategoryFilter(CategoryFilter filter, bool playSfx = true);
    void cycleCategoryFilter(int delta = 1);
    void triggerGreetingBanner();
    void beginReturnFromGameCapture();
    void clearReturnCaptureTex();
    void rebuildFolderPeekCache();
    void rebuildNormLibTitles();
    void rebuildChatBubbleLayout(float maxBubbleW);
    void resetDiscordSessionUiState();
    void updateHomeScrollTargets();
    int cachedShotCountForTitle(uint64_t titleId);
    const std::vector<int>& cachedDetailsShotsForTitle(uint64_t titleId);
    const GameActivityStats& cachedDetailsStatsForEntry(const LibraryEntry& ent);
    const GameActivityStats& cachedOverallStats();
    std::vector<const nxui::Texture*> collectFolderPeekIcons(const LibraryEntry& folder);
    static const char* layoutModeLabel(HomeLayoutMode m);
    static const char* categoryFilterLabel(CategoryFilter f);
    static const char* pickForMeFilterLabel(PickForMeFilter f);

    // Unified safe launch helper (fixes C4: never kills Discord/MTP before launch succeeds, supports QLaunch + Multi-User!)
    void launchSelectedEntry(const LibraryEntry& entry, const AccountUid* forcedUid = nullptr);
    void processDaemonNotifications();
    void enterSleepState();
    void wakeFromSleepState();
    void refreshSocialCaches();
    void refreshDetailsRaCache(const LibraryEntry* sel);
    void refreshDetailsTrophyCache(const LibraryEntry* sel);
    void launchTrophyNxApp();
    void syncDockedPresentation(int operationMode = -1);
    void updateAutoDayNightTheme();

    void openSocialDrawer(bool jumpToAlert = false);
    void openSocialDrawerUnlocked(bool jumpToAlert = false);
    void openVaultFolderUnlocked();
    void requestToggleLockForEntry(const std::string& key, const std::string& dispTitle);
    void relockVaultIfOpen();
    enum class DiscordPinMode : int {
        Unlock = 0,
        SetNew,
        ConfirmNew,
        Disable,
        ChangeOld,
        VaultUnlock,
        VaultSetNew,
        VaultConfirmNew,
        VaultDisable,
        VaultChangeOld,
    };
    void openDiscordPinModal(DiscordPinMode mode, bool jumpToAlert = false);
    void handleDiscordPinInput(const NavDirs& nav, float dt);
    void renderDiscordPinModal(nxui::Renderer& ren);
    void openMusicOverlay(int forcedService = -1);
    void openDiscordChat(Snowflake channelId, const std::string& title,
                         const std::string& avatarUrl, const std::string& subtitle);
    void openKeyboard(const std::string& prompt,
                      std::function<void(const std::string&)> onSubmit = nullptr,
                      bool allowEmpty = false);
    const LibraryEntry* findLibraryEntryMatchingActivity(const std::string& activity) const;

    void rebuildVisibleList(bool preserveSelection = true, const std::string& explicitPrevKey = "");
    void activateDockItem(int idx);
    void openDetailsForSelected(DetailsTab tab, bool globalRa = false);
    void openSnapshots(int startIndex = -1, bool fullscreen = false);
    void cycleVisualMode();
    void cycleThemePack(int delta);
    void cycleSortMode();
    bool beginMoveSelectedIcon();
    void moveSelectedIconTo(int targetIdx);
    void syncActiveCustomOrderFromVisible();
    void commitMoveIcon();
    void cancelMoveIcon(bool silent = false);
    void showToast(const std::string& msg, float duration = 2.6f);

    // Rendering per screen & layout
    void renderHeroShelfHome(nxui::Renderer& ren);
    void renderFullGridHome(nxui::Renderer& ren);
    void renderCinemaCoversHome(nxui::Renderer& ren);
    void renderDeckStageHome(nxui::Renderer& ren);
    void renderCategoryPillsBar(nxui::Renderer& ren, float y, int glassTarget);
    void renderNowPlayingHomePill(nxui::Renderer& ren, int glassTarget);
    void renderGreetingPill(nxui::Renderer& ren, int glassTarget);
    void renderReturnCaptureOverlay(nxui::Renderer& ren);
    void renderOledIdleDimOverlay(nxui::Renderer& ren);

    void renderGameDetails(nxui::Renderer& ren);
    void renderDetailsInfoTab(nxui::Renderer& ren, const nxui::Rect& card, const LibraryEntry& ent);
    void renderDetailsAchievementsTab(nxui::Renderer& ren, const nxui::Rect& card, const LibraryEntry& ent);
    void renderDetailsTrophyNxTab(nxui::Renderer& ren, const nxui::Rect& card, const LibraryEntry& ent);
    void renderDetailsActivityTab(nxui::Renderer& ren, const nxui::Rect& card, const LibraryEntry& ent);
    void renderDetailsManageTab(nxui::Renderer& ren, const nxui::Rect& card, const LibraryEntry& ent);
    void renderSnapshots(nxui::Renderer& ren);
    void renderSnapshotsVideoOverlay(nxui::Renderer& ren);
    void renderSocialDrawer(nxui::Renderer& ren);
    void renderDiscordChatPane(nxui::Renderer& ren, float slide);
    void renderMusicOverlay(nxui::Renderer& ren);
    void renderSpotifyOverlay(nxui::Renderer& ren);
    void drawMusicServiceSwitcher(nxui::Renderer& ren, const nxui::Rect& leftCard);
    void renderKeyboardOverlay(nxui::Renderer& ren);
    void renderDiscordAlertBanner(nxui::Renderer& ren);
    void renderSettingsDrawer(nxui::Renderer& ren);
    void renderControllerTester(nxui::Renderer& ren);
    void renderConfirmModal(nxui::Renderer& ren);
    void renderLockScreen(nxui::Renderer& ren);
    void renderPowerMenuModal(nxui::Renderer& ren);
    void renderAccountPickerModal(nxui::Renderer& ren);
    void renderArtPickerModal(nxui::Renderer& ren);
    void renderHeroCropModal(nxui::Renderer& ren);
    void renderFolderPickerModal(nxui::Renderer& ren);
    void renderConsolePickerModal(nxui::Renderer& ren);

    // v2.0 Overlay & Drawer renderers
    void renderQuickDrawer(nxui::Renderer& ren);
    void renderQuickActionsPopover(nxui::Renderer& ren);
    void renderCompanionModal(nxui::Renderer& ren);
    void renderPickForMeModal(nxui::Renderer& ren);
    void renderSysmodulesModal(nxui::Renderer& ren);
    void renderHbUpdaterModal(nxui::Renderer& ren);
    void renderBackupsModal(nxui::Renderer& ren);
    void renderPlaytimeChartModal(nxui::Renderer& ren);
    void renderDockEditorModal(nxui::Renderer& ren);
    void renderSetupWizardModal(nxui::Renderer& ren);

    void renderFloatingStatusPills(nxui::Renderer& ren);
    void renderTopFolderOrSearchPill(nxui::Renderer& ren, int glassTarget);
    void renderMoveBanner(nxui::Renderer& ren, int glassTarget);
    void renderMoveDockHints(nxui::Renderer& ren);
    void renderToast(nxui::Renderer& ren);

    void drawHeroLayer(nxui::Renderer& ren, const nxui::Rect& area, const LibraryEntry* ent, float radius);
    const LibraryEntry* selectedEntry() const;

    // Subsystems (m_dejavuFallbackData MUST stay declared before m_fonts so TTF fallback faces close first!)
    Config                  m_cfg;
    ChrysalisTheme          m_theme;
    std::vector<uint8_t>    m_dejavuFallbackData;
    ChrysalisFonts          m_fonts;
    DaemonBridge            m_daemon;
    SystemInfo              m_sys;
    AudioService            m_audio;
    LibraryManager          m_lib;
    MtpService              m_mtp;
    SteamGridDbClient       m_sgdb;
    RetroAchievementsClient m_ra;
    TrophyNxService         m_trophy;
    SocialClient            m_social;
    DiscordService          m_discord;
    YtMusicService          m_ytMusic;
    SpotifyService          m_spotify;
    AlbumManager            m_album;
    UpdaterService          m_updater;

    // v2.0 Standalone Services
    CompanionServer         m_companion;
    SysmoduleManager        m_sysmodules;
    HbUpdaterService        m_hbUpdater;
    BackupService           m_backup;

    uint64_t                m_lastUpdateRev = 0;
    bool                    m_configLoaded = false;
    bool                    m_updateAvailNotified = false;
    bool                    m_updateRebootPrompted = false;
    bool                    m_pendingOtaRebootPrompt = false;
    std::string             m_pendingOtaVersion;
    VideoPlayer             m_videoPlayer;
    std::unique_ptr<nxui::Texture> m_videoTex[3];
    int                     m_videoTexAt = -1;
    int                     m_videoRingCap = 3;
    std::vector<uint8_t>    m_videoFrameBuf;
    bool                    m_snapshotsVideoOpen = false;
    bool                    m_videoPausedYtMusic = false;
    std::string             m_snapshotsVideoTitle;

    // Async utility workers (split cache-size scan from Ping/SD Bench/Clock Sync/Find Controllers!)
    std::thread             m_utilThread;
    std::atomic<bool>       m_utilBusy{false};
    std::atomic<bool>       m_utilStop{false};
    std::thread             m_cacheScanThread;
    std::atomic<bool>       m_cacheScanBusy{false};
    std::mutex              m_utilMutex;
    std::string             m_pendingUtilToast;
    uint64_t                m_pendingCacheBytes = 0;
    uint64_t                m_pendingAlbumBytes = 0;
    uint64_t                m_pendingGamesBytes = 0;
    uint64_t                m_cacheScanGen = 0;
    uint64_t                m_pendingCacheGen = 0;
    bool                    m_pendingCacheReady = false;
    bool                    m_rescanArtCacheAfterClear = false;
    float                   m_artClearRescanTimer = 0.f;
    std::string             m_pendingPingResult;
    std::string             m_pendingSdBenchResult;

    // Navigation & screen state
    ActiveScreen            m_screen = ActiveScreen::Home;
    OverlayScreen           m_overlay = OverlayScreen::None;
    std::string             m_activeFolder; // "" = Home, else "fav", "switch", "retro", "hb", "tico:<sys>", "custom:<idx>", "hidden"
    std::string             m_searchQuery;  // Instant Search filter ([L3])
    CategoryFilter          m_categoryFilter = CategoryFilter::All;
    bool                    m_categoryBarFocused = false;
    nxui::Rect              m_categoryPillRects[7]{};
    std::vector<LibraryEntry*> m_visible;
    int                     m_selectedIndex = 0;
    bool                    m_dockFocused = false;
    int                     m_dockIndex = 0;
    float                   m_scrollX = 0.f;
    float                   m_targetScrollX = 0.f;
    float                   m_gridScrollY = 0.f;
    float                   m_targetGridScrollY = 0.f;
    float                   m_cinemaScroll = 0.f;
    float                   m_cinemaTarget = 0.f;
    float                   m_deckScrollX = 0.f;
    float                   m_deckTargetScrollX = 0.f;
    bool                    m_safeModeRecovery = false;
    bool                    m_sleeping = false;
    bool                    m_ytPausedForSleep = false;
    bool                    m_lockScreenOpen = false;
    int                     m_lockUnlockTaps = 0;
    float                   m_lockTapTimer = 0.f;
    uint64_t                m_lockLastButtonMask = 0;
    int                     m_lastAutoThemeHour = -1;
    bool                    m_menuReadySent = false;
    bool                    m_audioStartTriggered = false;

    // Custom Lock Screen Wallpaper (loaded asynchronously via loadLockWallpaper())
    std::unique_ptr<nxui::Texture> m_lockWallpaperTex;
    std::string             m_lockWallpaperLoadedPath;
    std::thread             m_lockWallThread;
    std::mutex              m_lockWallMutex;
    std::atomic<uint64_t>   m_lockWallGen{0};
    bool                    m_lockWallReady = false;
    uint64_t                m_lockWallReadyGen = 0;
    img::DecodedImage       m_lockWallDecoded;

    // Quick Power Menu modal (Sleep / Restart / Reboot to Hekate / Power Off)
    bool                    m_powerMenuOpen = false;
    int                     m_powerMenuCursor = 0;
    nxui::Rect              m_powerMenuRects[4]{};

    // Multi-User Account Picker modal (Launch prompt OR quick main-profile switch)
    bool                    m_accPickerOpen = false;
    int                     m_accPickerCursor = 0;
    std::shared_ptr<LibraryEntry> m_accPickerEntry;
    nxui::Rect              m_accPickerRects[8]{};
    nxui::Rect              m_socialSwitchUserRect{};

    // Interactive 4-Part Art Studio Modal (Hero / Logo / Cover / Local + "Wrong Game?" SGDB Search)
    bool                    m_artPickerOpen = false;
    bool                    m_artPickerIsLogo = false;
    int                     m_artPickerTab = 0; // 0=Hero, 1=Logo, 2=Cover, 3=Local
    int                     m_artPickerCursor = 0;
    int                     m_artPickerScroll = 0;
    bool                    m_artGameSearchOpen = false;
    int                     m_artGameSearchCursor = 0;
    std::string             m_artGameSearchQuery;
    std::string             m_artPickerKey;
    uint64_t                m_artPickerTitleId = 0;
    std::string             m_artPickerTitle;
    std::string             m_artKey;
    std::string             m_artTitle;
    ArtRequest              m_artEntry;
    bool                    m_artHasCustomTileIcon = false;
    uint64_t                m_artCachedCandVer = ~0ULL;
    std::vector<SgdbCandidate> m_artCachedCands;
    std::string             m_artCachedCandStatus;
    uint64_t                m_artCachedGameSearchVer = ~0ULL;
    std::vector<SgdbGameCandidate> m_artCachedGameResults;
    std::string             m_artCachedGameStatus;
    std::string             m_artCachedOverrideKey;
    int                     m_artCachedOverrideId = 0;
    std::string             m_artCachedOverrideName;
    std::vector<std::string> m_artLocalFiles;
    int                     m_artLocalCursor = 0;
    nxui::Rect              m_artPickerRects[12]{};
    nxui::Rect              m_artTabRects[5]{};
    nxui::Rect              m_artWrongGameBtnRect{};
    nxui::Rect              m_artGameRowRects[8]{};

    // Hero Crop / Pan / Zoom / Dim live editor
    bool                    m_heroCropOpen = false;
    std::string             m_heroCropKey;
    std::string             m_heroCropTitle;
    HeroCrop                m_heroCropDraft;

    // Custom Folder assignment picker modal
    bool                    m_folderPickerOpen = false;
    int                     m_folderPickerCursor = 0;
    int                     m_folderPickerScroll = 0;
    std::string             m_folderPickerKey;
    std::string             m_folderPickerTitle;
    nxui::Rect              m_folderPickerRects[10]{};

    // Change Console / Platform picker modal (auto-creates branded console folder!)
    bool                    m_consolePickerOpen = false;
    int                     m_consolePickerCursor = 0;
    int                     m_consolePickerScroll = 0;
    std::string             m_consolePickerKey;
    std::string             m_consolePickerTitle;
    nxui::Rect              m_consolePickerCardRect{};
    nxui::Rect              m_consolePickerItemRects[12]{};

    // v2.0 R-Button Quick Control Center Slide-Out Drawer state
    float                   m_quickDrawerSlide = 0.f;
    int                     m_quickDrawerCursor = 0;
    int                     m_quickDrawerSubCol = 0;
    nxui::Rect              m_quickDrawerRect{};
    nxui::Rect              m_quickDrawerSliderRects[3]{}; // 0=Brightness, 1=BGM, 2=Media
    nxui::Rect              m_quickDrawerRadioRects[3]{};  // 0=Wi-Fi, 1=Airplane, 2=Bluetooth
    nxui::Rect              m_quickDrawerCycleRects[3]{};  // 0=Layout, 1=SFX Pack, 2=Accent
    nxui::Rect              m_quickDrawerMediaRects[3]{};  // 0=Prev, 1=Play/Pause, 2=Next
    nxui::Rect              m_quickDrawerTileRects[8]{};   // 2x4 Quick Launch grid
    nxui::Rect              m_quickDrawerPowerRects[4]{};  // Sleep, Reboot, Hekate, Shutdown

    // v2.0 Minus-Button Instant Game Quick-Actions Popover state
    float                   m_quickActAnim = 0.f;
    int                     m_quickActCursor = 0;
    std::string             m_quickActKey;
    nxui::Rect              m_quickActAnchorRect{};
    nxui::Rect              m_quickActCardRect{};
    nxui::Rect              m_quickActRowRects[10]{};

    // v2.0 QR Phone Companion Modal state
    int                     m_companionCursor = 0;
    std::string             m_companionLastEvent;
    float                   m_companionEventFlash = 0.f;
    nxui::Rect              m_companionStopRect{};
    nxui::Rect              m_companionRestartRect{};

    // v2.0 "Pick for Me" Weighted Backlog Roulette Modal state
    PickForMeFilter         m_pickFilter = PickForMeFilter::All;
    bool                    m_pickSpinning = false;
    float                   m_pickWheelPos = 0.f;
    float                   m_pickVelocity = 0.f;
    int                     m_pickWinnerIdx = -1;
    std::string             m_pickWinnerKey;
    std::string             m_pickReason;
    std::vector<std::string> m_pickPoolKeys;
    std::vector<float>      m_pickPoolWeights;
    int                     m_pickLastTickIdx = -1;
    float                   m_pickRevealAnim = 0.f;
    nxui::Rect              m_pickFilterRects[7]{};
    nxui::Rect              m_pickSpinBtnRect{};
    nxui::Rect              m_pickLaunchBtnRect{};

    // v2.0 Sysmodules Manager Modal state
    std::vector<SysmoduleInfo> m_sysmodList;
    int                     m_sysmodCursor = 0;
    int                     m_sysmodScroll = 0;
    nxui::Rect              m_sysmodRowRects[8]{};
    nxui::Rect              m_sysmodRebootBtnRect{};

    // v2.0 HB App Store Updater Modal state
    std::vector<HbPackageInfo> m_hbPkgList;
    uint64_t                m_hbLastRev = ~0ULL;
    int                     m_hbCursor = 0;
    int                     m_hbScroll = 0;
    bool                    m_hbFilterUpdatesOnly = false;
    nxui::Rect              m_hbRowRects[8]{};
    nxui::Rect              m_hbCheckBtnRect{};
    nxui::Rect              m_hbUpdateAllBtnRect{};

    // v2.0 Config Backup / Restore Modal state
    std::vector<BackupEntry> m_backupList;
    int                     m_backupCursor = 0;
    int                     m_backupScroll = 0;
    nxui::Rect              m_backupRowRects[8]{};
    nxui::Rect              m_backupCreateBtnRect{};

    // v2.0 Playtime Insights / Most Played Bar Chart Modal state
    std::vector<PlayStatSummary> m_playtimeTop;
    GameActivityStats       m_playtimeOverall{};
    uint64_t                m_playtimeStatsRev = ~0ULL;
    int                     m_playtimeCursor = 0;
    int                     m_playtimeScroll = 0;
    int                     m_playtimeRange = 0; // 0=All-Time, 1=Last 7 Days
    nxui::Rect              m_playtimeRowRects[10]{};
    nxui::Rect              m_playtimeRangeRects[2]{};

    // Cached PickForMe winner playtime (zero per-frame getGameActivity lock)
    std::string             m_pickCachedWinnerKey;
    uint64_t                m_pickWinnerPlaySec = 0;
    uint64_t                m_pickWinnerStatsRev = ~0ULL;

    // Visible-list revision & art-window dispatch tracker (V1-H21 / V1-H08)
    uint64_t                m_visibleRev = 0;
    int                     m_lastWinCenter = -1;
    uint64_t                m_lastWinVisRev = ~0ULL;
    HomeLayoutMode          m_lastWinLayout = HomeLayoutMode::HeroShelf;
    ActiveScreen            m_lastWinScreen = ActiveScreen::Home;
    int                     m_lastSpotifyWatching = -1;
    float                   m_quickBrightThrottle = 0.f;

    // Cached folder peek pointers (rebuilt on rebuildVisibleList, zero per-frame allItems() scan!)
    std::unordered_map<std::string, std::vector<LibraryEntry*>> m_folderPeekEntries;

    // Cached offscreen blurred hero target key (V1-H33: skips 6-8 full-screen blur passes when static!)
    struct HeroBlurCacheKey {
        int modeTag = -1;
        int shelfRows = 1;
        int visualMode = 0;
        int blurRadiusQ = 0;
        int blurPasses = 0;
        const void* curHeroTex = nullptr;
        const void* prevHeroTex = nullptr;
        const void* wallTex = nullptr;
        const void* iconTex = nullptr;
        std::string selKey;
        std::string prevHeroKey;
        int heroFadeQ = 0;
        int artAlphaQ = 0;
        bool isFolder = false;
        uint32_t folderTopRgba = 0;
        uint32_t folderBotRgba = 0;
        int cropZoomQ = 1000;
        int cropPanXQ = 0;
        int cropPanYQ = 0;
        int cropDimQ = 0;
        int prevCropZoomQ = 1000;
        int prevCropPanXQ = 0;
        int prevCropPanYQ = 0;
        int prevCropDimQ = 0;
        bool adaptiveGlow = false;
        uint32_t accentRgba = 0;
        uint64_t accentVer = 0;
        uint64_t heroReloadGen = 0;
        int patternBucket = 0;
        bool operator==(const HeroBlurCacheKey&) const = default;
    };
    HeroBlurCacheKey makeHeroBlurKey(int modeTag, const LibraryEntry* sel, float blurRadius,
                                     int passes, int shelfRows) const;
    HeroBlurCacheKey        m_heroBlurKey{};
    bool                    m_heroBlurCacheValid = false;
    uint64_t                m_heroReloadGen = 0;

    // Per-selection / Details cached Album & Activity snapshots (zero per-frame locks!)
    uint64_t                m_cachedShotCountTid = 0;
    int                     m_cachedAlbumTotal = -1;
    int                     m_cachedSelShotCnt = 0;
    uint64_t                m_cachedDetailsShotsTid = 0;
    int                     m_cachedDetailsShotsAlbumTotal = -1;
    std::vector<int>        m_cachedDetailsGameShots;
    std::string             m_cachedDetailsStatsKey;
    uint64_t                m_cachedDetailsStatsRev = ~0ULL;
    GameActivityStats       m_cachedDetailsStats{};
    uint64_t                m_cachedOverallStatsRev = ~0ULL;
    GameActivityStats       m_cachedOverallStats{};
    bool                    m_detailsNeedsVisibleRebuild = false;

    // Normalized library title cache for Discord friend game matching (V1-H31)
    struct NormLibTitle {
        std::string norm;
        const LibraryEntry* entry = nullptr;
    };
    std::vector<NormLibTitle> m_normLibTitles;

    // Hero artwork focus key tracker (crossfade + GPU slots owned safely by m_sgdb!)
    std::string             m_lastArtKey;
    uint64_t                m_lastAccentVer = ~0ULL;
    uint64_t                m_lastThumbVer = 0;
    uint64_t                m_lastCandVer = 0;
    uint64_t                m_lastMostPlayedStatsRev = ~0ULL;
    bool                    m_lastHeroPending = false;
    bool                    m_lastThemeWallValid = false;
    bool                    m_autoArtCacheTriggered = false;
    bool                    m_wasLibReady = false;
    bool                    m_wasLibScanning = false;
    bool                    m_initialScanFinished = false;
    size_t                  m_lastAutoCacheTargets = 0;
    bool                    m_neighborsSeeded = false;
    bool                    m_lastPreloadActive = false;
    int                     m_lastPreloadDone = -1;
    int                     m_lastPreloadTotal = -1;
    int                     m_lastClockMinute = -1;
    int                     m_lastBatteryPct = -1;

    // Per-selection cached pill stats & Discord top-bar stats (ZERO 60 FPS hash/vector scans!)
    std::string             m_cachedPillKey;
    float                   m_pillRefreshTimer = 0.f;
    int                     m_cachedRaPoints = 0;
    bool                    m_cachedSelRaMatched = false;
    int                     m_cachedSelRaUnlocked = 0;
    int                     m_cachedSelRaTotal = 0;
    uint64_t                m_cachedSelPlaySec = 0;
    uint32_t                m_cachedSelLaunches = 0;
    uint64_t                m_cachedStatsRev = ~0ULL;
    uint64_t                m_cachedPillRaRev = ~0ULL;
    uint64_t                m_cachedPillTrophyRev = ~0ULL;
    std::string             m_lastTrophyAccountHex;
    int                     m_lastOpMode = -1;
    float                   m_opModePollTimer = 0.f;

    uint64_t                m_cachedDcStoreVer = ~0ULL;
    DiscordService::State   m_cachedDcState = DiscordService::State::SignedOut;
    bool                    m_cachedDcOnline = false;
    int                     m_cachedDcFriends = 0;
    int                     m_cachedDcUnread = 0;
    std::string             m_cachedDcAvatarUrl;
    std::string             m_cachedDcMyStatus;
    SocialSnapshot          m_cachedSocialSnap;
    float                   m_socialSnapTimer = 0.f;
    bool                    m_albumScanStarted = false;

    // 4-Tab Game Details state
    DetailsTab              m_detailsTab = DetailsTab::Info;
    int                     m_infoShotIdx = 0;
    int                     m_achFocusIdx = 0;
    int                     m_achScrollRow = 0;
    bool                    m_detailsGlobalActivity = false;
    bool                    m_detailsGlobalRa = false;
    int                     m_globalRaGameIdx = 0;
    bool                    m_detailsGlobalTrophy = false;
    int                     m_globalTrophyGameIdx = 0;
    float                   m_detailsFade = 0.f;

    // Snapshots gallery state
    int                     m_snapshotsIndex = 0;
    bool                    m_snapshotsFullscreen = false;
    bool                    m_snapshotsReturnToDetails = false;

    // Full-screen 7-Tab Switch System Settings (Dock Settings / Quick Drawer -> All Settings)
    bool                    m_settingsOpen = false;
    int                     m_settingsTab = 0; // 0..6
    bool                    m_settingsFocusContent = true;
    int                     m_settingsCursor = 0;
    int                     m_settingsScroll = 0;
    float                   m_settingsSlide = 0.f;
    std::string             m_settingsSearchQuery;
    std::unordered_map<int, float> m_settingsToggleAnim;
    SystemSettingsCache     m_sysSet;
    nxui::Rect              m_settingsTabRects[7]{};
    nxui::Rect              m_settingsSearchRect{};
    std::vector<nxui::Rect> m_settingsRowRects;
    uint64_t                m_settingsRowsDirtyGen = 1;

    // Built-in Live Controller, Stick & HD Rumble Tester Modal
    bool                    m_ctrlTestOpen = false;
    float                   m_ctrlRumbleTimer = 0.f;
    float                   m_ctrlExitHoldSec = 0.f;
    nxui::Rect              m_ctrlTestExitRect;
    nxui::Rect              m_ctrlTestRumbleLRect;
    nxui::Rect              m_ctrlTestRumbleRRect;

    // Switch-style Manage Software tab state (4th tab on Game Details!)
    int                     m_gameManageCursor = 0;
    int                     m_gameManageScroll = 0;
    SoftwareStorageInfo     m_cachedSoftInfo;
    std::string             m_cachedSoftInfoKey;
    nxui::Rect              m_gameManageRowRects[12]{};

    // Cached Details RA progress (H9: zero per-frame vector deep-copies!)
    std::string             m_cachedDetailsRaKey;
    uint64_t                m_cachedDetailsRaRev = ~0ULL;
    uint64_t                m_cachedGlobalRaRev = ~0ULL;
    bool                    m_cachedDetailsRaMatched = false;
    RaGameProgress          m_cachedDetailsRaProg;
    int                     m_cachedGlobalRaIdx = -1;
    RaGameProgress          m_cachedGlobalRaProg;

    // Cached Details TrophyNX progress for Switch titles (zero per-frame locks!)
    uint64_t                m_cachedDetailsTrophyTid = 0;
    uint64_t                m_cachedDetailsTrophyRev = ~0ULL;
    bool                    m_cachedDetailsTrophyFound = false;
    TrophyGameProgress      m_cachedDetailsTrophyProg{};
    uint64_t                m_cachedGlobalTrophyRev = ~0ULL;
    int                     m_cachedGlobalTrophyIdx = -1;
    int                     m_cachedGlobalTrophyCount = 0;
    TrophyGameProgress      m_cachedGlobalTrophyProg{};
    nxui::Rect              m_trophyLaunchBtnRect{};
    nxui::Rect              m_trophyGlobalBtnRect{};
    int                     m_cachedGlobalRaCount = 0;

    // Cached Discord UI lists + QR matrix (H9: zero 7,200 IPCs/sec or 60 FPS QR encode!)
    uint64_t                m_cachedSocialUiVer = ~0ULL;
    Snowflake               m_cachedSocialGuildId = 0;
    Snowflake               m_cachedChatLinesChan = 0;
    std::vector<DiscordService::Dm>         m_cachedSocialFriends;
    std::vector<const LibraryEntry*>        m_cachedFriendPlayingEnt;
    std::vector<DiscordService::Server>     m_cachedSocialServers;
    std::vector<DiscordService::ChannelRow> m_cachedSocialChannels;
    std::vector<DiscordService::Line>       m_cachedChatLines;
    struct CachedChatBubble {
        std::vector<std::string> wrapped;
        std::string hdrLine;
        float bw = 118.f;
        float bh = 38.f;
        float mediaW = 0.f;
        float mediaH = 0.f;
        bool hasMedia = false;
    };
    std::vector<CachedChatBubble>           m_cachedChatBubbles;
    float                                   m_cachedChatTotalH = 0.f;
    float                                   m_cachedChatMaxBubbleW = 0.f;
    uint64_t                                m_cachedChatFontRev = ~0ULL;
    int                                     m_chatMaxScrollLines = 0;
    std::string                             m_cachedQrUrl;
    int                                     m_cachedQrSize = 0;
    std::vector<uint8_t>                    m_cachedQrModules;
    int                                     m_socialAccCursor = 0;
    nxui::Rect                              m_socialQrAccRects[4]{};
    int                                     m_socialQrAccIndices[4]{-1, -1, -1, -1};
    int                                     m_socialQrAccCount = 0;
    nxui::Rect                              m_socialQrAddBtnRect{};
    nxui::Rect                              m_socialQrTokenBtnRect{};
    nxui::Rect                              m_socialQrReconnectRect{};
    nxui::Rect                              m_socialQrSignOutRect{};
    nxui::Rect                              m_socialQrBackBtnRect{};
    nxui::Rect                              m_socialAuthCtaRect{};
    nxui::Rect                              m_socialAuthTokenRect{};
    std::deque<DiscordService::Alert>       m_alertHistory;

    // Reusable 2-Step Confirmation Modal (Delete Software, Delete Save, Restart, Power Off)
    bool                    m_confirmOpen = false;
    std::string             m_confirmTitle;
    std::string             m_confirmBody;
    std::string             m_confirmBtnLabel;
    bool                    m_confirmDestructive = true;
    bool                    m_confirmFocusYes = false;
    std::function<void()>   m_confirmAction;
    nxui::Rect              m_confirmCancelRect;
    nxui::Rect              m_confirmYesRect;

    bool                    m_socialOpen = false;
    int                     m_socialTab = 0; // 0 = Discord Friends/DMs, 1 = Servers, 2 = RA Friends
    int                     m_socialCursor = 0;
    float                   m_socialSlide = 0.f;
    bool                    m_socialQrModal = false;
    Snowflake               m_selectedGuildId = 0;
    std::string             m_selectedGuildName;

    // Right-side floating Chrysalis Discord Chat Card state
    bool                    m_chatOpen = false;
    int                     m_socialFocus = 0; // 0 = left list, 1 = right chat card
    float                   m_chatSlide = 0.f;
    Snowflake               m_activeChannelId = 0;
    std::string             m_activeChatTitle;
    std::string             m_activeChatAvatar;
    std::string             m_activeChatSubtitle;
    int                     m_chatScrollLines = 0; // 0 = pinned to newest bottom
    bool                    m_quickReplyOpen = false;
    int                     m_quickReplyCursor = 0;

    // Native Chrysalis On-Screen Keyboard (zero Horizon swkbdShow!)
    bool                    m_kbdOpen = false;
    std::string             m_kbdPrompt;
    std::string             m_kbdText;
    std::function<void(const std::string&)> m_kbdOnSubmit;
    int                     m_kbdRow = 1;
    int                     m_kbdCol = 0;
    bool                    m_kbdShift = false;
    bool                    m_kbdSymbols = false;
    bool                    m_kbdAllowEmpty = false;
    std::string             m_kbdCachedInput;
    std::string             m_kbdCachedTail;
    float                   m_kbdCachedTailW = 0.f;
    uint64_t                m_kbdCachedFontRev = ~0ULL;

    // Chrysalis Music Overlay (YouTube Music + Spotify Connect Remote Switcher)
    bool                    m_musicOpen = false;
    int                     m_musicService = 0; // 0 = YouTube Music, 1 = Spotify
    int                     m_musicTab = 0; // 0 = Browse / Search, 1 = Up Next, 2 = Recent, 3 = Playlists, 4 = Account
    int                     m_musicCursor = 0;
    int                     m_musicOpenPlaylist = -1; // -1 = Playlists root, >= 0 = viewing saved playlist
    int                     m_musicSearchFilter = 0;  // 0 = All, 1 = Songs, 2 = Playlists
    float                   m_musicSlide = 0.f;
    bool                    m_musicFeedLoaded = false;
    bool                    m_musicAccountAutoSynced = false;
    bool                    m_musicSpeedDialFocused = false;
    int                     m_musicSpeedDialCursor = 0;
    bool                    m_musicVolDragging = false;
    std::string             m_musicCurDlId;
    bool                    m_musicCurDlState = false;
    uint64_t                m_musicCurDlRev = ~0ULL;
    YtMusicSnapshot         m_musicSnapCache;
    uint64_t                m_musicSnapRev = 0;
    nxui::Rect              m_musicServicePillRects[2]{};

    // Spotify Connect Remote UI state
    int                     m_spotifyTab = 0; // 0 = Playlists, 1 = Recent, 2 = Search, 3 = Devices, 4 = Account
    int                     m_spotifyCursor = 0;
    SpotifySnapshot         m_spotifySnap;
    uint64_t                m_spotifySnapRev = 0;
    nxui::Texture           m_spotifyCoverTex;
    std::string             m_cachedSpQrUrl;
    int                     m_cachedSpQrSize = 0;
    std::vector<uint8_t>    m_cachedSpQrModules;
    nxui::Rect              m_spotifyTabRects[5]{};
    nxui::Rect              m_spotifyRowRects[8]{};
    nxui::Rect              m_spotifyActionRects[4]{};
    float                   m_spotifyVolSendTimer = 0.f;
    int                     m_spotifyVolPending = -1;
    float                   m_spotifyStickVolAccum = 0.f;

    // Cached YouTube OAuth QR matrix (encoded once per URL)
    std::string             m_cachedYtQrUrl;
    int                     m_cachedYtQrSize = 0;
    std::vector<uint8_t>    m_cachedYtQrModules;
    nxui::Rect              m_musicAccountCancelRect;
    nxui::Rect              m_musicAccountRowRects[5]{};
    nxui::Rect              m_musicSpeedDialRects[5]{};

    // Save-to-Playlist Picker modal inside YouTube Music
    bool                    m_playlistPickerOpen = false;
    int                     m_playlistPickerCursor = 0;
    switube::YtTrack        m_playlistPickerTrack;
    std::vector<uint8_t>    m_playlistPickerHasTrack;
    uint64_t                m_playlistPickerCacheRev = ~0ULL;

    nxui::Rect              m_musicSearchFilterRect;
    nxui::Rect              m_musicTabRects[5]{};
    nxui::Rect              m_musicBannerBtnRect;
    nxui::Rect              m_musicBannerRightBtnRect;
    nxui::Rect              m_musicProgBarRect;
    nxui::Rect              m_musicVolBarRect;
    nxui::Rect              m_musicTransportRects[3]{};
    nxui::Rect              m_musicRepBtnRect;
    nxui::Rect              m_musicShuffleBtnRect;
    nxui::Rect              m_musicSaveNowRect;
    nxui::Rect              m_musicDlBtnRect;
    nxui::Rect              m_musicStopBtnRect;

    // Live incoming Discord DM / Mention alert banner on HOME
    DiscordService::Alert   m_discordAlert;
    float                   m_discordAlertTimer = 0.f;
    nxui::Rect              m_discordAlertRect;

    // Optional 4-Digit PIN Lock Modal (shared cleanly by Discord Lock & Locked Games Vault)
    bool                    m_discordPinOpen = false;
    DiscordPinMode          m_discordPinMode = DiscordPinMode::Unlock;
    bool                    m_discordPinJumpAlert = false;
    std::string             m_discordPinDigits;
    std::string             m_discordPinFirstEntry;
    std::string             m_discordPinError;
    std::string             m_pinPendingLockKey;   // Auto-locks this game right after setting first Vault PIN
    std::string             m_pinPendingLockTitle;
    int                     m_discordPinCursor = 0; // 0..11 (3x4 keypad)
    float                   m_discordPinShake = 0.f;
    nxui::Rect              m_discordPinKeyRects[12]{};
    nxui::Rect              m_discordPinCardRect{};

    // Toast notification & Cozy Boot/Wake Greeting pill
    std::string             m_toastMsg;
    float                   m_toastTimer = 0.f;
    std::string             m_greetingText;
    float                   m_greetingTimer = 0.f;
    bool                    m_bootChimePending = true;

    // Animation clock, spring-physics tile pop, gliding focus ring & D-pad repeat state
    float                   m_time = 0.f;
    float                   m_lastDt = 0.016f;
    int                     m_heldDir = 0;
    float                   m_repeatTimer = 0.f;
    bool                    m_repeatStarted = false;
    int                     m_springLastIdx = -1;
    float                   m_tileSpringVal = 1.f;
    float                   m_tileSpringVel = 0.f;
    float                   m_tileGleamTimer = 0.f;
    float                   m_folderTransAnim = 1.f;
    bool                    m_folderTransEntering = true;
    std::string             m_lastTrackedFolder;
    nxui::Rect              m_focusRingRect{};
    nxui::Rect              m_focusRingTarget{};
    bool                    m_focusRingValid = false;
    bool                    m_focusRingTargetValid = false;

    // Live FFT spectrum cache & HOME Now Playing pill
    float                   m_fftBands[AudioService::kSpectrumBands]{};
    bool                    m_fftActive = false;
    nxui::Rect              m_nowPlayingPillRect{};

    // Full Grid zoom pill, Jump Back In chip, Hero Shots quick-badge, A-Z Alpha Scrubber
    nxui::Rect              m_gridZoomOutRect{};
    nxui::Rect              m_gridZoomInRect{};
    nxui::Rect              m_jumpBackInRect{};
    nxui::Rect              m_heroShotsPillRect{};
    float                   m_rStickZoomCooldown = 0.f;

    // Seamless Return-from-Game Capture (transient 320ms texture, freed immediately -> 0 persistent VRAM)
    std::unique_ptr<nxui::Texture> m_returnCapTex;
    float                   m_returnCapTimer = 0.f;
    float                   m_returnCapDuration = 0.32f;
    bool                    m_returnCapPendingOnUnlock = false;

    // Gentle OLED Idle Dimming (90s idle on HOME -> 0.52 dark scrim; wakes on any input; never during video)
    float                   m_idleSeconds = 0.f;
    float                   m_oledDimAlpha = 0.f;

    // Tactile HD Rumble micro-tick auto-stop timer
    float                   m_hapticTimer = 0.f;

    // Interactive Icon Move / Reorder Mode (Home + Folders, Controller + Touch)
    bool                     m_movingIcon = false;
    bool                     m_moveWaitARelease = false;
    bool                     m_moveTouchDragging = false;
    bool                     m_moveTouchDragged = false;
    float                    m_moveTouchCooldown = 0.f;
    std::string              m_moveKey;
    std::string              m_moveFolderId;
    SortMode                 m_moveBackupSortMode = SortMode::LastPlayed;
    std::vector<std::string> m_moveBackupOrder;
    bool                     m_moveBackupHadFolderOrder = false;
    bool                     m_holdAActive = false;
    float                    m_holdATimer = 0.f;
    std::string              m_holdAKey;
    int                      m_touchHoldTileIdx = -1;
    float                    m_touchHoldTimer = 0.f;
    nxui::Rect               m_moveDoneRect;
    nxui::Rect               m_moveCancelRect;

    // Cached rects for touch hit-testing
    std::vector<nxui::Rect> m_tileHitRects;
    draw::DockLayout        m_dockLayout;
    draw::DockIconSet       m_dockIcons;
    nxui::Texture           m_badgeAtlases[3]; // 0=Emblem, 1=Full-Color HD, 2=Minimal White HD (loaded lazily on demand)
    nxui::Texture           m_uiIconAtlas;
    std::string             m_consoleHoverKey;
    std::string             m_consoleHoverSlug;
    float                   m_consoleHoverTimer = 0.f;
    bool                    m_consoleHoverFired = false;
    bool                    m_consoleHoverPrimed = false;
    std::string             m_consoleBgmActiveSlug;

    // Interactive Bottom Dock Button Editor modal state
    struct DockHbCandidate {
        std::string key;
        std::string title;
        std::string nroPath;
    };
    int                          m_dockEditSlot = 0;
    int                          m_dockEditTab = 0; // 0 = Built-In Actions, 1 = Homebrew Apps (.nro)
    int                          m_dockEditCursor = 0;
    int                          m_dockEditScroll = 0;
    std::vector<DockHbCandidate> m_dockEditHomebrews;
    nxui::Rect                   m_dockEditSlotRects[Config::kDockSlotCount]{};
    nxui::Rect                   m_dockEditTabRects[2]{};
    nxui::Rect                   m_dockEditSwapLRect{};
    nxui::Rect                   m_dockEditSwapRRect{};
    nxui::Rect                   m_dockEditResetRect{};
    nxui::Rect                   m_dockEditRowRects[6]{};

    // First-Time Setup Wizard state (ChrysalisSetup.cpp)
    int                          m_setupStep = 0; // 0=User, 1=Discord, 2=Layout+Theme, 3=Library+Extras, 4=Ready
    int                          m_setupCursor = 0;
    bool                         m_setupFromSettings = false;
    bool                         m_setupQrStarted = false;
    bool                         m_setupDiscordAutoAdvanced = false;
    float                        m_setupStepAnim = 0.f;
    nxui::Rect                   m_setupCardRects[8]{};
    nxui::Rect                   m_setupSubRects[6]{};
    nxui::Rect                   m_setupNextBtnRect{};
    nxui::Rect                   m_setupBackBtnRect{};
    nxui::Rect                   m_setupSkipBtnRect{};

    nxui::Rect              m_heroMoveBtnRect;
    nxui::Rect              m_heroInfoBtnRect;
    nxui::Rect              m_heroLayoutBtnRect;
    nxui::Rect              m_deckPlayBtnRect{};
    nxui::Rect              m_detailsTabRects[5];
    nxui::Rect              m_infoShotRects[4];
};

} // namespace chrysalis

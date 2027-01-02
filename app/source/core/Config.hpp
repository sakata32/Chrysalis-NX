#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace chrysalis {

enum class VisualMode : int {
    Light = 0,
    Dark = 1,
    FrostedGlass = 2,
};

enum class HomeLayoutMode : int {
    HeroShelf    = 0, // Default: Chrysalis Hero + Logo + Pills top, Glass Shelf + Dock bottom
    FullGrid     = 1, // Chrysalis full-screen Squircle Grid + Dock
    CinemaCovers = 2, // Portrait 600x900 Cover Showcase + Hero Backdrop
    DeckStage    = 3, // SteamOS / PS5-style Stage + Bottom-Left Accent Glow + Left Rail
};

enum class GameStatus : uint8_t {
    None    = 0,
    Playing = 1,
    Backlog = 2,
    Beaten  = 3,
    Perfect = 4, // 100%
    Dropped = 5,
};

enum class SortMode : int {
    LastPlayed = 0,
    Alphabetical = 1,
    MostPlayed = 2,
    FavoritesFirst = 3,
    Custom = 4,
};

enum class BrowserChoice : int {
    Auto = 0,
    ChromiumNX = 1,
    BrowseNX = 2,
    NetSurf = 3,
    Brewser = 4,
    BuiltinApplet = 5,
};

enum class DockAction : uint8_t {
    Home = 0,
    LayoutCycle = 1,
    Snapshots = 2,
    Eshop = 3,
    Browser = 4,
    Music = 5,
    VisualMode = 6,
    Settings = 7,
    HomebrewApp = 8,
    PowerMenu = 9,
    PickForMe = 10,
    ActivityLog = 11,
    QuickDrawer = 12,
    Count = 13,
};

struct DockSlotConfig {
    DockAction  action = DockAction::Home;
    std::string nroPath; // Target .nro path when action == DockAction::HomebrewApp
    std::string label;   // Optional display title (defaults to homebrew app name)
};

struct CustomFolder {
    std::string name;
    std::vector<std::string> keys;
};

struct HeroCrop {
    float panX = 0.0f;  // -0.4 .. +0.4
    float panY = 0.0f;  // -0.4 .. +0.4
    float zoom = 1.0f;  // 1.0 .. 1.8
    float dim  = 0.0f;  // 0.0 .. 0.6 extra overlay dim/softness
};

struct Config {
    VisualMode visualMode = VisualMode::Light;
    HomeLayoutMode layoutMode = HomeLayoutMode::HeroShelf;
    SortMode sortMode = SortMode::LastPlayed;
    BrowserChoice preferredBrowser = BrowserChoice::Auto;
    int shelfRows = 1;            // 1 or 2 rows in HeroShelf mode
    bool use24HourClock = false;  // false = 12:00 PM (Chrysalis default)
    bool showHomebrewFolder = true;
    bool showPortsRetroOnHome = false; // Toggle whether Ports, Retro forwarders, & Tico ROMs appear on Home/Hero shelf
    bool autoFetchSgdb = false;   // Off by default: use local SwitchU/Tico/Chrysalis caches + bulk Fetch All in [R] menu!
    bool autoCheckUpdates = true; // Check GitHub Releases automatically in the background on startup
    bool autoDayNightTheme = false; // Automatically switch Light (07:00-19:00) / Dark (19:00-07:00)
    bool lockScreenEnabled = true;  // Show Chrysalis wake Lock Screen on resume from sleep
    bool showSocTempPill = false;   // Optional SoC temp & GPU MHz pill in top bar
    bool heroHighQuality = true;    // 1280px vs 960px Hero decode cap
    bool giftWrapNewInstalls = true; // 3DS-style gift wrap for newly installed titles
    bool enableSfx = true;
    bool consoleFolderSounds = true; // Main-console folder hover/enter chimes & optional per-folder BGM
    bool enableBgm = true;
    float sfxVolume = 0.78f;
    float bgmVolume = 0.45f;

    // v2.0 visual, artwork, audio & QoL settings
    bool adaptiveAccentGlow = true;   // Dynamic game-art accent color tinting
    bool showNowPlayingPill = true;   // Animated HOME Now Playing + mini FFT bars
    bool showFftVisualizer = true;    // Music drawer FFT spectrum bars
    bool zeroKeyArtFallback = true;   // Steam Store CDN + nlib.cc/tinfoil.media + Libretro zero-key fallback
    bool oledIdleDim = true;          // Gentle OLED idle dim overlay
    bool docked1080p = true;          // Native 1920x1080 docked rendering (auto-switches live; 0% handheld hit)
    float mediaVolume = 0.85f;        // Separate YouTube Music / Video volume from HOME bgmVolume
    std::string customLockWallpaper;  // Optional custom lock screen image path
    int returnAnimStyle = 0;          // 0=Smooth Shrink, 1=Crossfade, 2=Off

    // v2.0 iiSU / Chrysalis / OG Nintendo audio, aesthetic & QoL settings
    int sfxPack = 1;                  // 0=Chrysalis Glass, 1=Plaza Warm, 2=Pocket Crisp, 3=Wii Minimal, 4=Classic RomFS, 5=Custom / SD Sounds
    int ambientBgmMode = 1;           // 0=Off, 1=Auto Fallback, 2=Always Cozy Ambient
    int accentPreset = 5;             // 0=Chrysalis Mint, 1=Wii U Sky, 2=iiSU Violet, 3=Famicom Coral, 4=Sakura Peach, 5=Adaptive Game Art
    int gridColumns = 5;              // Full Grid tile density (4..7 columns)
    int folderPlacement = 0;          // 0=Start, 1=End, 2=Hidden (root HOME view)
    bool showCategoryPills = true;    // iiSU quick category filter pill bar on HOME
    bool tactileHaptics = true;       // Subtle Joy-Con HD Rumble micro-clicks on UI actions
    bool zlZrPageSkip = true;         // ZL/ZR fast page-skip on HOME shelf & grid
    bool folderPeekIcons = true;      // Legacy mirror of (folderCoverStyle == 0)
    int  folderCoverStyle = 0;        // 0=Game Icons (2x2), 1=Compact Icon, 2=Full-Color Logo, 3=Minimal White
    bool showPlatformBadges = true;   // iiSU corner system/platform badges on game tiles
    int  platformBadgeStyle = 0;      // 0=Compact Emblems, 1=Full-Color Logos, 2=Minimal White, 3=Classic Text
    int  dockIconStyle = 0;           // 0=Sculpted Glossy (New 3DS/Wii U pods), 1=Classic Minimal (Old)
    bool showGreetingBanner = true;   // Cozy boot/wake time-of-day greeting pill
    bool setupCompleted = false;      // False on fresh installs & pre-2.3.0 upgrades (triggers Setup Wizard once)
    int  musicService = 0;            // 0=YouTube Music, 1=Spotify Connect Remote

    static constexpr int kDockSlotCount = 8;
    static std::array<DockSlotConfig, kDockSlotCount> defaultDockSlots();
    static const char* dockActionName(DockAction a);
    static const char* dockActionDescription(DockAction a);
    std::array<DockSlotConfig, kDockSlotCount> dockSlots = defaultDockSlots();

    std::string activeThemePack;  // folder name under sdmc:/switch/ChrysalisNX/themes/
    std::string sgdbApiKey;
    std::string raUsername;
    std::string raApiKey;
    std::string defaultUserUidHex; // Optional locked AccountUid (32-char hex); empty = ask when >1 user

    // Discord integration settings (all optional / opt-in; user-token RPC is off by default)
    bool discordRpcEnabled = false;
    bool discordPinEnabled = false;   // Optional 4-digit PIN lock protecting Discord drawer & alerts
    std::string discordPinHash;       // Salted 64-bit hex hash of the 4-digit Discord PIN
    std::string lockedFolderPinHash;  // Salted 64-bit hex hash of the 4-digit Locked Games Vault PIN
    std::string discordCompanionUrl;  // e.g. "http://192.168.1.50:51966" (PC Companion for official Discord RPC + Social)
    std::string discordWebhookUrl;    // Optional Discord channel webhook for 1-tap "Now Playing" share
    std::string discordBotToken;      // Optional official Discord Bot token (for private server feed)
    std::string discordChannelId;     // Optional channel ID for official Discord Bot feed

    std::vector<uint64_t> favoriteTitleIds;
    std::vector<std::string> hiddenKeys;
    std::vector<std::string> lockedKeys; // PIN-protected games inside the Locked Games Vault folder
    std::unordered_map<std::string, std::string> customNames;
    std::unordered_map<std::string, std::string> consoleOverrides; // entry.key -> canonical console slug
    std::vector<CustomFolder> customFolders;
    std::vector<std::string> customOrder;                                         // Manual icon order on Home (folders + games)
    std::unordered_map<std::string, std::vector<std::string>> customFolderOrders; // Manual icon order inside built-in folders
    std::unordered_map<std::string, HeroCrop> heroCrops;
    std::vector<std::string> seenGiftKeys;
    std::unordered_map<std::string, uint8_t> gameStatus;                          // 0=None, 1=Playing, 2=Backlog, 3=Beaten, 4=100%, 5=Dropped
    std::unordered_map<std::string, uint64_t> recentLaunches;                     // Monotonic launch timestamps for Last Played interleaving (capped at 128)

    // O(1) lookup mirrors (rebuilt on load/mutators so render loops never do O(N^2) scans!)
    std::unordered_set<uint64_t> favoriteSet;
    std::unordered_set<std::string> hiddenSet;
    std::unordered_set<std::string> lockedSet;
    std::unordered_set<std::string> seenGiftSet;

    static constexpr const char* kBaseDir       = "sdmc:/switch/ChrysalisNX";
    static constexpr const char* kConfigPath    = "sdmc:/switch/ChrysalisNX/config.json";
    static constexpr const char* kOverridePath  = "sdmc:/switch/ChrysalisNX/config.override.json";
    static constexpr const char* kThemesDir     = "sdmc:/switch/ChrysalisNX/themes";
    static constexpr const char* kMusicDir      = "sdmc:/switch/ChrysalisNX/music";
    static constexpr const char* kSoundsDir     = "sdmc:/switch/ChrysalisNX/sounds";
    static constexpr const char* kSgdbCacheDir  = "sdmc:/switch/ChrysalisNX/cache/sgdb";
    static constexpr const char* kRaCacheDir    = "sdmc:/switch/ChrysalisNX/cache/ra";
    static constexpr const char* kWallpapersDir = "sdmc:/switch/ChrysalisNX/wallpapers";
    static constexpr const char* kCustomArtDir  = "sdmc:/switch/ChrysalisNX/custom_art";
    static constexpr const char* kBackupsDir    = "sdmc:/switch/ChrysalisNX/backups";

    mutable uint64_t m_diskSize = 0;
    mutable uint64_t m_diskHash = 0;

    std::string getConsoleOverride(const std::string& key) const;
    void setConsoleOverride(const std::string& key, const std::string& slug);

    // Discord & Locked Games Vault 4-digit PIN Lock helpers (never stores raw PIN in config.json)
    static std::string hashDiscordPin(const std::string& pin);
    static std::string hashVaultPin(const std::string& pin);
    bool hasDiscordPinLock() const { return discordPinEnabled && !discordPinHash.empty(); }
    bool verifyDiscordPin(const std::string& pin) const {
        return !discordPinHash.empty() && hashDiscordPin(pin) == discordPinHash;
    }
    bool hasVaultPin() const { return !lockedFolderPinHash.empty(); }
    bool verifyVaultPin(const std::string& pin) const {
        return !lockedFolderPinHash.empty() && hashVaultPin(pin) == lockedFolderPinHash;
    }

    void load();
    // Lightweight pre-GPU check before swapchain creation (defaults to true)
    static bool peekDocked1080p();
    void save() const;         // Non-blocking async disk commit (zero UI-thread SD freezes!)
    void saveSync() const;     // Blocking disk commit (used on sleep/shutdown/reboot)
    static void flushPendingSaves();
    static void shutdownWriter();
    bool reloadIfChangedOnDisk();
    void rebuildLookupSets();
    bool isFavorite(uint64_t tid) const;
    void toggleFavorite(uint64_t tid);
    bool isHidden(const std::string& key) const;
    void toggleHidden(const std::string& key);
    bool isLocked(const std::string& key) const;
    bool isPubliclyExcluded(const std::string& key) const { return isHidden(key) || isLocked(key); }
    void setLocked(const std::string& key, bool locked);
    void clearAllLocked();
    bool isGiftSeen(const std::string& key) const;
    void markGiftSeen(const std::string& key);
    uint8_t getGameStatus(const std::string& key) const;
    void setGameStatus(const std::string& key, uint8_t status);
    uint64_t lastLaunchOrder(const std::string& key) const;
    void recordRecentLaunch(const std::string& key, uint64_t nowUtc = 0);
    static const char* gameStatusLabel(uint8_t status);
    static const char* sfxPackName(int pack);
    static const char* accentPresetName(int preset);
    static const char* folderPlacementName(int mode);
    static const char* folderCoverStyleName(int style);
    static const char* platformBadgeStyleName(int style);
    static const char* dockIconStyleName(int style);
};

} // namespace chrysalis

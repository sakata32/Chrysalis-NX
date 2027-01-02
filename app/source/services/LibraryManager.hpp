#pragma once
#include "core/Config.hpp"
#include "core/ImageUtil.hpp"
#include <nxui/core/GpuDevice.hpp>
#include <nxui/core/Renderer.hpp>
#include <nxui/core/Texture.hpp>
#include <nxui/core/Types.hpp>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace chrysalis {

enum class EntryKind {
    SwitchTitle,
    HomebrewNro,
    TicoRom,
    Folder,
};

struct ArtTarget {
    std::string key;
    uint64_t titleId = 0;
    std::string title;
    std::string customHeroPath;
    std::string customLogoPath;
    std::string englishTitle;
    std::string platform;      // "Switch", "Homebrew", "Nintendo DS", etc.
    std::string ticoSystem;    // Lowercase slug e.g. "ps2", "psp", "3ds", "nds", "gba", "gc", "wii", "n64", "snes", "psx"
    bool isHomebrew = false;
    std::string customCoverPath;
};

struct LibraryEntry {
    EntryKind kind = EntryKind::SwitchTitle;

    std::string key;           // Unique key (hex TID, nro:path, tico:sys:stem, or fld:id)
    std::string title;
    std::string englishTitle;  // Canonical US/UK English NACP title (for SGDB/Steam lookup on non-English locales)
    std::string publisher;
    std::string version;
    std::string platform;      // "Switch", "Nintendo DS", "Nintendo 3DS", "Homebrew", etc.
    uint64_t titleId = 0;
    std::string nroPath;       // Homebrew .nro OR Tico module .nro
    std::string romPath;       // For TicoRom
    std::string ticoSystem;    // Lowercase slug e.g. "nds", "3ds", "gba", "psp"
    std::string origPlatform;  // Auto-detected platform before any user console override
    std::string origTicoSystem;// Auto-detected ticoSystem before any user console override
    bool hasConsoleOverride = false;
    bool hasForwarder = false; // True when a .nro is already represented by a Switch forwarder

    // Pre-existing local artwork paths (SwitchU steamgriddb cache / Tico assets / custom art)
    std::string customIconPath;
    std::string customHeroPath;
    std::string customLogoPath;
    std::string customCoverPath;

    // Folder visual properties
    std::string folderId;      // "fav", "switch", "retro", "hb", or "tico:<sys>"
    nxui::Color folderColorTop{0x28E09EFFu};
    nxui::Color folderColorBot{0x18B57EFFu};
    uint32_t folderGlyphCp = 0xE2C7;
    int folderItemCount = 0;

    // GameCard & Horizon view flags (Tier A real-time hot-swap)
    bool isGameCard = false;
    bool gameCardInserted = false;
    bool needsUpdate = false;
    bool isDownloading = false;
    uint32_t viewFlags = 0;
    uint64_t lastUpdated = 0;

    // Raw icon bytes (moved into IconJob on first request; freed after decode)
    std::vector<uint8_t> rawIcon;
    std::unique_ptr<nxui::Texture> iconTex;
    uint64_t iconLastUsed = 0;
    uint64_t iconGen = 0;
    uint64_t iconNextRetryTick = 0;
    uint8_t iconRetryCount = 0;
    bool iconRequested = false;
    bool iconFailed = false;
    bool metadataEnriched = false;
};

struct SoftwareStorageInfo {
    uint64_t sizeBytes = 0;
    std::string location = "Unknown"; // "microSD Card", "System Memory", "Game Card", etc.
    bool isGameCard = false;
    bool isOnSd = false;
    bool isOnNand = false;
    bool hasSaveData = false;
    uint64_t saveSizeBytes = 0;
    bool valid = false;
};

struct SoftwareMoveStatus {
    bool active = false;
    bool finished = false;
    bool success = false;
    uint64_t titleId = 0;
    std::string message;
};

struct ConsoleOption {
    const char* slug;      // Canonical slug ("switch", "homebrew", "nds", "3ds", "gba", "gc", "ps2", ...)
    const char* name;      // Display name ("Nintendo Switch", "Nintendo DS", ...)
    const char* badgeTag;  // Platform badge tag for PlatformBadgeAtlas lookup
    uint32_t colorTop;
    uint32_t colorBot;
    bool isRetro;
};

class LibraryManager {
public:
    ~LibraryManager() { shutdown(); }

    void startScan(const Config& cfg);
    void requestStop();
    void shutdown();

    bool update(nxui::GpuDevice& gpu, nxui::Renderer& ren, int maxIconUploads = 4);

    bool scanning() const { return m_scanning.load(); }
    bool ready() const { return m_ready.load(); }

    // folderId == "" means Home top-level; otherwise "fav", "switch", "retro", "hb", "tico:<sys>", or "custom:<idx>"
    std::vector<LibraryEntry*> buildView(const std::string& folderId, const Config& cfg,
                                         const std::string& searchFilter = "",
                                         const std::unordered_map<uint64_t, uint64_t>* playSecByTid = nullptr,
                                         const std::unordered_map<std::string, uint64_t>* ticoPlaySecByKey = nullptr);
    static void applyLastPlayedOrder(std::vector<LibraryEntry*>& games, const Config& cfg);
    std::string folderTitleForId(const std::string& folderId, const Config* cfg = nullptr) const;
    bool hasFolderId(const std::string& folderId) const;
    bool isRetroEntry(const LibraryEntry& e) const;
    void applyConsoleOverrides(const Config& cfg);
    static const std::vector<ConsoleOption>& allConsoleOptions();
    static const ConsoleOption* findConsoleOption(const std::string& slug);
    static std::string displayTitle(const LibraryEntry& e, const Config& cfg);
    static const std::string& lookupTitle(const LibraryEntry& e) {
        return !e.englishTitle.empty() ? e.englishTitle : e.title;
    }

    // Update GameCard / install view flags in real time (from Daemon AppViewFlagsUpdate)
    void updateViewFlags(uint64_t titleId, uint32_t flags);
    // Lazily populate publisher & display_version from control_cache when opening Details
    void enrichEntryMetadata(const std::string& key);

    const LibraryEntry* findByKey(const std::string& key) const {
        auto it = m_byKey.find(key);
        return (it != m_byKey.end()) ? it->second : nullptr;
    }
    LibraryEntry* findMutableByKey(const std::string& key) {
        auto it = m_byKey.find(key);
        return (it != m_byKey.end()) ? it->second : nullptr;
    }
    const LibraryEntry* findByTitleId(uint64_t tid) const;
    const std::vector<std::unique_ptr<LibraryEntry>>& allItems() const { return m_items; }
    std::vector<ArtTarget> allArtTargets() const;

    int totalSwitchCount() const { return m_switchCount; }
    int totalHomebrewCount() const { return m_homebrewCount; }
    int totalTicoCount() const { return m_ticoCount; }

    void requestIcon(LibraryEntry& entry);
    void reloadIconForKey(const std::string& key);
    bool clearCustomIconForKey(const std::string& key, uint64_t titleId);
    bool hasCustomIconForKey(const std::string& key, uint64_t titleId) const;

    std::string launchEntry(const LibraryEntry& entry, bool& outShouldExit);

    // Switch-style software management (Game Info / Data Management)
    static SoftwareStorageInfo querySoftwareInfo(const LibraryEntry& entry);
    void requestSoftwareInfoAsync(const LibraryEntry& entry);
    bool pollSoftwareInfo(const std::string& key, SoftwareStorageInfo& out) const;
    void invalidateSoftwareInfo(const std::string& key);
    std::string deleteSoftware(const LibraryEntry& entry);
    static std::string deleteSaveData(uint64_t titleId, const AccountUid* specificUid = nullptr);
    void startMoveSoftware(uint64_t titleId, bool toSdCard);
    SoftwareMoveStatus moveStatus() const;
    void clearMoveFinished();
    static std::string formatBytes(uint64_t bytes);

private:
    struct IconJob {
        std::string key;
        uint64_t titleId = 0;
        std::string filePath;
        std::string nroPath;
        std::vector<uint8_t> rawBytes;
        uint64_t gen = 0;
        bool purgeRawCache = false;
    };
    struct IconClearJob {
        std::string key;
        uint64_t titleId = 0;
    };
    struct IconReady {
        std::string key;
        uint64_t gen = 0;
        bool ok = false;
        bool retryable = false;
        img::DecodedImage img;
    };
    struct SoftInfoJob {
        std::string key;
        EntryKind kind = EntryKind::SwitchTitle;
        uint64_t titleId = 0;
        std::string nroPath;
        std::string romPath;
        bool isGameCard = false;
        uint64_t keyGen = 0;
        uint64_t clearGen = 0;
    };

    void scanWorker(bool includeHomebrew, bool deferStage2);
    void iconWorkerLoop();
    void softInfoWorkerLoop();
    void rebuildFolders();
    void rebuildCustomFolders(const Config& cfg);
    void rebuildIndices();
    void requestIconInternal(LibraryEntry& entry, bool purgeRawCache);

    static bool parseNroEntry(const std::string& path, LibraryEntry& out, bool readIcon = false);
    static bool readNroIconBytes(const std::string& path, std::vector<uint8_t>& outBytes);
    static void scanTicoRoms(std::vector<std::unique_ptr<LibraryEntry>>& out,
                             const std::atomic<bool>& stop);
    static bool isRetroOrPort(const LibraryEntry& e);
    static std::string findTicoModuleForSystem(const std::string& sys);

    std::vector<std::unique_ptr<LibraryEntry>> m_folders;
    std::vector<std::unique_ptr<LibraryEntry>> m_customFolders;
    std::vector<std::unique_ptr<LibraryEntry>> m_items;
    std::unordered_map<std::string, std::string> m_consoleOverrides;
    std::unordered_map<std::string, LibraryEntry*> m_byKey;
    std::unordered_map<uint64_t, LibraryEntry*> m_byTitleId;

    std::vector<std::unique_ptr<LibraryEntry>> m_pendingSwitchItems;
    std::vector<std::unique_ptr<LibraryEntry>> m_pendingExtraItems;
    std::atomic<bool> m_scanning{false};
    std::atomic<bool> m_stage1Ready{false};
    std::atomic<bool> m_stage2Ready{false};
    std::atomic<bool> m_ready{false};
    std::atomic<bool> m_stop{false};
    bool m_rescanPending = false;
    bool m_rescanIncludeHomebrew = false;

    int m_switchCount = 0;
    int m_homebrewCount = 0;
    int m_ticoCount = 0;

    std::thread m_scanThread;
    std::thread m_iconThread;
    std::thread m_moveThread;
    std::thread m_softInfoThread;
    mutable std::mutex m_moveMutex;
    SoftwareMoveStatus m_moveStatus;
    mutable std::mutex m_softInfoMutex;
    std::condition_variable m_softInfoCv;
    std::deque<SoftInfoJob> m_softInfoJobs;
    std::unordered_map<std::string, SoftwareStorageInfo> m_softInfoCache;
    std::unordered_set<std::string> m_softInfoInFlight;
    uint64_t m_softInfoClearGen = 0;
    std::unordered_map<std::string, uint64_t> m_softInfoKeyGen;
    mutable std::mutex m_mutex;
    std::condition_variable m_scanCv;
    std::condition_variable m_iconCv;
    static constexpr size_t kMaxIconJobs = 48;
    static constexpr size_t kMaxIconReady = 16;
    std::deque<IconClearJob> m_iconClearJobs;
    std::unordered_set<std::string> m_pendingCustomIconClears;
    std::deque<IconJob> m_iconJobs;
    std::deque<IconReady> m_iconReady;
    uint64_t m_iconLruCounter = 0;
};

} // namespace chrysalis

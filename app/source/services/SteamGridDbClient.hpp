#pragma once
#include "core/ImageUtil.hpp"
#include "services/LibraryManager.hpp"
#include <nxui/core/GpuDevice.hpp>
#include <nxui/core/Renderer.hpp>
#include <nxui/core/Texture.hpp>
#include <nxui/core/Types.hpp>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace chrysalis {

enum class ArtAssetType : int {
    Hero  = 0, // 1920x620 / 16:9 widescreen hero backdrop
    Logo  = 1, // Transparent PNG clear logo
    Cover = 2, // 600x900 portrait boxart / grid cover (CinemaCovers)
    Icon  = 3, // 512x512 / 1024x1024 square replacement cover (HOME tile icon)
};

struct PreloadProgress {
    int loaded = 0;
    int total = 0;
    bool active = false;
};

struct BulkFetchStatus {
    bool active = false;
    int done = 0;
    int total = 0;
    int downloaded = 0;
    std::string currentTitle;
};

struct ArtRequest {
    std::string key;
    uint64_t titleId = 0;
    std::string title;
    std::string customHeroPath;
    std::string customLogoPath;
    std::string englishTitle;
    std::string platform;
    std::string ticoSystem;
    bool isHomebrew = false;
    std::string customCoverPath;

    static ArtRequest fromEntry(const LibraryEntry& e) {
        return ArtRequest{
            e.key, e.titleId, e.title,
            e.customHeroPath, e.customLogoPath,
            e.englishTitle, e.platform, e.ticoSystem,
            e.hasConsoleOverride ? (e.platform == "Homebrew") : (e.kind == EntryKind::HomebrewNro),
            e.customCoverPath
        };
    }

    static ArtRequest fromTarget(const ArtTarget& t) {
        return ArtRequest{
            t.key, t.titleId, t.title,
            t.customHeroPath, t.customLogoPath,
            t.englishTitle, t.platform, t.ticoSystem,
            t.isHomebrew,
            t.customCoverPath
        };
    }
};

struct SgdbCandidate {
    std::string url;
    std::string thumbUrl;
    std::string style;
    int width = 0;
    int height = 0;
    int score = 0;
    std::string author;
    int id = 0;
};

struct SgdbGameCandidate {
    int id = 0;
    std::string name;
    int year = 0;
    bool verified = false;
};

class SteamGridDbClient {
public:
    ~SteamGridDbClient() { shutdown(); }

    void initialize(const std::string& apiKey, bool autoFetch);
    void setOptions(const std::string& apiKey, bool autoFetch);
    void setHighQuality(bool hq) { m_highQuality.store(hq); }
    void setCoverPreloadEnabled(bool enabled);
    bool coverPreloadEnabled() const { return m_coverPreloadEnabled.load(std::memory_order_relaxed); }
    void setZeroKeyFallback(bool enabled);
    bool zeroKeyFallback() const { return m_zeroKeyFallback.load(); }
    bool hasAuthError() const { return m_authError.load(); }
    static std::string autoImportApiKey();
    void requestStop();
    void shutdown();

    // Artwork pipeline:
    // - Reusable GPU slots for Hero + Logo + Portrait Cover + extracted vibrant accent color
    // - Dynamically-scaled CPU decoded RAM cache with paced idle neighbor prefetch
    // - Rapid-scroll debounce + cancellable SD reads + lazy stat path cache + Zero-Key fallback
    void setFocused(const ArtRequest& req);
    void clearFocus();
    void setPreloadNeighbors(std::vector<ArtRequest> neighbors);
    void setPreloadPaused(bool paused);
    PreloadProgress preloadProgress() const;

    void update(float dt, nxui::GpuDevice& gpu, nxui::Renderer& ren);

    const nxui::Texture* currentHero() const;
    const nxui::Texture* prevHero() const;
    const std::string& prevHeroKey() const { return m_prevHeroKey; }
    const nxui::Texture* currentLogo() const;
    const nxui::Texture* currentLogoFor(const std::string& key) const;
    const nxui::Texture* currentCover() const;
    nxui::Texture* getCoverTexture(const std::string& key);
    bool hasCover(const std::string& key) const;
    void requestCover(const ArtRequest& req);

    // Dynamic game-art accent color (extracted via seedOf() on decode worker; alpha==0 until ready)
    nxui::Color focusedAccentColor() const;
    bool hasFocusedAccentColor() const { return m_hasFocusedAccent && m_focusedAccent.a > 0.01f; }
    nxui::Color getAccentColor(const std::string& key) const;
    uint64_t accentVersion() const { return m_accentVersion; }

    // True during the brief window while focused Hero+Logo art is still being fetched/uploaded,
    // so Hero view never flashes fallback text titles before a Logo appears.
    bool isFocusedArtPending() const {
        return !m_focusedKey.empty() && !m_focusedApplied && m_pendingElapsedSec < 0.25f;
    }
    float heroFade() const { return m_heroFade; }
    float artworkOpacity() const { return m_artworkOpacity; }

    void forceRefresh(const std::string& key, uint64_t titleId, const std::string& gameTitle);
    void forceRefresh(const ArtRequest& req);
    void clearLocalCacheForKey(const std::string& key);
    void clearLocalCacheSlot(const std::string& key, ArtAssetType type);
    void clearAllLocalCache();

    void startAutoLibraryCache(std::vector<ArtTarget> targets);
    void setArtPickerActive(bool active);

    void startFetchAll(std::vector<ArtTarget> targets);
    void cancelFetchAll();
    BulkFetchStatus bulkStatus() const;

    // Interactive "Wrong Game? Search SteamGridDB" override (persisted per key)
    void startGameSearch(const std::string& query);
    bool isSearchingGames() const { return m_gameSearchLoading.load(); }
    std::vector<SgdbGameCandidate> gameSearchResults() const;
    std::string gameSearchStatus() const;
    void setGameOverride(const std::string& key, int sgdbGameId, const std::string& gameName);
    void clearGameOverride(const std::string& key);
    void reloadGameOverrides();
    int getGameOverrideId(const std::string& key) const;
    std::string getGameOverrideName(const std::string& key) const;

    // Interactive SGDB Artwork Picker (v2.0: Heroes, Logos, Portrait Covers + explicit gameId)
    void fetchCandidates(const ArtRequest& req, ArtAssetType type, int explicitGameId = 0);
    void fetchCandidates(const ArtRequest& req, bool isLogo) {
        fetchCandidates(req, isLogo ? ArtAssetType::Logo : ArtAssetType::Hero, 0);
    }
    void applyCandidateAsync(const ArtRequest& req, const std::string& imageUrl, ArtAssetType type);
    void setWantedCandidateThumbs(const std::vector<std::pair<std::string, std::string>>& wanted);
    const nxui::Texture* getCandidateThumbTexture(const std::string& thumbUrl,
                                                  const std::string& fallbackUrl = "");
    std::string candidateThumbError(const std::string& thumbUrl) const;
    uint64_t candidateVersion() const { return m_candVersion.load(std::memory_order_relaxed); }
    uint64_t thumbVersion() const { return m_thumbVersion.load(std::memory_order_relaxed); }
    bool hasPendingThumbs() const;
    void clearCandidateThumbs();
    // Drain keys whose replacement Tile Cover (ArtAssetType::Icon) just finished saving to SD
    std::vector<std::string> takeAppliedIconKeys();

    // Backward-compatible v1.x Picker signatures (delegating to v2.0 pipeline)
    void startCandidateSearch(const std::string& gameTitle, bool isLogo);
    bool candidateSearchLoading() const { return m_candLoading.load(); }
    std::vector<SgdbCandidate> candidateResults() const;
    std::string candidateStatus() const;
    void applyCandidateAsync(const std::string& key, uint64_t titleId, const std::string& title,
                             const std::string& imageUrl, bool isLogo);
    bool isApplyingCandidate() const { return m_candApplying.load(); }

    bool isBusy() const { return m_busy.load(); }

    // Release idle CPU RAM hero/logo cache before console sleep so wake-time
    // Discord READY & graphics resumes always have plenty of contiguous heap.
    void trimForSleep();

    static void logDiag(const char* fmt, ...);

private:
    struct DecodeJob {
        ArtRequest req;
        uint64_t generation = 0;
        bool isFocused = false;
        bool forceNetwork = false;
        bool coverOnly = false;
        std::shared_ptr<std::atomic<bool>> cancel;
    };

    struct DecodedEntry {
        std::string key;
        uint64_t generation = 0;
        bool isFocused = false;
        img::DecodedImage hero;
        img::DecodedImage logo;
        img::DecodedImage cover;
        nxui::Color accentColor{0.f, 0.f, 0.f, 0.f};
        bool hasAccent = false;
        long decodeMs = 0;
        bool partial = false;
        size_t approxBytes() const {
            return hero.rgba.size() + logo.rgba.size() + cover.rgba.size();
        }
    };

    struct ArtworkSet {
        std::string key;
        nxui::Texture hero;
        nxui::Texture logo;
        nxui::Texture cover;
        bool hasHero = false;
        bool hasLogo = false;
        bool hasCover = false;
        nxui::Color accentColor{0.f, 0.f, 0.f, 0.f};
        bool hasAccent = false;
        uint64_t lastUsed = 0;
    };

    struct ResolvedPaths {
        std::string heroPath;
        std::string logoPath;
        std::string coverPath;
        std::string heroSuCache;
        std::string logoSuCache;
        bool probed = false;
        bool sidecarsProbed = false;
    };

    struct SaveJob {
        std::string cachePath;
        uint64_t sourceSize = 0;
        img::DecodedImage img;
    };

    struct GameOverride {
        int sgdbGameId = 0;
        std::string gameName;
    };

    struct NegCacheEntry {
        int64_t heroTs = 0;
        int64_t logoTs = 0;
        int64_t coverTs = 0;
    };

    struct HttpResult {
        long status = 0;
        int retryAfterSec = 0;
        int curlRc = 0;
        std::string body;
        bool ok() const { return status >= 200 && status < 300; }
    };

    struct BgDiskJob {
        ArtRequest req;
        bool wantHero = false;
        bool wantLogo = false;
    };

    struct CandJob {
        bool isApply = false;
        uint64_t gen = 0;
        ArtRequest req;
        ArtAssetType type = ArtAssetType::Hero;
        int explicitGameId = 0;
        std::string imageUrl;
        std::shared_ptr<std::atomic<bool>> cancel;
    };

    struct GameSearchJob {
        uint64_t gen = 0;
        std::string query;
        std::shared_ptr<std::atomic<bool>> cancel;
    };

    struct CoverGpuSlot {
        nxui::Texture tex;
        uint64_t lastUsed = 0;
        bool valid = false;
    };

    struct CoverReady {
        std::string key;
        img::DecodedImage img;
        nxui::Color accentColor{0.f, 0.f, 0.f, 0.f};
        bool hasAccent = false;
    };

    struct ThumbGpuSlot {
        nxui::Texture tex;
        uint64_t lastUsed = 0;
        bool failed = false;
        int64_t failedAtSec = 0;
        std::string errorText;
    };

    struct ThumbReady {
        uint64_t gen = 0;
        std::string url;
        img::DecodedImage img;
        bool failed = false;
        std::string errorText;
    };

    void workerLoop();
    void saveWorkerLoop();
    void bulkWorkerLoop(int workerIndex);
    void candWorkerLoop();
    void gameSearchWorkerLoop();

    void enqueueDiskSave(std::string cachePath, uint64_t sourceSize, const img::DecodedImage& im);
    void enqueueDiskSaveWithBackpressure(std::string cachePath, uint64_t sourceSize,
                                         img::DecodedImage&& im, const std::atomic<bool>* cancel);
    void purgeSaveJobsForKey(const std::string& key, std::optional<ArtAssetType> slot = std::nullopt);
    void requestDiagFlush(bool urgent = false) const;
    void enqueueBgDiskCache(const ArtRequest& req, bool wantHero, bool wantLogo);
    void performSafeCacheClearOnSaveThread();
    size_t effectiveRamNeighborCap() const;
    bool ensureHeapHeadroom(size_t minFreeBytes);

    bool isHostBackedOff(const std::string& host) const;
    void recordHostError(const std::string& host) const;
    void clearHostError(const std::string& host) const;
    void clearAllHostBackoffs() const;

    void loadOverrides();
    void scheduleOverridesSave();
    void writeOverridesSnapshot(const std::unordered_map<std::string, GameOverride>& snap) const;
    void loadNegativeCache();
    void saveNegativeCacheLocked() const;
    bool isNegCached(const std::string& key, ArtAssetType type) const;
    void markNegCached(const std::string& key, ArtAssetType type);
    void clearNegCacheForSlot(const std::string& key, ArtAssetType type);
    void clearNegCacheForKey(const std::string& key);
    void clearAllNegCache();

    void backupToKept(const std::string& key, ArtAssetType type) const;
    bool restoreFromKept(const std::string& key, ArtAssetType type) const;

    ResolvedPaths resolveLocalPathsImpl(const ArtRequest& req, bool findSidecars) const;
    ResolvedPaths resolveLocalPathsCached(const ArtRequest& req, bool findSidecars);
    ResolvedPaths resolveLocalPaths(const ArtRequest& req);
    bool hasLocalBoth(const ArtTarget& t) const;
    bool hasLocalAll(const ArtTarget& t) const;
    bool tryLoadLocal(const DecodeJob& job, img::DecodedImage& outHero,
                      img::DecodedImage& outLogo, img::DecodedImage& outCover,
                      bool loadCover);
    img::DecodedImage loadSingleLocalCover(const ArtRequest& req, const std::atomic<bool>* cancel);
    img::DecodedImage bakeAssetFromBytes(const std::vector<uint8_t>& bytes, ArtAssetType type,
                                         bool rejectRemovedNotice,
                                         bool* outClearEdges = nullptr) const;
    img::DecodedImage bakeAssetFromFile(const std::string& path, ArtAssetType type,
                                        const std::atomic<bool>* cancel) const;

    HttpResult httpGetEx(const std::string& url, bool withAuth,
                         const std::string& apiKey,
                         const std::atomic<bool>* cancel = nullptr,
                         bool isSgdbApi = false,
                         bool bypassBackoff = false,
                         void* overrideCurl = nullptr) const;
    bool downloadBytes(const std::string& url, std::vector<uint8_t>& outBytes,
                       long& outStatus,
                       const std::atomic<bool>* cancel = nullptr,
                       size_t maxBytes = 10u * 1024u * 1024u,
                       bool bypassBackoff = false,
                       int* outCurlRc = nullptr) const;
    std::string httpGet(const std::string& url, bool withAuth,
                        const std::string& apiKey,
                        const std::atomic<bool>* cancel = nullptr) const;
    bool downloadToFile(const std::string& url, const std::string& outPath,
                        const std::atomic<bool>* cancel = nullptr) const;

    std::vector<int> resolveSgdbGameIds(const ArtRequest& req, const std::string& apiKey,
                                        const std::atomic<bool>* cancel, bool& outNetworkError,
                                        bool bypassBackoff = false,
                                        long* outLastHttp = nullptr,
                                        int* outLastCurlRc = nullptr,
                                        void* overrideCurl = nullptr);
    std::vector<SgdbCandidate> querySgdbCandidatesForGame(int gameId, ArtAssetType type,
                                                          const std::string& apiKey, bool forPicker,
                                                          const std::atomic<bool>* cancel,
                                                          bool& outNetworkError,
                                                          bool bypassBackoff = false,
                                                          long* outLastHttp = nullptr,
                                                          int* outLastCurlRc = nullptr,
                                                          void* overrideCurl = nullptr) const;
    int resolveSteamAppId(const ArtRequest& req, const std::atomic<bool>* cancel,
                          bool bypassBackoff = false, bool* outNetErr = nullptr,
                          void* overrideCurl = nullptr);
    bool fetchSlotFromSgdb(const ArtRequest& req, const std::vector<int>& gameIds,
                           ArtAssetType type, const std::string& apiKey,
                           img::DecodedImage& outImg, bool decodeImage,
                           const std::atomic<bool>* cancel, bool& outHardMiss,
                           bool bypassBackoff = false);
    bool fetchSlotZeroKey(const ArtRequest& req, ArtAssetType type,
                          img::DecodedImage& outImg, bool decodeImage,
                          const std::atomic<bool>* cancel,
                          bool bypassBackoff = false,
                          bool* outNetErr = nullptr);
    bool fetchFromApi(const ArtRequest& req, bool forceNetwork,
                      bool wantHero, bool wantLogo, bool wantCover,
                      img::DecodedImage& outHero, img::DecodedImage& outLogo,
                      img::DecodedImage& outCover, bool decodeImages,
                      const std::atomic<bool>* cancel = nullptr,
                      bool* outHadNetErr = nullptr,
                      bool allowSgdbWithoutAutoFetch = false);

    int  findGpuSet(const std::string& key) const;
    int  pickEvictionSlot(bool preferOccupied = false) const;
    void evictExtraVram(nxui::GpuDevice& gpu);
    void evictNonCurrentArtForThumbs(nxui::GpuDevice& gpu);
    void syncGpuKeysLocked();
    bool copyFromRamCacheLocked(const std::string& key, DecodedEntry& out);
    void putRamCacheLocked(DecodedEntry entry);
    bool inRamCacheLocked(const std::string& key) const;
    void recordAccent(const std::string& key, const nxui::Color& c);
    void setFocusedAccentTarget(const nxui::Color& c, bool hasAccent);
    void clearKeyFromGpu(const std::string& key);
    void ensureCandThreadLocked();
    void ensureGameSearchThreadLocked();
    void ensureBulkThreadsLocked();
    bool hasNextWantedThumbLocked() const;
    bool nextWantedThumbLocked(std::string& outThumbUrl, std::string& outFallbackUrl) const;
    bool candCurlDownload(void* curlHandle, const std::string& url,
                          const std::string& bearer,
                          std::vector<uint8_t>& outBytes,
                          long& outHttp, int& outRc,
                          size_t maxBytes,
                          const std::atomic<bool>* cancel,
                          const std::atomic<uint64_t>* genAtom,
                          uint64_t expectedGen) const;

    static std::string sanitizeKey(const std::string& key);
    static std::string legacySanitizeKey(const std::string& key);
    static std::string idCacheKey(const ArtRequest& req);
    static std::string cleanGameTitle(const std::string& title);

    std::string m_apiKey;
    bool m_autoFetch = false;
    std::atomic<bool> m_highQuality{true};
    bool m_lastHighQuality = true;
    std::atomic<bool> m_coverPreloadEnabled{false};
    std::atomic<bool> m_zeroKeyFallback{true};
    mutable std::atomic<bool> m_authError{false};
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_busy{false};
    std::atomic<bool> m_focusedBusy{false};

    // SwitchU-exact serialized HTTP transfer mutex + persistent keep-alive CURL* handle
    // (curl_easy_reset between requests keeps TCP/TLS connections warm without extra sockets!)
    mutable std::mutex m_httpMutex;
    mutable void* m_sharedCurl = nullptr;
    mutable std::atomic<int64_t> m_sgdbRateLimitUntilSec{0};
    mutable std::mutex m_hostBackoffMutex;
    mutable std::unordered_map<std::string, int> m_hostConsecErrors;
    mutable std::unordered_map<std::string, int64_t> m_hostBackoffUntil;
    std::atomic<uint64_t> m_cacheGen{0};

    // Persistent single-worker Artwork Studio pipeline (Search, Apply & Preview Thumbs — HeliumNX design)
    std::thread m_candThread;
    std::condition_variable m_candCv;
    std::atomic<bool> m_candLoading{false};
    std::atomic<bool> m_candApplying{false};
    std::atomic<uint64_t> m_candGen{0};
    std::atomic<uint64_t> m_candVersion{0};
    std::atomic<uint64_t> m_applyGen{0};
    std::atomic<uint64_t> m_thumbGen{0};
    std::atomic<uint64_t> m_thumbVersion{0};
    std::atomic<bool> m_thumbDownloading{false};
    std::atomic<bool> m_evictHeroesForThumbs{false};
    std::atomic<bool> m_thumbLoggedFirstStart{false};
    std::atomic<bool> m_thumbLoggedFirstDec{false};
    std::atomic<bool> m_thumbLoggedFirstOk{false};
    mutable std::mutex m_candMutex;
    std::shared_ptr<std::atomic<bool>> m_candSearchCancel;
    std::unordered_map<std::string, std::shared_ptr<std::atomic<bool>>> m_candApplyCancels;
    std::deque<CandJob> m_candJobs;
    std::vector<SgdbCandidate> m_candidates;
    std::string m_candStatus;
    std::vector<std::pair<std::string, std::string>> m_thumbWanted;
    std::unordered_set<std::string> m_thumbCompletedUrls;
    std::unordered_map<std::string, std::string> m_thumbFallbackUrls;
    std::deque<ThumbReady> m_thumbReady;
    std::string m_thumbLastError;
    std::vector<std::string> m_appliedIconKeys;
    // UI-thread-only compact GPU thumbnail LRU cache (12 slots on <120 MiB Switch 1 heaps, 24 otherwise)
    std::unordered_map<std::string, ThumbGpuSlot> m_thumbGpuCache;
    uint64_t m_thumbLruCounter = 0;
    size_t m_maxThumbGpuSlots = 24;

    // Persistent interactive "Wrong Game?" search worker
    std::thread m_gameSearchThread;
    std::condition_variable m_gameSearchCv;
    std::atomic<bool> m_gameSearchCancel{false};
    std::atomic<bool> m_gameSearchLoading{false};
    std::atomic<uint64_t> m_gameSearchGen{0};
    mutable std::mutex m_gameSearchMutex;
    std::shared_ptr<std::atomic<bool>> m_gameSearchActiveCancel;
    std::optional<GameSearchJob> m_pendingGameSearch;
    std::vector<SgdbGameCandidate> m_gameSearchResults;
    std::string m_gameSearchStatus;

    // Persisted per-key SGDB game ID overrides + 24-hour negative lookup cache
    mutable std::mutex m_overrideMutex;
    std::unordered_map<std::string, GameOverride> m_gameOverrides;

    mutable std::mutex m_negMutex;
    std::unordered_map<std::string, NegCacheEntry> m_negCache;
    mutable bool m_negDirty = false;

    mutable std::mutex m_idCacheMutex;
    std::unordered_map<std::string, std::vector<int>> m_sgdbIdCache;
    std::unordered_map<std::string, int> m_steamAppIdCache;

    // Single dedicated SD/decode worker (zero SD contention — LIFO focused + cover + widening ring)
    std::thread m_worker;
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;

    // Low-priority async disk-cache writer & safe cache cleaner
    std::thread m_saveThread;
    mutable std::mutex m_saveMutex;
    mutable std::condition_variable m_saveCv;
    std::condition_variable m_saveSpaceCv;
    std::deque<SaveJob> m_saveJobs;
    size_t m_saveQueueBytes = 0;
    bool m_saveClearRequested = false;
    bool m_overridesDirty = false;
    mutable bool m_diagFlushRequested = false;
    std::atomic<bool> m_pendingPostClearReload{false};

    // Serialized single-worker persistent bulk-fetch & background neighbor disk-cacher
    static constexpr int kBulkWorkers = 1;
    std::array<std::thread, kBulkWorkers> m_bulkThreads;
    std::condition_variable m_bulkCv;
    std::atomic<bool> m_bulkCancel{false};
    std::atomic<uint64_t> m_bulkGen{0};
    std::atomic<size_t> m_bulkNextIdx{0};
    std::atomic<int> m_bulkActiveWorkers{0};
    mutable std::mutex m_bulkMutex;
    uint64_t m_bulkBatchGen = 0;
    std::shared_ptr<std::atomic<bool>> m_bulkBatchCancel;
    std::shared_ptr<std::atomic<bool>> m_bulkItemCancel;
    std::vector<ArtTarget> m_bulkTargets;
    BulkFetchStatus m_bulkStatus;
    std::shared_ptr<std::atomic<bool>> m_bgDiskCancel;
    std::deque<BgDiskJob> m_bgDiskQueue;
    std::unordered_set<std::string> m_bgDiskSeenKeys;
    static constexpr size_t kMaxBgDiskQueue = 24;

    // Full-library background auto-cache (runs on m_bulkThreads[0], paused for Artwork Studio or focused net fetch)
    std::atomic<bool> m_artPickerActive{false};
    std::atomic<bool> m_focusedNetWanted{false};
    std::atomic<uint64_t> m_autoCacheGen{0};
    std::atomic<bool> m_autoCacheActive{false};
    std::atomic<int>  m_autoCacheDone{0};
    std::atomic<int>  m_autoCacheTotal{0};
    std::atomic<int>  m_autoCacheDownloaded{0};
    uint64_t m_autoCacheBatchGen = 0;
    std::shared_ptr<std::atomic<bool>> m_autoCacheCancel;
    std::vector<ArtTarget> m_autoCacheTargets;
    size_t m_autoCacheIdx = 0;
    int m_autoCacheRunDownloaded = 0;
    int m_autoCacheRunBaked = 0;
    int64_t m_autoCacheNotBeforeMs = 0;

    // Lazy per-key stat() path cache
    mutable std::mutex m_pathMutex;
    std::unordered_map<std::string, ResolvedPaths> m_pathCache;

    // Focus & debounce state (UI thread)
    std::string m_focusedKey;
    std::string m_prevHeroKey;
    ArtRequest m_focusedReq;
    uint64_t m_focusGen = 0;
    bool m_focusedApplied = true;
    bool m_focusedDispatched = false;
    bool m_focusedForceNet = false;
    float m_debounceTimer = 0.f;
    float m_preloadGapSec = 0.f;
    float m_pendingElapsedSec = 0.f;
    int m_prefetchRingLimit = 4;
    float m_prefetchWidenTimer = 0.f;

    void trimRamCacheForPressure(size_t targetEntries, size_t targetBytes);

    // 6-slot GPU LRU for Hero + Logo + Cover (slim footprint, still instant scroll)
    static constexpr int kGpuSlots = 6;

    // Worker coordination (all protected by m_mutex)
    std::optional<DecodeJob> m_pendingFocusedJob;
    std::shared_ptr<std::atomic<bool>> m_activeCancel;
    std::vector<ArtRequest> m_preloadNeighbors;
    std::optional<DecodedEntry> m_completedFocused;
    std::string m_workerFocusedKey;
    std::vector<std::string> m_pendingArtReloadKeys;
    bool m_workerReadyForPrefetch = false;
    bool m_preloadExhausted = false;
    bool m_ringExhausted = false;
    std::atomic<bool> m_saving{false};
    std::atomic<bool> m_clearing{false};
    std::array<std::string, kGpuSlots> m_gpuSetKeys;

    // Dedicated Portrait Cover queue & GPU LRU cache (for CinemaCovers layout)
    std::deque<ArtRequest> m_coverJobs;
    std::unordered_set<std::string> m_coverQueuedKeys;
    std::unordered_set<std::string> m_coverMissingKeys;
    std::deque<CoverReady> m_completedCovers;
    std::unordered_map<std::string, CoverGpuSlot> m_coverGpuCache;
    uint64_t m_coverLruCounter = 0;
    static constexpr size_t kMaxCoverGpuSlots = 16;

    // Dynamically-scaled CPU Decoded RAM Cache (bounded to leave >=28 MiB free heap)
    size_t m_maxRamEntries = 32;
    size_t m_maxRamBytes   = 36u * 1024u * 1024u;
    std::list<DecodedEntry> m_ramLru;
    std::unordered_map<std::string, std::list<DecodedEntry>::iterator> m_ramMap;
    size_t m_ramBytes = 0;
    std::unordered_set<std::string> m_missingKeys;
    std::unordered_set<std::string> m_preloadSkipped;
    std::unordered_set<std::string> m_preloadAttempted;
    std::atomic<bool> m_preloadPaused{false};
    std::atomic<int>  m_preloadLoaded{0};
    std::atomic<int>  m_preloadTotal{0};
    std::atomic<bool> m_preloadActive{false};

    std::array<ArtworkSet, kGpuSlots> m_sets;
    int m_current = 0;
    int m_prev = -1;
    uint64_t m_lruCounter = 0;
    bool m_hasDisplayed = false;
    bool m_showPrevCrossfade = false;

    // Atomic 1-frame GPU upload
    std::optional<DecodedEntry> m_uploading;

    // Smooth SwitchU-style crossfade state
    float m_heroFade = 1.f;
    float m_artworkOpacity = 0.f;
    float m_artworkOpacityTarget = 0.f;

    // Dynamic accent color state (smoothly eased on UI thread, keyed cache from worker)
    nxui::Color m_focusedAccent{0.f, 0.f, 0.f, 0.f};
    nxui::Color m_targetAccent{0.f, 0.f, 0.f, 0.f};
    bool m_hasFocusedAccent = false;
    uint64_t m_accentVersion = 0;
    mutable std::mutex m_accentMutex;
    std::unordered_map<std::string, nxui::Color> m_accentByKey;
};

} // namespace chrysalis

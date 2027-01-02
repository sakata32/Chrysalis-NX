#pragma once

#include <switch.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace chrysalis {

enum class TrophyTier : uint8_t {
    Bronze   = 0,
    Silver   = 1,
    Gold     = 2,
    Platinum = 3,
};

struct TrophyItem {
    std::string id;
    std::string name;
    std::string desc;
    int points = 10;
    TrophyTier tier = TrophyTier::Bronze;
    bool hidden = false;
    bool showProgress = false;
    double target = 1.0;
    double divisor = 1.0;
    double value = 0.0;
    bool unlocked = false;
    uint64_t unlockTime = 0;
};

struct TrophyGameProgress {
    uint64_t titleId = 0;
    std::string name;
    int numUnlocked = 0;
    int numTotal = 0;
    int pointsEarned = 0;
    int pointsTotal = 0;
    int bronzeUnlocked = 0;
    int silverUnlocked = 0;
    int goldUnlocked = 0;
    int platinumUnlocked = 0;
    bool hasPlatinum = false;
    std::vector<TrophyItem> trophies;
};

// Clean-room read-only reader for TrophyNX (Imp3r1us/TrophyNX) SD files:
//   - sdmc:/switch/TrophyNX/overlay/<TID>.json       (game achievement snapshot)
//   - sdmc:/switch/TrophyNX/overlay/<TID>.live.json  (in-game live progress)
//   - sdmc:/switch/TrophyNX/unlocks/<user>.json      (unlock timestamps)
// Runs strictly on one managed background worker thread (0 UI-thread SD I/O, 0 detached threads).
class TrophyNxService {
public:
    TrophyNxService() = default;
    ~TrophyNxService() { shutdown(); }

    TrophyNxService(const TrophyNxService&) = delete;
    TrophyNxService& operator=(const TrophyNxService&) = delete;

    void initialize(AccountUid activeUid);
    void requestStop();
    void shutdown();

    // Wakes the background worker to re-check TrophyNX SD files (stat-cached so unchanged files skip JSON parse).
    void refreshAsync(AccountUid activeUid);

    bool isInstalled() const { return m_installed.load(std::memory_order_relaxed); }
    bool hasNro() const { return m_hasNro.load(std::memory_order_relaxed); }
    bool hasScannedData() const { return m_hasScannedData.load(std::memory_order_relaxed); }
    uint64_t revision() const { return m_revision.load(std::memory_order_acquire); }
    int totalUnlocked() const { return m_totalUnlocked.load(std::memory_order_relaxed); }
    int totalPoints() const { return m_totalPoints.load(std::memory_order_relaxed); }

    std::string nroPath() const;
    TrophyGameProgress getForTitle(uint64_t titleId, bool& outFound) const;
    int globalGameCount() const;
    TrophyGameProgress getGlobalGame(int index) const;

    // UI display helpers matching TrophyNX's formatting rules
    static const char* tierLabel(TrophyTier tier);
    static double progressRatio(const TrophyItem& item);
    static std::string formatProgress(const TrophyItem& item);
    static std::string formatUnlockDate(uint64_t unixTime);
    static std::string visibleDesc(const TrophyItem& item);

private:
    struct FileStamp {
        int64_t size = -1;
        int64_t mtime = 0;
        bool operator==(const FileStamp& o) const { return size == o.size && mtime == o.mtime; }
        bool operator!=(const FileStamp& o) const { return !(*this == o); }
    };

    void workerLoop();
    void scanNow(AccountUid activeUid,
                 std::string& lastDataDir,
                 std::string& lastUnlocksPath,
                 FileStamp& lastUnlocksStamp,
                 std::unordered_map<uint64_t, std::unordered_map<std::string, uint64_t>>& cachedUnlocks,
                 std::unordered_map<uint64_t, FileStamp>& lastSnapStamps,
                 std::unordered_map<uint64_t, FileStamp>& lastLiveStamps,
                 std::unordered_map<uint64_t, TrophyGameProgress>& parsedBase);

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::thread m_worker;

    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_installed{false};
    std::atomic<bool> m_hasNro{false};
    std::atomic<bool> m_hasScannedData{false};
    std::atomic<uint64_t> m_revision{0};
    std::atomic<int> m_totalUnlocked{0};
    std::atomic<int> m_totalPoints{0};

    bool m_refreshPending = false;
    AccountUid m_requestedUid{};

    std::string m_nroPath;
    std::unordered_map<uint64_t, TrophyGameProgress> m_gamesByTid;
    std::vector<uint64_t> m_sortedGlobalTids;
};

} // namespace chrysalis

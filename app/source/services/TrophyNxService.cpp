#include "services/TrophyNxService.hpp"
#include "core/ClockWrap.hpp"
#include "core/WorkerAffinity.hpp"

#include <nlohmann/json.hpp>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {

constexpr const char* kTrophyDataDirs[] = {
    "sdmc:/switch/TrophyNX",
    "sdmc:/switch/SwitchAchievements",
};

constexpr const char* kTrophyNroPaths[] = {
    "sdmc:/switch/TrophyNX.nro",
    "sdmc:/switch/TrophyNX/TrophyNX.nro",
    "sdmc:/switch/SwitchAchievements.nro",
};

constexpr size_t kMaxJsonBytes = 2u * 1024u * 1024u;
constexpr size_t kMaxOverlayFiles = 512u;

bool statPath(const std::string& path, int64_t& outSize, int64_t& outMtime, bool* outIsDir = nullptr) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) {
        outSize = -1;
        outMtime = 0;
        if (outIsDir) *outIsDir = false;
        return false;
    }
    outSize = static_cast<int64_t>(st.st_size);
    outMtime = static_cast<int64_t>(st.st_mtime);
    if (outIsDir) *outIsDir = S_ISDIR(st.st_mode);
    return true;
}

bool readSmallFile(const std::string& path, std::string& out, size_t maxBytes = kMaxJsonBytes) {
    out.clear();
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    if (std::fseek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        return false;
    }
    const long sz = std::ftell(f);
    if (sz <= 0 || static_cast<size_t>(sz) > maxBytes) {
        std::fclose(f);
        return false;
    }
    std::rewind(f);
    out.resize(static_cast<size_t>(sz));
    const size_t rd = std::fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    if (rd != out.size()) {
        out.clear();
        return false;
    }
    return true;
}

// Matches TrophyNX's exact userKey(): "%016lx%016lx" with (uid[1], uid[0]) lowercase.
std::string formatTrophyNxUserKey(const AccountUid& uid) {
    if (!accountUidIsValid(&uid)) return {};
    char buf[40]{};
    std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                  static_cast<unsigned long long>(uid.uid[1]),
                  static_cast<unsigned long long>(uid.uid[0]));
    return buf;
}

std::string toLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

TrophyTier parseTier(const std::string& name, int points) {
    const std::string low = toLowerAscii(name);
    if (low == "platinum") return TrophyTier::Platinum;
    if (low == "gold")     return TrophyTier::Gold;
    if (low == "silver")   return TrophyTier::Silver;
    if (low == "bronze")   return TrophyTier::Bronze;
    if (points <= 10) return TrophyTier::Bronze;
    if (points <= 25) return TrophyTier::Silver;
    if (points <= 50) return TrophyTier::Gold;
    return TrophyTier::Platinum;
}

bool parseHexTitleId16(const std::string& hex, uint64_t& outTid) {
    if (hex.size() != 16u) return false;
    for (char c : hex) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
    }
    char* endPtr = nullptr;
    const unsigned long long v = std::strtoull(hex.c_str(), &endPtr, 16);
    if (!endPtr || *endPtr != '\0' || v == 0ULL) return false;
    outTid = static_cast<uint64_t>(v);
    return true;
}

std::string formatGroupedInt(long long v) {
    std::string s = std::to_string(v);
    std::string out;
    out.reserve(s.size() + 8);
    int n = 0;
    for (int i = static_cast<int>(s.size()) - 1; i >= 0; --i) {
        out.push_back(s[static_cast<size_t>(i)]);
        if (++n % 3 == 0 && i > 0 && s[static_cast<size_t>(i - 1)] != '-') {
            out.push_back(',');
        }
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::string formatProgressNum(double v) {
    if (std::fabs(v - static_cast<double>(std::llround(v))) < 0.05) {
        return formatGroupedInt(std::llround(v));
    }
    char buf[40]{};
    std::snprintf(buf, sizeof(buf), "%.1f", v);
    return buf;
}

bool parseOverlaySnapshotJson(const std::string& text, TrophyGameProgress& out) {
    out = TrophyGameProgress{};
    nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) return false;

    const std::string tidStr = root.value("title_id", std::string{});
    uint64_t tid = 0;
    if (!parseHexTitleId16(tidStr, tid)) return false;

    out.titleId = tid;
    out.name = root.value("name", std::string{});

    auto ait = root.find("achievements");
    if (ait == root.end() || !ait->is_array()) return false;

    out.trophies.reserve(std::min<size_t>(ait->size(), 256u));
    for (const auto& o : *ait) {
        if (out.trophies.size() >= 256u) break;
        if (!o.is_object()) continue;
        TrophyItem item{};
        item.id = o.value("id", std::string{});
        if (item.id.empty()) continue;
        item.name = o.value("name", std::string{});
        item.desc = o.value("desc", std::string{});
        item.points = o.value("points", 10);
        item.tier = parseTier(o.value("tier", std::string{}), item.points);
        item.hidden = o.value("hidden", false);
        item.showProgress = o.value("progress", false);
        item.target = o.value("target", 1.0);
        item.divisor = o.value("divisor", 1.0);
        if (item.divisor == 0.0) item.divisor = 1.0;
        item.value = o.value("value", 0.0);
        out.trophies.push_back(std::move(item));
    }
    return !out.trophies.empty();
}

void parseLiveProgressJson(const std::string& text, std::unordered_map<std::string, double>& outLive) {
    outLive.clear();
    nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) return;
    for (auto it = root.begin(); it != root.end(); ++it) {
        if (it.value().is_number()) {
            outLive[it.key()] = it.value().get<double>();
        }
    }
}

void parseUnlocksStoreJson(const std::string& text,
                           std::unordered_map<uint64_t, std::unordered_map<std::string, uint64_t>>& outByTid) {
    outByTid.clear();
    nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) return;
    for (auto it = root.begin(); it != root.end(); ++it) {
        if (!it.value().is_number()) continue;
        const std::string& key = it.key();
        const size_t slash = key.find('/');
        if (slash != 16u || slash + 1u >= key.size()) continue;
        uint64_t tid = 0;
        if (!parseHexTitleId16(key.substr(0, 16u), tid)) continue;
        const std::string achId = key.substr(slash + 1u);
        const double rawTs = it.value().get<double>();
        const uint64_t ts = (rawTs > 0.0) ? static_cast<uint64_t>(rawTs) : 0ULL;
        outByTid[tid][achId] = ts;
    }
}

std::string findUnlocksJsonPath(const std::string& dataDir, const AccountUid& activeUid) {
    const std::string unlocksDir = dataDir + "/unlocks";
    int64_t sz = 0, mt = 0;
    bool isDir = false;
    if (!statPath(unlocksDir, sz, mt, &isDir) || !isDir) return {};

    // 1. Prefer the exact active Switch profile key (<uid1><uid0>.json)
    const std::string ukey = formatTrophyNxUserKey(activeUid);
    if (!ukey.empty()) {
        const std::string exact = unlocksDir + "/" + ukey + ".json";
        if (statPath(exact, sz, mt, &isDir) && !isDir) {
            return exact;
        }
    }

    // 2. Fallback: pick the most recently modified <user>.json in unlocks/
    std::string bestPath;
    int64_t bestMtime = -1;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(unlocksDir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec) || ec) continue;
        const std::string fname = entry.path().filename().string();
        if (fname.size() <= 5u || fname.compare(fname.size() - 5u, 5u, ".json") != 0) continue;
        const std::string full = entry.path().string();
        if (statPath(full, sz, mt, &isDir) && !isDir && sz > 0) {
            if (bestPath.empty() || mt > bestMtime) {
                bestPath = full;
                bestMtime = mt;
            }
        }
    }
    return bestPath;
}

} // namespace

void TrophyNxService::initialize(AccountUid activeUid) {
    shutdown();
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_stop.store(false, std::memory_order_release);
        m_requestedUid = activeUid;
        m_refreshPending = true;
    }
    m_worker = std::thread(&TrophyNxService::workerLoop, this);
}

void TrophyNxService::requestStop() {
    m_stop.store(true, std::memory_order_release);
    m_cv.notify_all();
}

void TrophyNxService::shutdown() {
    requestStop();
    if (m_worker.joinable()) {
        m_worker.join();
    }
}

void TrophyNxService::refreshAsync(AccountUid activeUid) {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (accountUidIsValid(&activeUid)) {
            m_requestedUid = activeUid;
        }
        m_refreshPending = true;
    }
    m_cv.notify_one();
}

std::string TrophyNxService::nroPath() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_nroPath;
}

TrophyGameProgress TrophyNxService::getForTitle(uint64_t titleId, bool& outFound) const {
    outFound = false;
    if (titleId == 0) return {};
    std::lock_guard<std::mutex> lk(m_mutex);
    auto it = m_gamesByTid.find(titleId);
    if (it == m_gamesByTid.end()) return {};
    outFound = true;
    return it->second;
}

int TrophyNxService::globalGameCount() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return static_cast<int>(m_sortedGlobalTids.size());
}

TrophyGameProgress TrophyNxService::getGlobalGame(int index) const {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (index < 0 || index >= static_cast<int>(m_sortedGlobalTids.size())) return {};
    const uint64_t tid = m_sortedGlobalTids[static_cast<size_t>(index)];
    auto it = m_gamesByTid.find(tid);
    return (it != m_gamesByTid.end()) ? it->second : TrophyGameProgress{};
}

const char* TrophyNxService::tierLabel(TrophyTier tier) {
    switch (tier) {
        case TrophyTier::Bronze:   return "Bronze";
        case TrophyTier::Silver:   return "Silver";
        case TrophyTier::Gold:     return "Gold";
        case TrophyTier::Platinum: return "Platinum";
    }
    return "Bronze";
}

double TrophyNxService::progressRatio(const TrophyItem& item) {
    if (item.unlocked) return 1.0;
    if (item.target <= 0.0) return 0.0;
    return std::clamp(item.value / item.target, 0.0, 1.0);
}

std::string TrophyNxService::formatProgress(const TrophyItem& item) {
    const double div = (item.divisor != 0.0) ? item.divisor : 1.0;
    const double cur = std::min(item.value, item.target) / div;
    const double tgt = item.target / div;
    return formatProgressNum(std::floor(cur * 10.0) / 10.0) + " / " + formatProgressNum(tgt);
}

std::string TrophyNxService::formatUnlockDate(uint64_t unixTime) {
    if (unixTime == 0) return {};
    std::tm tmBuf{};
    if (!chrysalis::clock::toLocalTm(unixTime, tmBuf)) return {};
    static constexpr const char* kMonths[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    const int mon = std::clamp(tmBuf.tm_mon, 0, 11);
    char buf[40]{};
    std::snprintf(buf, sizeof(buf), "%d %s %04d", tmBuf.tm_mday, kMonths[mon], tmBuf.tm_year + 1900);
    return buf;
}

std::string TrophyNxService::visibleDesc(const TrophyItem& item) {
    if (item.hidden && !item.unlocked) {
        return "Hidden trophy — keep playing to reveal!";
    }
    return item.desc;
}

void TrophyNxService::workerLoop() {
    moveToWorkerCores();

    std::string lastDataDir;
    std::string lastUnlocksPath;
    FileStamp lastUnlocksStamp{};
    std::unordered_map<uint64_t, std::unordered_map<std::string, uint64_t>> cachedUnlocks;
    std::unordered_map<uint64_t, FileStamp> lastSnapStamps;
    std::unordered_map<uint64_t, FileStamp> lastLiveStamps;
    std::unordered_map<uint64_t, TrophyGameProgress> parsedBase;

    while (!m_stop.load(std::memory_order_acquire)) {
        AccountUid uid{};
        {
            std::unique_lock<std::mutex> lk(m_mutex);
            m_cv.wait(lk, [&] {
                return m_stop.load(std::memory_order_acquire) || m_refreshPending;
            });
            if (m_stop.load(std::memory_order_acquire)) break;
            m_refreshPending = false;
            uid = m_requestedUid;
        }

        try {
            scanNow(uid, lastDataDir, lastUnlocksPath, lastUnlocksStamp,
                    cachedUnlocks, lastSnapStamps, lastLiveStamps, parsedBase);
        } catch (...) {
            // Never allow malformed SD JSON to crash the background worker
        }
    }
}

void TrophyNxService::scanNow(
    AccountUid activeUid,
    std::string& lastDataDir,
    std::string& lastUnlocksPath,
    FileStamp& lastUnlocksStamp,
    std::unordered_map<uint64_t, std::unordered_map<std::string, uint64_t>>& cachedUnlocks,
    std::unordered_map<uint64_t, FileStamp>& lastSnapStamps,
    std::unordered_map<uint64_t, FileStamp>& lastLiveStamps,
    std::unordered_map<uint64_t, TrophyGameProgress>& parsedBase)
{
    int64_t sz = 0, mt = 0;
    bool isDir = false;

    std::string foundDataDir;
    for (const char* dir : kTrophyDataDirs) {
        if (statPath(dir, sz, mt, &isDir) && isDir) {
            foundDataDir = dir;
            break;
        }
    }
    std::string foundNro;
    for (const char* p : kTrophyNroPaths) {
        if (statPath(p, sz, mt, &isDir) && !isDir && sz > 0) {
            foundNro = p;
            break;
        }
    }

    const bool installed = (!foundDataDir.empty() || !foundNro.empty());
    bool anyChanged = (installed != m_installed.load(std::memory_order_relaxed));

    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_nroPath != foundNro) {
            m_nroPath = foundNro;
            anyChanged = true;
        }
    }
    m_installed.store(installed, std::memory_order_relaxed);
    m_hasNro.store(!foundNro.empty(), std::memory_order_relaxed);

    if (foundDataDir.empty()) {
        if (!parsedBase.empty() || m_hasScannedData.load(std::memory_order_relaxed)) {
            parsedBase.clear();
            lastSnapStamps.clear();
            lastLiveStamps.clear();
            cachedUnlocks.clear();
            lastDataDir.clear();
            lastUnlocksPath.clear();
            lastUnlocksStamp = {};
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                m_gamesByTid.clear();
                m_sortedGlobalTids.clear();
            }
            m_hasScannedData.store(false, std::memory_order_relaxed);
            m_totalUnlocked.store(0, std::memory_order_relaxed);
            m_totalPoints.store(0, std::memory_order_relaxed);
            anyChanged = true;
        }
        if (anyChanged) m_revision.fetch_add(1, std::memory_order_release);
        return;
    }

    if (foundDataDir != lastDataDir) {
        lastDataDir = foundDataDir;
        lastUnlocksPath.clear();
        lastUnlocksStamp = {};
        cachedUnlocks.clear();
        lastSnapStamps.clear();
        lastLiveStamps.clear();
        parsedBase.clear();
        anyChanged = true;
    }

    // 1. Check unlocks store (<data>/unlocks/<user>.json)
    const std::string unlocksPath = findUnlocksJsonPath(foundDataDir, activeUid);
    FileStamp curUnlockStamp{};
    if (!unlocksPath.empty()) {
        statPath(unlocksPath, curUnlockStamp.size, curUnlockStamp.mtime, &isDir);
    }
    if (unlocksPath != lastUnlocksPath || curUnlockStamp != lastUnlocksStamp) {
        lastUnlocksPath = unlocksPath;
        lastUnlocksStamp = curUnlockStamp;
        cachedUnlocks.clear();
        if (!unlocksPath.empty()) {
            std::string txt;
            if (readSmallFile(unlocksPath, txt)) {
                parseUnlocksStoreJson(txt, cachedUnlocks);
            }
        }
        anyChanged = true;
    }

    // 2. Scan <data>/overlay/<TID>.json + matching <TID>.live.json
    const std::string overlayDir = foundDataDir + "/overlay";
    std::unordered_map<uint64_t, std::string> currentSnapPaths;
    if (statPath(overlayDir, sz, mt, &isDir) && isDir) {
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(overlayDir, ec)) {
            if (ec || m_stop.load(std::memory_order_acquire)) break;
            if (!entry.is_regular_file(ec) || ec) continue;
            const std::string fname = entry.path().filename().string();
            // Exact match for "<16-hex-TID>.json" (21 chars) — naturally skips .live.json, .memtest.json, module_status.json!
            if (fname.size() != 21u || fname.compare(16u, 5u, ".json") != 0) continue;
            uint64_t tid = 0;
            if (!parseHexTitleId16(fname.substr(0, 16u), tid)) continue;
            currentSnapPaths.emplace(tid, entry.path().string());
            if (currentSnapPaths.size() >= kMaxOverlayFiles) break;
        }
    }

    // Evict removed snapshot files
    for (auto it = parsedBase.begin(); it != parsedBase.end(); ) {
        if (currentSnapPaths.find(it->first) == currentSnapPaths.end()) {
            lastSnapStamps.erase(it->first);
            lastLiveStamps.erase(it->first);
            it = parsedBase.erase(it);
            anyChanged = true;
        } else {
            ++it;
        }
    }

    // Parse only newly added or modified snapshot files
    for (const auto& [tid, snapPath] : currentSnapPaths) {
        if (m_stop.load(std::memory_order_acquire)) return;
        FileStamp st{};
        statPath(snapPath, st.size, st.mtime, &isDir);
        auto pit = lastSnapStamps.find(tid);
        if (pit == lastSnapStamps.end() || pit->second != st) {
            std::string txt;
            TrophyGameProgress base{};
            if (readSmallFile(snapPath, txt) && parseOverlaySnapshotJson(txt, base)) {
                parsedBase[tid] = std::move(base);
                lastSnapStamps[tid] = st;
                anyChanged = true;
            } else {
                parsedBase.erase(tid);
                lastSnapStamps[tid] = st;
            }
        }
        // Check matching .live.json stamp
        const std::string livePath = snapPath.substr(0, snapPath.size() - 5u) + ".live.json";
        FileStamp lst{};
        statPath(livePath, lst.size, lst.mtime, &isDir);
        auto lit = lastLiveStamps.find(tid);
        if (lit == lastLiveStamps.end() || lit->second != lst) {
            lastLiveStamps[tid] = lst;
            anyChanged = true;
        }
    }

    if (!anyChanged || m_stop.load(std::memory_order_acquire)) return;

    // 3. Merge unlocks + live progress + sort trophies cleanly per game
    std::unordered_map<uint64_t, TrophyGameProgress> merged;
    merged.reserve(parsedBase.size() * 2u + 1u);
    int sumUnlocked = 0;
    int sumPoints = 0;

    for (const auto& [tid, base] : parsedBase) {
        if (m_stop.load(std::memory_order_acquire)) return;
        TrophyGameProgress g = base;

        // Apply optional .live.json values
        std::unordered_map<std::string, double> liveMap;
        auto sit = currentSnapPaths.find(tid);
        if (sit != currentSnapPaths.end()) {
            auto lit = lastLiveStamps.find(tid);
            if (lit != lastLiveStamps.end() && lit->second.size > 0) {
                const std::string livePath = sit->second.substr(0, sit->second.size() - 5u) + ".live.json";
                std::string ltxt;
                if (readSmallFile(livePath, ltxt, 256u * 1024u)) {
                    parseLiveProgressJson(ltxt, liveMap);
                }
            }
        }

        const auto uit = cachedUnlocks.find(tid);
        g.numUnlocked = 0;
        g.numTotal = static_cast<int>(g.trophies.size());
        g.pointsEarned = 0;
        g.pointsTotal = 0;
        g.bronzeUnlocked = g.silverUnlocked = g.goldUnlocked = g.platinumUnlocked = 0;
        g.hasPlatinum = false;

        for (auto& t : g.trophies) {
            auto lvi = liveMap.find(t.id);
            if (lvi != liveMap.end()) {
                t.value = lvi->second;
            }
            if (uit != cachedUnlocks.end()) {
                auto ui = uit->second.find(t.id);
                if (ui != uit->second.end()) {
                    t.unlocked = true;
                    t.unlockTime = ui->second;
                }
            }
            g.pointsTotal += t.points;
            if (t.unlocked) {
                ++g.numUnlocked;
                g.pointsEarned += t.points;
                switch (t.tier) {
                    case TrophyTier::Bronze:   ++g.bronzeUnlocked; break;
                    case TrophyTier::Silver:   ++g.silverUnlocked; break;
                    case TrophyTier::Gold:     ++g.goldUnlocked; break;
                    case TrophyTier::Platinum: ++g.platinumUnlocked; g.hasPlatinum = true; break;
                }
            }
        }

        // Order: Unlocked (most recent first) -> In-Progress (closest to 100% first) -> Locked (original order)
        auto bucketOf = [](const TrophyItem& a) -> int {
            if (a.unlocked) return 0;
            if (a.showProgress && !a.hidden && a.value > 0.0) return 1;
            return 2;
        };
        std::stable_sort(g.trophies.begin(), g.trophies.end(),
                         [&](const TrophyItem& a, const TrophyItem& b) {
            const int ba = bucketOf(a);
            const int bb = bucketOf(b);
            if (ba != bb) return ba < bb;
            if (ba == 0) {
                if (a.unlockTime != b.unlockTime) return a.unlockTime > b.unlockTime;
                return static_cast<int>(a.tier) > static_cast<int>(b.tier);
            }
            if (ba == 1) {
                return progressRatio(a) > progressRatio(b);
            }
            return false;
        });

        sumUnlocked += g.numUnlocked;
        sumPoints += g.pointsEarned;
        merged.emplace(tid, std::move(g));
    }

    std::vector<uint64_t> globalTids;
    globalTids.reserve(merged.size());
    for (const auto& [tid, _] : merged) globalTids.push_back(tid);
    std::sort(globalTids.begin(), globalTids.end(), [&](uint64_t a, uint64_t b) {
        const auto& ga = merged[a];
        const auto& gb = merged[b];
        if (ga.numUnlocked != gb.numUnlocked) return ga.numUnlocked > gb.numUnlocked;
        if (ga.pointsEarned != gb.pointsEarned) return ga.pointsEarned > gb.pointsEarned;
        return ga.name < gb.name;
    });

    const bool hasData = !globalTids.empty();
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_gamesByTid = std::move(merged);
        m_sortedGlobalTids = std::move(globalTids);
    }
    m_hasScannedData.store(hasData, std::memory_order_relaxed);
    m_totalUnlocked.store(sumUnlocked, std::memory_order_relaxed);
    m_totalPoints.store(sumPoints, std::memory_order_relaxed);
    m_revision.fetch_add(1, std::memory_order_release);
}

} // namespace chrysalis

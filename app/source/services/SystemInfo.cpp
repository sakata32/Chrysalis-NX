#include "services/SystemInfo.hpp"
#include "services/DaemonBridge.hpp"
#include "core/ClockWrap.hpp"
#include "core/DisplayFit.hpp"
#include "core/ImageUtil.hpp"
#include "core/WorkerAffinity.hpp"
#include <nlohmann/json.hpp>
#include <switchu/sd_commit.hpp>
#include <curl/curl.h>
#include <switch.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <set>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {
constexpr uint64_t kNsPerSec  = 1000000000ULL;
constexpr uint64_t kSecPerDay = 86400ULL;

constexpr const char* kPdmCachePath = "sdmc:/switch/ChrysalisNX/cache/pdm_stats.bin";
constexpr const char* kPdmCacheTmp  = "sdmc:/switch/ChrysalisNX/cache/pdm_stats.bin.tmp";
constexpr const char* kPdmCacheBak  = "sdmc:/switch/ChrysalisNX/cache/pdm_stats.bin.bak";
constexpr const char* kTicoPlaytimePath    = "sdmc:/switch/ChrysalisNX/tico_playtime.json";
constexpr const char* kTicoPlaytimeTmp     = "sdmc:/switch/ChrysalisNX/tico_playtime.json.tmp";
constexpr const char* kTicoPlaytimeBak     = "sdmc:/switch/ChrysalisNX/tico_playtime.json.bak";
constexpr const char* kTicoPendingLog      = "sdmc:/switch/ChrysalisNX/cache/tico_playtime_pending.log";
constexpr const char* kTicoPendingConsume  = "sdmc:/switch/ChrysalisNX/cache/tico_playtime_pending.consuming";
constexpr uint32_t kPdmCacheMagic   = 0x50444D31u; // "PDM1"
constexpr uint32_t kPdmCacheVersion = 3u;
constexpr uint32_t kMaxCachedStats  = 4096u;
constexpr uint32_t kMaxCachedSess   = 4096u;

struct PdmCacheHeader {
    uint32_t magic;
    uint32_t version;
    uint64_t accountHash;
    int32_t  lastStartIdx;
    int32_t  lastEndIdx;
    uint32_t statsCount;
    uint32_t sessionCount;
    uint8_t  fullScanComplete;
    uint8_t  _pad[3];
    uint32_t checksum;
};

struct PdmCachedStat {
    uint64_t titleId;
    uint64_t totalPlaySec;
    uint32_t timesPlayed;
    uint32_t hasData;
    uint64_t firstPlayedPosix;
    uint64_t lastPlayedPosix;
};

struct PdmPlaySession {
    uint64_t titleId;
    uint64_t startPosix;
    uint64_t endPosix;

    bool operator==(const PdmPlaySession& o) const {
        return titleId == o.titleId && startPosix == o.startPosix && endPosix == o.endPosix;
    }
};

uint32_t pdmFnv1a32(const uint8_t* data, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 16777619u;
    }
    return h;
}

uint64_t computeAccountSetHash(std::vector<AccountUid> uids) {
    std::sort(uids.begin(), uids.end(), [](const AccountUid& a, const AccountUid& b) {
        if (a.uid[0] != b.uid[0]) return a.uid[0] < b.uid[0];
        return a.uid[1] < b.uid[1];
    });
    uint64_t h = 14695981039346656037ULL;
    for (const auto& u : uids) {
        const auto* p = reinterpret_cast<const uint8_t*>(&u);
        for (size_t i = 0; i < sizeof(u); ++i) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
    }
    return h;
}

void bucketSessions(const std::vector<PdmPlaySession>& sessions, uint64_t midnight,
                    std::unordered_map<uint64_t, std::array<float, 7>>& outByTid,
                    std::array<float, 7>& outTotal) {
    outByTid.clear();
    outTotal = {};
    if (midnight == 0) return;
    const uint64_t windowStart = (midnight > 6 * kSecPerDay) ? (midnight - 6 * kSecPerDay) : 0;
    for (const auto& s : sessions) {
        if (s.titleId == 0 || s.endPosix <= s.startPosix) continue;
        if ((s.endPosix - s.startPosix) >= 16 * 3600ULL || s.endPosix < windowStart) continue;
        uint64_t cur = std::max(s.startPosix, windowStart);
        while (cur < s.endPosix) {
            const int dayIdx = static_cast<int>((cur - windowStart) / kSecPerDay);
            if (dayIdx < 0 || dayIdx >= 7) break;
            const uint64_t dayEnd = windowStart + static_cast<uint64_t>(dayIdx + 1) * kSecPerDay;
            const uint64_t segEnd = std::min(s.endPosix, dayEnd);
            const float hrs = static_cast<float>(segEnd - cur) / 3600.f;
            outByTid[s.titleId][dayIdx] += hrs;
            outTotal[dayIdx] += hrs;
            cur = segEnd;
        }
    }
}

void pruneAndDedupeSessions(std::vector<PdmPlaySession>& sessions, uint64_t midnight) {
    const uint64_t keepAfter = (midnight > 8 * kSecPerDay) ? (midnight - 8 * kSecPerDay) : 0;
    sessions.erase(std::remove_if(sessions.begin(), sessions.end(), [&](const PdmPlaySession& s) {
        return s.titleId == 0 || s.endPosix <= s.startPosix ||
               (s.endPosix - s.startPosix) >= 16 * 3600ULL ||
               (keepAfter > 0 && s.endPosix < keepAfter);
    }), sessions.end());
    std::sort(sessions.begin(), sessions.end(), [](const PdmPlaySession& a, const PdmPlaySession& b) {
        if (a.endPosix != b.endPosix) return a.endPosix < b.endPosix;
        if (a.startPosix != b.startPosix) return a.startPosix < b.startPosix;
        return a.titleId < b.titleId;
    });
    sessions.erase(std::unique(sessions.begin(), sessions.end()), sessions.end());
    if (sessions.size() > kMaxCachedSess) {
        sessions.erase(sessions.begin(), sessions.end() - kMaxCachedSess);
    }
}

bool loadPdmCache(uint64_t expectedAccHash,
                  int32_t& outStartIdx, int32_t& outEndIdx, bool& outFullScan,
                  std::unordered_map<uint64_t, GameActivityStats>& outStats,
                  std::vector<PdmPlaySession>& outSessions) {
    for (const char* path : {kPdmCachePath, kPdmCacheBak}) {
        std::ifstream f(path, std::ios::binary);
        if (!f.is_open()) continue;
        PdmCacheHeader hdr{};
        f.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
        if (!f || hdr.magic != kPdmCacheMagic || hdr.version != kPdmCacheVersion ||
            hdr.accountHash != expectedAccHash ||
            hdr.statsCount > kMaxCachedStats || hdr.sessionCount > kMaxCachedSess) {
            continue;
        }
        const size_t statsBytes = static_cast<size_t>(hdr.statsCount) * sizeof(PdmCachedStat);
        const size_t sessBytes  = static_cast<size_t>(hdr.sessionCount) * sizeof(PdmPlaySession);
        std::vector<uint8_t> payload(statsBytes + sessBytes);
        if (!payload.empty()) {
            f.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
            if (!f) continue;
        }
        if (pdmFnv1a32(payload.data(), payload.size()) != hdr.checksum) continue;

        outStats.clear();
        outStats.reserve(hdr.statsCount * 2 + 1);
        for (uint32_t i = 0; i < hdr.statsCount; ++i) {
            PdmCachedStat rec{};
            std::memcpy(&rec, payload.data() + static_cast<size_t>(i) * sizeof(PdmCachedStat), sizeof(rec));
            if (rec.titleId == 0) continue;
            GameActivityStats gs{};
            gs.titleId          = rec.titleId;
            gs.totalPlaySec     = rec.totalPlaySec;
            gs.timesPlayed      = rec.timesPlayed;
            gs.avgPlaySec       = (rec.timesPlayed > 0) ? (rec.totalPlaySec / rec.timesPlayed) : 0;
            gs.firstPlayedPosix = rec.firstPlayedPosix;
            gs.lastPlayedPosix  = rec.lastPlayedPosix;
            gs.hasData          = (rec.hasData != 0);
            outStats[rec.titleId] = gs;
        }

        outSessions.resize(hdr.sessionCount);
        if (sessBytes > 0) {
            std::memcpy(outSessions.data(), payload.data() + statsBytes, sessBytes);
        }
        outStartIdx = hdr.lastStartIdx;
        outEndIdx   = hdr.lastEndIdx;
        outFullScan = (hdr.fullScanComplete != 0);
        return true;
    }
    return false;
}

bool savePdmCache(uint64_t accHash, int32_t startIdx, int32_t endIdx, bool fullScanComplete,
                  const std::unordered_map<uint64_t, GameActivityStats>& stats,
                  const std::vector<PdmPlaySession>& sessions) {
    std::vector<PdmCachedStat> recs;
    recs.reserve(std::min<size_t>(stats.size(), kMaxCachedStats));
    for (const auto& [tid, gs] : stats) {
        if (tid == 0) continue;
        if (recs.size() >= kMaxCachedStats) break;
        PdmCachedStat r{};
        r.titleId          = tid;
        r.totalPlaySec     = gs.totalPlaySec;
        r.timesPlayed      = gs.timesPlayed;
        r.hasData          = gs.hasData ? 1u : 0u;
        r.firstPlayedPosix = gs.firstPlayedPosix;
        r.lastPlayedPosix  = gs.lastPlayedPosix;
        recs.push_back(r);
    }
    const size_t sessCount = std::min<size_t>(sessions.size(), kMaxCachedSess);
    const size_t statsBytes = recs.size() * sizeof(PdmCachedStat);
    const size_t sessBytes  = sessCount * sizeof(PdmPlaySession);

    std::vector<uint8_t> payload(statsBytes + sessBytes);
    if (statsBytes > 0) std::memcpy(payload.data(), recs.data(), statsBytes);
    if (sessBytes > 0)  std::memcpy(payload.data() + statsBytes, sessions.data(), sessBytes);

    PdmCacheHeader hdr{};
    hdr.magic            = kPdmCacheMagic;
    hdr.version          = kPdmCacheVersion;
    hdr.accountHash      = accHash;
    hdr.lastStartIdx     = startIdx;
    hdr.lastEndIdx       = endIdx;
    hdr.statsCount       = static_cast<uint32_t>(recs.size());
    hdr.sessionCount     = static_cast<uint32_t>(sessCount);
    hdr.fullScanComplete = fullScanComplete ? 1u : 0u;
    hdr.checksum         = pdmFnv1a32(payload.data(), payload.size());

    std::error_code ec;
    fs::create_directories("sdmc:/switch/ChrysalisNX/cache", ec);
    {
        std::ofstream f(kPdmCacheTmp, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) return false;
        f.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        if (!payload.empty()) {
            f.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
        }
        f.flush();
        f.close();
        if (f.fail()) {
            fs::remove(kPdmCacheTmp, ec);
            return false;
        }
    }
    ec.clear();
    const bool hadOld = fs::exists(kPdmCachePath, ec) && !ec;
    if (hadOld) {
        ec.clear();
        fs::remove(kPdmCacheBak, ec);
        ec.clear();
        fs::rename(kPdmCachePath, kPdmCacheBak, ec);
    }
    ec.clear();
    fs::rename(kPdmCacheTmp, kPdmCachePath, ec);
    if (ec) {
        if (hadOld) {
            std::error_code rec;
            fs::rename(kPdmCacheBak, kPdmCachePath, rec);
        }
        std::error_code tec;
        fs::remove(kPdmCacheTmp, tec);
        return false;
    }
    if (hadOld) {
        ec.clear();
        fs::remove(kPdmCacheBak, ec);
    }
    if (fullScanComplete) {
        switchu::commitSdCard("pdm-cache");
    }
    return true;
}

const char* weekdayShort(int wday) {
    static constexpr const char* kNames[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    return kNames[(wday >= 0 && wday < 7) ? wday : 0];
}

int parseMonthName(const char* m) {
    static constexpr const char* kM[12] = {
        "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"
    };
    for (int i = 0; i < 12; ++i) {
        if (std::strncmp(m, kM[i], 3) == 0) return i + 1;
    }
    return 0;
}

// Parse RFC 7231 HTTP Date header ("Date: Sat, 26 Dec 2026 11:30:00 GMT") -> UTC POSIX seconds
uint64_t parseHttpDateHeader(const std::string& hdr) {
    size_t p = hdr.find("Date:");
    if (p == std::string::npos) p = hdr.find("date:");
    if (p == std::string::npos) return 0;
    p += 5;
    while (p < hdr.size() && (hdr[p] == ' ' || hdr[p] == '\t')) ++p;
    // Skip weekday "Sat, "
    size_t comma = hdr.find(',', p);
    if (comma != std::string::npos && comma - p <= 5) p = comma + 1;
    while (p < hdr.size() && hdr[p] == ' ') ++p;

    int day = 0, year = 0, hour = 0, min = 0, sec = 0;
    char monStr[8]{};
    if (std::sscanf(hdr.c_str() + p, "%d %3s %d %d:%d:%d", &day, monStr, &year, &hour, &min, &sec) != 6)
        return 0;
    int mon = parseMonthName(monStr);
    if (mon < 1 || mon > 12 || year < 2020 || year > 2099 || day < 1 || day > 31) return 0;

    // Civil-to-days (Howard Hinnant algorithm — exact UTC epoch without timezone/timegm issues)
    int y = year - (mon <= 2 ? 1 : 0);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = static_cast<unsigned>(y - era * 400);
    unsigned doy = (153u * static_cast<unsigned>(mon + (mon > 2 ? -3 : 9)) + 2u) / 5u + static_cast<unsigned>(day) - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    int64_t days = static_cast<int64_t>(era) * 146097LL + static_cast<int64_t>(doe) - 719468LL;
    if (days < 0) return 0;
    return static_cast<uint64_t>(days) * 86400ULL +
           static_cast<uint64_t>(hour) * 3600ULL +
           static_cast<uint64_t>(min) * 60ULL +
           static_cast<uint64_t>(sec);
}
} // namespace

std::string SystemInfo::formatUidHex(const AccountUid& uid) {
    char buf[36]{};
    std::snprintf(buf, sizeof(buf), "%016llX%016llX",
                  static_cast<unsigned long long>(uid.uid[0]),
                  static_cast<unsigned long long>(uid.uid[1]));
    return buf;
}

void SystemInfo::initialize(nxui::GpuDevice& gpu, nxui::Renderer& ren,
                            const std::string& preferredUidHex) {
    m_stop.store(false);
    loadAllProfiles(gpu, ren, preferredUidHex);
    pollHardware(false);
    pollTelemetry();

    // Query Atmosphère version & EmuNAND status once via spl
    if (R_SUCCEEDED(splInitialize())) {
        u64 ver = 0;
        if (R_SUCCEEDED(splGetConfig(static_cast<SplConfigItem>(65000), &ver))) {
            char vbuf[32]{};
            std::snprintf(vbuf, sizeof(vbuf), "%u.%u.%u",
                          static_cast<unsigned>((ver >> 56) & 0xFF),
                          static_cast<unsigned>((ver >> 48) & 0xFF),
                          static_cast<unsigned>((ver >> 40) & 0xFF));
            m_status.atmosphereVersion = vbuf;
        }
        u64 emu = 0;
        if (R_SUCCEEDED(splGetConfig(static_cast<SplConfigItem>(65007), &emu))) {
            m_status.isEmuNand = (emu != 0);
        }
        splExit();
    }

    float br = 0.7f;
    if (R_SUCCEEDED(lblInitialize())) {
        if (R_SUCCEEDED(lblGetCurrentBrightnessSetting(&br))) {
            m_status.brightness = std::clamp(br, 0.05f, 1.0f);
        }
        lblExit();
    }

    // Scan pdm:qry play events asynchronously on worker core so boot is never blocked!
    scanRecentPlayEventsAsync();
}

void SystemInfo::requestStop() {
    {
        std::lock_guard<std::mutex> lk(m_pdmMutex);
        m_stop.store(true);
    }
    m_pdmCv.notify_all();
}

void SystemInfo::shutdown() {
    requestStop();
    if (m_pdmThread.joinable()) m_pdmThread.join();
    m_profileAvatar = nullptr;
    m_accounts.clear();
    m_activeAccountIdx = -1;
}

void SystemInfo::setSleeping(bool sleeping) {
    const bool prev = m_sleeping.load(std::memory_order_relaxed);
    if (prev == sleeping) return;
    {
        std::lock_guard<std::mutex> lk(m_pdmMutex);
        m_sleeping.store(sleeping, std::memory_order_relaxed);
    }
    if (!sleeping && m_wantThermal.load(std::memory_order_relaxed)) {
        m_pdmCv.notify_one();
    }
}

void SystemInfo::update(float dt, bool use24Hour, bool wantThermal) {
    // Mirror wantThermal to background PDM worker so ts sensors are never polled when disabled (M-02).
    if (wantThermal != m_wantThermal.load(std::memory_order_relaxed)) {
        {
            std::lock_guard<std::mutex> lk(m_pdmMutex);
            m_wantThermal.store(wantThermal, std::memory_order_relaxed);
        }
        if (wantThermal) m_pdmCv.notify_one();
    }

    // Mirror latest background-polled SoC/PCB temperatures into status snapshot (lock-free)
    const float soc = m_socTempC.load(std::memory_order_relaxed);
    if (soc > 0.f) m_status.socTempC = static_cast<int>(soc + 0.5f);
    const float pcb = m_pcbTempC.load(std::memory_order_relaxed);
    if (pcb > 0.f) m_status.pcbTempC = static_cast<int>(pcb + 0.5f);

    m_pollTimer += dt;
    if (m_pollTimer >= 1.5f || use24Hour != m_last24h) {
        m_pollTimer = 0.f;
        m_last24h = use24Hour;
        pollHardware(use24Hour);
    }
    m_telemetryTimer += dt;
    if (m_telemetryTimer >= 3.0f) {
        m_telemetryTimer = 0.f;
        m_status.isDocked = (chrysalis::display::cachedLiveOperationMode() == static_cast<int>(AppletOperationMode_Console));
        if (wantThermal) {
            pollTelemetry();
        }
    }
}

void SystemInfo::pollSocTempScoped() {
    float soc = -1.0f;
    float pcb = -1.0f;
    if (R_SUCCEEDED(tsInitialize())) {
        if (hosversionAtLeast(14, 0, 0)) {
            TsSession s1{};
            if (R_SUCCEEDED(tsOpenSession(&s1, TsDeviceCode_LocationInternal))) {
                float t = 0.f;
                if (R_SUCCEEDED(tsSessionGetTemperature(&s1, &t)) && t > 0.f && t < 150.f) {
                    soc = t;
                }
                tsSessionClose(&s1);
            }
            TsSession s2{};
            if (R_SUCCEEDED(tsOpenSession(&s2, TsDeviceCode_LocationExternal))) {
                float t = 0.f;
                if (R_SUCCEEDED(tsSessionGetTemperature(&s2, &t)) && t > 0.f && t < 150.f) {
                    pcb = t;
                }
                tsSessionClose(&s2);
            }
        } else {
            s32 s = 0, p = 0;
            if (R_SUCCEEDED(tsGetTemperatureMilliC(TsLocation_Internal, &s)) && s > 0) {
                soc = static_cast<float>(s) / 1000.0f;
            }
            if (R_SUCCEEDED(tsGetTemperatureMilliC(TsLocation_External, &p)) && p > 0) {
                pcb = static_cast<float>(p) / 1000.0f;
            }
        }
        tsExit();
    }
    m_socTempC.store(soc, std::memory_order_relaxed);
    if (pcb > 0.f) {
        m_pcbTempC.store(pcb, std::memory_order_relaxed);
    }
}

void SystemInfo::pollTelemetry() {
    m_status.isDocked = (chrysalis::display::cachedLiveOperationMode() == static_cast<int>(AppletOperationMode_Console));

    // GPU clock speed in MHz via clkrst (read-only, strictly scoped open-query-close;
    // SoC/PCB temperature is polled exclusively on m_pdmThread via pollSocTempScoped()).
    if (R_SUCCEEDED(clkrstInitialize())) {
        ClkrstSession sess{};
        if (R_SUCCEEDED(clkrstOpenSession(&sess, PcvModuleId_GPU, 3))) {
            u32 hz = 0;
            if (R_SUCCEEDED(clkrstGetClockRate(&sess, &hz))) {
                m_status.gpuMhz = static_cast<int>(hz / 1000000u);
            }
            clkrstCloseSession(&sess);
        }
        clkrstExit();
    }
}

void SystemInfo::pollHardware(bool use24Hour) {
    u32 charge = 100;
    if (R_SUCCEEDED(psmGetBatteryChargePercentage(&charge))) {
        m_status.batteryPercent = std::clamp(static_cast<int>(charge), 0, 100);
    }
    PsmChargerType charger = PsmChargerType_Unconnected;
    if (R_SUCCEEDED(psmGetChargerType(&charger))) {
        m_status.charging = (charger != PsmChargerType_Unconnected);
    }

    NifmInternetConnectionType connType = NifmInternetConnectionType_WiFi;
    u32 wifiStr = 0;
    NifmInternetConnectionStatus connStatus = NifmInternetConnectionStatus_ConnectingUnknown1;
    if (R_SUCCEEDED(nifmGetInternetConnectionStatus(&connType, &wifiStr, &connStatus))) {
        m_status.wifiConnected = (connStatus == NifmInternetConnectionStatus_Connected);
        m_status.wifiStrength = std::clamp(static_cast<int>(wifiStr), 0, 3);
    } else {
        m_status.wifiConnected = false;
        m_status.wifiStrength = 0;
    }

    // Read live Horizon controller style & real Joy-Con / Pro body colors from HID shared memory (0 IPC!)
    {
        auto hidColToHex = [](u32 c, uint32_t fallback) -> uint32_t {
            const uint8_t r = static_cast<uint8_t>(c & 0xFFu);
            const uint8_t g = static_cast<uint8_t>((c >> 8) & 0xFFu);
            const uint8_t b = static_cast<uint8_t>((c >> 16) & 0xFFu);
            const uint8_t a = static_cast<uint8_t>((c >> 24) & 0xFFu);
            if (a == 0u && r == 0u && g == 0u && b == 0u) return fallback;
            return (static_cast<uint32_t>(r) << 24) |
                   (static_cast<uint32_t>(g) << 16) |
                   (static_cast<uint32_t>(b) << 8)  |
                   0xFFu;
        };

        const u32 hhStyle = hidGetNpadStyleSet(HidNpadIdType_Handheld);
        const u32 p1Style = hidGetNpadStyleSet(HidNpadIdType_No1);
        if (hhStyle != 0) {
            m_status.controllerKind = ControllerKind::Handheld;
            HidNpadControllerColor cl{}, cr{};
            if (R_SUCCEEDED(hidGetNpadControllerColorSplit(HidNpadIdType_Handheld, &cl, &cr))) {
                m_status.ctrlColorLeft  = hidColToHex(cl.main, 0x0AB9E6FFu);
                m_status.ctrlColorRight = hidColToHex(cr.main, 0xFF3C28FFu);
            }
        } else if (p1Style & HidNpadStyleTag_NpadJoyDual) {
            m_status.controllerKind = ControllerKind::DualJoyCon;
            HidNpadControllerColor cl{}, cr{};
            if (R_SUCCEEDED(hidGetNpadControllerColorSplit(HidNpadIdType_No1, &cl, &cr))) {
                m_status.ctrlColorLeft  = hidColToHex(cl.main, 0x0AB9E6FFu);
                m_status.ctrlColorRight = hidColToHex(cr.main, 0xFF3C28FFu);
            }
        } else if (p1Style & HidNpadStyleTag_NpadFullKey) {
            m_status.controllerKind = ControllerKind::ProController;
            HidNpadControllerColor cs{};
            if (R_SUCCEEDED(hidGetNpadControllerColorSingle(HidNpadIdType_No1, &cs))) {
                const uint32_t body = hidColToHex(cs.main, 0x4E576AFFu);
                m_status.ctrlColorLeft  = body;
                m_status.ctrlColorRight = body;
            } else {
                m_status.ctrlColorLeft  = 0x4E576AFFu;
                m_status.ctrlColorRight = 0x4E576AFFu;
            }
        } else if (p1Style & (HidNpadStyleTag_NpadJoyLeft | HidNpadStyleTag_NpadJoyRight)) {
            m_status.controllerKind = ControllerKind::SingleJoyCon;
            HidNpadControllerColor cs{};
            if (R_SUCCEEDED(hidGetNpadControllerColorSingle(HidNpadIdType_No1, &cs))) {
                const uint32_t body = hidColToHex(cs.main, 0x0AB9E6FFu);
                m_status.ctrlColorLeft  = body;
                m_status.ctrlColorRight = body;
            }
        }
    }

    const uint64_t nowPosix = chrysalis::clock::nowUtcSec();

    int year = 1970, month = 1, day = 1, hour = 0, minute = 0, second = 0, wday = 0;
    std::tm tmBuf{};
    if (chrysalis::clock::toLocalTm(nowPosix, tmBuf)) {
        year   = tmBuf.tm_year + 1900;
        month  = tmBuf.tm_mon + 1;
        day    = tmBuf.tm_mday;
        hour   = tmBuf.tm_hour;
        minute = tmBuf.tm_min;
        second = tmBuf.tm_sec;
        wday   = tmBuf.tm_wday;
    }

    m_status.localYear   = year;
    m_status.localMonth  = month;
    m_status.localDay    = day;
    m_status.localHour   = hour;
    m_status.localMinute = minute;

    char clk[32]{};
    if (use24Hour) {
        std::snprintf(clk, sizeof(clk), "%02d:%02d", hour, minute);
    } else {
        int hr = hour % 12;
        if (hr == 0) hr = 12;
        const char* ampm = (hour >= 12) ? "PM" : "AM";
        std::snprintf(clk, sizeof(clk), "%d:%02d %s", hr, minute, ampm);
    }
    m_status.clockText = clk;

    char dtBuf[32]{};
    std::snprintf(dtBuf, sizeof(dtBuf), "%02d/%02d/%04d", month, day, year);
    m_status.dateText = dtBuf;

    // Build 7-day labels ending with today (aligned to TRUE local midnight!)
    const uint64_t secsToday = static_cast<uint64_t>(hour) * 3600ULL
                             + static_cast<uint64_t>(minute) * 60ULL
                             + static_cast<uint64_t>(second);
    m_todayMidnightUtc = (nowPosix > secsToday) ? (nowPosix - secsToday) : 0;

    for (int i = 0; i < 7; ++i) {
        int wd = (wday - (6 - i) + 7) % 7;
        m_status.dayLabels[i] = weekdayShort(wd);
    }
}

void SystemInfo::loadAllProfiles(nxui::GpuDevice& gpu, nxui::Renderer& ren,
                                 const std::string& preferredUidHex) {
    m_accounts.clear();
    m_activeAccountIdx = -1;
    m_profileAvatar = nullptr;
    m_profileName = "Player";

    AccountUid list[8]{};
    s32 count = 0;
    if (R_FAILED(accountListAllUsers(list, 8, &count)) || count <= 0) {
        AccountUid single{};
        if (R_SUCCEEDED(accountGetPreselectedUser(&single)) && accountUidIsValid(&single)) {
            list[0] = single;
            count = 1;
        } else if (R_SUCCEEDED(accountGetLastOpenedUser(&single)) && accountUidIsValid(&single)) {
            list[0] = single;
            count = 1;
        }
    }

    AccountUid lastOpened{};
    bool hasLast = (R_SUCCEEDED(accountGetLastOpenedUser(&lastOpened)) && accountUidIsValid(&lastOpened));
    if (!hasLast) {
        hasLast = (R_SUCCEEDED(accountGetPreselectedUser(&lastOpened)) && accountUidIsValid(&lastOpened));
    }

    for (s32 i = 0; i < count; ++i) {
        if (!accountUidIsValid(&list[i])) continue;
        UserAccountInfo acc;
        acc.uid = list[i];
        acc.uidHex = formatUidHex(list[i]);
        acc.nickname = "Player " + std::to_string(i + 1);

        AccountProfile profile{};
        if (R_SUCCEEDED(accountGetProfile(&profile, list[i]))) {
            AccountProfileBase base{};
            AccountUserData udata{};
            if (R_SUCCEEDED(accountProfileGet(&profile, &udata, &base))) {
                base.nickname[sizeof(base.nickname) - 1] = '\0';
                if (base.nickname[0] != '\0') acc.nickname = base.nickname;
            }
            u32 imgSize = 0;
            if (R_SUCCEEDED(accountProfileGetImageSize(&profile, &imgSize)) && imgSize > 0 && imgSize <= 512 * 1024) {
                std::vector<uint8_t> jpeg(imgSize);
                u32 outSize = 0;
                if (R_SUCCEEDED(accountProfileLoadImage(&profile, jpeg.data(), jpeg.size(), &outSize)) && outSize > 0) {
                    auto decoded = img::decodeMemory(jpeg.data(), outSize, 128);
                    if (decoded.valid()) {
                        auto tex = std::make_unique<nxui::Texture>();
                        if (tex->loadFromPixels(gpu, ren, decoded.rgba.data(), decoded.width, decoded.height)) {
                            acc.avatar = std::move(tex);
                        }
                    }
                }
            }
            accountProfileClose(&profile);
        }
        m_accounts.push_back(std::move(acc));
    }

    if (m_accounts.empty()) return;

    int chosen = 0;
    if (!preferredUidHex.empty()) {
        for (int i = 0; i < static_cast<int>(m_accounts.size()); ++i) {
            if (m_accounts[i].uidHex == preferredUidHex) { chosen = i; break; }
        }
    } else if (hasLast) {
        for (int i = 0; i < static_cast<int>(m_accounts.size()); ++i) {
            if (m_accounts[i].uid.uid[0] == lastOpened.uid[0] &&
                m_accounts[i].uid.uid[1] == lastOpened.uid[1]) {
                chosen = i;
                break;
            }
        }
    }
    setActiveAccount(chosen);
}

AccountUid SystemInfo::activeAccountUid() const {
    if (m_activeAccountIdx >= 0 && m_activeAccountIdx < static_cast<int>(m_accounts.size()))
        return m_accounts[m_activeAccountIdx].uid;
    return AccountUid{};
}

std::string SystemInfo::activeAccountUidHex() const {
    if (m_activeAccountIdx >= 0 && m_activeAccountIdx < static_cast<int>(m_accounts.size()))
        return m_accounts[m_activeAccountIdx].uidHex;
    return {};
}

void SystemInfo::setActiveAccount(int idx) {
    if (idx < 0 || idx >= static_cast<int>(m_accounts.size())) return;
    m_activeAccountIdx = idx;
    m_profileName = m_accounts[idx].nickname;
    m_profileAvatar = (m_accounts[idx].avatar && m_accounts[idx].avatar->valid())
                    ? m_accounts[idx].avatar.get() : nullptr;
}

void SystemInfo::setActiveAccountByHex(const std::string& uidHex) {
    for (int i = 0; i < static_cast<int>(m_accounts.size()); ++i) {
        if (m_accounts[i].uidHex == uidHex) {
            setActiveAccount(i);
            return;
        }
    }
}

void SystemInfo::scanRecentPlayEventsAsync() {
    if (m_pdmThread.joinable()) {
        {
            std::lock_guard<std::mutex> lk(m_pdmMutex);
            m_stop.store(true);
        }
        m_pdmCv.notify_all();
        m_pdmThread.join();
    }
    {
        std::lock_guard<std::mutex> lk(m_pdmMutex);
        m_stop.store(false);
    }
    const uint64_t midnight = m_todayMidnightUtc;
    std::vector<AccountUid> accUids;
    accUids.reserve(m_accounts.size());
    for (const auto& a : m_accounts) {
        if (accountUidIsValid(&a.uid)) accUids.push_back(a.uid);
    }
    const uint64_t accHash = computeAccountSetHash(accUids);

    m_pdmThread = std::thread([this, midnight, accHash, accUids = std::move(accUids)]() {
        moveToWorkerCores();

        // Only poll ts thermal sensors when explicitly requested (wantThermal && !sleeping) (M-02).
        auto nextTempPoll = std::chrono::steady_clock::now();
        auto thermalActive = [&]() -> bool {
            return m_wantThermal.load(std::memory_order_relaxed) &&
                   !m_sleeping.load(std::memory_order_relaxed);
        };
        auto maybePollTemp = [&]() {
            if (!thermalActive()) return;
            const auto now = std::chrono::steady_clock::now();
            if (now >= nextTempPoll) {
                pollSocTempScoped();
                nextTempPoll = now + std::chrono::seconds(3);
            }
        };

        auto queryOneTitle = [&](uint64_t tid, bool allowAccountFallback) -> GameActivityStats {
            GameActivityStats gs{};
            gs.titleId = tid;
            if (tid != 0 && !m_stop.load()) {
                PdmPlayStatistics st{};
                // Pass flag=true on [10.0.0+] (strict superset of flag=false: includes Policy_All + Unknown3).
                // Only fall back to flag=false if flag=true fails (pre-10.0.0), avoiding duplicate 1s NAND scans!
                Result rc = pdmqryQueryPlayStatisticsByApplicationId(tid, true, &st);
                if (m_stop.load()) return gs;
                if (R_FAILED(rc)) {
                    PdmPlayStatistics st2{};
                    if (R_SUCCEEDED(pdmqryQueryPlayStatisticsByApplicationId(tid, false, &st2))) {
                        st = st2;
                        rc = 0;
                    }
                }
                if (m_stop.load()) return gs;
                // Account-level fallback ONLY when allowed and system-wide query returned 0/error.
                if (allowAccountFallback && (R_FAILED(rc) || (st.playtime == 0 && st.total_launches == 0))) {
                    PdmPlayStatistics sumAcc{};
                    bool anyAccOk = false;
                    for (const AccountUid& uid : accUids) {
                        if (m_stop.load()) return gs;
                        PdmPlayStatistics st3{};
                        Result arc = pdmqryQueryPlayStatisticsByApplicationIdAndUserAccountId(tid, uid, true, &st3);
                        if (m_stop.load()) return gs;
                        if (R_FAILED(arc)) {
                            PdmPlayStatistics st4{};
                            if (R_SUCCEEDED(pdmqryQueryPlayStatisticsByApplicationIdAndUserAccountId(tid, uid, false, &st4))) {
                                st3 = st4;
                                arc = 0;
                            }
                        }
                        if (R_SUCCEEDED(arc) && (st3.playtime > 0 || st3.total_launches > 0)) {
                            anyAccOk = true;
                            sumAcc.playtime += st3.playtime;
                            sumAcc.total_launches += st3.total_launches;
                            const u64 f3 = st3.first_timestamp_user ? st3.first_timestamp_user : st3.first_timestamp_network;
                            const u64 l3 = st3.last_timestamp_user  ? st3.last_timestamp_user  : st3.last_timestamp_network;
                            if (f3 > 0 && (sumAcc.first_timestamp_user == 0 || f3 < sumAcc.first_timestamp_user))
                                sumAcc.first_timestamp_user = f3;
                            if (l3 > sumAcc.last_timestamp_user)
                                sumAcc.last_timestamp_user = l3;
                        }
                    }
                    if (anyAccOk) {
                        st = sumAcc;
                        rc = 0;
                    }
                }
                if (R_SUCCEEDED(rc)) {
                    gs.totalPlaySec     = st.playtime / kNsPerSec;
                    gs.timesPlayed      = st.total_launches;
                    gs.avgPlaySec       = (st.total_launches > 0) ? (gs.totalPlaySec / st.total_launches) : 0;
                    gs.firstPlayedPosix = st.first_timestamp_user ? st.first_timestamp_user : st.first_timestamp_network;
                    gs.lastPlayedPosix  = st.last_timestamp_user  ? st.last_timestamp_user  : st.last_timestamp_network;
                    gs.hasData          = (gs.totalPlaySec > 0 || gs.timesPlayed > 0);
                }
            }
            return gs;
        };

        auto formatLocalYmd = [](uint64_t utcSec) -> std::string {
            if (utcSec == 0) return {};
            std::tm tmBuf{};
            if (!chrysalis::clock::toLocalTm(utcSec, tmBuf)) return {};
            char buf[40]{};
            std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
                          tmBuf.tm_year + 1900, tmBuf.tm_mon + 1, tmBuf.tm_mday);
            return std::string(buf);
        };

        auto computeLast7Ymd = [&](uint64_t fallbackMidUtc) -> std::array<std::string, 7> {
            std::array<std::string, 7> keys{};
            uint64_t baseMid = fallbackMidUtc;
            const uint64_t nowUtc = chrysalis::clock::nowUtcSec();
            if (nowUtc > 6ULL * kSecPerDay) {
                std::tm tmNow{};
                if (chrysalis::clock::toLocalTm(nowUtc, tmNow)) {
                    const uint64_t secsToday = static_cast<uint64_t>(tmNow.tm_hour) * 3600ULL
                                             + static_cast<uint64_t>(tmNow.tm_min) * 60ULL
                                             + static_cast<uint64_t>(tmNow.tm_sec);
                    if (nowUtc > secsToday) baseMid = nowUtc - secsToday;
                }
            }
            if (baseMid <= 6ULL * kSecPerDay) baseMid = nowUtc;
            for (int d = 0; d < 7; ++d) {
                const uint64_t daysAgo = static_cast<uint64_t>(6 - d);
                const uint64_t sampleUtc = (baseMid > daysAgo * kSecPerDay)
                    ? (baseMid - daysAgo * kSecPerDay + 43200ULL) // Noon of that local day
                    : 0ULL;
                keys[d] = formatLocalYmd(sampleUtc);
            }
            return keys;
        };

        auto loadTicoStore = [](std::unordered_map<std::string, TicoPlayRecord>& outMap) {
            outMap.clear();
            auto tryFile = [&](const char* path) -> bool {
                std::ifstream ifs(path);
                if (!ifs.is_open()) return false;
                try {
                    nlohmann::json j = nlohmann::json::parse(ifs, nullptr, false);
                    if (j.is_discarded() || !j.is_object()) return false;
                    auto it = j.find("games");
                    if (it == j.end() || !it->is_object()) return true;
                    size_t count = 0;
                    for (auto git = it->begin(); git != it->end() && count < 4096u; ++git) {
                        if (!git.value().is_object()) continue;
                        const std::string& k = git.key();
                        if (k.rfind("tico:", 0) != 0) continue;
                        const auto& o = git.value();
                        TicoPlayRecord rec{};
                        rec.totalPlaySec     = o.value("total_sec", 0ULL);
                        rec.timesPlayed      = o.value("plays", 0u);
                        rec.firstPlayedPosix = o.value("first_utc", 0ULL);
                        rec.lastPlayedPosix  = o.value("last_utc", 0ULL);
                        if (auto dit = o.find("days"); dit != o.end() && dit->is_object()) {
                            size_t dcnt = 0;
                            for (auto di = dit->begin(); di != dit->end() && dcnt < 30u; ++di) {
                                if (di.value().is_number_unsigned() || di.value().is_number_integer()) {
                                    const int64_t v = di.value().get<int64_t>();
                                    if (v > 0 && di.key().size() == 10u) {
                                        rec.dailySec[di.key()] = static_cast<uint64_t>(v);
                                        ++dcnt;
                                    }
                                }
                            }
                        }
                        if (rec.totalPlaySec > 0 || rec.timesPlayed > 0) {
                            outMap.emplace(k, std::move(rec));
                            ++count;
                        }
                    }
                    return true;
                } catch (...) {
                    return false;
                }
            };
            if (!tryFile(kTicoPlaytimePath)) {
                tryFile(kTicoPlaytimeBak);
            }
        };

        auto saveTicoStore = [](std::unordered_map<std::string, TicoPlayRecord>& store) -> bool {
            nlohmann::json root = nlohmann::json::object();
            root["version"] = 1;
            nlohmann::json games = nlohmann::json::object();
            for (auto& [k, rec] : store) {
                if (rec.totalPlaySec == 0 && rec.timesPlayed == 0) continue;
                // Keep at most the 14 newest calendar days per ROM so the file stays compact forever.
                if (rec.dailySec.size() > 14u) {
                    std::vector<std::string> dates;
                    dates.reserve(rec.dailySec.size());
                    for (const auto& [d, _] : rec.dailySec) dates.push_back(d);
                    std::sort(dates.begin(), dates.end(), std::greater<std::string>());
                    for (size_t i = 14u; i < dates.size(); ++i) rec.dailySec.erase(dates[i]);
                }
                nlohmann::json o = nlohmann::json::object();
                o["total_sec"] = rec.totalPlaySec;
                o["plays"]     = rec.timesPlayed;
                o["first_utc"] = rec.firstPlayedPosix;
                o["last_utc"]  = rec.lastPlayedPosix;
                if (!rec.dailySec.empty()) {
                    nlohmann::json dm = nlohmann::json::object();
                    for (const auto& [d, sec] : rec.dailySec) {
                        if (sec > 0) dm[d] = sec;
                    }
                    if (!dm.empty()) o["days"] = std::move(dm);
                }
                games[k] = std::move(o);
            }
            root["games"] = std::move(games);

            std::error_code ec;
            fs::create_directories("sdmc:/switch/ChrysalisNX", ec);
            const std::string payload = root.dump(2) + "\n";
            bool writeOk = false;
            if (FILE* f = std::fopen(kTicoPlaytimeTmp, "wb")) {
                const size_t wr = std::fwrite(payload.data(), 1, payload.size(), f);
                const int fl = std::fflush(f);
                const int err = std::ferror(f);
                const int cl = std::fclose(f);
                writeOk = (wr == payload.size() && fl == 0 && err == 0 && cl == 0);
            }
            if (!writeOk) {
                ec.clear();
                fs::remove(kTicoPlaytimeTmp, ec);
                return false;
            }
            ec.clear();
            const bool hadExisting = fs::exists(kTicoPlaytimePath, ec) && !ec;
            if (hadExisting) {
                ec.clear();
                fs::remove(kTicoPlaytimeBak, ec);
                ec.clear();
                fs::rename(kTicoPlaytimePath, kTicoPlaytimeBak, ec);
            }
            ec.clear();
            fs::rename(kTicoPlaytimeTmp, kTicoPlaytimePath, ec);
            if (ec) {
                if (hadExisting) {
                    std::error_code recEc;
                    fs::rename(kTicoPlaytimeBak, kTicoPlaytimePath, recEc);
                }
                std::error_code rmEc;
                fs::remove(kTicoPlaytimeTmp, rmEc);
                return false;
            }
            switchu::commitSdCard("tico-playtime");
            return true;
        };

        std::unordered_map<std::string, TicoPlayRecord> ticoStore;
        bool ticoStoreLoaded = false;

        auto syncTicoPlaytime = [&](bool initialLoad, bool allowDuringStop = false) {
            if (!allowDuringStop && m_stop.load()) return;
            if (!ticoStoreLoaded) {
                loadTicoStore(ticoStore);
                ticoStoreLoaded = true;
            }

            bool dirty = false;
            bool consumedAnyFile = false;

            auto parsePendingFile = [&](const char* path) {
                std::ifstream ifs(path);
                if (!ifs.is_open()) return;
                consumedAnyFile = true;
                std::string line;
                while (std::getline(ifs, line)) {
                    while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
                        line.pop_back();
                    if (line.empty()) continue;
                    // Format: key \t startUtc \t endUtc \t elapsedSec \t isNewSession
                    const size_t t1 = line.find('\t');
                    if (t1 == std::string::npos) continue;
                    const size_t t2 = line.find('\t', t1 + 1);
                    if (t2 == std::string::npos) continue;
                    const size_t t3 = line.find('\t', t2 + 1);
                    if (t3 == std::string::npos) continue;
                    const size_t t4 = line.find('\t', t3 + 1);
                    if (t4 == std::string::npos) continue;

                    const std::string key = line.substr(0, t1);
                    if (key.rfind("tico:", 0) != 0) continue;
                    uint64_t startUtc = 0, endUtc = 0, elapsedSec = 0;
                    int isNewSess = 0;
                    try {
                        startUtc   = std::stoull(line.substr(t1 + 1, t2 - t1 - 1));
                        endUtc     = std::stoull(line.substr(t2 + 1, t3 - t2 - 1));
                        elapsedSec = std::stoull(line.substr(t3 + 1, t4 - t3 - 1));
                        isNewSess  = std::stoi(line.substr(t4 + 1));
                    } catch (...) {
                        continue;
                    }
                    if (elapsedSec > 86400ULL) elapsedSec = 0;
                    auto& rec = ticoStore[key];
                    rec.totalPlaySec += elapsedSec;
                    if (isNewSess != 0 || rec.timesPlayed == 0) {
                        rec.timesPlayed += 1u;
                    }
                    const uint64_t stampStart = (startUtc > 0) ? startUtc : endUtc;
                    const uint64_t stampEnd   = (endUtc > 0) ? endUtc : startUtc;
                    if (stampStart > 0 && (rec.firstPlayedPosix == 0 || stampStart < rec.firstPlayedPosix)) {
                        rec.firstPlayedPosix = stampStart;
                    }
                    if (stampEnd > rec.lastPlayedPosix) {
                        rec.lastPlayedPosix = stampEnd;
                    }
                    if (elapsedSec > 0) {
                        const uint64_t dayUtc = (stampEnd > 0) ? stampEnd : chrysalis::clock::nowUtcSec();
                        const std::string ymd = formatLocalYmd(dayUtc);
                        if (ymd.size() == 10u) {
                            rec.dailySec[ymd] += elapsedSec;
                        }
                    }
                    dirty = true;
                }
            };

            // 1. Recover any leftover .consuming journal from an interrupted prior run
            {
                std::error_code ec;
                if (fs::exists(kTicoPendingConsume, ec) && !ec) {
                    parsePendingFile(kTicoPendingConsume);
                }
            }
            // 2. Atomically rename daemon's pending log to .consuming so concurrent appends are never lost
            {
                std::error_code ec;
                if (fs::exists(kTicoPendingLog, ec) && !ec) {
                    ec.clear();
                    fs::remove(kTicoPendingConsume, ec);
                    ec.clear();
                    fs::rename(kTicoPendingLog, kTicoPendingConsume, ec);
                    if (!ec) {
                        parsePendingFile(kTicoPendingConsume);
                    }
                }
            }
            // 3. Apply any standalone-NRO launch-only records queued from UI thread
            std::deque<std::pair<std::string, uint64_t>> manualLaunches;
            {
                std::lock_guard<std::mutex> lk(m_pdmMutex);
                manualLaunches.swap(m_ticoManualLaunches);
                m_ticoRefreshPending = false;
            }
            for (const auto& [k, nowUtc] : manualLaunches) {
                if (k.rfind("tico:", 0) != 0) continue;
                auto& rec = ticoStore[k];
                rec.timesPlayed += 1u;
                if (nowUtc > 0) {
                    if (rec.firstPlayedPosix == 0 || nowUtc < rec.firstPlayedPosix)
                        rec.firstPlayedPosix = nowUtc;
                    if (nowUtc > rec.lastPlayedPosix)
                        rec.lastPlayedPosix = nowUtc;
                }
                dirty = true;
            }

            if (dirty) {
                if (saveTicoStore(ticoStore)) {
                    std::error_code ec;
                    fs::remove(kTicoPendingConsume, ec);
                }
            } else if (consumedAnyFile) {
                std::error_code ec;
                fs::remove(kTicoPendingConsume, ec);
            }

            if (initialLoad || dirty) {
                const auto last7 = computeLast7Ymd(midnight);
                std::unordered_map<std::string, std::array<float, 7>> dailyByKey;
                std::array<float, 7> dailyTot{};
                dailyByKey.reserve(ticoStore.size() * 2 + 1);
                for (const auto& [k, rec] : ticoStore) {
                    std::array<float, 7> hrs{};
                    bool anyDay = false;
                    for (int d = 0; d < 7; ++d) {
                        if (last7[d].empty()) continue;
                        auto dit = rec.dailySec.find(last7[d]);
                        if (dit != rec.dailySec.end() && dit->second > 0) {
                            const float h = static_cast<float>(dit->second) / 3600.f;
                            hrs[d] = h;
                            dailyTot[d] += h;
                            anyDay = true;
                        }
                    }
                    if (anyDay) dailyByKey.emplace(k, hrs);
                }
                {
                    std::lock_guard<std::mutex> lk(m_pdmMutex);
                    m_ticoStats = ticoStore;
                    m_ticoDailyHours = std::move(dailyByKey);
                    m_ticoDailyTotal = dailyTot;
                }
                m_statsRevision.fetch_add(1, std::memory_order_relaxed);
            }
        };

        auto drainPriority = [&]() {
            while (!m_stop.load()) {
                bool wantTico = false;
                uint64_t tid = 0;
                {
                    std::lock_guard<std::mutex> lk(m_pdmMutex);
                    if (m_ticoRefreshPending || !m_ticoManualLaunches.empty()) {
                        wantTico = true;
                    } else if (!m_pdmPriorityQueue.empty()) {
                        tid = m_pdmPriorityQueue.front();
                        m_pdmPriorityQueue.pop_front();
                        if (m_statsCache.find(tid) != m_statsCache.end()) continue;
                    } else {
                        break;
                    }
                }
                if (wantTico) {
                    syncTicoPlaytime(false);
                    continue;
                }
                GameActivityStats gs = queryOneTitle(tid, true);
                if (m_stop.load()) break;
                {
                    std::lock_guard<std::mutex> lk(m_pdmMutex);
                    auto dit = m_dailyByTid.find(tid);
                    if (dit != m_dailyByTid.end()) {
                        gs.dailyHours = dit->second;
                        for (float h : gs.dailyHours) if (h > 0.001f) gs.hasData = true;
                    }
                    m_statsCache[tid] = gs;
                }
                m_statsRevision.fetch_add(1, std::memory_order_relaxed);
                maybePollTemp();
            }
        };

        auto publishDaily = [&](const std::vector<PdmPlaySession>& sessions) {
            std::unordered_map<uint64_t, std::array<float, 7>> dailyByTid;
            std::array<float, 7> dailyTotal{};
            bucketSessions(sessions, midnight, dailyByTid, dailyTotal);
            {
                std::lock_guard<std::mutex> lk(m_pdmMutex);
                m_dailyByTid = std::move(dailyByTid);
                m_dailyTotal = dailyTotal;
                for (auto& [tid, gs] : m_statsCache) {
                    auto dit = m_dailyByTid.find(tid);
                    if (dit != m_dailyByTid.end()) {
                        gs.dailyHours = dit->second;
                        for (float h : gs.dailyHours) if (h > 0.001f) gs.hasData = true;
                    } else {
                        gs.dailyHours = {};
                    }
                }
                m_eventsScanned = true;
            }
            m_statsRevision.fetch_add(1, std::memory_order_relaxed);
        };

        // 0a. Load persisted Tico retro ROM playtime & consume any daemon-flushed session deltas (~1 ms)
        syncTicoPlaytime(true);

        // 0. Load persisted PDM stats cache (~3-5 ms) so HOME opens with instant playtime & MostPlayed (H-01).
        int32_t cachedStartIdx = 0;
        int32_t cachedEndIdx   = 0;
        bool cachedFullScan    = false;
        std::unordered_map<uint64_t, GameActivityStats> loadedStats;
        std::vector<PdmPlaySession> recentSessions;
        const bool cacheLoaded = loadPdmCache(accHash, cachedStartIdx, cachedEndIdx, cachedFullScan,
                                              loadedStats, recentSessions);
        if (cacheLoaded && !m_stop.load()) {
            pruneAndDedupeSessions(recentSessions, midnight);
            std::unordered_map<uint64_t, std::array<float, 7>> dailyByTid;
            std::array<float, 7> dailyTotal{};
            bucketSessions(recentSessions, midnight, dailyByTid, dailyTotal);
            {
                std::lock_guard<std::mutex> lk(m_pdmMutex);
                m_dailyByTid = std::move(dailyByTid);
                m_dailyTotal = dailyTotal;
                for (auto& [tid, gs] : loadedStats) {
                    auto dit = m_dailyByTid.find(tid);
                    if (dit != m_dailyByTid.end()) {
                        gs.dailyHours = dit->second;
                        for (float h : gs.dailyHours) if (h > 0.001f) gs.hasData = true;
                    }
                    m_statsCache[tid] = gs;
                }
                m_eventsScanned = true;
            }
            m_statsRevision.fetch_add(1, std::memory_order_relaxed);
        }

        // Probe current pdm:qry event range (~1 ms IPC) to determine if incremental delta suffices!
        s32 curStartIdx = 0, curEndIdx = 0;
        bool curRangeOk = false;
        if (!m_stop.load()) {
            s32 totalEntries = 0;
            if (R_SUCCEEDED(pdmqryGetAvailablePlayEventRange(&totalEntries, &curStartIdx, &curEndIdx)) &&
                curEndIdx >= curStartIdx) {
                curRangeOk = true;
            }
        }

        const bool canUseIncremental = (cacheLoaded && cachedFullScan && curRangeOk &&
                                        curEndIdx >= cachedEndIdx && curStartIdx <= cachedEndIdx);

        if (canUseIncremental && !m_stop.load()) {
            // Fast path: 0 IPCs when unchanged, or 1 delta chunk + stats ONLY for newly played titles!
            if (curEndIdx > cachedEndIdx) {
                static constexpr s32 kChunk = 256;
                std::vector<PdmAppletEvent> buf(kChunk);
                std::unordered_map<uint64_t, uint64_t> activeStart;
                std::set<uint64_t> dirtyTids;
                // Start slightly before cachedEndIdx so a Launch/InFocus before the boundary pairs cleanly.
                s32 index = std::max<s32>(curStartIdx, cachedEndIdx - 32);
                bool usePolicy3 = true;
                for (int iter = 0; iter < 16 && !m_stop.load(); ++iter) {
                    drainPriority();
                    maybePollTemp();
                    s32 outCount = 0;
                    Result rc = pdmqryQueryAppletEvent(index, usePolicy3, buf.data(), kChunk, &outCount);
                    if (R_FAILED(rc) && usePolicy3 && iter == 0) {
                        usePolicy3 = false;
                        rc = pdmqryQueryAppletEvent(index, false, buf.data(), kChunk, &outCount);
                    }
                    if (R_FAILED(rc) || outCount <= 0) break;

                    for (s32 i = 0; i < outCount; ++i) {
                        const auto& ev = buf[i];
                        if (ev.program_id == 0) continue;
                        if (static_cast<s32>(ev.entry_index) >= cachedEndIdx) {
                            dirtyTids.insert(ev.program_id);
                        }
                        const uint64_t ts = ev.timestamp_user ? ev.timestamp_user : ev.timestamp_network;
                        if (ts == 0) continue;
                        if (ev.event_type == PdmAppletEventType_Launch ||
                            ev.event_type == PdmAppletEventType_InFocus) {
                            activeStart[ev.program_id] = ts;
                        } else if (ev.event_type == PdmAppletEventType_OutOfFocus ||
                                   ev.event_type == PdmAppletEventType_OutOfFocus4 ||
                                   ev.event_type == PdmAppletEventType_Exit ||
                                   ev.event_type == PdmAppletEventType_Exit5 ||
                                   ev.event_type == PdmAppletEventType_Exit6) {
                            auto it = activeStart.find(ev.program_id);
                            if (it != activeStart.end()) {
                                const uint64_t t0 = it->second;
                                activeStart.erase(it);
                                if (ts > t0 && (ts - t0) < 16 * 3600ULL) {
                                    recentSessions.push_back(PdmPlaySession{ev.program_id, t0, ts});
                                }
                            }
                        }
                    }
                    const s32 nextIdx = static_cast<s32>(buf[outCount - 1].entry_index) + 1;
                    if (nextIdx <= index || outCount < kChunk) break;
                    index = nextIdx;
                }

                if (!m_stop.load()) {
                    pruneAndDedupeSessions(recentSessions, midnight);
                    publishDaily(recentSessions);
                    for (uint64_t tid : dirtyTids) {
                        if (m_stop.load()) break;
                        drainPriority();
                        maybePollTemp();
                        GameActivityStats gs = queryOneTitle(tid, true);
                        if (m_stop.load()) break;
                        {
                            std::lock_guard<std::mutex> lk(m_pdmMutex);
                            auto dit = m_dailyByTid.find(tid);
                            if (dit != m_dailyByTid.end()) {
                                gs.dailyHours = dit->second;
                                for (float h : gs.dailyHours) if (h > 0.001f) gs.hasData = true;
                            }
                            m_statsCache[tid] = gs;
                        }
                        m_statsRevision.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (!m_stop.load()) {
                        std::unordered_map<uint64_t, GameActivityStats> snapStats;
                        {
                            std::lock_guard<std::mutex> lk(m_pdmMutex);
                            snapStats = m_statsCache;
                        }
                        savePdmCache(accHash, curStartIdx, curEndIdx, true, snapStats, recentSessions);
                    }
                }
            }
        } else if (!m_stop.load()) {
            // Cold / first-time / reset full scan.
            // Replace 8x50ms uninterruptible sleep_for with a single CV wait_for that wakes immediately on stop! (H-01)
            {
                const auto settleDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
                while (!m_stop.load()) {
                    drainPriority();
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= settleDeadline) break;
                    std::unique_lock<std::mutex> lk(m_pdmMutex);
                    m_pdmCv.wait_until(lk, settleDeadline, [&] {
                        return m_stop.load() || !m_pdmPriorityQueue.empty();
                    });
                }
            }

            // 1. Discover FULL lifetime Title ID set (installed apps + account play history + applet events)
            std::set<uint64_t> allTids;
            std::unordered_set<uint64_t> playedTids;
            std::unordered_set<uint64_t> dirtyColdTids;

            // 1a. All installed Switch applications via already-open ns session
            if (!m_stop.load()) {
                constexpr s32 kNsChunk = 32;
                NsApplicationRecord records[kNsChunk]{};
                s32 offset = 0;
                while (!m_stop.load() && offset < 1024) {
                    s32 count = 0;
                    if (R_FAILED(nsListApplicationRecord(records, kNsChunk, offset, &count)) || count <= 0) break;
                    for (s32 i = 0; i < count; ++i) {
                        if (records[i].application_id != 0) allTids.insert(records[i].application_id);
                    }
                    offset += count;
                    if (count < kNsChunk) break;
                }
            }
            drainPriority();

            // 1b. Per-account recently played applications via pdm:qry (also seeds playedTids)
            if (!m_stop.load()) {
                std::vector<u64> recentIds(256);
                for (const AccountUid& uid : accUids) {
                    if (m_stop.load()) break;
                    drainPriority();
                    s32 got = 0;
                    Result rc = pdmqryQueryRecentlyPlayedApplication(uid, true, recentIds.data(),
                                                                     static_cast<s32>(recentIds.size()), &got);
                    if (R_FAILED(rc) || got <= 0) {
                        got = 0;
                        rc = pdmqryQueryRecentlyPlayedApplication(uid, false, recentIds.data(),
                                                                  static_cast<s32>(recentIds.size()), &got);
                    }
                    if (R_SUCCEEDED(rc) && got > 0) {
                        for (s32 i = 0; i < got; ++i) {
                            if (recentIds[i] != 0) {
                                allTids.insert(recentIds[i]);
                                playedTids.insert(recentIds[i]);
                            }
                        }
                    }
                }
            }

            // 1c. Fast 7-day recent play-event scan (backwards-probed window -> typically 1-2 chunks, <200 ms!).
            // Never stall Activity Log behind 80 chunks of multi-year history!
            if (midnight != 0 && !m_stop.load()) {
                const uint64_t keepAfter = (midnight > 8 * kSecPerDay) ? (midnight - 8 * kSecPerDay) : 0;
                static constexpr s32 kChunk = 256;
                std::vector<PdmAppletEvent> buf(kChunk);
                std::unordered_map<uint64_t, uint64_t> activeStart;
                recentSessions.clear();

                bool usePolicy3 = true;
                s32 recentStart = 0;
                if (curRangeOk && curEndIdx > curStartIdx) {
                    recentStart = std::max<s32>(curStartIdx, curEndIdx - 4096);
                    static constexpr s32 kProbeSteps[4] = {512, 1024, 2048, 4096};
                    for (s32 step : kProbeSteps) {
                        if (m_stop.load()) break;
                        const s32 probe = std::max<s32>(curStartIdx, curEndIdx - step);
                        PdmAppletEvent firstEv{};
                        s32 got = 0;
                        Result prc = pdmqryQueryAppletEvent(probe, usePolicy3, &firstEv, 1, &got);
                        if (R_FAILED(prc) && usePolicy3) {
                            usePolicy3 = false;
                            prc = pdmqryQueryAppletEvent(probe, false, &firstEv, 1, &got);
                        }
                        recentStart = probe;
                        if (R_FAILED(prc) || got <= 0 || probe <= curStartIdx) break;
                        const uint64_t ts = firstEv.timestamp_user ? firstEv.timestamp_user : firstEv.timestamp_network;
                        if (ts > 0 && ts < keepAfter) break; // Window already covers full 8 days!
                    }
                }

                s32 index = recentStart;
                for (int iter = 0; iter < 16 && !m_stop.load(); ++iter) {
                    drainPriority();
                    maybePollTemp();
                    s32 outCount = 0;
                    Result rc = pdmqryQueryAppletEvent(index, usePolicy3, buf.data(), kChunk, &outCount);
                    if (R_FAILED(rc) && usePolicy3 && iter == 0) {
                        usePolicy3 = false;
                        rc = pdmqryQueryAppletEvent(index, false, buf.data(), kChunk, &outCount);
                    }
                    if (R_FAILED(rc) || outCount <= 0) break;

                    for (s32 i = 0; i < outCount; ++i) {
                        const auto& ev = buf[i];
                        if (ev.program_id == 0) continue;
                        allTids.insert(ev.program_id);
                        playedTids.insert(ev.program_id);
                        if (cacheLoaded && (!curRangeOk || static_cast<s32>(ev.entry_index) >= cachedEndIdx)) {
                            dirtyColdTids.insert(ev.program_id);
                        }
                        uint64_t ts = ev.timestamp_user ? ev.timestamp_user : ev.timestamp_network;
                        if (ts == 0) continue;

                        if (ev.event_type == PdmAppletEventType_Launch ||
                            ev.event_type == PdmAppletEventType_InFocus) {
                            activeStart[ev.program_id] = ts;
                        } else if (ev.event_type == PdmAppletEventType_OutOfFocus ||
                                   ev.event_type == PdmAppletEventType_OutOfFocus4 ||
                                   ev.event_type == PdmAppletEventType_Exit ||
                                   ev.event_type == PdmAppletEventType_Exit5 ||
                                   ev.event_type == PdmAppletEventType_Exit6) {
                            auto it = activeStart.find(ev.program_id);
                            if (it != activeStart.end()) {
                                const uint64_t t0 = it->second;
                                activeStart.erase(it);
                                if (ts > t0 && (ts - t0) < 16 * 3600ULL && ts >= keepAfter) {
                                    recentSessions.push_back(PdmPlaySession{ev.program_id, t0, ts});
                                }
                            }
                        }
                    }
                    const s32 nextIdx = static_cast<s32>(buf[outCount - 1].entry_index) + 1;
                    if (nextIdx <= index || outCount < kChunk) break;
                    index = nextIdx;
                }

                // Publish 7-day Activity Log IMMEDIATELY!
                if (!m_stop.load()) {
                    pruneAndDedupeSessions(recentSessions, midnight);
                    publishDaily(recentSessions);
                }
            }

            // 1d. Fast batch filter via pdmqryQueryLastPlayTime (32 titles per IPC!)
            // Identifies played vs never-launched titles in ~0.5s total so unplayed titles never burn 1-4s each.
            std::unordered_set<uint64_t> confirmedUnplayed;
            if (!allTids.empty() && !m_stop.load()) {
                std::vector<u64> allVec(allTids.begin(), allTids.end());
                constexpr size_t kBatch = 32;
                std::vector<PdmLastPlayTime> lpt(kBatch);
                bool lptPolicy3 = true;
                for (size_t off = 0; off < allVec.size() && !m_stop.load(); off += kBatch) {
                    drainPriority();
                    const s32 cnt = static_cast<s32>(std::min(kBatch, allVec.size() - off));
                    s32 got = 0;
                    Result lrc = pdmqryQueryLastPlayTime(lptPolicy3, lpt.data(), allVec.data() + off, cnt, &got);
                    if (R_FAILED(lrc) && lptPolicy3) {
                        lptPolicy3 = false;
                        lrc = pdmqryQueryLastPlayTime(false, lpt.data(), allVec.data() + off, cnt, &got);
                    }
                    if (R_SUCCEEDED(lrc) && got > 0) {
                        std::unordered_set<uint64_t> chunkPlayed;
                        for (s32 i = 0; i < got; ++i) {
                            const auto& pt = lpt[static_cast<size_t>(i)];
                            if (pt.application_id == 0) continue;
                            if (pt.flag != 0 || pt.timestamp_user != 0 || pt.timestamp_network != 0) {
                                playedTids.insert(pt.application_id);
                                chunkPlayed.insert(pt.application_id);
                            }
                        }
                        for (s32 i = 0; i < cnt; ++i) {
                            const uint64_t tid = allVec[off + static_cast<size_t>(i)];
                            if (!chunkPlayed.count(tid) && !playedTids.count(tid)) {
                                confirmedUnplayed.insert(tid);
                            }
                        }
                    }
                }
                // Populate confirmed-unplayed titles into cache immediately (0 extra pdm IPCs!).
                if (!confirmedUnplayed.empty() && !m_stop.load()) {
                    std::lock_guard<std::mutex> lk(m_pdmMutex);
                    for (uint64_t tid : confirmedUnplayed) {
                        if (m_statsCache.find(tid) == m_statsCache.end()) {
                            GameActivityStats gs{};
                            gs.titleId = tid;
                            m_statsCache[tid] = gs;
                        }
                    }
                }
            }

            // Order played titles first so MostPlayed / Activity populates immediately.
            std::vector<uint64_t> backgroundTids;
            backgroundTids.reserve(allTids.size());
            for (uint64_t tid : allTids) {
                if (playedTids.count(tid)) backgroundTids.push_back(tid);
            }
            for (uint64_t tid : allTids) {
                if (!playedTids.count(tid) && !confirmedUnplayed.count(tid)) backgroundTids.push_back(tid);
            }

            // 2. Gently pre-warm lifetime stats (yielding to priority hover requests & checkpointing to SD)
            int batchCount = 0;
            int sinceCheckpoint = 0;
            bool completedAll = true;
            for (uint64_t tid : backgroundTids) {
                if (m_stop.load()) { completedAll = false; break; }
                drainPriority();
                maybePollTemp();
                bool alreadyCached = false;
                if (dirtyColdTids.count(tid) == 0) {
                    std::lock_guard<std::mutex> lk(m_pdmMutex);
                    alreadyCached = (m_statsCache.find(tid) != m_statsCache.end());
                }
                if (alreadyCached) continue;
                const bool isPlayed = (playedTids.count(tid) > 0);
                GameActivityStats gs = queryOneTitle(tid, isPlayed);
                if (m_stop.load()) { completedAll = false; break; }
                {
                    std::lock_guard<std::mutex> lk(m_pdmMutex);
                    auto dit = m_dailyByTid.find(tid);
                    if (dit != m_dailyByTid.end()) {
                        gs.dailyHours = dit->second;
                        for (float h : gs.dailyHours) if (h > 0.001f) gs.hasData = true;
                    }
                    m_statsCache[tid] = gs;
                }
                if (++batchCount >= 4) {
                    batchCount = 0;
                    m_statsRevision.fetch_add(1, std::memory_order_relaxed);
                }
                if (++sinceCheckpoint >= 6 && !m_stop.load()) {
                    sinceCheckpoint = 0;
                    std::unordered_map<uint64_t, GameActivityStats> snapStats;
                    {
                        std::lock_guard<std::mutex> lk(m_pdmMutex);
                        snapStats = m_statsCache;
                    }
                    savePdmCache(accHash, curStartIdx, curEndIdx, false, snapStats, recentSessions);
                }
                {
                    std::unique_lock<std::mutex> lk(m_pdmMutex);
                    m_pdmCv.wait_for(lk, std::chrono::milliseconds(5), [&] {
                        return m_stop.load() || !m_pdmPriorityQueue.empty() ||
                               m_ticoRefreshPending || !m_ticoManualLaunches.empty();
                    });
                }
            }
            if (batchCount > 0) {
                m_statsRevision.fetch_add(1, std::memory_order_relaxed);
            }
            if (completedAll && !m_stop.load()) {
                std::unordered_map<uint64_t, GameActivityStats> snapStats;
                {
                    std::lock_guard<std::mutex> lk(m_pdmMutex);
                    snapStats = m_statsCache;
                }
                savePdmCache(accHash, curStartIdx, curEndIdx, true, snapStats, recentSessions);
            }
        }

        // 3. Serve on-demand priority focus queries; park at 0 wakeups/sec unless thermal telemetry is enabled (M-02)
        while (!m_stop.load()) {
            drainPriority();
            if (thermalActive()) {
                maybePollTemp();
                std::unique_lock<std::mutex> lk(m_pdmMutex);
                m_pdmCv.wait_until(lk, nextTempPoll, [&] {
                    return m_stop.load() || !m_pdmPriorityQueue.empty() ||
                           m_ticoRefreshPending || !m_ticoManualLaunches.empty() || !thermalActive();
                });
            } else {
                std::unique_lock<std::mutex> lk(m_pdmMutex);
                m_pdmCv.wait(lk, [&] {
                    return m_stop.load() || !m_pdmPriorityQueue.empty() ||
                           m_ticoRefreshPending || !m_ticoManualLaunches.empty() || thermalActive();
                });
                if (thermalActive()) {
                    nextTempPoll = std::chrono::steady_clock::now();
                }
            }
        }

        // Final fast flush on exit so standalone .nro launches queued just before shutdown are never lost.
        bool needFinalTicoFlush = false;
        {
            std::lock_guard<std::mutex> lk(m_pdmMutex);
            needFinalTicoFlush = m_ticoRefreshPending || !m_ticoManualLaunches.empty();
        }
        if (needFinalTicoFlush) {
            syncTicoPlaytime(false, /*allowDuringStop=*/true);
        }
    });
}

GameActivityStats SystemInfo::getGameActivity(uint64_t titleId) {
    if (titleId == 0) return {};
    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(m_pdmMutex);
        auto it = m_statsCache.find(titleId);
        if (it != m_statsCache.end())
            return it->second;

        // NEVER call pdmqry on the main UI thread (can block 2-4 seconds per game!).
        // Queue async lookup on the background worker and return immediately (0.001 ms).
        if (m_pdmRequested.insert(titleId).second) {
            m_pdmPriorityQueue.push_front(titleId);
            if (m_pdmPriorityQueue.size() > 2048) {
                m_pdmRequested.erase(m_pdmPriorityQueue.back());
                m_pdmPriorityQueue.pop_back();
            }
            wake = true;
        }
    }
    if (wake) m_pdmCv.notify_one();
    GameActivityStats empty{};
    empty.titleId = titleId;
    return empty;
}

GameActivityStats SystemInfo::getTicoActivity(const std::string& key) const {
    GameActivityStats out{};
    if (key.empty()) return out;
    std::lock_guard<std::mutex> lk(m_pdmMutex);
    auto it = m_ticoStats.find(key);
    if (it == m_ticoStats.end()) return out;
    const auto& rec = it->second;
    out.totalPlaySec     = rec.totalPlaySec;
    out.timesPlayed      = rec.timesPlayed;
    out.avgPlaySec       = (rec.timesPlayed > 0) ? (rec.totalPlaySec / rec.timesPlayed) : 0ULL;
    out.firstPlayedPosix = rec.firstPlayedPosix;
    out.lastPlayedPosix  = rec.lastPlayedPosix;
    auto dit = m_ticoDailyHours.find(key);
    if (dit != m_ticoDailyHours.end()) {
        out.dailyHours = dit->second;
    }
    out.hasData = (out.totalPlaySec > 0 || out.timesPlayed > 0);
    return out;
}

void SystemInfo::refreshTicoPlaytimeAsync() {
    {
        std::lock_guard<std::mutex> lk(m_pdmMutex);
        m_ticoRefreshPending = true;
    }
    m_pdmCv.notify_one();
}

void SystemInfo::recordTicoLaunchOnlyAsync(const std::string& key, uint64_t nowUtc) {
    if (key.rfind("tico:", 0) != 0) return;
    {
        std::lock_guard<std::mutex> lk(m_pdmMutex);
        if (m_ticoManualLaunches.size() < 64u) {
            m_ticoManualLaunches.emplace_back(key, nowUtc);
        }
    }
    m_pdmCv.notify_one();
}

GameActivityStats SystemInfo::getOverallActivity() {
    std::lock_guard<std::mutex> lk(m_pdmMutex);
    GameActivityStats out{};
    for (int d = 0; d < 7; ++d) {
        out.dailyHours[d] = m_dailyTotal[d] + m_ticoDailyTotal[d];
    }
    for (const auto& kv : m_statsCache) {
        const auto& st = kv.second;
        out.totalPlaySec += st.totalPlaySec;
        out.timesPlayed += st.timesPlayed;
        if (st.firstPlayedPosix > 0 && (out.firstPlayedPosix == 0 || st.firstPlayedPosix < out.firstPlayedPosix))
            out.firstPlayedPosix = st.firstPlayedPosix;
        if (st.lastPlayedPosix > out.lastPlayedPosix)
            out.lastPlayedPosix = st.lastPlayedPosix;
    }
    for (const auto& [_, rec] : m_ticoStats) {
        out.totalPlaySec += rec.totalPlaySec;
        out.timesPlayed += rec.timesPlayed;
        if (rec.firstPlayedPosix > 0 && (out.firstPlayedPosix == 0 || rec.firstPlayedPosix < out.firstPlayedPosix))
            out.firstPlayedPosix = rec.firstPlayedPosix;
        if (rec.lastPlayedPosix > out.lastPlayedPosix)
            out.lastPlayedPosix = rec.lastPlayedPosix;
    }
    if (out.timesPlayed > 0)
        out.avgPlaySec = out.totalPlaySec / out.timesPlayed;
    out.hasData = (out.totalPlaySec > 0 || out.timesPlayed > 0);
    return out;
}

std::vector<PlayStatSummary> SystemInfo::topPlayedGames(size_t maxCount) const {
    std::vector<PlayStatSummary> out;
    {
        std::lock_guard<std::mutex> lk(m_pdmMutex);
        out.reserve(m_statsCache.size() + m_ticoStats.size());
        for (const auto& [tid, st] : m_statsCache) {
            if (tid == 0 || (st.totalPlaySec == 0 && st.timesPlayed == 0)) continue;
            PlayStatSummary s;
            s.titleId = tid;
            s.playTimeSeconds = st.totalPlaySec;
            s.playCount = st.timesPlayed;
            s.lastPlayedTimestamp = st.lastPlayedPosix;
            out.push_back(std::move(s));
        }
        for (const auto& [key, rec] : m_ticoStats) {
            if (key.empty() || (rec.totalPlaySec == 0 && rec.timesPlayed == 0)) continue;
            PlayStatSummary s;
            s.titleId = 0;
            s.entryKey = key;
            s.playTimeSeconds = rec.totalPlaySec;
            s.playCount = rec.timesPlayed;
            s.lastPlayedTimestamp = rec.lastPlayedPosix;
            out.push_back(std::move(s));
        }
    }
    std::sort(out.begin(), out.end(), [](const PlayStatSummary& a, const PlayStatSummary& b) {
        if (a.playTimeSeconds != b.playTimeSeconds) return a.playTimeSeconds > b.playTimeSeconds;
        if (a.playCount != b.playCount) return a.playCount > b.playCount;
        return a.lastPlayedTimestamp > b.lastPlayedTimestamp;
    });
    if (maxCount > 0 && out.size() > maxCount) {
        out.resize(maxCount);
    }
    return out;
}

std::unordered_map<uint64_t, uint64_t> SystemInfo::playSecondsSnapshot() const {
    std::unordered_map<uint64_t, uint64_t> out;
    std::lock_guard<std::mutex> lk(m_pdmMutex);
    out.reserve(m_statsCache.size() * 2 + 1);
    for (const auto& [tid, st] : m_statsCache) {
        if (tid != 0 && st.totalPlaySec > 0) {
            out[tid] = st.totalPlaySec;
        }
    }
    return out;
}

std::unordered_map<std::string, uint64_t> SystemInfo::ticoPlaySecondsSnapshot() const {
    std::unordered_map<std::string, uint64_t> out;
    std::lock_guard<std::mutex> lk(m_pdmMutex);
    out.reserve(m_ticoStats.size() * 2 + 1);
    for (const auto& [key, rec] : m_ticoStats) {
        if (!key.empty() && rec.totalPlaySec > 0) {
            out[key] = rec.totalPlaySec;
        }
    }
    return out;
}

void SystemInfo::setBrightness(float b) {
    m_status.brightness = std::clamp(b, 0.05f, 1.0f);
    if (R_SUCCEEDED(lblInitialize())) {
        lblSetCurrentBrightnessSetting(m_status.brightness);
        lblExit();
    }
}

static int sysUtilProgressCb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* stop = static_cast<const std::atomic<bool>*>(clientp);
    return (stop && stop->load()) ? 1 : 0;
}

bool SystemInfo::syncClockFromHttps(std::string& outMsg, const std::atomic<bool>* stop) {
    if (stop && stop->load()) {
        outMsg = "Cancelled.";
        return false;
    }
    CURL* curl = curl_easy_init();
    if (!curl) {
        outMsg = "Could not initialize HTTP client.";
        return false;
    }
    std::string headers;
    auto hdrCb = +[](char* ptr, size_t size, size_t nmemb, void* userdata) -> size_t {
        auto* out = static_cast<std::string*>(userdata);
        const size_t n = size * nmemb;
        if (out->size() + n > 65536u) return 0;
        try {
            out->append(ptr, n);
        } catch (...) {
            return 0;
        }
        return n;
    };
    curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, hdrCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &headers);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
#endif
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L); // Intentional: clock may be skewed before sync!
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "ChrysalisNX/1.0");
    if (stop) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, sysUtilProgressCb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool>*>(stop));
    }

    uint64_t utcSec = 0;
    for (const char* url : {"https://cloudflare.com/", "https://google.com/"}) {
        if (stop && stop->load()) break;
        headers.clear();
        curl_easy_setopt(curl, CURLOPT_URL, url);
        if (curl_easy_perform(curl) == CURLE_OK) {
            utcSec = parseHttpDateHeader(headers);
            if (utcSec > 1700000000ULL) break;
        }
    }
    curl_easy_cleanup(curl);

    if (utcSec == 0) {
        outMsg = "Clock sync failed — check Wi-Fi connection.";
        return false;
    }

    // Under QLaunch, route clock sync through the daemon's time:s worker (menu lacks NetworkSystemClock rights) (M-02).
    if (DaemonBridge::isQLaunchBuild() && DaemonBridge::sendPosixNetworkTimeStatic(utcSec)) {
        chrysalis::clock::seedTime(utcSec, chrysalis::clock::tzOffsetSec());
        outMsg = "System clock synced via HTTPS (" + formatDate(utcSec) + ")!";
        return true;
    }

    Result rc1 = MAKERESULT(Module_Libnx, 1);
    Result rc2 = MAKERESULT(Module_Libnx, 1);
    if (R_SUCCEEDED(timeInitialize())) {
        rc1 = timeSetCurrentTime(TimeType_UserSystemClock, utcSec);
        rc2 = timeSetCurrentTime(TimeType_NetworkSystemClock, utcSec);
        timeExit();
    }
    if (R_FAILED(rc1) && R_FAILED(rc2)) {
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "Could not set system clock (0x%08X).", rc1);
        outMsg = buf;
        return false;
    }
    chrysalis::clock::seedTime(utcSec, chrysalis::clock::tzOffsetSec());
    outMsg = "System clock synced via HTTPS (" + formatDate(utcSec) + ")!";
    return true;
}

bool SystemInfo::setManualClock(int year, int month, int day, int hour, int minute, std::string& outMsg) {
    TimeCalendarTime cal{};
    cal.year   = static_cast<u16>(std::clamp(year, 2020, 2060));
    cal.month  = static_cast<u8>(std::clamp(month, 1, 12));
    cal.day    = static_cast<u8>(std::clamp(day, 1, 31));
    cal.hour   = static_cast<u8>(std::clamp(hour, 0, 23));
    cal.minute = static_cast<u8>(std::clamp(minute, 0, 59));
    cal.second = 0;

    if (R_FAILED(timeInitialize())) {
        outMsg = "Time service busy.";
        return false;
    }
    u64 posixOut = 0;
    s32 totalOut = 0;
    Result rc = timeToPosixTimeWithMyRule(&cal, &posixOut, 1, &totalOut);
    if (R_FAILED(rc) || totalOut <= 0 || posixOut == 0) {
        timeExit();
        outMsg = "Invalid date/time.";
        return false;
    }
    Result rcSet = timeSetCurrentTime(TimeType_UserSystemClock, static_cast<u64>(posixOut));
    int32_t tzOff = chrysalis::clock::tzOffsetSec();
    if (R_SUCCEEDED(rcSet)) {
        TimeCalendarTime c2{};
        TimeCalendarAdditionalInfo info{};
        if (R_SUCCEEDED(timeToCalendarTimeWithMyRule(posixOut, &c2, &info))) {
            tzOff = info.offset;
        }
    }
    timeExit();
    if (R_FAILED(rcSet)) {
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "Set time failed (0x%08X).", rcSet);
        outMsg = buf;
        return false;
    }
    chrysalis::clock::seedTime(posixOut, tzOff);
    outMsg = "System clock updated!";
    return true;
}

std::string SystemInfo::runPingTest(const std::atomic<bool>* stop) {
    if (stop && stop->load()) return "Cancelled";
    CURL* curl = curl_easy_init();
    if (!curl) return "HTTP init failed";
    auto discard = +[](void*, size_t s, size_t n, void*) -> size_t { return s * n; };
    curl_easy_setopt(curl, CURLOPT_URL, "https://speed.cloudflare.com/__down?bytes=262144");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discard);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (stop) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, sysUtilProgressCb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool>*>(stop));
    }

    const auto t0 = std::chrono::steady_clock::now();
    CURLcode res = curl_easy_perform(curl);
    double connectSec = 0.0;
    double dlSpeed = 0.0;
    curl_easy_getinfo(curl, CURLINFO_CONNECT_TIME, &connectSec);
    curl_easy_getinfo(curl, CURLINFO_SPEED_DOWNLOAD, &dlSpeed);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        return std::string("Offline / error: ") + curl_easy_strerror(res);
    }
    const auto totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    char buf[96]{};
    const int pingMs = std::max(1, static_cast<int>(connectSec * 1000.0));
    const double mbps = (dlSpeed * 8.0) / 1000000.0;
    std::snprintf(buf, sizeof(buf), "Ping %d ms  •  %.1f Mbps  (total %lld ms)",
                  pingMs, mbps, static_cast<long long>(totalMs));
    return buf;
}

std::string SystemInfo::runSdBenchmark(const std::atomic<bool>* stop) {
    constexpr size_t kChunk = 256 * 1024;
    constexpr size_t kChunks = 32; // 8 MiB fast sequential test (~0.4s)
    constexpr size_t kTotalBytes = kChunk * kChunks;
    const std::string testPath = "sdmc:/switch/ChrysalisNX/.sd_bench.tmp";
    std::vector<uint8_t> buf(kChunk, 0x5Au);

    const auto tw0 = std::chrono::steady_clock::now();
    {
        FILE* f = std::fopen(testPath.c_str(), "wb");
        if (!f) return "SD write failed";
        for (size_t i = 0; i < kChunks; ++i) {
            if ((stop && stop->load()) || std::fwrite(buf.data(), 1, kChunk, f) != kChunk) {
                std::fclose(f);
                std::error_code ec;
                fs::remove(testPath, ec);
                return (stop && stop->load()) ? "Cancelled" : "SD write incomplete";
            }
        }
        std::fflush(f);
        std::fclose(f);
    }
    const double writeSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tw0).count();

    const auto tr0 = std::chrono::steady_clock::now();
    {
        FILE* f = std::fopen(testPath.c_str(), "rb");
        if (!f) {
            std::error_code ec;
            fs::remove(testPath, ec);
            return "SD read failed";
        }
        for (size_t i = 0; i < kChunks; ++i) {
            (void)std::fread(buf.data(), 1, kChunk, f);
        }
        std::fclose(f);
    }
    const double readSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tr0).count();

    std::error_code ec;
    fs::remove(testPath, ec);

    const double wMBs = (writeSec > 0.001) ? ((kTotalBytes / (1024.0 * 1024.0)) / writeSec) : 0.0;
    const double rMBs = (readSec  > 0.001) ? ((kTotalBytes / (1024.0 * 1024.0)) / readSec)  : 0.0;
    char out[96]{};
    std::snprintf(out, sizeof(out), "Read %.1f MB/s  •  Write %.1f MB/s", rMBs, wMBs);
    return out;
}

std::string SystemInfo::formatDuration(uint64_t seconds) {
    if (seconds == 0) return "Unplayed";
    if (seconds < 60) return "< 1m";
    uint64_t totalMin = seconds / 60;
    uint64_t hrs = totalMin / 60;
    uint64_t mins = totalMin % 60;
    char buf[32]{};
    if (hrs > 0) {
        std::snprintf(buf, sizeof(buf), "%lluh %llum",
                      static_cast<unsigned long long>(hrs),
                      static_cast<unsigned long long>(mins));
    } else {
        std::snprintf(buf, sizeof(buf), "%llum", static_cast<unsigned long long>(mins));
    }
    return buf;
}

std::string SystemInfo::formatDate(uint64_t posixSec) {
    if (posixSec == 0) return "--";
    char buf[32]{};
    std::tm tmBuf{};
    if (chrysalis::clock::toLocalTm(posixSec, tmBuf)) {
        std::snprintf(buf, sizeof(buf), "%d/%d/%04d",
                      tmBuf.tm_mon + 1, tmBuf.tm_mday, tmBuf.tm_year + 1900);
        return buf;
    }
    return "--";
}

} // namespace chrysalis

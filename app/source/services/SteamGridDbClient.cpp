#include "services/SteamGridDbClient.hpp"
#include "core/Config.hpp"
#include "core/WorkerAffinity.hpp"
#include "discord_stack/switchu/tls_roots.hpp"
#include <switchu/sd_commit.hpp>
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <new>

namespace fs = std::filesystem;

namespace chrysalis {

// Defined in main.cpp (returns granted process heap & live free heap bytes on Switch)
size_t chrysalisHeapSizeBytes() __attribute__((weak));
size_t chrysalisFreeHeapBytes() __attribute__((weak));

namespace {

constexpr uint32_t kSuacMagic       = 0x43415553u; // SwitchU ArtworkCache "SUAC"
constexpr uint32_t kSuacVersion     = 1u;
constexpr size_t   kIoChunkBytes    = 256u * 1024u;
constexpr int      kHeroHqW         = 1280;
constexpr int      kHeroHqH         = 720;
constexpr int      kHeroStdW        = 640;
constexpr int      kHeroStdH        = 360;
constexpr int      kLogoMaxW        = 640;
constexpr int      kLogoMaxH        = 256;
constexpr int      kCoverMaxW       = 300;
constexpr int      kCoverMaxH       = 450;
constexpr int      kThumbMaxSide    = 240;
constexpr int64_t  kNegCacheTtlSec  = 24LL * 3600LL; // 24-hour confirmed-miss negative lookup TTL

constexpr const char* kOverridesPath       = "sdmc:/switch/ChrysalisNX/sgdb_overrides.json";
constexpr const char* kConfigOverridesPath = "sdmc:/config/ChrysalisNX/sgdb_overrides.json";
constexpr const char* kNegCachePath        = "sdmc:/switch/ChrysalisNX/cache/sgdb/sgdb_neg.json";
constexpr const char* kLegacyNegPath       = "sdmc:/switch/ChrysalisNX/sgdb_neg.json";

struct SuacHeader {
    uint32_t magic = kSuacMagic;
    uint32_t version = kSuacVersion;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t sourceSize = 0;
    int64_t  sourceWriteTime = 0;
    uint64_t payloadSize = 0;
};
static_assert(sizeof(SuacHeader) == 40);

std::mutex g_diagLogMutex;
std::mutex g_diagFileMutex;
int g_diagLogCount = 0;
bool g_diagLogStarted = false;
int64_t g_lastDiagFlushSec = 0;
std::string g_diagBuf;
constexpr int kMaxDiagLines = 2048;

int64_t nowEpochSec() {
    return static_cast<int64_t>(std::time(nullptr));
}

int64_t nowSteadySec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int64_t nowSteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool hasPendingDiagLog() {
    std::lock_guard<std::mutex> lk(g_diagLogMutex);
    return !g_diagBuf.empty();
}

void flushDiagLogToDisk(bool force = true) {
    std::lock_guard<std::mutex> flk(g_diagFileMutex);
    std::string chunk;
    bool firstWrite = false;
    {
        std::lock_guard<std::mutex> lk(g_diagLogMutex);
        if (g_diagBuf.empty()) return;
        const int64_t now = nowSteadySec();
        if (!force && (now - g_lastDiagFlushSec) < 2) return;
        chunk.swap(g_diagBuf);
        firstWrite = !g_diagLogStarted;
        g_diagLogStarted = true;
        g_lastDiagFlushSec = now;
    }
    if (std::FILE* f = std::fopen("sdmc:/switch/ChrysalisNX/hero.log", firstWrite ? "w" : "a")) {
        std::fwrite(chunk.data(), 1, chunk.size(), f);
        std::fclose(f);
    }
}

bool fastFileSize(const std::string& path, uint64_t& outSize) {
    struct stat st{};
    if (path.empty() || ::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
        return false;
    if (st.st_size <= 64) return false;
    outSize = static_cast<uint64_t>(st.st_size);
    return true;
}

std::string findExistingFast(const std::vector<std::string>& paths) {
    uint64_t sz = 0;
    for (const auto& p : paths) {
        if (fastFileSize(p, sz)) return p;
    }
    return {};
}

bool readFdChunkedCancellable(int fd, void* data, size_t size,
                              const std::atomic<bool>* cancel,
                              const std::atomic<bool>& stop) {
    uint8_t* p = static_cast<uint8_t*>(data);
    while (size > 0) {
        if (stop.load(std::memory_order_relaxed) ||
            (cancel && cancel->load(std::memory_order_relaxed))) {
            return false;
        }
        const size_t want = std::min(size, kIoChunkBytes);
        const ssize_t got = ::read(fd, p, want);
        if (got <= 0) return false;
        p += static_cast<size_t>(got);
        size -= static_cast<size_t>(got);
    }
    return !stop.load(std::memory_order_relaxed) &&
           !(cancel && cancel->load(std::memory_order_relaxed));
}

bool readFileBytesCancellable(const std::string& path, std::vector<uint8_t>& out,
                              const std::atomic<bool>* cancel,
                              const std::atomic<bool>& stop) {
    out.clear();
    if (path.empty() || stop.load(std::memory_order_relaxed) ||
        (cancel && cancel->load(std::memory_order_relaxed))) {
        return false;
    }
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size <= 8 || st.st_size > 16 * 1024 * 1024) {
        ::close(fd);
        return false;
    }
    try {
        out.resize(static_cast<size_t>(st.st_size));
    } catch (const std::bad_alloc&) {
        ::close(fd);
        out.clear();
        return false;
    }
    const bool ok = readFdChunkedCancellable(fd, out.data(), out.size(), cancel, stop);
    ::close(fd);
    if (!ok) out.clear();
    return ok;
}

bool writeChunked(std::ostream& out, const void* data, size_t size) {
    const char* p = static_cast<const char*>(data);
    while (size > 0 && out) {
        const size_t n = std::min(size, kIoChunkBytes);
        out.write(p, static_cast<std::streamsize>(n));
        p += n;
        size -= n;
    }
    return static_cast<bool>(out);
}

std::atomic<uint64_t> g_atomicFileSeq{0};
std::mutex g_atomicRenameMutex;

bool writeAtomicFile(const std::string& outPath, const void* data, size_t size, bool keepBak = false) {
    if (outPath.empty() || !data || size == 0) return false;
    std::error_code ec;
    fs::create_directories(fs::path(outPath).parent_path(), ec);
    const std::string tmpPath = outPath + "." + std::to_string(++g_atomicFileSeq) + ".tmp";
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;
        const bool ok = writeChunked(out, data, size);
        out.flush();
        out.close();
        if (!ok || !out.good()) {
            fs::remove(tmpPath, ec);
            return false;
        }
    }

    std::lock_guard<std::mutex> rlk(g_atomicRenameMutex);
    const std::string bakPath = outPath + ".bak";
    bool movedToBak = false;
    if (fs::exists(outPath, ec) && !ec) {
        fs::remove(bakPath, ec);
        ec.clear();
        fs::rename(outPath, bakPath, ec);
        if (!ec) {
            movedToBak = true;
        } else {
            ec.clear();
            fs::remove(outPath, ec);
        }
    }
    ec.clear();
    fs::rename(tmpPath, outPath, ec);
    if (ec) {
        if (movedToBak) {
            std::error_code restoreEc;
            fs::rename(bakPath, outPath, restoreEc);
        }
        ec.clear();
        fs::remove(tmpPath, ec);
        return false;
    }
    if (movedToBak && !keepBak) {
        fs::remove(bakPath, ec);
    }
    return true;
}

std::string findSwitchUSidecarCache(const std::string& srcPath, bool isLogo, bool hqHero) {
    if (srcPath.empty()) return {};
    std::vector<std::string> exact;
    if (isLogo) {
        exact = {
            srcPath + ".640x180.rgba-cache",
            srcPath + ".384x192.rgba-cache",
            srcPath + ".384x192.contain.rgba-cache",
            srcPath + ".fit384x192.rgba-cache",
        };
    } else if (hqHero) {
        // In HQ mode only accept native 1280x720 sidecar; otherwise decode full hero.img to 1280x720!
        exact = {
            srcPath + ".1280x720.rgba-cache",
            srcPath + ".fit1280x720.rgba-cache",
        };
    } else {
        exact = {
            srcPath + ".640x360.rgba-cache",
            srcPath + ".fit640x360.rgba-cache",
            srcPath + ".1280x720.rgba-cache",
            srcPath + ".320x180.rgba-cache",
        };
    }
    if (std::string hit = findExistingFast(exact); !hit.empty()) return hit;
    if (hqHero && !isLogo) return {};

    // Fallback scan for customized focus/zoom sidecars
    const size_t slash = srcPath.rfind('/');
    if (slash == std::string::npos) return {};
    const std::string dir = srcPath.substr(0, slash);
    const std::string prefix = srcPath.substr(slash + 1) + ".";
    constexpr const char* kSuffix = ".rgba-cache";
    constexpr size_t kSufLen = 11;
    std::string best;
    uint64_t bestSize = UINT64_MAX;
    if (DIR* d = ::opendir(dir.c_str())) {
        while (struct dirent* de = ::readdir(d)) {
            const char* n = de->d_name;
            if (!n) continue;
            const size_t nl = std::strlen(n);
            if (nl <= prefix.size() + kSufLen) continue;
            if (std::strncmp(n, prefix.c_str(), prefix.size()) != 0) continue;
            if (std::strcmp(n + nl - kSufLen, kSuffix) != 0) continue;
            std::string full = dir + "/" + n;
            uint64_t sz = 0;
            if (fastFileSize(full, sz) && sz < bestSize) {
                bestSize = sz;
                best = std::move(full);
            }
        }
        ::closedir(d);
    }
    return best;
}

img::DecodedImage boxDownsample2x(const uint8_t* src, int sw, int sh) {
    const int dw = sw / 2;
    const int dh = sh / 2;
    img::DecodedImage out;
    out.width = dw;
    out.height = dh;
    out.rgba.resize(static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4u);
    const size_t rowStride = static_cast<size_t>(sw) * 4u;
    for (int y = 0; y < dh; ++y) {
        const uint8_t* r0 = src + static_cast<size_t>(y * 2) * rowStride;
        const uint8_t* r1 = r0 + rowStride;
        uint8_t* dst = out.rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(dw) * 4u;
        for (int x = 0; x < dw; ++x) {
            const uint8_t* p00 = r0 + static_cast<size_t>(x) * 8u;
            const uint8_t* p10 = p00 + 4;
            const uint8_t* p01 = r1 + static_cast<size_t>(x) * 8u;
            const uint8_t* p11 = p01 + 4;
            dst[0] = static_cast<uint8_t>((p00[0] + p10[0] + p01[0] + p11[0] + 2u) >> 2);
            dst[1] = static_cast<uint8_t>((p00[1] + p10[1] + p01[1] + p11[1] + 2u) >> 2);
            dst[2] = static_cast<uint8_t>((p00[2] + p10[2] + p01[2] + p11[2] + 2u) >> 2);
            dst[3] = static_cast<uint8_t>((p00[3] + p10[3] + p01[3] + p11[3] + 2u) >> 2);
            dst += 4;
        }
    }
    return out;
}

std::mutex g_rawSaveMutex;

void saveChrysalisRaw(const std::string& cachePath, uint64_t sourceSize, const img::DecodedImage& im) {
    if (!im.valid() || cachePath.empty()) return;
    std::lock_guard<std::mutex> lk(g_rawSaveMutex);
    std::error_code ec;
    fs::create_directories(fs::path(cachePath).parent_path(), ec);
    SuacHeader hdr{};
    hdr.width = static_cast<uint32_t>(im.width);
    hdr.height = static_cast<uint32_t>(im.height);
    hdr.sourceSize = sourceSize;
    hdr.payloadSize = static_cast<uint64_t>(im.rgba.size());
    const std::string tmp = cachePath + "." + std::to_string(++g_atomicFileSeq) + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return;
        out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        writeChunked(out, im.rgba.data(), im.rgba.size());
        out.flush();
        out.close();
        if (!out) { fs::remove(tmp, ec); return; }
    }
    fs::remove(cachePath, ec);
    ec.clear();
    fs::rename(tmp, cachePath, ec);
    if (ec) {
        ec.clear();
        fs::remove(tmp, ec);
    }
}

bool validateImageHeaderFast(const std::vector<uint8_t>& bytes) {
    if (bytes.size() < 32 || !img::isSupportedImageMagic(bytes.data(), bytes.size())) return false;
    int w = 0, h = 0;
    if (img::isWebpHeader(bytes.data(), bytes.size())) {
        if (!WebPGetInfo(bytes.data(), bytes.size(), &w, &h)) return false;
        return w > 0 && h > 0 && w <= 16384 && h <= 16384 && nxui::image::sizeAllowed(w, h, "icon-webp");
    }
    if (!nxui::image::checkSize(bytes.data(), bytes.size(), w, h)) return false;
    return w > 0 && h > 0 && w <= 16384 && h <= 16384;
}

bool hasValidSuacCache(const std::string& cachePath, uint64_t expectedSourceSize) {
    if (cachePath.empty()) return false;
    const int fd = ::open(cachePath.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat st{};
    SuacHeader hdr{};
    const bool okRead = (::fstat(fd, &st) == 0 &&
                         ::read(fd, &hdr, sizeof(hdr)) == static_cast<ssize_t>(sizeof(hdr)));
    ::close(fd);
    if (!okRead) return false;
    if (hdr.magic != kSuacMagic || hdr.version != kSuacVersion ||
        hdr.width == 0 || hdr.height == 0 || hdr.width > 1920 || hdr.height > 1080) {
        return false;
    }
    if (expectedSourceSize != 0 && hdr.sourceSize != 0 && hdr.sourceSize != expectedSourceSize) {
        return false;
    }
    const uint64_t expectedBytes = static_cast<uint64_t>(hdr.width) * hdr.height * 4ULL;
    if (hdr.payloadSize != expectedBytes || expectedBytes > 12ULL * 1024ULL * 1024ULL) {
        return false;
    }
    return st.st_size >= 0 && static_cast<uint64_t>(st.st_size) >= sizeof(SuacHeader) + expectedBytes;
}

bool tryLoadSuacRaw(const std::string& cachePath, uint64_t expectedSourceSize,
                    int maxW, int maxH, bool premulShrink,
                    const std::atomic<bool>* cancel, const std::atomic<bool>& stop,
                    img::DecodedImage& out, bool& outWasDownsampled) {
    outWasDownsampled = false;
    if (cachePath.empty() || stop.load(std::memory_order_relaxed) ||
        (cancel && cancel->load(std::memory_order_relaxed))) {
        return false;
    }
    const int fd = ::open(cachePath.c_str(), O_RDONLY);
    if (fd < 0) return false;
    SuacHeader hdr{};
    const ssize_t hn = ::read(fd, &hdr, sizeof(hdr));
    if (hn != static_cast<ssize_t>(sizeof(hdr)) || hdr.magic != kSuacMagic || hdr.version != kSuacVersion ||
        hdr.width == 0 || hdr.height == 0 || hdr.width > 1920 || hdr.height > 1080) {
        ::close(fd);
        return false;
    }
    if (expectedSourceSize != 0 && hdr.sourceSize != 0 && hdr.sourceSize != expectedSourceSize) {
        ::close(fd);
        return false;
    }
    const uint64_t expectedBytes = static_cast<uint64_t>(hdr.width) * hdr.height * 4ULL;
    if (hdr.payloadSize != expectedBytes || expectedBytes > 12ULL * 1024ULL * 1024ULL) {
        ::close(fd);
        return false;
    }

    std::vector<uint8_t> raw;
    try {
        raw.resize(static_cast<size_t>(expectedBytes));
    } catch (const std::bad_alloc&) {
        ::close(fd);
        return false;
    }
    const bool ok = readFdChunkedCancellable(fd, raw.data(), raw.size(), cancel, stop);
    ::close(fd);
    if (!ok) return false;

    const int w = static_cast<int>(hdr.width);
    const int h = static_cast<int>(hdr.height);
    if (w <= maxW && h <= maxH) {
        out.width = w;
        out.height = h;
        out.rgba = std::move(raw);
    } else if (!premulShrink && w == maxW * 2 && h == maxH * 2) {
        out = boxDownsample2x(raw.data(), w, h);
        outWasDownsampled = true;
    } else if (premulShrink) {
        out = img::shrinkToFitPremul(raw.data(), w, h, maxW, maxH);
        outWasDownsampled = true;
    } else {
        out = img::shrinkToFit(raw.data(), w, h, maxW, maxH);
        outWasDownsampled = true;
    }
    return out.valid();
}

bool hasBundledTlsCerts() {
    static std::atomic<int> cached{-1}; // -1 unknown, 0 missing, 1 present
    const int v = cached.load(std::memory_order_relaxed);
    if (v >= 0) return v == 1;
    for (const char* file : switchu::tls::kRootFiles) {
        if (switchu::tls::exists(std::string(switchu::tls::kHomeCerts) + file)) {
            cached.store(1, std::memory_order_relaxed);
            return true;
        }
        if (switchu::tls::kLegacyHomeCerts[0] != '\0' &&
            switchu::tls::exists(std::string(switchu::tls::kLegacyHomeCerts) + file)) {
            cached.store(1, std::memory_order_relaxed);
            return true;
        }
    }
    cached.store(0, std::memory_order_relaxed);
    return false;
}

bool isTlsFailure(CURLcode rc) {
    return switchu::tls::certRefused(rc) ||
           rc == CURLE_SSL_CONNECT_ERROR ||
           rc == CURLE_SSL_CACERT_BADFILE ||
           rc == CURLE_SSL_CERTPROBLEM;
}

// Verified TLS helper: tries SwitchU's bundled Mozilla root CAs first.
// For unauthenticated public CDN/Zero-Key requests only, retries once with
// VERIFYPEER=0/VERIFYHOST=0 if TLS verification fails.
// NEVER downgrades Bearer-authenticated SGDB API requests!
CURLcode performTlsRequest(CURL* curl, const std::string& url,
                           const std::function<void()>& resetCb,
                           const std::atomic<bool>* stop,
                           const std::atomic<bool>* cancel,
                           const std::atomic<bool>* clearing,
                           const std::atomic<uint64_t>* genAtom = nullptr,
                           uint64_t expectedGen = 0,
                           bool allowInsecureFallback = true) {
    const bool isHttps = (url.rfind("https://", 0) == 0 || url.rfind("HTTPS://", 0) == 0);
    if (!isHttps) {
        return curl_easy_perform(curl);
    }

    auto isAborted = [&]() {
        return (stop && stop->load(std::memory_order_relaxed)) ||
               (cancel && cancel->load(std::memory_order_relaxed)) ||
               (clearing && clearing->load(std::memory_order_relaxed)) ||
               (genAtom && genAtom->load(std::memory_order_relaxed) != expectedGen);
    };
    if (isAborted()) return CURLE_ABORTED_BY_CALLBACK;

    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

    CURLcode rc = switchu::tls::perform(curl, url, switchu::tls::kHomeCerts, resetCb, isAborted);

    // If aborted or hit a transient network/connect error before discovering a root,
    // reset `tried` so future calls can still probe bundled roots cleanly.
    if (rc == CURLE_ABORTED_BY_CALLBACK ||
        rc == CURLE_OPERATION_TIMEDOUT ||
        rc == CURLE_COULDNT_CONNECT ||
        rc == CURLE_COULDNT_RESOLVE_HOST) {
        const std::string rawHost = switchu::tls::hostOf(url);
        std::lock_guard<std::mutex> lk(switchu::tls::hostsMutex());
        auto& h = switchu::tls::hosts()[rawHost];
        if (h.file.empty()) h.tried = false;
        return rc;
    }

    if (rc != CURLE_OK && isTlsFailure(rc) && !isAborted()) {
        if (!allowInsecureFallback) {
            SteamGridDbClient::logDiag("[tls] refused insecure fallback for auth host=%s rc=%d (%s)",
                                       switchu::tls::hostOf(url).c_str(),
                                       static_cast<int>(rc), curl_easy_strerror(rc));
            return rc;
        }
        const CURLcode firstRc = rc;
        if (resetCb) resetCb();
        curl_easy_setopt(curl, CURLOPT_CAINFO, static_cast<const char*>(nullptr));
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
        rc = curl_easy_perform(curl);
        SteamGridDbClient::logDiag("[tls] fallback host=%s firstRc=%d (%s) -> rc=%d",
                                   switchu::tls::hostOf(url).c_str(),
                                   static_cast<int>(firstRc), curl_easy_strerror(firstRc),
                                   static_cast<int>(rc));
    }
    return rc;
}

size_t writeToStringCb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    if (!out || (size != 0 && nmemb > SIZE_MAX / size)) return 0;
    const size_t n = size * nmemb;
    constexpr size_t kMaxStringBytes = 6u * 1024u * 1024u;
    if (n > kMaxStringBytes || out->size() > kMaxStringBytes - n) return 0;
    try {
        out->append(static_cast<const char*>(ptr), n);
    } catch (const std::bad_alloc&) {
        return 0;
    } catch (...) {
        return 0;
    }
    return n;
}

struct VectorWriteCtx {
    CURL* curl = nullptr;
    std::vector<uint8_t>* out = nullptr;
    size_t maxBytes = 10u * 1024u * 1024u;
    bool reserved = false;
};

size_t writeToVectorCb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<VectorWriteCtx*>(userdata);
    if (!ctx || !ctx->out || (size != 0 && nmemb > SIZE_MAX / size)) return 0;
    const size_t n = size * nmemb;
    if (n > ctx->maxBytes || ctx->out->size() > ctx->maxBytes - n) return 0;
    try {
        if (!ctx->reserved && ctx->curl) {
            ctx->reserved = true;
            curl_off_t cl = -1;
            if (curl_easy_getinfo(ctx->curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl) == CURLE_OK &&
                cl > 0 && static_cast<uint64_t>(cl) <= ctx->maxBytes) {
                ctx->out->reserve(static_cast<size_t>(cl));
            }
        }
        auto* b = static_cast<const uint8_t*>(ptr);
        ctx->out->insert(ctx->out->end(), b, b + n);
    } catch (const std::bad_alloc&) {
        return 0;
    } catch (...) {
        return 0;
    }
    return n;
}

struct HeaderParseCtx {
    int* retrySec = nullptr;
    std::string* strBody = nullptr;
    std::vector<uint8_t>* vecBody = nullptr;
};

size_t headerRetryAfterCb(char* buffer, size_t size, size_t nitems, void* userdata) {
    const size_t total = size * nitems;
    auto* ctx = static_cast<HeaderParseCtx*>(userdata);
    if (!ctx) return total;
    // Clear any prior redirect response body when a new HTTP/ status line arrives
    if (total >= 5 && std::memcmp(buffer, "HTTP/", 5) == 0) {
        if (ctx->strBody) ctx->strBody->clear();
        if (ctx->vecBody) ctx->vecBody->clear();
        return total;
    }
    if (!ctx->retrySec || total < 12) return total;
    static constexpr const char* kPrefix = "retry-after:";
    for (size_t i = 0; i < 12; ++i) {
        if (std::tolower(static_cast<unsigned char>(buffer[i])) != static_cast<unsigned char>(kPrefix[i])) {
            return total;
        }
    }
    const char* p = buffer + 12;
    const char* end = buffer + total;
    while (p < end && (*p == ' ' || *p == '\t')) ++p;
    int val = 0;
    bool hasDigit = false;
    while (p < end && *p >= '0' && *p <= '9') {
        if (val < 1000) val = val * 10 + (*p - '0');
        hasDigit = true;
        ++p;
    }
    if (hasDigit) *ctx->retrySec = std::clamp(val, 2, 120);
    return total;
}

std::string urlEncode(const std::string& s) {
    std::string out;
    out.reserve(s.size() * 3 / 2);
    char hex[4];
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            std::snprintf(hex, sizeof(hex), "%%%02X", c);
            out.append(hex);
        }
    }
    return out;
}

std::string trimAscii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string toLowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// ── CardsNX + HeliumNX Hybrid Title Normalization & Matching Engine ──────────

// Decode UTF-8 and fold Latin-1 / Latin-Extended-A diacritics (U+00C0..U+017F),
// smart punctuation, fullwidth ASCII, and strip trademark/copyright symbols.
std::string foldUtf8Title(const std::string& s) {
    std::string out;
    out.reserve(s.size());

    auto appendFolded = [&](uint32_t cp) {
        if (cp == 0x00A9 || cp == 0x00AE || cp == 0x2122) return; // © ® ™
        if (cp == 0x00A0 || cp == '\r' || cp == '\n' || cp == '\t') {
            out.push_back(' ');
            return;
        }
        if (cp == 0x2018 || cp == 0x2019 || cp == 0x2032) { out.push_back('\''); return; }
        if (cp == 0x201C || cp == 0x201D) { out.push_back('"'); return; }
        if (cp == 0x2013 || cp == 0x2014 || cp == 0x2212) { out.push_back('-'); return; }
        if (cp >= 0xFF01 && cp <= 0xFF5E) { out.push_back(static_cast<char>(cp - 0xFEE0)); return; }
        if (cp == 0x3000) { out.push_back(' '); return; }

        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
            return;
        }
        if (cp >= 0x00C0 && cp <= 0x00FF) {
            static constexpr const char* kLatin1[64] = {
                "A","A","A","A","A","A","AE","C","E","E","E","E","I","I","I","I",
                "D","N","O","O","O","O","O","x","O","U","U","U","U","Y","TH","ss",
                "a","a","a","a","a","a","ae","c","e","e","e","e","i","i","i","i",
                "d","n","o","o","o","o","o","/","o","u","u","u","u","y","th","y"
            };
            out.append(kLatin1[cp - 0x00C0]);
            return;
        }
        if (cp >= 0x0100 && cp <= 0x017F) {
            switch (cp) {
                case 0x0100: case 0x0102: case 0x0104: out.push_back('A'); return;
                case 0x0101: case 0x0103: case 0x0105: out.push_back('a'); return;
                case 0x0106: case 0x0108: case 0x010A: case 0x010C: out.push_back('C'); return;
                case 0x0107: case 0x0109: case 0x010B: case 0x010D: out.push_back('c'); return;
                case 0x010E: case 0x0110: out.push_back('D'); return;
                case 0x010F: case 0x0111: out.push_back('d'); return;
                case 0x0112: case 0x0114: case 0x0116: case 0x0118: case 0x011A: out.push_back('E'); return;
                case 0x0113: case 0x0115: case 0x0117: case 0x0119: case 0x011B: out.push_back('e'); return;
                case 0x011C: case 0x011E: case 0x0120: case 0x0122: out.push_back('G'); return;
                case 0x011D: case 0x011F: case 0x0121: case 0x0123: out.push_back('g'); return;
                case 0x0124: case 0x0126: out.push_back('H'); return;
                case 0x0125: case 0x0127: out.push_back('h'); return;
                case 0x0128: case 0x012A: case 0x012C: case 0x012E: case 0x0130: out.push_back('I'); return;
                case 0x0129: case 0x012B: case 0x012D: case 0x012F: case 0x0131: out.push_back('i'); return;
                case 0x0134: out.push_back('J'); return;
                case 0x0135: out.push_back('j'); return;
                case 0x0136: out.push_back('K'); return;
                case 0x0137: case 0x0138: out.push_back('k'); return;
                case 0x0139: case 0x013B: case 0x013D: case 0x013F: case 0x0141: out.push_back('L'); return;
                case 0x013A: case 0x013C: case 0x013E: case 0x0140: case 0x0142: out.push_back('l'); return;
                case 0x0143: case 0x0145: case 0x0147: out.push_back('N'); return;
                case 0x0144: case 0x0146: case 0x0148: case 0x0149: out.push_back('n'); return;
                case 0x014C: case 0x014E: case 0x0150: out.push_back('O'); return;
                case 0x014D: case 0x014F: case 0x0151: out.push_back('o'); return;
                case 0x0152: out.append("OE"); return;
                case 0x0153: out.append("oe"); return;
                case 0x0154: case 0x0156: case 0x0158: out.push_back('R'); return;
                case 0x0155: case 0x0157: case 0x0159: out.push_back('r'); return;
                case 0x015A: case 0x015C: case 0x015E: case 0x0160: out.push_back('S'); return;
                case 0x015B: case 0x015D: case 0x015F: case 0x0161: out.push_back('s'); return;
                case 0x0162: case 0x0164: case 0x0166: out.push_back('T'); return;
                case 0x0163: case 0x0165: case 0x0167: out.push_back('t'); return;
                case 0x0168: case 0x016A: case 0x016C: case 0x016E: case 0x0170: case 0x0172: out.push_back('U'); return;
                case 0x0169: case 0x016B: case 0x016D: case 0x016F: case 0x0171: case 0x0173: out.push_back('u'); return;
                case 0x0174: out.push_back('W'); return;
                case 0x0175: out.push_back('w'); return;
                case 0x0176: case 0x0178: out.push_back('Y'); return;
                case 0x0177: out.push_back('y'); return;
                case 0x0179: case 0x017B: case 0x017D: out.push_back('Z'); return;
                case 0x017A: case 0x017C: case 0x017E: out.push_back('z'); return;
                default: break;
            }
        }
        // Preserve non-Latin UTF-8 characters (e.g. CJK fallback queries) cleanly
        if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    };

    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0;
        size_t len = 1;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            len = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((c & 0x0Fu) << 12) |
                 ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            len = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cp = ((c & 0x07u) << 18) |
                 ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
            len = 4;
        } else {
            ++i;
            continue;
        }
        appendFolded(cp);
        i += len;
    }

    // Collapse consecutive spaces
    std::string collapsed;
    collapsed.reserve(out.size());
    bool prevSpace = true;
    for (char ch : out) {
        const bool sp = std::isspace(static_cast<unsigned char>(ch)) != 0;
        if (sp) {
            if (!prevSpace) collapsed.push_back(' ');
        } else {
            collapsed.push_back(ch);
        }
        prevSpace = sp;
    }
    if (!collapsed.empty() && collapsed.back() == ' ') collapsed.pop_back();
    return collapsed;
}

// Strip ROM region/dump tags like (USA), (Rev 1), [!] while extracting a 4-digit year if present.
std::string stripRomTags(const std::string& s, int& outYear) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] == '(' || s[i] == '[') {
            const char closeCh = (s[i] == '(') ? ')' : ']';
            const size_t end = s.find(closeCh, i + 1);
            if (end != std::string::npos) {
                const std::string inside = trimAscii(s.substr(i + 1, end - i - 1));
                if (inside.size() == 4 &&
                    std::all_of(inside.begin(), inside.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
                    const int yr = std::atoi(inside.c_str());
                    if (yr >= 1975 && yr <= 2035 && outYear == 0) outYear = yr;
                }
                i = end + 1;
                continue;
            }
        }
        out.push_back(s[i++]);
    }
    return foldUtf8Title(out);
}

std::string stripEditionNoise(const std::string& input) {
    static constexpr const char* kNoise[] = {
        "nintendo switch 2 edition",
        "nintendo switch edition",
        "for nintendo switch",
        "switch edition",
        "definitive edition",
        "game of the year edition",
        "game of the year",
        "complete edition",
        "ultimate edition",
        "deluxe edition",
        "special edition",
        "collector's edition",
        "collectors edition",
        "anniversary edition",
        "enhanced edition",
        "expanded edition",
        "royal edition",
        "director's cut",
        "directors cut",
        "hd remastered",
        "hd remaster",
        "hd collection",
        "remastered",
        "cloud version",
        "trial version",
        "ns edition",
        "goty",
        "deluxe",
        "demo",
        "hd",
        "dx"
    };

    std::string cur = trimAscii(input);
    for (int pass = 0; pass < 3; ++pass) {
        std::string low = toLowerAscii(cur);
        bool changed = false;
        for (const char* suf : kNoise) {
            const size_t slen = std::strlen(suf);
            if (low.size() <= slen + 2) continue;
            if (low.compare(low.size() - slen, slen, suf) == 0) {
                const char before = low[low.size() - slen - 1];
                if (before == ' ' || before == ':' || before == '-' || before == '/') {
                    cur.resize(cur.size() - slen);
                    while (!cur.empty() && (cur.back() == ' ' || cur.back() == ':' || cur.back() == '-' || cur.back() == '/')) {
                        cur.pop_back();
                    }
                    changed = true;
                    break;
                }
            }
        }
        if (!changed) break;
    }
    return trimAscii(cur);
}

std::string romanToArabic(const std::string& tok, bool isFirstToken) {
    if (isFirstToken && tok == "i") return tok; // Preserve "I Am Setsuna"
    static constexpr std::pair<const char*, const char*> kMap[] = {
        {"i","1"}, {"ii","2"}, {"iii","3"}, {"iv","4"}, {"v","5"},
        {"vi","6"}, {"vii","7"}, {"viii","8"}, {"ix","9"}, {"x","10"},
        {"xi","11"}, {"xii","12"}, {"xiii","13"}, {"xiv","14"}, {"xv","15"},
        {"xvi","16"}, {"xvii","17"}, {"xviii","18"}, {"xix","19"}, {"xx","20"}
    };
    for (const auto& [r, a] : kMap) {
        if (tok == r) return a;
    }
    return tok;
}

bool isAllDigits(const std::string& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
}

std::vector<std::string> wordsOf(const std::string& raw) {
    const std::string folded = foldUtf8Title(raw);
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&]() {
        if (cur.empty()) return;
        std::string norm = romanToArabic(cur, out.empty());
        out.push_back(std::move(norm));
        cur.clear();
    };
    for (size_t i = 0; i < folded.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(folded[i]);
        if (c == '\'' && !cur.empty() && i + 1 < folded.size() &&
            std::isalnum(static_cast<unsigned char>(folded[i + 1]))) {
            // Merge apostrophe contractions/possessives ("Link's" -> "links")
            continue;
        }
        if (std::isalnum(c)) {
            cur.push_back(static_cast<char>(std::tolower(c)));
        } else if (c >= 0x80) {
            cur.push_back(static_cast<char>(c));
        } else {
            flush();
        }
    }
    flush();
    return out;
}

std::vector<std::string> numbersOf(const std::vector<std::string>& words, int ignoreYear = 0) {
    std::vector<std::string> nums;
    const std::string yearStr = (ignoreYear >= 1975 && ignoreYear <= 2035) ? std::to_string(ignoreYear) : "";
    bool ignoredOnce = false;
    for (const auto& w : words) {
        if (isAllDigits(w)) {
            if (!ignoredOnce && !yearStr.empty() && w == yearStr) {
                ignoredOnce = true;
                continue;
            }
            nums.push_back(w);
        }
    }
    std::sort(nums.begin(), nums.end());
    return nums;
}

bool numbersCompatible(const std::vector<std::string>& qWords,
                       const std::vector<std::string>& cWords,
                       int queryYear, int candYear,
                       bool& outSoftOneFallback) {
    outSoftOneFallback = false;
    // Allow trailing 4-digit year in query to match candidate release year
    int qIgnoreYr = 0;
    if (candYear >= 1975 && candYear <= 2035) {
        if (queryYear == candYear) qIgnoreYr = candYear;
        else if (!qWords.empty() && isAllDigits(qWords.back()) && std::atoi(qWords.back().c_str()) == candYear) {
            qIgnoreYr = candYear;
        }
    }
    const auto qNums = numbersOf(qWords, qIgnoreYr);
    const auto cNums = numbersOf(cWords, 0);
    if (qNums == cNums) return true;

    // Allow exact "Game" <-> "Game 1" only (never cross-match sequels 2/3/4/5!)
    if ((qNums.empty() && cNums.size() == 1 && cNums[0] == "1") ||
        (cNums.empty() && qNums.size() == 1 && qNums[0] == "1")) {
        outSoftOneFallback = true;
        return true;
    }
    return false;
}

std::string joinWords(const std::vector<std::string>& words) {
    std::string out;
    for (size_t i = 0; i < words.size(); ++i) {
        if (i) out.push_back(' ');
        out.append(words[i]);
    }
    return out;
}

int epochToYear(int64_t ts) {
    if (ts <= 0) return 0;
    const int64_t z = (ts / 86400LL) + 719468LL;
    const int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    const uint64_t doe = static_cast<uint64_t>(z - era * 146097LL);
    const uint64_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int64_t y = static_cast<int64_t>(yoe) + era * 400LL;
    const uint64_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const uint64_t mp = (5u * doy + 2u) / 153u;
    const uint64_t m = mp + (mp < 10u ? 3u : static_cast<uint64_t>(-9));
    if (m <= 2u) ++y;
    return (y >= 1970 && y <= 2100) ? static_cast<int>(y) : 0;
}

bool isGenericHomebrewWord(const std::string& singleLowerWord) {
    static constexpr const char* kBlock[] = {
        "daybreak", "reboot", "payload", "installer", "updater", "browser",
        "shell", "settings", "album", "camera", "music", "video", "ftp", "ftpd",
        "goldleaf", "tinfoil", "dbi", "jksv", "checkpoint", "edizon", "aio",
        "hbmenu", "sphaira", "haze", "nxmp", "nxshell", "linkalho", "hekate",
        "tegraexplorer", "lockpick", "incognito", "breeze", "tesla", "ultrahand",
        "sysclk", "fizeau", "chrysalis", "switchu", "cardsnx", "heliumnx"
    };
    for (const char* w : kBlock) {
        if (singleLowerWord == w) return true;
    }
    return false;
}

float titleSimilarity(const std::string& query, const std::string& candidate,
                      int queryYear, int candYear, bool verified,
                      bool isSwitchHint, bool candHasSwitchType) {
    const auto qWords = wordsOf(query);
    const auto cWords = wordsOf(candidate);
    if (qWords.empty() || cWords.empty()) return 0.0f;

    bool softOne = false;
    if (!numbersCompatible(qWords, cWords, queryYear, candYear, softOne)) {
        return 0.0f;
    }

    const std::string qNorm = joinWords(qWords);
    const std::string cNorm = joinWords(cWords);
    if (qNorm == cNorm) {
        float sc = 1.0f;
        if (queryYear > 0 && candYear > 0 && std::abs(queryYear - candYear) > 2) sc -= 0.12f;
        return sc;
    }

    // Count multiset token intersection
    std::vector<bool> used(cWords.size(), false);
    int common = 0;
    for (const auto& qw : qWords) {
        for (size_t j = 0; j < cWords.size(); ++j) {
            if (!used[j] && cWords[j] == qw) {
                used[j] = true;
                ++common;
                break;
            }
        }
    }
    if (common == 0) return 0.0f;

    // SwitchU-exact token coverage & Jaccard scoring (handles Switch edition/subtitle tags cleanly!)
    const size_t smallerCount = std::min(qWords.size(), cWords.size());
    const float coverageDenom = (smallerCount >= 2u || qWords.size() <= 2u)
                                    ? static_cast<float>(smallerCount)
                                    : static_cast<float>(qWords.size());
    const float coverage = static_cast<float>(common) / std::max(1.0f, coverageDenom);
    const float unionSz  = static_cast<float>(qWords.size() + cWords.size() - static_cast<size_t>(common));
    const float jaccard  = static_cast<float>(common) / std::max(1.0f, unionSz);
    float score = coverage * 0.65f + jaccard * 0.35f;

    // Query tokens fully covered by candidate (SwitchU v4 matcher >= 0.88)
    if (common == static_cast<int>(qWords.size())) {
        float bonus = 0.88f + 0.02f * jaccard;
        // HeliumNX suffix preference (e.g. "Call of Duty: Black Ops II" over "Plutonium: Black Ops II - Zombies")
        if (cWords.size() >= qWords.size()) {
            bool endsWithQuery = true;
            const size_t off = cWords.size() - qWords.size();
            for (size_t i = 0; i < qWords.size(); ++i) {
                if (cWords[off + i] != qWords[i]) { endsWithQuery = false; break; }
            }
            if (endsWithQuery) bonus += 0.03f;
        }
        score = std::max(score, bonus);
    }

    if (cNorm.find(qNorm) != std::string::npos || qNorm.find(cNorm) != std::string::npos) {
        const float shorter = static_cast<float>(std::min(qNorm.size(), cNorm.size()));
        const float longer  = static_cast<float>(std::max(qNorm.size(), cNorm.size()));
        if (longer > 0.f && (shorter / longer) >= 0.50f) {
            score = std::max(score, 0.84f);
        }
    }

    if (softOne) score -= 0.04f;
    if (verified) score += 0.02f;
    if (isSwitchHint && candHasSwitchType) score += 0.015f;
    if (queryYear > 0 && candYear > 0) {
        if (queryYear == candYear) score += 0.06f;
        else if (std::abs(queryYear - candYear) > 2) score -= 0.20f;
    }

    return std::clamp(score, 0.0f, 1.0f);
}

std::vector<std::string> buildSearchQueries(const ArtRequest& req, int& outYear) {
    outYear = 0;
    std::vector<std::string> rawNames;
    if (!req.englishTitle.empty()) rawNames.push_back(req.englishTitle);
    if (!req.title.empty() && req.title != req.englishTitle) rawNames.push_back(req.title);

    std::vector<std::string> out;
    auto pushUnique = [&](const std::string& q) {
        const std::string t = trimAscii(q);
        if (t.size() < 2) return;
        const std::string low = toLowerAscii(t);
        for (const auto& ex : out) {
            if (toLowerAscii(ex) == low) return;
        }
        if (out.size() < 4) out.push_back(t);
    };

    for (const auto& rn : rawNames) {
        int yr = 0;
        const std::string base = stripRomTags(rn, yr);
        if (outYear == 0 && yr > 0) outYear = yr;
        if (base.empty()) continue;

        pushUnique(base);
        if (req.isHomebrew) continue; // Strict matching for homebrew — no aggressive truncation!

        // Pass 2: Drop edition noise suffixes
        const std::string noEd = stripEditionNoise(base);
        if (!noEd.empty() && noEd != base) pushUnique(noEd);

        // Pass 3: Strip subtitle at ": " or " - "
        const std::string& srcSub = !noEd.empty() ? noEd : base;
        for (const char* sep : {": ", " - "}) {
            const size_t pos = srcSub.find(sep);
            if (pos != std::string::npos && pos >= 3) {
                pushUnique(srcSub.substr(0, pos));
                break;
            }
        }

        // Pass 4: HeliumNX progressive rightmost-word drop (never drop a number or go below 2 words)
        const auto w = wordsOf(srcSub);
        if (w.size() >= 3 && !isAllDigits(w.back())) {
            const size_t lastSp = srcSub.rfind(' ');
            if (lastSp != std::string::npos && lastSp >= 3) {
                pushUnique(srcSub.substr(0, lastSp));
            }
        }
    }
    return out;
}

// ── Libretro System Mapping & Sanitization ───────────────────────────────────

std::string libretroSystemName(const ArtRequest& req) {
    std::string key = toLowerAscii(!req.ticoSystem.empty() ? req.ticoSystem : req.platform);
    if (key.empty() || key == "switch" || key == "homebrew") return {};
    if (key == "ps2" || key.find("playstation 2") != std::string::npos) return "Sony_-_PlayStation_2";
    if (key == "psp" || key.find("playstation portable") != std::string::npos) return "Sony_-_PlayStation_Portable";
    if (key == "psx" || key == "ps1" || key == "ps" || key == "playstation" ||
        key.find("playstation 1") != std::string::npos) return "Sony_-_PlayStation";
    if (key == "3ds" || key == "n3ds" || key.find("3ds") != std::string::npos) return "Nintendo_-_Nintendo_3DS";
    if (key == "nds" || key == "ds" || key.find("nintendo ds") != std::string::npos) return "Nintendo_-_Nintendo_DS";
    if (key == "gba" || key.find("game boy advance") != std::string::npos) return "Nintendo_-_Game_Boy_Advance";
    if (key == "gbc" || key.find("game boy color") != std::string::npos) return "Nintendo_-_Game_Boy_Color";
    if (key == "gb" || key == "game boy") return "Nintendo_-_Game_Boy";
    if (key == "gc" || key == "gcn" || key.find("gamecube") != std::string::npos) return "Nintendo_-_GameCube";
    if (key == "wii" || key == "nintendo wii") return "Nintendo_-_Wii";
    if (key == "n64" || key.find("nintendo 64") != std::string::npos) return "Nintendo_-_Nintendo_64";
    if (key == "snes" || key == "sfc" || key.find("super nintendo") != std::string::npos)
        return "Nintendo_-_Super_Nintendo_Entertainment_System";
    if (key == "nes" || key == "fc" || key == "famicom" || key == "nintendo entertainment system")
        return "Nintendo_-_Nintendo_Entertainment_System";
    if (key == "md" || key == "genesis" || key == "megadrive" || key.find("genesis") != std::string::npos)
        return "Sega_-_Mega_Drive_-_Genesis";
    if (key == "dc" || key.find("dreamcast") != std::string::npos) return "Sega_-_Dreamcast";
    if (key == "saturn" || key.find("saturn") != std::string::npos) return "Sega_-_Saturn";
    if (key == "sms" || key == "mastersystem") return "Sega_-_Master_System_-_Mark_III";
    if (key == "gg" || key == "gamegear") return "Sega_-_Game_Gear";
    if (key == "pce" || key == "tg16") return "NEC_-_PC_Engine_-_TurboGrafx_16";
    if (key == "arcade" || key == "fbneo" || key == "mame") return "FBNeo_-_Arcade_Games";
    return {};
}

std::string sanitizeLibretroFilename(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (char c : name) {
        switch (c) {
            case '&': case '*': case '/': case ':': case '<':
            case '>': case '?': case '\\': case '|': case '"':
                out.push_back('_');
                break;
            default:
                out.push_back(c);
                break;
        }
    }
    return trimAscii(out);
}

// ── API Key Auto-Import Helpers (read-only!) ─────────────────────────────────

bool isValidSgdbApiKey(const std::string& raw) {
    const std::string k = trimAscii(raw);
    if (k.size() < 24 || k.size() > 64) return false;
    for (unsigned char c : k) {
        if (!std::isalnum(c)) return false;
    }
    const std::string low = toLowerAscii(k);
    if (low.find("your") != std::string::npos || low.find("placeholder") != std::string::npos)
        return false;
    return true;
}

std::string extractKeyFromJsonObj(const nlohmann::json& j) {
    if (!j.is_object()) return {};
    static constexpr const char* kFields[] = {
        "sgdb_api_key", "sgdbApiKey", "steamGridDbApiKey", "steamgriddb_api_key",
        "steamgrid_api_key", "steamGridApiKey", "steamgrid_key", "steamGridKey",
        "steamgriddb_key", "sgdbKey", "api_key", "apiKey"
    };
    for (const char* f : kFields) {
        auto it = j.find(f);
        if (it != j.end() && it->is_string()) {
            std::string cand = trimAscii(it->get<std::string>());
            if (isValidSgdbApiKey(cand)) return cand;
        }
    }
    for (const char* nested : {"steamgriddb", "steamGridDb", "sgdb", "artwork", "art"}) {
        auto it = j.find(nested);
        if (it != j.end() && it->is_object()) {
            std::string found = extractKeyFromJsonObj(*it);
            if (!found.empty()) return found;
        }
    }
    return {};
}

std::string slotFileStem(ArtAssetType type) {
    switch (type) {
        case ArtAssetType::Hero:  return "hero";
        case ArtAssetType::Logo:  return "logo";
        case ArtAssetType::Cover: return "cover";
        case ArtAssetType::Icon:  return "icon";
    }
    return "hero";
}

bool isGeneratedArtFilename(const std::string& name) {
    auto startsWith = [&](const char* p) {
        return name.rfind(p, 0) == 0;
    };
    auto endsWith = [&](const char* s) {
        const size_t sl = std::strlen(s);
        return name.size() >= sl && name.compare(name.size() - sl, sl, s) == 0;
    };
    if (startsWith("hero.") || startsWith("logo.") || startsWith("cover.") || startsWith("grid.")) {
        return endsWith(".img") || endsWith(".png") || endsWith(".jpg") ||
               endsWith(".jpeg") || endsWith(".webp") || endsWith(".raw") ||
               endsWith(".tmp") || endsWith(".part");
    }
    return endsWith(".raw") || endsWith(".tmp") || endsWith(".part");
}

} // namespace

// ═════════════════════════════════════════════════════════════════════════════
// DIAGNOSTICS & STATIC HELPERS
// ═════════════════════════════════════════════════════════════════════════════

void SteamGridDbClient::logDiag(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_diagLogMutex);
    if (g_diagLogCount >= kMaxDiagLines) return;
    char buf[256];
    va_list args;
    va_start(args, fmt);
    int n = std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n <= 0) return;
    g_diagBuf.append(buf, static_cast<size_t>(std::min<int>(n, static_cast<int>(sizeof(buf) - 1))));
    g_diagBuf.push_back('\n');
    ++g_diagLogCount;
}

std::string SteamGridDbClient::sanitizeKey(const std::string& key) {
    std::string out;
    out.reserve(key.size());
    for (unsigned char c : key) {
        if (std::isalnum(c) || c == '_' || c == '-') out.push_back(static_cast<char>(c));
        else out.push_back('_');
    }
    if (out.size() > 64) {
        uint64_t h = 14695981039346656037ULL;
        for (unsigned char c : key) {
            h ^= c;
            h *= 1099511628211ULL;
        }
        char hbuf[20]{};
        std::snprintf(hbuf, sizeof(hbuf), "%016llX_", static_cast<unsigned long long>(h));
        out = std::string(hbuf) + out.substr(out.size() - 47);
    }
    return out;
}

std::string SteamGridDbClient::legacySanitizeKey(const std::string& key) {
    std::string out;
    out.reserve(key.size());
    for (unsigned char c : key) {
        if (std::isalnum(c) || c == '_' || c == '-') out.push_back(static_cast<char>(c));
        else out.push_back('_');
    }
    if (out.size() <= 64) return {};
    return out.substr(out.size() - 64);
}

std::string SteamGridDbClient::idCacheKey(const ArtRequest& req) {
    int dummyYear = 0;
    const auto queries = buildSearchQueries(req, dummyYear);
    if (!queries.empty()) {
        return toLowerAscii(foldUtf8Title(queries[0])) + (req.isHomebrew ? "|hb" : "");
    }
    const std::string fallback = !req.englishTitle.empty() ? req.englishTitle : req.title;
    return toLowerAscii(foldUtf8Title(fallback)) + (req.isHomebrew ? "|hb" : "");
}

std::string SteamGridDbClient::cleanGameTitle(const std::string& title) {
    int dummyYear = 0;
    return stripRomTags(title, dummyYear);
}

std::string SteamGridDbClient::autoImportApiKey() {
    // Strictly read-only scan of existing CardsNX, HeliumNX, and SwitchU configs
    static constexpr const char* kPlainKeyFiles[] = {
        "sdmc:/config/CardsNX/steamgriddb.key",
        "sdmc:/config/CardsNX/sgdb.key",
        "sdmc:/switch/CardsNX/steamgriddb.key",
        "sdmc:/config/HeliumNX/steamgriddb.key",
        "sdmc:/config/HeliumNX/sgdb.key",
        "sdmc:/switch/HeliumNX/steamgriddb.key",
        "sdmc:/switch/HeliumNX/sgdb.key",
        "sdmc:/switch/HeliumNX/key.txt",
        "sdmc:/config/SwitchU/steamgriddb.key",
        "sdmc:/config/SwitchU/sgdb.key",
        "sdmc:/switch/SwitchU/steamgriddb.key",
    };
    for (const char* path : kPlainKeyFiles) {
        std::ifstream f(path);
        if (!f.is_open()) continue;
        std::string line;
        while (std::getline(f, line)) {
            std::string trimmed = trimAscii(line);
            if (isValidSgdbApiKey(trimmed)) return trimmed;
        }
    }

    static constexpr const char* kJsonFiles[] = {
        "sdmc:/config/CardsNX/settings.json",
        "sdmc:/config/CardsNX/config.json",
        "sdmc:/switch/CardsNX/settings.json",
        "sdmc:/switch/CardsNX/config.json",
        "sdmc:/config/HeliumNX/settings.json",
        "sdmc:/config/HeliumNX/config.json",
        "sdmc:/switch/HeliumNX/settings.json",
        "sdmc:/switch/HeliumNX/config.json",
        "sdmc:/config/SwitchU/settings.json",
        "sdmc:/config/SwitchU/config.json",
        "sdmc:/switch/SwitchU/settings.json",
        "sdmc:/switch/SwitchU/config.json",
    };
    for (const char* path : kJsonFiles) {
        std::ifstream f(path);
        if (!f.is_open()) continue;
        try {
            nlohmann::json j;
            f >> j;
            std::string key = extractKeyFromJsonObj(j);
            if (!key.empty()) return key;
        } catch (...) {}
    }
    return {};
}

// ═════════════════════════════════════════════════════════════════════════════
// LIFECYCLE & OPTIONS
// ═════════════════════════════════════════════════════════════════════════════

void SteamGridDbClient::initialize(const std::string& apiKey, bool autoFetch) {
    const size_t heapBytes = chrysalisHeapSizeBytes ? chrysalisHeapSizeBytes() : (192u * 1024u * 1024u);
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_apiKey = trimAscii(apiKey);
        m_autoFetch = autoFetch;
        m_preloadExhausted = false; m_ringExhausted = false;
        if (heapBytes >= 240u * 1024u * 1024u) {
            m_maxRamEntries = 32;
            m_maxRamBytes   = 36u * 1024u * 1024u;
            m_maxThumbGpuSlots = 24;
        } else if (heapBytes >= 190u * 1024u * 1024u) {
            m_maxRamEntries = 24;
            m_maxRamBytes   = 24u * 1024u * 1024u;
            m_maxThumbGpuSlots = 20;
        } else if (heapBytes >= 140u * 1024u * 1024u) {
            m_maxRamEntries = 18;
            m_maxRamBytes   = 16u * 1024u * 1024u;
            m_maxThumbGpuSlots = 16;
        } else if (heapBytes >= 112u * 1024u * 1024u) {
            m_maxRamEntries = 12;
            m_maxRamBytes   = 10u * 1024u * 1024u;
            m_maxThumbGpuSlots = 12;
        } else {
            m_maxRamEntries = 6;
            m_maxRamBytes   = 6u * 1024u * 1024u;
            m_maxThumbGpuSlots = 10;
        }
    }
    m_lastHighQuality = m_highQuality.load();
    m_authError.store(false);
    m_sgdbRateLimitUntilSec.store(0);
    m_focusedBusy.store(false);
    m_artPickerActive.store(false);
    m_autoCacheActive.store(false);
    m_autoCacheDone.store(0);
    m_autoCacheTotal.store(0);
    m_autoCacheDownloaded.store(0);
    clearAllHostBackoffs();

    loadOverrides();
    loadNegativeCache();

    logDiag("[hero] init v2.4.0 autoFetch=%d zeroKey=%d heapMiB=%zu ramCap=%zu/%zuMiB nbCap=%zu certs=%d",
            autoFetch ? 1 : 0, m_zeroKeyFallback.load() ? 1 : 0,
            heapBytes / (1024u * 1024u),
            m_maxRamEntries, m_maxRamBytes / (1024u * 1024u),
            effectiveRamNeighborCap(), hasBundledTlsCerts() ? 1 : 0);

    m_stop.store(false);
    if (!m_worker.joinable()) {
        m_worker = std::thread(&SteamGridDbClient::workerLoop, this);
    }
    if (!m_saveThread.joinable()) {
        m_saveThread = std::thread(&SteamGridDbClient::saveWorkerLoop, this);
    }
}

void SteamGridDbClient::setCoverPreloadEnabled(bool enabled) {
    m_coverPreloadEnabled.store(enabled, std::memory_order_relaxed);
}

void SteamGridDbClient::setPreloadPaused(bool paused) {
    const bool prev = m_preloadPaused.exchange(paused);
    if (paused && !prev) {
        // Release background disk-cacher sockets immediately when an overlay/Artwork Studio opens
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        if (m_bgDiskCancel) {
            m_bgDiskCancel->store(true);
            m_bgDiskCancel.reset();
        }
    } else if (!paused && prev) {
        {
            std::lock_guard<std::mutex> lk(m_mutex);
        }
        m_cv.notify_one();
        {
            std::lock_guard<std::mutex> lk(m_bulkMutex);
        }
        m_bulkCv.notify_all();
    }
}

bool SteamGridDbClient::ensureHeapHeadroom(size_t minFreeBytes) {
    if (!chrysalisFreeHeapBytes) return true;
    size_t freeNow = chrysalisFreeHeapBytes();
    if (freeNow < 28u * 1024u * 1024u) {
        trimRamCacheForPressure(0, 0);
        freeNow = chrysalisFreeHeapBytes();
    } else if (freeNow < 40u * 1024u * 1024u) {
        trimRamCacheForPressure(4, 12u * 1024u * 1024u);
        freeNow = chrysalisFreeHeapBytes();
    }
    return freeNow >= minFreeBytes;
}

size_t SteamGridDbClient::effectiveRamNeighborCap() const {
    const bool hq = m_highQuality.load(std::memory_order_relaxed);
    const size_t approxEntryBytes = hq ? (4200u * 1024u) : (1350u * 1024u);
    const size_t byBytes = std::max<size_t>(4u, m_maxRamBytes / approxEntryBytes);
    const size_t hqCap = hq ? 16u : 36u;
    return std::min({m_maxRamEntries, byBytes, hqCap});
}

bool SteamGridDbClient::isHostBackedOff(const std::string& host) const {
    if (host.empty()) return false;
    std::lock_guard<std::mutex> lk(m_hostBackoffMutex);
    auto it = m_hostBackoffUntil.find(host);
    if (it == m_hostBackoffUntil.end()) return false;
    if (nowSteadySec() < it->second) return true;
    m_hostBackoffUntil.erase(it);
    m_hostConsecErrors.erase(host);
    return false;
}

void SteamGridDbClient::recordHostError(const std::string& host) const {
    if (host.empty()) return;
    int errs = 0;
    {
        std::lock_guard<std::mutex> lk(m_hostBackoffMutex);
        errs = ++m_hostConsecErrors[host];
        if (errs >= 3) {
            m_hostBackoffUntil[host] = nowSteadySec() + 45;
        }
    }
    if (errs == 3) {
        logDiag("[net] host=%s backoff 45s after %d errs", host.c_str(), errs);
        requestDiagFlush(false);
    }
}

void SteamGridDbClient::clearHostError(const std::string& host) const {
    if (host.empty()) return;
    std::lock_guard<std::mutex> lk(m_hostBackoffMutex);
    m_hostConsecErrors.erase(host);
    m_hostBackoffUntil.erase(host);
}

void SteamGridDbClient::clearAllHostBackoffs() const {
    std::lock_guard<std::mutex> lk(m_hostBackoffMutex);
    m_hostConsecErrors.clear();
    m_hostBackoffUntil.clear();
}

void SteamGridDbClient::setOptions(const std::string& apiKey, bool autoFetch) {
    const std::string trimmedKey = trimAscii(apiKey);
    bool keyChanged = false;
    bool turnedOn = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        keyChanged = (trimmedKey != m_apiKey);
        turnedOn = (autoFetch && !m_autoFetch);
        m_apiKey = trimmedKey;
        m_autoFetch = autoFetch;
        if (keyChanged || turnedOn) {
            m_missingKeys.clear();
            m_preloadSkipped.clear();
            m_preloadAttempted.clear();
            m_coverMissingKeys.clear();
            m_preloadExhausted = false; m_ringExhausted = false;
        }
    }
    if (keyChanged) {
        m_authError.store(false);
        m_sgdbRateLimitUntilSec.store(0);
        clearAllHostBackoffs();
        clearAllNegCache();
        {
            std::lock_guard<std::mutex> lk(m_idCacheMutex);
            m_sgdbIdCache.clear();
        }
    } else if (turnedOn) {
        clearAllHostBackoffs();
        clearAllNegCache();
    }
    if (keyChanged || turnedOn) {
        {
            std::lock_guard<std::mutex> lk(m_bulkMutex);
            m_bgDiskSeenKeys.clear();
        }
        // Non-blocking focus re-evaluation if focused item currently lacks art
        if (!m_focusedKey.empty()) {
            const int gi = findGpuSet(m_focusedKey);
            if (gi < 0 || !m_sets[gi].hasHero || !m_sets[gi].hasLogo) {
                ++m_focusGen;
                m_focusedApplied = false;
                m_focusedDispatched = false;
                m_debounceTimer = 0.f;
            }
        }
        m_cv.notify_one();
    }
}

void SteamGridDbClient::setZeroKeyFallback(bool enabled) {
    const bool prev = m_zeroKeyFallback.exchange(enabled);
    if (enabled && !prev) {
        clearAllHostBackoffs();
        clearAllNegCache();
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_missingKeys.clear();
            m_preloadSkipped.clear();
            m_preloadAttempted.clear();
            m_coverMissingKeys.clear();
            m_preloadExhausted = false; m_ringExhausted = false;
        }
        {
            std::lock_guard<std::mutex> lk(m_bulkMutex);
            m_bgDiskSeenKeys.clear();
        }
        if (!m_focusedKey.empty()) {
            const int gi = findGpuSet(m_focusedKey);
            if (gi < 0 || !m_sets[gi].hasHero || !m_sets[gi].hasLogo) {
                ++m_focusGen;
                m_focusedApplied = false;
                m_focusedDispatched = false;
                m_debounceTimer = 0.f;
            }
        }
        m_cv.notify_one();
    }
}

void SteamGridDbClient::requestStop() {
    m_stop.store(true);
    m_bulkCancel.store(true);
    m_gameSearchCancel.store(true);
    ++m_bulkGen;
    ++m_autoCacheGen;
    ++m_candGen;
    ++m_applyGen;
    ++m_gameSearchGen;
    ++m_thumbGen;
    m_autoCacheActive.store(false);

    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_activeCancel) m_activeCancel->store(true);
    }
    {
        std::lock_guard<std::mutex> lk(m_saveMutex);
    }
    {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        if (m_bulkBatchCancel) m_bulkBatchCancel->store(true);
        if (m_bulkItemCancel) m_bulkItemCancel->store(true);
        if (m_autoCacheCancel) m_autoCacheCancel->store(true);
        if (m_bgDiskCancel) m_bgDiskCancel->store(true);
        m_autoCacheTargets.clear();
        m_autoCacheIdx = 0;
        m_autoCacheRunDownloaded = 0;
        m_autoCacheRunBaked = 0;
        m_autoCacheNotBeforeMs = 0;
        m_bgDiskQueue.clear();
        m_bgDiskSeenKeys.clear();
    }
    {
        std::lock_guard<std::mutex> lk(m_candMutex);
        if (m_candSearchCancel) m_candSearchCancel->store(true);
        for (auto& [k, tok] : m_candApplyCancels) {
            if (tok) tok->store(true);
        }
        m_thumbWanted.clear();
    }
    {
        std::lock_guard<std::mutex> lk(m_gameSearchMutex);
        if (m_gameSearchActiveCancel) m_gameSearchActiveCancel->store(true);
    }

    m_cv.notify_all();
    m_saveCv.notify_all();
    m_saveSpaceCv.notify_all();
    m_bulkCv.notify_all();
    m_candCv.notify_all();
    m_gameSearchCv.notify_all();
}

void SteamGridDbClient::shutdown() {
    const auto t0 = std::chrono::steady_clock::now();
    auto msSince = [](std::chrono::steady_clock::time_point a) -> long long {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - a)
            .count();
    };
    requestStop();
    const long long msSig = msSince(t0);

    const auto tCand = std::chrono::steady_clock::now();
    if (m_candThread.joinable()) m_candThread.join();
    const long long msCand = msSince(tCand);

    const auto tGs = std::chrono::steady_clock::now();
    if (m_gameSearchThread.joinable()) m_gameSearchThread.join();
    const long long msGs = msSince(tGs);

    const auto tBulk = std::chrono::steady_clock::now();
    for (auto& bt : m_bulkThreads) {
        if (bt.joinable()) bt.join();
    }
    const long long msBulk = msSince(tBulk);

    const auto tWrk = std::chrono::steady_clock::now();
    if (m_worker.joinable()) m_worker.join();
    const long long msWrk = msSince(tWrk);

    const auto tSave = std::chrono::steady_clock::now();
    if (m_saveThread.joinable()) m_saveThread.join();
    const long long msSave = msSince(tSave);

    {
        std::lock_guard<std::mutex> lk(m_httpMutex);
        if (m_sharedCurl) {
            curl_easy_cleanup(static_cast<CURL*>(m_sharedCurl));
            m_sharedCurl = nullptr;
        }
    }
    m_focusedNetWanted.store(false, std::memory_order_relaxed);

    // Persist dirty overrides & negative cache once on clean shutdown (after m_saveThread joined)
    const auto tFlush = std::chrono::steady_clock::now();
    {
        bool needFlushOverrides = false;
        {
            std::lock_guard<std::mutex> slk(m_saveMutex);
            needFlushOverrides = m_overridesDirty;
            m_overridesDirty = false;
        }
        if (needFlushOverrides) {
            std::unordered_map<std::string, GameOverride> snap;
            {
                std::lock_guard<std::mutex> olk(m_overrideMutex);
                snap = m_gameOverrides;
            }
            writeOverridesSnapshot(snap);
        }
    }
    {
        std::lock_guard<std::mutex> lk(m_negMutex);
        if (m_negDirty) {
            saveNegativeCacheLocked();
            m_negDirty = false;
        }
    }
    const long long msFlush = msSince(tFlush);
    const long long msTotal = msSince(t0);
    if (msTotal >= 50) {
        logDiag("[sgdb] shutdown total=%lldms sig=%lld cand=%lld gs=%lld bulk=%lld wrk=%lld save=%lld flush=%lld",
                msTotal, msSig, msCand, msGs, msBulk, msWrk, msSave, msFlush);
    }
    flushDiagLogToDisk(true);

    {
        std::lock_guard<std::mutex> lk(m_saveMutex);
        m_saveJobs.clear();
        m_saveQueueBytes = 0;
        m_diagFlushRequested = false;
    }
    {
        std::lock_guard<std::mutex> lk(m_candMutex);
        m_candJobs.clear();
        m_candSearchCancel.reset();
        m_candApplyCancels.clear();
        m_thumbWanted.clear();
        m_thumbCompletedUrls.clear();
        m_thumbFallbackUrls.clear();
        m_thumbReady.clear();
        m_thumbLastError.clear();
    }
    {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        m_bulkItemCancel.reset();
    }
    m_thumbDownloading.store(false, std::memory_order_relaxed);
    m_thumbLoggedFirstStart.store(false, std::memory_order_relaxed);
    m_thumbLoggedFirstDec.store(false, std::memory_order_relaxed);
    m_thumbLoggedFirstOk.store(false, std::memory_order_relaxed);
    m_evictHeroesForThumbs.store(false, std::memory_order_relaxed);
    m_artPickerActive.store(false, std::memory_order_relaxed);
    m_autoCacheDone.store(0, std::memory_order_relaxed);
    m_autoCacheTotal.store(0, std::memory_order_relaxed);
    m_autoCacheDownloaded.store(0, std::memory_order_relaxed);
    m_autoCacheCancel.reset();
    clearAllHostBackoffs();
    for (auto& s : m_sets) {
        s.hero = nxui::Texture{};
        s.logo = nxui::Texture{};
        s.cover = nxui::Texture{};
        s.key.clear();
        s.hasHero = false;
        s.hasLogo = false;
        s.hasCover = false;
        s.hasAccent = false;
        s.accentColor = nxui::Color{0.f, 0.f, 0.f, 0.f};
    }
    m_coverGpuCache.clear();
    m_thumbGpuCache.clear();
    m_ramLru.clear();
    m_ramMap.clear();
    m_ramBytes = 0;
    m_preloadAttempted.clear();
    m_prev = -1;
    m_prevHeroKey.clear();
    m_hasDisplayed = false;
    m_showPrevCrossfade = false;
    m_uploading.reset();
    m_pendingElapsedSec = 0.f;
    m_hasFocusedAccent = false;
    m_focusedAccent = nxui::Color{0.f, 0.f, 0.f, 0.f};
    m_targetAccent = nxui::Color{0.f, 0.f, 0.f, 0.f};
}

// ═════════════════════════════════════════════════════════════════════════════
// PERSISTED OVERRIDES, NEGATIVE CACHE & KEPT BACKUPS
// ═════════════════════════════════════════════════════════════════════════════

void SteamGridDbClient::loadOverrides() {
    auto tryLoadFrom = [&](const std::string& path,
                           std::unordered_map<std::string, GameOverride>& parsed) -> bool {
        std::ifstream f(path);
        if (!f.is_open()) return false;
        try {
            nlohmann::json j;
            f >> j;
            if (!j.is_object()) return false;
            parsed.clear();
            for (auto it = j.begin(); it != j.end(); ++it) {
                if (!it.value().is_object()) continue;
                const int id = it.value().value("id", 0);
                const std::string name = it.value().value("name", "");
                if (id > 0) {
                    parsed[it.key()] = GameOverride{id, name};
                }
            }
            return true;
        } catch (...) {
            return false;
        }
    };

    std::unordered_map<std::string, GameOverride> loaded;
    const bool ok = tryLoadFrom(kOverridesPath, loaded) ||
                    tryLoadFrom(std::string(kOverridesPath) + ".bak", loaded) ||
                    tryLoadFrom(kConfigOverridesPath, loaded);
    std::lock_guard<std::mutex> lk(m_overrideMutex);
    if (ok) {
        m_gameOverrides = std::move(loaded);
    } else {
        m_gameOverrides.clear();
    }
}

void SteamGridDbClient::reloadGameOverrides() {
    // Discard any queued pre-restore async write so it cannot clobber the restored file on disk.
    {
        std::lock_guard<std::mutex> slk(m_saveMutex);
        m_overridesDirty = false;
    }
    loadOverrides();
    {
        std::lock_guard<std::mutex> lk(m_idCacheMutex);
        m_sgdbIdCache.clear();
    }
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_coverMissingKeys.clear();
    }
}

void SteamGridDbClient::scheduleOverridesSave() {
    {
        std::lock_guard<std::mutex> slk(m_saveMutex);
        m_overridesDirty = true;
    }
    m_saveCv.notify_one();
}

void SteamGridDbClient::writeOverridesSnapshot(
    const std::unordered_map<std::string, GameOverride>& snap) const {
    nlohmann::json j = nlohmann::json::object();
    for (const auto& [k, ov] : snap) {
        if (ov.sgdbGameId > 0) {
            j[k] = {{"id", ov.sgdbGameId}, {"name", ov.gameName}};
        }
    }
    const std::string dump = j.dump(2);
    if (writeAtomicFile(kOverridesPath, dump.data(), dump.size(), /*keepBak=*/true)) {
        switchu::commitSdCard("sgdb_overrides");
    }
}

void SteamGridDbClient::loadNegativeCache() {
    std::ifstream f(kNegCachePath);
    if (!f.is_open()) f.open(kLegacyNegPath);
    if (!f.is_open()) return;
    const int64_t now = nowEpochSec();
    try {
        nlohmann::json j;
        f >> j;
        if (!j.is_object()) return;
        std::lock_guard<std::mutex> lk(m_negMutex);
        m_negCache.clear();
        for (auto it = j.begin(); it != j.end(); ++it) {
            if (!it.value().is_object()) continue;
            NegCacheEntry e;
            e.heroTs  = it.value().value("hero", int64_t{0});
            e.logoTs  = it.value().value("logo", int64_t{0});
            e.coverTs = it.value().value("cover", int64_t{0});
            if (e.heroTs  > 0 && (now - e.heroTs)  > kNegCacheTtlSec) e.heroTs  = 0;
            if (e.logoTs  > 0 && (now - e.logoTs)  > kNegCacheTtlSec) e.logoTs  = 0;
            if (e.coverTs > 0 && (now - e.coverTs) > kNegCacheTtlSec) e.coverTs = 0;
            if (e.heroTs || e.logoTs || e.coverTs) {
                m_negCache[it.key()] = e;
            }
        }
        m_negDirty = false;
    } catch (...) {}
}

void SteamGridDbClient::saveNegativeCacheLocked() const {
    if (m_clearing.load()) return;
    const int64_t now = nowEpochSec();
    nlohmann::json j = nlohmann::json::object();
    for (const auto& [k, e] : m_negCache) {
        const int64_t ht = (e.heroTs  > 0 && (now - e.heroTs)  <= kNegCacheTtlSec) ? e.heroTs  : 0;
        const int64_t lt = (e.logoTs  > 0 && (now - e.logoTs)  <= kNegCacheTtlSec) ? e.logoTs  : 0;
        const int64_t ct = (e.coverTs > 0 && (now - e.coverTs) <= kNegCacheTtlSec) ? e.coverTs : 0;
        if (ht || lt || ct) {
            j[k] = {{"hero", ht}, {"logo", lt}, {"cover", ct}};
        }
    }
    const std::string dump = j.dump();
    writeAtomicFile(kNegCachePath, dump.data(), dump.size());
}

bool SteamGridDbClient::isNegCached(const std::string& key, ArtAssetType type) const {
    if (key.empty()) return false;
    const int64_t now = nowEpochSec();
    std::lock_guard<std::mutex> lk(m_negMutex);
    auto it = m_negCache.find(key);
    if (it == m_negCache.end()) return false;
    int64_t ts = 0;
    switch (type) {
        case ArtAssetType::Hero:  ts = it->second.heroTs;  break;
        case ArtAssetType::Logo:  ts = it->second.logoTs;  break;
        case ArtAssetType::Cover: ts = it->second.coverTs; break;
        case ArtAssetType::Icon:  return false;
    }
    return ts > 0 && (now - ts) <= kNegCacheTtlSec;
}

void SteamGridDbClient::markNegCached(const std::string& key, ArtAssetType type) {
    if (key.empty() || m_clearing.load() || type == ArtAssetType::Icon) return;
    const int64_t now = nowEpochSec();
    {
        std::lock_guard<std::mutex> slk(m_saveMutex);
        std::lock_guard<std::mutex> lk(m_negMutex);
        auto& e = m_negCache[key];
        switch (type) {
            case ArtAssetType::Hero:  e.heroTs  = now; break;
            case ArtAssetType::Logo:  e.logoTs  = now; break;
            case ArtAssetType::Cover: e.coverTs = now; break;
            case ArtAssetType::Icon:  return;
        }
        m_negDirty = true;
    }
    m_saveCv.notify_one();
}

void SteamGridDbClient::clearNegCacheForSlot(const std::string& key, ArtAssetType type) {
    if (key.empty() || type == ArtAssetType::Icon) return;
    bool changed = false;
    {
        std::lock_guard<std::mutex> slk(m_saveMutex);
        std::lock_guard<std::mutex> lk(m_negMutex);
        auto it = m_negCache.find(key);
        if (it != m_negCache.end()) {
            switch (type) {
                case ArtAssetType::Hero:
                    if (it->second.heroTs != 0) { it->second.heroTs = 0; changed = true; }
                    break;
                case ArtAssetType::Logo:
                    if (it->second.logoTs != 0) { it->second.logoTs = 0; changed = true; }
                    break;
                case ArtAssetType::Cover:
                    if (it->second.coverTs != 0) { it->second.coverTs = 0; changed = true; }
                    break;
                case ArtAssetType::Icon:
                    break;
            }
            if (it->second.heroTs == 0 && it->second.logoTs == 0 && it->second.coverTs == 0) {
                m_negCache.erase(it);
            }
            if (changed) m_negDirty = true;
        }
    }
    if (changed) m_saveCv.notify_one();
}

void SteamGridDbClient::clearNegCacheForKey(const std::string& key) {
    if (key.empty()) return;
    bool changed = false;
    {
        std::lock_guard<std::mutex> slk(m_saveMutex);
        std::lock_guard<std::mutex> lk(m_negMutex);
        if (m_negCache.erase(key) > 0) {
            m_negDirty = true;
            changed = true;
        }
    }
    if (changed) m_saveCv.notify_one();
}

void SteamGridDbClient::clearAllNegCache() {
    {
        std::lock_guard<std::mutex> slk(m_saveMutex);
        std::lock_guard<std::mutex> lk(m_negMutex);
        m_negCache.clear();
        m_negDirty = true;
    }
    m_saveCv.notify_one();
}

void SteamGridDbClient::backupToKept(const std::string& key, ArtAssetType type) const {
    if (key.empty()) return;
    const std::string dir = std::string(Config::kSgdbCacheDir) + "/" + sanitizeKey(key);
    const std::string stem = slotFileStem(type);
    const std::string src = findExistingFast({
        dir + "/" + stem + ".img",
        dir + "/" + stem + ".png",
        dir + "/" + stem + ".jpg",
        dir + "/" + stem + ".webp"
    });
    if (src.empty()) return;
    const std::string keptDir = dir + "/kept";
    std::error_code ec;
    fs::create_directories(keptDir, ec);
    const std::string dst = keptDir + "/" + stem + ".img";
    fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
}

bool SteamGridDbClient::restoreFromKept(const std::string& key, ArtAssetType type) const {
    if (key.empty()) return false;
    const std::string dir = std::string(Config::kSgdbCacheDir) + "/" + sanitizeKey(key);
    const std::string stem = slotFileStem(type);
    const std::string keptSrc = dir + "/kept/" + stem + ".img";
    uint64_t sz = 0;
    if (!fastFileSize(keptSrc, sz)) return false;
    const std::string dst = dir + "/" + stem + ".img";
    std::error_code ec;
    fs::copy_file(keptSrc, dst, fs::copy_options::overwrite_existing, ec);
    return !ec;
}

// ═════════════════════════════════════════════════════════════════════════════
// ASYNC DISK SAVE & SAFE CACHE CLEAR WORKER
// ═════════════════════════════════════════════════════════════════════════════

void SteamGridDbClient::enqueueDiskSave(std::string cachePath, uint64_t sourceSize, const img::DecodedImage& im) {
    if (cachePath.empty() || !im.valid() || m_stop.load() || m_clearing.load()) return;
    const size_t imgBytes = im.rgba.size();
    if (imgBytes == 0) return;
    {
        std::lock_guard<std::mutex> lk(m_saveMutex);
        for (const auto& j : m_saveJobs) {
            if (j.cachePath == cachePath) return;
        }
        constexpr size_t kMaxSaveJobs = 6;
        constexpr size_t kMaxSaveQueueBytes = 8u * 1024u * 1024u;
        if (m_saveJobs.size() >= kMaxSaveJobs ||
            (!m_saveJobs.empty() && m_saveQueueBytes + imgBytes > kMaxSaveQueueBytes)) {
            return;
        }
        m_saveQueueBytes += imgBytes;
        m_saveJobs.push_back(SaveJob{std::move(cachePath), sourceSize, im});
    }
    m_saveCv.notify_one();
}

void SteamGridDbClient::enqueueDiskSaveWithBackpressure(std::string cachePath, uint64_t sourceSize,
                                                        img::DecodedImage&& im,
                                                        const std::atomic<bool>* cancel) {
    if (cachePath.empty() || !im.valid() || m_stop.load() || m_clearing.load() ||
        (cancel && cancel->load(std::memory_order_relaxed))) {
        return;
    }
    const size_t imgBytes = im.rgba.size();
    if (imgBytes == 0) return;
    constexpr size_t kMaxSaveJobs = 6;
    constexpr size_t kMaxSaveQueueBytes = 10u * 1024u * 1024u;
    {
        std::unique_lock<std::mutex> lk(m_saveMutex);
        while (!m_stop.load() && !m_clearing.load() &&
               !(cancel && cancel->load(std::memory_order_relaxed)) &&
               (m_saveJobs.size() >= kMaxSaveJobs ||
                (!m_saveJobs.empty() && m_saveQueueBytes + imgBytes > kMaxSaveQueueBytes))) {
            m_saveSpaceCv.wait_for(lk, std::chrono::milliseconds(50));
        }
        if (m_stop.load() || m_clearing.load() ||
            (cancel && cancel->load(std::memory_order_relaxed))) {
            return;
        }
        for (auto it = m_saveJobs.begin(); it != m_saveJobs.end(); ) {
            if (it->cachePath == cachePath) {
                const size_t oldSz = it->img.rgba.size();
                m_saveQueueBytes = (oldSz <= m_saveQueueBytes) ? (m_saveQueueBytes - oldSz) : 0;
                it = m_saveJobs.erase(it);
            } else {
                ++it;
            }
        }
        m_saveQueueBytes += imgBytes;
        m_saveJobs.push_back(SaveJob{std::move(cachePath), sourceSize, std::move(im)});
    }
    m_saveCv.notify_one();
}

void SteamGridDbClient::purgeSaveJobsForKey(const std::string& key, std::optional<ArtAssetType> slot) {
    if (key.empty()) return;
    const std::string skeyDir = std::string(Config::kSgdbCacheDir) + "/" + sanitizeKey(key) + "/";
    const std::string legacy = legacySanitizeKey(key);
    const std::string legacyDir = (!legacy.empty() && legacy != sanitizeKey(key))
                                      ? (std::string(Config::kSgdbCacheDir) + "/" + legacy + "/")
                                      : std::string{};
    const std::string slotPrefix = slot.has_value() ? (slotFileStem(*slot) + ".") : std::string{};
    bool erasedAny = false;
    {
        std::lock_guard<std::mutex> lk(m_saveMutex);
        for (auto it = m_saveJobs.begin(); it != m_saveJobs.end(); ) {
            bool dirMatch = (it->cachePath.rfind(skeyDir, 0) == 0) ||
                            (!legacyDir.empty() && it->cachePath.rfind(legacyDir, 0) == 0);
            bool match = dirMatch;
            if (match && !slotPrefix.empty()) {
                const size_t slash = it->cachePath.rfind('/');
                const std::string fn = (slash != std::string::npos) ? it->cachePath.substr(slash + 1) : it->cachePath;
                match = (fn.rfind(slotPrefix, 0) == 0);
            }
            if (match) {
                const size_t sz = it->img.rgba.size();
                m_saveQueueBytes = (sz <= m_saveQueueBytes) ? (m_saveQueueBytes - sz) : 0;
                it = m_saveJobs.erase(it);
                erasedAny = true;
            } else {
                ++it;
            }
        }
    }
    if (erasedAny) m_saveSpaceCv.notify_all();
}

void SteamGridDbClient::requestDiagFlush(bool urgent) const {
    if (m_stop.load(std::memory_order_relaxed)) return;
    if (!hasPendingDiagLog()) return;
    {
        std::lock_guard<std::mutex> lk(m_saveMutex);
        if (urgent) m_diagFlushRequested = true;
    }
    m_saveCv.notify_one();
}

void SteamGridDbClient::performSafeCacheClearOnSaveThread() {
    // Wait off the UI thread for decode, bulk, and Artwork Studio apply workers to observe m_clearing == true
    for (int i = 0; i < 200 && !m_stop.load() &&
                    (m_busy.load() || m_bulkActiveWorkers.load() > 0 || m_candApplying.load()); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    if (m_stop.load()) {
        m_clearing.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(m_mutex);
        }
        m_cv.notify_all();
        {
            std::lock_guard<std::mutex> lk(m_bulkMutex);
        }
        m_bulkCv.notify_all();
        {
            std::lock_guard<std::mutex> lk(m_candMutex);
        }
        m_candCv.notify_all();
        {
            std::lock_guard<std::mutex> lk(m_saveMutex);
        }
        m_saveSpaceCv.notify_all();
        return;
    }

    std::error_code ec;
    const fs::path cacheRoot(Config::kSgdbCacheDir);

    // 1. Remove generated subdirectories (heroes/, logos/, covers/, thumbs/) if present
    for (const char* sub : {"heroes", "logos", "covers", "thumbs"}) {
        fs::path p = cacheRoot / sub;
        ec.clear();
        if (fs::exists(p, ec) && !ec) {
            fs::remove_all(p, ec);
        }
    }

    // 2. Remove negative cache files (NEVER touch sgdb_overrides.json or kept/ or user files!)
    ec.clear();
    fs::remove(kNegCachePath, ec);
    ec.clear();
    fs::remove(kLegacyNegPath, ec);

    // 3. Walk per-key cache dirs safely with non-throwing increment(ec): remove ONLY generated art/raw files
    ec.clear();
    if (fs::exists(cacheRoot, ec) && !ec && fs::is_directory(cacheRoot, ec) && !ec) {
        fs::directory_iterator it(cacheRoot, ec);
        fs::directory_iterator end;
        for (; !ec && it != end; it.increment(ec)) {
            if (m_stop.load()) break;
            const std::string name = it->path().filename().string();
            if (name == "kept" || name == "sgdb_overrides.json") continue;
            std::error_code eec;
            if (it->is_directory(eec) && !eec) {
                std::error_code sec;
                fs::directory_iterator fit(it->path(), sec);
                for (; !sec && fit != end; fit.increment(sec)) {
                    if (m_stop.load()) break;
                    const std::string fn = fit->path().filename().string();
                    if (fn == "kept" || fn == "sgdb_overrides.json") continue;
                    std::error_code fec;
                    if (fit->is_regular_file(fec) && !fec && isGeneratedArtFilename(fn)) {
                        fs::remove(fit->path(), fec);
                    }
                }
                // Remove empty per-key directory only (fs::remove fails harmlessly if kept/ or user files remain)
                fs::remove(it->path(), eec);
            } else if (!eec && it->is_regular_file(eec) && !eec && isGeneratedArtFilename(name)) {
                fs::remove(it->path(), eec);
            }
        }
    }

    ec.clear();
    fs::create_directories(cacheRoot, ec);
    m_clearing.store(false, std::memory_order_release);
    m_pendingPostClearReload.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(m_mutex);
    }
    m_cv.notify_all();
    {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
    }
    m_bulkCv.notify_all();
    {
        std::lock_guard<std::mutex> lk(m_candMutex);
    }
    m_candCv.notify_all();
    {
        std::lock_guard<std::mutex> lk(m_saveMutex);
    }
    m_saveSpaceCv.notify_all();
}

void SteamGridDbClient::saveWorkerLoop() {
    moveToWorkerCores();
    while (!m_stop.load()) {
        try {
        SaveJob job;
        bool hasSaveJob = false;
        bool doClear = false;
        bool flushOverrides = false;
        bool flushNeg = false;
        bool flushLog = false;
        bool forceLog = false;
        {
            std::unique_lock<std::mutex> lk(m_saveMutex);
            auto hasWork = [&]() {
                if (m_stop.load() || m_saveClearRequested || m_overridesDirty || m_diagFlushRequested) return true;
                if (!m_saveJobs.empty()) return true;
                std::lock_guard<std::mutex> nlk(m_negMutex);
                return m_negDirty;
            };
            if (!hasWork()) {
                if (hasPendingDiagLog()) {
                    m_saveCv.wait_for(lk, std::chrono::seconds(2), [&] { return hasWork(); });
                } else {
                    m_saveCv.wait(lk, [&] { return hasWork(); });
                }
            } else if (!m_saveClearRequested && m_focusedBusy.load()) {
                // Only yield SD writes while a FOCUSED game is actively decoding (never during neighbor prefetch!)
                m_saveCv.wait_for(lk, std::chrono::milliseconds(100), [&] {
                    return m_stop.load() || m_saveClearRequested || !m_focusedBusy.load();
                });
            }
            if (m_stop.load()) break;
            if (m_saveClearRequested) {
                m_saveClearRequested = false;
                m_saveJobs.clear();
                m_saveQueueBytes = 0;
                doClear = true;
            } else if (m_overridesDirty) {
                m_overridesDirty = false;
                flushOverrides = true;
            } else if (!m_saveJobs.empty() && !m_focusedBusy.load() && !m_clearing.load()) {
                job = std::move(m_saveJobs.front());
                m_saveJobs.pop_front();
                const size_t sz = job.img.rgba.size();
                m_saveQueueBytes = (sz <= m_saveQueueBytes) ? (m_saveQueueBytes - sz) : 0;
                hasSaveJob = true;
            } else if (!m_focusedBusy.load() && !m_clearing.load()) {
                {
                    std::lock_guard<std::mutex> nlk(m_negMutex);
                    if (m_negDirty) flushNeg = true;
                }
                if (m_diagFlushRequested) {
                    m_diagFlushRequested = false;
                    flushLog = true;
                    forceLog = true;
                } else if (hasPendingDiagLog()) {
                    flushLog = true;
                }
            }
        }

        if (doClear) {
            m_saveSpaceCv.notify_all();
            performSafeCacheClearOnSaveThread();
            continue;
        }
        if (flushOverrides && !m_stop.load()) {
            std::unordered_map<std::string, GameOverride> snap;
            {
                std::lock_guard<std::mutex> olk(m_overrideMutex);
                snap = m_gameOverrides;
            }
            writeOverridesSnapshot(snap);
            continue;
        }
        if (hasSaveJob) {
            m_saveSpaceCv.notify_all();
            if (!m_stop.load() && !m_clearing.load()) {
                m_saving.store(true);
                saveChrysalisRaw(job.cachePath, job.sourceSize, job.img);
                m_saving.store(false);
            }
        }
        if (flushNeg && !m_stop.load() && !m_clearing.load()) {
            std::lock_guard<std::mutex> nlk(m_negMutex);
            if (m_negDirty) {
                saveNegativeCacheLocked();
                m_negDirty = false;
            }
        }
        if ((flushLog || hasSaveJob) && !m_stop.load()) {
            flushDiagLogToDisk(forceLog);
        }
        } catch (const std::bad_alloc&) {
            m_saving.store(false);
            trimRamCacheForPressure(0, 0);
            {
                std::lock_guard<std::mutex> lk(m_saveMutex);
                m_saveJobs.clear();
                m_saveQueueBytes = 0;
            }
            m_saveSpaceCv.notify_all();
            logDiag("[hero] OOM caught in saveWorkerLoop");
        } catch (...) {
            m_saving.store(false);
        }
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// UNIFIED LOCAL PATH RESOLUTION & PIXEL BAKING
// ═════════════════════════════════════════════════════════════════════════════

SteamGridDbClient::ResolvedPaths SteamGridDbClient::resolveLocalPathsImpl(
    const ArtRequest& req, bool findSidecars) const {
    const std::string skey = sanitizeKey(req.key);
    const std::string legacySkey = legacySanitizeKey(req.key);
    const std::string base = std::string(Config::kSgdbCacheDir) + "/" + skey;
    const std::string customBase = std::string(Config::kCustomArtDir) + "/" + skey;

    ResolvedPaths rp;

    // Single-pass POSIX readdir per existing directory instead of 18 individual stat() calls!
    auto scanArtDir = [&](const std::string& dir, bool includeCardsAliases) {
        if (dir.empty()) return;
        if (!rp.heroPath.empty() && !rp.logoPath.empty() && !rp.coverPath.empty()) return;
        DIR* d = ::opendir(dir.c_str());
        if (!d) return;

        auto heroRank = [&](const std::string& low) -> int {
            if (low == "hero.img")  return 0;
            if (low == "hero.png")  return 1;
            if (low == "hero.jpg")  return 2;
            if (low == "hero.jpeg") return 3;
            if (low == "hero.webp") return 4;
            if (includeCardsAliases) {
                if (low == "bg.img") return 5;
                if (low == "bg.jpg") return 6;
                if (low == "bg.png") return 7;
            }
            return 999;
        };
        auto logoRank = [&](const std::string& low) -> int {
            if (low == "logo.img")  return 0;
            if (low == "logo.png")  return 1;
            if (low == "logo.webp") return 2;
            if (low == "logo.jpg")  return 3;
            if (includeCardsAliases) {
                if (low == "title.png") return 4;
                if (low == "title.img") return 5;
            }
            return 999;
        };
        auto coverRank = [&](const std::string& low) -> int {
            if (low == "cover.img")  return 0;
            if (low == "cover.png")  return 1;
            if (low == "cover.jpg")  return 2;
            if (low == "cover.jpeg") return 3;
            if (low == "cover.webp") return 4;
            if (low == "grid.img")   return 5;
            if (low == "grid.png")   return 6;
            if (low == "grid.jpg")   return 7;
            if (low == "grid.webp")  return 8;
            return 999;
        };

        std::vector<std::pair<int, std::string>> hCands, lCands, cCands;
        while (struct dirent* de = ::readdir(d)) {
            const char* n = de->d_name;
            if (!n || n[0] == '.') continue;
            const std::string low = toLowerAscii(n);
            if (rp.heroPath.empty()) {
                const int r = heroRank(low);
                if (r < 999) hCands.emplace_back(r, dir + "/" + n);
            }
            if (rp.logoPath.empty()) {
                const int r = logoRank(low);
                if (r < 999) lCands.emplace_back(r, dir + "/" + n);
            }
            if (rp.coverPath.empty()) {
                const int r = coverRank(low);
                if (r < 999) cCands.emplace_back(r, dir + "/" + n);
            }
        }
        ::closedir(d);

        auto pickValidBest = [](std::vector<std::pair<int, std::string>>& cands, std::string& dst) {
            if (cands.empty()) return;
            std::sort(cands.begin(), cands.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });
            uint64_t sz = 0;
            for (const auto& [rank, path] : cands) {
                (void)rank;
                if (fastFileSize(path, sz)) {
                    dst = path;
                    return;
                }
            }
        };
        if (rp.heroPath.empty())  pickValidBest(hCands, rp.heroPath);
        if (rp.logoPath.empty())  pickValidBest(lCands, rp.logoPath);
        if (rp.coverPath.empty()) pickValidBest(cCands, rp.coverPath);
    };

    // 1. User custom_art/<skey>/ takes top priority (with legacy 64-char fallback for long keys)
    scanArtDir(customBase, false);
    if (!legacySkey.empty() && legacySkey != skey) {
        scanArtDir(std::string(Config::kCustomArtDir) + "/" + legacySkey, false);
    }

    // 2. ChrysalisNX cache
    scanArtDir(base, false);
    if (!legacySkey.empty() && legacySkey != skey) {
        scanArtDir(std::string(Config::kSgdbCacheDir) + "/" + legacySkey, false);
    }

    // 3. Existing CardsNX, SwitchU, and HeliumNX SD caches (root existence cached once!)
    if (req.titleId != 0 && (rp.heroPath.empty() || rp.logoPath.empty() || rp.coverPath.empty())) {
        char tidUpper[20]{};
        std::snprintf(tidUpper, sizeof(tidUpper), "%016llX", static_cast<unsigned long long>(req.titleId));
        const std::string customTidUpper = std::string(Config::kCustomArtDir) + "/" + tidUpper;
        if (customTidUpper != customBase) {
            scanArtDir(customTidUpper, false);
        }
#ifndef __SWITCH__
        char tidLower[20]{};
        std::snprintf(tidLower, sizeof(tidLower), "%016llx", static_cast<unsigned long long>(req.titleId));
        const std::string customTidLower = std::string(Config::kCustomArtDir) + "/" + tidLower;
        if (customTidLower != customBase && customTidLower != customTidUpper) {
            scanArtDir(customTidLower, false);
        }
#endif

        struct ExternalRoot { const char* dir; const char* prefix; bool cardsAliases; };
        static constexpr ExternalRoot kRoots[] = {
            {"sdmc:/config/CardsNX/steamgriddb", "sdmc:/config/CardsNX/steamgriddb/", true},
            {"sdmc:/config/SwitchU/steamgriddb", "sdmc:/config/SwitchU/steamgriddb/", false},
            {"sdmc:/switch/CardsNX/steamgriddb", "sdmc:/switch/CardsNX/steamgriddb/", true},
            {"sdmc:/switch/SwitchU/steamgriddb", "sdmc:/switch/SwitchU/steamgriddb/", false},
            {"sdmc:/config/HeliumNX/art",        "sdmc:/config/HeliumNX/art/",        false},
            {"sdmc:/switch/HeliumNX/art",        "sdmc:/switch/HeliumNX/art/",        false},
        };
        // 0 = unknown, 1 = missing, 2 = exists (trivial static zero-init)
        static std::atomic<int> s_rootExists[6]{};

        for (size_t ri = 0; ri < 6; ++ri) {
            if (!rp.heroPath.empty() && !rp.logoPath.empty() && !rp.coverPath.empty()) break;
            int ex = s_rootExists[ri].load(std::memory_order_relaxed);
            if (ex == 0) {
                struct stat st{};
                ex = (::stat(kRoots[ri].dir, &st) == 0 && S_ISDIR(st.st_mode)) ? 2 : 1;
                s_rootExists[ri].store(ex, std::memory_order_relaxed);
            }
            if (ex == 1) continue;
            scanArtDir(std::string(kRoots[ri].prefix) + tidUpper, kRoots[ri].cardsAliases);
#ifndef __SWITCH__
            if (rp.heroPath.empty() || rp.logoPath.empty() || rp.coverPath.empty()) {
                scanArtDir(std::string(kRoots[ri].prefix) + tidLower, kRoots[ri].cardsAliases);
            }
#endif
        }
    }

    // 4. Explicit request fallback paths (e.g., Tico ROM assets)
    uint64_t sz = 0;
    if (rp.heroPath.empty() && !req.customHeroPath.empty() && fastFileSize(req.customHeroPath, sz)) {
        rp.heroPath = req.customHeroPath;
    }
    if (rp.logoPath.empty() && !req.customLogoPath.empty() && fastFileSize(req.customLogoPath, sz)) {
        rp.logoPath = req.customLogoPath;
    }
    if (rp.coverPath.empty() && !req.customCoverPath.empty() && fastFileSize(req.customCoverPath, sz)) {
        rp.coverPath = req.customCoverPath;
    }

    if (findSidecars) {
        const bool hq = m_highQuality.load(std::memory_order_relaxed);
        if (!rp.heroPath.empty()) rp.heroSuCache = findSwitchUSidecarCache(rp.heroPath, false, hq);
        if (!rp.logoPath.empty()) rp.logoSuCache = findSwitchUSidecarCache(rp.logoPath, true, false);
        rp.sidecarsProbed = true;
    }
    rp.probed = true;
    return rp;
}

SteamGridDbClient::ResolvedPaths SteamGridDbClient::resolveLocalPathsCached(
    const ArtRequest& req, bool findSidecars) {
    ResolvedPaths cached;
    bool haveCached = false;
    {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        auto it = m_pathCache.find(req.key);
        if (it != m_pathCache.end() && it->second.probed) {
            if (!findSidecars || it->second.sidecarsProbed) return it->second;
            cached = it->second;
            haveCached = true;
        }
    }

    ResolvedPaths rp;
    if (haveCached) {
        rp = std::move(cached);
        if (findSidecars && !rp.sidecarsProbed) {
            const bool hq = m_highQuality.load(std::memory_order_relaxed);
            if (!rp.heroPath.empty()) rp.heroSuCache = findSwitchUSidecarCache(rp.heroPath, false, hq);
            if (!rp.logoPath.empty()) rp.logoSuCache = findSwitchUSidecarCache(rp.logoPath, true, false);
            rp.sidecarsProbed = true;
        }
    } else {
        rp = resolveLocalPathsImpl(req, findSidecars);
    }

    {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        m_pathCache[req.key] = rp;
    }
    return rp;
}

SteamGridDbClient::ResolvedPaths SteamGridDbClient::resolveLocalPaths(const ArtRequest& req) {
    return resolveLocalPathsCached(req, true);
}

bool SteamGridDbClient::hasLocalBoth(const ArtTarget& t) const {
    const ResolvedPaths rp = resolveLocalPathsImpl(ArtRequest::fromTarget(t), false);
    return !rp.heroPath.empty() && !rp.logoPath.empty();
}

bool SteamGridDbClient::hasLocalAll(const ArtTarget& t) const {
    const ResolvedPaths rp = resolveLocalPathsImpl(ArtRequest::fromTarget(t), false);
    return !rp.heroPath.empty() && !rp.logoPath.empty() && !rp.coverPath.empty();
}

img::DecodedImage SteamGridDbClient::bakeAssetFromBytes(
    const std::vector<uint8_t>& bytes, ArtAssetType type,
    bool rejectRemovedNotice, bool* outClearEdges) const {
    if (outClearEdges) *outClearEdges = false;
    if (bytes.size() < 32 || !img::isSupportedImageMagic(bytes.data(), bytes.size())) return {};

    try {
        // Downscale giant 4K/3840x1240 sources directly from stbi/WebP before allocating
        // a C++ vector (avoids 2x33 MiB simultaneous RGBA buffers in fake_heap!).
        const int capW = (type == ArtAssetType::Hero) ? 1920 : 1280;
        const int capH = (type == ArtAssetType::Hero) ? 1080 : 720;
        img::DecodedImage raw = img::decodeMemoryRaw(bytes.data(), bytes.size(), capW, capH);
        if (!raw.valid()) return {};
        if (rejectRemovedNotice && img::removedNotice(raw)) return {};

        switch (type) {
            case ArtAssetType::Hero: {
                const bool hq = m_highQuality.load(std::memory_order_relaxed);
                const int tw = hq ? kHeroHqW : kHeroStdW;
                const int th = hq ? kHeroHqH : kHeroStdH;
                return img::cropAndScaleHero(raw, tw, th);
            }
            case ArtAssetType::Logo: {
                const bool edgesClear = img::clearEdges(raw);
                if (outClearEdges) *outClearEdges = edgesClear;
                if (!edgesClear) {
                    img::clearBackground(raw);
                }
                img::trimClear(raw, 2);
                return img::shrinkToFitPremul(raw.rgba.data(), raw.width, raw.height, kLogoMaxW, kLogoMaxH);
            }
            case ArtAssetType::Cover: {
                return img::shrinkToFit(raw.rgba.data(), raw.width, raw.height, kCoverMaxW, kCoverMaxH);
            }
            case ArtAssetType::Icon: {
                return img::cropAndScaleHero(raw, 256, 256);
            }
        }
    } catch (const std::bad_alloc&) {
        logDiag("[hero] OOM in bakeAssetFromBytes (bytes=%zu type=%d)", bytes.size(), static_cast<int>(type));
        return {};
    }
    return {};
}

img::DecodedImage SteamGridDbClient::bakeAssetFromFile(
    const std::string& path, ArtAssetType type, const std::atomic<bool>* cancel) const {
    try {
        std::vector<uint8_t> bytes;
        if (!readFileBytesCancellable(path, bytes, cancel, m_stop)) return {};
        if (bytes.size() < 32 || !img::isSupportedImageMagic(bytes.data(), bytes.size())) return {};

        // Decode into capped RGBA and IMMEDIATELY drop the 4–16 MiB compressed PNG bytes
        // before running crop/trim/scale so compressed + decoded never overlap unnecessarily!
        const int capW = (type == ArtAssetType::Hero) ? 1920 : 1280;
        const int capH = (type == ArtAssetType::Hero) ? 1080 : 720;
        img::DecodedImage raw = img::decodeMemoryRaw(bytes.data(), bytes.size(), capW, capH);
        std::vector<uint8_t>().swap(bytes);
        if (!raw.valid()) return {};

        switch (type) {
            case ArtAssetType::Hero: {
                const bool hq = m_highQuality.load(std::memory_order_relaxed);
                const int tw = hq ? kHeroHqW : kHeroStdW;
                const int th = hq ? kHeroHqH : kHeroStdH;
                return img::cropAndScaleHero(raw, tw, th);
            }
            case ArtAssetType::Logo: {
                if (!img::clearEdges(raw)) {
                    img::clearBackground(raw);
                }
                img::trimClear(raw, 2);
                return img::shrinkToFitPremul(raw.rgba.data(), raw.width, raw.height, kLogoMaxW, kLogoMaxH);
            }
            case ArtAssetType::Cover: {
                return img::shrinkToFit(raw.rgba.data(), raw.width, raw.height, kCoverMaxW, kCoverMaxH);
            }
            case ArtAssetType::Icon: {
                return img::cropAndScaleHero(raw, 256, 256);
            }
        }
    } catch (const std::bad_alloc&) {
        logDiag("[hero] OOM in bakeAssetFromFile (type=%d)", static_cast<int>(type));
        return {};
    }
    return {};
}

bool SteamGridDbClient::tryLoadLocal(const DecodeJob& job,
                                     img::DecodedImage& outHero,
                                     img::DecodedImage& outLogo,
                                     img::DecodedImage& outCover,
                                     bool loadCover) {
    const auto& req = job.req;
    const std::atomic<bool>* cancel = job.cancel.get();
    const std::string skey = sanitizeKey(req.key);
    const std::string base = std::string(Config::kSgdbCacheDir) + "/" + skey;
    const bool hq = m_highQuality.load(std::memory_order_relaxed);

    const ResolvedPaths rp = resolveLocalPaths(req);
    if (m_stop.load() || (cancel && cancel->load())) return false;

    auto loadSlot = [&](const std::string& srcPath, const std::string& suSidecar,
                        const std::string& rawPath, const std::string& legacyRawPath,
                        ArtAssetType type) -> img::DecodedImage {
        if (srcPath.empty() || m_stop.load() || (cancel && cancel->load())) return {};
        uint64_t srcSize = 0;
        if (!fastFileSize(srcPath, srcSize)) return {};

        int maxW = hq ? kHeroHqW : kHeroStdW;
        int maxH = hq ? kHeroHqH : kHeroStdH;
        bool premul = false;
        if (type == ArtAssetType::Logo) {
            maxW = kLogoMaxW; maxH = kLogoMaxH; premul = true;
        } else if (type == ArtAssetType::Cover) {
            maxW = kCoverMaxW; maxH = kCoverMaxH;
        }

        img::DecodedImage im;
        bool downsampled = false;
        if (!rawPath.empty() &&
            tryLoadSuacRaw(rawPath, srcSize, maxW, maxH, premul, cancel, m_stop, im, downsampled)) {
            return im;
        }
        if (!legacyRawPath.empty() &&
            tryLoadSuacRaw(legacyRawPath, srcSize, maxW, maxH, premul, cancel, m_stop, im, downsampled)) {
            if (downsampled && !rawPath.empty() && !m_stop.load() && !(cancel && cancel->load())) {
                enqueueDiskSave(rawPath, srcSize, im);
            }
            return im;
        }
        // Direct SwitchU SUAC .rgba-cache fast path (hero.img.1280x720.rgba-cache / logo.img.640x180.rgba-cache):
        // Cuts load time from ~3,400ms PNG decode -> ~100ms raw read (2x box-downsampled automatically when !hq!).
        const std::string directSuac = (type == ArtAssetType::Hero)
                                           ? (srcPath + ".1280x720.rgba-cache")
                                           : (type == ArtAssetType::Logo)
                                                 ? (srcPath + ".640x180.rgba-cache")
                                                 : std::string{};
        if (!directSuac.empty() &&
            tryLoadSuacRaw(directSuac, srcSize, maxW, maxH, premul, cancel, m_stop, im, downsampled)) {
            if (downsampled && !rawPath.empty() && !m_stop.load() && !(cancel && cancel->load())) {
                enqueueDiskSave(rawPath, srcSize, im);
            }
            return im;
        }
        if (!suSidecar.empty() && suSidecar != directSuac &&
            tryLoadSuacRaw(suSidecar, srcSize, maxW, maxH, premul, cancel, m_stop, im, downsampled)) {
            if (downsampled && !rawPath.empty() && !m_stop.load() && !(cancel && cancel->load())) {
                enqueueDiskSave(rawPath, srcSize, im);
            }
            return im;
        }
        im = bakeAssetFromFile(srcPath, type, cancel);
        if (im.valid() && !rawPath.empty() && !m_stop.load() && !(cancel && cancel->load())) {
            enqueueDiskSave(rawPath, srcSize, im);
        }
        return im;
    };

    const std::string heroRawName = hq ? "/hero.1280x720.raw" : "/hero.640x360.raw";
    if (!rp.heroPath.empty()) {
        outHero = loadSlot(rp.heroPath, rp.heroSuCache,
                           base + heroRawName,
                           hq ? std::string{} : (base + "/hero.1280x720.raw"),
                           ArtAssetType::Hero);
        if (m_stop.load() || (cancel && cancel->load())) return false;
    }
    if (!rp.logoPath.empty()) {
        outLogo = loadSlot(rp.logoPath, rp.logoSuCache,
                           base + "/logo.chrysalis.raw",
                           "",
                           ArtAssetType::Logo);
        if (m_stop.load() || (cancel && cancel->load())) return false;
    }
    if (loadCover && !rp.coverPath.empty()) {
        outCover = loadSlot(rp.coverPath, "",
                            base + "/cover.300x450.raw",
                            "",
                            ArtAssetType::Cover);
        if (m_stop.load() || (cancel && cancel->load())) return false;
    }
    return outHero.valid() || outLogo.valid() || outCover.valid();
}

img::DecodedImage SteamGridDbClient::loadSingleLocalCover(const ArtRequest& req,
                                                          const std::atomic<bool>* cancel) {
    const ResolvedPaths rp = resolveLocalPaths(req);
    if (rp.coverPath.empty() || m_stop.load() || (cancel && cancel->load())) return {};
    uint64_t srcSize = 0;
    if (!fastFileSize(rp.coverPath, srcSize)) return {};

    const std::string rawPath = std::string(Config::kSgdbCacheDir) + "/" +
                                sanitizeKey(req.key) + "/cover.300x450.raw";
    img::DecodedImage im;
    bool downsampled = false;
    if (tryLoadSuacRaw(rawPath, srcSize, kCoverMaxW, kCoverMaxH, false, cancel, m_stop, im, downsampled)) {
        return im;
    }
    im = bakeAssetFromFile(rp.coverPath, ArtAssetType::Cover, cancel);
    if (im.valid() && !m_stop.load() && !(cancel && cancel->load())) {
        enqueueDiskSave(rawPath, srcSize, im);
    }
    return im;
}

// ═════════════════════════════════════════════════════════════════════════════
// GPU / RAM CACHE & ACCENT COLOR HELPERS
// ═════════════════════════════════════════════════════════════════════════════

int SteamGridDbClient::findGpuSet(const std::string& key) const {
    if (key.empty()) return -1;
    for (int i = 0; i < kGpuSlots; ++i) {
        if (m_sets[i].key == key && (m_sets[i].hasHero || m_sets[i].hasLogo || m_sets[i].hasCover))
            return i;
    }
    return -1;
}

int SteamGridDbClient::pickEvictionSlot(bool preferOccupied) const {
    const int protectedPrev = (m_showPrevCrossfade && m_heroFade < 0.999f) ? m_prev : -1;
    if (!preferOccupied) {
        // 1. Prefer any completely empty slot (zero GPU waitIdle on upload!)
        for (int i = 0; i < kGpuSlots; ++i) {
            if (i == m_current || i == m_prev || i == protectedPrev) continue;
            if (m_sets[i].key.empty() && !m_sets[i].hasHero && !m_sets[i].hasLogo && !m_sets[i].hasCover)
                return i;
        }
    }
    // 2. Evict least-recently-used slot that is neither current nor crossfade-prev
    int victim = -1;
    uint64_t bestLru = UINT64_MAX;
    for (int i = 0; i < kGpuSlots; ++i) {
        if (i == m_current || i == m_prev || i == protectedPrev) continue;
        if (preferOccupied && m_sets[i].key.empty() && !m_sets[i].hasHero &&
            !m_sets[i].hasLogo && !m_sets[i].hasCover) {
            continue;
        }
        if (m_sets[i].lastUsed < bestLru) {
            bestLru = m_sets[i].lastUsed;
            victim = i;
        }
    }
    if (victim >= 0) return victim;
    if (preferOccupied) return -1;
    for (int i = 0; i < kGpuSlots; ++i) {
        if (i != m_current && i != protectedPrev) return i;
    }
    return (m_current + 1) % kGpuSlots;
}

void SteamGridDbClient::evictExtraVram(nxui::GpuDevice& gpu) {
    // Only evict additional headroom when remaining effective VRAM budget drops below 8 MiB.
    // Use imageMemoryAvailableEffective() so 4-frame deferred frees don't trigger over-eviction!
    // NEVER evict m_thumbGpuCache here (only unused hero slots & non-focused covers!).
    if (gpu.imageMemoryAvailableEffective() >= 8u * 1024u * 1024u) return;

    // 1. Evict oldest non-focused portrait cover from cover GPU cache
    while (m_coverGpuCache.size() > 4 && gpu.imageMemoryAvailableEffective() < 8u * 1024u * 1024u) {
        auto victim = m_coverGpuCache.end();
        for (auto it = m_coverGpuCache.begin(); it != m_coverGpuCache.end(); ++it) {
            if (it->first == m_focusedKey) continue;
            if (victim == m_coverGpuCache.end() || it->second.lastUsed < victim->second.lastUsed) {
                victim = it;
            }
        }
        if (victim == m_coverGpuCache.end()) break;
        m_coverGpuCache.erase(victim);
    }
    if (gpu.imageMemoryAvailableEffective() >= 8u * 1024u * 1024u) return;

    // 2. Evict occupied unused Hero/Logo slots (never m_current or m_prev while crossfading!)
    bool evictedHero = false;
    while (gpu.imageMemoryAvailableEffective() < 8u * 1024u * 1024u) {
        const int v = pickEvictionSlot(/*preferOccupied=*/true);
        if (v < 0 || v >= kGpuSlots || v == m_current || v == m_prev) break;
        m_sets[v].key.clear();
        m_sets[v].hasHero = false;
        m_sets[v].hasLogo = false;
        m_sets[v].hasCover = false;
        m_sets[v].hasAccent = false;
        m_sets[v].lastUsed = 0;
        m_sets[v].hero = nxui::Texture{};
        m_sets[v].logo = nxui::Texture{};
        m_sets[v].cover = nxui::Texture{};
        evictedHero = true;
    }
    if (evictedHero) {
        std::lock_guard<std::mutex> lk(m_mutex);
        syncGpuKeysLocked();
    }
}

void SteamGridDbClient::evictNonCurrentArtForThumbs(nxui::GpuDevice& gpu) {
    bool evictedAny = false;
    // Evict ALL non-current Hero/Logo/Cover GPU slots (keeping m_current visible behind Artwork Studio!)
    for (int i = 0; i < kGpuSlots; ++i) {
        if (i == m_current) continue;
        if (m_sets[i].hasHero || m_sets[i].hasLogo || m_sets[i].hasCover || !m_sets[i].key.empty()) {
            m_sets[i].key.clear();
            m_sets[i].hasHero = false;
            m_sets[i].hasLogo = false;
            m_sets[i].hasCover = false;
            m_sets[i].hasAccent = false;
            m_sets[i].lastUsed = 0;
            m_sets[i].hero = nxui::Texture{};
            m_sets[i].logo = nxui::Texture{};
            m_sets[i].cover = nxui::Texture{};
            evictedAny = true;
        }
    }
    if (m_prev >= 0 && m_prev != m_current) {
        m_prev = -1;
        m_showPrevCrossfade = false;
        m_prevHeroKey.clear();
        m_heroFade = 1.f;
    }
    // Evict ALL non-focused covers from m_coverGpuCache
    for (auto it = m_coverGpuCache.begin(); it != m_coverGpuCache.end(); ) {
        if (it->first != m_focusedKey) {
            it = m_coverGpuCache.erase(it);
            evictedAny = true;
        } else {
            ++it;
        }
    }
    if (evictedAny) {
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            syncGpuKeysLocked();
        }
        logDiag("[thumb] vram evict -> used=%zu/%zu MiB",
                static_cast<size_t>(gpu.imageMemoryUsed() / (1024u * 1024u)),
                static_cast<size_t>(gpu.imageMemoryBudget() / (1024u * 1024u)));
        requestDiagFlush(false);
    }
}

void SteamGridDbClient::syncGpuKeysLocked() {
    for (int i = 0; i < kGpuSlots; ++i) {
        m_gpuSetKeys[i] = (m_sets[i].hasHero || m_sets[i].hasLogo || m_sets[i].hasCover) ? m_sets[i].key : "";
    }
}

void SteamGridDbClient::clearKeyFromGpu(const std::string& key) {
    if (key.empty()) return;
    for (int i = 0; i < kGpuSlots; ++i) {
        if (m_sets[i].key == key) {
            m_sets[i].key.clear();
            m_sets[i].hasHero = false;
            m_sets[i].hasLogo = false;
            m_sets[i].hasCover = false;
            m_sets[i].hasAccent = false;
            m_sets[i].hero = nxui::Texture{};
            m_sets[i].logo = nxui::Texture{};
            m_sets[i].cover = nxui::Texture{};
            if (i == m_prev) {
                m_prev = -1;
                m_showPrevCrossfade = false;
                m_prevHeroKey.clear();
            }
            if (i == m_current) {
                m_hasDisplayed = false;
            }
        }
    }
    m_coverGpuCache.erase(key);
}

bool SteamGridDbClient::inRamCacheLocked(const std::string& key) const {
    return m_ramMap.find(key) != m_ramMap.end();
}

bool SteamGridDbClient::copyFromRamCacheLocked(const std::string& key, DecodedEntry& out) {
    auto it = m_ramMap.find(key);
    if (it == m_ramMap.end()) return false;
    m_ramLru.splice(m_ramLru.begin(), m_ramLru, it->second);
    out = *it->second;
    out.decodeMs = 0;
    return true;
}

void SteamGridDbClient::putRamCacheLocked(DecodedEntry entry) {
    const size_t bytes = entry.approxBytes();
    if (bytes == 0) return;
    auto it = m_ramMap.find(entry.key);
    if (it != m_ramMap.end()) {
        m_ramBytes -= it->second->approxBytes();
        m_ramLru.erase(it->second);
        m_ramMap.erase(it);
    }
    m_ramLru.push_front(std::move(entry));
    m_ramMap[m_ramLru.front().key] = m_ramLru.begin();
    m_ramBytes += bytes;

    while (!m_ramLru.empty() && (m_ramLru.size() > m_maxRamEntries || m_ramBytes > m_maxRamBytes)) {
        const auto& old = m_ramLru.back();
        m_ramBytes -= old.approxBytes();
        m_ramMap.erase(old.key);
        m_ramLru.pop_back();
    }
}

void SteamGridDbClient::trimRamCacheForPressure(size_t targetEntries, size_t targetBytes) {
    std::lock_guard<std::mutex> lk(m_mutex);
    while (!m_ramLru.empty() && (m_ramLru.size() > targetEntries || m_ramBytes > targetBytes)) {
        const auto& old = m_ramLru.back();
        const size_t b = old.approxBytes();
        m_ramBytes = (b <= m_ramBytes) ? (m_ramBytes - b) : 0;
        m_ramMap.erase(old.key);
        m_ramLru.pop_back();
    }
    if (targetEntries == 0) {
        m_completedCovers.clear();
    }
}

void SteamGridDbClient::trimForSleep() {
    // Drop idle RAM hero/logo cache before sleep so Discord's wake-time READY
    // payload and GPU resume always have a clean, unfragmented heap.
    trimRamCacheForPressure(0, 0);
}

void SteamGridDbClient::recordAccent(const std::string& key, const nxui::Color& c) {
    if (key.empty() || c.a <= 0.01f) return;
    std::lock_guard<std::mutex> lk(m_accentMutex);
    m_accentByKey[key] = c;
}

void SteamGridDbClient::setFocusedAccentTarget(const nxui::Color& c, bool hasAccent) {
    if (hasAccent && c.a > 0.01f) {
        const bool hadAccent = m_hasFocusedAccent;
        m_targetAccent = c;
        m_hasFocusedAccent = true;
        if (!hadAccent) {
            m_focusedAccent = c;
        }
        ++m_accentVersion;
    } else if (m_hasFocusedAccent) {
        m_hasFocusedAccent = false;
        m_targetAccent = nxui::Color{0.f, 0.f, 0.f, 0.f};
        m_focusedAccent = nxui::Color{0.f, 0.f, 0.f, 0.f};
        ++m_accentVersion;
    }
}

nxui::Color SteamGridDbClient::focusedAccentColor() const {
    return m_hasFocusedAccent ? m_focusedAccent : nxui::Color{0.f, 0.f, 0.f, 0.f};
}

nxui::Color SteamGridDbClient::getAccentColor(const std::string& key) const {
    if (key.empty()) return nxui::Color{0.f, 0.f, 0.f, 0.f};
    std::lock_guard<std::mutex> lk(m_accentMutex);
    auto it = m_accentByKey.find(key);
    return (it != m_accentByKey.end()) ? it->second : nxui::Color{0.f, 0.f, 0.f, 0.f};
}

// ═════════════════════════════════════════════════════════════════════════════
// FOCUS, NEIGHBOR PREFETCH, COVERS & CACHE MANAGEMENT
// ═════════════════════════════════════════════════════════════════════════════

void SteamGridDbClient::setFocused(const ArtRequest& req) {
    if (req.key.empty()) {
        clearFocus();
        return;
    }
    if (req.key == m_focusedKey && !m_focusedForceNet) {
        return;
    }

    m_focusedKey = req.key;
    m_focusedReq = req;
    ++m_focusGen;
    m_focusedForceNet = false;
    m_uploading.reset();
    m_pendingElapsedSec = 0.f;

    // Immediately adopt cached accent color if already extracted
    {
        nxui::Color cachedAcc = getAccentColor(req.key);
        if (cachedAcc.a > 0.01f) {
            setFocusedAccentTarget(cachedAcc, true);
        }
    }

    // Tier 1: GPU LRU Cache Hit -> 0.000 ms instant crossfade
    const int gpuHit = findGpuSet(req.key);
    if (gpuHit >= 0) {
        m_sets[gpuHit].lastUsed = ++m_lruCounter;
        if (gpuHit != m_current) {
            m_showPrevCrossfade = m_hasDisplayed &&
                                  (m_sets[m_current].hasHero || m_sets[m_current].hasLogo);
            m_prev = m_current;
            m_prevHeroKey = (m_showPrevCrossfade && m_sets[m_prev].hasHero)
                                ? m_sets[m_prev].key
                                : std::string{};
            m_current = gpuHit;
            m_heroFade = 0.f;
        } else {
            m_heroFade = 1.f;
            m_showPrevCrossfade = false;
            m_prevHeroKey.clear();
        }
        m_hasDisplayed = true;
        m_artworkOpacityTarget = 1.f;
        m_focusedApplied = true;
        m_focusedDispatched = false;
        m_debounceTimer = 0.f;
        m_preloadGapSec = 0.06f;
        if (m_sets[gpuHit].hasAccent) {
            setFocusedAccentTarget(m_sets[gpuHit].accentColor, true);
        }
        bool shouldNotify = false;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (m_workerFocusedKey != req.key && m_activeCancel) {
                m_activeCancel->store(true);
            }
            m_workerFocusedKey = req.key;
            shouldNotify = !m_preloadExhausted && !m_ringExhausted;
            m_workerReadyForPrefetch = shouldNotify;
            m_pendingFocusedJob.reset();
            m_completedFocused.reset();
        }
        if (shouldNotify) m_cv.notify_one();
        return;
    }

    // Tier 2: Non-evicting CPU RAM Cache Hit -> ~1.5 ms GPU upload on very next frame
    {
        std::unique_lock<std::mutex> lk(m_mutex);
        m_workerFocusedKey = req.key;
        DecodedEntry ramHit;
        if (copyFromRamCacheLocked(req.key, ramHit)) {
            ramHit.generation = m_focusGen;
            ramHit.isFocused = true;
            if (ramHit.hasAccent) {
                setFocusedAccentTarget(ramHit.accentColor, true);
            }
            m_uploading = std::move(ramHit);
            m_focusedApplied = false;
            m_focusedDispatched = true;
            m_debounceTimer = 0.f;
            m_workerReadyForPrefetch = false;
            m_pendingFocusedJob.reset();
            m_completedFocused.reset();
            if (m_activeCancel) m_activeCancel->store(true);
            return;
        }

        const bool canNetwork = m_autoFetch || m_zeroKeyFallback.load();
        if (m_missingKeys.count(req.key) > 0 && !canNetwork) {
            m_showPrevCrossfade = false;
            m_prevHeroKey.clear();
            m_artworkOpacityTarget = 0.f;
            m_focusedApplied = true;
            m_focusedDispatched = false;
            m_debounceTimer = 0.f;
            const bool shouldNotify = !m_preloadExhausted && !m_ringExhausted;
            m_workerReadyForPrefetch = shouldNotify;
            m_pendingFocusedJob.reset();
            m_completedFocused.reset();
            setFocusedAccentTarget(nxui::Color{0.f, 0.f, 0.f, 0.f}, false);
            if (shouldNotify) {
                lk.unlock();
                m_cv.notify_one();
            }
            return;
        }

        // Cold miss: abort any in-flight prefetch at next 256 KiB chunk
        m_workerReadyForPrefetch = false;
        m_pendingFocusedJob.reset();
        m_completedFocused.reset();
        if (m_activeCancel) m_activeCancel->store(true);
    }

    // Snappy 30 ms debounce (skips held-direction rapid scroll while feeling instant on single taps)
    m_focusedApplied = false;
    m_focusedDispatched = false;
    m_debounceTimer = 0.030f;
}

void SteamGridDbClient::clearFocus() {
    if (m_focusedKey.empty()) return;
    m_focusedKey.clear();
    m_prevHeroKey.clear();
    ++m_focusGen;
    m_focusedApplied = true;
    m_focusedDispatched = false;
    m_debounceTimer = 0.f;
    m_pendingElapsedSec = 0.f;
    m_uploading.reset();
    m_showPrevCrossfade = false;
    m_artworkOpacityTarget = 0.f;
    setFocusedAccentTarget(nxui::Color{0.f, 0.f, 0.f, 0.f}, false);
    std::lock_guard<std::mutex> lk(m_mutex);
    m_workerFocusedKey.clear();
    m_workerReadyForPrefetch = false;
    m_pendingFocusedJob.reset();
    m_completedFocused.reset();
}

void SteamGridDbClient::setPreloadNeighbors(std::vector<ArtRequest> neighbors) {
    std::lock_guard<std::mutex> lk(m_mutex);
    const size_t cap = effectiveRamNeighborCap();
    if (neighbors.size() > cap) neighbors.resize(cap);
    m_preloadNeighbors = std::move(neighbors);
    m_preloadAttempted.clear();
    m_prefetchRingLimit = std::min<int>(static_cast<int>(m_preloadNeighbors.size()), 4);
    m_prefetchWidenTimer = 0.f;

    const bool hq = m_highQuality.load(std::memory_order_relaxed);
    const size_t needBytes = hq ? (4500u * 1024u) : (1600u * 1024u);

    int done = 0;
    size_t windowCount = 0;
    size_t windowBytes = 0;
    if (!m_workerFocusedKey.empty()) {
        auto fit = m_ramMap.find(m_workerFocusedKey);
        if (fit != m_ramMap.end()) {
            windowBytes += fit->second->approxBytes();
        }
    }

    const int tot = static_cast<int>(m_preloadNeighbors.size());
    for (const auto& nb : m_preloadNeighbors) {
        if (nb.key.empty() || nb.key == m_workerFocusedKey) {
            ++done;
            continue;
        }
        bool inGpu = false;
        for (int gi = 0; gi < kGpuSlots; ++gi) {
            if (m_gpuSetKeys[gi] == nb.key) { inGpu = true; break; }
        }
        auto rit = m_ramMap.find(nb.key);
        const bool inRam = (rit != m_ramMap.end());
        if (inRam) {
            ++windowCount;
            windowBytes += rit->second->approxBytes();
        }
        if (inGpu || inRam || m_missingKeys.count(nb.key) > 0 ||
            m_preloadSkipped.count(nb.key) > 0) {
            ++done;
        }
    }

    const bool ramWindowFull = (tot > 0) && (windowCount >= cap || windowBytes + needBytes > m_maxRamBytes);
    if (tot == 0 || done >= tot || ramWindowFull) {
        m_preloadLoaded.store(tot);
        m_preloadTotal.store(tot);
        m_preloadActive.store(false);
        m_preloadExhausted = true;
        m_ringExhausted = true;
        m_workerReadyForPrefetch = false;
        return;
    }

    m_preloadLoaded.store(done);
    m_preloadTotal.store(tot);
    m_preloadActive.store(true);
    m_preloadExhausted = false;
    m_ringExhausted = false;
    m_workerReadyForPrefetch = true;
    m_cv.notify_one();
}

PreloadProgress SteamGridDbClient::preloadProgress() const {
    const int autoTotal = m_autoCacheTotal.load(std::memory_order_acquire);
    const int autoDone  = m_autoCacheDone.load(std::memory_order_acquire);
    const bool autoAct  = m_autoCacheActive.load(std::memory_order_acquire);
    if (autoAct && autoTotal > 0 && autoDone < autoTotal) {
        return PreloadProgress{autoDone, autoTotal, true};
    }
    if (autoTotal > 0) {
        return PreloadProgress{autoTotal, autoTotal, false};
    }
    // Never expose the internal 16-entry RAM-only neighbor warmup as "Caching Art X/16";
    // keep total non-zero once neighbors are seeded so ChrysalisApp does not re-seed every frame.
    const int nbTot = m_preloadTotal.load(std::memory_order_relaxed);
    return PreloadProgress{nbTot, nbTot, false};
}

void SteamGridDbClient::forceRefresh(const std::string& key, uint64_t titleId, const std::string& gameTitle) {
    if (key.empty()) return;
    if (key == m_focusedKey && !m_focusedReq.key.empty()) {
        ArtRequest req = m_focusedReq;
        if (req.titleId == 0) req.titleId = titleId;
        if (req.title.empty()) req.title = gameTitle;
        forceRefresh(req);
    } else {
        forceRefresh(ArtRequest{key, titleId, gameTitle, "", ""});
    }
}

void SteamGridDbClient::forceRefresh(const ArtRequest& req) {
    if (req.key.empty()) return;
    const std::string& key = req.key;

    // Manual refresh resets per-host transient backoffs
    clearAllHostBackoffs();

    clearKeyFromGpu(key);
    clearNegCacheForKey(key);
    {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        m_pathCache.erase(key);
    }
    {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        m_bgDiskSeenKeys.erase(key);
    }
    {
        std::lock_guard<std::mutex> lk(m_idCacheMutex);
        const std::string ckey = idCacheKey(req);
        m_sgdbIdCache.erase(ckey);
        m_steamAppIdCache.erase(ckey);
    }
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        auto it = m_ramMap.find(key);
        if (it != m_ramMap.end()) {
            m_ramBytes -= it->second->approxBytes();
            m_ramLru.erase(it->second);
            m_ramMap.erase(it);
        }
        m_missingKeys.erase(key);
        m_preloadSkipped.erase(key);
        m_preloadAttempted.erase(key);
        m_coverMissingKeys.erase(key);
        m_preloadExhausted = false; m_ringExhausted = false;
        syncGpuKeysLocked();
        m_workerFocusedKey = key;
        m_workerReadyForPrefetch = false;
        if (m_activeCancel) m_activeCancel->store(true);
        m_pendingFocusedJob.reset();
        m_completedFocused.reset();
    }
    m_focusedKey = key;
    m_focusedReq = req;
    ++m_focusGen;
    m_focusedApplied = false;
    m_focusedDispatched = false;
    m_focusedForceNet = true;
    m_debounceTimer = 0.f;
    m_pendingElapsedSec = 0.f;
}

void SteamGridDbClient::clearLocalCacheForKey(const std::string& key) {
    if (key.empty()) return;
    purgeSaveJobsForKey(key);

    auto removeDirGenerated = [](const fs::path& dir) {
        std::error_code ec;
        if (!fs::exists(dir, ec) || ec || !fs::is_directory(dir, ec) || ec) return;
        fs::directory_iterator it(dir, ec);
        fs::directory_iterator end;
        for (; !ec && it != end; it.increment(ec)) {
            const std::string fn = it->path().filename().string();
            if (fn == "kept" || fn == "sgdb_overrides.json") continue;
            std::error_code fec;
            if (it->is_regular_file(fec) && !fec && isGeneratedArtFilename(fn)) {
                fs::remove(it->path(), fec);
            }
        }
        ec.clear();
        fs::remove(dir, ec); // Removes dir only if empty
    };

    // Remove ONLY generated art/raw files inside <kSgdbCacheDir>/<skey>; preserve kept/ & overrides!
    const std::string skey = sanitizeKey(key);
    removeDirGenerated(fs::path(Config::kSgdbCacheDir) / skey);
    const std::string legacy = legacySanitizeKey(key);
    if (!legacy.empty() && legacy != skey) {
        removeDirGenerated(fs::path(Config::kSgdbCacheDir) / legacy);
    }

    clearKeyFromGpu(key);
    clearNegCacheForKey(key);
    {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        m_pathCache.erase(key);
    }
    {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        m_bgDiskSeenKeys.erase(key);
    }
    {
        std::lock_guard<std::mutex> lk(m_accentMutex);
        m_accentByKey.erase(key);
    }
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        auto it = m_ramMap.find(key);
        if (it != m_ramMap.end()) {
            m_ramBytes -= it->second->approxBytes();
            m_ramLru.erase(it->second);
            m_ramMap.erase(it);
        }
        m_missingKeys.erase(key);
        m_preloadSkipped.erase(key);
        m_preloadAttempted.erase(key);
        m_coverMissingKeys.erase(key);
        m_preloadExhausted = false; m_ringExhausted = false;
        if (m_workerFocusedKey == key) {
            if (m_activeCancel) m_activeCancel->store(true);
            m_pendingFocusedJob.reset();
            m_completedFocused.reset();
        }
        syncGpuKeysLocked();
    }

    // Immediately refresh screen if this was the currently focused game (fixes P2 ClearArt bug!)
    if (key == m_focusedKey) {
        ++m_focusGen;
        m_uploading.reset();
        m_focusedApplied = false;
        m_focusedDispatched = false;
        m_focusedForceNet = false;
        m_debounceTimer = 0.f;
        m_pendingElapsedSec = 0.f;
        m_artworkOpacityTarget = 0.f;
        setFocusedAccentTarget(nxui::Color{0.f, 0.f, 0.f, 0.f}, false);
    }
}

void SteamGridDbClient::clearLocalCacheSlot(const std::string& key, ArtAssetType type) {
    if (key.empty()) return;
    purgeSaveJobsForKey(key, type);

    auto removeSlotInDir = [&](const std::string& dir) {
        std::error_code ec;
        const std::string stem = slotFileStem(type);
        for (const char* ext : {".img", ".png", ".jpg", ".jpeg", ".webp"}) {
            fs::remove(dir + "/" + stem + ext, ec);
            ec.clear();
        }
        if (type == ArtAssetType::Hero) {
            fs::remove(dir + "/hero.1280x720.raw", ec); ec.clear();
            fs::remove(dir + "/hero.640x360.raw", ec);  ec.clear();
        } else if (type == ArtAssetType::Logo) {
            fs::remove(dir + "/logo.chrysalis.raw", ec); ec.clear();
        } else if (type == ArtAssetType::Cover) {
            fs::remove(dir + "/cover.300x450.raw", ec); ec.clear();
            for (const char* ext : {".img", ".png", ".jpg", ".jpeg", ".webp"}) {
                fs::remove(dir + "/grid" + ext, ec);
                ec.clear();
            }
        }
    };

    const std::string skey = sanitizeKey(key);
    removeSlotInDir(std::string(Config::kSgdbCacheDir) + "/" + skey);
    const std::string legacy = legacySanitizeKey(key);
    if (!legacy.empty() && legacy != skey) {
        removeSlotInDir(std::string(Config::kSgdbCacheDir) + "/" + legacy);
    }

    clearNegCacheForSlot(key, type);
    {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        m_pathCache.erase(key);
    }
    {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        m_bgDiskSeenKeys.erase(key);
    }
    if (type == ArtAssetType::Hero || type == ArtAssetType::Cover) {
        std::lock_guard<std::mutex> lk(m_accentMutex);
        m_accentByKey.erase(key);
    }

    if (type == ArtAssetType::Cover) {
        m_coverGpuCache.erase(key);
        for (auto& s : m_sets) {
            if (s.key == key) {
                s.hasCover = false;
                s.cover = nxui::Texture{};
            }
        }
    } else if (type == ArtAssetType::Hero || type == ArtAssetType::Logo) {
        clearKeyFromGpu(key);
    }

    {
        std::lock_guard<std::mutex> lk(m_mutex);
        auto it = m_ramMap.find(key);
        if (it != m_ramMap.end()) {
            m_ramBytes -= it->second->approxBytes();
            m_ramLru.erase(it->second);
            m_ramMap.erase(it);
        }
        m_missingKeys.erase(key);
        m_preloadSkipped.erase(key);
        m_preloadAttempted.erase(key);
        if (type == ArtAssetType::Cover) {
            m_coverMissingKeys.erase(key);
        }
        m_preloadExhausted = false;
        m_ringExhausted = false;
        if (m_workerFocusedKey == key) {
            if (m_activeCancel) m_activeCancel->store(true);
            m_pendingFocusedJob.reset();
            m_completedFocused.reset();
        }
        syncGpuKeysLocked();
    }

    if (key == m_focusedKey && type != ArtAssetType::Icon) {
        ++m_focusGen;
        m_uploading.reset();
        m_focusedApplied = false;
        m_focusedDispatched = false;
        m_focusedForceNet = false;
        m_debounceTimer = 0.f;
        m_pendingElapsedSec = 0.f;
    }
}

void SteamGridDbClient::clearAllLocalCache() {
    // 100% NON-BLOCKING on UI thread (ZERO join(), ZERO sleep_for(), ZERO sync fs::remove_all!)
    ++m_cacheGen;
    cancelFetchAll();
    clearCandidateThumbs();
    clearAllHostBackoffs();
    m_autoCacheGen.fetch_add(1, std::memory_order_acq_rel);
    m_autoCacheActive.store(false, std::memory_order_release);
    m_autoCacheDone.store(0, std::memory_order_release);
    m_autoCacheTotal.store(0, std::memory_order_release);
    m_autoCacheDownloaded.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        if (m_bulkItemCancel) {
            m_bulkItemCancel->store(true, std::memory_order_release);
            m_bulkItemCancel.reset();
        }
        if (m_autoCacheCancel) {
            m_autoCacheCancel->store(true, std::memory_order_release);
            m_autoCacheCancel.reset();
        }
        m_autoCacheTargets.clear();
        m_autoCacheIdx = 0;
        m_autoCacheRunDownloaded = 0;
        m_autoCacheRunBaked = 0;
        m_autoCacheNotBeforeMs = 0;
        if (m_bgDiskCancel) {
            m_bgDiskCancel->store(true);
            m_bgDiskCancel.reset();
        }
        m_bgDiskQueue.clear();
        m_bgDiskSeenKeys.clear();
    }
    m_bulkCv.notify_all();
    ++m_candGen;
    ++m_applyGen;
    {
        std::lock_guard<std::mutex> lk(m_candMutex);
        if (m_candSearchCancel) m_candSearchCancel->store(true);
        for (auto& [k, tok] : m_candApplyCancels) {
            if (tok) tok->store(true);
        }
        m_candApplyCancels.clear();
        m_candJobs.clear();
    }

    m_clearing.store(true);
    m_uploading.reset();

    for (auto& s : m_sets) {
        s.key.clear();
        s.hasHero = false;
        s.hasLogo = false;
        s.hasCover = false;
        s.hasAccent = false;
        s.lastUsed = 0;
        s.hero = nxui::Texture{};
        s.logo = nxui::Texture{};
        s.cover = nxui::Texture{};
    }
    m_coverGpuCache.clear();
    m_prev = -1;
    m_prevHeroKey.clear();
    m_hasDisplayed = false;
    m_showPrevCrossfade = false;
    m_artworkOpacity = 0.f;
    m_artworkOpacityTarget = 0.f;
    setFocusedAccentTarget(nxui::Color{0.f, 0.f, 0.f, 0.f}, false);

    {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        m_pathCache.clear();
    }
    {
        std::lock_guard<std::mutex> lk(m_accentMutex);
        m_accentByKey.clear();
    }
    {
        std::lock_guard<std::mutex> lk(m_negMutex);
        m_negCache.clear();
        m_negDirty = false;
    }
    {
        std::lock_guard<std::mutex> lk(m_idCacheMutex);
        m_sgdbIdCache.clear();
        m_steamAppIdCache.clear();
    }
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_activeCancel) m_activeCancel->store(true);
        m_pendingFocusedJob.reset();
        m_completedFocused.reset();
        m_coverJobs.clear();
        m_coverQueuedKeys.clear();
        m_coverMissingKeys.clear();
        m_completedCovers.clear();
        m_ramMap.clear();
        m_ramLru.clear();
        m_ramBytes = 0;
        m_missingKeys.clear();
        m_preloadSkipped.clear();
        m_preloadAttempted.clear();
        m_workerReadyForPrefetch = false;
        m_preloadExhausted = false; m_ringExhausted = false;
        m_preloadLoaded.store(0);
        m_preloadActive.store(false);
        syncGpuKeysLocked();
    }
    {
        std::lock_guard<std::mutex> slk(m_saveMutex);
        m_saveJobs.clear();
        m_saveQueueBytes = 0;
        m_saveClearRequested = true;
    }
    m_saveSpaceCv.notify_all();
    m_saveCv.notify_one();
}

// ═════════════════════════════════════════════════════════════════════════════
// UI FRAME UPDATE (GPU UPLOADS, CROSSFADE, ACCENT EASING, ZERO-SPIN PREFETCH)
// ═════════════════════════════════════════════════════════════════════════════

void SteamGridDbClient::update(float dt, nxui::GpuDevice& gpu, nxui::Renderer& ren) {
    // Whenever Artwork Studio opens or clears/reloads thumbnails, immediately evict
    // all non-current Hero slots & non-focused covers (frees ~25-30 MiB GPU VRAM!).
    if (m_evictHeroesForThumbs.exchange(false, std::memory_order_relaxed)) {
        evictNonCurrentArtForThumbs(gpu);
    }

    // Detect runtime heroHighQuality toggle and reload hero textures at 1280x720 vs 640x360!
    const bool hqNow = m_highQuality.load(std::memory_order_relaxed);
    if (hqNow != m_lastHighQuality) {
        m_lastHighQuality = hqNow;
        for (auto& s : m_sets) {
            s.hasHero = false;
            s.hero = nxui::Texture{};
        }
        m_showPrevCrossfade = false;
        m_prev = -1;
        m_prevHeroKey.clear();
        {
            std::lock_guard<std::mutex> lk(m_pathMutex);
            m_pathCache.clear();
        }
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_ramMap.clear();
            m_ramLru.clear();
            m_ramBytes = 0;
            m_preloadSkipped.clear();
            m_preloadAttempted.clear();
            const size_t cap = effectiveRamNeighborCap();
            if (m_preloadNeighbors.size() > cap) m_preloadNeighbors.resize(cap);
            const int tot = static_cast<int>(m_preloadNeighbors.size());
            m_preloadLoaded.store(0);
            m_preloadTotal.store(tot);
            m_preloadActive.store(tot > 0);
            m_preloadExhausted = (tot == 0);
            m_ringExhausted = false;
            m_prefetchRingLimit = std::min<int>(tot, 4);
            m_prefetchWidenTimer = 0.f;
            syncGpuKeysLocked();
        }
        if (!m_focusedKey.empty()) {
            ++m_focusGen;
            m_uploading.reset();
            m_focusedApplied = false;
            m_focusedDispatched = false;
            m_focusedForceNet = false;
            m_debounceTimer = 0.f;
        }
    }

    // Re-trigger focused reload after async clearAllLocalCache() finishes on save thread
    if (m_pendingPostClearReload.exchange(false)) {
        if (!m_focusedKey.empty()) {
            ++m_focusGen;
            m_focusedApplied = false;
            m_focusedDispatched = false;
            m_focusedForceNet = false;
            m_debounceTimer = 0.f;
        }
    }

    if (!m_focusedApplied && !m_focusedKey.empty()) {
        m_pendingElapsedSec = std::min(10.f, m_pendingElapsedSec + dt);
    } else {
        m_pendingElapsedSec = 0.f;
    }

    if (m_heroFade < 1.f) {
        m_heroFade = std::min(1.f, m_heroFade + dt * 7.0f);
        if (m_heroFade >= 0.999f) {
            m_showPrevCrossfade = false;
            m_prevHeroKey.clear();
        }
    }

    if (m_artworkOpacity < m_artworkOpacityTarget) {
        m_artworkOpacity = std::min(m_artworkOpacityTarget, m_artworkOpacity + dt * 7.5f);
    } else if (m_artworkOpacity > m_artworkOpacityTarget) {
        m_artworkOpacity = std::max(m_artworkOpacityTarget, m_artworkOpacity - dt * 5.5f);
        if (m_artworkOpacity <= 0.005f && m_artworkOpacityTarget <= 0.f) {
            m_hasDisplayed = false;
            m_showPrevCrossfade = false;
            m_prevHeroKey.clear();
        }
    }

    // Smooth CardsNX-style exponential easing of focused dynamic accent color
    if (m_hasFocusedAccent) {
        const float diff = std::fabs(m_focusedAccent.r - m_targetAccent.r) +
                           std::fabs(m_focusedAccent.g - m_targetAccent.g) +
                           std::fabs(m_focusedAccent.b - m_targetAccent.b);
        if (diff > 0.002f) {
            const float ease = 1.0f - std::exp(-std::clamp(dt, 0.f, 0.1f) * 5.0f);
            m_focusedAccent = nxui::Color::lerp(m_focusedAccent, m_targetAccent, ease);
            ++m_accentVersion;
        } else if (diff > 0.f) {
            m_focusedAccent = m_targetAccent;
            ++m_accentVersion;
        }
    }

    // Widening-ring neighbor preloader with P0 zero-spin m_preloadExhausted guard!
    if (m_focusedApplied && !m_uploading && !m_busy.load() &&
        !m_preloadPaused.load() && !m_clearing.load()) {
        bool needNotify = false;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            const int totalNb = static_cast<int>(m_preloadNeighbors.size());
            if (!m_preloadExhausted && totalNb > 0) {
                // Widen prefetch ring smoothly every 0.45s (4 -> 10 -> full capped window)
                if (m_prefetchRingLimit < totalNb) {
                    m_prefetchWidenTimer += dt;
                    if (m_prefetchWidenTimer >= 0.45f) {
                        m_prefetchWidenTimer = 0.f;
                        if (m_prefetchRingLimit < 10) m_prefetchRingLimit = std::min(totalNb, 10);
                        else m_prefetchRingLimit = totalNb;
                        m_ringExhausted = false;
                    }
                }
                if (!m_ringExhausted) {
                    if (m_preloadGapSec > 0.f) {
                        m_preloadGapSec = std::max(0.f, m_preloadGapSec - dt);
                    }
                    if (m_preloadGapSec <= 0.f && !m_workerReadyForPrefetch) {
                        m_workerReadyForPrefetch = true;
                        needNotify = true;
                    }
                }
            }
        }
        if (needNotify) {
            m_preloadGapSec = 0.025f;
            m_cv.notify_one();
        }
    }

    // Pick up live Art Picker reload requests on UI thread
    {
        std::vector<std::string> reloadKeys;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (!m_pendingArtReloadKeys.empty()) {
                reloadKeys.swap(m_pendingArtReloadKeys);
            }
        }
        if (!reloadKeys.empty()) {
            for (const auto& rk : reloadKeys) {
                clearKeyFromGpu(rk);
            }
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                syncGpuKeysLocked();
            }
            for (const auto& rk : reloadKeys) {
                if (rk == m_focusedKey) {
                    ++m_focusGen;
                    m_uploading.reset();
                    m_focusedApplied = false;
                    m_focusedDispatched = false;
                    m_focusedForceNet = false;
                    m_debounceTimer = 0.f;
                    m_pendingElapsedSec = 0.f;
                    break;
                }
            }
        }
    }

    // Pick up completed focused decode from worker
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_completedFocused) {
            auto done = std::move(*m_completedFocused);
            m_completedFocused.reset();
            if (done.generation == m_focusGen && done.key == m_focusedKey) {
                if (done.hero.valid() || done.logo.valid() || done.cover.valid()) {
                    if (!done.partial) {
                        putRamCacheLocked(done);
                    }
                    m_uploading = std::move(done);
                } else {
                    m_showPrevCrossfade = false;
                    m_prevHeroKey.clear();
                    m_artworkOpacityTarget = 0.f;
                    m_focusedApplied = true;
                    m_preloadGapSec = 0.06f;
                    setFocusedAccentTarget(nxui::Color{0.f, 0.f, 0.f, 0.f}, false);
                }
            } else if (!done.partial && (done.hero.valid() || done.logo.valid() || done.cover.valid())) {
                bool promoteInPlace = false;
                const int existingGpu = findGpuSet(done.key);
                if (existingGpu >= 0) {
                    const auto& s = m_sets[existingGpu];
                    const bool hasMore = (done.hero.valid() && !s.hasHero) ||
                                         (done.logo.valid() && !s.hasLogo) ||
                                         (done.cover.valid() && !s.hasCover);
                    if (hasMore) {
                        if (existingGpu == m_current && done.key == m_focusedKey) {
                            promoteInPlace = true;
                        } else {
                            clearKeyFromGpu(done.key);
                            syncGpuKeysLocked();
                        }
                    }
                }
                if (promoteInPlace) {
                    putRamCacheLocked(done);
                    done.generation = m_focusGen;
                    m_uploading = std::move(done);
                } else {
                    putRamCacheLocked(std::move(done));
                }
            }
        }
    }

    auto commitSet = [&](int nextSet, bool inPlaceUpdate) {
        auto& target = m_sets[nextSet];
        target.lastUsed = ++m_lruCounter;
        if (!inPlaceUpdate) {
            m_showPrevCrossfade = m_hasDisplayed &&
                                  (m_sets[m_current].hasHero || m_sets[m_current].hasLogo);
            if (nextSet != m_current) {
                m_prev = m_current;
                m_prevHeroKey = (m_showPrevCrossfade && m_sets[m_prev].hasHero)
                                    ? m_sets[m_prev].key
                                    : std::string{};
            }
            m_current = nextSet;
            m_heroFade = 0.f;
        }
        m_hasDisplayed = target.hasHero || target.hasLogo || target.hasCover;
        m_artworkOpacityTarget = (target.hasHero || target.hasLogo) ? 1.f : 0.f;
        m_focusedApplied = true;
        m_pendingElapsedSec = 0.f;
        if (target.hasAccent) {
            setFocusedAccentTarget(target.accentColor, true);
        }
        m_uploading.reset();
        m_preloadGapSec = 0.06f;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            syncGpuKeysLocked();
            m_workerReadyForPrefetch = false;
        }
    };

    // Batch all GPU texture uploads in this frame (thumbs + hero/logo/cover + portrait covers)
    // via a single command-buffer submission so 3+ textures never stall the 2-slot upload ring!
    struct UploadBatchGuard {
        nxui::GpuDevice& g;
        bool active = false;
        explicit UploadBatchGuard(nxui::GpuDevice& dev) : g(dev) {}
        void begin() {
            if (!active) {
#ifdef NXUI_BACKEND_DEKO3D
                g.beginTextureUploadBatch();
#endif
                active = true;
            }
        }
        ~UploadBatchGuard() {
            if (active) {
#ifdef NXUI_BACKEND_DEKO3D
                g.endTextureUploadBatch();
#endif
            }
        }
    } uploadBatch(gpu);

    auto evictThumbLruEntries = [&](size_t targetSize) {
        std::vector<std::string> evictedUrls;
        while (m_thumbGpuCache.size() > targetSize) {
            auto victim = m_thumbGpuCache.end();
            for (auto it = m_thumbGpuCache.begin(); it != m_thumbGpuCache.end(); ++it) {
                if (victim == m_thumbGpuCache.end() || it->second.lastUsed < victim->second.lastUsed) {
                    victim = it;
                }
            }
            if (victim == m_thumbGpuCache.end()) break;
            evictedUrls.push_back(victim->first);
            m_thumbGpuCache.erase(victim);
        }
        if (!evictedUrls.empty()) {
            std::lock_guard<std::mutex> lk(m_candMutex);
            for (const auto& u : evictedUrls) {
                m_thumbCompletedUrls.erase(u);
            }
        }
    };

    // Upload up to 2 ready Artwork Studio thumbnails per frame BEFORE any focused Hero upload
    // so an in-flight Hero upload (early return below) NEVER blocks or skips preview uploads!
    bool poppedAnyThumb = false;
    for (int uploaded = 0; uploaded < 2; ++uploaded) {
        ThumbReady tr;
        {
            std::lock_guard<std::mutex> lk(m_candMutex);
            if (m_thumbReady.empty()) break;
            tr = std::move(m_thumbReady.front());
            m_thumbReady.pop_front();
            poppedAnyThumb = true;
        }
        const uint64_t curGen = m_thumbGen.load(std::memory_order_acquire);
        if (tr.gen != curGen) continue;

        // Guarantee >= 16 MiB effective GPU headroom BEFORE uploading any Artwork Studio thumbnail!
        if (gpu.imageMemoryAvailableEffective() < 16u * 1024u * 1024u) {
            evictNonCurrentArtForThumbs(gpu);
        }

        if (m_thumbGpuCache.size() >= m_maxThumbGpuSlots) {
            evictThumbLruEntries(m_maxThumbGpuSlots > 0 ? m_maxThumbGpuSlots - 1 : 0);
        }

        ThumbGpuSlot slot;
        slot.lastUsed = ++m_thumbLruCounter;
        if (!tr.failed && tr.img.valid()) {
            const int tw = tr.img.width;
            const int th = tr.img.height;
            uploadBatch.begin();
            bool loaded = slot.tex.loadFromPixels(gpu, ren, tr.img.rgba.data(), tw, th);
            if (!loaded) {
                // Emergency non-current hero/cover + oldest thumbnail VRAM eviction + single retry
                evictNonCurrentArtForThumbs(gpu);
                if (m_thumbGpuCache.size() > 2) {
                    evictThumbLruEntries(m_thumbGpuCache.size() / 2);
                }
                loaded = slot.tex.loadFromPixels(gpu, ren, tr.img.rgba.data(), tw, th);
            }
            slot.failed = !(loaded && slot.tex.valid());
            if (!slot.failed) {
                if (!m_thumbLoggedFirstOk.exchange(true, std::memory_order_relaxed)) {
                    logDiag("[thumb] ok w=%d h=%d used=%zu/%zu",
                            tw, th,
                            static_cast<size_t>(gpu.imageMemoryUsed()),
                            static_cast<size_t>(gpu.imageMemoryBudget()));
                    requestDiagFlush(false);
                }
            } else {
                slot.errorText = "VRAM full";
                logDiag("[thumb] gpu fail used=%zu/%zu w=%d h=%d",
                        static_cast<size_t>(gpu.imageMemoryUsed()),
                        static_cast<size_t>(gpu.imageMemoryBudget()),
                        tw, th);
                requestDiagFlush(false);
                std::lock_guard<std::mutex> lk(m_candMutex);
                if (m_thumbGen.load(std::memory_order_acquire) == curGen) {
                    char ebuf[64];
                    std::snprintf(ebuf, sizeof(ebuf), "VRAM full (%zu/%zu MiB)",
                                  static_cast<size_t>(gpu.imageMemoryUsed() / (1024u * 1024u)),
                                  static_cast<size_t>(gpu.imageMemoryBudget() / (1024u * 1024u)));
                    m_thumbLastError = ebuf;
                }
            }
        } else {
            slot.failed = true;
            slot.errorText = tr.errorText.empty() ? std::string("Preview failed") : tr.errorText;
        }
        slot.failedAtSec = slot.failed ? nowSteadySec() : 0;
        const bool okUpload = !slot.failed && slot.tex.valid();
        const std::string doneUrl = tr.url;
        m_thumbGpuCache[doneUrl] = std::move(slot);
        if (okUpload) {
            std::lock_guard<std::mutex> lk(m_candMutex);
            if (m_thumbGen.load(std::memory_order_acquire) == curGen && !m_thumbLastError.empty()) {
                bool anyFailed = false;
                for (const auto& kv : m_thumbGpuCache) {
                    if (kv.second.failed) { anyFailed = true; break; }
                }
                if (!anyFailed) m_thumbLastError.clear();
            }
        }
        // Always bump m_thumbVersion on BOTH upload success AND failure so UI refreshes immediately!
        m_thumbVersion.fetch_add(1, std::memory_order_relaxed);
    }
    if (poppedAnyThumb) {
        bool wakeCand = false;
        {
            std::lock_guard<std::mutex> lk(m_candMutex);
            wakeCand = hasNextWantedThumbLocked();
        }
        if (wakeCand) m_candCv.notify_one();
    }

    // Atomic 1-frame GPU upload of Hero + Logo + Cover
    if (m_uploading) {
        if (m_uploading->generation != m_focusGen) {
            m_uploading.reset();
        } else {
            const int existing = findGpuSet(m_uploading->key);
            const bool inPlace = (existing == m_current && m_sets[m_current].key == m_uploading->key);
            if (!inPlace) {
                evictExtraVram(gpu);
            }
            const int nextSet = inPlace ? m_current : pickEvictionSlot(false);
            auto& target = m_sets[nextSet];
            target.key = m_uploading->key;

            if (m_uploading->hero.valid()) {
                if (!(inPlace && target.hasHero && target.hero.valid())) {
                    const int hw = m_uploading->hero.width;
                    const int hh = m_uploading->hero.height;
                    uploadBatch.begin();
                    target.hasHero = target.hero.loadFromPixels(
                        gpu, ren, m_uploading->hero.rgba.data(), hw, hh);
                    logDiag("[hero] upload key=%s slot=%d hero=%dx%d ok=%d dec=%ldms",
                            target.key.c_str(), nextSet, hw, hh, target.hasHero ? 1 : 0,
                            m_uploading->decodeMs);
                }
                m_uploading->hero.rgba.clear();
                m_uploading->hero.rgba.shrink_to_fit();
            } else if (!inPlace) {
                target.hasHero = false;
                target.hero = nxui::Texture{};
            }

            if (m_uploading->logo.valid()) {
                if (!(inPlace && target.hasLogo && target.logo.valid())) {
                    uploadBatch.begin();
                    target.hasLogo = target.logo.loadFromPixels(
                        gpu, ren,
                        m_uploading->logo.rgba.data(),
                        m_uploading->logo.width,
                        m_uploading->logo.height);
                }
                m_uploading->logo.rgba.clear();
                m_uploading->logo.rgba.shrink_to_fit();
            } else if (!inPlace) {
                target.hasLogo = false;
                target.logo = nxui::Texture{};
            }

            if (m_uploading->cover.valid()) {
                if (!(inPlace && target.hasCover && target.cover.valid())) {
                    uploadBatch.begin();
                    target.hasCover = target.cover.loadFromPixels(
                        gpu, ren,
                        m_uploading->cover.rgba.data(),
                        m_uploading->cover.width,
                        m_uploading->cover.height);
                }
                m_uploading->cover.rgba.clear();
                m_uploading->cover.rgba.shrink_to_fit();
            } else if (!inPlace) {
                target.hasCover = false;
                target.cover = nxui::Texture{};
            }

            if (m_uploading->hasAccent) {
                target.accentColor = m_uploading->accentColor;
                target.hasAccent = true;
            } else if (!inPlace) {
                target.hasAccent = false;
                target.accentColor = nxui::Color{0.f, 0.f, 0.f, 0.f};
            }

            commitSet(nextSet, inPlace);
            return;
        }
    }

    // Upload up to 2 ready Portrait Covers per frame for CinemaCovers layout
    for (int uploaded = 0; uploaded < 2; ++uploaded) {
        CoverReady cr;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (m_completedCovers.empty()) break;
            cr = std::move(m_completedCovers.front());
            m_completedCovers.pop_front();
        }
        if (!cr.img.valid()) continue;
        evictExtraVram(gpu);
        while (m_coverGpuCache.size() >= kMaxCoverGpuSlots) {
            auto victim = m_coverGpuCache.end();
            for (auto it = m_coverGpuCache.begin(); it != m_coverGpuCache.end(); ++it) {
                if (it->first == m_focusedKey) continue;
                if (victim == m_coverGpuCache.end() || it->second.lastUsed < victim->second.lastUsed) {
                    victim = it;
                }
            }
            if (victim == m_coverGpuCache.end()) break;
            m_coverGpuCache.erase(victim);
        }
        CoverGpuSlot slot;
        uploadBatch.begin();
        slot.valid = slot.tex.loadFromPixels(gpu, ren, cr.img.rgba.data(), cr.img.width, cr.img.height);
        slot.lastUsed = ++m_coverLruCounter;
        if (slot.valid) {
            m_coverGpuCache[cr.key] = std::move(slot);
        }
        if (cr.hasAccent) {
            recordAccent(cr.key, cr.accentColor);
            if (cr.key == m_focusedKey && !m_hasFocusedAccent) {
                setFocusedAccentTarget(cr.accentColor, true);
            }
        }
    }

    // Dispatch debounced cold focused decode to worker
    if (!m_focusedApplied && !m_focusedDispatched && !m_focusedKey.empty() && !m_clearing.load()) {
        m_debounceTimer = std::max(0.f, m_debounceTimer - dt);
        if (m_debounceTimer <= 0.f) {
            m_focusedDispatched = true;
            auto cancel = std::make_shared<std::atomic<bool>>(false);
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                if (m_activeCancel) m_activeCancel->store(true);
                m_pendingFocusedJob = DecodeJob{
                    m_focusedReq, m_focusGen, true, m_focusedForceNet, false, cancel
                };
            }
            m_focusedForceNet = false;
            m_cv.notify_one();
        }
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// TEXTURE ACCESSORS & PORTRAIT COVER REQUESTS
// ═════════════════════════════════════════════════════════════════════════════

const nxui::Texture* SteamGridDbClient::currentHero() const {
    if (!m_hasDisplayed) return nullptr;
    const auto& s = m_sets[m_current];
    return (s.hasHero && s.hero.valid()) ? &s.hero : nullptr;
}

const nxui::Texture* SteamGridDbClient::prevHero() const {
    if (!m_showPrevCrossfade || m_prev < 0 || m_prev >= kGpuSlots || m_prev == m_current) return nullptr;
    const auto& s = m_sets[m_prev];
    return (s.hasHero && s.hero.valid()) ? &s.hero : nullptr;
}

const nxui::Texture* SteamGridDbClient::currentLogo() const {
    return currentLogoFor(m_focusedKey);
}

const nxui::Texture* SteamGridDbClient::currentLogoFor(const std::string& key) const {
    if (!m_hasDisplayed || key.empty()) return nullptr;
    const auto& s = m_sets[m_current];
    if (s.key != key) return nullptr;
    return (s.hasLogo && s.logo.valid()) ? &s.logo : nullptr;
}

const nxui::Texture* SteamGridDbClient::currentCover() const {
    if (!m_focusedKey.empty()) {
        if (m_hasDisplayed && m_sets[m_current].key == m_focusedKey &&
            m_sets[m_current].hasCover && m_sets[m_current].cover.valid()) {
            return &m_sets[m_current].cover;
        }
        auto it = m_coverGpuCache.find(m_focusedKey);
        if (it != m_coverGpuCache.end() && it->second.valid && it->second.tex.valid()) {
            return &it->second.tex;
        }
    }
    return nullptr;
}

nxui::Texture* SteamGridDbClient::getCoverTexture(const std::string& key) {
    if (key.empty()) return nullptr;
    for (auto& s : m_sets) {
        if (s.key == key && s.hasCover && s.cover.valid()) {
            s.lastUsed = ++m_lruCounter;
            return &s.cover;
        }
    }
    auto it = m_coverGpuCache.find(key);
    if (it != m_coverGpuCache.end() && it->second.valid && it->second.tex.valid()) {
        it->second.lastUsed = ++m_coverLruCounter;
        return &it->second.tex;
    }
    return nullptr;
}

bool SteamGridDbClient::hasCover(const std::string& key) const {
    if (key.empty()) return false;
    for (const auto& s : m_sets) {
        if (s.key == key && s.hasCover && s.cover.valid()) return true;
    }
    auto it = m_coverGpuCache.find(key);
    return it != m_coverGpuCache.end() && it->second.valid && it->second.tex.valid();
}

void SteamGridDbClient::requestCover(const ArtRequest& req) {
    if (req.key.empty() || m_clearing.load()) return;
    if (hasCover(req.key)) return;

    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_coverQueuedKeys.count(req.key) > 0) return;
    if (m_coverMissingKeys.count(req.key) > 0) return;

    // Fast path: if already decoded in RAM cache with a valid cover, hand straight to UI upload queue!
    auto ramIt = m_ramMap.find(req.key);
    if (ramIt != m_ramMap.end() && ramIt->second->cover.valid()) {
        if (m_completedCovers.size() < 12) {
            m_completedCovers.push_back(CoverReady{
                req.key, ramIt->second->cover,
                ramIt->second->accentColor, ramIt->second->hasAccent
            });
        }
        return;
    }

    if (m_coverJobs.size() >= kMaxCoverGpuSlots) {
        m_coverQueuedKeys.erase(m_coverJobs.front().key);
        m_coverJobs.pop_front();
    }
    m_coverJobs.push_back(req);
    m_coverQueuedKeys.insert(req.key);
    m_cv.notify_one();
}

// ═════════════════════════════════════════════════════════════════════════════
// SWITCHU-EXACT SERIALIZED FRESH-HANDLE HTTP LAYER + UNCONDITIONAL TLS FALLBACK
// ═════════════════════════════════════════════════════════════════════════════

SteamGridDbClient::HttpResult SteamGridDbClient::httpGetEx(
    const std::string& url, bool withAuth, const std::string& apiKey,
    const std::atomic<bool>* cancel, bool isSgdbApi, bool bypassBackoff,
    void* overrideCurl) const {
    HttpResult resOut;
    if (url.empty() || m_stop.load() || m_clearing.load() || (cancel && cancel->load())) return resOut;

    const std::string host = toLowerAscii(switchu::tls::hostOf(url));
    const int64_t now = nowSteadySec();
    if (isSgdbApi) {
        if (m_authError.load()) {
            resOut.status = 401;
            return resOut;
        }
        if (now < m_sgdbRateLimitUntilSec.load()) {
            resOut.status = 429;
            return resOut;
        }
    }
    if (!bypassBackoff && isHostBackedOff(host)) {
        return resOut;
    }

    // Use caller-owned dedicated CURL* (e.g. Artwork Studio candCurl / gameSearch) without
    // contending on m_httpMutex; otherwise serialize on m_sharedCurl.
    std::unique_lock<std::mutex> httpLk(m_httpMutex, std::defer_lock);
    CURL* curl = static_cast<CURL*>(overrideCurl);
    if (!curl) {
        httpLk.lock();
        if (m_stop.load() || m_clearing.load() || (cancel && cancel->load())) {
            return resOut;
        }
        if (!m_sharedCurl) {
            m_sharedCurl = curl_easy_init();
        }
        curl = static_cast<CURL*>(m_sharedCurl);
    }
    if (!curl) return resOut;
    curl_easy_reset(curl);

    const bool hasBearer = (withAuth && !apiKey.empty());
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/json");
    if (hasBearer) {
        std::string auth = "Authorization: Bearer " + apiKey;
        headers = curl_slist_append(headers, auth.c_str());
    }

    struct CurlGuard {
        CURL* c = nullptr;
        struct curl_slist* h = nullptr;
        ~CurlGuard() {
            if (c) curl_easy_reset(c);
            if (h) curl_slist_free_all(h);
        }
    } curlGuard{curl, headers};

    struct CancelCtx {
        const std::atomic<bool>* stop;
        const std::atomic<bool>* cancel;
        const std::atomic<bool>* clearing;
    } ctx{&m_stop, cancel, &m_clearing};

    HeaderParseCtx hctx{&resOut.retryAfterSec, &resOut.body, nullptr};

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    if (headers) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 4L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 4L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 18L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 250L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 10L);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Chrysalis-NX/2.4.0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeToStringCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resOut.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, headerRetryAfterCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            auto* c = static_cast<CancelCtx*>(p);
            if (!c) return 0;
            if (c->stop && c->stop->load(std::memory_order_relaxed)) return 1;
            if (c->cancel && c->cancel->load(std::memory_order_relaxed)) return 1;
            if (c->clearing && c->clearing->load(std::memory_order_relaxed)) return 1;
            return 0;
        });

    auto resetCb = [&]() {
        resOut.body.clear();
        resOut.retryAfterSec = 0;
    };
    const CURLcode rc = performTlsRequest(curl, url, resetCb, &m_stop, cancel, &m_clearing,
                                          nullptr, 0, /*allowInsecureFallback=*/!hasBearer);
    resOut.curlRc = static_cast<int>(rc);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resOut.status);

    // Reset options (preserving warm keep-alive sockets) & release lock BEFORE logging/disk I/O
    curl_easy_reset(curl);
    curlGuard.c = nullptr;
    if (curlGuard.h) { curl_slist_free_all(curlGuard.h); curlGuard.h = nullptr; }
    if (httpLk.owns_lock()) httpLk.unlock();

    if (rc == CURLE_ABORTED_BY_CALLBACK) {
        resOut.status = 0;
        resOut.body.clear();
        return resOut;
    }

    if (rc != CURLE_OK || resOut.status == 0) {
        resOut.status = 0;
        resOut.body.clear();
        if (!bypassBackoff) recordHostError(host);
        if (isSgdbApi) {
            logDiag("[sgdb] http fail host=%s rc=%d (%s)", host.c_str(), static_cast<int>(rc), curl_easy_strerror(rc));
            requestDiagFlush(false);
        }
        return resOut;
    }

    clearHostError(host);
    if (isSgdbApi && (resOut.status == 401 || resOut.status == 403)) {
        m_authError.store(true);
        resOut.body.clear();
        logDiag("[sgdb] auth error HTTP %ld", resOut.status);
        requestDiagFlush(true);
    } else if (isSgdbApi && resOut.status == 429) {
        const int waitSec = resOut.retryAfterSec > 0 ? resOut.retryAfterSec : 12;
        m_sgdbRateLimitUntilSec.store(nowSteadySec() + waitSec);
        resOut.body.clear();
        logDiag("[sgdb] rate limited 429, backoff %ds", waitSec);
        requestDiagFlush(false);
    } else if (!resOut.ok()) {
        resOut.body.clear();
    }
    return resOut;
}

bool SteamGridDbClient::downloadBytes(const std::string& url, std::vector<uint8_t>& outBytes,
                                      long& outStatus, const std::atomic<bool>* cancel,
                                      size_t maxBytes, bool bypassBackoff, int* outCurlRc) const {
    outBytes.clear();
    outStatus = 0;
    if (outCurlRc) *outCurlRc = 0;
    if (url.empty() || m_stop.load() || m_clearing.load() || (cancel && cancel->load())) return false;

    const std::string host = toLowerAscii(switchu::tls::hostOf(url));
    if (!bypassBackoff && isHostBackedOff(host)) return false;

    std::unique_lock<std::mutex> httpLk(m_httpMutex);
    if (m_stop.load() || m_clearing.load() || (cancel && cancel->load())) {
        return false;
    }

    if (!m_sharedCurl) {
        m_sharedCurl = curl_easy_init();
    }
    CURL* curl = static_cast<CURL*>(m_sharedCurl);
    if (!curl) return false;
    curl_easy_reset(curl);

    struct CurlGuard {
        CURL* c = nullptr;
        ~CurlGuard() {
            if (c) curl_easy_reset(c);
        }
    } curlGuard{curl};

    struct CancelCtx {
        const std::atomic<bool>* stop;
        const std::atomic<bool>* cancel;
        const std::atomic<bool>* clearing;
    } ctx{&m_stop, cancel, &m_clearing};

    VectorWriteCtx wctx{curl, &outBytes, maxBytes, false};
    int retryAfter = 0;
    HeaderParseCtx hctx{&retryAfter, nullptr, &outBytes};

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 4L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 4L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 250L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 12L);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Chrysalis-NX/2.4.0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeToVectorCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &wctx);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, headerRetryAfterCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            auto* c = static_cast<CancelCtx*>(p);
            if (!c) return 0;
            if (c->stop && c->stop->load(std::memory_order_relaxed)) return 1;
            if (c->cancel && c->cancel->load(std::memory_order_relaxed)) return 1;
            if (c->clearing && c->clearing->load(std::memory_order_relaxed)) return 1;
            return 0;
        });

    auto resetCb = [&]() {
        outBytes.clear();
        retryAfter = 0;
    };
    const CURLcode rc = performTlsRequest(curl, url, resetCb, &m_stop, cancel, &m_clearing);
    if (outCurlRc) *outCurlRc = static_cast<int>(rc);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &outStatus);

    curl_easy_reset(curl);
    curlGuard.c = nullptr;
    httpLk.unlock();

    if (rc == CURLE_ABORTED_BY_CALLBACK) {
        outBytes.clear();
        outStatus = 0;
        return false;
    }
    if (rc != CURLE_OK || outStatus == 0) {
        outBytes.clear();
        outStatus = 0;
        if (!bypassBackoff) recordHostError(host);
        return false;
    }

    clearHostError(host);
    if (outStatus < 200 || outStatus >= 300 || outBytes.empty()) {
        outBytes.clear();
        return false;
    }
    return true;
}

std::string SteamGridDbClient::httpGet(const std::string& url, bool withAuth,
                                       const std::string& apiKey,
                                       const std::atomic<bool>* cancel) const {
    const bool isSgdb = url.find("steamgriddb.com") != std::string::npos;
    HttpResult r = httpGetEx(url, withAuth, apiKey, cancel, isSgdb);
    return r.ok() ? r.body : std::string{};
}

bool SteamGridDbClient::downloadToFile(const std::string& url, const std::string& outPath,
                                       const std::atomic<bool>* cancel) const {
    std::vector<uint8_t> data;
    long status = 0;
    if (!downloadBytes(url, data, status, cancel, 10u * 1024u * 1024u) || data.size() < 64) {
        return false;
    }
    return writeAtomicFile(outPath, data.data(), data.size());
}

// ═════════════════════════════════════════════════════════════════════════════
// SGDB v2 MATCHING, QUALITY RANKING & ZERO-KEY WATERFALL
// ═════════════════════════════════════════════════════════════════════════════

std::vector<int> SteamGridDbClient::resolveSgdbGameIds(const ArtRequest& req,
                                                       const std::string& apiKey,
                                                       const std::atomic<bool>* cancel,
                                                       bool& outNetworkError,
                                                       bool bypassBackoff,
                                                       long* outLastHttp,
                                                       int* outLastCurlRc,
                                                       void* overrideCurl) {
    outNetworkError = false;
    if (outLastHttp) *outLastHttp = 0;
    if (outLastCurlRc) *outLastCurlRc = 0;

    // 1. Persisted manual game override ALWAYS wins (bypasses autocomplete!)
    if (const int ovId = getGameOverrideId(req.key); ovId > 0) {
        return {ovId};
    }

    if (apiKey.empty() || m_authError.load()) {
        if (m_authError.load()) {
            outNetworkError = true;
            if (outLastHttp) *outLastHttp = 401;
        }
        return {};
    }

    int queryYear = 0;
    const auto queries = buildSearchQueries(req, queryYear);
    if (queries.empty()) return {};

    // Homebrew single-word non-game blocklist guard
    if (req.isHomebrew) {
        const auto qWords = wordsOf(queries[0]);
        if (qWords.size() == 1 && isGenericHomebrewWord(qWords[0])) {
            return {};
        }
    }

    const std::string cacheKey = idCacheKey(req);
    {
        std::lock_guard<std::mutex> lk(m_idCacheMutex);
        auto it = m_sgdbIdCache.find(cacheKey);
        if (it != m_sgdbIdCache.end()) return it->second;
    }

    const bool isSwitchHint = (req.titleId != 0 && req.ticoSystem.empty() && !req.isHomebrew);
    // SwitchU-generous threshold (0.72 for real games + exact sequel number guard in titleSimilarity)
    const float minThreshold = req.isHomebrew ? 0.88f : 0.72f;

    struct ScoredId {
        int id = 0;
        float score = 0.f;
    };
    std::vector<ScoredId> matches;
    bool hadConfirmedHttp200 = false;

    for (const auto& q : queries) {
        if (m_stop.load() || (cancel && cancel->load())) return {};
        const std::string url =
            "https://www.steamgriddb.com/api/v2/search/autocomplete/" + urlEncode(q);
        HttpResult r = httpGetEx(url, true, apiKey, cancel, true, bypassBackoff, overrideCurl);
        if (outLastHttp) *outLastHttp = r.status;
        if (outLastCurlRc) *outLastCurlRc = r.curlRc;
        if (r.status == 0 || r.status == 429 || r.status >= 500 || r.status == 401 || r.status == 403) {
            outNetworkError = true;
            return {};
        }
        if (r.status != 200) continue;

        try {
            auto j = nlohmann::json::parse(r.body);
            if (!j.value("success", false) || !j.contains("data") || !j["data"].is_array()) continue;
            hadConfirmedHttp200 = true;

            for (const auto& item : j["data"]) {
                const int gid = item.value("id", 0);
                const std::string gname = item.value("name", "");
                if (gid <= 0 || gname.empty()) continue;

                const bool verified = item.value("verified", false);
                const int candYear = epochToYear(item.value("release_date", int64_t{0}));
                bool hasSwitchType = false;
                if (item.contains("types") && item["types"].is_array()) {
                    for (const auto& t : item["types"]) {
                        if (t.is_string()) {
                            const std::string ts = toLowerAscii(t.get<std::string>());
                            if (ts.find("switch") != std::string::npos || ts.find("nintendo") != std::string::npos) {
                                hasSwitchType = true;
                            }
                        }
                    }
                }

                // Score against both primary query and current fallback query; take best
                float sc = titleSimilarity(queries[0], gname, queryYear, candYear, verified, isSwitchHint, hasSwitchType);
                if (q != queries[0]) {
                    const float sc2 = titleSimilarity(q, gname, queryYear, candYear, verified, isSwitchHint, hasSwitchType) * 0.96f;
                    sc = std::max(sc, sc2);
                }
                // Also compare against edition-stripped candidate name
                const std::string cleanCand = stripEditionNoise(gname);
                if (cleanCand != gname) {
                    const float sc3 = titleSimilarity(queries[0], cleanCand, queryYear, candYear, verified, isSwitchHint, hasSwitchType) * 0.98f;
                    sc = std::max(sc, sc3);
                }

                if (sc >= minThreshold) {
                    bool updated = false;
                    for (auto& m : matches) {
                        if (m.id == gid) {
                            m.score = std::max(m.score, sc);
                            updated = true;
                            break;
                        }
                    }
                    if (!updated) matches.push_back(ScoredId{gid, sc});
                }
            }
        } catch (...) {}

        if (!matches.empty()) {
            std::sort(matches.begin(), matches.end(),
                      [](const ScoredId& a, const ScoredId& b) { return a.score > b.score; });
            if (matches[0].score >= 0.90f) break; // High-confidence match found — stop early!
        }
    }

    std::sort(matches.begin(), matches.end(),
              [](const ScoredId& a, const ScoredId& b) { return a.score > b.score; });

    // Return top 2 matched editions (multi-edition fallback if 1st lacks an asset)
    std::vector<int> ids;
    for (size_t i = 0; i < matches.size() && ids.size() < 2; ++i) {
        ids.push_back(matches[i].id);
    }

    if (hadConfirmedHttp200) {
        std::lock_guard<std::mutex> lk(m_idCacheMutex);
        m_sgdbIdCache[cacheKey] = ids;
    } else {
        outNetworkError = true;
    }
    return ids;
}

std::vector<SgdbCandidate> SteamGridDbClient::querySgdbCandidatesForGame(
    int gameId, ArtAssetType type, const std::string& apiKey, bool forPicker,
    const std::atomic<bool>* cancel, bool& outNetworkError, bool bypassBackoff,
    long* outLastHttp, int* outLastCurlRc, void* overrideCurl) const {
    outNetworkError = false;
    if (outLastHttp) *outLastHttp = 0;
    if (outLastCurlRc) *outLastCurlRc = 0;
    std::vector<SgdbCandidate> out;
    if (gameId <= 0 || apiKey.empty() || m_authError.load()) {
        if (m_authError.load()) {
            outNetworkError = true;
            if (outLastHttp) *outLastHttp = 401;
        }
        return out;
    }

    const std::string base = "https://www.steamgriddb.com/api/v2/";
    const int limit = forPicker ? 24 : 16;
    struct QuerySpec {
        std::string url;
        bool onlyIfEmpty = false;
    };
    std::vector<QuerySpec> queries;

    switch (type) {
        case ArtAssetType::Hero:
            queries.push_back({base + "heroes/game/" + std::to_string(gameId) +
                               "?dimensions=1920x620,1600x650&types=static&mimes=image/png,image/jpeg,image/webp"
                               "&nsfw=false&humor=false&limit=" + std::to_string(limit), false});
            queries.push_back({base + "heroes/game/" + std::to_string(gameId) +
                               "?types=static&mimes=image/png,image/jpeg,image/webp"
                               "&nsfw=false&humor=false&limit=" + std::to_string(limit), false});
            queries.push_back({base + "heroes/game/" + std::to_string(gameId) +
                               "?types=static&limit=" + std::to_string(limit), true});
            break;

        case ArtAssetType::Logo:
            queries.push_back({base + "logos/game/" + std::to_string(gameId) +
                               "?types=static&mimes=image/png,image/jpeg,image/webp"
                               "&nsfw=false&humor=false&limit=" + std::to_string(limit), false});
            queries.push_back({base + "logos/game/" + std::to_string(gameId) +
                               "?types=static&limit=" + std::to_string(limit), true});
            break;

        case ArtAssetType::Cover:
            // Combined portrait grid query (600x900 still ranks +50000 above 342x482/660x930)
            queries.push_back({base + "grids/game/" + std::to_string(gameId) +
                               "?dimensions=600x900,342x482,660x930&types=static&mimes=image/png,image/jpeg,image/webp"
                               "&nsfw=false&humor=false&limit=" + std::to_string(limit), false});
            queries.push_back({base + "grids/game/" + std::to_string(gameId) +
                               "?types=static&limit=" + std::to_string(limit), true});
            break;

        case ArtAssetType::Icon:
            // SwitchU-style Square Replacement Covers: 512x512 & 1024x1024 SteamGridDB grids first,
            // then SteamGridDB square icons, then any static grid fallback.
            queries.push_back({base + "grids/game/" + std::to_string(gameId) +
                               "?dimensions=512x512,1024x1024&types=static&mimes=image/png,image/jpeg,image/webp"
                               "&nsfw=false&humor=false&limit=" + std::to_string(limit), false});
            queries.push_back({base + "icons/game/" + std::to_string(gameId) +
                               "?types=static&mimes=image/png,image/jpeg,image/webp&limit=" + std::to_string(limit), false});
            queries.push_back({base + "grids/game/" + std::to_string(gameId) +
                               "?dimensions=512x512,1024x1024&types=static&limit=" + std::to_string(limit), true});
            queries.push_back({base + "grids/game/" + std::to_string(gameId) +
                               "?types=static&limit=" + std::to_string(limit), true});
            break;
    }

    struct RankedCand {
        SgdbCandidate cand;
        int64_t rank = 0;
    };
    std::vector<RankedCand> ranked;
    std::unordered_set<int> seenIds;
    std::unordered_set<std::string> seenUrls;
    bool hadConfirmedHttp200 = false;

    auto urlHasSupportedExt = [](const std::string& rawUrl) -> bool {
        std::string low = toLowerAscii(rawUrl);
        const size_t q = low.find('?');
        if (q != std::string::npos) low.resize(q);
        auto ends = [&](const char* suf) {
            const size_t n = std::strlen(suf);
            return low.size() >= n && low.compare(low.size() - n, n, suf) == 0;
        };
        return ends(".png") || ends(".jpg") || ends(".jpeg") || ends(".webp");
    };

    for (const auto& qs : queries) {
        if (m_stop.load() || (cancel && cancel->load())) return {};
        if (qs.onlyIfEmpty && !ranked.empty()) continue;

        HttpResult r = httpGetEx(qs.url, true, apiKey, cancel, true, bypassBackoff, overrideCurl);
        if (outLastHttp) *outLastHttp = r.status;
        if (outLastCurlRc) *outLastCurlRc = r.curlRc;
        if (r.status == 0 || r.status == 429 || r.status >= 500 || r.status == 401 || r.status == 403) {
            outNetworkError = true;
            return {};
        }
        if (r.status != 200) continue;

        try {
            auto j = nlohmann::json::parse(r.body);
            if (!j.value("success", false) || !j.contains("data") || !j["data"].is_array()) continue;
            hadConfirmedHttp200 = true;

            for (const auto& item : j["data"]) {
                if (!item.is_object()) continue;
                const std::string mime = (item.contains("mime") && item["mime"].is_string())
                                             ? item["mime"].get<std::string>()
                                             : std::string{};
                const std::string itemUrl = (item.contains("url") && item["url"].is_string())
                                                ? item["url"].get<std::string>()
                                                : std::string{};
                if (itemUrl.empty()) continue;
                const bool mimeOk = (mime == "image/png" || mime == "image/jpeg" || mime == "image/webp") ||
                                    (mime.empty() && urlHasSupportedExt(itemUrl));
                if (!mimeOk) continue;

                const int cid = (item.contains("id") && item["id"].is_number_integer())
                                    ? item["id"].get<int>()
                                    : 0;
                if (cid > 0 && !seenIds.insert(cid).second) continue;
                if (cid <= 0 && !seenUrls.insert(itemUrl).second) continue;

                SgdbCandidate c;
                c.id       = cid;
                c.url      = itemUrl;
                if (item.contains("thumb") && item["thumb"].is_string()) {
                    c.thumbUrl = item["thumb"].get<std::string>();
                }
                if (c.thumbUrl.empty()) c.thumbUrl = c.url;
                c.style    = (item.contains("style") && item["style"].is_string())
                                 ? item["style"].get<std::string>()
                                 : std::string("alternate");
                c.width    = (item.contains("width") && item["width"].is_number_integer())
                                 ? item["width"].get<int>()
                                 : 0;
                c.height   = (item.contains("height") && item["height"].is_number_integer())
                                 ? item["height"].get<int>()
                                 : 0;
                const int rawScore  = (item.contains("score") && item["score"].is_number_integer())
                                          ? item["score"].get<int>() : 0;
                const int upvotes   = (item.contains("upvotes") && item["upvotes"].is_number_integer())
                                          ? item["upvotes"].get<int>() : 0;
                const int downvotes = (item.contains("downvotes") && item["downvotes"].is_number_integer())
                                          ? item["downvotes"].get<int>() : 0;
                c.score = rawScore + upvotes - downvotes;
                if (item.contains("author") && item["author"].is_object() &&
                    item["author"].contains("name") && item["author"]["name"].is_string()) {
                    c.author = item["author"]["name"].get<std::string>();
                }

                int64_t rk = static_cast<int64_t>(c.score) * 100LL;
                if (type == ArtAssetType::Hero) {
                    if (c.width > 0 && c.height > 0) {
                        if (c.width >= c.height * 1.4f) rk += 100000;
                        if ((c.width == 1920 && c.height == 620) || (c.width == 1600 && c.height == 650))
                            rk += 50000;
                        if (static_cast<int64_t>(c.width) * c.height > 3840LL * 2160LL)
                            rk -= 200000;
                    }
                    if (c.style == "alternate" || c.style == "material") rk += 1500;
                } else if (type == ArtAssetType::Logo) {
                    if (mime == "image/png") rk += 100000;
                    else if (mime == "image/webp") rk += 50000;
                    if (c.style == "official") rk += 10000;
                    else if (c.style == "white" || c.style == "custom") rk += 3000;
                } else if (type == ArtAssetType::Cover) {
                    if (c.height > c.width && c.width > 0) {
                        rk += 100000;
                        const float ar = static_cast<float>(c.width) / static_cast<float>(c.height);
                        if (c.width == 600 && c.height == 900) rk += 50000;
                        else if (ar >= 0.60f && ar <= 0.72f) rk += 15000;
                    }
                } else if (type == ArtAssetType::Icon) {
                    if (c.width > 0 && c.height > 0) {
                        const float ar = static_cast<float>(c.width) / static_cast<float>(c.height);
                        if (c.width == c.height) {
                            rk += 150000;
                            if (c.width >= 512) rk += 50000;
                        } else if (ar >= 0.85f && ar <= 1.18f) {
                            rk += 80000;
                        }
                    }
                }
                ranked.push_back(RankedCand{std::move(c), rk});
            }
        } catch (...) {}

        // Stop early once we have enough choices (1+ for auto/bulk, 8+ for Artwork Studio picker)
        if ((!forPicker && !ranked.empty()) || (forPicker && ranked.size() >= 8u)) break;
    }

    if (ranked.empty() && !hadConfirmedHttp200) {
        outNetworkError = true;
    }

    std::sort(ranked.begin(), ranked.end(),
              [](const RankedCand& a, const RankedCand& b) { return a.rank > b.rank; });

    out.reserve(ranked.size());
    for (auto& rc : ranked) out.push_back(std::move(rc.cand));
    return out;
}

int SteamGridDbClient::resolveSteamAppId(const ArtRequest& req, const std::atomic<bool>* cancel,
                                         bool bypassBackoff, bool* outNetErr, void* overrideCurl) {
    if (outNetErr) *outNetErr = false;
    int queryYear = 0;
    const auto queries = buildSearchQueries(req, queryYear);
    if (queries.empty()) return -1;

    if (req.isHomebrew) {
        const auto qWords = wordsOf(queries[0]);
        if (qWords.size() == 1 && isGenericHomebrewWord(qWords[0])) return -1;
    }

    const std::string cacheKey = idCacheKey(req);
    {
        std::lock_guard<std::mutex> lk(m_idCacheMutex);
        auto it = m_steamAppIdCache.find(cacheKey);
        if (it != m_steamAppIdCache.end()) return it->second;
    }

    const float minThreshold = req.isHomebrew ? 0.88f : 0.78f;
    int bestAppId = -1;
    float bestScore = 0.f;
    bool hadHttp200 = false;

    // Limit to at most 2 Steam Store search passes to stay fast & polite
    const size_t maxPasses = std::min<size_t>(queries.size(), 2u);
    for (size_t qi = 0; qi < maxPasses; ++qi) {
        if (m_stop.load() || (cancel && cancel->load())) return -1;
        const std::string url =
            "https://store.steampowered.com/api/storesearch/?term=" + urlEncode(queries[qi]) +
            "&l=english&cc=US";
        HttpResult r = httpGetEx(url, false, "", cancel, false, bypassBackoff, overrideCurl);
        if (r.status == 0 || r.status == 429 || r.status >= 500) {
            if (outNetErr) *outNetErr = true;
            return -1; // Transient error — don't negative-cache!
        }
        if (r.status != 200) continue;

        try {
            auto j = nlohmann::json::parse(r.body);
            if (!j.contains("items") || !j["items"].is_array()) continue;
            hadHttp200 = true;
            for (const auto& item : j["items"]) {
                const int appid = item.value("id", 0);
                const std::string name = item.value("name", "");
                if (appid <= 0 || name.empty()) continue;

                float sc = titleSimilarity(queries[0], name, queryYear, 0, true, false, false);
                if (qi > 0) {
                    const float sc2 = titleSimilarity(queries[qi], name, queryYear, 0, true, false, false) * 0.96f;
                    sc = std::max(sc, sc2);
                }
                const std::string cleanName = stripEditionNoise(name);
                if (cleanName != name) {
                    const float sc3 = titleSimilarity(queries[0], cleanName, queryYear, 0, true, false, false) * 0.98f;
                    sc = std::max(sc, sc3);
                }
                if (sc >= minThreshold && sc > bestScore) {
                    bestScore = sc;
                    bestAppId = appid;
                }
            }
        } catch (...) {}

        if (bestScore >= 0.92f) break;
    }

    if (hadHttp200) {
        std::lock_guard<std::mutex> lk(m_idCacheMutex);
        m_steamAppIdCache[cacheKey] = bestAppId;
    } else if (outNetErr) {
        *outNetErr = true;
    }
    return bestAppId;
}

bool SteamGridDbClient::fetchSlotFromSgdb(const ArtRequest& req,
                                          const std::vector<int>& gameIds,
                                          ArtAssetType type,
                                          const std::string& apiKey,
                                          img::DecodedImage& outImg,
                                          bool decodeImage,
                                          const std::atomic<bool>* cancel,
                                          bool& outHardMiss,
                                          bool bypassBackoff) {
    outHardMiss = false;
    if (gameIds.empty() || apiKey.empty() || m_authError.load()) return false;

    const std::string cacheDir = std::string(Config::kSgdbCacheDir) + "/" + sanitizeKey(req.key);
    const std::string dstPath  = cacheDir + "/" + slotFileStem(type) + ".img";
    const bool hq = m_highQuality.load(std::memory_order_relaxed);
    const std::string rawPath  = (type == ArtAssetType::Hero)
                                     ? (cacheDir + (hq ? "/hero.1280x720.raw" : "/hero.640x360.raw"))
                                     : (type == ArtAssetType::Logo)
                                           ? (cacheDir + "/logo.chrysalis.raw")
                                           : (cacheDir + "/cover.300x450.raw");

    bool anyNetErr = false;
    bool hadConfirmed200Empty = false;
    std::vector<uint8_t> fallbackOpaqueBytes;

    for (int gid : gameIds) {
        if (m_stop.load() || m_clearing.load() || (cancel && cancel->load())) return false;
        bool netErr = false;
        auto cands = querySgdbCandidatesForGame(gid, type, apiKey, false, cancel, netErr, bypassBackoff);
        if (netErr) { anyNetErr = true; break; }
        if (cands.empty()) {
            hadConfirmed200Empty = true;
            continue;
        }

        int tried = 0;
        for (const auto& c : cands) {
            if (tried >= 5 || m_stop.load() || m_clearing.load() || (cancel && cancel->load())) break;
            ++tried;

            std::vector<uint8_t> bytes;
            long st = 0;
            if (!downloadBytes(c.url, bytes, st, cancel, 10u * 1024u * 1024u, bypassBackoff) || bytes.size() < 64) {
                if (st == 0 || st >= 500 || st == 429 || st == 401 || st == 403) anyNetErr = true;
                continue;
            }
            bool edgesClear = false;
            img::DecodedImage baked = bakeAssetFromBytes(bytes, type, /*rejectRemovedNotice=*/true, &edgesClear);
            if (!baked.valid()) continue;

            // For logos, prefer true transparent edges; keep only compressed bytes (not decoded pixels)
            // as opaque fallback to avoid holding both buffers across extra candidate downloads!
            if (type == ArtAssetType::Logo && !edgesClear && tried < 3) {
                if (fallbackOpaqueBytes.empty()) {
                    fallbackOpaqueBytes = std::move(bytes);
                }
                continue;
            }

            if (m_stop.load() || m_clearing.load() || (cancel && cancel->load())) return false;
            const size_t srcBytes = bytes.size();
            const bool wrote = writeAtomicFile(dstPath, bytes.data(), srcBytes);
            std::vector<uint8_t>().swap(bytes);
            if (wrote) {
                if (type == ArtAssetType::Hero) {
                    std::error_code ec;
                    fs::remove(cacheDir + (hq ? "/hero.640x360.raw" : "/hero.1280x720.raw"), ec);
                }
                if (decodeImage) {
                    enqueueDiskSave(rawPath, srcBytes, baked);
                    outImg = std::move(baked);
                } else {
                    enqueueDiskSaveWithBackpressure(rawPath, srcBytes, std::move(baked), cancel);
                }
                return true;
            }
        }
    }

    if (!fallbackOpaqueBytes.empty() && !m_stop.load() && !m_clearing.load() && !(cancel && cancel->load())) {
        img::DecodedImage fallbackImg = bakeAssetFromBytes(fallbackOpaqueBytes, type, /*rejectRemovedNotice=*/true, nullptr);
        if (fallbackImg.valid()) {
            const size_t srcBytes = fallbackOpaqueBytes.size();
            const bool wrote = writeAtomicFile(dstPath, fallbackOpaqueBytes.data(), srcBytes);
            std::vector<uint8_t>().swap(fallbackOpaqueBytes);
            if (wrote) {
                if (decodeImage) {
                    enqueueDiskSave(rawPath, srcBytes, fallbackImg);
                    outImg = std::move(fallbackImg);
                } else {
                    enqueueDiskSaveWithBackpressure(rawPath, srcBytes, std::move(fallbackImg), cancel);
                }
                return true;
            }
        }
    }

    // Confirmed miss ONLY on HTTP 200 with 0 results and zero transport/TLS/HTTP errors!
    outHardMiss = (!anyNetErr && hadConfirmed200Empty);
    return false;
}

bool SteamGridDbClient::fetchSlotZeroKey(const ArtRequest& req, ArtAssetType type,
                                         img::DecodedImage& outImg, bool decodeImage,
                                         const std::atomic<bool>* cancel,
                                         bool bypassBackoff, bool* outNetErr) {
    if (outNetErr) *outNetErr = false;
    if (!m_zeroKeyFallback.load() || m_stop.load() || (cancel && cancel->load())) return false;

    const std::string cacheDir = std::string(Config::kSgdbCacheDir) + "/" + sanitizeKey(req.key);
    const std::string dstPath  = cacheDir + "/" + slotFileStem(type) + ".img";
    const bool hq = m_highQuality.load(std::memory_order_relaxed);
    const std::string rawPath  = (type == ArtAssetType::Hero)
                                     ? (cacheDir + (hq ? "/hero.1280x720.raw" : "/hero.640x360.raw"))
                                     : (type == ArtAssetType::Logo)
                                           ? (cacheDir + "/logo.chrysalis.raw")
                                           : (cacheDir + "/cover.300x450.raw");

    bool anyNetErr = false;
    auto tryDownloadAndBake = [&](const std::string& url, bool allowSymlinkFollow) -> bool {
        if (url.empty() || m_stop.load() || (cancel && cancel->load())) return false;
        std::vector<uint8_t> bytes;
        long st = 0;
        if (!downloadBytes(url, bytes, st, cancel, 10u * 1024u * 1024u, bypassBackoff) || bytes.empty()) {
            if (st == 0 || st >= 500 || st == 429 || st == 403) anyNetErr = true;
            return false;
        }
        // Libretro GitHub symlink guard: small plain-text filename response instead of PNG magic
        if (allowSymlinkFollow && bytes.size() < 160 && !img::isSupportedImageMagic(bytes.data(), bytes.size())) {
            std::string target(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            target = trimAscii(target);
            const size_t slash = url.rfind('/');
            if (!target.empty() && target.find('/') == std::string::npos && slash != std::string::npos) {
                const std::string resolvedUrl = url.substr(0, slash + 1) + urlEncode(target);
                bytes.clear();
                if (!downloadBytes(resolvedUrl, bytes, st, cancel, 10u * 1024u * 1024u, bypassBackoff) || bytes.empty()) {
                    if (st == 0 || st >= 500 || st == 429 || st == 403) anyNetErr = true;
                    return false;
                }
            } else {
                return false;
            }
        }
        if (bytes.size() < 64 || !img::isSupportedImageMagic(bytes.data(), bytes.size())) return false;

        img::DecodedImage baked = bakeAssetFromBytes(bytes, type, /*rejectRemovedNotice=*/true, nullptr);
        if (!baked.valid()) return false;

        if (m_stop.load() || m_clearing.load() || (cancel && cancel->load())) return false;
        const size_t srcBytes = bytes.size();
        const bool wrote = writeAtomicFile(dstPath, bytes.data(), srcBytes);
        std::vector<uint8_t>().swap(bytes);
        if (!wrote) return false;
        if (type == ArtAssetType::Hero) {
            std::error_code ec;
            fs::remove(cacheDir + (hq ? "/hero.640x360.raw" : "/hero.1280x720.raw"), ec);
        }
        if (decodeImage) {
            enqueueDiskSave(rawPath, srcBytes, baked);
            outImg = std::move(baked);
        } else {
            enqueueDiskSaveWithBackpressure(rawPath, srcBytes, std::move(baked), cancel);
        }
        return true;
    };

    const std::string lrSystem = libretroSystemName(req);

    // ── Tier 3 (Tico Retro ROMs): capped strictly to 2 fast libretro probes ──
    if (!lrSystem.empty()) {
        int dummyYear = 0;
        const std::string rawTitle = !req.englishTitle.empty() ? req.englishTitle : req.title;
        const std::string cleanBase = stripRomTags(rawTitle, dummyYear);

        std::vector<std::string> nameVariants;
        auto addVar = [&](const std::string& v) {
            if (nameVariants.size() >= 2u) return;
            const std::string san = sanitizeLibretroFilename(v);
            if (san.size() < 2) return;
            for (const auto& ex : nameVariants) {
                if (ex == san) return;
            }
            nameVariants.push_back(san);
        };
        // Fast 2-probe cap: exact rawTitle (if tagged) + cleanBase (USA)
        if (rawTitle.find('(') != std::string::npos) addVar(foldUtf8Title(rawTitle));
        if (!cleanBase.empty()) {
            addVar(cleanBase + " (USA)");
        }
        if (nameVariants.empty() && !cleanBase.empty()) {
            addVar(cleanBase);
        }

        std::string lrFolder;
        if (type == ArtAssetType::Cover) {
            lrFolder = "Named_Boxarts";
        } else if (type == ArtAssetType::Hero) {
            lrFolder = "Named_Titles";
        } else if (type == ArtAssetType::Logo && lrSystem != "Sony_-_PlayStation_Portable") {
            lrFolder = "Named_Logos";
        }

        if (!lrFolder.empty()) {
            int probes = 0;
            for (const auto& nm : nameVariants) {
                if (++probes > 2) break;
                const std::string url = "https://thumbnails.libretro.com/" + lrSystem + "/" +
                                        lrFolder + "/" + urlEncode(nm) + ".png";
                if (tryDownloadAndBake(url, true)) return true;
            }
        }
        // For Tico ROMs, if Hero/Logo still missing, allow Tier 1 Steam Store fallback for multiplatform classics
        if (type == ArtAssetType::Cover) {
            if (outNetErr) *outNetErr = anyNetErr;
            return false;
        }
    }

    // ── Tier 1 (Multiplatform / Switch / Ports): Steam Store Zero-Key + Fastly CDN ──
    bool steamNetErr = false;
    const int appId = resolveSteamAppId(req, cancel, bypassBackoff, &steamNetErr);
    if (steamNetErr) anyNetErr = true;
    if (appId > 0) {
        const std::string baseCdn =
            "https://shared.fastly.steamstatic.com/store_item_assets/steam/apps/" +
            std::to_string(appId) + "/";
        if (type == ArtAssetType::Hero) {
            if (tryDownloadAndBake(baseCdn + "library_hero.jpg", false)) return true;
        } else if (type == ArtAssetType::Logo) {
            if (tryDownloadAndBake(baseCdn + "logo_2x.png", false)) return true;
            if (tryDownloadAndBake(baseCdn + "logo.png", false)) return true;
        } else if (type == ArtAssetType::Cover) {
            if (tryDownloadAndBake(baseCdn + "library_600x900_2x.jpg", false)) return true;
            if (tryDownloadAndBake(baseCdn + "library_600x900.jpg", false)) return true;
        }
    }

    // ── Tier 2 (Switch TitleID Direct — 100% exact for Nintendo 1st-party!) ──
    if (req.titleId != 0 && !req.isHomebrew && req.ticoSystem.empty()) {
        char tidUpper[20]{};
        std::snprintf(tidUpper, sizeof(tidUpper), "%016llX", static_cast<unsigned long long>(req.titleId));
        if (type == ArtAssetType::Hero) {
            if (tryDownloadAndBake(std::string("https://api.nlib.cc/nx/") + tidUpper + "/banner/1280/720", false))
                return true;
            if (tryDownloadAndBake(std::string("https://tinfoil.media/thi/") + tidUpper + "/1280/720/", false))
                return true;
        } else if (type == ArtAssetType::Cover) {
            if (tryDownloadAndBake(std::string("https://tinfoil.media/ti/") + tidUpper + "/600/900/", false))
                return true;
        }
    }

    if (outNetErr) *outNetErr = anyNetErr;
    return false;
}

bool SteamGridDbClient::fetchFromApi(const ArtRequest& req, bool forceNetwork,
                                     bool wantHero, bool wantLogo, bool wantCover,
                                     img::DecodedImage& outHero,
                                     img::DecodedImage& outLogo,
                                     img::DecodedImage& outCover,
                                     bool decodeImages,
                                     const std::atomic<bool>* cancel,
                                     bool* outHadNetErr,
                                     bool allowSgdbWithoutAutoFetch) {
    if (outHadNetErr) *outHadNetErr = false;
    std::string apiKey;
    bool autoFetch = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        apiKey = m_apiKey;
        autoFetch = m_autoFetch;
    }

    const bool useSgdb = !apiKey.empty() && !m_authError.load() &&
                         (autoFetch || forceNetwork || allowSgdbWithoutAutoFetch);
    const bool allowZeroKey = m_zeroKeyFallback.load();

    if (!useSgdb && !allowZeroKey) return false;
    if (m_stop.load() || (cancel && cancel->load())) return false;

    // Respect per-slot 24-hour confirmed-miss negative cache unless forceNetwork
    const bool needHero  = wantHero  && !outHero.valid()  && (forceNetwork || !isNegCached(req.key, ArtAssetType::Hero));
    const bool needLogo  = wantLogo  && !outLogo.valid()  && (forceNetwork || !isNegCached(req.key, ArtAssetType::Logo));
    const bool needCover = wantCover && !outCover.valid() && (forceNetwork || !isNegCached(req.key, ArtAssetType::Cover));
    if (!needHero && !needLogo && !needCover) return false;

    // On forceRefresh, safely back up existing local art into kept/ before overwriting
    if (forceNetwork) {
        if (needHero)  backupToKept(req.key, ArtAssetType::Hero);
        if (needLogo)  backupToKept(req.key, ArtAssetType::Logo);
        if (needCover) backupToKept(req.key, ArtAssetType::Cover);
    }

    const bool bypassBackoff = forceNetwork;
    std::vector<int> sgdbGameIds;
    bool sgdbNetErr = false;
    if (useSgdb) {
        sgdbGameIds = resolveSgdbGameIds(req, apiKey, cancel, sgdbNetErr, bypassBackoff);
    }

    bool downloadedAny = false;
    bool anyNetError = sgdbNetErr || m_authError.load();
    auto fetchSlot = [&](ArtAssetType type, img::DecodedImage& outImg) {
        if (m_stop.load() || (cancel && cancel->load())) return;
        bool ok = false;
        bool sgdbHardMiss = false;
        bool zeroKeyNetErr = false;

        if (useSgdb && !sgdbGameIds.empty()) {
            ok = fetchSlotFromSgdb(req, sgdbGameIds, type, apiKey, outImg, decodeImages, cancel, sgdbHardMiss, bypassBackoff);
            if (!ok && !sgdbHardMiss) anyNetError = true;
        } else if (useSgdb && !sgdbNetErr) {
            sgdbHardMiss = true;
        }

        if (!ok && allowZeroKey) {
            ok = fetchSlotZeroKey(req, type, outImg, decodeImages, cancel, bypassBackoff, &zeroKeyNetErr);
            if (zeroKeyNetErr) anyNetError = true;
        }

        if (ok) {
            downloadedAny = true;
            clearNegCacheForSlot(req.key, type);
        } else if (forceNetwork) {
            // Safe refresh fallback: restore previous kept/ art if network refresh failed/taken down!
            if (restoreFromKept(req.key, type)) {
                const std::string restored = std::string(Config::kSgdbCacheDir) + "/" +
                                             sanitizeKey(req.key) + "/" + slotFileStem(type) + ".img";
                if (decodeImages) outImg = bakeAssetFromFile(restored, type, cancel);
            }
        } else if (!sgdbNetErr && !zeroKeyNetErr && !m_authError.load() &&
                   !(cancel && cancel->load()) && !m_stop.load()) {
            // NEVER negative-cache on network/TLS/HTTP error, and NEVER persist 24h neg-cache
            // when SGDB was skipped purely because autoFetch==false while an API key is configured!
            if ((useSgdb && sgdbHardMiss) || (!useSgdb && apiKey.empty())) {
                markNegCached(req.key, type);
            }
        }
    };

    if (needHero)  fetchSlot(ArtAssetType::Hero,  outHero);
    if (needLogo)  fetchSlot(ArtAssetType::Logo,  outLogo);
    if (needCover) fetchSlot(ArtAssetType::Cover, outCover);

    if (outHadNetErr) *outHadNetErr = anyNetError;

    if (downloadedAny) {
        {
            std::lock_guard<std::mutex> lk(m_pathMutex);
            m_pathCache.erase(req.key);
        }
        std::lock_guard<std::mutex> lk(m_mutex);
        m_missingKeys.erase(req.key);
        m_preloadSkipped.erase(req.key);
        m_coverMissingKeys.erase(req.key);
    }
    return downloadedAny || outHero.valid() || outLogo.valid() || outCover.valid();
}

// ═════════════════════════════════════════════════════════════════════════════
// MAIN DECODE / PREFETCH / COVER WORKER LOOP
// ═════════════════════════════════════════════════════════════════════════════

void SteamGridDbClient::workerLoop() {
    moveToWorkerCores();

    while (!m_stop.load()) {
        try {
        DecodeJob job;
        bool hasJob = false;

        {
            std::unique_lock<std::mutex> lk(m_mutex);

            auto pickPrefetchLocked = [&]() -> const ArtRequest* {
                if (m_preloadExhausted || !m_workerReadyForPrefetch ||
                    m_completedFocused || m_preloadPaused.load() || m_clearing.load()) {
                    return nullptr;
                }
                const int tot = static_cast<int>(m_preloadNeighbors.size());
                if (tot == 0) {
                    m_preloadLoaded.store(0);
                    m_preloadTotal.store(0);
                    m_preloadActive.store(false);
                    m_workerReadyForPrefetch = false;
                    m_preloadExhausted = true;
                    m_ringExhausted = true;
                    return nullptr;
                }
                const bool hq = m_highQuality.load(std::memory_order_relaxed);
                const size_t cap = effectiveRamNeighborCap();
                const size_t needBytes = hq ? (4500u * 1024u) : (1600u * 1024u);

                size_t windowCount = 0;
                size_t windowBytes = 0;
                if (!m_workerFocusedKey.empty()) {
                    auto fit = m_ramMap.find(m_workerFocusedKey);
                    if (fit != m_ramMap.end()) {
                        windowBytes += fit->second->approxBytes();
                    }
                }

                const int ringLimit = std::clamp(m_prefetchRingLimit, 1, tot);
                int done = 0;
                const ArtRequest* nextReq = nullptr;
                for (int i = 0; i < tot; ++i) {
                    const auto& nb = m_preloadNeighbors[static_cast<size_t>(i)];
                    if (nb.key.empty()) { ++done; continue; }
                    bool inGpu = false;
                    for (int gi = 0; gi < kGpuSlots; ++gi) {
                        if (m_gpuSetKeys[gi] == nb.key) { inGpu = true; break; }
                    }
                    auto rit = m_ramMap.find(nb.key);
                    const bool inRam = (rit != m_ramMap.end());
                    if (inRam) {
                        ++windowCount;
                        windowBytes += rit->second->approxBytes();
                    }
                    if (nb.key == m_workerFocusedKey || inGpu || inRam ||
                        m_missingKeys.count(nb.key) > 0 ||
                        m_preloadSkipped.count(nb.key) > 0 ||
                        m_preloadAttempted.count(nb.key) > 0) {
                        ++done;
                        continue;
                    }
                    if (!nextReq && i < ringLimit) nextReq = &nb;
                }

                // Stop sweep cleanly once the active neighbor RAM window fills our RAM budget —
                // set loaded == total and active = false so "Caching Art" completes cleanly and disappears!
                if (windowCount >= cap || windowBytes + needBytes > m_maxRamBytes) {
                    m_preloadLoaded.store(tot);
                    m_preloadTotal.store(tot);
                    m_preloadActive.store(false);
                    m_workerReadyForPrefetch = false;
                    m_preloadExhausted = true;
                    m_ringExhausted = true;
                    return nullptr;
                }

                m_preloadLoaded.store(done);
                m_preloadTotal.store(tot);
                const bool allDone = (done >= tot);
                m_preloadActive.store(!allDone);
                if (!nextReq) {
                    m_workerReadyForPrefetch = false;
                    if (allDone || ringLimit >= tot) {
                        m_preloadExhausted = true;
                        m_ringExhausted = true;
                    } else {
                        m_ringExhausted = true;
                    }
                }
                return nextReq;
            };

            m_cv.wait(lk, [&] {
                if (m_stop.load()) return true;
                if (m_clearing.load()) return false;
                if (m_pendingFocusedJob.has_value()) return true;
                if (!m_coverJobs.empty()) return true;
                return pickPrefetchLocked() != nullptr;
            });
            if (m_stop.load()) break;

            if (m_pendingFocusedJob) {
                job = std::move(*m_pendingFocusedJob);
                m_pendingFocusedJob.reset();
                m_activeCancel = job.cancel;
                hasJob = true;
            } else if (!m_coverJobs.empty()) {
                job.req = std::move(m_coverJobs.front());
                m_coverJobs.pop_front();
                m_coverQueuedKeys.erase(job.req.key);
                job.generation = 0;
                job.isFocused = false;
                job.forceNetwork = false;
                job.coverOnly = true;
                job.cancel = std::make_shared<std::atomic<bool>>(false);
                m_activeCancel = job.cancel;
                hasJob = true;
            } else if (const ArtRequest* nb = pickPrefetchLocked()) {
                job.req = *nb;
                job.generation = 0;
                job.isFocused = false;
                job.forceNetwork = false;
                job.coverOnly = false;
                job.cancel = std::make_shared<std::atomic<bool>>(false);
                m_activeCancel = job.cancel;
                m_workerReadyForPrefetch = false;
                hasJob = true;
            }
        }

        if (!hasJob) {
            m_busy.store(false);
            continue;
        }

        struct BusyGuard {
            std::atomic<bool>& flag;
            std::atomic<bool>& focusedFlag;
            bool isFocusedJob;
            std::mutex& saveMu;
            std::condition_variable& saveCv;
            BusyGuard(std::atomic<bool>& f, std::atomic<bool>& ff, bool foc,
                      std::mutex& mu, std::condition_variable& cv)
                : flag(f), focusedFlag(ff), isFocusedJob(foc), saveMu(mu), saveCv(cv) {
                flag.store(true);
                if (isFocusedJob) focusedFlag.store(true);
            }
            ~BusyGuard() {
                {
                    std::lock_guard<std::mutex> lk(saveMu);
                    if (isFocusedJob) focusedFlag.store(false);
                    flag.store(false);
                }
                saveCv.notify_one();
            }
        } busyGuard(m_busy, m_focusedBusy, job.isFocused, m_saveMutex, m_saveCv);

        // ── Cover-only job for CinemaCovers grid ─────────────────────────────
        if (job.coverOnly) {
            img::DecodedImage cov = loadSingleLocalCover(job.req, job.cancel.get());
            if (!cov.valid() && !m_stop.load() && !(job.cancel && job.cancel->load()) && !m_clearing.load()) {
                img::DecodedImage dummyHero, dummyLogo;
                fetchFromApi(job.req, false, false, false, true, dummyHero, dummyLogo, cov, true, job.cancel.get());
            }
            const bool cancelled = m_stop.load() || (job.cancel && job.cancel->load()) || m_clearing.load();
            nxui::Color accent{0.f, 0.f, 0.f, 0.f};
            if (!cancelled && cov.valid()) {
                accent = img::extractAccentColor(cov);
                if (accent.a > 0.01f) recordAccent(job.req.key, accent);
            }
            std::lock_guard<std::mutex> lk(m_mutex);
            if (m_activeCancel == job.cancel) m_activeCancel.reset();
            if (cancelled) continue;
            if (cov.valid()) {
                if (m_completedCovers.size() < 12) {
                    m_completedCovers.push_back(CoverReady{
                        job.req.key, std::move(cov), accent, accent.a > 0.01f
                    });
                }
            } else {
                m_coverMissingKeys.insert(job.req.key);
            }
            continue;
        }

        // ── Focused or Neighbor Prefetch Job ─────────────────────────────────
        if (chrysalisFreeHeapBytes) {
            const size_t freeNow = chrysalisFreeHeapBytes();
            if (freeNow < 24u * 1024u * 1024u) {
                trimRamCacheForPressure(0, 0);
            } else if (freeNow < 40u * 1024u * 1024u) {
                trimRamCacheForPressure(4, 12u * 1024u * 1024u);
            }
            if (!job.isFocused && chrysalisFreeHeapBytes() < 32u * 1024u * 1024u) {
                std::lock_guard<std::mutex> lk(m_mutex);
                if (m_activeCancel == job.cancel) m_activeCancel.reset();
                m_preloadExhausted = true;
                m_ringExhausted = true;
                m_preloadActive.store(false);
                continue;
            }
        }
        const auto t0 = std::chrono::steady_clock::now();
        img::DecodedImage hero, logo, cover;
        const bool wantCoverOnFocus = m_coverPreloadEnabled.load(std::memory_order_relaxed);

        if (!job.forceNetwork) {
            tryLoadLocal(job, hero, logo, cover, job.isFocused && wantCoverOnFocus);
        }

        const bool cancelledLocal = m_stop.load() || (job.cancel && job.cancel->load()) || m_clearing.load();

        // Extract dynamic accent color immediately from local hero or cover
        nxui::Color accent{0.f, 0.f, 0.f, 0.f};
        if (!cancelledLocal) {
            if (hero.valid()) accent = img::extractAccentColor(hero);
            else if (cover.valid()) accent = img::extractAccentColor(cover);
            if (accent.a > 0.01f) recordAccent(job.req.key, accent);
        }

        // Partial-art fetch fix: NEVER hold local art hostage behind HTTPS!
        // Only fetch/decode portrait Cover when m_coverPreloadEnabled is true (CinemaCovers layout).
        const bool needMissingHero  = !hero.valid();
        const bool needMissingLogo  = !logo.valid();
        const bool needMissingCover = job.isFocused && wantCoverOnFocus && !cover.valid();
        bool wantNetworkFetch = false;
        if (!cancelledLocal) {
            bool autoFetch = false;
            std::string apiKey;
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                autoFetch = m_autoFetch;
                apiKey = m_apiKey;
            }
            if (job.isFocused) {
                const bool canNet = job.forceNetwork ||
                                    (autoFetch && !apiKey.empty() && !m_authError.load()) ||
                                    m_zeroKeyFallback.load();
                if (canNet && (job.forceNetwork || needMissingHero || needMissingLogo || needMissingCover)) {
                    wantNetworkFetch = job.forceNetwork ||
                                       (needMissingHero && !isNegCached(job.req.key, ArtAssetType::Hero)) ||
                                       (needMissingLogo && !isNegCached(job.req.key, ArtAssetType::Logo)) ||
                                       (needMissingCover && !isNegCached(job.req.key, ArtAssetType::Cover));
                }
            } else {
                // Neighbor prefetch on m_worker is STRICTLY fast local-disk-to-RAM warmup (ZERO network stalls!).
                // If autoFetch is on (or zeroKeyFallback is on and local hero is missing), offload missing
                // Hero/Logo downloads to the 2-worker m_bulkThreads disk-cacher without hoarding RAM!
                const bool wantBgHero = needMissingHero &&
                                        (autoFetch || m_zeroKeyFallback.load()) &&
                                        !isNegCached(job.req.key, ArtAssetType::Hero);
                const bool wantBgLogo = needMissingLogo &&
                                        autoFetch &&
                                        !isNegCached(job.req.key, ArtAssetType::Logo);
                if (wantBgHero || wantBgLogo) {
                    enqueueBgDiskCache(job.req, wantBgHero, wantBgLogo);
                }
            }
        }

        if (!cancelledLocal && job.isFocused && !job.forceNetwork && wantNetworkFetch &&
            (hero.valid() || logo.valid())) {
            const long localMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            DecodedEntry partialEntry;
            partialEntry.key = job.req.key;
            partialEntry.generation = job.generation;
            partialEntry.isFocused = true;
            partialEntry.hero = hero;
            partialEntry.logo = logo;
            partialEntry.cover = cover;
            partialEntry.accentColor = accent;
            partialEntry.hasAccent = (accent.a > 0.01f);
            partialEntry.decodeMs = localMs;
            partialEntry.partial = true;
            std::lock_guard<std::mutex> lk(m_mutex);
            m_completedFocused = std::move(partialEntry);
        }

        if (!cancelledLocal && wantNetworkFetch) {
            // Instantly preempt background auto-cache / bulk / bgDisk so the currently highlighted game
            // never waits behind a background download on m_httpMutex!
            struct FocusNetGuard {
                std::atomic<bool>& flag;
                std::mutex& bulkMu;
                std::condition_variable& bulkCv;
                explicit FocusNetGuard(std::atomic<bool>& f, std::mutex& mu, std::condition_variable& cv)
                    : flag(f), bulkMu(mu), bulkCv(cv) {
                    flag.store(true, std::memory_order_release);
                }
                ~FocusNetGuard() {
                    {
                        std::lock_guard<std::mutex> lk(bulkMu);
                        flag.store(false, std::memory_order_release);
                    }
                    bulkCv.notify_all();
                }
            } focusGuard(m_focusedNetWanted, m_bulkMutex, m_bulkCv);
            {
                std::lock_guard<std::mutex> blkLk(m_bulkMutex);
                if (m_bulkItemCancel) {
                    m_bulkItemCancel->store(true, std::memory_order_release);
                }
                if (m_autoCacheCancel) {
                    m_autoCacheCancel->store(true, std::memory_order_release);
                }
                if (m_bgDiskCancel) {
                    m_bgDiskCancel->store(true, std::memory_order_release);
                }
            }
            const bool fetched = fetchFromApi(
                job.req, job.forceNetwork,
                job.forceNetwork || needMissingHero,
                job.forceNetwork || needMissingLogo,
                (job.forceNetwork && wantCoverOnFocus) || needMissingCover,
                hero, logo, cover, true, job.cancel.get());
            if (fetched) {
                if (hero.valid()) accent = img::extractAccentColor(hero);
                else if (cover.valid()) accent = img::extractAccentColor(cover);
                if (accent.a > 0.01f) recordAccent(job.req.key, accent);
            }
        }

        const long elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        const bool cancelledFinal = m_stop.load() || (job.cancel && job.cancel->load()) || m_clearing.load();

        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_activeCancel == job.cancel) m_activeCancel.reset();
        if (cancelledFinal) continue;

        if (!job.isFocused) {
            m_preloadAttempted.insert(job.req.key);
        }

        if (!hero.valid() && !logo.valid() && !cover.valid()) {
            if (job.isFocused) {
                if (!m_autoFetch && !m_zeroKeyFallback.load()) m_missingKeys.insert(job.req.key);
                logDiag("[hero] miss key=%s ms=%ld", job.req.key.c_str(), elapsedMs);
                DecodedEntry emptyEntry;
                emptyEntry.key = job.req.key;
                emptyEntry.generation = job.generation;
                emptyEntry.isFocused = true;
                emptyEntry.decodeMs = elapsedMs;
                m_completedFocused = std::move(emptyEntry);
            } else {
                m_preloadSkipped.insert(job.req.key);
            }
            continue;
        }

        DecodedEntry entry;
        entry.key = job.req.key;
        entry.generation = job.generation;
        entry.isFocused = job.isFocused;
        entry.hero = std::move(hero);
        entry.logo = std::move(logo);
        entry.cover = std::move(cover);
        entry.accentColor = accent;
        entry.hasAccent = (accent.a > 0.01f);
        entry.decodeMs = elapsedMs;
        entry.partial = false;

        if (job.isFocused) {
            m_completedFocused = std::move(entry);
        } else {
            putRamCacheLocked(std::move(entry));
        }
        } catch (const std::bad_alloc&) {
            m_focusedBusy.store(false);
            m_busy.store(false);
            trimRamCacheForPressure(0, 0);
            {
                std::lock_guard<std::mutex> slk(m_saveMutex);
                m_saveJobs.clear();
                m_saveQueueBytes = 0;
            }
            m_saveSpaceCv.notify_all();
            logDiag("[hero] OOM caught in workerLoop; trimmed caches");
            requestDiagFlush(false);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        } catch (...) {
            m_focusedBusy.store(false);
            m_busy.store(false);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    m_focusedBusy.store(false);
    m_busy.store(false);
}

// ═════════════════════════════════════════════════════════════════════════════
// SERIALIZED SINGLE-WORKER BULK FETCH & BACKGROUND DISK-CACHER (NON-BLOCKING!)
// ═════════════════════════════════════════════════════════════════════════════

void SteamGridDbClient::ensureBulkThreadsLocked() {
    for (int i = 0; i < kBulkWorkers; ++i) {
        if (!m_bulkThreads[static_cast<size_t>(i)].joinable()) {
            m_bulkThreads[static_cast<size_t>(i)] =
                std::thread(&SteamGridDbClient::bulkWorkerLoop, this, i);
        }
    }
}

void SteamGridDbClient::enqueueBgDiskCache(const ArtRequest& req, bool wantHero, bool wantLogo) {
    if (req.key.empty() || (!wantHero && !wantLogo) || m_stop.load() || m_clearing.load()) return;
    {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        if (m_bulkStatus.active || m_autoCacheActive.load(std::memory_order_acquire)) return;
        if (m_bgDiskSeenKeys.count(req.key) > 0) return;
        if (m_bgDiskQueue.size() >= kMaxBgDiskQueue) {
            m_bgDiskSeenKeys.erase(m_bgDiskQueue.front().req.key);
            m_bgDiskQueue.pop_front();
        }
        m_bgDiskSeenKeys.insert(req.key);
        m_bgDiskQueue.push_back(BgDiskJob{req, wantHero, wantLogo});
        ensureBulkThreadsLocked();
    }
    m_bulkCv.notify_one();
}

void SteamGridDbClient::setArtPickerActive(bool active) {
    const bool prev = m_artPickerActive.exchange(active, std::memory_order_acq_rel);
    if (prev == active) return;
    if (active) {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        if (m_bulkItemCancel) {
            m_bulkItemCancel->store(true, std::memory_order_release);
        }
        if (m_autoCacheCancel) {
            m_autoCacheCancel->store(true, std::memory_order_release);
        }
        if (m_bgDiskCancel) {
            m_bgDiskCancel->store(true, std::memory_order_release);
            m_bgDiskCancel.reset();
        }
    } else {
        {
            std::lock_guard<std::mutex> lk(m_bulkMutex);
        }
        m_bulkCv.notify_all();
        {
            std::lock_guard<std::mutex> lk(m_candMutex);
        }
        m_candCv.notify_one();
    }
}

void SteamGridDbClient::startAutoLibraryCache(std::vector<ArtTarget> targets) {
    if (m_stop.load() || m_clearing.load()) return;

    std::vector<ArtTarget> filtered;
    filtered.reserve(targets.size());
    std::unordered_set<std::string> seen;
    seen.reserve(targets.size());
    for (auto& t : targets) {
        if (t.isHomebrew || t.key.empty()) continue;
        if (t.title.empty() && t.englishTitle.empty()) continue;
        if (!seen.insert(t.key).second) continue;
        filtered.push_back(std::move(t));
    }

    bool hasKey = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        hasKey = !m_apiKey.empty();
    }

    const size_t totalTargets = filtered.size();
    {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        // Never clobber an explicit Settings "Fetch All" bulk run!
        if (m_bulkStatus.active) {
            return;
        }
        const uint64_t newGen = m_autoCacheGen.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (m_autoCacheCancel) {
            m_autoCacheCancel->store(true, std::memory_order_release);
            m_autoCacheCancel.reset();
        }
        if (m_bgDiskCancel) {
            m_bgDiskCancel->store(true, std::memory_order_release);
            m_bgDiskCancel.reset();
        }
        m_bgDiskQueue.clear();
        m_bgDiskSeenKeys.clear();

        if (filtered.empty()) {
            m_autoCacheBatchGen = newGen;
            m_autoCacheTargets.clear();
            m_autoCacheIdx = 0;
            m_autoCacheRunDownloaded = 0;
            m_autoCacheRunBaked = 0;
            m_autoCacheNotBeforeMs = 0;
            m_autoCacheDone.store(0, std::memory_order_release);
            m_autoCacheTotal.store(0, std::memory_order_release);
            m_autoCacheDownloaded.store(0, std::memory_order_release);
            m_autoCacheActive.store(false, std::memory_order_release);
            return;
        }

        m_autoCacheBatchGen = newGen;
        m_autoCacheTargets = std::move(filtered);
        m_autoCacheIdx = 0;
        m_autoCacheRunDownloaded = 0;
        m_autoCacheRunBaked = 0;
        // Defer auto-cache SD walk by 2.5s so boot first-screen icons & focused hero settle uncontested!
        m_autoCacheNotBeforeMs = nowSteadyMs() + 2500;
        m_autoCacheDone.store(0, std::memory_order_release);
        m_autoCacheTotal.store(static_cast<int>(totalTargets), std::memory_order_release);
        m_autoCacheDownloaded.store(0, std::memory_order_release);
        m_autoCacheActive.store(true, std::memory_order_release);
        ensureBulkThreadsLocked();
    }
    logDiag("[autocache] start total=%zu apiKey=%d zeroKey=%d hq=%d",
            totalTargets, hasKey ? 1 : 0, m_zeroKeyFallback.load() ? 1 : 0,
            m_highQuality.load(std::memory_order_relaxed) ? 1 : 0);
    requestDiagFlush(true);
    m_bulkCv.notify_all();
}

void SteamGridDbClient::startFetchAll(std::vector<ArtTarget> targets) {
    std::vector<ArtTarget> filtered;
    filtered.reserve(targets.size());
    std::unordered_set<std::string> seen;
    seen.reserve(targets.size());
    for (auto& t : targets) {
        if (t.isHomebrew || t.key.empty()) continue;
        if (t.title.empty() && t.englishTitle.empty()) continue;
        if (!seen.insert(t.key).second) continue;
        filtered.push_back(std::move(t));
    }
    if (filtered.empty()) return;

    // Clear negative cache, missing keys, host backoffs & ID caches on explicit Bulk Fetch
    // so previously failed / offline entries are genuinely re-fetched!
    clearAllHostBackoffs();
    clearAllNegCache();
    m_authError.store(false);
    m_sgdbRateLimitUntilSec.store(0);
    {
        std::lock_guard<std::mutex> lk(m_idCacheMutex);
        m_sgdbIdCache.clear();
        m_steamAppIdCache.clear();
    }
    {
        std::lock_guard<std::mutex> lk(m_pathMutex);
        m_pathCache.clear();
    }
    bool hasKey = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        hasKey = !m_apiKey.empty();
        m_missingKeys.clear();
        m_preloadSkipped.clear();
        m_preloadAttempted.clear();
        m_coverMissingKeys.clear();
        m_preloadExhausted = false;
        m_ringExhausted = false;
    }

    const size_t totalTargets = filtered.size();
    {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        if (m_bulkBatchCancel) m_bulkBatchCancel->store(true);
        if (m_bulkItemCancel) {
            m_bulkItemCancel->store(true, std::memory_order_release);
            m_bulkItemCancel.reset();
        }
        // Cleanly take over from any active background auto-library cache pass
        m_autoCacheGen.fetch_add(1, std::memory_order_acq_rel);
        if (m_autoCacheCancel) {
            m_autoCacheCancel->store(true, std::memory_order_release);
            m_autoCacheCancel.reset();
        }
        m_autoCacheTargets.clear();
        m_autoCacheIdx = 0;
        m_autoCacheRunDownloaded = 0;
        m_autoCacheRunBaked = 0;
        m_autoCacheNotBeforeMs = 0;
        m_autoCacheDone.store(m_autoCacheTotal.load(std::memory_order_relaxed), std::memory_order_release);
        m_autoCacheActive.store(false, std::memory_order_release);
        if (m_bgDiskCancel) {
            m_bgDiskCancel->store(true);
            m_bgDiskCancel.reset();
        }
        m_bgDiskQueue.clear();
        m_bgDiskSeenKeys.clear();
        m_bulkCancel.store(false);
        const uint64_t newGen = m_bulkGen.fetch_add(1) + 1;
        m_bulkBatchGen = newGen;
        m_bulkBatchCancel = std::make_shared<std::atomic<bool>>(false);
        m_bulkTargets = std::move(filtered);
        m_bulkNextIdx.store(0);
        m_bulkStatus = BulkFetchStatus{};
        m_bulkStatus.active = true;
        m_bulkStatus.total = static_cast<int>(m_bulkTargets.size());
        ensureBulkThreadsLocked();
    }
    logDiag("[bulk] start total=%zu apiKey=%d zeroKey=%d cover=%d",
            totalTargets, hasKey ? 1 : 0, m_zeroKeyFallback.load() ? 1 : 0,
            m_coverPreloadEnabled.load(std::memory_order_relaxed) ? 1 : 0);
    requestDiagFlush(true);
    m_bulkCv.notify_all();
}

void SteamGridDbClient::cancelFetchAll() {
    // 100% non-blocking (ZERO join() on UI thread!)
    m_bulkCancel.store(true);
    m_bulkGen.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        if (m_bulkBatchCancel) m_bulkBatchCancel->store(true);
        if (m_bulkItemCancel) {
            m_bulkItemCancel->store(true, std::memory_order_release);
            m_bulkItemCancel.reset();
        }
        m_bulkStatus.active = false;
        m_bulkStatus.currentTitle.clear();
    }
    m_bulkCv.notify_all();
}

BulkFetchStatus SteamGridDbClient::bulkStatus() const {
    std::lock_guard<std::mutex> lk(m_bulkMutex);
    return m_bulkStatus;
}

void SteamGridDbClient::bulkWorkerLoop(int /*workerIndex*/) {
    moveToWorkerCores();
    uint64_t lastProcessedGen = 0;

    while (!m_stop.load()) {
        try {
        uint64_t myGen = 0;
        std::shared_ptr<std::atomic<bool>> batchCancel;
        size_t totalCount = 0;
        bool runExplicitBulk = false;
        uint64_t myAutoGen = 0;
        bool runAutoCache = false;
        BgDiskJob bgJob;
        std::shared_ptr<std::atomic<bool>> bgCancel;
        bool runBgDisk = false;

        {
            std::unique_lock<std::mutex> lk(m_bulkMutex);
            auto hasExplicit = [&]() {
                return !m_clearing.load() &&
                       !m_bulkCancel.load() &&
                       !m_artPickerActive.load(std::memory_order_acquire) &&
                       !m_focusedNetWanted.load(std::memory_order_acquire) &&
                       m_bulkBatchGen != lastProcessedGen &&
                       m_bulkBatchGen == m_bulkGen.load() &&
                       !m_bulkTargets.empty();
            };
            auto autoCachePending = [&]() {
                return !m_clearing.load() &&
                       !m_bulkStatus.active &&
                       !m_artPickerActive.load(std::memory_order_acquire) &&
                       !m_focusedNetWanted.load(std::memory_order_acquire) &&
                       m_autoCacheActive.load(std::memory_order_acquire) &&
                       m_autoCacheBatchGen == m_autoCacheGen.load(std::memory_order_acquire) &&
                       m_autoCacheIdx < m_autoCacheTargets.size();
            };
            auto hasAutoCacheReady = [&]() {
                return autoCachePending() && nowSteadyMs() >= m_autoCacheNotBeforeMs;
            };
            auto hasBg = [&]() {
                return !m_clearing.load() &&
                       !m_preloadPaused.load() &&
                       !m_artPickerActive.load(std::memory_order_acquire) &&
                       !m_focusedNetWanted.load(std::memory_order_acquire) &&
                       !m_bulkStatus.active &&
                       !m_autoCacheActive.load(std::memory_order_acquire) &&
                       !m_bgDiskQueue.empty();
            };
            while (!m_stop.load() && !hasExplicit() && !hasAutoCacheReady() && !hasBg()) {
                if (autoCachePending() && m_autoCacheNotBeforeMs > nowSteadyMs()) {
                    const int64_t waitMs = std::min<int64_t>(500, m_autoCacheNotBeforeMs - nowSteadyMs());
                    m_bulkCv.wait_for(lk, std::chrono::milliseconds(std::max<int64_t>(10, waitMs)));
                } else {
                    m_bulkCv.wait(lk, [&] {
                        return m_stop.load() || hasExplicit() || autoCachePending() || hasBg();
                    });
                }
            }
            if (m_stop.load()) break;

            if (hasExplicit()) {
                myGen = m_bulkBatchGen;
                lastProcessedGen = myGen;
                batchCancel = m_bulkBatchCancel;
                totalCount = m_bulkTargets.size();
                runExplicitBulk = true;
            } else if (hasAutoCacheReady()) {
                myAutoGen = m_autoCacheBatchGen;
                runAutoCache = true;
            } else if (hasBg()) {
                bgJob = std::move(m_bgDiskQueue.front());
                m_bgDiskQueue.pop_front();
                if (!m_bgDiskCancel || m_bgDiskCancel->load()) {
                    m_bgDiskCancel = std::make_shared<std::atomic<bool>>(false);
                }
                bgCancel = m_bgDiskCancel;
                runBgDisk = true;
            }
        }

        struct ActiveWorkerGuard {
            std::atomic<int>& cnt;
            explicit ActiveWorkerGuard(std::atomic<int>& c) : cnt(c) { cnt.fetch_add(1); }
            ~ActiveWorkerGuard() { cnt.fetch_sub(1); }
        };

        if (runExplicitBulk) {
            ActiveWorkerGuard guard(m_bulkActiveWorkers);
            int skippedCount = 0;
            int okCount = 0;
            int missCount = 0;
            int errCount = 0;
            int processedSinceFlush = 0;

            size_t idx = m_bulkNextIdx.load();
            while (!m_stop.load() && !m_clearing.load() && !m_bulkCancel.load() &&
                   m_bulkGen.load() == myGen && !(batchCancel && batchCancel->load()) &&
                   idx < totalCount) {
                // Yield cleanly to Artwork Studio or focused game network fetches!
                if (m_artPickerActive.load(std::memory_order_acquire) ||
                    m_focusedNetWanted.load(std::memory_order_acquire)) {
                    std::unique_lock<std::mutex> lk(m_bulkMutex);
                    m_bulkCv.wait(lk, [&] {
                        return m_stop.load() || m_clearing.load() || m_bulkCancel.load() ||
                               m_bulkGen.load() != myGen || (batchCancel && batchCancel->load()) ||
                               (!m_artPickerActive.load(std::memory_order_acquire) &&
                                !m_focusedNetWanted.load(std::memory_order_acquire));
                    });
                    continue;
                }

                if (!ensureHeapHeadroom(18u * 1024u * 1024u)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(150));
                    continue;
                }

                ArtTarget t;
                std::shared_ptr<std::atomic<bool>> itemCancel;
                {
                    std::lock_guard<std::mutex> lk(m_bulkMutex);
                    if (m_bulkBatchGen != myGen || idx >= m_bulkTargets.size()) break;
                    if (m_artPickerActive.load(std::memory_order_acquire) ||
                        m_focusedNetWanted.load(std::memory_order_acquire)) {
                        continue;
                    }
                    t = m_bulkTargets[idx];
                    m_bulkStatus.currentTitle = t.title;
                    itemCancel = std::make_shared<std::atomic<bool>>(false);
                    m_bulkItemCancel = itemCancel;
                }

                auto isBatchAborted = [&]() {
                    return m_stop.load() || m_clearing.load() || m_bulkCancel.load() ||
                           m_bulkGen.load() != myGen || (batchCancel && batchCancel->load());
                };
                auto isYielded = [&]() {
                    return !isBatchAborted() && (itemCancel && itemCancel->load(std::memory_order_acquire));
                };

                // Skip homebrew apps during bulk fetch; only fetch missing Hero+Logo
                // (plus Cover ONLY if CinemaCovers cover preloading is enabled!).
                const bool wantCoverBulk = m_coverPreloadEnabled.load(std::memory_order_relaxed);
                bool didNetwork = false;
                if (t.isHomebrew) {
                    ++skippedCount;
                } else {
                    const ArtRequest req = ArtRequest::fromTarget(t);
                    const ResolvedPaths rp = resolveLocalPathsCached(req, false);
                    const bool needH = rp.heroPath.empty();
                    const bool needL = rp.logoPath.empty();
                    const bool needC = wantCoverBulk && rp.coverPath.empty();

                    if (!needH && !needL && !needC) {
                        ++skippedCount;
                    } else {
                        didNetwork = true;
                        img::DecodedImage dummyHero, dummyLogo, dummyCover;
                        bool hadNetErr = false;
                        const bool fetched = fetchFromApi(
                            req, /*forceNetwork=*/false, needH, needL, needC,
                            dummyHero, dummyLogo, dummyCover,
                            /*decodeImages=*/false, itemCancel.get(),
                            &hadNetErr, /*allowSgdbWithoutAutoFetch=*/true);

                        if (isYielded()) {
                            std::lock_guard<std::mutex> lk(m_bulkMutex);
                            if (m_bulkItemCancel == itemCancel) m_bulkItemCancel.reset();
                            continue; // Pause and retry this exact game when Artwork Studio / focus finishes!
                        }
                        if (!isBatchAborted()) {
                            if (fetched) {
                                ++okCount;
                                logDiag("[bulk] ok key=%s title=%.48s", t.key.c_str(), t.title.c_str());
                                {
                                    std::lock_guard<std::mutex> lk(m_bulkMutex);
                                    if (m_bulkBatchGen == myGen) ++m_bulkStatus.downloaded;
                                }
                                {
                                    std::lock_guard<std::mutex> lk(m_pathMutex);
                                    m_pathCache.erase(t.key);
                                }
                                {
                                    std::lock_guard<std::mutex> lk(m_mutex);
                                    m_missingKeys.erase(t.key);
                                    m_preloadSkipped.erase(t.key);
                                    m_preloadAttempted.erase(t.key);
                                    m_coverMissingKeys.erase(t.key);
                                    m_preloadExhausted = false; m_ringExhausted = false;
                                    if (m_workerFocusedKey == t.key) {
                                        m_pendingArtReloadKeys.push_back(t.key);
                                    }
                                }
                            } else if (hadNetErr) {
                                ++errCount;
                                logDiag("[bulk] err key=%s title=%.48s auth=%d",
                                        t.key.c_str(), t.title.c_str(), m_authError.load() ? 1 : 0);
                            } else {
                                ++missCount;
                                logDiag("[bulk] miss key=%s title=%.48s", t.key.c_str(), t.title.c_str());
                            }
                            if (++processedSinceFlush >= 8) {
                                processedSinceFlush = 0;
                                requestDiagFlush(false);
                            }
                        }
                    }
                }

                ++idx;
                m_bulkNextIdx.store(idx);
                {
                    std::lock_guard<std::mutex> lk(m_bulkMutex);
                    if (m_bulkItemCancel == itemCancel) m_bulkItemCancel.reset();
                    if (m_bulkBatchGen == myGen) {
                        ++m_bulkStatus.done;
                        if (m_bulkStatus.done >= m_bulkStatus.total) {
                            m_bulkStatus.active = false;
                            m_bulkStatus.currentTitle.clear();
                        }
                    }
                }

                // If SGDB rejected API key and zero-key fallback is disabled, stop cleanly instead of spinning
                if (m_authError.load() && !m_zeroKeyFallback.load()) {
                    std::lock_guard<std::mutex> lk(m_bulkMutex);
                    if (m_bulkBatchGen == myGen) {
                        m_bulkStatus.active = false;
                        m_bulkStatus.currentTitle.clear();
                    }
                    break;
                }

                // Polite rate-limit stagger between network fetches (interruptible)
                if (didNetwork && !isBatchAborted() &&
                    !m_artPickerActive.load(std::memory_order_acquire) &&
                    !m_focusedNetWanted.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(80));
                }
            }

            {
                std::lock_guard<std::mutex> lk(m_bulkMutex);
                m_bulkItemCancel.reset();
                if (m_bulkBatchGen == myGen) {
                    m_bulkStatus.active = false;
                    m_bulkStatus.currentTitle.clear();
                }
            }
            const bool cancelled = m_stop.load() || m_clearing.load() || m_bulkCancel.load() ||
                                   m_bulkGen.load() != myGen || (batchCancel && batchCancel->load());
            logDiag("[bulk] done total=%zu skipped=%d ok=%d miss=%d err=%d cancelled=%d",
                    totalCount, skippedCount, okCount, missCount, errCount, cancelled ? 1 : 0);
            requestDiagFlush(true);
        } else if (runAutoCache) {
            ActiveWorkerGuard guard(m_bulkActiveWorkers);
            int processedSinceFlush = 0;

            while (!m_stop.load() && !m_clearing.load() &&
                   !m_artPickerActive.load(std::memory_order_acquire) &&
                   !m_focusedNetWanted.load(std::memory_order_acquire) &&
                   m_autoCacheGen.load(std::memory_order_acquire) == myAutoGen) {
                if (!ensureHeapHeadroom(20u * 1024u * 1024u)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    continue;
                }

                ArtTarget t;
                size_t curIdx = 0;
                size_t curTotal = 0;
                std::shared_ptr<std::atomic<bool>> itemCancel;
                {
                    std::lock_guard<std::mutex> lk(m_bulkMutex);
                    if (m_bulkStatus.active ||
                        m_artPickerActive.load(std::memory_order_acquire) ||
                        m_focusedNetWanted.load(std::memory_order_acquire) ||
                        m_autoCacheBatchGen != myAutoGen ||
                        m_autoCacheGen.load(std::memory_order_acquire) != myAutoGen ||
                        m_autoCacheIdx >= m_autoCacheTargets.size()) {
                        break;
                    }
                    curIdx = m_autoCacheIdx;
                    curTotal = m_autoCacheTargets.size();
                    t = m_autoCacheTargets[curIdx];
                    itemCancel = std::make_shared<std::atomic<bool>>(false);
                    m_autoCacheCancel = itemCancel;
                }

                auto isHardAborted = [&]() {
                    return m_stop.load() || m_clearing.load() ||
                           m_autoCacheGen.load(std::memory_order_acquire) != myAutoGen;
                };
                auto isItemAborted = [&]() {
                    return isHardAborted() ||
                           (itemCancel && itemCancel->load(std::memory_order_acquire));
                };

                // Step 1: Check local art across ChrysalisNX, SwitchU, CardsNX, HeliumNX, custom & Tico
                // and populate m_pathCache so subsequent focus/prefetch hits avoid re-stating SD!
                const ArtRequest req = ArtRequest::fromTarget(t);
                const ResolvedPaths rp = resolveLocalPathsCached(req, false);
                const bool hadLocalHero = !rp.heroPath.empty();
                const bool hadLocalLogo = !rp.logoPath.empty();

                bool hasApiKey = false;
                {
                    std::lock_guard<std::mutex> lk(m_mutex);
                    hasApiKey = !m_apiKey.empty();
                }
                const bool canSgdb = hasApiKey && !m_authError.load();
                const bool canNet  = canSgdb || m_zeroKeyFallback.load();

                const bool needH = !hadLocalHero && !isNegCached(req.key, ArtAssetType::Hero);
                const bool needL = !hadLocalLogo && !isNegCached(req.key, ArtAssetType::Logo);

                bool didNetwork = false;
                bool downloadedThis = false;
                bool bakedThis = false;

                // Step 2: Automatically download missing Hero & Logo onto SD disk (respecting 24h neg-cache)
                if ((needH || needL) && canNet && !isItemAborted()) {
                    didNetwork = true;
                    img::DecodedImage dummyHero, dummyLogo, dummyCover;
                    const bool fetched = fetchFromApi(
                        req, /*forceNetwork=*/false, needH, needL, /*wantCover=*/false,
                        dummyHero, dummyLogo, dummyCover,
                        /*decodeImages=*/false, itemCancel.get(),
                        nullptr, /*allowSgdbWithoutAutoFetch=*/true);

                    if (fetched) {
                        downloadedThis = true;
                        {
                            std::lock_guard<std::mutex> lk(m_pathMutex);
                            m_pathCache.erase(req.key);
                        }
                        {
                            std::lock_guard<std::mutex> lk(m_mutex);
                            m_missingKeys.erase(req.key);
                            m_preloadSkipped.erase(req.key);
                            m_preloadAttempted.erase(req.key);
                            m_preloadExhausted = false;
                            m_ringExhausted = false;
                            if (m_workerFocusedKey == req.key) {
                                m_pendingArtReloadKeys.push_back(req.key);
                            }
                        }
                    }
                }

                // Step 3: If Hero or Logo ALREADY exists on SD disk without fast .raw or SwitchU .rgba-cache,
                // pre-bake & offload .raw save to m_saveThread (zero blocking on next HTTP transfer!).
                if ((hadLocalHero || hadLocalLogo) && !isItemAborted()) {
                    for (int w = 0; w < 10 && m_focusedBusy.load(std::memory_order_relaxed) && !isItemAborted(); ++w) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    }

                    const std::string skey = sanitizeKey(req.key);
                    const std::string base = std::string(Config::kSgdbCacheDir) + "/" + skey;
                    const bool hq = m_highQuality.load(std::memory_order_relaxed);

                    if (hadLocalHero && !isItemAborted()) {
                        uint64_t srcSize = 0;
                        if (fastFileSize(rp.heroPath, srcSize)) {
                            const std::string heroRawPath = base + (hq ? "/hero.1280x720.raw" : "/hero.640x360.raw");
                            const std::string directSuac = rp.heroPath + ".1280x720.rgba-cache";
                            bool hasFast = hasValidSuacCache(heroRawPath, srcSize) ||
                                           hasValidSuacCache(directSuac, srcSize);
                            if (!hasFast && !hq) {
                                hasFast = hasValidSuacCache(base + "/hero.1280x720.raw", srcSize);
                            }
                            if (!hasFast) {
                                const std::string sidecar = findSwitchUSidecarCache(rp.heroPath, false, hq);
                                if (!sidecar.empty() && sidecar != directSuac) {
                                    hasFast = hasValidSuacCache(sidecar, srcSize);
                                }
                            }
                            if (!hasFast && !isItemAborted()) {
                                img::DecodedImage baked = bakeAssetFromFile(rp.heroPath, ArtAssetType::Hero, itemCancel.get());
                                if (baked.valid() && !isItemAborted()) {
                                    enqueueDiskSaveWithBackpressure(heroRawPath, srcSize, std::move(baked), itemCancel.get());
                                    bakedThis = true;
                                }
                            }
                        }
                    }

                    if (hadLocalLogo && !isItemAborted()) {
                        uint64_t srcSize = 0;
                        if (fastFileSize(rp.logoPath, srcSize)) {
                            const std::string logoRawPath = base + "/logo.chrysalis.raw";
                            const std::string directSuac = rp.logoPath + ".640x180.rgba-cache";
                            bool hasFast = hasValidSuacCache(logoRawPath, srcSize) ||
                                           hasValidSuacCache(directSuac, srcSize);
                            if (!hasFast) {
                                const std::string sidecar = findSwitchUSidecarCache(rp.logoPath, true, false);
                                if (!sidecar.empty() && sidecar != directSuac) {
                                    hasFast = hasValidSuacCache(sidecar, srcSize);
                                }
                            }
                            if (!hasFast && !isItemAborted()) {
                                img::DecodedImage baked = bakeAssetFromFile(rp.logoPath, ArtAssetType::Logo, itemCancel.get());
                                if (baked.valid() && !isItemAborted()) {
                                    enqueueDiskSaveWithBackpressure(logoRawPath, srcSize, std::move(baked), itemCancel.get());
                                    bakedThis = true;
                                }
                            }
                        }
                    }
                }

                // Check abort / pause before advancing progress
                if (isHardAborted()) {
                    std::lock_guard<std::mutex> lk(m_bulkMutex);
                    if (m_autoCacheCancel == itemCancel) m_autoCacheCancel.reset();
                    break;
                }
                if (itemCancel && itemCancel->load(std::memory_order_acquire)) {
                    // Paused cleanly for Artwork Studio — keep m_autoCacheIdx unchanged to resume seamlessly
                    std::lock_guard<std::mutex> lk(m_bulkMutex);
                    if (m_autoCacheCancel == itemCancel) m_autoCacheCancel.reset();
                    break;
                }

                // Step 4: Update live progress atomics & finish cleanly at N/N
                bool finishedBatch = false;
                int finalTotal = 0;
                int finalDownloaded = 0;
                int finalBaked = 0;
                {
                    std::lock_guard<std::mutex> lk(m_bulkMutex);
                    if (m_autoCacheCancel == itemCancel) m_autoCacheCancel.reset();
                    if (m_autoCacheBatchGen != myAutoGen ||
                        m_autoCacheGen.load(std::memory_order_acquire) != myAutoGen) {
                        break;
                    }
                    if (downloadedThis) {
                        ++m_autoCacheRunDownloaded;
                        m_autoCacheDownloaded.store(m_autoCacheRunDownloaded, std::memory_order_release);
                    }
                    if (bakedThis) {
                        ++m_autoCacheRunBaked;
                    }
                    m_autoCacheIdx = curIdx + 1;
                    m_autoCacheDone.store(static_cast<int>(m_autoCacheIdx), std::memory_order_release);
                    if (m_autoCacheIdx >= m_autoCacheTargets.size()) {
                        finishedBatch = true;
                        finalTotal = static_cast<int>(curTotal);
                        finalDownloaded = m_autoCacheRunDownloaded;
                        finalBaked = m_autoCacheRunBaked;
                        m_autoCacheActive.store(false, std::memory_order_release);
                        m_autoCacheTargets.clear();
                        m_autoCacheTargets.shrink_to_fit();
                    }
                }

                if (finishedBatch) {
                    logDiag("[autocache] done total=%d downloaded=%d baked=%d",
                            finalTotal, finalDownloaded, finalBaked);
                    requestDiagFlush(true);
                    break;
                }

                if (++processedSinceFlush >= 12) {
                    processedSinceFlush = 0;
                    requestDiagFlush(false);
                }

                // Polite rate-limit stagger only after network transfers
                if (didNetwork && !isItemAborted()) {
                    for (int s = 0; s < 4 && !isItemAborted() && !m_artPickerActive.load(std::memory_order_acquire); ++s) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    }
                }
            }
        } else if (runBgDisk) {
            ActiveWorkerGuard guard(m_bulkActiveWorkers);
            if (!ensureHeapHeadroom(20u * 1024u * 1024u)) {
                std::lock_guard<std::mutex> lk(m_bulkMutex);
                m_bgDiskSeenKeys.erase(bgJob.req.key);
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                continue;
            }
            const ResolvedPaths rp = resolveLocalPathsCached(bgJob.req, false);
            const bool needH = bgJob.wantHero && rp.heroPath.empty() && !isNegCached(bgJob.req.key, ArtAssetType::Hero);
            const bool needL = bgJob.wantLogo && rp.logoPath.empty() && !isNegCached(bgJob.req.key, ArtAssetType::Logo);

            bool ok = false;
            if ((needH || needL) && !m_stop.load() && !m_clearing.load() && !(bgCancel && bgCancel->load())) {
                img::DecodedImage dummyHero, dummyLogo, dummyCover;
                // decodeImages = false: writes .img + queues .raw to SD without hoarding 4 MiB buffers in RAM!
                ok = fetchFromApi(bgJob.req, /*forceNetwork=*/false,
                                  needH, needL, /*wantCover=*/false,
                                  dummyHero, dummyLogo, dummyCover,
                                  /*decodeImages=*/false, bgCancel.get());
            }
            const bool wasPausedCancel = (bgCancel && bgCancel->load()) && !m_stop.load() && !m_clearing.load();
            if (wasPausedCancel && (needH || needL)) {
                // Allow retry once overlay closes and preload resumes
                std::lock_guard<std::mutex> lk(m_bulkMutex);
                m_bgDiskSeenKeys.erase(bgJob.req.key);
            } else if (ok) {
                {
                    std::lock_guard<std::mutex> lk(m_pathMutex);
                    m_pathCache.erase(bgJob.req.key);
                }
                {
                    std::lock_guard<std::mutex> lk(m_mutex);
                    m_missingKeys.erase(bgJob.req.key);
                    m_preloadSkipped.erase(bgJob.req.key);
                    if (m_workerFocusedKey == bgJob.req.key) {
                        m_pendingArtReloadKeys.push_back(bgJob.req.key);
                    }
                }
            }
            if ((needH || needL) && !m_stop.load() && !m_clearing.load() && !(bgCancel && bgCancel->load())) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
        } catch (const std::bad_alloc&) {
            trimRamCacheForPressure(0, 0);
            logDiag("[hero] OOM caught in bulkWorkerLoop; yielding");
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        } catch (...) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// INTERACTIVE "WRONG GAME? SEARCH STEAMGRIDDB" + PERSISTED OVERRIDES
// ═════════════════════════════════════════════════════════════════════════════

void SteamGridDbClient::ensureGameSearchThreadLocked() {
    if (!m_gameSearchThread.joinable()) {
        m_gameSearchThread = std::thread(&SteamGridDbClient::gameSearchWorkerLoop, this);
    }
}

void SteamGridDbClient::startGameSearch(const std::string& query) {
    clearAllHostBackoffs();

    const uint64_t gen = m_gameSearchGen.fetch_add(1) + 1;
    m_gameSearchLoading.store(true);
    {
        std::lock_guard<std::mutex> lk(m_gameSearchMutex);
        if (m_gameSearchActiveCancel) m_gameSearchActiveCancel->store(true);
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        m_gameSearchActiveCancel = cancel;
        m_gameSearchResults.clear();
        m_gameSearchStatus = "Searching SteamGridDB...";
        m_pendingGameSearch = GameSearchJob{gen, query, cancel};
        ensureGameSearchThreadLocked();
    }
    m_gameSearchCv.notify_one();
}

std::vector<SgdbGameCandidate> SteamGridDbClient::gameSearchResults() const {
    std::lock_guard<std::mutex> lk(m_gameSearchMutex);
    return m_gameSearchResults;
}

std::string SteamGridDbClient::gameSearchStatus() const {
    std::lock_guard<std::mutex> lk(m_gameSearchMutex);
    return m_gameSearchStatus;
}

void SteamGridDbClient::gameSearchWorkerLoop() {
    moveToWorkerCores();
    CURL* gsCurl = nullptr;
    struct GsCurlGuard {
        CURL*& c;
        ~GsCurlGuard() {
            if (c) {
                curl_easy_cleanup(c);
                c = nullptr;
            }
        }
    } gsCurlGuard{gsCurl};

    while (!m_stop.load()) {
        try {
        GameSearchJob job;
        {
            std::unique_lock<std::mutex> lk(m_gameSearchMutex);
            m_gameSearchCv.wait(lk, [&] { return m_stop.load() || m_pendingGameSearch.has_value(); });
            if (m_stop.load()) break;
            job = std::move(*m_pendingGameSearch);
            m_pendingGameSearch.reset();
        }

        std::string apiKey;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            apiKey = m_apiKey;
        }

        std::vector<SgdbGameCandidate> out;
        std::string status = "No matching games found.";

        const std::string clean = cleanGameTitle(job.query);
        if (apiKey.empty()) {
            status = "Set your SteamGridDB API key in Settings first.";
        } else if (m_authError.load()) {
            status = "SteamGridDB API key rejected (HTTP 401/403). Check Settings.";
        } else if (clean.empty()) {
            status = "Enter a game title to search.";
        } else {
            if (!gsCurl) gsCurl = curl_easy_init();
            const std::string url =
                "https://www.steamgriddb.com/api/v2/search/autocomplete/" + urlEncode(clean);
            HttpResult r = httpGetEx(url, true, apiKey, job.cancel.get(), true, /*bypassBackoff=*/true, gsCurl);
            if (r.status == 401 || r.status == 403) {
                status = "Invalid SteamGridDB API key (HTTP " + std::to_string(r.status) + ").";
            } else if (r.status == 429) {
                status = "SteamGridDB rate-limited (HTTP 429). Try again shortly.";
            } else if (!r.ok()) {
                if (r.curlRc != 0) {
                    status = "Search failed (curl " + std::to_string(r.curlRc) + ": " +
                             curl_easy_strerror(static_cast<CURLcode>(r.curlRc)) + ").";
                } else if (r.status > 0) {
                    status = "Search failed (HTTP " + std::to_string(r.status) + ").";
                } else {
                    status = "Search failed (check Wi-Fi).";
                }
            } else {
                try {
                    auto j = nlohmann::json::parse(r.body);
                    if (j.value("success", false) && j.contains("data") && j["data"].is_array()) {
                        for (const auto& item : j["data"]) {
                            SgdbGameCandidate gc;
                            gc.id       = item.value("id", 0);
                            gc.name     = item.value("name", "");
                            gc.year     = epochToYear(item.value("release_date", int64_t{0}));
                            gc.verified = item.value("verified", false);
                            if (gc.id > 0 && !gc.name.empty()) out.push_back(std::move(gc));
                            if (out.size() >= 16) break;
                        }
                    }
                } catch (...) {}
                if (!out.empty()) {
                    status = "Found " + std::to_string(out.size()) + " games — press A to bind";
                }
            }
        }

        std::lock_guard<std::mutex> lk(m_gameSearchMutex);
        if (m_gameSearchGen.load() == job.gen) {
            m_gameSearchResults = std::move(out);
            m_gameSearchStatus = std::move(status);
            m_gameSearchLoading.store(false);
        }
        } catch (const std::bad_alloc&) {
            trimRamCacheForPressure(0, 0);
            std::lock_guard<std::mutex> lk(m_gameSearchMutex);
            m_gameSearchStatus = "Low memory — try searching again.";
            m_gameSearchLoading.store(false);
        } catch (...) {
            std::lock_guard<std::mutex> lk(m_gameSearchMutex);
            m_gameSearchLoading.store(false);
        }
    }
}

void SteamGridDbClient::setGameOverride(const std::string& key, int sgdbGameId, const std::string& gameName) {
    if (key.empty() || sgdbGameId <= 0) return;
    {
        std::lock_guard<std::mutex> lk(m_overrideMutex);
        m_gameOverrides[key] = GameOverride{sgdbGameId, gameName};
    }
    scheduleOverridesSave();
    clearNegCacheForKey(key);
    {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        m_bgDiskSeenKeys.erase(key);
    }
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_missingKeys.erase(key);
        m_preloadSkipped.erase(key);
        m_preloadAttempted.erase(key);
        m_coverMissingKeys.erase(key);
        m_preloadExhausted = false; m_ringExhausted = false;
    }
}

void SteamGridDbClient::clearGameOverride(const std::string& key) {
    if (key.empty()) return;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(m_overrideMutex);
        if (m_gameOverrides.erase(key) > 0) {
            changed = true;
        }
    }
    if (changed) scheduleOverridesSave();
    clearNegCacheForKey(key);
    {
        std::lock_guard<std::mutex> lk(m_bulkMutex);
        m_bgDiskSeenKeys.erase(key);
    }
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_missingKeys.erase(key);
        m_preloadSkipped.erase(key);
        m_preloadAttempted.erase(key);
        m_coverMissingKeys.erase(key);
        m_preloadExhausted = false; m_ringExhausted = false;
    }
}

int SteamGridDbClient::getGameOverrideId(const std::string& key) const {
    if (key.empty()) return 0;
    std::lock_guard<std::mutex> lk(m_overrideMutex);
    auto it = m_gameOverrides.find(key);
    return (it != m_gameOverrides.end()) ? it->second.sgdbGameId : 0;
}

std::string SteamGridDbClient::getGameOverrideName(const std::string& key) const {
    if (key.empty()) return {};
    std::lock_guard<std::mutex> lk(m_overrideMutex);
    auto it = m_gameOverrides.find(key);
    return (it != m_gameOverrides.end()) ? it->second.gameName : std::string{};
}

// ═════════════════════════════════════════════════════════════════════════════
// 4-PART ARTWORK STUDIO PICKER, HELIUMNX SINGLE-THREAD THUMBS & APPLY
// ═════════════════════════════════════════════════════════════════════════════

void SteamGridDbClient::ensureCandThreadLocked() {
    if (!m_candThread.joinable()) {
        m_candThread = std::thread(&SteamGridDbClient::candWorkerLoop, this);
    }
}

bool SteamGridDbClient::hasNextWantedThumbLocked() const {
    if (m_clearing.load(std::memory_order_relaxed)) return false;
    if (m_thumbReady.size() >= std::max<size_t>(4u, m_maxThumbGpuSlots)) return false;
    for (const auto& w : m_thumbWanted) {
        if (!w.first.empty() && m_thumbCompletedUrls.count(w.first) == 0) {
            return true;
        }
    }
    return false;
}

bool SteamGridDbClient::nextWantedThumbLocked(std::string& outThumbUrl,
                                              std::string& outFallbackUrl) const {
    if (m_clearing.load(std::memory_order_relaxed)) return false;
    if (m_thumbReady.size() >= std::max<size_t>(4u, m_maxThumbGpuSlots)) return false;
    for (const auto& w : m_thumbWanted) {
        if (!w.first.empty() && m_thumbCompletedUrls.count(w.first) == 0) {
            outThumbUrl = w.first;
            outFallbackUrl = w.second;
            if (outFallbackUrl.empty() || outFallbackUrl == outThumbUrl) {
                auto fbit = m_thumbFallbackUrls.find(outThumbUrl);
                if (fbit != m_thumbFallbackUrls.end()) {
                    outFallbackUrl = fbit->second;
                } else {
                    outFallbackUrl.clear();
                }
            }
            return true;
        }
    }
    return false;
}

// Dedicated persistent-CURL transfer owned EXCLUSIVELY by m_candThread (never locks m_httpMutex!).
// Follows HeliumNX http.cpp: curl_easy_reset() forgets options/headers while keeping keep-alive TLS/TCP sockets.
bool SteamGridDbClient::candCurlDownload(void* curlHandle, const std::string& url,
                                         const std::string& bearer,
                                         std::vector<uint8_t>& outBytes,
                                         long& outHttp, int& outRc,
                                         size_t maxBytes,
                                         const std::atomic<bool>* cancel,
                                         const std::atomic<uint64_t>* genAtom,
                                         uint64_t expectedGen) const {
    outBytes.clear();
    outHttp = 0;
    outRc = 0;
    CURL* curl = static_cast<CURL*>(curlHandle);
    if (!curl || url.empty() || m_stop.load() || m_clearing.load() ||
        (cancel && cancel->load(std::memory_order_relaxed)) ||
        (genAtom && genAtom->load(std::memory_order_relaxed) != expectedGen)) {
        return false;
    }

    curl_easy_reset(curl);

    struct curl_slist* headers = nullptr;
    if (!bearer.empty()) {
        std::string auth = "Authorization: Bearer " + bearer;
        headers = curl_slist_append(headers, auth.c_str());
    }

    struct CandWriteCtx {
        CURL* curl = nullptr;
        std::vector<uint8_t>* out = nullptr;
        size_t maxBytes = 10u * 1024u * 1024u;
        bool reserved = false;
    } wctx{curl, &outBytes, maxBytes, false};

    struct CandCancelCtx {
        const std::atomic<bool>* stop;
        const std::atomic<bool>* clearing;
        const std::atomic<bool>* cancel;
        const std::atomic<uint64_t>* genAtom;
        uint64_t expectedGen;
    } cctx{&m_stop, &m_clearing, cancel, genAtom, expectedGen};

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    if (headers) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Chrysalis-NX/2.4.0");
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 4L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 4L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 200L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 15L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,
        +[](void* ptr, size_t size, size_t nmemb, void* userdata) -> size_t {
            auto* ctx = static_cast<CandWriteCtx*>(userdata);
            if (!ctx || !ctx->out || (size != 0 && nmemb > SIZE_MAX / size)) return 0;
            const size_t n = size * nmemb;
            if (ctx->curl) {
                long st = 0;
                curl_easy_getinfo(ctx->curl, CURLINFO_RESPONSE_CODE, &st);
                if (st >= 300 && st < 400) return n;
            }
            if (n > ctx->maxBytes || ctx->out->size() > ctx->maxBytes - n) return 0;
            try {
                if (!ctx->reserved && ctx->curl) {
                    ctx->reserved = true;
                    curl_off_t cl = -1;
                    if (curl_easy_getinfo(ctx->curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl) == CURLE_OK &&
                        cl > 0 && static_cast<uint64_t>(cl) <= ctx->maxBytes) {
                        ctx->out->reserve(static_cast<size_t>(cl));
                    }
                }
                const auto* b = static_cast<const uint8_t*>(ptr);
                ctx->out->insert(ctx->out->end(), b, b + n);
            } catch (const std::bad_alloc&) {
                return 0;
            } catch (...) {
                return 0;
            }
            return n;
        });
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &wctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &cctx);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            const auto* c = static_cast<const CandCancelCtx*>(p);
            if (!c) return 0;
            if (c->stop && c->stop->load(std::memory_order_relaxed)) return 1;
            if (c->clearing && c->clearing->load(std::memory_order_relaxed)) return 1;
            if (c->cancel && c->cancel->load(std::memory_order_relaxed)) return 1;
            if (c->genAtom && c->genAtom->load(std::memory_order_relaxed) != c->expectedGen) return 1;
            return 0;
        });

    auto resetCb = [&]() {
        outBytes.clear();
        wctx.reserved = false;
    };
    const CURLcode rc = performTlsRequest(curl, url, resetCb, &m_stop, cancel, &m_clearing,
                                          genAtom, expectedGen, /*allowInsecureFallback=*/bearer.empty());
    outRc = static_cast<int>(rc);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &outHttp);

    curl_easy_reset(curl);
    if (headers) curl_slist_free_all(headers);

    if (rc != CURLE_OK) {
        outBytes.clear();
        if (rc == CURLE_ABORTED_BY_CALLBACK) outHttp = 0;
        return false;
    }
    if (outHttp < 200 || outHttp >= 300 || outBytes.empty()) {
        outBytes.clear();
        return false;
    }
    return true;
}

void SteamGridDbClient::fetchCandidates(const ArtRequest& req, ArtAssetType type, int explicitGameId) {
    clearAllHostBackoffs();
    m_evictHeroesForThumbs.store(true, std::memory_order_relaxed);
    m_thumbGen.fetch_add(1, std::memory_order_acq_rel);
    m_thumbLoggedFirstStart.store(false, std::memory_order_relaxed);
    m_thumbLoggedFirstDec.store(false, std::memory_order_relaxed);
    m_thumbLoggedFirstOk.store(false, std::memory_order_relaxed);

    const uint64_t gen = m_candGen.fetch_add(1) + 1;
    m_candLoading.store(true);
    const char* label = (type == ArtAssetType::Logo)  ? "Logos"
                      : (type == ArtAssetType::Cover) ? "Covers"
                      : (type == ArtAssetType::Icon)  ? "Tile Covers"
                                                      : "Heroes";
    {
        std::lock_guard<std::mutex> lk(m_candMutex);
        // Cancel ONLY in-flight candidate searches — NEVER cancel in-flight applyCandidateAsync() jobs!
        if (m_candSearchCancel) m_candSearchCancel->store(true);
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        m_candSearchCancel = cancel;
        m_candidates.clear();
        m_candStatus = std::string("Searching ") + label + "...";
        m_thumbWanted.clear();
        m_thumbCompletedUrls.clear();
        m_thumbReady.clear();
        m_thumbLastError.clear();
        // Drop any stale non-apply search jobs while preserving queued applies untouched
        std::deque<CandJob> kept;
        for (auto& j : m_candJobs) {
            if (j.isApply) kept.push_back(std::move(j));
        }
        m_candJobs.swap(kept);
        m_candJobs.push_back(CandJob{false, gen, req, type, explicitGameId, "", cancel});
        ensureCandThreadLocked();
    }
    m_candCv.notify_one();
}

void SteamGridDbClient::startCandidateSearch(const std::string& gameTitle, bool isLogo) {
    ArtRequest req;
    if (!m_focusedKey.empty() &&
        (m_focusedReq.title == gameTitle || m_focusedReq.englishTitle == gameTitle)) {
        req = m_focusedReq;
    } else {
        req.title = gameTitle;
    }
    fetchCandidates(req, isLogo ? ArtAssetType::Logo : ArtAssetType::Hero, 0);
}

std::vector<SgdbCandidate> SteamGridDbClient::candidateResults() const {
    std::lock_guard<std::mutex> lk(m_candMutex);
    return m_candidates;
}

std::string SteamGridDbClient::candidateStatus() const {
    std::string status;
    std::string thumbErr;
    {
        std::lock_guard<std::mutex> lk(m_candMutex);
        status = m_candStatus;
        thumbErr = m_thumbLastError;
    }
    if (!thumbErr.empty()) {
        if (!status.empty()) status += "  •  ";
        status += "Preview error: " + thumbErr;
    }
    return status;
}

void SteamGridDbClient::applyCandidateAsync(const ArtRequest& req, const std::string& imageUrl, ArtAssetType type) {
    if (req.key.empty() || imageUrl.empty()) return;
    clearAllHostBackoffs();
    purgeSaveJobsForKey(req.key, type);

    // Per-(key, type) cancel token ensures re-selecting the same slot cancels only that slot
    // without cancelling searches or concurrent applies for other slots!
    const uint64_t gen = m_applyGen.fetch_add(1) + 1;
    m_candApplying.store(true);
    const char* label = (type == ArtAssetType::Logo)  ? "logo"
                      : (type == ArtAssetType::Cover) ? "box art"
                      : (type == ArtAssetType::Icon)  ? "tile cover"
                                                      : "hero";
    const std::string applyKey = req.key + "#" + std::to_string(static_cast<int>(type));
    {
        std::lock_guard<std::mutex> lk(m_candMutex);
        auto prevIt = m_candApplyCancels.find(applyKey);
        if (prevIt != m_candApplyCancels.end() && prevIt->second) {
            prevIt->second->store(true);
        }
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        m_candApplyCancels[applyKey] = cancel;
        m_candStatus = std::string("Downloading selected ") + label + "...";
        std::deque<CandJob> kept;
        for (auto& j : m_candJobs) {
            if (!j.isApply || j.req.key != req.key || j.type != type) {
                kept.push_back(std::move(j));
            } else if (j.cancel) {
                j.cancel->store(true);
            }
        }
        m_candJobs.swap(kept);
        m_candJobs.push_front(CandJob{true, gen, req, type, 0, imageUrl, cancel});
        ensureCandThreadLocked();
    }
    m_candCv.notify_one();
}

void SteamGridDbClient::applyCandidateAsync(const std::string& key, uint64_t titleId,
                                            const std::string& title,
                                            const std::string& imageUrl, bool isLogo) {
    applyCandidateAsync(ArtRequest{key, titleId, title, "", ""},
                        imageUrl, isLogo ? ArtAssetType::Logo : ArtAssetType::Hero);
}

void SteamGridDbClient::setWantedCandidateThumbs(
    const std::vector<std::pair<std::string, std::string>>& wanted) {
    const int64_t now = nowSteadySec();
    const size_t cap = std::max<size_t>(1u, m_maxThumbGpuSlots);
    std::vector<std::pair<std::string, std::string>> newWanted;
    newWanted.reserve(std::min(wanted.size(), cap));
    std::vector<std::string> retryUrls;
    std::unordered_set<std::string> seenWanted;
    seenWanted.reserve(std::min(wanted.size(), cap));

    // Cap active window to m_maxThumbGpuSlots (visible rows come first in wanted!) so
    // offscreen prefetch rows never evict visible thumbnails on low-RAM Switch 1 heaps.
    size_t considered = 0;
    for (const auto& entry : wanted) {
        if (considered >= cap) break;
        const std::string& thumbUrl = entry.first;
        if (thumbUrl.empty()) continue;
        if (!seenWanted.insert(thumbUrl).second) continue;
        ++considered;

        auto it = m_thumbGpuCache.find(thumbUrl);
        if (it != m_thumbGpuCache.end()) {
            if (!it->second.failed && it->second.tex.valid()) {
                it->second.lastUsed = ++m_thumbLruCounter;
                continue;
            }
            if (it->second.failed && (now - it->second.failedAtSec) < 6) {
                continue;
            }
            m_thumbGpuCache.erase(it);
            retryUrls.push_back(thumbUrl);
        }

        std::string fb = entry.second;
        if (fb == thumbUrl) fb.clear();
        newWanted.emplace_back(thumbUrl, std::move(fb));
    }

    bool shouldNotify = false;
    {
        std::lock_guard<std::mutex> lk(m_candMutex);
        for (const auto& r : retryUrls) {
            m_thumbCompletedUrls.erase(r);
        }
        if (newWanted != m_thumbWanted || !retryUrls.empty()) {
            m_thumbWanted = std::move(newWanted);
            if (hasNextWantedThumbLocked()) {
                ensureCandThreadLocked();
                shouldNotify = true;
            }
        }
    }
    if (shouldNotify) {
        m_candCv.notify_one();
    }
}

const nxui::Texture* SteamGridDbClient::getCandidateThumbTexture(const std::string& thumbUrl,
                                                                 const std::string& fallbackUrl) {
    if (thumbUrl.empty()) return nullptr;
    bool eraseCompleted = false;
    auto it = m_thumbGpuCache.find(thumbUrl);
    if (it != m_thumbGpuCache.end()) {
        it->second.lastUsed = ++m_thumbLruCounter;
        if (!it->second.failed && it->second.tex.valid()) {
            return &it->second.tex;
        }
        if (it->second.failed && (nowSteadySec() - it->second.failedAtSec) < 6) {
            return nullptr;
        }
        m_thumbGpuCache.erase(it);
        eraseCompleted = true;
    }

    bool shouldNotify = false;
    {
        std::lock_guard<std::mutex> lk(m_candMutex);
        if (eraseCompleted) {
            m_thumbCompletedUrls.erase(thumbUrl);
        }
        if (m_thumbCompletedUrls.count(thumbUrl) == 0) {
            bool alreadyWanted = false;
            for (const auto& w : m_thumbWanted) {
                if (w.first == thumbUrl) { alreadyWanted = true; break; }
            }
            if (!alreadyWanted) {
                std::string resolvedFallback = fallbackUrl;
                if (resolvedFallback.empty() || resolvedFallback == thumbUrl) {
                    auto fbit = m_thumbFallbackUrls.find(thumbUrl);
                    if (fbit != m_thumbFallbackUrls.end()) {
                        resolvedFallback = fbit->second;
                    } else {
                        resolvedFallback.clear();
                    }
                }
                if (m_thumbWanted.size() >= m_maxThumbGpuSlots) {
                    m_thumbWanted.erase(m_thumbWanted.begin());
                }
                m_thumbWanted.emplace_back(thumbUrl, std::move(resolvedFallback));
                ensureCandThreadLocked();
                shouldNotify = true;
            }
        }
    }
    if (shouldNotify) {
        m_candCv.notify_one();
    }
    return nullptr;
}

std::string SteamGridDbClient::candidateThumbError(const std::string& thumbUrl) const {
    if (thumbUrl.empty()) return {};
    auto it = m_thumbGpuCache.find(thumbUrl);
    if (it != m_thumbGpuCache.end() && it->second.failed) {
        return it->second.errorText.empty() ? std::string("Preview failed") : it->second.errorText;
    }
    return {};
}

bool SteamGridDbClient::hasPendingThumbs() const {
    if (m_thumbDownloading.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lk(m_candMutex);
    return !m_thumbReady.empty() || hasNextWantedThumbLocked();
}

std::vector<std::string> SteamGridDbClient::takeAppliedIconKeys() {
    std::lock_guard<std::mutex> lk(m_candMutex);
    std::vector<std::string> out;
    out.swap(m_appliedIconKeys);
    return out;
}

void SteamGridDbClient::clearCandidateThumbs() {
    m_thumbGen.fetch_add(1, std::memory_order_acq_rel);
    m_evictHeroesForThumbs.store(true, std::memory_order_relaxed);
    m_thumbLoggedFirstStart.store(false, std::memory_order_relaxed);
    m_thumbLoggedFirstDec.store(false, std::memory_order_relaxed);
    m_thumbLoggedFirstOk.store(false, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(m_candMutex);
        m_thumbWanted.clear();
        m_thumbCompletedUrls.clear();
        m_thumbReady.clear();
        m_thumbLastError.clear();
    }
    m_thumbGpuCache.clear();
    m_thumbVersion.fetch_add(1, std::memory_order_relaxed);
    m_candCv.notify_one();
}

void SteamGridDbClient::candWorkerLoop() {
    moveToWorkerCores();
    CURL* candCurl = nullptr;
    struct CandCurlGuard {
        CURL*& c;
        ~CandCurlGuard() {
            if (c) {
                curl_easy_cleanup(c);
                c = nullptr;
            }
        }
    } curlGuard{candCurl};

    while (!m_stop.load()) {
        try {
        enum class WorkKind { Nothing, Job, Thumb, IdleReset };
        WorkKind what = WorkKind::Nothing;
        CandJob job;
        std::string thumbUrl;
        std::string fallbackUrl;
        uint64_t thumbGen = 0;

        {
            std::unique_lock<std::mutex> lk(m_candMutex);
            m_candCv.wait(lk, [&] {
                return m_stop.load() ||
                       !m_candJobs.empty() ||
                       hasNextWantedThumbLocked() ||
                       (candCurl != nullptr && !m_artPickerActive.load(std::memory_order_acquire));
            });
            if (m_stop.load()) break;

            if (!m_candJobs.empty()) {
                what = WorkKind::Job;
                job = std::move(m_candJobs.front());
                m_candJobs.pop_front();
            } else if (nextWantedThumbLocked(thumbUrl, fallbackUrl)) {
                what = WorkKind::Thumb;
                thumbGen = m_thumbGen.load(std::memory_order_acquire);
                m_thumbDownloading.store(true, std::memory_order_release);
            } else if (candCurl != nullptr && !m_artPickerActive.load(std::memory_order_acquire)) {
                what = WorkKind::IdleReset;
            }
        }

        if (what == WorkKind::IdleReset) {
            curl_easy_cleanup(candCurl);
            candCurl = nullptr;
            continue;
        }
        if (what == WorkKind::Nothing) {
            continue;
        }

        if (!candCurl) {
            candCurl = curl_easy_init();
        }

        // ── Priority 2: Preview Thumbnail Download (HeliumNX loadThumb) ──────
        if (what == WorkKind::Thumb) {
            struct ThumbDownloadingGuard {
                std::atomic<bool>& flag;
                explicit ThumbDownloadingGuard(std::atomic<bool>& f) : flag(f) {}
                ~ThumbDownloadingGuard() { flag.store(false, std::memory_order_release); }
            } dlGuard(m_thumbDownloading);

            auto isThumbStale = [&]() {
                return m_stop.load() || m_clearing.load() ||
                       m_thumbGen.load(std::memory_order_acquire) != thumbGen;
            };

            if (!isThumbStale()) {
                ensureHeapHeadroom(16u * 1024u * 1024u);

                if (!m_thumbLoggedFirstStart.exchange(true, std::memory_order_relaxed)) {
                    logDiag("[thumb] start gen=%llu host=%s",
                            static_cast<unsigned long long>(thumbGen),
                            switchu::tls::hostOf(thumbUrl).c_str());
                    requestDiagFlush(false);
                }

                std::vector<uint8_t> bytes;
                long http = 0;
                int rc = 0;
                bool dlOk = false;
                std::string diagHostUrl = thumbUrl;

                // Up to 2 attempts on primary thumbUrl (HeliumNX loadThumb pattern, zero auth header!)
                for (int attempt = 0; attempt < 2 && !dlOk && !isThumbStale(); ++attempt) {
                    dlOk = candCurlDownload(candCurl, thumbUrl, "", bytes, http, rc,
                                            6u * 1024u * 1024u, nullptr, &m_thumbGen, thumbGen);
                    dlOk = dlOk && http >= 200 && http < 300 && bytes.size() >= 32;
                }

                img::DecodedImage decoded;
                if (dlOk && !isThumbStale() && img::isSupportedImageMagic(bytes.data(), bytes.size())) {
                    decoded = img::decodeMemory(bytes.data(), bytes.size(), kThumbMaxSide);
                }

                unsigned magicB[4] = {
                    bytes.size() > 0 ? bytes[0] : 0u,
                    bytes.size() > 1 ? bytes[1] : 0u,
                    bytes.size() > 2 ? bytes[2] : 0u,
                    bytes.size() > 3 ? bytes[3] : 0u,
                };
                size_t diagBytes = bytes.size();

                if (!decoded.valid() && !isThumbStale() &&
                    !fallbackUrl.empty() && fallbackUrl != thumbUrl) {
                    // Release failed primary bytes BEFORE downloading up to 10 MiB fallback!
                    std::vector<uint8_t>().swap(bytes);
                    ensureHeapHeadroom(16u * 1024u * 1024u);

                    std::vector<uint8_t> fbBytes;
                    long fbHttp = 0;
                    int fbRc = 0;
                    bool fbDlOk = candCurlDownload(candCurl, fallbackUrl, "", fbBytes, fbHttp, fbRc,
                                                   10u * 1024u * 1024u, nullptr, &m_thumbGen, thumbGen);
                    fbDlOk = fbDlOk && fbHttp >= 200 && fbHttp < 300 && fbBytes.size() >= 32;
                    if (fbDlOk && !isThumbStale() && img::isSupportedImageMagic(fbBytes.data(), fbBytes.size())) {
                        decoded = img::decodeMemory(fbBytes.data(), fbBytes.size(), kThumbMaxSide);
                    }
                    diagBytes = fbBytes.size();
                    magicB[0] = fbBytes.size() > 0 ? fbBytes[0] : 0u;
                    magicB[1] = fbBytes.size() > 1 ? fbBytes[1] : 0u;
                    magicB[2] = fbBytes.size() > 2 ? fbBytes[2] : 0u;
                    magicB[3] = fbBytes.size() > 3 ? fbBytes[3] : 0u;
                    if (!decoded.valid()) {
                        http = fbHttp;
                        rc = fbRc;
                        dlOk = fbDlOk;
                        diagHostUrl = fallbackUrl;
                    }
                    std::vector<uint8_t>().swap(fbBytes);
                } else {
                    std::vector<uint8_t>().swap(bytes);
                }

                const bool stale = isThumbStale();
                std::string failReason;
                if (decoded.valid() && !stale) {
                    if (!m_thumbLoggedFirstDec.exchange(true, std::memory_order_relaxed)) {
                        logDiag("[thumb] dec ok w=%d h=%d bytes=%zu",
                                decoded.width, decoded.height, diagBytes);
                        requestDiagFlush(false);
                    }
                } else if (!stale) {
                    logDiag("[thumb] fail host=%s http=%ld rc=%d bytes=%zu magic=%02X%02X%02X%02X",
                            switchu::tls::hostOf(diagHostUrl).c_str(), http, rc, diagBytes,
                            magicB[0], magicB[1], magicB[2], magicB[3]);
                    requestDiagFlush(false);
                    if (!dlOk) {
                        if (http > 0 && (http < 200 || http >= 300)) {
                            failReason = "HTTP " + std::to_string(http);
                        } else if (rc != 0) {
                            failReason = "curl " + std::to_string(rc);
                        } else if (http >= 200 && http < 300) {
                            failReason = "Decode err";
                        } else {
                            failReason = "Net timeout";
                        }
                    } else {
                        failReason = "Decode err";
                    }
                }

                // Compute decodedOk BEFORE std::move(decoded)! Brace-init evaluates
                // left-to-right, so reading !decoded.valid() after std::move(decoded)
                // always marked every valid thumbnail as failed!
                const bool decodedOk = decoded.valid();
                std::lock_guard<std::mutex> lk(m_candMutex);
                if (!m_stop.load() && !m_clearing.load() &&
                    m_thumbGen.load(std::memory_order_acquire) == thumbGen) {
                    if (!decodedOk && !failReason.empty()) {
                        m_thumbLastError = failReason;
                    }
                    m_thumbCompletedUrls.insert(thumbUrl);
                    m_thumbReady.push_back(ThumbReady{
                        thumbGen, std::move(thumbUrl), std::move(decoded),
                        !decodedOk, std::move(failReason)
                    });
                }
            }
            continue;
        }

        // ── Priority 1A: Apply Selected Artwork Job (persistent candCurl!) ───
        if (job.isApply) {
            const std::string applyKey = job.req.key + "#" + std::to_string(static_cast<int>(job.type));
            struct ApplyStateGuard {
                SteamGridDbClient* self;
                const std::string& key;
                const std::shared_ptr<std::atomic<bool>>& cancel;
                ~ApplyStateGuard() {
                    std::lock_guard<std::mutex> lk(self->m_candMutex);
                    auto cit = self->m_candApplyCancels.find(key);
                    if (cit != self->m_candApplyCancels.end() && cit->second == cancel) {
                        self->m_candApplyCancels.erase(cit);
                    }
                    bool anyQueuedApply = false;
                    for (const auto& j : self->m_candJobs) {
                        if (j.isApply) { anyQueuedApply = true; break; }
                    }
                    if (!anyQueuedApply) {
                        self->m_candApplying.store(false);
                    }
                }
            } applyGuard{this, applyKey, job.cancel};

            auto isApplyCancelled = [&]() {
                return m_stop.load() || m_clearing.load() ||
                       (job.cancel && job.cancel->load(std::memory_order_acquire));
            };

            if (isApplyCancelled()) {
                continue;
            }

            ensureHeapHeadroom(18u * 1024u * 1024u);

            std::vector<uint8_t> bytes;
            long status = 0;
            int curlRc = 0;
            const bool dlOk = candCurlDownload(candCurl, job.imageUrl, "", bytes, status, curlRc,
                                               10u * 1024u * 1024u, job.cancel.get(),
                                               nullptr, 0);

            if (!dlOk && !isApplyCancelled()) {
                logDiag("[picker] apply dl fail host=%s http=%ld rc=%d bytes=%zu",
                        switchu::tls::hostOf(job.imageUrl).c_str(), status, curlRc, bytes.size());
                requestDiagFlush(false);
            }

            // Icon apply: validate via stbi_info/WebPGetInfo (header-only!) — ZERO double full-res decode!
            if (job.type == ArtAssetType::Icon) {
                const bool stale = isApplyCancelled();
                const bool validIcon = (!stale && dlOk && validateImageHeaderFast(bytes));
                if (!stale && validIcon) {
                    const std::string skey = sanitizeKey(job.req.key);
                    const std::string legacy = legacySanitizeKey(job.req.key);
                    const std::string customDir = std::string(Config::kCustomArtDir) + "/" + skey;
                    const std::string dstPath   = customDir + "/icon.img";
                    if (!m_clearing.load() && writeAtomicFile(dstPath, bytes.data(), bytes.size())) {
                        std::error_code ec;
                        for (const char* altExt : {".png", ".jpg", ".jpeg", ".webp"}) {
                            fs::remove(customDir + "/icon" + altExt, ec);
                            ec.clear();
                        }
                        if (!legacy.empty() && legacy != skey) {
                            const std::string ldir = std::string(Config::kCustomArtDir) + "/" + legacy;
                            for (const char* altExt : {".png", ".jpg", ".jpeg", ".webp", ".img"}) {
                                fs::remove(ldir + "/icon" + altExt, ec);
                                ec.clear();
                            }
                        }
                        if (job.req.titleId != 0) {
                            char tidHex[20]{};
                            std::snprintf(tidHex, sizeof(tidHex), "%016llX",
                                          static_cast<unsigned long long>(job.req.titleId));
                            if (skey != tidHex) {
                                const std::string tidDir = std::string(Config::kCustomArtDir) + "/" + tidHex;
                                for (const char* altExt : {".png", ".jpg", ".jpeg", ".webp", ".img"}) {
                                    fs::remove(tidDir + "/icon" + altExt, ec);
                                    ec.clear();
                                }
                            }
                        }
                        switchu::commitSdCard("art_studio_icon");
                        std::lock_guard<std::mutex> lk(m_candMutex);
                        m_appliedIconKeys.push_back(job.req.key);
                        if (m_applyGen.load() == job.gen) {
                            m_candStatus = "Applied new Tile Cover!";
                        }
                    } else {
                        std::lock_guard<std::mutex> lk(m_candMutex);
                        if (m_applyGen.load() == job.gen) m_candStatus = "Failed saving Tile Cover to SD card.";
                    }
                } else if (!stale) {
                    std::string errMsg = "Download failed";
                    if (!dlOk) {
                        if (curlRc != 0) {
                            errMsg += " (curl " + std::to_string(curlRc) + ": " +
                                      curl_easy_strerror(static_cast<CURLcode>(curlRc)) + ")";
                        } else if (status > 0) {
                            errMsg += " (HTTP " + std::to_string(status) + ")";
                        } else {
                            errMsg += " (check Wi-Fi)";
                        }
                    } else {
                        errMsg = "Image decode failed (unsupported or oversized image).";
                    }
                    std::lock_guard<std::mutex> lk(m_candMutex);
                    if (m_applyGen.load() == job.gen) m_candStatus = std::move(errMsg);
                }
                continue;
            }

            img::DecodedImage baked;
            if (!isApplyCancelled() && dlOk && bytes.size() >= 64) {
                baked = bakeAssetFromBytes(bytes, job.type, /*rejectRemovedNotice=*/false, nullptr);
            }

            const bool stale = isApplyCancelled();
            if (!stale && baked.valid()) {
                // Purge any pending stale .raw writes for this key+slot BEFORE writing new pick!
                purgeSaveJobsForKey(job.req.key, job.type);

                // 1. Back up existing local art into kept/ before writing new pick
                backupToKept(job.req.key, job.type);

                const std::string skey     = sanitizeKey(job.req.key);
                const std::string legacy   = legacySanitizeKey(job.req.key);
                const std::string stem     = slotFileStem(job.type);
                const std::string cacheDir = std::string(Config::kSgdbCacheDir) + "/" + skey;
                const std::string dstPath  = cacheDir + "/" + stem + ".img";
                const bool hq = m_highQuality.load(std::memory_order_relaxed);
                const std::string rawPath  = (job.type == ArtAssetType::Hero)
                                                 ? (cacheDir + (hq ? "/hero.1280x720.raw" : "/hero.640x360.raw"))
                                                 : (job.type == ArtAssetType::Logo)
                                                       ? (cacheDir + "/logo.chrysalis.raw")
                                                       : (cacheDir + "/cover.300x450.raw");

                const size_t srcBytes = bytes.size();
                if (!m_clearing.load() && writeAtomicFile(dstPath, bytes.data(), srcBytes)) {
                    std::vector<uint8_t>().swap(bytes);
                    std::error_code ec;
                    // Remove conflicting custom_art/<skey>/<stem>.* (and custom_art/<tid>/<stem>.*)
                    // so Local SD / QR Companion overrides NEVER silently shadow newly applied SGDB picks!
                    auto removeConflictingOverrides = [&](const std::string& dir) {
                        for (const char* ext : {".img", ".png", ".jpg", ".jpeg", ".webp"}) {
                            fs::remove(dir + "/" + stem + ext, ec);
                            ec.clear();
                        }
                        if (job.type == ArtAssetType::Cover) {
                            for (const char* ext : {".img", ".png", ".jpg", ".jpeg", ".webp"}) {
                                fs::remove(dir + "/grid" + ext, ec);
                                ec.clear();
                            }
                        }
                    };
                    removeConflictingOverrides(std::string(Config::kCustomArtDir) + "/" + skey);
                    if (!legacy.empty() && legacy != skey) {
                        removeConflictingOverrides(std::string(Config::kCustomArtDir) + "/" + legacy);
                    }
                    if (job.req.titleId != 0) {
                        char tidUpper[20]{};
                        std::snprintf(tidUpper, sizeof(tidUpper), "%016llX",
                                      static_cast<unsigned long long>(job.req.titleId));
                        if (skey != tidUpper) {
                            removeConflictingOverrides(std::string(Config::kCustomArtDir) + "/" + tidUpper);
                        }
#ifndef __SWITCH__
                        char tidLower[20]{};
                        std::snprintf(tidLower, sizeof(tidLower), "%016llx",
                                      static_cast<unsigned long long>(job.req.titleId));
                        if (skey != tidLower && std::strcmp(tidUpper, tidLower) != 0) {
                            removeConflictingOverrides(std::string(Config::kCustomArtDir) + "/" + tidLower);
                        }
#endif
                    }
                    // Also remove alternate extensions in cacheDir so <stem>.img is unambiguous
                    for (const char* altExt : {".png", ".jpg", ".jpeg", ".webp"}) {
                        fs::remove(cacheDir + "/" + stem + altExt, ec);
                        ec.clear();
                    }

                    // Remove stale raw caches & write fresh raw BEFORE notifying UI reload (zero double-decode race!)
                    if (job.type == ArtAssetType::Hero) {
                        fs::remove(cacheDir + "/hero.640x360.raw", ec); ec.clear();
                        fs::remove(cacheDir + "/hero.1280x720.raw", ec); ec.clear();
                    } else {
                        fs::remove(rawPath, ec); ec.clear();
                    }
                    if (!m_clearing.load()) {
                        saveChrysalisRaw(rawPath, srcBytes, baked);
                        switchu::commitSdCard("art_studio_apply");
                    }

                    if (job.type == ArtAssetType::Hero || job.type == ArtAssetType::Cover) {
                        nxui::Color acc = img::extractAccentColor(baked);
                        if (acc.a > 0.01f) recordAccent(job.req.key, acc);
                    }

                    clearNegCacheForSlot(job.req.key, job.type);
                    {
                        std::lock_guard<std::mutex> lk(m_pathMutex);
                        m_pathCache.erase(job.req.key);
                    }
                    {
                        std::lock_guard<std::mutex> lk(m_mutex);
                        auto it = m_ramMap.find(job.req.key);
                        if (it != m_ramMap.end()) {
                            m_ramBytes -= it->second->approxBytes();
                            m_ramLru.erase(it->second);
                            m_ramMap.erase(it);
                        }
                        m_missingKeys.erase(job.req.key);
                        m_preloadSkipped.erase(job.req.key);
                        m_preloadAttempted.erase(job.req.key);
                        m_coverMissingKeys.erase(job.req.key);
                        m_preloadExhausted = false; m_ringExhausted = false;
                        if (m_workerFocusedKey == job.req.key && m_activeCancel) {
                            m_activeCancel->store(true);
                        }
                        m_pendingArtReloadKeys.push_back(job.req.key);
                    }
                    const char* label = (job.type == ArtAssetType::Logo)  ? "Logo"
                                      : (job.type == ArtAssetType::Cover) ? "Cover"
                                                                          : "Hero";
                    std::lock_guard<std::mutex> lk(m_candMutex);
                    if (m_applyGen.load() == job.gen) {
                        m_candStatus = std::string("Applied new ") + label + "!";
                    }
                } else {
                    std::lock_guard<std::mutex> lk(m_candMutex);
                    if (m_applyGen.load() == job.gen) m_candStatus = "Failed saving image to SD card.";
                }
            } else if (!stale) {
                std::string errMsg = "Download failed";
                if (!dlOk) {
                    if (curlRc != 0) {
                        errMsg += " (curl " + std::to_string(curlRc) + ": " +
                                  curl_easy_strerror(static_cast<CURLcode>(curlRc)) + ")";
                    } else if (status > 0) {
                        errMsg += " (HTTP " + std::to_string(status) + ")";
                    } else {
                        errMsg += " (check Wi-Fi)";
                    }
                } else {
                    errMsg = "Image decode failed (unsupported or oversized image).";
                }
                std::lock_guard<std::mutex> lk(m_candMutex);
                if (m_applyGen.load() == job.gen) m_candStatus = std::move(errMsg);
            }

            continue;
        }

        // ── Priority 1B: Candidate Search Job (uses dedicated candCurl — zero m_httpMutex stall!) ──
        if (m_candGen.load() != job.gen) continue;

        std::string apiKey;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            apiKey = m_apiKey;
        }

        std::vector<SgdbCandidate> out;
        std::string status = "No artwork found.";
        bool netErr = false;
        long lastHttp = 0;
        int lastCurlRc = 0;
        std::vector<int> matchedGids;

        if (!apiKey.empty() && !m_authError.load()) {
            if (job.explicitGameId > 0) {
                matchedGids.push_back(job.explicitGameId);
            } else {
                matchedGids = resolveSgdbGameIds(job.req, apiKey, job.cancel.get(), netErr,
                                                 /*bypassBackoff=*/true, &lastHttp, &lastCurlRc, candCurl);
            }
            for (int gid : matchedGids) {
                bool qNetErr = false;
                long qHttp = 0;
                int qRc = 0;
                auto cands = querySgdbCandidatesForGame(gid, job.type, apiKey, true, job.cancel.get(),
                                                        qNetErr, /*bypassBackoff=*/true, &qHttp, &qRc, candCurl);
                if (qHttp != 0) lastHttp = qHttp;
                if (qRc != 0) lastCurlRc = qRc;
                if (qNetErr) netErr = true;
                for (auto& c : cands) {
                    out.push_back(std::move(c));
                    if (out.size() >= 24) break;
                }
                if (out.size() >= 12) break;
            }
        }

        // Populate Zero-Key instant sources in Artwork Studio too if enabled & SGDB had none!
        if (out.empty() && m_zeroKeyFallback.load() && !m_stop.load() &&
            !(job.cancel && job.cancel->load())) {
            const int appId = resolveSteamAppId(job.req, job.cancel.get(), /*bypassBackoff=*/true, nullptr, candCurl);
            if (appId > 0) {
                const std::string cdn =
                    "https://shared.fastly.steamstatic.com/store_item_assets/steam/apps/" +
                    std::to_string(appId) + "/";
                if (job.type == ArtAssetType::Hero) {
                    out.push_back(SgdbCandidate{cdn + "library_hero.jpg", cdn + "library_hero.jpg",
                                                "official", 1920, 620, 100, "Steam Store", appId});
                } else if (job.type == ArtAssetType::Logo) {
                    out.push_back(SgdbCandidate{cdn + "logo_2x.png", cdn + "logo.png",
                                                "official", 640, 256, 100, "Steam Store", appId});
                } else if (job.type == ArtAssetType::Cover) {
                    out.push_back(SgdbCandidate{cdn + "library_600x900_2x.jpg", cdn + "library_600x900.jpg",
                                                "official", 600, 900, 100, "Steam Store", appId});
                } else if (job.type == ArtAssetType::Icon) {
                    out.push_back(SgdbCandidate{cdn + "library_600x900_2x.jpg", cdn + "library_600x900.jpg",
                                                "official", 600, 900, 95, "Steam Store", appId});
                    out.push_back(SgdbCandidate{cdn + "header.jpg", cdn + "header.jpg",
                                                "official", 460, 215, 85, "Steam Store", appId});
                }
            }
            if (job.req.titleId != 0 && !job.req.isHomebrew && job.req.ticoSystem.empty()) {
                char tidUpper[20]{};
                std::snprintf(tidUpper, sizeof(tidUpper), "%016llX", static_cast<unsigned long long>(job.req.titleId));
                if (job.type == ArtAssetType::Hero) {
                    const std::string nlib = std::string("https://api.nlib.cc/nx/") + tidUpper + "/banner/1280/720";
                    const std::string tf   = std::string("https://tinfoil.media/thi/") + tidUpper + "/1280/720/";
                    out.push_back(SgdbCandidate{nlib, nlib, "official", 1280, 720, 90, "Nintendo eShop (nlib)", 0});
                    out.push_back(SgdbCandidate{tf, tf, "official", 1280, 720, 85, "Nintendo eShop (tinfoil)", 0});
                } else if (job.type == ArtAssetType::Cover || job.type == ArtAssetType::Icon) {
                    const std::string tf = std::string("https://tinfoil.media/ti/") + tidUpper + "/600/900/";
                    out.push_back(SgdbCandidate{tf, tf, "official", 600, 900, 90, "Nintendo eShop", 0});
                }
            }
            const std::string lrSys = libretroSystemName(job.req);
            if (!lrSys.empty()) {
                int dy = 0;
                const std::string base = stripRomTags(!job.req.englishTitle.empty() ? job.req.englishTitle : job.req.title, dy);
                const std::string nm = sanitizeLibretroFilename(base + " (USA)");
                if (!nm.empty()) {
                    const std::string folder = (job.type == ArtAssetType::Cover || job.type == ArtAssetType::Icon) ? "Named_Boxarts"
                                             : (job.type == ArtAssetType::Logo)  ? "Named_Logos"
                                                                                 : "Named_Titles";
                    const std::string url = "https://thumbnails.libretro.com/" + lrSys + "/" + folder + "/" + urlEncode(nm) + ".png";
                    out.push_back(SgdbCandidate{url, url, "retro", 0, 0, 80, "Libretro", 0});
                }
            }
        }

        const char* kindPl = (job.type == ArtAssetType::Logo)  ? "logos"
                           : (job.type == ArtAssetType::Cover) ? "box arts"
                           : (job.type == ArtAssetType::Icon)  ? "tile covers"
                                                               : "heroes";
        if (!out.empty()) {
            status = "Found " + std::to_string(out.size()) + " " + kindPl + " — press A to apply";
        } else if (m_authError.load() || lastHttp == 401 || lastHttp == 403) {
            status = "Invalid SteamGridDB API key (HTTP " + std::to_string(lastHttp ? lastHttp : 401L) + "). Check Settings.";
        } else if (lastHttp == 429) {
            status = "SteamGridDB rate-limited (HTTP 429). Try again in a moment.";
        } else if (apiKey.empty() && !m_zeroKeyFallback.load()) {
            status = "Set your SteamGridDB API key in Settings first.";
        } else if (netErr) {
            if (lastCurlRc != 0) {
                status = "SGDB network error (curl " + std::to_string(lastCurlRc) + ": " +
                         curl_easy_strerror(static_cast<CURLcode>(lastCurlRc)) + ").";
            } else if (lastHttp > 0) {
                status = "SteamGridDB error (HTTP " + std::to_string(lastHttp) + ").";
            } else {
                status = "Network error searching SteamGridDB (check Wi-Fi).";
            }
        } else if (!matchedGids.empty()) {
            status = "No " + std::string(kindPl) + " on SteamGridDB for this game — press Y to try another match.";
        } else {
            status = "No SGDB match for \"" + cleanGameTitle(!job.req.englishTitle.empty() ? job.req.englishTitle : job.req.title) +
                     "\" — press Y to search manually.";
        }

        const bool searchCancelled = m_stop.load() || (job.cancel && job.cancel->load()) ||
                                     (m_candGen.load() != job.gen);
        if (!searchCancelled && (out.empty() || netErr)) {
            logDiag("[picker] search key=%s type=%d found=%zu gids=%zu netErr=%d http=%ld rc=%d",
                    job.req.key.c_str(), static_cast<int>(job.type),
                    out.size(), matchedGids.size(), netErr ? 1 : 0, lastHttp, lastCurlRc);
            requestDiagFlush(false);
        }

        // Store candidates, bump candidateVersion(), and AUTO-SEED first 8 thumbnails immediately
        // so m_candThread begins downloading thumbs 0..7 on the very next loop iteration (0 ms delay)!
        std::lock_guard<std::mutex> lk(m_candMutex);
        if (m_candGen.load() == job.gen) {
            m_thumbFallbackUrls.clear();
            for (const auto& c : out) {
                if (!c.thumbUrl.empty() && !c.url.empty() && c.thumbUrl != c.url) {
                    m_thumbFallbackUrls[c.thumbUrl] = c.url;
                }
            }
            m_candidates = std::move(out);
            m_candStatus = std::move(status);
            m_candLoading.store(false);
            m_candVersion.fetch_add(1, std::memory_order_relaxed);
            if (m_thumbWanted.empty() && !m_candidates.empty()) {
                const size_t seedN = std::min<size_t>(8u, m_candidates.size());
                m_thumbWanted.reserve(seedN);
                for (size_t i = 0; i < seedN; ++i) {
                    const auto& c = m_candidates[i];
                    const std::string tUrl = !c.thumbUrl.empty() ? c.thumbUrl : c.url;
                    if (!tUrl.empty()) {
                        m_thumbWanted.emplace_back(tUrl, c.url != tUrl ? c.url : std::string{});
                    }
                }
            }
        }
        } catch (const std::bad_alloc&) {
            trimRamCacheForPressure(0, 0);
            m_candLoading.store(false);
            m_thumbDownloading.store(false);
            logDiag("[hero] OOM caught in candWorkerLoop");
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        } catch (...) {
            m_candLoading.store(false);
            m_thumbDownloading.store(false);
        }
    }
}

} // namespace chrysalis

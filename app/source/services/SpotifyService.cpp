#include "services/SpotifyService.hpp"
#include "core/ClockWrap.hpp"
#include "core/DisplayFit.hpp"
#include "core/WorkerAffinity.hpp"
#include "discord_stack/core/BackgroundThread.hpp"
#include <switchu/sd_commit.hpp>
#include <switchu/tls_roots.hpp>
#include <curl/curl.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>
#include <nlohmann/json.hpp>
#include <switch.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {

constexpr const char* kScopes =
    "user-read-playback-state user-modify-playback-state user-read-currently-playing "
    "user-read-recently-played playlist-read-private playlist-read-collaborative";
constexpr int kShutdownBudgetMs = 300;

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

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

bool ctEqual(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

bool isValidClientId(const std::string& s) {
    if (s.size() != 32) return false;
    for (unsigned char c : s) {
        if (!std::isxdigit(c)) return false;
    }
    return true;
}

std::string urlEncode(const std::string& s) {
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            char buf[4]{};
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

std::string urlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() &&
            std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            char hex[3] = {s[i + 1], s[i + 2], 0};
            out.push_back(static_cast<char>(std::strtol(hex, nullptr, 16)));
            i += 2;
        } else if (s[i] == '+') {
            out.push_back(' ');
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string queryParam(const std::string& query, const std::string& key) {
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        std::string pair = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        size_t eq = pair.find('=');
        if (pair.substr(0, eq) == key) {
            return eq == std::string::npos ? std::string{} : urlDecode(pair.substr(eq + 1));
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return {};
}

std::string base64Url(const unsigned char* data, size_t len) {
    static constexpr const char* kAlpha =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve((len * 4 + 2) / 3);
    for (size_t i = 0; i < len; i += 3) {
        const unsigned v = (static_cast<unsigned>(data[i]) << 16) |
                           (i + 1 < len ? (static_cast<unsigned>(data[i + 1]) << 8) : 0u) |
                           (i + 2 < len ? static_cast<unsigned>(data[i + 2]) : 0u);
        out.push_back(kAlpha[(v >> 18) & 63]);
        out.push_back(kAlpha[(v >> 12) & 63]);
        if (i + 1 < len) out.push_back(kAlpha[(v >> 6) & 63]);
        if (i + 2 < len) out.push_back(kAlpha[v & 63]);
    }
    return out;
}

std::string randomAlnum(size_t len) {
    static constexpr const char* kChars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    std::vector<unsigned char> raw(len);
    randomGet(raw.data(), raw.size());
    std::string out;
    out.reserve(len);
    for (unsigned char b : raw) out.push_back(kChars[b % 62]);
    return out;
}

std::string buildAuthorizeUrl(const std::string& clientId,
                              const std::string& verifier,
                              const std::string& state) {
    unsigned char digest[32]{};
#if MBEDTLS_VERSION_MAJOR >= 3
    mbedtls_sha256(reinterpret_cast<const unsigned char*>(verifier.data()),
                   verifier.size(), digest, 0);
#else
    mbedtls_sha256_ret(reinterpret_cast<const unsigned char*>(verifier.data()),
                       verifier.size(), digest, 0);
#endif
    return std::string("https://accounts.spotify.com/authorize?client_id=") + urlEncode(clientId) +
           "&response_type=code&redirect_uri=" + urlEncode(SpotifyService::kDefaultRedirect) +
           "&code_challenge_method=S256&code_challenge=" + base64Url(digest, sizeof(digest)) +
           "&scope=" + urlEncode(kScopes) +
           "&state=" + urlEncode(state);
}

std::string htmlEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

void sendAll(int fd, const std::string& s) {
    size_t sent = 0;
    while (sent < s.size()) {
        const ssize_t n = ::send(fd, s.data() + sent, s.size() - sent, kSendFlags);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

void sendStatus(int fd, int code, const char* statusText, const std::string& body,
                const std::string& extraHeaders = {}) {
    const std::string resp =
        "HTTP/1.1 " + std::to_string(code) + " " + statusText + "\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Cache-Control: no-store\r\n"
        "Referrer-Policy: no-referrer\r\n"
        "Connection: close\r\n" + extraHeaders +
        "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    sendAll(fd, resp);
}

void sendHtml(int fd, const std::string& body) {
    const std::string resp =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Cache-Control: no-store\r\n"
        "Referrer-Policy: no-referrer\r\n"
        "Connection: close\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    sendAll(fd, resp);
}

std::string buildLoginHtml(const std::string& sessionToken,
                           const std::string& clientId,
                           const std::string& authUrl,
                           const std::string& bannerMsg,
                           bool isError) {
    const std::string base = "/" + htmlEscape(sessionToken);
    std::string html =
        "<!doctype html><html><head><meta charset=utf-8>"
        "<meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>Chrysalis-NX • Spotify Sign In</title>"
        "<style>"
        "body{margin:0;font-family:-apple-system,BlinkMacSystemFont,sans-serif;background:#0e1217;color:#eef2f7;padding:20px}"
        ".card{max-width:520px;margin:0 auto;background:#171d26;border:1px solid #263140;border-radius:18px;padding:22px}"
        "h1{margin:0 0 6px;font-size:22px;color:#1ed760}p{color:#b4c0cf;line-height:1.45;font-size:14px}"
        ".step{background:#11161d;border:1px solid #232d3b;border-radius:12px;padding:14px;margin:12px 0}"
        "label{display:block;font-weight:600;margin-bottom:6px;font-size:14px}"
        "input{width:100%;box-sizing:border-box;padding:11px 12px;border-radius:10px;border:1px solid #304054;"
        "background:#0b0f14;color:#fff;font-size:15px}"
        "button,.btn{display:inline-block;margin-top:10px;padding:11px 20px;border:0;border-radius:999px;"
        "background:#1ed760;color:#07130b;font-weight:700;font-size:15px;text-decoration:none;cursor:pointer}"
        ".btn2{background:#263344;color:#eef2f7}"
        "code{background:#0b0f14;padding:2px 6px;border-radius:6px;color:#1ed760;word-break:break-all}"
        ".msg{padding:10px 12px;border-radius:10px;margin:10px 0;font-size:14px;background:"
        + std::string(isError ? "#3d1b22;color:#ff9aa8" : "#123522;color:#7ff0a8") + "}"
        "</style></head><body><div class=card>"
        "<h1>Chrysalis-NX • Spotify</h1>"
        "<p>Connect Spotify Connect remote control to your Switch (uses Spotify Web API PKCE — no secret needed).</p>"
        "<div class=msg style='background:#332810;color:#ffd26a'><b>Not Free — Spotify Premium Required:</b> "
        "Spotify's Web API blocks Play/Pause/Skip/Track selection on Free accounts (Free accounts can only view Now Playing). "
        "Use <b>YouTube Music</b> in Chrysalis-NX for free on-Switch streaming!</div>";

    if (!bannerMsg.empty()) {
        html += "<div class=msg>" + htmlEscape(bannerMsg) + "</div>";
    }

    // H-14: Forms use POST and per-session secret token path prefix.
    html +=
        "<div class=step><b>Step 1 — Spotify App Client ID (one-time)</b>"
        "<p>Open <a style='color:#1ed760' href='https://developer.spotify.com/dashboard' target=_blank>"
        "developer.spotify.com/dashboard</a> → Create App → Redirect URI: "
        "<code>http://127.0.0.1:8955/callback</code> → tick <b>Web API</b> → Save → paste Client ID below:</p>"
        "<form action='" + base + "/setid' method='POST'>"
        "<input name='id' value='" + htmlEscape(clientId) + "' placeholder='32-character Client ID' autocomplete='off'>"
        "<button type='submit'>Save Client ID</button></form></div>";

    if (!clientId.empty() && !authUrl.empty()) {
        html +=
            "<div class=step><b>Step 2 — Authorize on Spotify</b>"
            "<p>Tap below to sign in to Spotify. After clicking <b>Agree</b>, your browser will redirect to "
            "<code>http://127.0.0.1:8955/callback?code=...&amp;state=...</code> (an unreachable page — that's expected!).</p>"
            "<a class='btn' href='" + htmlEscape(authUrl) + "' target='_blank'>Open Spotify Login</a></div>"
            "<div class=step><b>Step 3 — Paste Full Redirect URL</b>"
            "<p>Copy the <b>full URL</b> from your browser's address bar (including <code>code=</code> and <code>state=</code>) and paste it here:</p>"
            "<form action='" + base + "/finish' method='POST'>"
            "<input name='input' placeholder='http://127.0.0.1:8955/callback?code=...&amp;state=...' autocomplete='off'>"
            "<button type='submit'>Finish Sign In</button></form></div>";
    }

    html += "</div></body></html>";
    return html;
}

// H-14: Strictly extract both code and state from callback URL / query string.
bool extractCodeAndState(const std::string& raw, std::string& outCode,
                         std::string& outState, std::string& outErr) {
    outCode.clear();
    outState.clear();
    outErr.clear();
    std::string s = trimAscii(raw);
    if (s.empty()) return false;

    std::string qs;
    const size_t q = s.find('?');
    if (q != std::string::npos) {
        qs = s.substr(q + 1);
    } else if (s.find("code=") != std::string::npos || s.find("error=") != std::string::npos) {
        qs = s;
    } else {
        return false;
    }
    const size_t hash = qs.find('#');
    if (hash != std::string::npos) qs = qs.substr(0, hash);

    std::string err = queryParam(qs, "error");
    if (!err.empty()) {
        outErr = err;
        return false;
    }
    outCode  = queryParam(qs, "code");
    outState = queryParam(qs, "state");
    return !outCode.empty();
}

size_t curlWriteStr(char* ptr, size_t size, size_t nmemb, void* ud) {
    auto* out = static_cast<std::string*>(ud);
    const size_t n = size * nmemb;
    if (!out || out->size() + n > 4u * 1024u * 1024u) return 0;
    out->append(ptr, n);
    return n;
}

size_t curlHeaderRetryAfter(char* buffer, size_t size, size_t nitems, void* ud) {
    const size_t len = size * nitems;
    auto* outSec = static_cast<int*>(ud);
    if (outSec && len > 12) {
        std::string line(buffer, len);
        std::string low = toLowerAscii(line);
        if (low.rfind("retry-after:", 0) == 0) {
            std::string val = trimAscii(line.substr(12));
            try {
                const int sec = std::stoi(val);
                if (sec > 0) *outSec = std::clamp(sec, 1, 300);
            } catch (...) {}
        }
    }
    return len;
}

} // namespace

int64_t SpotifyService::steadyNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string SpotifyService::querySwitchLanIp() {
    u32 ip = 0;
    if (R_FAILED(nifmGetCurrentIpAddress(&ip)) || ip == 0) return {};
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                  ip & 0xFFu, (ip >> 8) & 0xFFu, (ip >> 16) & 0xFFu, (ip >> 24) & 0xFFu);
    return buf;
}

void SpotifyService::initialize() {
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        if (m_state->initialized) return;
        m_state->initialized = true;
    }
    loadDisk(m_state);
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        m_state->stop.store(false, std::memory_order_release);
        m_state->done.store(false, std::memory_order_release);
    }

    auto st = m_state;
#ifdef __SWITCH__
    if (!m_nxThreadActive) {
        // M-12: 256 KiB stack via libnx threadCreate instead of 128 KiB std::thread for JSON + mbedTLS + stbi.
        auto* arg = new std::shared_ptr<State>(st);
        Result rc = threadCreate(&m_nxThread, [](void* p) {
            std::unique_ptr<std::shared_ptr<State>> holder(static_cast<std::shared_ptr<State>*>(p));
            auto s = *holder;
            holder.reset();
            while (!s->stop.load(std::memory_order_acquire)) {
                try {
                    workerLoop(s);
                    break;
                } catch (...) {
                    svcSleepThread(50'000'000ULL);
                }
            }
            {
                std::lock_guard<std::mutex> lk(s->mutex);
                closeLoginServerLocked(*s);
            }
            s->done.store(true, std::memory_order_release);
        }, arg, nullptr, 256 * 1024, 0x2E, -2);
        if (R_SUCCEEDED(rc)) {
            rc = threadStart(&m_nxThread);
            if (R_SUCCEEDED(rc)) {
                m_nxThreadActive = true;
            } else {
                delete arg;
                threadClose(&m_nxThread);
                m_nxThread = {};
            }
        } else {
            delete arg;
        }
    }
#else
    if (!m_thread.joinable()) {
        m_thread = std::thread([st]() {
            while (!st->stop.load(std::memory_order_acquire)) {
                try {
                    workerLoop(st);
                    break;
                } catch (...) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
            }
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                closeLoginServerLocked(*st);
            }
            st->done.store(true, std::memory_order_release);
        });
    }
#endif
}

void SpotifyService::requestStop() {
    auto st = m_state;
    if (!st) return;
    // C-05: Lock CV mutex around stop mutation before notify_all().
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->stop.store(true, std::memory_order_release);
    }
    st->cv.notify_all();
}

void SpotifyService::shutdown() {
    auto st = m_state;
    requestStop();

    const auto waitBounded = [&]() -> bool {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kShutdownBudgetMs);
        while (st && !st->done.load(std::memory_order_acquire)) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    };

#ifdef __SWITCH__
    if (m_nxThreadActive) {
        if (waitBounded()) {
            threadWaitForExit(&m_nxThread);
            threadClose(&m_nxThread);
        } else {
            // Stuck in libcurl synchronous DNS; worker owns its shared_ptr<State> (C-05).
            chrysalis::display::setLingeringNetworkThreads(true);
        }
        m_nxThread = {};
        m_nxThreadActive = false;
    }
#else
    if (m_thread.joinable()) {
        if (waitBounded()) {
            m_thread.join();
        } else {
            chrysalis::display::setLingeringNetworkThreads(true);
            abandonThread(m_thread);
        }
    }
#endif

    if (st) {
        std::lock_guard<std::mutex> lk(st->mutex);
        closeLoginServerLocked(*st);
        st->initialized = false;
        st->watching = false;
        st->watchingAtomic.store(false, std::memory_order_release);
        st->cmds.clear();
    }
    // Prepare fresh State for any subsequent re-initialize so lingering old worker can't collide.
    m_state = std::make_shared<State>();
}

void SpotifyService::bumpRevisionLocked(State& st) {
    // L-06: Use release ordering paired with acquire loads.
    st.revision.fetch_add(1, std::memory_order_release);
}

SpotifyService::DiskCreds SpotifyService::snapshotCredsLocked(const State& st) {
    return DiskCreds{st.clientId, st.refreshToken, st.accessToken, st.expiresEpochSec};
}

void SpotifyService::loadDisk(const std::shared_ptr<State>& st) {
    // H-15: Try primary spotify.json first, falling back to spotify.json.bak if interrupted mid-save.
    const std::string bakPath = std::string(kConfigPath) + ".bak";
    const char* candidates[2] = {kConfigPath, bakPath.c_str()};

    std::lock_guard<std::mutex> diskLk(st->diskMutex);
    for (const char* path : candidates) {
        std::ifstream in(path);
        if (!in.is_open()) continue;
        try {
            auto j = nlohmann::json::parse(in);
            if (!j.is_object()) continue;
            std::lock_guard<std::mutex> lk(st->mutex);
            st->clientId = trimAscii(j.value("client_id", std::string{}));
            st->refreshToken = j.value("refresh_token", std::string{});
            st->accessToken = j.value("access_token", std::string{});
            st->expiresEpochSec = j.value("expires_at", static_cast<int64_t>(0));
            bumpRevisionLocked(*st);
            return;
        } catch (...) {}
    }
}

void SpotifyService::saveDisk(const std::shared_ptr<State>& st, const DiskCreds& creds) {
    // H-04 & H-15: Disk I/O runs under diskMutex (NEVER holding st->mutex!) with safe .tmp -> .bak -> dst swap.
    std::lock_guard<std::mutex> diskLk(st->diskMutex);
    std::error_code ec;
    fs::create_directories("sdmc:/switch/ChrysalisNX", ec);
    nlohmann::json j{
        {"client_id", creds.clientId},
        {"refresh_token", creds.refreshToken},
        {"access_token", creds.accessToken},
        {"expires_at", creds.expiresEpochSec},
    };
    const std::string payload = j.dump(2) + "\n";
    const std::string tmp = std::string(kConfigPath) + ".tmp";
    const std::string bak = std::string(kConfigPath) + ".bak";

    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return;
    const bool writeOk = (std::fwrite(payload.data(), 1, payload.size(), f) == payload.size());
    const bool flushOk = (std::fflush(f) == 0);
    const bool closeOk = (std::fclose(f) == 0);
    if (!writeOk || !flushOk || !closeOk) {
        fs::remove(tmp, ec);
        return;
    }

    ec.clear();
    const bool hadExisting = fs::is_regular_file(kConfigPath, ec) && !ec;
    if (hadExisting) {
        ec.clear();
        fs::remove(bak, ec);
        ec.clear();
        fs::rename(kConfigPath, bak, ec);
        if (ec) {
            std::error_code rmEc;
            fs::remove(tmp, rmEc);
            return;
        }
    }

    ec.clear();
    fs::rename(tmp, kConfigPath, ec);
    if (ec) {
        std::error_code rmEc;
        fs::remove(tmp, rmEc);
        if (hadExisting) {
            std::error_code rbEc;
            fs::rename(bak, kConfigPath, rbEc);
        }
        return;
    }

    if (!switchu::commitSdCard("chrysalis_spotify")) {
        std::error_code rbEc;
        fs::remove(kConfigPath, rbEc);
        if (hadExisting) {
            rbEc.clear();
            fs::rename(bak, kConfigPath, rbEc);
        }
        switchu::commitSdCard("chrysalis_spotify_rollback");
        return;
    }

    if (hadExisting) {
        ec.clear();
        fs::remove(bak, ec);
    }
}

void SpotifyService::setWatching(bool on) {
    auto st = m_state;
    if (!st) return;
    // H-04: Atomic change guard eliminates 60 Hz mutex lock + notify_all() storm on idle HOME!
    if (st->watchingAtomic.load(std::memory_order_acquire) == on) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        if (st->watching == on) {
            st->watchingAtomic.store(on, std::memory_order_release);
            return;
        }
        if (on && !st->watching) {
            st->nextPollMs = 0;
            if (!st->libraryLoaded && !st->refreshToken.empty()) {
                st->cmds.push_back({CmdKind::RefreshLibrary, 0, {}});
                st->cmds.push_back({CmdKind::RefreshDevices, 0, {}});
                // Prevent immediate duplicate GET /me/player/devices from devicesDue (L-06).
                st->nextDevicesMs = steadyNowMs() + 12000;
            }
        }
        st->watching = on;
        st->watchingAtomic.store(on, std::memory_order_release);
    }
    st->cv.notify_all();
}

void SpotifyService::setSleeping(bool sleeping) {
    auto st = m_state;
    if (!st) return;
    // C-05: Update sleeping under st->mutex before notify_all().
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->sleeping.store(sleeping, std::memory_order_release);
        if (sleeping) {
            if (st->loginState == SpotifyLoginState::Waiting) {
                st->loginState = SpotifyLoginState::Idle;
                st->loginUrl.clear();
                bumpRevisionLocked(*st);
            }
        } else {
            st->nextPollMs = 0;
        }
    }
    st->cv.notify_all();
}

bool SpotifyService::signedIn() const {
    auto st = m_state;
    if (!st) return false;
    std::lock_guard<std::mutex> lk(st->mutex);
    return !st->refreshToken.empty();
}

void SpotifyService::refreshSnapshot(SpotifySnapshot& out, uint64_t& inOutRev) const {
    auto st = m_state;
    if (!st) return;
    const uint64_t cur = st->revision.load(std::memory_order_acquire);
    if (cur == inOutRev) return;
    std::lock_guard<std::mutex> lk(st->mutex);
    out.signedIn       = !st->refreshToken.empty();
    out.clientId       = st->clientId;
    out.loginState     = st->loginState;
    out.loginUrl       = st->loginUrl;
    out.loginStatus    = st->loginStatus;
    out.loginError     = st->loginError;
    out.now            = st->now;
    out.playlists      = st->playlists;
    out.recent         = st->recent;
    out.searchResults  = st->searchResults;
    out.searchQuery    = st->searchQuery;
    out.searchLoading  = st->searchLoading;
    out.libraryLoading = st->libraryLoading;
    out.devices        = st->devices;
    out.statusText     = st->statusText;
    out.errorText      = st->errorText;
    out.revision       = st->revision.load(std::memory_order_acquire);
    inOutRev           = out.revision;
}

SpotifyNowPlaying SpotifyService::nowPlayingSummary() const {
    auto st = m_state;
    if (!st) return {};
    std::lock_guard<std::mutex> lk(st->mutex);
    return st->now;
}

void SpotifyService::setClientId(const std::string& clientId) {
    auto st = m_state;
    if (!st) return;
    const std::string clean = trimAscii(clientId);
    DiskCreds creds;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        if (clean == st->clientId) return;
        st->clientId = clean;
        st->refreshToken.clear();
        st->accessToken.clear();
        st->expiresEpochSec = 0;
        st->now = {};
        st->playlists.clear();
        st->recent.clear();
        st->devices.clear();
        st->libraryLoaded = false;
        creds = snapshotCredsLocked(*st);
        bumpRevisionLocked(*st);
        changed = true;
    }
    if (changed) {
        saveDisk(st, creds);
        st->cv.notify_all();
    }
}

std::string SpotifyService::beginQrLogin(std::string& outErr) {
    initialize();
    auto st = m_state;
    const std::string ip = querySwitchLanIp();
    if (ip.empty()) {
        outErr = "Connect your Switch to Wi-Fi first.";
        return {};
    }
    std::string urlOut;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        if (st->loginServerFd < 0 && !openLoginServerLocked(*st)) {
            outErr = "Could not start local login server (port 8955 busy).";
            return {};
        }
        st->pkceVerifier      = randomAlnum(64);
        st->oauthState        = randomAlnum(20);
        st->loginSessionToken = randomAlnum(24);
        st->authCode.clear();
        st->loginError.clear();
        // H-14: Include per-session random secret token in QR URL path.
        st->loginUrl    = "http://" + ip + ":" + std::to_string(kLoginPort) + "/" + st->loginSessionToken + "/";
        st->loginStatus = "Scan QR on your phone (same Wi-Fi) to authorize Spotify";
        st->loginState  = SpotifyLoginState::Waiting;
        urlOut = st->loginUrl;
        bumpRevisionLocked(*st);
    }
    st->cv.notify_all();
    return urlOut;
}

void SpotifyService::submitCallbackInput(const std::string& rawInput) {
    auto st = m_state;
    if (!st) return;
    std::string code, state, err;
    const bool hasCode = extractCodeAndState(rawInput, code, state, err);
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        if (!hasCode) {
            st->loginError = !err.empty() ? ("Spotify denied: " + err)
                                          : "Could not find authorization code in pasted URL.";
            st->loginState = SpotifyLoginState::Failed;
        } else if (st->oauthState.empty() || state.empty() || !ctEqual(state, st->oauthState)) {
            // H-14: Strict OAuth state verification prevents CSRF account fixation.
            st->loginError = "OAuth state mismatch — paste the full redirect URL (including state=) from Step 2.";
            st->loginState = SpotifyLoginState::Failed;
        } else if (!st->clientId.empty() && !st->pkceVerifier.empty()) {
            st->authCode = std::move(code);
            st->loginError.clear();
            st->loginStatus = "Exchanging Spotify token...";
            st->loginState = SpotifyLoginState::Exchanging;
        } else {
            st->loginError = "Missing Client ID or login session.";
            st->loginState = SpotifyLoginState::Failed;
        }
        bumpRevisionLocked(*st);
    }
    st->cv.notify_all();
}

void SpotifyService::cancelQrLogin() {
    auto st = m_state;
    if (!st) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        if (st->loginState == SpotifyLoginState::Waiting || st->loginState == SpotifyLoginState::Failed) {
            st->loginState = SpotifyLoginState::Idle;
            st->loginUrl.clear();
            st->loginStatus.clear();
            st->loginError.clear();
            st->loginSessionToken.clear();
            st->oauthState.clear();
            bumpRevisionLocked(*st);
        }
    }
    st->cv.notify_all();
}

void SpotifyService::signOut() {
    auto st = m_state;
    if (!st) return;
    DiskCreds creds;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->refreshToken.clear();
        st->accessToken.clear();
        st->expiresEpochSec = 0;
        st->now = {};
        st->playlists.clear();
        st->recent.clear();
        st->searchResults.clear();
        st->devices.clear();
        st->libraryLoaded = false;
        st->coverForUrl.clear();
        st->decodedCover = {};
        st->hasNewCover = false;
        st->errorText.clear();
        st->statusText = "Signed out of Spotify";
        st->loginState = SpotifyLoginState::Idle;
        st->loginSessionToken.clear();
        st->oauthState.clear();
        creds = snapshotCredsLocked(*st);
        bumpRevisionLocked(*st);
    }
    saveDisk(st, creds);
    st->cv.notify_all();
}

void SpotifyService::togglePlayPause() {
    auto st = m_state;
    if (!st) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->now.playing = !st->now.playing;
        st->now.sampledAtMs = steadyNowMs();
        st->cmds.push_back({CmdKind::PlayPause, st->now.playing ? 1 : 0, {}});
        bumpRevisionLocked(*st);
    }
    st->cv.notify_all();
}

void SpotifyService::nextTrack() {
    auto st = m_state;
    if (!st) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->cmds.push_back({CmdKind::Next, 0, {}});
    }
    st->cv.notify_all();
}

void SpotifyService::prevTrack() {
    auto st = m_state;
    if (!st) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->cmds.push_back({CmdKind::Previous, 0, {}});
    }
    st->cv.notify_all();
}

void SpotifyService::toggleShuffle() {
    auto st = m_state;
    if (!st) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->now.shuffle = !st->now.shuffle;
        st->cmds.push_back({CmdKind::Shuffle, st->now.shuffle ? 1 : 0, {}});
        bumpRevisionLocked(*st);
    }
    st->cv.notify_all();
}

void SpotifyService::cycleRepeat() {
    auto st = m_state;
    if (!st) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->now.repeat = (st->now.repeat + 1) % 3;
        st->cmds.push_back({CmdKind::Repeat, st->now.repeat, {}});
        bumpRevisionLocked(*st);
    }
    st->cv.notify_all();
}

void SpotifyService::seekTo(uint32_t ms) {
    auto st = m_state;
    if (!st) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->now.progressMs = ms;
        st->now.sampledAtMs = steadyNowMs();
        for (auto it = st->cmds.begin(); it != st->cmds.end();) {
            if (it->kind == CmdKind::Seek) it = st->cmds.erase(it);
            else ++it;
        }
        st->cmds.push_back({CmdKind::Seek, static_cast<int>(ms), {}});
        bumpRevisionLocked(*st);
    }
    st->cv.notify_all();
}

void SpotifyService::setVolume(int percent) {
    auto st = m_state;
    if (!st) return;
    percent = std::clamp(percent, 0, 100);
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->now.volume = percent;
        for (auto it = st->cmds.begin(); it != st->cmds.end();) {
            if (it->kind == CmdKind::Volume) it = st->cmds.erase(it);
            else ++it;
        }
        st->cmds.push_back({CmdKind::Volume, percent, {}});
        bumpRevisionLocked(*st);
    }
    st->cv.notify_all();
}

void SpotifyService::playContextUri(const std::string& uri) {
    auto st = m_state;
    if (!st || uri.empty()) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->cmds.push_back({CmdKind::PlayContext, 0, uri});
    }
    st->cv.notify_all();
}

void SpotifyService::playTrackUri(const std::string& uri) {
    auto st = m_state;
    if (!st || uri.empty()) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->cmds.push_back({CmdKind::PlayTrack, 0, uri});
    }
    st->cv.notify_all();
}

void SpotifyService::transferToDevice(const std::string& deviceId) {
    auto st = m_state;
    if (!st || deviceId.empty()) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->cmds.push_back({CmdKind::TransferDevice, 0, deviceId});
    }
    st->cv.notify_all();
}

void SpotifyService::requestRefreshAll() {
    auto st = m_state;
    if (!st) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->nextPollMs = 0;
        st->cmds.push_back({CmdKind::PollNow, 0, {}});
        st->cmds.push_back({CmdKind::RefreshDevices, 0, {}});
        st->cmds.push_back({CmdKind::RefreshLibrary, 0, {}});
    }
    st->cv.notify_all();
}

void SpotifyService::requestSearch(const std::string& query) {
    auto st = m_state;
    if (!st) return;
    std::string q = trimAscii(query);
    if (q.empty()) return;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->searchQuery = q;
        st->searchLoading = true;
        st->cmds.push_back({CmdKind::SearchTracks, 0, std::move(q)});
        bumpRevisionLocked(*st);
    }
    st->cv.notify_all();
}

std::string SpotifyService::takeError() {
    auto st = m_state;
    if (!st) return {};
    std::lock_guard<std::mutex> lk(st->mutex);
    std::string out;
    out.swap(st->pendingToastErr);
    return out;
}

bool SpotifyService::takeDecodedCover(img::DecodedImage& outImg) {
    auto st = m_state;
    if (!st) return false;
    std::lock_guard<std::mutex> lk(st->mutex);
    if (!st->hasNewCover || !st->decodedCover.valid()) return false;
    st->hasNewCover = false;
    outImg = std::move(st->decodedCover);
    st->decodedCover = {};
    return true;
}

bool SpotifyService::openLoginServerLocked(State& st) {
    st.loginServerFd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (st.loginServerFd < 0) return false;
    int one = 1;
    ::setsockopt(st.loginServerFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kLoginPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(st.loginServerFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
        ::listen(st.loginServerFd, 4) < 0) {
        ::close(st.loginServerFd);
        st.loginServerFd = -1;
        return false;
    }
    return true;
}

void SpotifyService::closeLoginServerLocked(State& st) {
    if (st.loginServerFd >= 0) {
        ::close(st.loginServerFd);
        st.loginServerFd = -1;
    }
}

void SpotifyService::serveLoginOnce(const std::shared_ptr<State>& st) {
    int srvFd = -1;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        srvFd = st->loginServerFd;
    }
    if (srvFd < 0 || st->stop.load(std::memory_order_acquire)) return;

    pollfd pfd{srvFd, POLLIN, 0};
    if (::poll(&pfd, 1, 0) <= 0) return;
    const int cfd = ::accept(srvFd, nullptr, nullptr);
    if (cfd < 0) return;

    struct FdGuard {
        int fd;
        ~FdGuard() { if (fd >= 0) ::close(fd); }
    } fdGuard{cfd};

    // H-11: Bound ::send() blocking with 500 ms SO_SNDTIMEO.
    timeval sndTv{};
    sndTv.tv_sec = 0;
    sndTv.tv_usec = 500000;
    ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &sndTv, sizeof(sndTv));

    std::string req;
    char buf[1024];
    size_t hdrEnd = std::string::npos;
    // H-11: Check stop flag on every poll slice!
    for (int i = 0; i < 20 && hdrEnd == std::string::npos && req.size() < 8192 &&
                    !st->stop.load(std::memory_order_acquire); ++i) {
        pollfd q{cfd, POLLIN, 0};
        if (::poll(&q, 1, 50) <= 0) continue;
        const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));
        hdrEnd = req.find("\r\n\r\n");
    }
    if (st->stop.load(std::memory_order_acquire) || hdrEnd == std::string::npos) return;

    const size_t firstEol = req.find("\r\n");
    if (firstEol == std::string::npos) return;
    const std::string reqLine = req.substr(0, firstEol);
    const size_t sp1 = reqLine.find(' ');
    const size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : reqLine.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) {
        sendStatus(cfd, 400, "Bad Request", "Bad Request");
        return;
    }

    const std::string method = reqLine.substr(0, sp1);
    const std::string target = reqLine.substr(sp1 + 1, sp2 - sp1 - 1);
    const size_t qPos = target.find('?');
    const std::string fullPath = target.substr(0, qPos);
    const std::string qs = (qPos == std::string::npos) ? std::string{} : target.substr(qPos + 1);

    if (fullPath == "/favicon.ico") {
        sendStatus(cfd, 204, "No Content", "");
        return;
    }

    // H-14: Require per-session secret token in URL path "/<token>..." on ALL endpoints!
    std::string expectedTok;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        expectedTok = st->loginSessionToken;
    }
    std::string_view p = fullPath;
    std::string_view tokSeg, subPath;
    bool tokOk = false;
    if (!p.empty() && p[0] == '/') {
        const size_t nextSlash = p.find('/', 1);
        if (nextSlash == std::string_view::npos) {
            tokSeg = p.substr(1);
            subPath = "";
        } else {
            tokSeg = p.substr(1, nextSlash - 1);
            subPath = p.substr(nextSlash);
        }
        tokOk = (!expectedTok.empty() && ctEqual(tokSeg, expectedTok));
    }
    if (!tokOk) {
        sendStatus(cfd, 403, "Forbidden", "Forbidden");
        return;
    }
    if (subPath.empty()) {
        sendStatus(cfd, 302, "Found", "", "Location: /" + expectedTok + "/\r\n");
        return;
    }

    // Read small POST body (up to 4 KiB) if method == POST.
    std::string postBody;
    if (method == "POST") {
        size_t contentLen = 0;
        const std::string hdrLow = toLowerAscii(req.substr(0, hdrEnd));
        const size_t clPos = hdrLow.find("content-length:");
        if (clPos != std::string::npos) {
            const size_t clEnd = hdrLow.find("\r\n", clPos);
            const std::string clVal = trimAscii(hdrLow.substr(clPos + 15, clEnd == std::string::npos ? std::string::npos : clEnd - (clPos + 15)));
            try { contentLen = static_cast<size_t>(std::stoull(clVal)); } catch (...) { contentLen = 0; }
        }
        if (contentLen > 4096) {
            sendStatus(cfd, 413, "Payload Too Large", "Payload Too Large");
            return;
        }
        const size_t bodyStart = hdrEnd + 4;
        if (req.size() > bodyStart) {
            postBody.assign(req.data() + bodyStart, std::min(contentLen, req.size() - bodyStart));
        }
        for (int i = 0; i < 20 && postBody.size() < contentLen && !st->stop.load(std::memory_order_acquire); ++i) {
            pollfd q{cfd, POLLIN, 0};
            if (::poll(&q, 1, 50) <= 0) continue;
            const size_t want = std::min(sizeof(buf), contentLen - postBody.size());
            const ssize_t n = ::recv(cfd, buf, want, 0);
            if (n <= 0) break;
            postBody.append(buf, static_cast<size_t>(n));
        }
        if (st->stop.load(std::memory_order_acquire)) return;
    }

    std::unique_lock<std::mutex> lk(st->mutex);
    std::string banner;
    bool isErr = false;
    bool needSaveDisk = false;
    DiskCreds credsToSave;

    if (subPath == "/setid") {
        if (method != "POST") {
            lk.unlock();
            sendStatus(cfd, 405, "Method Not Allowed", "Use POST");
            return;
        }
        const std::string id = trimAscii(queryParam(postBody, "id"));
        if (isValidClientId(id)) {
            st->clientId = id;
            st->refreshToken.clear();
            st->accessToken.clear();
            st->expiresEpochSec = 0;
            credsToSave = snapshotCredsLocked(*st);
            needSaveDisk = true;
            bumpRevisionLocked(*st);
            banner = "Client ID saved! Now tap Open Spotify Login in Step 2.";
        } else {
            banner = "Invalid Client ID — Spotify Client IDs are exactly 32 hex characters.";
            isErr = true;
        }
    } else if (subPath == "/finish" || subPath == "/callback") {
        if (subPath == "/finish" && method != "POST") {
            lk.unlock();
            sendStatus(cfd, 405, "Method Not Allowed", "Use POST");
            return;
        }
        const std::string raw = (subPath == "/finish") ? queryParam(postBody, "input") : ("?" + qs);
        std::string code, state, errStr;
        const bool hasCode = extractCodeAndState(raw, code, state, errStr);
        if (!hasCode) {
            banner = !errStr.empty() ? ("Spotify returned error: " + errStr)
                                     : "Could not read code= from that URL. Copy the full address bar after clicking Agree.";
            isErr = true;
        } else if (st->oauthState.empty() || state.empty() || !ctEqual(state, st->oauthState)) {
            // H-14: Strict OAuth state CSRF verification!
            banner = "OAuth state verification failed — paste the full redirect URL (including state=) from Step 2.";
            isErr = true;
        } else if (!st->clientId.empty()) {
            st->authCode = std::move(code);
            st->loginError.clear();
            st->loginStatus = "Exchanging Spotify token...";
            st->loginState = SpotifyLoginState::Exchanging;
            bumpRevisionLocked(*st);
            lk.unlock();
            sendHtml(cfd,
                "<!doctype html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width'>"
                "<title>Chrysalis-NX • Connected</title></head>"
                "<body style='font-family:sans-serif;background:#0e1217;color:#eef2f7;text-align:center;padding:48px 20px'>"
                "<h2 style='color:#1ed760'>Spotify Connected!</h2>"
                "<p>You can close this page and return to your Nintendo Switch.</p></body></html>");
            st->cv.notify_all();
            return;
        } else {
            banner = "Enter and save your Spotify Client ID in Step 1 first.";
            isErr = true;
        }
    }

    const std::string cid = st->clientId;
    const std::string tok = st->loginSessionToken;
    const std::string authUrl = (!cid.empty() && !st->pkceVerifier.empty())
                                    ? buildAuthorizeUrl(cid, st->pkceVerifier, st->oauthState)
                                    : std::string{};
    lk.unlock();

    if (needSaveDisk) {
        saveDisk(st, credsToSave);
    }

    sendHtml(cfd, buildLoginHtml(tok, cid, authUrl, banner, isErr));
}

long SpotifyService::httpRequest(const std::shared_ptr<State>& st, void* curlHandle,
                                 const char* method, const std::string& url,
                                 const std::string& body, const std::vector<std::string>& headers,
                                 std::string& outBody, bool allowRedirects,
                                 int* outRetryAfterSec) {
    outBody.clear();
    if (outRetryAfterSec) *outRetryAfterSec = 0;
    CURL* curl = static_cast<CURL*>(curlHandle);
    if (!curl || url.empty() || st->stop.load(std::memory_order_acquire)) return 0;

    curl_easy_reset(curl);
    curl_slist* list = nullptr;
    for (const auto& h : headers) {
        list = curl_slist_append(list, h.c_str());
    }

    struct Guard {
        CURL* c;
        curl_slist* l;
        ~Guard() {
            if (c) curl_easy_reset(c);
            if (l) curl_slist_free_all(l);
        }
    } guard{curl, list};

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    if (list) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Chrysalis-NX/2.4.0");
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 4L);
    // C-03: Lock strictly to HTTPS and disable redirects on authenticated token/API calls!
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, allowRedirects ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, allowRedirects ? 3L : 0L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 16L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 250L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 10L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteStr);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &outBody);
    if (outRetryAfterSec) {
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curlHeaderRetryAfter);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, outRetryAfterSec);
    }
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &st->stop);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            auto* stop = static_cast<std::atomic<bool>*>(p);
            return (stop && stop->load(std::memory_order_relaxed)) ? 1 : 0;
        });

    if (std::strcmp(method, "GET") != 0) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    }

    // C-03: Strict TLS verification ONLY — NEVER fall back to VERIFYPEER=0 / VERIFYHOST=0!
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    auto resetCb = [&outBody, outRetryAfterSec]() {
        outBody.clear();
        if (outRetryAfterSec) *outRetryAfterSec = 0;
    };
    CURLcode rc = switchu::tls::perform(
        curl, url, switchu::tls::kHomeCerts, resetCb,
        [&st]() { return st->stop.load(std::memory_order_relaxed); });
    long status = 0;
    if (rc == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    }
    return status;
}

void SpotifyService::exchangeAuthCode(const std::shared_ptr<State>& st, void* curlHandle) {
    std::string clientId, code, verifier;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        clientId = st->clientId;
        code     = st->authCode;
        verifier = st->pkceVerifier;
    }
    const std::string form =
        "grant_type=authorization_code&code=" + urlEncode(code) +
        "&redirect_uri=" + urlEncode(kDefaultRedirect) +
        "&client_id=" + urlEncode(clientId) +
        "&code_verifier=" + urlEncode(verifier);

    std::string out;
    const long status = httpRequest(st, curlHandle, "POST", "https://accounts.spotify.com/api/token",
                                    form, {"Content-Type: application/x-www-form-urlencoded"}, out, false);
    DiskCreds credsToSave;
    bool needSave = false;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        try {
            auto j = nlohmann::json::parse(out);
            if (status == 200 && j.contains("access_token") && j.contains("refresh_token")) {
                st->accessToken     = j.value("access_token", std::string{});
                st->refreshToken    = j.value("refresh_token", std::string{});
                const int64_t now = static_cast<int64_t>(chrysalis::clock::nowUtcSec());
                st->expiresEpochSec = now + j.value("expires_in", 3600) - 60;
                st->loginState      = SpotifyLoginState::Done;
                st->loginUrl.clear();
                st->loginError.clear();
                st->loginSessionToken.clear();
                st->oauthState.clear();
                st->loginStatus     = "Signed in to Spotify!";
                st->statusText      = "Connected to Spotify";
                st->errorText.clear();
                st->nextPollMs      = 0;
                st->nextDevicesMs   = steadyNowMs() + 12000;
                st->libraryLoaded   = false;
                st->cmds.push_back({CmdKind::RefreshDevices, 0, {}});
                st->cmds.push_back({CmdKind::RefreshLibrary, 0, {}});
                credsToSave = snapshotCredsLocked(*st);
                needSave = true;
                bumpRevisionLocked(*st);
            } else {
                st->loginError = "Spotify refused sign-in: " +
                                 j.value("error_description", j.value("error", std::string("HTTP " + std::to_string(status))));
                st->loginState = SpotifyLoginState::Failed;
                bumpRevisionLocked(*st);
            }
        } catch (...) {
            st->loginError = status ? ("Spotify token error (HTTP " + std::to_string(status) + ")")
                                    : "Could not reach accounts.spotify.com";
            st->loginState = SpotifyLoginState::Failed;
            bumpRevisionLocked(*st);
        }
    }
    if (needSave) {
        saveDisk(st, credsToSave);
    }
}

bool SpotifyService::refreshAccessToken(const std::shared_ptr<State>& st, void* curlHandle) {
    std::string clientId, refreshTok;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        clientId   = st->clientId;
        refreshTok = st->refreshToken;
    }
    if (clientId.empty() || refreshTok.empty()) return false;

    const std::string form =
        "grant_type=refresh_token&refresh_token=" + urlEncode(refreshTok) +
        "&client_id=" + urlEncode(clientId);

    std::string out;
    const long status = httpRequest(st, curlHandle, "POST", "https://accounts.spotify.com/api/token",
                                    form, {"Content-Type: application/x-www-form-urlencoded"}, out, false);
    DiskCreds credsToSave;
    bool needSave = false;
    bool refreshed = false;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        // Only apply if user did not sign out or change clientId while refresh was in flight.
        if (st->clientId != clientId || st->refreshToken != refreshTok) {
            return false;
        }
        try {
            auto j = nlohmann::json::parse(out);
            if (status == 200 && j.contains("access_token")) {
                st->accessToken = j.value("access_token", std::string{});
                if (j.contains("refresh_token") && j["refresh_token"].is_string() &&
                    !j["refresh_token"].get<std::string>().empty()) {
                    st->refreshToken = j["refresh_token"].get<std::string>();
                }
                const int64_t now = static_cast<int64_t>(chrysalis::clock::nowUtcSec());
                st->expiresEpochSec = now + j.value("expires_in", 3600) - 60;
                credsToSave = snapshotCredsLocked(*st);
                needSave = true;
                refreshed = true;
            } else if (status == 400 && j.value("error", std::string{}) == "invalid_grant") {
                st->refreshToken.clear();
                st->accessToken.clear();
                st->expiresEpochSec = 0;
                st->errorText = "Spotify session expired — please sign in again.";
                credsToSave = snapshotCredsLocked(*st);
                needSave = true;
                bumpRevisionLocked(*st);
            }
        } catch (...) {}
    }
    if (needSave) {
        saveDisk(st, credsToSave);
    }
    return refreshed;
}

long SpotifyService::spotifyApi(const std::shared_ptr<State>& st, void* curlHandle,
                                const char* method, const std::string& path,
                                const std::string& jsonBody, std::string& outBody,
                                int* outRetryAfterSec) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::string access;
        bool needRefresh = false;
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            access = st->accessToken;
            const int64_t now = static_cast<int64_t>(chrysalis::clock::nowUtcSec());
            needRefresh = access.empty() || now >= st->expiresEpochSec;
        }
        if (needRefresh && !refreshAccessToken(st, curlHandle)) return 0;
        {
            std::lock_guard<std::mutex> lk(st->mutex);
            access = st->accessToken;
        }
        std::vector<std::string> hdrs;
        hdrs.push_back("Authorization: Bearer " + access);
        if (!jsonBody.empty()) {
            hdrs.push_back("Content-Type: application/json");
        } else if (std::strcmp(method, "GET") != 0) {
            hdrs.push_back("Content-Type:");
        }
        const long status = httpRequest(st, curlHandle, method, "https://api.spotify.com/v1" + path,
                                        jsonBody, hdrs, outBody, false, outRetryAfterSec);
        if (status != 401) return status;
        std::lock_guard<std::mutex> lk(st->mutex);
        st->expiresEpochSec = 0;
    }
    return 401;
}

void SpotifyService::pollPlayback(const std::shared_ptr<State>& st, void* curlHandle) {
    std::string out;
    int retryAfterSec = 0;
    const long status = spotifyApi(st, curlHandle, "GET", "/me/player?additional_types=episode",
                                   "", out, &retryAfterSec);
    SpotifyNowPlaying np;
    np.sampledAtMs = steadyNowMs();

    if (status == 200 && !out.empty()) {
        try {
            auto j = nlohmann::json::parse(out);
            np.active     = true;
            np.playing    = j.value("is_playing", false);
            np.shuffle    = j.value("shuffle_state", false);
            const std::string rep = j.value("repeat_state", std::string("off"));
            np.repeat     = (rep == "track") ? 2 : (rep == "context" ? 1 : 0);
            np.progressMs = static_cast<uint32_t>(std::max(0, j.value("progress_ms", 0)));
            if (j.contains("device") && j["device"].is_object()) {
                np.deviceName = j["device"].value("name", std::string{});
                np.deviceId   = j["device"].value("id", std::string{});
                if (j["device"].contains("volume_percent") && j["device"]["volume_percent"].is_number()) {
                    np.volume = std::clamp(j["device"]["volume_percent"].get<int>(), 0, 100);
                }
            }
            if (j.contains("item") && j["item"].is_object()) {
                const auto& item = j["item"];
                np.track      = item.value("name", std::string{});
                np.durationMs = static_cast<uint32_t>(std::max(0, item.value("duration_ms", 0)));
                if (item.contains("artists") && item["artists"].is_array()) {
                    for (const auto& a : item["artists"]) {
                        const std::string nm = a.value("name", std::string{});
                        if (!nm.empty()) {
                            if (!np.artist.empty()) np.artist += ", ";
                            np.artist += nm;
                        }
                    }
                }
                const nlohmann::json* imgs = nullptr;
                if (item.contains("album") && item["album"].is_object()) {
                    np.album = item["album"].value("name", std::string{});
                    if (item["album"].contains("images")) imgs = &item["album"]["images"];
                } else if (item.contains("show") && item["show"].is_object()) {
                    if (np.artist.empty()) np.artist = item["show"].value("name", std::string{});
                    if (item["show"].contains("images")) imgs = &item["show"]["images"];
                }
                if (imgs && imgs->is_array()) {
                    for (const auto& im : *imgs) {
                        const std::string u = im.value("url", std::string{});
                        if (!u.empty() && (np.coverUrl.empty() || im.value("width", 0) >= 250)) {
                            np.coverUrl = u;
                        }
                    }
                }
            }
        } catch (...) {
            np.active = false;
        }
    }

    std::string coverToFetch;
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        // L-06: Preserve st->now on transient non-200/204 errors (429/5xx/0/401) and honor Retry-After!
        if (status != 200 && status != 204) {
            if (status == 429) {
                const int waitSec = (retryAfterSec > 0) ? retryAfterSec : 15;
                st->nextPollMs = steadyNowMs() + static_cast<int64_t>(waitSec) * 1000LL;
            }
            return;
        }
        st->now = np;
        if (status == 204) {
            st->statusText = "No active Spotify device — open Spotify on phone or PC";
        } else if (np.active) {
            st->statusText = np.deviceName.empty() ? "Spotify Connect active"
                                                   : ("Playing on " + np.deviceName);
            st->errorText.clear();
        }
        if (!np.coverUrl.empty() && np.coverUrl != st->coverForUrl) {
            st->coverForUrl = np.coverUrl;
            coverToFetch = np.coverUrl;
        }
        bumpRevisionLocked(*st);
    }

    if (!coverToFetch.empty() && !st->stop.load(std::memory_order_acquire)) {
        std::string imgBytes;
        // Cover art is unauthenticated CDN HTTPS; redirects allowed strictly over HTTPS.
        if (httpRequest(st, curlHandle, "GET", coverToFetch, "", {}, imgBytes, true) == 200 &&
            imgBytes.size() >= 32) {
            img::DecodedImage dec = img::decodeMemory(
                reinterpret_cast<const uint8_t*>(imgBytes.data()), imgBytes.size(), 300);
            if (dec.valid()) {
                std::lock_guard<std::mutex> lk(st->mutex);
                st->decodedCover = std::move(dec);
                st->hasNewCover = true;
                bumpRevisionLocked(*st);
            }
        }
    }
}

void SpotifyService::fetchDevices(const std::shared_ptr<State>& st, void* curlHandle) {
    // L-06: Advance nextDevicesMs inside fetchDevices() so RefreshDevices + devicesDue never double-fetch!
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->nextDevicesMs = steadyNowMs() + 12000;
    }
    std::string out;
    if (spotifyApi(st, curlHandle, "GET", "/me/player/devices", "", out) != 200) return;
    std::vector<SpotifyDevice> list;
    try {
        auto j = nlohmann::json::parse(out);
        if (j.contains("devices") && j["devices"].is_array()) {
            for (const auto& d : j["devices"]) {
                if (!d.is_object()) continue;
                SpotifyDevice dev;
                dev.id     = d.value("id", std::string{});
                dev.name   = d.value("name", std::string("Device"));
                dev.type   = d.value("type", std::string{});
                dev.active = d.value("is_active", false);
                if (d.contains("volume_percent") && d["volume_percent"].is_number()) {
                    dev.volume = std::clamp(d["volume_percent"].get<int>(), 0, 100);
                }
                if (!dev.id.empty()) list.push_back(std::move(dev));
            }
        }
    } catch (...) {}

    std::lock_guard<std::mutex> lk(st->mutex);
    st->devices = std::move(list);
    st->nextDevicesMs = steadyNowMs() + 12000;
    bumpRevisionLocked(*st);
}

void SpotifyService::fetchLibrary(const std::shared_ptr<State>& st, void* curlHandle) {
    {
        std::lock_guard<std::mutex> lk(st->mutex);
        st->libraryLoading = true;
        bumpRevisionLocked(*st);
    }

    // 1. User Playlists
    std::vector<SpotifyPlaylist> pls;
    {
        std::string out;
        if (spotifyApi(st, curlHandle, "GET", "/me/playlists?limit=25", "", out) == 200) {
            try {
                auto j = nlohmann::json::parse(out);
                if (j.contains("items") && j["items"].is_array()) {
                    for (const auto& it : j["items"]) {
                        if (!it.is_object()) continue;
                        SpotifyPlaylist pl;
                        pl.id   = it.value("id", std::string{});
                        pl.uri  = it.value("uri", std::string{});
                        pl.name = it.value("name", std::string{});
                        if (it.contains("owner") && it["owner"].is_object()) {
                            pl.owner = it["owner"].value("display_name", std::string{});
                        }
                        if (it.contains("tracks") && it["tracks"].is_object()) {
                            pl.trackCount = it["tracks"].value("total", 0);
                        }
                        if (it.contains("images") && it["images"].is_array() && !it["images"].empty()) {
                            pl.imageUrl = it["images"][0].value("url", std::string{});
                        }
                        if (!pl.uri.empty() && !pl.name.empty()) pls.push_back(std::move(pl));
                    }
                }
            } catch (...) {}
        }
    }

    // 2. Recently Played
    std::vector<SpotifyTrackItem> rec;
    if (!st->stop.load(std::memory_order_acquire)) {
        std::string out;
        if (spotifyApi(st, curlHandle, "GET", "/me/player/recently-played?limit=25", "", out) == 200) {
            try {
                auto j = nlohmann::json::parse(out);
                if (j.contains("items") && j["items"].is_array()) {
                    for (const auto& row : j["items"]) {
                        if (!row.is_object() || !row.contains("track") || !row["track"].is_object()) continue;
                        const auto& tr = row["track"];
                        SpotifyTrackItem item;
                        item.id         = tr.value("id", std::string{});
                        item.uri        = tr.value("uri", std::string{});
                        item.title      = tr.value("name", std::string{});
                        item.durationMs = static_cast<uint32_t>(std::max(0, tr.value("duration_ms", 0)));
                        if (tr.contains("artists") && tr["artists"].is_array()) {
                            for (const auto& a : tr["artists"]) {
                                const std::string nm = a.value("name", std::string{});
                                if (!nm.empty()) {
                                    if (!item.artist.empty()) item.artist += ", ";
                                    item.artist += nm;
                                }
                            }
                        }
                        if (tr.contains("album") && tr["album"].is_object()) {
                            item.album = tr["album"].value("name", std::string{});
                            if (tr["album"].contains("images") && tr["album"]["images"].is_array() &&
                                !tr["album"]["images"].empty()) {
                                item.imageUrl = tr["album"]["images"].back().value("url", std::string{});
                            }
                        }
                        if (!item.uri.empty() && !item.title.empty()) rec.push_back(std::move(item));
                    }
                }
            } catch (...) {}
        }
    }

    std::lock_guard<std::mutex> lk(st->mutex);
    st->playlists = std::move(pls);
    st->recent    = std::move(rec);
    st->libraryLoaded  = true;
    st->libraryLoading = false;
    bumpRevisionLocked(*st);
}

void SpotifyService::searchTracks(const std::shared_ptr<State>& st, void* curlHandle,
                                  const std::string& query) {
    std::vector<SpotifyTrackItem> found;
    std::string out;
    const long status = spotifyApi(st, curlHandle, "GET",
                                   "/search?type=track&limit=20&q=" + urlEncode(query), "", out);
    if (status == 200) {
        try {
            auto j = nlohmann::json::parse(out);
            if (j.contains("tracks") && j["tracks"].is_object() &&
                j["tracks"].contains("items") && j["tracks"]["items"].is_array()) {
                for (const auto& tr : j["tracks"]["items"]) {
                    if (!tr.is_object()) continue;
                    SpotifyTrackItem item;
                    item.id         = tr.value("id", std::string{});
                    item.uri        = tr.value("uri", std::string{});
                    item.title      = tr.value("name", std::string{});
                    item.durationMs = static_cast<uint32_t>(std::max(0, tr.value("duration_ms", 0)));
                    if (tr.contains("artists") && tr["artists"].is_array()) {
                        for (const auto& a : tr["artists"]) {
                            const std::string nm = a.value("name", std::string{});
                            if (!nm.empty()) {
                                if (!item.artist.empty()) item.artist += ", ";
                                item.artist += nm;
                            }
                        }
                    }
                    if (tr.contains("album") && tr["album"].is_object()) {
                        item.album = tr["album"].value("name", std::string{});
                        if (tr["album"].contains("images") && tr["album"]["images"].is_array() &&
                            !tr["album"]["images"].empty()) {
                            item.imageUrl = tr["album"]["images"].back().value("url", std::string{});
                        }
                    }
                    if (!item.uri.empty() && !item.title.empty()) found.push_back(std::move(item));
                }
            }
        } catch (...) {}
    }

    std::lock_guard<std::mutex> lk(st->mutex);
    st->searchResults = std::move(found);
    st->searchLoading = false;
    bumpRevisionLocked(*st);
}

void SpotifyService::executeCommand(const std::shared_ptr<State>& st, void* curlHandle,
                                    const Command& cmd) {
    if (cmd.kind == CmdKind::PollNow) {
        pollPlayback(st, curlHandle);
        return;
    }
    if (cmd.kind == CmdKind::RefreshDevices) {
        fetchDevices(st, curlHandle);
        return;
    }
    if (cmd.kind == CmdKind::RefreshLibrary) {
        fetchLibrary(st, curlHandle);
        return;
    }
    if (cmd.kind == CmdKind::SearchTracks) {
        searchTracks(st, curlHandle, cmd.strArg);
        return;
    }

    std::string out;
    long status = 0;
    switch (cmd.kind) {
        case CmdKind::PlayPause:
            status = spotifyApi(st, curlHandle, "PUT", cmd.intArg ? "/me/player/play" : "/me/player/pause", "", out);
            break;
        case CmdKind::Next:
            status = spotifyApi(st, curlHandle, "POST", "/me/player/next", "", out);
            break;
        case CmdKind::Previous:
            status = spotifyApi(st, curlHandle, "POST", "/me/player/previous", "", out);
            break;
        case CmdKind::Shuffle:
            status = spotifyApi(st, curlHandle, "PUT",
                                std::string("/me/player/shuffle?state=") + (cmd.intArg ? "true" : "false"), "", out);
            break;
        case CmdKind::Repeat: {
            const char* mode = (cmd.intArg == 2) ? "track" : (cmd.intArg == 1 ? "context" : "off");
            status = spotifyApi(st, curlHandle, "PUT", std::string("/me/player/repeat?state=") + mode, "", out);
            break;
        }
        case CmdKind::Seek:
            status = spotifyApi(st, curlHandle, "PUT", "/me/player/seek?position_ms=" + std::to_string(cmd.intArg), "", out);
            break;
        case CmdKind::Volume:
            status = spotifyApi(st, curlHandle, "PUT", "/me/player/volume?volume_percent=" + std::to_string(cmd.intArg), "", out);
            break;
        case CmdKind::PlayContext: {
            nlohmann::json body{{"context_uri", cmd.strArg}};
            status = spotifyApi(st, curlHandle, "PUT", "/me/player/play", body.dump(), out);
            break;
        }
        case CmdKind::PlayTrack: {
            nlohmann::json body{{"uris", nlohmann::json::array({cmd.strArg})}};
            status = spotifyApi(st, curlHandle, "PUT", "/me/player/play", body.dump(), out);
            break;
        }
        case CmdKind::TransferDevice: {
            nlohmann::json body{{"device_ids", nlohmann::json::array({cmd.strArg})}, {"play", true}};
            status = spotifyApi(st, curlHandle, "PUT", "/me/player", body.dump(), out);
            if (status >= 200 && status < 300) fetchDevices(st, curlHandle);
            break;
        }
        default:
            break;
    }

    std::lock_guard<std::mutex> lk(st->mutex);
    if (status == 403) {
        st->errorText = "Spotify Premium is required for remote playback controls.";
        st->pendingToastErr = st->errorText;
    } else if (status == 404) {
        st->errorText = "No active Spotify device — open Spotify on your phone or PC first.";
        st->pendingToastErr = st->errorText;
    } else if (status == 0) {
        // L-06: Preserve refreshAccessToken()'s "Spotify session expired..." error on invalid_grant!
        if (!st->refreshToken.empty()) {
            st->errorText = "Could not reach Spotify (check Wi-Fi).";
            st->pendingToastErr = st->errorText;
        }
    } else if (status >= 200 && status < 300) {
        st->errorText.clear();
    }
    st->nextPollMs = steadyNowMs() + 450;
    bumpRevisionLocked(*st);
}

void SpotifyService::workerLoop(std::shared_ptr<State> st) {
    moveToWorkerCores();
    CURL* curl = nullptr;
    struct CurlCleanup {
        CURL*& c;
        ~CurlCleanup() {
            if (c) {
                curl_easy_cleanup(c);
                c = nullptr;
            }
        }
    } guard{curl};

    while (!st->stop.load(std::memory_order_acquire)) {
        SpotifyLoginState lstate = SpotifyLoginState::Idle;
        bool watching = false;
        bool isSignedIn = false;
        bool pollDue = false;
        bool devicesDue = false;
        bool hasCmd = false;
        Command cmd;

        {
            std::unique_lock<std::mutex> lk(st->mutex);

            // Close login server socket whenever login is no longer active.
            if (st->loginServerFd >= 0 &&
                st->loginState != SpotifyLoginState::Waiting &&
                st->loginState != SpotifyLoginState::Exchanging) {
                closeLoginServerLocked(*st);
            }

            // H-04: Park in unbounded m_cv.wait() when sleeping or idle (zero 1.5s polling)!
            auto hasImmediateWork = [&st]() -> bool {
                if (st->stop.load(std::memory_order_acquire)) return true;
                if (st->sleeping.load(std::memory_order_acquire)) return false;
                if (!st->cmds.empty()) return true;
                if (st->loginState == SpotifyLoginState::Exchanging) return true;
                if (st->loginState == SpotifyLoginState::Waiting) return true;
                if (st->watching && !st->refreshToken.empty()) {
                    const int64_t now = steadyNowMs();
                    return now >= st->nextPollMs || now >= st->nextDevicesMs;
                }
                return false;
            };

            if (!hasImmediateWork()) {
                const bool sleeping = st->sleeping.load(std::memory_order_acquire);
                const bool activePolling = (!sleeping && st->watching && !st->refreshToken.empty());
                if (sleeping || !activePolling) {
                    st->cv.wait(lk, [&]() {
                        if (st->stop.load(std::memory_order_acquire)) return true;
                        if (st->sleeping.load(std::memory_order_acquire)) return false;
                        return !st->cmds.empty() ||
                               st->loginState == SpotifyLoginState::Waiting ||
                               st->loginState == SpotifyLoginState::Exchanging ||
                               (st->watching && !st->refreshToken.empty());
                    });
                } else {
                    const int64_t now = steadyNowMs();
                    const int64_t nextDue = std::min(st->nextPollMs, st->nextDevicesMs);
                    const int64_t sleepMs = std::clamp<int64_t>(nextDue - now, 20, 3000);
                    st->cv.wait_for(lk, std::chrono::milliseconds(sleepMs), [&]() {
                        return st->stop.load(std::memory_order_acquire) ||
                               st->sleeping.load(std::memory_order_acquire) ||
                               !st->cmds.empty() ||
                               st->loginState == SpotifyLoginState::Waiting ||
                               st->loginState == SpotifyLoginState::Exchanging ||
                               !st->watching ||
                               st->nextPollMs == 0;
                    });
                }
            }

            if (st->stop.load(std::memory_order_acquire)) break;

            if (st->loginServerFd >= 0 &&
                st->loginState != SpotifyLoginState::Waiting &&
                st->loginState != SpotifyLoginState::Exchanging) {
                closeLoginServerLocked(*st);
            }

            if (st->sleeping.load(std::memory_order_acquire)) {
                continue;
            }

            lstate     = st->loginState;
            watching   = st->watching;
            isSignedIn = !st->refreshToken.empty();
            const int64_t nowMs = steadyNowMs();
            pollDue    = watching && isSignedIn && (nowMs >= st->nextPollMs);
            devicesDue = watching && isSignedIn && (nowMs >= st->nextDevicesMs);
            if (!st->cmds.empty()) {
                cmd = std::move(st->cmds.front());
                st->cmds.pop_front();
                hasCmd = true;
            }
        }

        if (lstate == SpotifyLoginState::Waiting) {
            serveLoginOnce(st);
            // Sleep briefly (~60 ms) between LAN login polls while Waiting, waking immediately on stop/state change.
            std::unique_lock<std::mutex> lk(st->mutex);
            st->cv.wait_for(lk, std::chrono::milliseconds(60), [&]() {
                return st->stop.load(std::memory_order_acquire) ||
                       st->sleeping.load(std::memory_order_acquire) ||
                       st->loginState != SpotifyLoginState::Waiting ||
                       !st->cmds.empty();
            });
            continue;
        }
        if (lstate == SpotifyLoginState::Exchanging) {
            if (!curl) curl = curl_easy_init();
            exchangeAuthCode(st, curl);
            continue;
        }
        if (hasCmd && isSignedIn) {
            if (!curl) curl = curl_easy_init();
            executeCommand(st, curl, cmd);
            continue;
        }
        if (pollDue) {
            if (!curl) curl = curl_easy_init();
            {
                std::lock_guard<std::mutex> lk(st->mutex);
                st->nextPollMs = steadyNowMs() + 3000;
            }
            pollPlayback(st, curl);
        }
        if (devicesDue) {
            if (!curl) curl = curl_easy_init();
            fetchDevices(st, curl);
        }
    }
}

} // namespace chrysalis

#include "core/Config.hpp"
#include "core/WorkerAffinity.hpp"
#include <switchu/sd_commit.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

namespace fs = std::filesystem;

namespace chrysalis {

namespace {
void ensureDirsOnce() {
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    std::error_code ec;
    fs::create_directories(Config::kBaseDir, ec);
    fs::create_directories(Config::kThemesDir, ec);
    fs::create_directories(Config::kMusicDir, ec);
    fs::create_directories(std::string(Config::kMusicDir) + "/consoles", ec);
    fs::create_directories(Config::kSoundsDir, ec);
    fs::create_directories(std::string(Config::kSoundsDir) + "/consoles/hover", ec);
    fs::create_directories(std::string(Config::kSoundsDir) + "/consoles/enter", ec);
    fs::create_directories(Config::kSgdbCacheDir, ec);
    fs::create_directories(Config::kRaCacheDir, ec);
}

// Configuration load/save helpers for Chrysalis-NX

void computeBufferSig(const std::string& data, bool trailingNewline, uint64_t& outSize, uint64_t& outHash) {
    outSize = static_cast<uint64_t>(data.size()) + (trailingNewline ? 1ULL : 0ULL);
    outHash = 14695981039346656037ULL;
    for (unsigned char c : data) {
        outHash ^= c;
        outHash *= 1099511628211ULL;
    }
    if (trailingNewline) {
        outHash ^= static_cast<uint8_t>('\n');
        outHash *= 1099511628211ULL;
    }
}

bool computeFileSig(const char* path, uint64_t& outSize, uint64_t& outHash) {
    outSize = 0;
    outHash = 14695981039346656037ULL;
    FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    uint8_t buf[4096];
    while (true) {
        size_t n = std::fread(buf, 1, sizeof(buf), f);
        if (n > 0) {
            outSize += n;
            for (size_t i = 0; i < n; ++i) {
                outHash ^= buf[i];
                outHash *= 1099511628211ULL;
            }
        }
        if (n < sizeof(buf)) break;
    }
    std::fclose(f);
    return true;
}

// Single coalescing background config writer (keeps fsdevCommitDevice("sdmc") off the UI thread!)
struct AsyncConfigWriter {
    std::mutex mu;
    std::condition_variable cv;
    std::condition_variable doneCv;
    std::thread worker;
    std::string pendingJson;
    bool hasPending = false;
    bool writing = false;
    bool stop = false;
    bool permanentlyStopped = false;
    uint64_t lastSize = 0;
    uint64_t lastHash = 0;
    bool hasWrittenSig = false;

    ~AsyncConfigWriter() {
        shutdown();
    }

    static bool writeAtomicDisk(const std::string& serialized, uint64_t& outSz, uint64_t& outHash) {
        const std::string tmpPath = std::string(Config::kConfigPath) + ".tmp";
        const std::string bakPath = std::string(Config::kConfigPath) + ".bak";
        std::error_code ec;
        {
            std::ofstream out(tmpPath, std::ios::trunc);
            if (!out.is_open()) return false;
            out << serialized << '\n';
            out.flush();
            out.close();
            if (out.fail()) {
                fs::remove(tmpPath, ec);
                return false;
            }
        }
        bool movedToBak = false;
        const bool hadExisting = fs::exists(Config::kConfigPath, ec) && !ec;
        if (hadExisting) {
            ec.clear();
            fs::remove(bakPath, ec);
            ec.clear();
            fs::rename(Config::kConfigPath, bakPath, ec);
            if (ec) {
                ec.clear();
                fs::remove(tmpPath, ec);
                return false;
            }
            movedToBak = true;
        }
        ec.clear();
        fs::rename(tmpPath, Config::kConfigPath, ec);
        if (ec) {
            // Roll back .bak -> live and remove .tmp so config is never lost!
            if (movedToBak) {
                ec.clear();
                fs::rename(bakPath, Config::kConfigPath, ec);
            }
            ec.clear();
            fs::remove(tmpPath, ec);
            return false;
        }
        const bool committed = switchu::commitSdCard("chrysalis_config");
        if (committed && movedToBak) {
            ec.clear();
            fs::remove(bakPath, ec);
        }
        computeBufferSig(serialized, true, outSz, outHash);
        return true;
    }

    void ensureStartedLocked() {
        if (worker.joinable() || permanentlyStopped) return;
        stop = false;
        worker = std::thread([this]() {
            moveToWorkerCores();
            while (true) {
                try {
                std::string payload;
                {
                    std::unique_lock<std::mutex> lk(mu);
                    cv.wait(lk, [this]() { return stop || hasPending; });
                    if (!hasPending) {
                        if (stop) break;
                        continue;
                    }
                    payload = std::move(pendingJson);
                    pendingJson.clear();
                    hasPending = false;
                    writing = true;
                }
                uint64_t sz = 0, h = 0;
                const bool ok = writeAtomicDisk(payload, sz, h);
                {
                    std::lock_guard<std::mutex> lk(mu);
                    if (ok) {
                        lastSize = sz;
                        lastHash = h;
                        hasWrittenSig = true;
                    }
                    writing = false;
                }
                doneCv.notify_all();
                } catch (...) {
                    std::lock_guard<std::mutex> lk(mu);
                    writing = false;
                    doneCv.notify_all();
                }
            }
        });
    }

    void enqueue(std::string serialized) {
        std::unique_lock<std::mutex> lk(mu);
        if (permanentlyStopped) {
            // Never respawn a worker thread after permanent shutdown; persist synchronously.
            uint64_t sz = 0, h = 0;
            lk.unlock();
            const bool ok = writeAtomicDisk(serialized, sz, h);
            if (ok) {
                std::lock_guard<std::mutex> lk2(mu);
                lastSize = sz;
                lastHash = h;
                hasWrittenSig = true;
            }
            return;
        }
        ensureStartedLocked();
        pendingJson = std::move(serialized);
        hasPending = true;
        lk.unlock();
        cv.notify_one();
    }

    void flush(uint64_t& outSz, uint64_t& outHash, bool& outHasSig) {
        std::unique_lock<std::mutex> lk(mu);
        doneCv.wait(lk, [this]() { return !worker.joinable() || (!hasPending && !writing); });
        outSz = lastSize;
        outHash = lastHash;
        outHasSig = hasWrittenSig;
    }

    void shutdown() {
        std::thread toJoin;
        {
            std::unique_lock<std::mutex> lk(mu);
            doneCv.wait(lk, [this]() { return !worker.joinable() || (!hasPending && !writing); });
            stop = true;
            permanentlyStopped = true;
            if (worker.joinable()) {
                toJoin = std::move(worker);
            }
        }
        cv.notify_all();
        if (toJoin.joinable()) toJoin.join();
    }
};

AsyncConfigWriter& cfgWriter() {
    static AsyncConfigWriter w;
    return w;
}
} // namespace

void Config::rebuildLookupSets() {
    favoriteSet.clear();
    favoriteSet.reserve(favoriteTitleIds.size());
    for (uint64_t tid : favoriteTitleIds) favoriteSet.insert(tid);

    hiddenSet.clear();
    hiddenSet.reserve(hiddenKeys.size());
    for (const auto& k : hiddenKeys) hiddenSet.insert(k);

    lockedSet.clear();
    lockedSet.reserve(lockedKeys.size());
    for (const auto& k : lockedKeys) lockedSet.insert(k);

    seenGiftSet.clear();
    seenGiftSet.reserve(seenGiftKeys.size());
    for (const auto& k : seenGiftKeys) seenGiftSet.insert(k);
}

std::string Config::getConsoleOverride(const std::string& key) const {
    auto it = consoleOverrides.find(key);
    return (it != consoleOverrides.end()) ? it->second : std::string{};
}

void Config::setConsoleOverride(const std::string& key, const std::string& slug) {
    if (key.empty()) return;
    std::string norm = slug;
    for (char& ch : norm) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    if (norm.empty()) {
        consoleOverrides.erase(key);
    } else {
        consoleOverrides[key] = std::move(norm);
    }
    save();
}

std::string Config::hashDiscordPin(const std::string& pin) {
    // Salted 64-bit FNV-1a + splitmix64 avalanche (never writes plaintext PIN to disk)
    uint64_t h = 0xCBF29CE484222325ULL;
    static constexpr const char kSalt[] = "ChrysalisNX::DiscordPin::v1#";
    for (const char* p = kSalt; *p; ++p) {
        h ^= static_cast<uint8_t>(*p);
        h *= 0x100000001B3ULL;
    }
    for (unsigned char c : pin) {
        h ^= c;
        h *= 0x100000001B3ULL;
    }
    h += 0x9E3779B97F4A7C15ULL;
    h = (h ^ (h >> 30)) * 0xBF58476D1CE4E5B9ULL;
    h = (h ^ (h >> 27)) * 0x94D049BB133111EBULL;
    h ^= (h >> 31);
    char buf[24]{};
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::string Config::hashVaultPin(const std::string& pin) {
    // Dedicated salt for the Locked Games Vault PIN (independent from Discord PIN)
    uint64_t h = 0xCBF29CE484222325ULL;
    static constexpr const char kSalt[] = "ChrysalisNX::VaultPin::v1#";
    for (const char* p = kSalt; *p; ++p) {
        h ^= static_cast<uint8_t>(*p);
        h *= 0x100000001B3ULL;
    }
    for (unsigned char c : pin) {
        h ^= c;
        h *= 0x100000001B3ULL;
    }
    h += 0x9E3779B97F4A7C15ULL;
    h = (h ^ (h >> 30)) * 0xBF58476D1CE4E5B9ULL;
    h = (h ^ (h >> 27)) * 0x94D049BB133111EBULL;
    h ^= (h >> 31);
    char buf[24]{};
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

bool Config::peekDocked1080p() {
    auto tryRead = [](const std::string& path, bool& outVal) -> bool {
        std::ifstream ifs(path);
        if (!ifs.is_open()) return false;
        try {
            nlohmann::json j = nlohmann::json::parse(ifs, nullptr, false);
            if (j.is_discarded() || !j.is_object()) return false;
            auto it = j.find("docked_1080p");
            if (it != j.end() && it->is_boolean()) {
                outVal = it->get<bool>();
            }
            return true;
        } catch (...) {
            return false;
        }
    };
    bool val = true;
    if (!tryRead(kConfigPath, val)) {
        tryRead(std::string(kConfigPath) + ".bak", val);
    }
    return val;
}

void Config::load() {
    ensureDirsOnce();

    // Flush any in-flight async save first so load() never races writeAtomicDisk().
    {
        uint64_t wSz = 0, wHash = 0;
        bool wHas = false;
        cfgWriter().flush(wSz, wHash, wHas);
    }

    auto readInt = [](const nlohmann::json& obj, const char* key, int defVal) -> int {
        auto it = obj.find(key);
        if (it != obj.end() && it->is_number_integer()) return it->get<int>();
        return defVal;
    };
    auto readBool = [](const nlohmann::json& obj, const char* key, bool defVal) -> bool {
        auto it = obj.find(key);
        if (it != obj.end() && it->is_boolean()) return it->get<bool>();
        return defVal;
    };
    auto readFloat = [](const nlohmann::json& obj, const char* key, float defVal) -> float {
        auto it = obj.find(key);
        if (it != obj.end() && it->is_number()) {
            const float v = it->get<float>();
            if (std::isfinite(v)) return v;
        }
        return defVal;
    };
    auto readString = [](const nlohmann::json& obj, const char* key, const std::string& defVal = {}) -> std::string {
        auto it = obj.find(key);
        if (it != obj.end() && it->is_string()) return it->get<std::string>();
        return defVal;
    };

    // Parse into an isolated Config tmp so type/parse errors can NEVER leave *this half-mutated!
    auto tryParseFile = [&](const std::string& path, Config& out) -> bool {
        std::ifstream in(path);
        if (!in.is_open()) return false;
        try {
            nlohmann::json j;
            in >> j;
            if (!j.is_object()) return false;

            out = Config{};

            out.visualMode       = static_cast<VisualMode>(std::clamp(readInt(j, "visual_mode", static_cast<int>(out.visualMode)), 0, 2));
            out.layoutMode       = static_cast<HomeLayoutMode>(std::clamp(readInt(j, "layout_mode", static_cast<int>(out.layoutMode)), 0, 3));
            out.sortMode         = static_cast<SortMode>(std::clamp(readInt(j, "sort_mode", static_cast<int>(out.sortMode)), 0, 4));
            out.preferredBrowser = static_cast<BrowserChoice>(std::clamp(readInt(j, "preferred_browser", static_cast<int>(out.preferredBrowser)), 0, 5));
            out.shelfRows        = std::clamp(readInt(j, "shelf_rows", out.shelfRows), 1, 2);

            out.use24HourClock       = readBool(j, "clock_24h", out.use24HourClock);
            out.showHomebrewFolder   = readBool(j, "show_homebrew_folder", out.showHomebrewFolder);
            out.showPortsRetroOnHome = readBool(j, "show_ports_retro_on_home", out.showPortsRetroOnHome);
            const int cfgVer         = readInt(j, "config_version", 1);
            out.autoFetchSgdb        = (cfgVer >= 2) ? readBool(j, "auto_fetch_sgdb", false) : false;
            out.autoCheckUpdates     = readBool(j, "auto_check_updates", out.autoCheckUpdates);
            out.autoDayNightTheme    = readBool(j, "auto_day_night_theme", out.autoDayNightTheme);
            out.lockScreenEnabled    = readBool(j, "lock_screen_enabled", out.lockScreenEnabled);
            out.showSocTempPill      = readBool(j, "show_soc_temp_pill", out.showSocTempPill);
            out.heroHighQuality      = readBool(j, "hero_high_quality", out.heroHighQuality);
            out.giftWrapNewInstalls  = readBool(j, "gift_wrap_new_installs", out.giftWrapNewInstalls);
            out.enableSfx            = readBool(j, "enable_sfx", out.enableSfx);
            out.consoleFolderSounds  = readBool(j, "console_folder_sounds", out.consoleFolderSounds);
            out.enableBgm            = readBool(j, "enable_bgm", out.enableBgm);
            out.sfxVolume            = std::clamp(readFloat(j, "sfx_volume", out.sfxVolume), 0.f, 1.f);
            out.bgmVolume            = std::clamp(readFloat(j, "bgm_volume", out.bgmVolume), 0.f, 1.f);

            // v2.0 visual, artwork, audio & QoL settings (backward compatible defaults)
            out.adaptiveAccentGlow   = readBool(j, "adaptive_accent_glow", out.adaptiveAccentGlow);
            out.showNowPlayingPill   = readBool(j, "show_now_playing_pill", out.showNowPlayingPill);
            out.showFftVisualizer    = readBool(j, "show_fft_visualizer", out.showFftVisualizer);
            out.zeroKeyArtFallback   = readBool(j, "zero_key_art_fallback", out.zeroKeyArtFallback);
            out.oledIdleDim          = readBool(j, "oled_idle_dim", out.oledIdleDim);
            out.docked1080p          = readBool(j, "docked_1080p", out.docked1080p);
            out.mediaVolume          = std::clamp(readFloat(j, "media_volume", out.mediaVolume), 0.f, 1.f);
            out.customLockWallpaper  = readString(j, "custom_lock_wallpaper", out.customLockWallpaper);
            out.returnAnimStyle      = std::clamp(readInt(j, "return_anim_style", out.returnAnimStyle), 0, 2);

            // v2.0 iiSU / Chrysalis / OG Nintendo audio, aesthetic & QoL settings
            out.sfxPack              = std::clamp(readInt(j, "sfx_pack", out.sfxPack), 0, 5);
            out.ambientBgmMode       = std::clamp(readInt(j, "ambient_bgm_mode", out.ambientBgmMode), 0, 2);
            out.accentPreset         = std::clamp(readInt(j, "accent_preset", out.accentPreset), 0, 5);
            out.gridColumns          = std::clamp(readInt(j, "grid_columns", out.gridColumns), 4, 7);
            out.folderPlacement      = std::clamp(readInt(j, "folder_placement", out.folderPlacement), 0, 2);
            out.showCategoryPills    = readBool(j, "show_category_pills", out.showCategoryPills);
            out.tactileHaptics       = readBool(j, "tactile_haptics", out.tactileHaptics);
            out.zlZrPageSkip         = readBool(j, "zl_zr_page_skip", out.zlZrPageSkip);
            out.folderPeekIcons      = readBool(j, "folder_peek_icons", out.folderPeekIcons);
            if (j.contains("folder_cover_style") && j["folder_cover_style"].is_number_integer()) {
                out.folderCoverStyle = std::clamp(readInt(j, "folder_cover_style", 0), 0, 3);
                out.folderPeekIcons  = (out.folderCoverStyle == 0);
            } else {
                out.folderCoverStyle = out.folderPeekIcons ? 0 : 2;
            }
            out.showPlatformBadges   = readBool(j, "show_platform_badges", out.showPlatformBadges);
            out.platformBadgeStyle   = std::clamp(readInt(j, "platform_badge_style", out.platformBadgeStyle), 0, 3);
            out.dockIconStyle        = std::clamp(readInt(j, "dock_icon_style", out.dockIconStyle), 0, 1);
            out.showGreetingBanner   = readBool(j, "show_greeting_banner", out.showGreetingBanner);
            // New & upgrading installs without "setup_completed" run the Setup Wizard once
            // (preserving all existing profile, Discord, layout, and library settings).
            out.setupCompleted       = readBool(j, "setup_completed", false);
            out.musicService         = std::clamp(readInt(j, "music_service", out.musicService), 0, 1);

            out.dockSlots = defaultDockSlots();
            if (auto it = j.find("dock_slots"); it != j.end() && it->is_array()) {
                const size_t n = std::min<size_t>(it->size(), static_cast<size_t>(kDockSlotCount));
                for (size_t i = 0; i < n; ++i) {
                    const auto& item = (*it)[i];
                    if (!item.is_object()) continue;
                    const int rawAct = readInt(item, "action", static_cast<int>(out.dockSlots[i].action));
                    const int clampedAct = std::clamp(rawAct, 0, static_cast<int>(DockAction::Count) - 1);
                    DockSlotConfig slot{};
                    slot.action  = static_cast<DockAction>(clampedAct);
                    slot.nroPath = readString(item, "nro_path");
                    slot.label   = readString(item, "label");
                    if (slot.action == DockAction::HomebrewApp && slot.nroPath.empty()) {
                        slot = out.dockSlots[i]; // Never accept an empty homebrew redirect
                    }
                    out.dockSlots[i] = std::move(slot);
                }
            }

            out.activeThemePack      = readString(j, "active_theme_pack", out.activeThemePack);
            out.sgdbApiKey           = readString(j, "sgdb_api_key", out.sgdbApiKey);
            out.raUsername           = readString(j, "ra_username", out.raUsername);
            out.raApiKey             = readString(j, "ra_api_key", out.raApiKey);
            out.defaultUserUidHex    = readString(j, "default_user_uid", out.defaultUserUidHex);
            out.discordRpcEnabled    = readBool(j, "discord_rpc_enabled", out.discordRpcEnabled);
            out.discordPinEnabled    = readBool(j, "discord_pin_enabled", out.discordPinEnabled);
            out.discordPinHash       = readString(j, "discord_pin_hash", out.discordPinHash);
            out.lockedFolderPinHash  = readString(j, "locked_folder_pin_hash", out.lockedFolderPinHash);
            out.discordCompanionUrl  = readString(j, "discord_companion_url", out.discordCompanionUrl);
            out.discordWebhookUrl    = readString(j, "discord_webhook_url", out.discordWebhookUrl);
            out.discordBotToken      = readString(j, "discord_bot_token", out.discordBotToken);
            out.discordChannelId     = readString(j, "discord_channel_id", out.discordChannelId);

            if (auto it = j.find("favorites"); it != j.end() && it->is_array()) {
                for (const auto& item : *it) {
                    if (item.is_string()) {
                        try {
                            out.favoriteTitleIds.push_back(std::stoull(item.get<std::string>(), nullptr, 16));
                        } catch (...) {}
                    } else if (item.is_number_unsigned()) {
                        out.favoriteTitleIds.push_back(item.get<uint64_t>());
                    }
                }
            }
            if (auto it = j.find("hidden_keys"); it != j.end() && it->is_array()) {
                for (const auto& item : *it) {
                    if (item.is_string()) {
                        std::string s = item.get<std::string>();
                        if (!s.empty()) out.hiddenKeys.push_back(std::move(s));
                    }
                }
            }
            if (auto it = j.find("locked_keys"); it != j.end() && it->is_array()) {
                for (const auto& item : *it) {
                    if (item.is_string()) {
                        std::string s = item.get<std::string>();
                        if (!s.empty()) out.lockedKeys.push_back(std::move(s));
                    }
                }
            }
            if (auto it = j.find("custom_names"); it != j.end() && it->is_object()) {
                for (const auto& [k, v] : it->items()) {
                    if (v.is_string()) {
                        std::string s = v.get<std::string>();
                        if (!s.empty()) out.customNames[k] = std::move(s);
                    }
                }
            }
            if (auto it = j.find("console_overrides"); it != j.end() && it->is_object()) {
                for (const auto& [k, v] : it->items()) {
                    if (v.is_string()) {
                        std::string s = v.get<std::string>();
                        for (char& ch : s) {
                            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
                        }
                        if (!s.empty()) out.consoleOverrides[k] = std::move(s);
                    }
                }
            }
            if (auto it = j.find("custom_folders"); it != j.end() && it->is_array()) {
                for (const auto& fo : *it) {
                    if (!fo.is_object()) continue;
                    CustomFolder cf;
                    cf.name = readString(fo, "name");
                    if (cf.name.empty()) continue;
                    if (auto kit = fo.find("keys"); kit != fo.end() && kit->is_array()) {
                        for (const auto& k : *kit) {
                            if (k.is_string()) {
                                std::string s = k.get<std::string>();
                                if (!s.empty()) cf.keys.push_back(std::move(s));
                            }
                        }
                    }
                    out.customFolders.push_back(std::move(cf));
                }
            }
            if (auto it = j.find("custom_order"); it != j.end() && it->is_array()) {
                for (const auto& item : *it) {
                    if (item.is_string()) {
                        std::string s = item.get<std::string>();
                        if (!s.empty()) out.customOrder.push_back(std::move(s));
                    }
                }
            }
            if (auto it = j.find("custom_folder_orders"); it != j.end() && it->is_object()) {
                for (const auto& [fk, arr] : it->items()) {
                    if (fk.empty() || !arr.is_array()) continue;
                    std::vector<std::string> keys;
                    for (const auto& item : arr) {
                        if (item.is_string()) {
                            std::string s = item.get<std::string>();
                            if (!s.empty()) keys.push_back(std::move(s));
                        }
                    }
                    if (!keys.empty()) out.customFolderOrders[fk] = std::move(keys);
                }
            }
            if (auto it = j.find("hero_crops"); it != j.end() && it->is_object()) {
                for (const auto& [k, v] : it->items()) {
                    if (!v.is_object()) continue;
                    HeroCrop hc;
                    hc.panX = std::clamp(readFloat(v, "panX", 0.0f), -0.45f, 0.45f);
                    hc.panY = std::clamp(readFloat(v, "panY", 0.0f), -0.45f, 0.45f);
                    hc.zoom = std::clamp(readFloat(v, "zoom", 1.0f), 1.0f, 1.85f);
                    hc.dim  = std::clamp(readFloat(v, "dim",  0.0f), 0.0f, 0.65f);
                    out.heroCrops[k] = hc;
                }
            }
            if (auto it = j.find("seen_gift_keys"); it != j.end() && it->is_array()) {
                for (const auto& item : *it) {
                    if (item.is_string()) {
                        std::string s = item.get<std::string>();
                        if (!s.empty()) out.seenGiftKeys.push_back(std::move(s));
                    }
                }
            }
            if (auto it = j.find("game_status"); it != j.end() && it->is_object()) {
                for (const auto& [k, v] : it->items()) {
                    if (k.empty() || !v.is_number_integer()) continue;
                    const int st = std::clamp(v.get<int>(), 0, 5);
                    if (st > 0) out.gameStatus[k] = static_cast<uint8_t>(st);
                }
            }
            if (auto it = j.find("recent_launches"); it != j.end() && it->is_object()) {
                size_t loaded = 0;
                for (const auto& [k, v] : it->items()) {
                    if (k.empty() || loaded >= 256u) continue;
                    if (v.is_number_unsigned()) {
                        const uint64_t ts = v.get<uint64_t>();
                        if (ts > 0) { out.recentLaunches[k] = ts; ++loaded; }
                    } else if (v.is_number_integer()) {
                        const int64_t ts = v.get<int64_t>();
                        if (ts > 0) { out.recentLaunches[k] = static_cast<uint64_t>(ts); ++loaded; }
                    }
                }
            }
            return true;
        } catch (...) {
            return false;
        }
    };

    auto preserveCorruptPrimary = []() {
        std::error_code ec;
        if (!fs::is_regular_file(kConfigPath, ec) || ec) return;
        const std::string corruptPath = std::string(kConfigPath) + ".corrupt";
        fs::remove(corruptPath, ec);
        ec.clear();
        fs::rename(kConfigPath, corruptPath, ec);
        if (!ec) {
            switchu::commitSdCard("chrysalis_config_corrupt");
        }
    };

    Config tmp;
    bool loadedFromBak = false;
    if (tryParseFile(kConfigPath, tmp)) {
        *this = std::move(tmp);
    } else if (tryParseFile(std::string(kConfigPath) + ".bak", tmp)) {
        preserveCorruptPrimary();
        *this = std::move(tmp);
        loadedFromBak = true;
    } else {
        // Preserve corrupt config.json instead of silently clobbering user data!
        preserveCorruptPrimary();
        *this = Config{};
        rebuildLookupSets();
        save();
        return;
    }

    // One-shot external credential/config override drop-in (safe against in-memory MTP overwrite races)
    std::error_code ec;
    if (fs::is_regular_file(kOverridePath, ec) && !ec) {
        std::ifstream oin(kOverridePath);
        bool applied = false;
        if (oin.is_open()) {
            try {
                nlohmann::json oj;
                oin >> oj;
                if (oj.is_object()) {
                    if (oj.contains("ra_username") && oj["ra_username"].is_string()) {
                        raUsername = oj["ra_username"].get<std::string>();
                        applied = true;
                    }
                    if (oj.contains("ra_api_key") && oj["ra_api_key"].is_string()) {
                        raApiKey = oj["ra_api_key"].get<std::string>();
                        applied = true;
                    }
                    if (oj.contains("sgdb_api_key") && oj["sgdb_api_key"].is_string()) {
                        sgdbApiKey = oj["sgdb_api_key"].get<std::string>();
                        applied = true;
                    }
                    if (oj.contains("discord_rpc_enabled") && oj["discord_rpc_enabled"].is_boolean()) {
                        discordRpcEnabled = oj["discord_rpc_enabled"].get<bool>();
                        applied = true;
                    }
                    if (oj.contains("discord_companion_url") && oj["discord_companion_url"].is_string()) {
                        discordCompanionUrl = oj["discord_companion_url"].get<std::string>();
                        applied = true;
                    }
                    if (oj.contains("discord_webhook_url") && oj["discord_webhook_url"].is_string()) {
                        discordWebhookUrl = oj["discord_webhook_url"].get<std::string>();
                        applied = true;
                    }
                    if (oj.contains("discord_bot_token") && oj["discord_bot_token"].is_string()) {
                        discordBotToken = oj["discord_bot_token"].get<std::string>();
                        applied = true;
                    }
                    if (oj.contains("discord_channel_id") && oj["discord_channel_id"].is_string()) {
                        discordChannelId = oj["discord_channel_id"].get<std::string>();
                        applied = true;
                    }
                    if (oj.contains("custom_lock_wallpaper") && oj["custom_lock_wallpaper"].is_string()) {
                        customLockWallpaper = oj["custom_lock_wallpaper"].get<std::string>();
                        applied = true;
                    }
                }
            } catch (...) {}
            oin.close();
        }
        fs::remove(kOverridePath, ec);
        rebuildLookupSets();
        if (applied || loadedFromBak) {
            save();
            return;
        }
    }

    rebuildLookupSets();
    if (loadedFromBak) {
        save();
        return;
    }
    computeFileSig(kConfigPath, m_diskSize, m_diskHash);
}

bool Config::reloadIfChangedOnDisk() {
    uint64_t wSz = 0, wHash = 0;
    bool wHas = false;
    cfgWriter().flush(wSz, wHash, wHas);
    if (wHas) {
        m_diskSize = wSz;
        m_diskHash = wHash;
    }
    std::error_code ec;
    const bool hasOverride = fs::is_regular_file(kOverridePath, ec) && !ec;
    uint64_t sz = 0, h = 0;
    const bool exists = computeFileSig(kConfigPath, sz, h);
    if (!hasOverride && (!exists || (sz == m_diskSize && h == m_diskHash))) {
        return false;
    }
    load();
    return true;
}

void Config::flushPendingSaves() {
    uint64_t sz = 0, h = 0;
    bool has = false;
    cfgWriter().flush(sz, h, has);
}

void Config::shutdownWriter() {
    cfgWriter().shutdown();
}

static std::string serializeConfigJson(const Config& self) {
    nlohmann::json j;
    j["config_version"]           = 4;
    j["visual_mode"]              = static_cast<int>(self.visualMode);
    j["layout_mode"]              = static_cast<int>(self.layoutMode);
    j["sort_mode"]                = static_cast<int>(self.sortMode);
    j["preferred_browser"]        = static_cast<int>(self.preferredBrowser);
    j["shelf_rows"]               = self.shelfRows;
    j["clock_24h"]                = self.use24HourClock;
    j["show_homebrew_folder"]     = self.showHomebrewFolder;
    j["show_ports_retro_on_home"] = self.showPortsRetroOnHome;
    j["auto_fetch_sgdb"]          = self.autoFetchSgdb;
    j["auto_check_updates"]       = self.autoCheckUpdates;
    j["auto_day_night_theme"]     = self.autoDayNightTheme;
    j["lock_screen_enabled"]      = self.lockScreenEnabled;
    j["show_soc_temp_pill"]       = self.showSocTempPill;
    j["hero_high_quality"]        = self.heroHighQuality;
    j["gift_wrap_new_installs"]   = self.giftWrapNewInstalls;
    j["enable_sfx"]               = self.enableSfx;
    j["console_folder_sounds"]    = self.consoleFolderSounds;
    j["enable_bgm"]               = self.enableBgm;
    j["sfx_volume"]               = self.sfxVolume;
    j["bgm_volume"]               = self.bgmVolume;
    j["adaptive_accent_glow"]     = self.adaptiveAccentGlow;
    j["show_now_playing_pill"]    = self.showNowPlayingPill;
    j["show_fft_visualizer"]      = self.showFftVisualizer;
    j["zero_key_art_fallback"]    = self.zeroKeyArtFallback;
    j["oled_idle_dim"]            = self.oledIdleDim;
    j["docked_1080p"]             = self.docked1080p;
    j["media_volume"]             = self.mediaVolume;
    j["custom_lock_wallpaper"]    = self.customLockWallpaper;
    j["return_anim_style"]        = self.returnAnimStyle;
    j["sfx_pack"]                 = std::clamp(self.sfxPack, 0, 5);
    j["ambient_bgm_mode"]         = std::clamp(self.ambientBgmMode, 0, 2);
    j["accent_preset"]            = std::clamp(self.accentPreset, 0, 5);
    j["grid_columns"]             = std::clamp(self.gridColumns, 4, 7);
    j["folder_placement"]         = std::clamp(self.folderPlacement, 0, 2);
    j["show_category_pills"]      = self.showCategoryPills;
    j["tactile_haptics"]          = self.tactileHaptics;
    j["zl_zr_page_skip"]          = self.zlZrPageSkip;
    j["folder_peek_icons"]        = (self.folderCoverStyle == 0);
    j["folder_cover_style"]       = std::clamp(self.folderCoverStyle, 0, 3);
    j["show_platform_badges"]     = self.showPlatformBadges;
    j["platform_badge_style"]     = std::clamp(self.platformBadgeStyle, 0, 3);
    j["dock_icon_style"]          = std::clamp(self.dockIconStyle, 0, 1);
    j["show_greeting_banner"]     = self.showGreetingBanner;
    j["setup_completed"]          = self.setupCompleted;
    j["music_service"]            = std::clamp(self.musicService, 0, 1);
    {
        nlohmann::json darr = nlohmann::json::array();
        for (int i = 0; i < Config::kDockSlotCount; ++i) {
            const auto& sl = self.dockSlots[i];
            nlohmann::json obj;
            obj["action"] = std::clamp(static_cast<int>(sl.action), 0, static_cast<int>(DockAction::Count) - 1);
            if (!sl.nroPath.empty()) obj["nro_path"] = sl.nroPath;
            if (!sl.label.empty())   obj["label"]    = sl.label;
            darr.push_back(std::move(obj));
        }
        j["dock_slots"] = std::move(darr);
    }
    j["active_theme_pack"]        = self.activeThemePack;
    j["sgdb_api_key"]             = self.sgdbApiKey;
    j["ra_username"]              = self.raUsername;
    j["ra_api_key"]               = self.raApiKey;
    j["default_user_uid"]         = self.defaultUserUidHex;
    j["discord_rpc_enabled"]      = self.discordRpcEnabled;
    j["discord_pin_enabled"]      = self.discordPinEnabled;
    j["discord_pin_hash"]         = self.discordPinHash;
    j["locked_folder_pin_hash"]   = self.lockedFolderPinHash;
    j["discord_companion_url"]    = self.discordCompanionUrl;
    j["discord_webhook_url"]      = self.discordWebhookUrl;
    j["discord_bot_token"]        = self.discordBotToken;
    j["discord_channel_id"]       = self.discordChannelId;

    nlohmann::json favs = nlohmann::json::array();
    char buf[20];
    for (uint64_t tid : self.favoriteTitleIds) {
        std::snprintf(buf, sizeof(buf), "%016lX", static_cast<unsigned long>(tid));
        favs.push_back(std::string(buf));
    }
    j["favorites"]      = favs;
    j["hidden_keys"]    = self.hiddenKeys;
    j["locked_keys"]    = self.lockedKeys;
    j["custom_names"]   = self.customNames;
    j["console_overrides"] = self.consoleOverrides;
    j["seen_gift_keys"] = self.seenGiftKeys;

    nlohmann::json cfArr = nlohmann::json::array();
    for (const auto& cf : self.customFolders) {
        cfArr.push_back({{"name", cf.name}, {"keys", cf.keys}});
    }
    j["custom_folders"] = cfArr;
    j["custom_order"]   = self.customOrder;
    nlohmann::json cfoObj = nlohmann::json::object();
    for (const auto& [fk, keys] : self.customFolderOrders) {
        if (!fk.empty() && !keys.empty()) cfoObj[fk] = keys;
    }
    j["custom_folder_orders"] = cfoObj;

    nlohmann::json hcObj = nlohmann::json::object();
    for (const auto& [k, hc] : self.heroCrops) {
        hcObj[k] = {{"panX", hc.panX}, {"panY", hc.panY}, {"zoom", hc.zoom}, {"dim", hc.dim}};
    }
    j["hero_crops"] = hcObj;

    nlohmann::json gsObj = nlohmann::json::object();
    for (const auto& [k, st] : self.gameStatus) {
        if (!k.empty() && st >= 1 && st <= 5) {
            gsObj[k] = static_cast<int>(st);
        }
    }
    j["game_status"] = gsObj;

    nlohmann::json rlObj = nlohmann::json::object();
    for (const auto& [k, ts] : self.recentLaunches) {
        if (!k.empty() && ts > 0) {
            rlObj[k] = ts;
        }
    }
    j["recent_launches"] = rlObj;

    try {
        return j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
    } catch (...) {
        return {};
    }
}

void Config::save() const {
    ensureDirsOnce();
    std::string serialized = serializeConfigJson(*this);
    if (serialized.empty()) return;
    cfgWriter().enqueue(std::move(serialized));
}

void Config::saveSync() const {
    ensureDirsOnce();
    // Drain any already-queued async write first so m_diskSize/m_diskHash reflect disk.
    uint64_t sz = 0, h = 0;
    bool has = false;
    cfgWriter().flush(sz, h, has);
    if (has) {
        m_diskSize = sz;
        m_diskHash = h;
    }

    std::string serialized = serializeConfigJson(*this);
    if (serialized.empty()) return;

    // Skip redundant SD write + fsdevCommitDevice("sdmc") (~500ms) when config is unchanged.
    uint64_t memSz = 0, memHash = 0;
    computeBufferSig(serialized, true, memSz, memHash);
    if (m_diskSize != 0 && m_diskSize == memSz && m_diskHash == memHash) {
        return;
    }

    cfgWriter().enqueue(std::move(serialized));
    has = false;
    cfgWriter().flush(sz, h, has);
    if (has) {
        m_diskSize = sz;
        m_diskHash = h;
    }
}

bool Config::isFavorite(uint64_t tid) const {
    return favoriteSet.find(tid) != favoriteSet.end();
}

void Config::toggleFavorite(uint64_t tid) {
    auto it = std::find(favoriteTitleIds.begin(), favoriteTitleIds.end(), tid);
    if (it != favoriteTitleIds.end()) {
        favoriteTitleIds.erase(it);
        favoriteSet.erase(tid);
    } else {
        favoriteTitleIds.push_back(tid);
        favoriteSet.insert(tid);
    }
    save();
}

bool Config::isHidden(const std::string& key) const {
    return hiddenSet.find(key) != hiddenSet.end();
}

void Config::toggleHidden(const std::string& key) {
    if (key.empty()) return;
    auto it = std::find(hiddenKeys.begin(), hiddenKeys.end(), key);
    if (it != hiddenKeys.end()) {
        hiddenKeys.erase(it);
        hiddenSet.erase(key);
    } else {
        hiddenKeys.push_back(key);
        hiddenSet.insert(key);
    }
    save();
}

bool Config::isLocked(const std::string& key) const {
    return lockedSet.find(key) != lockedSet.end();
}

void Config::setLocked(const std::string& key, bool locked) {
    if (key.empty()) return;
    auto it = std::find(lockedKeys.begin(), lockedKeys.end(), key);
    if (locked) {
        if (it == lockedKeys.end()) {
            lockedKeys.push_back(key);
            lockedSet.insert(key);
            save();
        }
    } else {
        if (it != lockedKeys.end()) {
            lockedKeys.erase(it);
            lockedSet.erase(key);
            save();
        }
    }
}

void Config::clearAllLocked() {
    if (lockedKeys.empty() && lockedSet.empty()) return;
    lockedKeys.clear();
    lockedSet.clear();
    save();
}

bool Config::isGiftSeen(const std::string& key) const {
    return seenGiftSet.find(key) != seenGiftSet.end();
}

void Config::markGiftSeen(const std::string& key) {
    if (key.empty() || isGiftSeen(key)) return;
    seenGiftKeys.push_back(key);
    seenGiftSet.insert(key);
    save();
}

uint8_t Config::getGameStatus(const std::string& key) const {
    auto it = gameStatus.find(key);
    return (it != gameStatus.end()) ? it->second : 0u;
}

void Config::setGameStatus(const std::string& key, uint8_t status) {
    if (key.empty()) return;
    const uint8_t clamped = (status <= 5u) ? status : 0u;
    if (clamped == 0u) {
        if (gameStatus.erase(key) == 0) return;
    } else {
        auto it = gameStatus.find(key);
        if (it != gameStatus.end() && it->second == clamped) return;
        gameStatus[key] = clamped;
    }
    save();
}

uint64_t Config::lastLaunchOrder(const std::string& key) const {
    auto it = recentLaunches.find(key);
    return (it != recentLaunches.end()) ? it->second : 0ULL;
}

void Config::recordRecentLaunch(const std::string& key, uint64_t nowUtc) {
    if (key.empty()) return;
    uint64_t maxVal = 0;
    for (const auto& [k, ts] : recentLaunches) {
        if (ts > maxVal) maxVal = ts;
    }
    const uint64_t stamp = (nowUtc > maxVal) ? nowUtc : (maxVal + 1ULL);
    recentLaunches[key] = stamp;

    constexpr size_t kMaxRecentEntries = 128u;
    if (recentLaunches.size() > kMaxRecentEntries) {
        std::vector<std::pair<uint64_t, std::string>> ranked;
        ranked.reserve(recentLaunches.size());
        for (const auto& [k, ts] : recentLaunches) {
            ranked.emplace_back(ts, k);
        }
        std::nth_element(ranked.begin(),
                         ranked.begin() + static_cast<std::ptrdiff_t>(kMaxRecentEntries),
                         ranked.end(),
                         [](const auto& a, const auto& b) { return a.first > b.first; });
        for (size_t i = kMaxRecentEntries; i < ranked.size(); ++i) {
            recentLaunches.erase(ranked[i].second);
        }
    }
}

const char* Config::gameStatusLabel(uint8_t status) {
    switch (status) {
        case 1: return "Playing";
        case 2: return "Backlog";
        case 3: return "Beaten";
        case 4: return "100%";
        case 5: return "Dropped";
        default: return "";
    }
}

const char* Config::sfxPackName(int pack) {
    switch (pack) {
        case 0: return "Chrysalis Glass";
        case 1: return "Plaza Warm";
        case 2: return "Pocket Crisp";
        case 3: return "Wii Minimal";
        case 4: return "Classic RomFS";
        case 5: return "Custom / SD Sounds";
        default: return "Plaza Warm";
    }
}

const char* Config::accentPresetName(int preset) {
    switch (preset) {
        case 0: return "Chrysalis Mint";
        case 1: return "Wii U Sky";
        case 2: return "iiSU Violet";
        case 3: return "Famicom Coral";
        case 4: return "Sakura Peach";
        case 5: return "Adaptive Game Art";
        default: return "Adaptive Game Art";
    }
}

const char* Config::folderPlacementName(int mode) {
    switch (mode) {
        case 0: return "Start";
        case 1: return "End";
        case 2: return "Hidden";
        default: return "Start";
    }
}

const char* Config::folderCoverStyleName(int style) {
    switch (style) {
        case 0: return "Game Icons (2x2)";
        case 1: return "Compact Icon";
        case 2: return "Full-Color Logo";
        case 3: return "Minimal White";
        default: return "Game Icons (2x2)";
    }
}

const char* Config::platformBadgeStyleName(int style) {
    switch (style) {
        case 0: return "Compact Emblems";
        case 1: return "Full-Color Logos";
        case 2: return "Minimal White";
        case 3: return "Classic Text";
        default: return "Compact Emblems";
    }
}

const char* Config::dockIconStyleName(int style) {
    return (style == 1) ? "Classic Minimal" : "Sculpted Glossy";
}

std::array<DockSlotConfig, Config::kDockSlotCount> Config::defaultDockSlots() {
    return {{
        {DockAction::Home,        {}, {}},
        {DockAction::LayoutCycle, {}, {}},
        {DockAction::Snapshots,   {}, {}},
        {DockAction::Eshop,       {}, {}},
        {DockAction::Browser,     {}, {}},
        {DockAction::Music,       {}, {}},
        {DockAction::VisualMode,  {}, {}},
        {DockAction::Settings,    {}, {}},
    }};
}

const char* Config::dockActionName(DockAction a) {
    switch (a) {
        case DockAction::Home:        return "Home";
        case DockAction::LayoutCycle: return "Switch Layout";
        case DockAction::Snapshots:   return "Snapshots";
        case DockAction::Eshop:       return "Nintendo eShop";
        case DockAction::Browser:     return "Web Browser";
        case DockAction::Music:       return "YouTube Music / Spotify";
        case DockAction::VisualMode:  return "Visual Mode";
        case DockAction::Settings:    return "Settings";
        case DockAction::HomebrewApp: return "Homebrew App";
        case DockAction::PowerMenu:   return "Power Menu";
        case DockAction::PickForMe:   return "Pick for Me";
        case DockAction::ActivityLog: return "Activity Log";
        case DockAction::QuickDrawer: return "Quick Controls";
        default:                      return "Home";
    }
}

const char* Config::dockActionDescription(DockAction a) {
    switch (a) {
        case DockAction::Home:        return "Return to root HOME view and clear active folder or filters.";
        case DockAction::LayoutCycle: return "Cycle between Hero Shelf, Full Grid, Cover Flow & PlayStation Top.";
        case DockAction::Snapshots:   return "Open Chrysalis Snapshots screenshot & video gallery.";
        case DockAction::Eshop:       return "Launch Nintendo eShop (or redirect to your favorite store homebrew).";
        case DockAction::Browser:     return "Launch configured Web Browser (Chromium NX, NetSurf, Brewser, Applet).";
        case DockAction::Music:       return "Open YouTube Music & Spotify Connect media player overlay.";
        case DockAction::VisualMode:  return "Toggle Light Porcelain, Dark Slate, and Frosted Glass themes.";
        case DockAction::Settings:    return "Open Chrysalis Settings (also always available in [R] Quick Drawer).";
        case DockAction::HomebrewApp: return "Launch a custom Homebrew .nro app directly from the bottom dock.";
        case DockAction::PowerMenu:   return "Open Sleep, Restart, Power Off & Reboot to Hekate menu.";
        case DockAction::PickForMe:   return "Launch Pick-for-Me backlog roulette to choose your next game.";
        case DockAction::ActivityLog: return "Open Playtime & Activity ranking chart.";
        case DockAction::QuickDrawer: return "Open the [R] Quick Control Center drawer.";
        default:                      return "";
    }
}

} // namespace chrysalis

#include "ui/ChrysalisApp.hpp"
#include <nxui/Application.hpp>
#include <nxui/core/Input.hpp>
#include <switch.h>
#include <switchu/hekate_rtc.hpp>
#include <switchu/sd_commit.hpp>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace chrysalis {

namespace {
namespace fs = std::filesystem;

constexpr float kScreenW = 1280.f;
constexpr float kScreenH = 720.f;

nxui::Rect artStudioCardRect() {
    return {52.f, 32.f, kScreenW - 104.f, kScreenH - 64.f};
}

nxui::Rect artGameSearchSheetRect() {
    return {230.f, 94.f, kScreenW - 460.f, 532.f};
}

// Persistent auxiliary hit-rects / state owned strictly by modals in this TU
int        s_artLocalTargetSlot = 0; // 0=Hero, 1=Logo, 2=Tile Cover, 3=Box Art
nxui::Rect s_artCropBtnRect{};
nxui::Rect s_artReloadBtnRect{};
nxui::Rect s_artResetIconBtnRect{};
nxui::Rect s_artClearOverrideRect{};
nxui::Rect s_artLocalSlotRects[4]{};
nxui::Rect s_companionCloseRect{};
nxui::Rect s_hbFilterRect{};
float      s_pickDecel = 14.f;
float      s_pickTargetPos = 0.f;

std::string toLowerAsciiModal(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool isSupportedImageExt(const std::string& path) {
    std::string ext = toLowerAsciiModal(fs::path(path).extension().string());
    return (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp" || ext == ".img");
}

std::string sanitizeKeyModal(const std::string& key) {
    std::string out;
    out.reserve(key.size());
    for (unsigned char c : key) {
        if (std::isalnum(c) || c == '_' || c == '-') out.push_back(static_cast<char>(c));
        else out.push_back('_');
    }
    if (out.size() > 64) out = out.substr(out.size() - 64);
    return out;
}

bool copyFileAtomicModal(const std::string& src, const std::string& dst) {
    std::error_code ec;
    fs::create_directories(fs::path(dst).parent_path(), ec);
    const std::string tmp = dst + ".tmp";
    std::ifstream in(src, std::ios::binary);
    if (!in.is_open()) return false;
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return false;
    char buf[16384];
    while (in) {
        in.read(buf, sizeof(buf));
        std::streamsize got = in.gcount();
        if (got > 0) out.write(buf, got);
    }
    out.flush();
    bool ok = out.good();
    out.close();
    in.close();
    if (!ok) {
        fs::remove(tmp, ec);
        return false;
    }
    fs::remove(dst, ec);
    ec.clear();
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

ArtAssetType tabToAssetType(int tab) {
    switch (tab) {
        case 1: return ArtAssetType::Logo;
        case 2: return ArtAssetType::Icon;
        case 3: return ArtAssetType::Cover;
        default: return ArtAssetType::Hero;
    }
}

const char* assetTypeName(ArtAssetType t) {
    switch (t) {
        case ArtAssetType::Logo:  return "Logo";
        case ArtAssetType::Icon:  return "Tile Cover";
        case ArtAssetType::Cover: return "Box Art";
        default:                  return "Hero";
    }
}

std::vector<std::string> scanLocalArtFiles() {
    std::vector<std::string> files;
    std::unordered_set<std::string> seen;
    constexpr size_t kMaxFiles = 120;

    auto scanDir = [&](const char* root) {
        std::error_code ec;
        if (!fs::exists(root, ec) || ec || !fs::is_directory(root, ec) || ec) return;
        auto it = fs::recursive_directory_iterator(
            root, fs::directory_options::skip_permission_denied, ec);
        if (ec) return;
        const fs::recursive_directory_iterator end;
        while (it != end && files.size() < kMaxFiles) {
            std::error_code fEc;
            if (it->is_regular_file(fEc) && !fEc) {
                std::string p = it->path().string();
                if (isSupportedImageExt(p) && seen.insert(p).second) {
                    files.push_back(std::move(p));
                }
            }
            ec.clear();
            it.increment(ec);
            if (ec) {
                ec.clear();
                break;
            }
        }
    };

    scanDir(Config::kCustomArtDir);
    scanDir(Config::kWallpapersDir);
    std::sort(files.begin(), files.end());
    return files;
}

std::string shortLocalArtLabel(const std::string& path) {
    const std::string customPrefix = std::string(Config::kCustomArtDir) + "/";
    const std::string wallPrefix = std::string(Config::kWallpapersDir) + "/";
    if (path.rfind(customPrefix, 0) == 0) return "custom_art/" + path.substr(customPrefix.size());
    if (path.rfind(wallPrefix, 0) == 0)   return "wallpapers/" + path.substr(wallPrefix.size());
    return fs::path(path).filename().string();
}

// Helper to shift & clean custom folder entries in customOrder / customFolderOrders
void cleanupCustomOrderOnFolderDelete(Config& cfg, int delIdx) {
    const std::string delKey = "fld:custom:" + std::to_string(delIdx);
    std::vector<std::string> nextOrder;
    nextOrder.reserve(cfg.customOrder.size());
    for (const auto& k : cfg.customOrder) {
        if (k == delKey) continue;
        if (k.rfind("fld:custom:", 0) == 0) {
            int idx = -1;
            try { idx = std::stoi(k.substr(11)); } catch (...) { idx = -1; }
            if (idx == delIdx) continue;
            if (idx > delIdx) {
                nextOrder.push_back("fld:custom:" + std::to_string(idx - 1));
                continue;
            }
        }
        nextOrder.push_back(k);
    }
    cfg.customOrder = std::move(nextOrder);

    std::unordered_map<std::string, std::vector<std::string>> nextFolderOrders;
    nextFolderOrders.reserve(cfg.customFolderOrders.size());
    for (auto& kv : cfg.customFolderOrders) {
        if (kv.first.rfind("custom:", 0) == 0) {
            int idx = -1;
            try { idx = std::stoi(kv.first.substr(7)); } catch (...) { idx = -1; }
            if (idx == delIdx) continue;
            if (idx > delIdx) {
                nextFolderOrders["custom:" + std::to_string(idx - 1)] = std::move(kv.second);
                continue;
            }
        }
        nextFolderOrders[kv.first] = std::move(kv.second);
    }
    cfg.customFolderOrders = std::move(nextFolderOrders);
}

std::string formatKbSize(uint64_t kb) {
    char buf[32]{};
    if (kb == 0) return "";
    if (kb >= 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(kb) / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu KB", static_cast<unsigned long long>(kb));
    }
    return buf;
}

} // namespace

// ═════════════════════════════════════════════════════════════════════════════
// 1. CHRYSALIS WAKE LOCK SCREEN (Authentic 3-Tap Same-Button + Custom Wallpaper)
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::handleLockScreenInput(float dt) {
    auto& in = app().input();

    if (m_lockTapTimer > 0.f) {
        m_lockTapTimer = std::max(0.f, m_lockTapTimer - dt);
        if (m_lockTapTimer == 0.f) {
            m_lockUnlockTaps = 0;
            m_lockLastButtonMask = 0;
        }
    }

    // Quick resume suspended game straight from Lock Screen with [X]
    if (m_daemon.hasSuspendedApp() && in.isDown(nxui::Button::X)) {
        m_lockScreenOpen = false;
        m_lockUnlockTaps = 0;
        m_lockTapTimer = 0.f;
        m_lockLastButtonMask = 0;
        clearLockWallpaper();
        m_audio.play(SoundId::Launch);
        triggerHapticTick(0.10f, 16);
        if (m_daemon.resumeApplication()) {
            app().requestExit();
        }
        return;
    }

    // Exact Nintendo Switch 3-tap same-button rule: detect which button(s) were tapped
    uint64_t pressedMask = 0;
    auto checkBtn = [&](nxui::Button b) {
        if (in.isDown(b)) pressedMask |= static_cast<uint64_t>(b);
    };
    checkBtn(nxui::Button::A);
    checkBtn(nxui::Button::B);
    checkBtn(nxui::Button::Y);
    if (!m_daemon.hasSuspendedApp()) checkBtn(nxui::Button::X);
    checkBtn(nxui::Button::L);
    checkBtn(nxui::Button::R);
    checkBtn(nxui::Button::ZL);
    checkBtn(nxui::Button::ZR);
    checkBtn(nxui::Button::Plus);
    checkBtn(nxui::Button::Minus);
    checkBtn(nxui::Button::DUp);
    checkBtn(nxui::Button::DDown);
    checkBtn(nxui::Button::DLeft);
    checkBtn(nxui::Button::DRight);
    checkBtn(nxui::Button::LStick);
    checkBtn(nxui::Button::RStick);

    constexpr uint64_t kTouchTapBit = (1ULL << 62);
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        pressedMask |= kTouchTapBit;
    }

    if (pressedMask != 0) {
        // Require tapping the SAME single input 3 times consecutively; a different button resets to tap 1!
        const bool singleInput = ((pressedMask & (pressedMask - 1ULL)) == 0);
        if (singleInput && m_lockUnlockTaps > 0 && pressedMask == m_lockLastButtonMask) {
            ++m_lockUnlockTaps;
        } else {
            m_lockLastButtonMask = singleInput ? pressedMask : 0;
            m_lockUnlockTaps = singleInput ? 1 : 0;
        }
        m_lockTapTimer = 1.6f;
        m_audio.play(m_lockUnlockTaps >= 3 ? SoundId::OpenModal : SoundId::Move);
        triggerHapticTick(m_lockUnlockTaps >= 3 ? 0.10f : 0.05f, 12);
        if (m_lockUnlockTaps >= 3) {
            m_lockScreenOpen = false;
            m_lockUnlockTaps = 0;
            m_lockTapTimer = 0.f;
            m_lockLastButtonMask = 0;
            clearLockWallpaper();
        }
    }
}

void ChrysalisApp::renderLockScreen(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    m_heroBlurCacheValid = false; // Lock screen overwrites offscreen target 0
    const bool hasCustomWall = !m_cfg.customLockWallpaper.empty() &&
                               m_lockWallpaperTex && m_lockWallpaperTex->valid();

    if (hasCustomWall) {
        // Render user's crisp Custom Lock Screen Wallpaper beneath a gentle readable scrim
        draw::drawTextureCoverRounded(ren, m_lockWallpaperTex.get(), {0.f, 0.f, kScreenW, kScreenH}, 0.f);
        ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0x0B0E1444u));
        ren.captureToOffscreen();
        ren.applyBlur(2.0f, 2);
        // Subtle top/bottom vignette so clock, status & dots stay effortlessly legible
        ren.drawGradientRect({0.f, 0.f, kScreenW, 180.f},
                             nxui::Color(0x080B1290u), nxui::Color(0x080B1200u));
        ren.drawGradientRect({0.f, kScreenH - 220.f, kScreenW, 220.f},
                             nxui::Color(0x080B1200u), nxui::Color(0x080B12A0u));
    } else {
        drawHeroLayer(ren, {0.f, 0.f, kScreenW, kScreenH}, selectedEntry(), 0.f);
        ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.38f));
        ren.captureToOffscreen();
        ren.applyBlur(2.6f, 3);
        ren.drawOffscreen(0, {0.f, 0.f, kScreenW, kScreenH});
        ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0x0B0E1478u));
    }

    const auto& st = m_sys.status();

    // Authentic Switch OS top status pill: Date | Live Controller Silhouette | Live Wi-Fi Bars | Live Battery Gauge
    const std::string dateStr = st.dateText.empty() ? "Nintendo Switch" : st.dateText;
    char battBuf[16]{};
    std::snprintf(battBuf, sizeof(battBuf), "%d%%", st.batteryPercent);
    const std::string battStr(battBuf);
    const nxui::Vec2 dsz = m_fonts.body.measure(dateStr);
    const nxui::Vec2 bszPct = m_fonts.small.measure(battStr);
    const float topW = 22.f + dsz.x + 18.f + 28.f + 14.f + 22.f + 14.f + 30.f + 6.f + bszPct.x + 22.f;
    const nxui::Rect topPill{(kScreenW - topW) * 0.5f, 40.f, topW, 46.f};
    draw::drawSurface(ren, topPill, 23.f, pal, 0);
    {
        float sx = topPill.x + 22.f;
        const float sy = topPill.center().y;
        ren.drawText(dateStr, {sx, sy - dsz.y * 0.5f - 0.5f}, &m_fonts.body, pal.textPrimary);
        sx += dsz.x + 18.f;
        sx += draw::drawControllerIcon(ren, sx, sy, st, pal, 1.0f) + 14.f;
        draw::drawWifiSignal(ren, sx, sy, st.wifiConnected, st.wifiStrength,
                             st.wifiConnected ? nxui::Color(0x49B6F7FFu) : pal.textMuted, pal.textMuted);
        sx += 32.f;
        const nxui::Color battCol = st.charging ? nxui::Color(0xF6B338FFu)
                                  : (st.batteryPercent <= 15 ? nxui::Color(0xF25C68FFu) : pal.accentMint);
        const nxui::Color battFrame = pal.isDark ? nxui::Color(1.f, 1.f, 1.f, 0.72f)
                                                 : nxui::Color(0.18f, 0.22f, 0.30f, 0.72f);
        draw::drawBatteryGauge(ren, sx, sy, st.batteryPercent, st.charging, battCol, battFrame);
        sx += 32.f;
        ren.drawText(battStr, {sx, sy - bszPct.y * 0.5f - 0.5f}, &m_fonts.small, pal.textSecondary);
    }

    // Sleek Frosted Glass Clock Card with top specular sheen & live profile/suspended game chip
    const nxui::Rect clkCard{(kScreenW - 500.f) * 0.5f, 156.f, 500.f, 240.f};
    draw::drawShadow(ren, clkCard, 32.f, 0.38f);
    if (hasCustomWall) {
        ren.drawLiquidGlass(0, clkCard, 32.f, nxui::Color(0x141924B8u), 0.72f, 0.14f);
    }
    ren.drawRoundedRect(clkCard, nxui::Color(hasCustomWall ? 0x101520B2u : 0x141924CEu), 32.f);
    ren.drawRoundedRect({clkCard.x + 28.f, clkCard.y + 2.f, clkCard.width - 56.f, 2.f},
                        nxui::Color(1.f, 1.f, 1.f, 0.24f), 1.f);
    ren.drawRoundedRectOutline(clkCard, pal.accentMint.withAlpha(0.75f), 32.f, 1.8f);

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kLock,
                            {clkCard.center().x, clkCard.y + 42.f}, pal.accentMint, 28.f);

    nxui::Vec2 csz = m_fonts.title.measure(st.clockText);
    const float sc = 1.98f;
    ren.drawText(st.clockText,
                 {clkCard.center().x - csz.x * sc * 0.5f, clkCard.y + 72.f},
                 &m_fonts.title, nxui::Color::white(), sc);

    if (m_daemon.hasSuspendedApp()) {
        const float pulse = 0.78f + 0.22f * std::sin(m_time * 4.2f);
        const nxui::Vec2 rsz = m_fonts.micro.measure("Resume");
        const float rightGroupW = 26.f + 4.f + rsz.x + 14.f;
        const float maxPillW = clkCard.width - 40.f;
        const float maxTitleW = std::max(80.f, maxPillW - 28.f - rightGroupW - 14.f);
        const std::string sus = draw::ellipsize("Playing: " + suspendedDisplayName(), m_fonts.small, maxTitleW);
        const nxui::Vec2 ssz = m_fonts.small.measure(sus);
        const float rw = std::min(maxPillW, 28.f + ssz.x + 14.f + rightGroupW);
        const nxui::Rect sp{clkCard.center().x - rw * 0.5f, clkCard.bottom() - 50.f, rw, 34.f};
        ren.drawRoundedRect(sp, pal.accentMint.withAlpha(0.18f), 17.f);
        ren.drawRoundedRectOutline(sp, pal.accentMint.withAlpha(0.82f * pulse), 17.f, 1.3f);
        ren.drawCircle({sp.x + 16.f, sp.center().y}, 4.5f, pal.accentMint.withAlpha(pulse));
        ren.drawText(sus, {sp.x + 28.f, sp.center().y - ssz.y * 0.5f - 0.5f},
                     &m_fonts.small, nxui::Color::white());
        const float rx = sp.right() - rightGroupW;
        const float chipW = draw::drawButtonChip(ren, rx, sp.center().y, "X", pal, m_fonts);
        ren.drawText("Resume", {rx + chipW + 4.f, sp.center().y - rsz.y * 0.5f - 0.5f},
                     &m_fonts.micro, pal.accentMint);
    } else {
        // Real circular user profile avatar chip beneath the clock
        const std::string sub = draw::ellipsize(m_sys.profileName() + "  •  Chrysalis-NX",
                                                m_fonts.small, clkCard.width - 104.f);
        const nxui::Vec2 bsz = m_fonts.small.measure(sub);
        const float pw = std::min(clkCard.width - 48.f, bsz.x + 56.f);
        const nxui::Rect pp{clkCard.center().x - pw * 0.5f, clkCard.bottom() - 50.f, pw, 34.f};
        ren.drawRoundedRect(pp, nxui::Color(1.f, 1.f, 1.f, 0.08f), 17.f);
        ren.drawRoundedRectOutline(pp, nxui::Color(1.f, 1.f, 1.f, 0.16f), 17.f, 1.f);
        const nxui::Rect avR{pp.x + 6.f, pp.center().y - 11.f, 22.f, 22.f};
        if (const auto* av = m_sys.profileAvatar(); av && av->valid()) {
            draw::drawTextureCoverRounded(ren, av, avR, 11.f);
        } else {
            ren.drawCircle(avR.center(), 11.f, pal.accentMint);
            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPerson, avR.center(), nxui::Color::white(), 14.f);
        }
        ren.drawText(sub, {avR.right() + 10.f, pp.center().y - bsz.y * 0.5f - 0.5f},
                     &m_fonts.small, nxui::Color(0xDCE4F2FFu));
    }

    // Classic Switch 3-Tap Same-Button Unlock Progress Rings Pill
    const nxui::Rect unPill{(kScreenW - 436.f) * 0.5f, 466.f, 436.f, 96.f};
    if (hasCustomWall) {
        ren.drawLiquidGlass(0, unPill, 26.f, nxui::Color(0x141924B8u), 0.72f, 0.14f);
    }
    ren.drawRoundedRect(unPill, nxui::Color(hasCustomWall ? 0x101520B8u : 0x141924CCu), 26.f);
    ren.drawRoundedRectOutline(unPill, nxui::Color(1.f, 1.f, 1.f, 0.24f), 26.f, 1.2f);

    const std::string prompt = "Press the same button 3 times (or tap 3x) to unlock";
    nxui::Vec2 psz = m_fonts.small.measure(prompt);
    ren.drawText(prompt, {unPill.center().x - psz.x * 0.5f, unPill.y + 18.f},
                 &m_fonts.small, nxui::Color(0xE8EEF8FFu));

    // Subtle connecting rail between the 3 Nintendo unlock rings
    ren.drawRect({unPill.center().x - 46.f, unPill.y + 62.f, 92.f, 2.f}, nxui::Color(1.f, 1.f, 1.f, 0.14f));
    for (int d = 0; d < 3; ++d) {
        const float cx = unPill.center().x + (d - 1) * 48.f;
        const float cy = unPill.y + 63.f;
        const bool lit = (d < m_lockUnlockTaps);
        if (lit) {
            ren.drawCircle({cx, cy}, 16.5f, pal.accentMint.withAlpha(0.26f));
            ren.drawCircle({cx, cy}, 11.5f, pal.accentMint);
            ren.drawRoundedRectOutline({cx - 11.5f, cy - 11.5f, 23.f, 23.f},
                                       nxui::Color(1.f, 1.f, 1.f, 0.65f), 11.5f, 1.4f);
        } else {
            ren.drawCircle({cx, cy}, 10.f, nxui::Color(0x10141EE0u));
            ren.drawRoundedRectOutline({cx - 10.f, cy - 10.f, 20.f, 20.f},
                                       nxui::Color(1.f, 1.f, 1.f, 0.34f), 10.f, 1.6f);
        }
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// 2. QUICK POWER MENU MODAL (SLEEP / RESTART / REBOOT TO HEKATE / POWER OFF)
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::openPowerMenu() {
    m_powerMenuOpen = true;
    m_powerMenuCursor = 0;
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::handlePowerMenuInput(const NavDirs& nav) {
    auto& in = app().input();

    if (in.isDown(nxui::Button::B) || in.isDown(nxui::Button::Plus)) {
        m_powerMenuOpen = false;
        m_audio.play(SoundId::Back);
        return;
    }

    if (nav.left)  { m_powerMenuCursor = (m_powerMenuCursor + 3) % 4; m_audio.play(SoundId::Move); return; }
    if (nav.right) { m_powerMenuCursor = (m_powerMenuCursor + 1) % 4; m_audio.play(SoundId::Move); return; }

    bool touchAct = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        for (int i = 0; i < 4; ++i) {
            if (m_powerMenuRects[i].contains(tx, ty)) {
                m_powerMenuCursor = i;
                touchAct = true;
                break;
            }
        }
    }

    if (!in.isDown(nxui::Button::A) && !touchAct) return;
    const int pick = m_powerMenuCursor;
    m_powerMenuOpen = false;
    triggerHapticTick(0.08f, 14);

    if (pick == 0) {
        m_audio.play(SoundId::Select);
        requestSystemSleep();
    } else if (pick == 1) {
        if (hasActiveCriticalSdWrite()) {
            showToast("Wait for active transfer/update to finish first!", 2.5f);
            m_audio.play(SoundId::Back);
            return;
        }
        openConfirmModal("Restart Nintendo Switch?",
                         "Safely flushes microSD writes and reboots Horizon OS (AutoRCM-safe).",
                         "Restart Now", true, [this]() {
                             if (!prepareSafePowerAction()) return;
                             if (DaemonBridge::isQLaunchBuild()) m_daemon.rebootConsole();
                             else spsmShutdown(true);
                         });
    } else if (pick == 2) {
        if (hasActiveCriticalSdWrite()) {
            showToast("Wait for active transfer/update to finish first!", 2.5f);
            m_audio.play(SoundId::Back);
            return;
        }
        openConfirmModal("Reboot to Hekate?",
                         "Boots directly into Hekate's menu (Erista payload / Mariko & OLED RTC).",
                         "Reboot to Hekate", false, [this]() {
                             if (!prepareSafePowerAction()) return;
                             if (DaemonBridge::isQLaunchBuild()) m_daemon.rebootToHekate();
                             else rebootToHekateStandalone();
                         });
    } else if (pick == 3) {
        if (hasActiveCriticalSdWrite()) {
            showToast("Wait for active transfer/update to finish first!", 2.5f);
            m_audio.play(SoundId::Back);
            return;
        }
        openConfirmModal("Power Off Nintendo Switch?",
                         "Safely flushes microSD writes and shuts down your console completely.",
                         "Power Off", true, [this]() {
                             if (!prepareSafePowerAction()) return;
                             if (DaemonBridge::isQLaunchBuild()) m_daemon.shutdownConsole();
                             else spsmShutdown(false);
                         });
    }
}

void ChrysalisApp::renderPowerMenuModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.66f));

    const nxui::Rect card{150.f, 206.f, kScreenW - 300.f, 308.f};
    draw::drawShadow(ren, card, 28.f, 0.40f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.surfacePillBorder, 28.f, 1.5f);

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPower,
                            {card.x + 42.f, card.y + 42.f}, pal.accentMint, 28.f);
    ren.drawText("Power Options", {card.x + 66.f, card.y + 26.f}, &m_fonts.title, pal.textPrimary);

    struct PowSpec { const char* title; const char* sub; uint32_t glyph; nxui::Color col; };
    const PowSpec items[4] = {
        {"Sleep",       "Standby Mode",    draw::icon::kBedtime, pal.badgeTime},
        {"Restart",     "AutoRCM-Safe",    draw::icon::kRefresh, pal.accentMint},
        {"Hekate",      "Bootloader Menu", draw::icon::kRestart, pal.badgeTrophy},
        {"Power Off",   "Full Shutdown",   draw::icon::kPower,   nxui::Color(0xF25C68FFu)},
    };

    const float pad = 28.f, gap = 18.f;
    const float w = (card.width - pad * 2.f - gap * 3.f) / 4.f;
    const float y = card.y + 92.f, h = 162.f;

    for (int i = 0; i < 4; ++i) {
        const nxui::Rect r{card.x + pad + i * (w + gap), y, w, h};
        m_powerMenuRects[i] = r;
        const bool foc = (i == m_powerMenuCursor);

        ren.drawRoundedRect(r, foc ? items[i].col.withAlpha(0.20f) : pal.cardSubtle, 22.f);
        ren.drawRoundedRectOutline(r, foc ? items[i].col : pal.cardDivider, 22.f, foc ? 2.5f : 1.0f);

        ren.drawCircle({r.center().x, r.y + 52.f}, 28.f, items[i].col.withAlpha(foc ? 0.95f : 0.22f));
        draw::drawGlyphCentered(ren, m_fonts.icons, items[i].glyph,
                                {r.center().x, r.y + 52.f},
                                foc ? nxui::Color::white() : items[i].col, 28.f);

        nxui::Vec2 tsz = m_fonts.heading.measure(items[i].title);
        ren.drawText(items[i].title, {r.center().x - tsz.x * 0.5f, r.y + 94.f},
                     &m_fonts.heading, pal.textPrimary);
        nxui::Vec2 ssz = m_fonts.micro.measure(items[i].sub);
        ren.drawText(items[i].sub, {r.center().x - ssz.x * 0.5f, r.y + 126.f},
                     &m_fonts.micro, pal.textMuted);
    }

    ren.drawText("Left / Right: Choose   •   A / Tap: Confirm   •   B: Cancel",
                 {card.x + 30.f, card.bottom() - 32.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// 3. MULTI-USER ACCOUNT PICKER MODAL
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::openAccountPickerForLaunch(const LibraryEntry& entry) {
    auto snap = std::make_shared<LibraryEntry>();
    snap->kind         = entry.kind;
    snap->key          = entry.key;
    snap->title        = entry.title;
    snap->englishTitle = entry.englishTitle;
    snap->platform     = entry.platform;
    snap->titleId      = entry.titleId;
    snap->nroPath      = entry.nroPath;
    snap->romPath      = entry.romPath;
    snap->ticoSystem   = entry.ticoSystem;
    m_accPickerEntry = std::move(snap);
    m_accPickerCursor = std::max(0, m_sys.activeAccountIndex());
    m_accPickerOpen = true;
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::openAccountPickerForSwitch() {
    if (m_sys.accounts().empty()) {
        showToast("No Nintendo Switch user profiles found", 2.2f);
        m_audio.play(SoundId::Back);
        return;
    }
    m_accPickerEntry.reset(); // nullptr = switch main active profile (not game launch)
    m_accPickerCursor = std::max(0, m_sys.activeAccountIndex());
    m_accPickerOpen = true;
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::handleAccountPickerInput(const NavDirs& nav) {
    auto& in = app().input();
    const auto& accs = m_sys.accounts();
    const int n = std::min(8, static_cast<int>(accs.size()));

    if (in.isDown(nxui::Button::B) || n == 0) {
        m_accPickerOpen = false;
        m_accPickerEntry.reset();
        m_audio.play(SoundId::Back);
        return;
    }

    m_accPickerCursor = std::clamp(m_accPickerCursor, 0, n - 1);
    if (nav.left)  { m_accPickerCursor = (m_accPickerCursor + n - 1) % n; m_audio.play(SoundId::Move); return; }
    if (nav.right) { m_accPickerCursor = (m_accPickerCursor + 1) % n;     m_audio.play(SoundId::Move); return; }

    // In main-profile switcher mode: [X] toggles "Ask Every Launch", [Y] opens Horizon User Page!
    if (!m_accPickerEntry) {
        if (in.isDown(nxui::Button::X)) {
            m_cfg.defaultUserUidHex.clear();
            m_cfg.save();
            m_accPickerOpen = false;
            m_audio.play(SoundId::Select);
            triggerHapticTick();
            showToast("Profile mode: Ask on every game launch", 2.4f);
            return;
        }
        if (in.isDown(nxui::Button::Y)) {
            AccountUid uid = accs[m_accPickerCursor].uid;
            m_accPickerOpen = false;
            m_audio.play(SoundId::Select);
            triggerHapticTick();
            if (DaemonBridge::isQLaunchBuild()) {
                if (m_daemon.launchUserPage(uid)) {
                    app().requestExit();
                }
            } else {
                showToast("User Page requires QLaunch mode", 2.2f);
            }
            return;
        }
    }

    bool touchAct = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        for (int i = 0; i < n; ++i) {
            if (m_accPickerRects[i].contains(tx, ty)) {
                m_accPickerCursor = i;
                touchAct = true;
                break;
            }
        }
    }

    if (in.isDown(nxui::Button::A) || touchAct) {
        triggerHapticTick();
        if (m_accPickerEntry) {
            auto ent = m_accPickerEntry;
            AccountUid chosenUid = accs[m_accPickerCursor].uid;
            m_sys.setActiveAccount(m_accPickerCursor);
            m_accPickerOpen = false;
            m_accPickerEntry.reset();
            launchSelectedEntry(*ent, &chosenUid);
        } else {
            m_sys.setActiveAccount(m_accPickerCursor);
            m_cfg.defaultUserUidHex = accs[m_accPickerCursor].uidHex;
            m_cfg.save();
            m_accPickerOpen = false;
            m_audio.play(SoundId::Select);
            showToast("Active Switch Profile: " + accs[m_accPickerCursor].nickname, 2.4f);
        }
    }
}

void ChrysalisApp::renderAccountPickerModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const auto& accs = m_sys.accounts();
    const int n = std::min(8, static_cast<int>(accs.size()));

    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.68f));

    const float cardW = std::clamp(n * 184.f + 96.f, 540.f, kScreenW - 140.f);
    const nxui::Rect card{(kScreenW - cardW) * 0.5f, 192.f, cardW, 336.f};
    draw::drawShadow(ren, card, 28.f, 0.40f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 1.8f);

    std::string hdr = m_accPickerEntry
        ? ("Select a User  •  " + LibraryManager::displayTitle(*m_accPickerEntry, m_cfg))
        : "Switch Active Nintendo Switch Profile";
    ren.drawText(draw::ellipsize(hdr, m_fonts.heading, card.width - 56.f),
                 {card.x + 28.f, card.y + 24.f}, &m_fonts.heading, pal.textPrimary);

    if (!m_accPickerEntry) {
        std::string modeNote = m_cfg.defaultUserUidHex.empty()
            ? "Launch Mode: Ask Every Time"
            : ("Default Launch Profile: " + m_sys.profileName());
        ren.drawText(modeNote, {card.x + 28.f, card.y + 54.f}, &m_fonts.micro, pal.textSecondary);
    }

    const float gap = 18.f;
    const float slotW = std::min(164.f, (card.width - 56.f - gap * std::max(0, n - 1)) / std::max(1, n));
    const float rowW = n * slotW + std::max(0, n - 1) * gap;
    float x = card.center().x - rowW * 0.5f;
    const float y = card.y + 84.f;
    const float h = 188.f;

    for (auto& r : m_accPickerRects) r = {};
    for (int i = 0; i < n; ++i) {
        const nxui::Rect r{x, y, slotW, h};
        m_accPickerRects[i] = r;
        const bool foc = (i == m_accPickerCursor);
        const bool isActive = (i == m_sys.activeAccountIndex());

        ren.drawRoundedRect(r, foc ? pal.accentMint.withAlpha(0.18f) : pal.cardSubtle, 22.f);
        ren.drawRoundedRectOutline(r, foc ? pal.accentMint : (isActive ? pal.accentMint.withAlpha(0.45f) : pal.cardDivider),
                                   22.f, foc ? 2.6f : 1.2f);

        const float avSz = 92.f;
        const nxui::Rect avR{r.center().x - avSz * 0.5f, r.y + 20.f, avSz, avSz};
        if (accs[i].avatar && accs[i].avatar->valid()) {
            draw::drawTextureCoverRounded(ren, accs[i].avatar.get(), avR, avSz * 0.5f);
        } else {
            ren.drawCircle(avR.center(), avSz * 0.5f, pal.accentMint.withAlpha(0.35f));
            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPerson, avR.center(), nxui::Color::white(), 42.f);
        }
        ren.drawRoundedRectOutline(avR, foc ? pal.accentMint : pal.surfacePillBorder, avSz * 0.5f, foc ? 3.f : 1.5f);

        if (isActive) {
            const nxui::Rect bdg{r.center().x - 32.f, avR.bottom() - 10.f, 64.f, 18.f};
            ren.drawRoundedRect(bdg, pal.accentMint, 9.f);
            nxui::Vec2 bsz = m_fonts.micro.measure("ACTIVE");
            ren.drawText("ACTIVE", {bdg.center().x - bsz.x * 0.5f, bdg.center().y - bsz.y * 0.5f},
                         &m_fonts.micro, nxui::Color::white());
        }

        std::string nm = draw::ellipsize(accs[i].nickname, m_fonts.body, r.width - 18.f);
        nxui::Vec2 nsz = m_fonts.body.measure(nm);
        ren.drawText(nm, {r.center().x - nsz.x * 0.5f, avR.bottom() + 20.f},
                     &m_fonts.body, foc ? pal.accentMint : pal.textPrimary);

        x += slotW + gap;
    }

    const std::string hint = m_accPickerEntry
        ? "A / Tap: Launch Software   •   B: Cancel"
        : (DaemonBridge::isQLaunchBuild()
            ? "A / Tap: Set Active Profile   •   X: Ask Every Launch   •   Y: User Page   •   B: Close"
            : "A / Tap: Set Active Profile   •   X: Ask Every Launch   •   B: Close");
    ren.drawText(draw::ellipsize(hint, m_fonts.micro, card.width - 52.f),
                 {card.x + 28.f, card.bottom() - 30.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// 4. 4-PART ARTWORK STUDIO (HERO / LOGO / COVER / LOCAL SD + WRONG GAME SEARCH)
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::openArtPickerModal(const std::string& key, uint64_t titleId,
                                   const std::string& title, bool isLogo) {
    if (const LibraryEntry* e = m_lib.findByKey(key)) {
        openArtStudioModal(*e, isLogo ? 1 : 0);
        return;
    }
    ArtRequest req{};
    req.key = key;
    req.titleId = titleId;
    req.title = title;
    openArtStudioModal(req, isLogo ? 1 : 0);
}

void ChrysalisApp::openArtStudioModal(const LibraryEntry& entry, int initialTab) {
    openArtStudioModal(ArtRequest::fromEntry(entry), initialTab);
}

void ChrysalisApp::openArtStudioModal(const ArtRequest& req, int initialTab) {
    m_artPickerOpen = true;
    m_artPickerTab = std::clamp(initialTab, 0, 4);
    m_artPickerIsLogo = (m_artPickerTab == 1);
    m_artPickerCursor = 0;
    m_artPickerScroll = 0;
    m_artLocalCursor = 0;
    m_artGameSearchOpen = false;
    m_artGameSearchCursor = 0;
    m_artGameSearchQuery.clear();
    s_artLocalTargetSlot = 0;

    m_artEntry = req;
    m_artKey = req.key;
    m_artPickerKey = req.key;
    m_artPickerTitleId = req.titleId;
    m_artTitle = !req.title.empty() ? req.title : req.englishTitle;
    m_artPickerTitle = m_artTitle;

    // V1-H09 & V1-M30: Cache custom icon flag, override metadata & candidate snapshots!
    m_artHasCustomTileIcon = m_lib.hasCustomIconForKey(m_artKey, m_artEntry.titleId);
    m_artCachedOverrideKey = m_artKey;
    m_artCachedOverrideId = m_sgdb.getGameOverrideId(m_artKey);
    m_artCachedOverrideName = m_sgdb.getGameOverrideName(m_artKey);
    m_artCachedCandVer = ~0ULL;
    m_artCachedCands.clear();
    m_artCachedCandStatus.clear();
    m_artCachedGameSearchVer = 0;
    m_artCachedGameResults.clear();
    m_artCachedGameStatus.clear();

    m_artLocalFiles = scanLocalArtFiles();
    m_sgdb.clearCandidateThumbs();
    if (m_artPickerTab < 4) {
        m_sgdb.fetchCandidates(m_artEntry, tabToAssetType(m_artPickerTab), m_artCachedOverrideId);
    }
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::handleArtPickerInput(const NavDirs& nav) {
    auto& in = app().input();

    auto switchTab = [&](int nextTab) {
        nextTab = std::clamp(nextTab, 0, 4);
        if (nextTab == m_artPickerTab) return;
        m_artPickerTab = nextTab;
        m_artPickerIsLogo = (m_artPickerTab == 1);
        m_artPickerCursor = 0;
        m_artPickerScroll = 0;
        m_artLocalCursor = 0;
        m_artCachedCandVer = ~0ULL;
        m_sgdb.clearCandidateThumbs();
        if (m_artPickerTab == 2) {
            m_artHasCustomTileIcon = m_lib.hasCustomIconForKey(m_artKey, m_artEntry.titleId);
        }
        if (m_artPickerTab < 4) {
            m_sgdb.fetchCandidates(m_artEntry, tabToAssetType(m_artPickerTab), m_artCachedOverrideId);
        } else {
            m_artLocalFiles = scanLocalArtFiles();
        }
        m_audio.play(SoundId::Tab);
    };

    auto openWrongGameSearchOsk = [&]() {
        std::string seed = !m_artGameSearchQuery.empty() ? m_artGameSearchQuery
                         : (!m_artEntry.englishTitle.empty() ? m_artEntry.englishTitle : m_artTitle);
        openKeyboard("Search SteamGridDB Game Name", [this](const std::string& q) {
            if (q.empty()) return;
            m_artGameSearchQuery = q;
            m_artGameSearchOpen = true;
            m_artGameSearchCursor = 0;
            m_artCachedGameSearchVer = 0;
            m_artCachedGameResults.clear();
            m_artCachedGameStatus.clear();
            m_sgdb.startGameSearch(q);
            m_audio.play(SoundId::Select);
        }, false);
        m_kbdText = seed;
    };

    auto closeArtStudio = [&]() {
        m_sgdb.clearCandidateThumbs();
        m_artPickerOpen = false;
        m_artGameSearchOpen = false;
        m_audio.play(SoundId::Back);
    };

    auto reloadArtPreviews = [&]() {
        m_sgdb.clearCandidateThumbs();
        const auto cands = m_sgdb.candidateResults();
        m_artCachedCandVer = ~0ULL;
        if (cands.empty()) {
            m_sgdb.fetchCandidates(m_artEntry, tabToAssetType(m_artPickerTab), m_artCachedOverrideId);
            showToast("Retrying artwork search...", 1.8f);
        } else {
            showToast("Reloading artwork previews...", 1.8f);
        }
        m_audio.play(SoundId::Select);
        triggerHapticTick(0.06f, 12);
    };

    auto clearOverrideAndRefresh = [&]() {
        if (m_artCachedOverrideId <= 0) return;
        m_sgdb.clearGameOverride(m_artKey);
        m_artCachedOverrideId = 0;
        m_artCachedOverrideName.clear();
        m_artCachedCandVer = ~0ULL;
        ++m_heroReloadGen;
        m_heroBlurCacheValid = false;
        m_artPickerCursor = 0;
        m_artPickerScroll = 0;
        m_sgdb.clearCandidateThumbs();
        m_sgdb.forceRefresh(m_artEntry);
        if (m_artPickerTab < 4) {
            m_sgdb.fetchCandidates(m_artEntry, tabToAssetType(m_artPickerTab), 0);
        }
        m_audio.play(SoundId::ToggleOff);
        triggerHapticTick(0.06f, 12);
        showToast("Cleared manual game match — using automatic lookup", 2.4f);
    };

    // ── Sub-modal: "Wrong Game? Search SteamGridDB" results sheet ────────────
    if (m_artGameSearchOpen) {
        if (in.isDown(nxui::Button::B)) {
            m_artGameSearchOpen = false;
            m_audio.play(SoundId::Back);
            return;
        }
        if (in.isDown(nxui::Button::Y)) {
            openWrongGameSearchOsk();
            return;
        }
        if (in.isDown(nxui::Button::ZL)) {
            clearOverrideAndRefresh();
            m_artGameSearchOpen = false;
            return;
        }

        auto results = m_sgdb.gameSearchResults();
        const int n = std::min(8, static_cast<int>(results.size()));
        if (n > 0) {
            m_artGameSearchCursor = std::clamp(m_artGameSearchCursor, 0, n - 1);
            if (nav.up)   { m_artGameSearchCursor = (m_artGameSearchCursor + n - 1) % n; m_audio.play(SoundId::Move); return; }
            if (nav.down) { m_artGameSearchCursor = (m_artGameSearchCursor + 1) % n;     m_audio.play(SoundId::Move); return; }
        }

        bool touchPick = false;
        if (in.touchUp() && in.touchDuration() < 0.35f) {
            const float tx = in.touchX(), ty = in.touchY();
            if (!artGameSearchSheetRect().contains(tx, ty)) {
                m_artGameSearchOpen = false;
                m_audio.play(SoundId::Back);
                return;
            }
            for (int i = 0; i < n; ++i) {
                if (m_artGameRowRects[i].width > 0.f && m_artGameRowRects[i].contains(tx, ty)) {
                    m_artGameSearchCursor = i;
                    touchPick = true;
                    break;
                }
            }
        }

        if ((in.isDown(nxui::Button::A) || touchPick) && n > 0) {
            const auto& chosen = results[m_artGameSearchCursor];
            m_sgdb.setGameOverride(m_artKey, chosen.id, chosen.name);
            m_artCachedOverrideKey = m_artKey;
            m_artCachedOverrideId = chosen.id;
            m_artCachedOverrideName = chosen.name;
            m_artCachedCandVer = ~0ULL;
            ++m_heroReloadGen;
            m_heroBlurCacheValid = false;
            m_artGameSearchOpen = false;
            m_artPickerCursor = 0;
            m_artPickerScroll = 0;
            m_sgdb.clearCandidateThumbs();
            m_sgdb.forceRefresh(m_artEntry);
            if (m_artPickerTab < 4) {
                m_sgdb.fetchCandidates(m_artEntry, tabToAssetType(m_artPickerTab), chosen.id);
            }
            m_audio.play(SoundId::Select);
            triggerHapticTick(0.08f, 14);
            showToast("Matched game to \"" + chosen.name + "\" — refreshing artwork!", 2.6f);
        }
        return;
    }

    // ── Main 5-Part Artwork Studio Input ─────────────────────────────────────
    if (in.isDown(nxui::Button::B)) {
        closeArtStudio();
        return;
    }
    if (in.isDown(nxui::Button::L)) {
        switchTab((m_artPickerTab + 4) % 5);
        return;
    }
    if (in.isDown(nxui::Button::R)) {
        switchTab((m_artPickerTab + 1) % 5);
        return;
    }
    if (in.isDown(nxui::Button::Y)) {
        openWrongGameSearchOsk();
        return;
    }
    if (in.isDown(nxui::Button::ZL) && m_artCachedOverrideId > 0) {
        clearOverrideAndRefresh();
        return;
    }
    if (in.isDown(nxui::Button::X)) {
        if (m_artPickerTab == 0) {
            m_sgdb.clearCandidateThumbs();
            m_artPickerOpen = false;
            openHeroCropEditor(m_artKey, m_artTitle);
            return;
        }
        if (m_artPickerTab == 2 && m_artHasCustomTileIcon) {
            m_lib.clearCustomIconForKey(m_artKey, m_artEntry.titleId);
            m_artHasCustomTileIcon = false;
            m_audio.play(SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            showToast("Restored original game icon!", 2.2f);
            return;
        }
        if (m_artPickerTab == 1 || m_artPickerTab == 2 || m_artPickerTab == 3) {
            reloadArtPreviews();
            return;
        }
    }

    // Touch hit-tests on backdrop dismiss + header controls (tabs, Wrong Game, Clear Override, Hero Crop, Reset Icon, Reload, Local Slot)
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (!artStudioCardRect().contains(tx, ty)) {
            closeArtStudio();
            return;
        }
        for (int t = 0; t < 5; ++t) {
            if (m_artTabRects[t].width > 0.f && m_artTabRects[t].contains(tx, ty)) {
                switchTab(t);
                return;
            }
        }
        if (m_artWrongGameBtnRect.width > 0.f && m_artWrongGameBtnRect.contains(tx, ty)) {
            openWrongGameSearchOsk();
            return;
        }
        if (s_artClearOverrideRect.width > 0.f && s_artClearOverrideRect.contains(tx, ty)) {
            clearOverrideAndRefresh();
            return;
        }
        if (m_artPickerTab == 0 && s_artCropBtnRect.width > 0.f && s_artCropBtnRect.contains(tx, ty)) {
            m_sgdb.clearCandidateThumbs();
            m_artPickerOpen = false;
            openHeroCropEditor(m_artKey, m_artTitle);
            return;
        }
        if (m_artPickerTab == 2 && s_artResetIconBtnRect.width > 0.f && s_artResetIconBtnRect.contains(tx, ty)) {
            m_lib.clearCustomIconForKey(m_artKey, m_artEntry.titleId);
            m_artHasCustomTileIcon = false;
            m_audio.play(SoundId::ToggleOff);
            triggerHapticTick(0.06f, 12);
            showToast("Restored original game icon!", 2.2f);
            return;
        }
        if ((m_artPickerTab == 1 || m_artPickerTab == 2 || m_artPickerTab == 3) &&
            s_artReloadBtnRect.width > 0.f && s_artReloadBtnRect.contains(tx, ty)) {
            reloadArtPreviews();
            return;
        }
        if (m_artPickerTab == 4) {
            for (int s = 0; s < 4; ++s) {
                if (s_artLocalSlotRects[s].width > 0.f && s_artLocalSlotRects[s].contains(tx, ty)) {
                    s_artLocalTargetSlot = s;
                    m_audio.play(SoundId::Tab);
                    return;
                }
            }
        }
    }

    // ── Tab 4: Local SD Custom Artwork Picker ────────────────────────────────
    if (m_artPickerTab == 4) {
        if (nav.left) {
            s_artLocalTargetSlot = (s_artLocalTargetSlot + 3) % 4;
            m_audio.play(SoundId::Tab);
            return;
        }
        if (nav.right || in.isDown(nxui::Button::X)) {
            s_artLocalTargetSlot = (s_artLocalTargetSlot + 1) % 4;
            m_audio.play(SoundId::Tab);
            return;
        }

        const int n = static_cast<int>(m_artLocalFiles.size());
        if (n == 0) return;
        m_artLocalCursor = std::clamp(m_artLocalCursor, 0, n - 1);
        if (nav.up)   { m_artLocalCursor = (m_artLocalCursor + n - 1) % n; m_audio.play(SoundId::Move); return; }
        if (nav.down) { m_artLocalCursor = (m_artLocalCursor + 1) % n;     m_audio.play(SoundId::Move); return; }

        bool touchAct = false;
        if (in.touchUp() && in.touchDuration() < 0.35f) {
            const float tx = in.touchX(), ty = in.touchY();
            constexpr int kVisRows = 7;
            const int startRow = std::clamp(m_artPickerScroll, 0, std::max(0, n - kVisRows));
            for (int vis = 0; vis < kVisRows && (startRow + vis) < n; ++vis) {
                if (m_artPickerRects[vis].width > 0.f && m_artPickerRects[vis].contains(tx, ty)) {
                    m_artLocalCursor = startRow + vis;
                    touchAct = true;
                    break;
                }
            }
        }

        if (in.isDown(nxui::Button::A) || touchAct) {
            const std::string& srcPath = m_artLocalFiles[m_artLocalCursor];
            std::string ext = toLowerAsciiModal(fs::path(srcPath).extension().string());
            if (ext.empty() || ext == ".img") ext = ".png";
            const char* slotPrefix = (s_artLocalTargetSlot == 1) ? "logo"
                                   : (s_artLocalTargetSlot == 2) ? "icon"
                                   : (s_artLocalTargetSlot == 3) ? "cover" : "hero";
            const std::string dstDir = std::string(Config::kCustomArtDir) + "/" + sanitizeKeyModal(m_artKey);
            const std::string dstPath = dstDir + "/" + slotPrefix + ext;

            if (copyFileAtomicModal(srcPath, dstPath)) {
                std::error_code ec;
                for (const char* altExt : {".img", ".png", ".jpg", ".jpeg", ".webp"}) {
                    const std::string cand = dstDir + "/" + slotPrefix + altExt;
                    if (cand != dstPath) fs::remove(cand, ec);
                }
                switchu::commitSdCard("art_studio_local");
                if (s_artLocalTargetSlot == 2) {
                    m_lib.reloadIconForKey(m_artKey);
                    m_artHasCustomTileIcon = true;
                } else {
                    // V1-H07: Only invalidate the targeted slot instead of wiping all local art slots!
                    m_sgdb.clearLocalCacheSlot(m_artKey, tabToAssetType(s_artLocalTargetSlot));
                    ++m_heroReloadGen;
                    m_heroBlurCacheValid = false;
                    m_lastArtKey.clear();
                    m_sgdb.setFocused(m_artEntry);
                    if (s_artLocalTargetSlot == 3) {
                        m_sgdb.requestCover(m_artEntry);
                    }
                }
                m_sgdb.clearCandidateThumbs();
                m_artPickerOpen = false;
                m_audio.play(SoundId::Select);
                triggerHapticTick(0.08f, 14);
                showToast(std::string("Applied local ") + assetTypeName(tabToAssetType(s_artLocalTargetSlot)) +
                              " from microSD!", 2.4f);
            } else {
                showToast("Failed to copy local image to custom_art/", 2.6f);
                m_audio.play(SoundId::Back);
            }
        }
        return;
    }

    // ── Tabs 0..3: SGDB / Zero-Key Candidates Grid (Hero / Logo / Tile Cover / Box Art)
    auto cands = m_sgdb.candidateResults();
    const int n = std::min(24, static_cast<int>(cands.size()));
    if (n == 0) return;

    const int kCols = (m_artPickerTab == 2 || m_artPickerTab == 3) ? 4 : 3;
    constexpr int kVisRows = 2;
    m_artPickerCursor = std::clamp(m_artPickerCursor, 0, n - 1);

    if (nav.left  && m_artPickerCursor > 0)          { --m_artPickerCursor; m_audio.play(SoundId::Move); return; }
    if (nav.right && m_artPickerCursor + 1 < n)      { ++m_artPickerCursor; m_audio.play(SoundId::Move); return; }
    if (nav.up    && m_artPickerCursor - kCols >= 0) { m_artPickerCursor -= kCols; m_audio.play(SoundId::Move); return; }
    if (nav.down  && m_artPickerCursor + kCols < n)  { m_artPickerCursor += kCols; m_audio.play(SoundId::Move); return; }

    bool touchAct = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        const int maxVisCells = std::min(12, kCols * kVisRows);
        for (int vis = 0; vis < maxVisCells; ++vis) {
            int idx = m_artPickerScroll * kCols + vis;
            if (idx < n && m_artPickerRects[vis].width > 0.f && m_artPickerRects[vis].contains(tx, ty)) {
                m_artPickerCursor = idx;
                touchAct = true;
                break;
            }
        }
    }

    if ((in.isDown(nxui::Button::A) || touchAct) && !m_sgdb.isApplyingCandidate()) {
        const auto& picked = cands[m_artPickerCursor];
        const ArtAssetType type = tabToAssetType(m_artPickerTab);
        m_sgdb.applyCandidateAsync(m_artEntry, picked.url, type);
        ++m_heroReloadGen;
        m_heroBlurCacheValid = false;
        m_sgdb.clearCandidateThumbs();
        m_artPickerOpen = false;
        triggerHapticTick(0.08f, 14);
        m_audio.play(SoundId::Select);
        showToast(std::string("Downloading & applying new ") + assetTypeName(type) + "...", 2.4f);
    }
}

void ChrysalisApp::renderArtPickerModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.74f));

    const nxui::Rect card = artStudioCardRect();
    draw::drawShadow(ren, card, 28.f, 0.44f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 1.8f);

    // Header: Artwork Studio Title + "Wrong Game? Search SGDB" Button
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPalette,
                            {card.x + 36.f, card.y + 34.f}, pal.accentMint, 24.f);
    std::string hdr = "Artwork Studio  •  " + m_artTitle;
    ren.drawText(draw::ellipsize(hdr, m_fonts.heading, card.width - 370.f),
                 {card.x + 58.f, card.y + 20.f}, &m_fonts.heading, pal.textPrimary);

    // Top-right [Y] Wrong Game? Search button
    m_artWrongGameBtnRect = {card.right() - 278.f, card.y + 16.f, 252.f, 36.f};
    ren.drawRoundedRect(m_artWrongGameBtnRect, pal.accentMint.withAlpha(0.16f), 18.f);
    ren.drawRoundedRectOutline(m_artWrongGameBtnRect, pal.accentMint.withAlpha(0.75f), 18.f, 1.4f);
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSearch,
                            {m_artWrongGameBtnRect.x + 20.f, m_artWrongGameBtnRect.center().y},
                            pal.accentMint, 18.f);
    ren.drawText("Y  Wrong Game? Search",
                 {m_artWrongGameBtnRect.x + 36.f, m_artWrongGameBtnRect.center().y - 8.f},
                 &m_fonts.small, pal.textPrimary);

    // 5-Part Tab Bar (Hero / Logo / Tile Cover / Box Art / Local SD) + Context Shortcut
    static constexpr const char* kTabNames[5] = {"Hero", "Logo", "Tile Cover", "Box Art", "Local SD"};
    static constexpr float kTabWidths[5] = {112.f, 112.f, 142.f, 126.f, 130.f};
    static constexpr uint32_t kTabGlyphs[5] = {
        draw::icon::kHeroView, draw::icon::kSparkle, draw::icon::kPalette, draw::icon::kApps, draw::icon::kSdStorage
    };
    float tx = card.x + 24.f;
    const float tabY = card.y + 62.f;
    for (int t = 0; t < 5; ++t) {
        const float tw = kTabWidths[t];
        const nxui::Rect tr{tx, tabY, tw, 36.f};
        m_artTabRects[t] = tr;
        const bool act = (t == m_artPickerTab);
        ren.drawRoundedRect(tr, act ? pal.accentMint : pal.cardSubtle, 18.f);
        if (!act) ren.drawRoundedRectOutline(tr, pal.cardDivider, 18.f, 1.f);
        draw::drawGlyphCentered(ren, m_fonts.icons, kTabGlyphs[t],
                                {tr.x + 20.f, tr.center().y},
                                act ? nxui::Color::white() : pal.textSecondary, 17.f);
        ren.drawText(kTabNames[t], {tr.x + 36.f, tr.center().y - 8.f},
                     &m_fonts.small, act ? nxui::Color::white() : pal.textPrimary);
        tx += tw + 8.f;
    }

    s_artCropBtnRect = {};
    s_artReloadBtnRect = {};
    s_artResetIconBtnRect = {};
    // V1-H09: Use cached m_artHasCustomTileIcon (zero per-frame SD stat() calls!)
    const bool hasCustomTileIcon = (m_artPickerTab == 2) && m_artHasCustomTileIcon;
    if (m_artPickerTab == 0) {
        s_artCropBtnRect = {card.right() - 210.f, tabY, 184.f, 36.f};
        ren.drawRoundedRect(s_artCropBtnRect, pal.badgeTime.withAlpha(0.18f), 18.f);
        ren.drawRoundedRectOutline(s_artCropBtnRect, pal.badgeTime.withAlpha(0.8f), 18.f, 1.3f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kCrop,
                                {s_artCropBtnRect.x + 20.f, s_artCropBtnRect.center().y},
                                pal.badgeTime, 18.f);
        ren.drawText("X  Crop / Zoom", {s_artCropBtnRect.x + 38.f, s_artCropBtnRect.center().y - 8.f},
                     &m_fonts.small, pal.textPrimary);
    } else if (hasCustomTileIcon) {
        s_artResetIconBtnRect = {card.right() - 210.f, tabY, 184.f, 36.f};
        const nxui::Color coral(0xF25C68FFu);
        ren.drawRoundedRect(s_artResetIconBtnRect, coral.withAlpha(0.16f), 18.f);
        ren.drawRoundedRectOutline(s_artResetIconBtnRect, coral.withAlpha(0.82f), 18.f, 1.3f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kRefresh,
                                {s_artResetIconBtnRect.x + 20.f, s_artResetIconBtnRect.center().y},
                                coral, 18.f);
        ren.drawText("X  Reset Icon", {s_artResetIconBtnRect.x + 38.f, s_artResetIconBtnRect.center().y - 8.f},
                     &m_fonts.small, pal.textPrimary);
    } else if (m_artPickerTab == 1 || m_artPickerTab == 2 || m_artPickerTab == 3) {
        s_artReloadBtnRect = {card.right() - 224.f, tabY, 198.f, 36.f};
        ren.drawRoundedRect(s_artReloadBtnRect, pal.accentMint.withAlpha(0.16f), 18.f);
        ren.drawRoundedRectOutline(s_artReloadBtnRect, pal.accentMint.withAlpha(0.75f), 18.f, 1.3f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kRefresh,
                                {s_artReloadBtnRect.x + 20.f, s_artReloadBtnRect.center().y},
                                pal.accentMint, 18.f);
        ren.drawText("X  Reload Previews", {s_artReloadBtnRect.x + 38.f, s_artReloadBtnRect.center().y - 8.f},
                     &m_fonts.small, pal.textPrimary);
    }

    // Refresh cached candidate results & status only when candidateVersion() changes (V1-M30)
    const uint64_t curCandVer = m_sgdb.candidateVersion();
    if (m_artPickerTab < 4 && curCandVer != m_artCachedCandVer) {
        m_artCachedCandVer = curCandVer;
        m_artCachedCands = m_sgdb.candidateResults();
        m_artCachedCandStatus = m_sgdb.candidateStatus();
    }
    if (m_artCachedOverrideKey != m_artKey) {
        m_artCachedOverrideKey = m_artKey;
        m_artCachedOverrideId = m_sgdb.getGameOverrideId(m_artKey);
        m_artCachedOverrideName = m_sgdb.getGameOverrideName(m_artKey);
    }

    // Status / Override / Auth-Error Strip
    s_artClearOverrideRect = {};
    const float statusY = card.y + 106.f;
    const int ovId = m_artCachedOverrideId;
    const std::string& ovName = m_artCachedOverrideName;
    if (m_sgdb.hasAuthError()) {
        const nxui::Rect errBar{card.x + 24.f, statusY, card.width - 48.f, 26.f};
        ren.drawRoundedRect(errBar, nxui::Color(0xF25C6828u), 13.f);
        ren.drawRoundedRectOutline(errBar, nxui::Color(0xF25C68CCu), 13.f, 1.f);
        ren.drawText("SteamGridDB API key rejected (HTTP 401) — update key in Settings or QR Companion",
                     {errBar.x + 14.f, errBar.y + 5.f}, &m_fonts.micro, nxui::Color(0xF25C68FFu));
    } else if (ovId > 0) {
        std::string ovTxt = "Matched: " + (ovName.empty() ? ("SGDB #" + std::to_string(ovId)) : ovName) +
                            "  •  ZL Reset";
        nxui::Vec2 osz = m_fonts.micro.measure(ovTxt);
        const float maxOvW = (m_artPickerTab < 4) ? (card.width * 0.46f) : (card.width - 48.f);
        s_artClearOverrideRect = {card.x + 24.f, statusY, std::min(maxOvW, osz.x + 28.f), 26.f};
        ren.drawRoundedRect(s_artClearOverrideRect, pal.accentMint.withAlpha(0.18f), 13.f);
        ren.drawRoundedRectOutline(s_artClearOverrideRect, pal.accentMint, 13.f, 1.f);
        ren.drawText(draw::ellipsize(ovTxt, m_fonts.micro, s_artClearOverrideRect.width - 20.f),
                     {s_artClearOverrideRect.x + 12.f, s_artClearOverrideRect.y + 5.f},
                     &m_fonts.micro, pal.accentMint);
        if (m_artPickerTab < 4) {
            const std::string& st = m_artCachedCandStatus;
            if (!st.empty()) {
                const float stX = s_artClearOverrideRect.right() + 14.f;
                const float stMaxW = card.right() - 28.f - stX;
                if (stMaxW > 80.f) {
                    ren.drawText(draw::ellipsize(st, m_fonts.micro, stMaxW),
                                 {stX, statusY + 5.f}, &m_fonts.micro, pal.textSecondary);
                }
            }
        }
    } else if (m_artPickerTab < 4) {
        std::string st = m_artCachedCandStatus;
        if (m_artPickerTab == 2 && !st.empty()) {
            st += "   •   Replaces the square HOME tile icon on all layouts";
        }
        if (m_cfg.sgdbApiKey.empty() && m_cfg.zeroKeyArtFallback) {
            if (!st.empty()) st += "   •   ";
            st += "Zero-Key Fallback Active (add free SGDB key in Settings for full catalog)";
        }
        if (!st.empty()) {
            ren.drawText(draw::ellipsize(st, m_fonts.micro, card.width - 56.f),
                         {card.x + 26.f, statusY + 5.f}, &m_fonts.micro, pal.textSecondary);
        }
    } else {
        ren.drawText("Pick any PNG / JPG / WebP from custom_art/ or wallpapers/ and choose destination slot below",
                     {card.x + 26.f, statusY + 5.f}, &m_fonts.micro, pal.textSecondary);
    }

    ren.drawRect({card.x + 24.f, card.y + 138.f, card.width - 48.f, 1.f}, pal.cardDivider);

    for (auto& r : m_artPickerRects) r = {};
    for (auto& r : s_artLocalSlotRects) r = {};

    const nxui::Rect body{card.x + 24.f, card.y + 148.f, card.width - 48.f, card.height - 190.f};

    if (m_artPickerTab == 4) {
        // ── Tab 4: Local SD File Browser ─────────────────────────────────────
        ren.drawText("Apply selected image as:", {body.x + 4.f, body.y + 6.f}, &m_fonts.small, pal.textSecondary);
        static constexpr const char* kSlotNames[4] = {"Hero Backdrop", "Clear Logo", "Tile Cover", "Box Art"};
        float sx = body.x + 196.f;
        for (int s = 0; s < 4; ++s) {
            const nxui::Rect sr{sx, body.y, 138.f, 30.f};
            s_artLocalSlotRects[s] = sr;
            const bool act = (s == s_artLocalTargetSlot);
            ren.drawRoundedRect(sr, act ? pal.accentMint : pal.cardSubtle, 15.f);
            if (!act) ren.drawRoundedRectOutline(sr, pal.cardDivider, 15.f, 1.f);
            nxui::Vec2 sz = m_fonts.micro.measure(kSlotNames[s]);
            ren.drawText(kSlotNames[s], {sr.center().x - sz.x * 0.5f, sr.center().y - sz.y * 0.5f - 0.5f},
                         &m_fonts.micro, act ? nxui::Color::white() : pal.textPrimary);
            sx += 148.f;
        }

        const int n = static_cast<int>(m_artLocalFiles.size());
        if (n == 0) {
            draw::drawEmptyStateCard(ren, m_fonts.body, m_theme,
                                     {body.x + 80.f, body.y + 64.f, body.width - 160.f, 290.f},
                                     "No Local Artwork Found on microSD",
                                     "Drop PNG / JPG / WebP images in sdmc:/switch/ChrysalisNX/custom_art/ or upload directly from your phone via QR Companion!",
                                     "L / R to browse SteamGridDB or Zero-Key art");
        } else {
            constexpr int kVisRows = 7;
            m_artLocalCursor = std::clamp(m_artLocalCursor, 0, n - 1);
            if (m_artLocalCursor < m_artPickerScroll) m_artPickerScroll = m_artLocalCursor;
            if (m_artLocalCursor >= m_artPickerScroll + kVisRows) m_artPickerScroll = m_artLocalCursor - kVisRows + 1;
            m_artPickerScroll = std::clamp(m_artPickerScroll, 0, std::max(0, n - kVisRows));

            const float listTop = body.y + 42.f;
            const float rowH = 54.f;
            const float listW = body.width - (n > kVisRows ? 18.f : 0.f);
            for (int vis = 0; vis < kVisRows; ++vis) {
                int idx = m_artPickerScroll + vis;
                if (idx >= n) break;
                const nxui::Rect rr{body.x, listTop + vis * rowH, listW, rowH - 6.f};
                m_artPickerRects[vis] = rr;
                const bool foc = (idx == m_artLocalCursor);

                ren.drawRoundedRect(rr, foc ? pal.accentMint.withAlpha(0.18f) : pal.cardSubtle, 14.f);
                if (foc) ren.drawRoundedRectOutline(rr, pal.accentMint, 14.f, 2.f);
                else ren.drawRoundedRectOutline(rr, pal.cardDivider, 14.f, 0.9f);

                draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kHeroView,
                                        {rr.x + 26.f, rr.center().y},
                                        foc ? pal.accentMint : pal.textSecondary, 21.f);
                std::string label = shortLocalArtLabel(m_artLocalFiles[idx]);
                ren.drawText(draw::ellipsize(label, m_fonts.body, rr.width - 170.f),
                             {rr.x + 52.f, rr.center().y - 9.f}, &m_fonts.body, pal.textPrimary);

                std::string tag = std::string("Apply as ") + assetTypeName(tabToAssetType(s_artLocalTargetSlot));
                nxui::Vec2 tsz = m_fonts.micro.measure(tag);
                ren.drawText(tag, {rr.right() - tsz.x - 16.f, rr.center().y - tsz.y * 0.5f},
                             &m_fonts.micro, foc ? pal.accentMint : pal.textMuted);
            }
            if (n > kVisRows) {
                const float scrollFrac = static_cast<float>(m_artPickerScroll) /
                                         static_cast<float>(std::max(1, n - kVisRows));
                const float visFrac = static_cast<float>(kVisRows) / static_cast<float>(n);
                draw::drawScrollbar(ren, m_theme,
                                    {body.right() - 8.f, listTop, 6.f, kVisRows * rowH - 6.f},
                                    scrollFrac, visFrac);
            }
        }
    } else {
        // ── Tabs 0..3: Candidate Thumbnail Grid (uses cached m_artCachedCands!) ──
        const auto& cands = m_artCachedCands;
        const int n = std::min(24, static_cast<int>(cands.size()));
        if (n == 0) {
            const bool loading = m_sgdb.candidateSearchLoading();
            draw::drawEmptyStateCard(ren, m_fonts.body, m_theme,
                                     {body.x + 110.f, body.y + 70.f, body.width - 220.f, 280.f},
                                     loading ? "Searching Artwork Catalog..." : "No Candidates Found",
                                     loading ? "Fetching ranked artwork from SteamGridDB & Zero-Key mirrors"
                                             : "Try pressing Y (Wrong Game? Search) with a shorter title, or pick a local image in the Local SD tab.",
                                     loading ? nullptr : "Y  Search Another Title");
        } else {
            const int kCols = (m_artPickerTab == 2 || m_artPickerTab == 3) ? 4 : 3;
            constexpr int kVisRows = 2;
            const int totalRows = (n + kCols - 1) / kCols;
            m_artPickerCursor = std::clamp(m_artPickerCursor, 0, n - 1);
            const int curRow = m_artPickerCursor / kCols;
            if (curRow < m_artPickerScroll) m_artPickerScroll = curRow;
            if (curRow >= m_artPickerScroll + kVisRows) m_artPickerScroll = curRow - kVisRows + 1;
            m_artPickerScroll = std::clamp(m_artPickerScroll, 0, std::max(0, totalRows - kVisRows));

            // HeliumNX-exact wanted preview list: visible rows -> 1 row below -> 1 row above.
            // Only push when scroll/tab/candidates change (or every 2s for 6s failed retries),
            // instead of allocating & locking m_candMutex 60x/sec every render frame!
            static uint64_t    s_lastWantedCandVer  = ~0ULL;
            static int         s_lastWantedTab      = -1;
            static int         s_lastWantedScroll   = -1;
            static int         s_lastWantedCount    = -1;
            static std::string s_lastWantedKey;
            static float       s_lastWantedPushTime = -10.f;
            if (s_lastWantedCandVer != curCandVer ||
                s_lastWantedTab != m_artPickerTab ||
                s_lastWantedScroll != m_artPickerScroll ||
                s_lastWantedCount != n ||
                s_lastWantedKey != m_artEntry.key ||
                (m_time - s_lastWantedPushTime) >= 2.0f) {
                s_lastWantedCandVer  = curCandVer;
                s_lastWantedTab      = m_artPickerTab;
                s_lastWantedScroll   = m_artPickerScroll;
                s_lastWantedCount    = n;
                s_lastWantedKey      = m_artEntry.key;
                s_lastWantedPushTime = m_time;

                std::vector<std::pair<std::string, std::string>> wanted;
                wanted.reserve(static_cast<size_t>((kVisRows + 2) * kCols));
                auto pushWantedRow = [&](int row) {
                    if (row < 0 || row >= totalRows) return;
                    for (int c = 0; c < kCols; ++c) {
                        const int idx = row * kCols + c;
                        if (idx >= n) break;
                        const std::string& thumb = !cands[idx].thumbUrl.empty() ? cands[idx].thumbUrl : cands[idx].url;
                        if (!thumb.empty()) {
                            wanted.emplace_back(thumb, cands[idx].url);
                        }
                    }
                };
                const int visEnd = std::min(totalRows, m_artPickerScroll + kVisRows);
                for (int r = m_artPickerScroll; r < visEnd; ++r) {
                    pushWantedRow(r);
                }
                pushWantedRow(m_artPickerScroll + kVisRows);
                pushWantedRow(m_artPickerScroll - 1);
                m_sgdb.setWantedCandidateThumbs(wanted);
            }

            const float gapX = 16.f, gapY = 16.f;
            const float gridW = body.width - (totalRows > kVisRows ? 16.f : 0.f);
            const float cellW = (gridW - gapX * static_cast<float>(kCols - 1)) / static_cast<float>(kCols);
            const float cellH = (body.height - gapY) / static_cast<float>(kVisRows);

            for (int r = 0; r < kVisRows; ++r) {
                for (int c = 0; c < kCols; ++c) {
                    const int vis = r * kCols + c;
                    const int idx = (m_artPickerScroll + r) * kCols + c;
                    if (idx >= n) break;
                    const nxui::Rect rr{body.x + c * (cellW + gapX),
                                        body.y + r * (cellH + gapY), cellW, cellH};
                    if (vis < 12) m_artPickerRects[vis] = rr;
                    const bool foc = (idx == m_artPickerCursor);

                    ren.drawRoundedRect(rr, pal.isDark ? nxui::Color(0x161922FFu) : nxui::Color(0xE8ECF4FFu), 16.f);
                    const nxui::Rect previewRect{rr.x + 4.f, rr.y + 4.f, rr.width - 8.f, rr.height - 34.f};
                    const std::string& thumb = !cands[idx].thumbUrl.empty() ? cands[idx].thumbUrl : cands[idx].url;
                    const nxui::Texture* tex = m_sgdb.getCandidateThumbTexture(thumb, cands[idx].url);
                    if (tex && tex->valid()) {
                        if (m_artPickerTab == 1) {
                            draw::drawTextureContain(ren, tex, previewRect.shrunk(8.f), false);
                        } else if (m_artPickerTab == 2) {
                            // Preview replacement Tile Covers as crisp centered square Switch tiles!
                            const float sq = std::min(previewRect.width - 10.f, previewRect.height - 6.f);
                            const nxui::Rect sqRect{previewRect.center().x - sq * 0.5f,
                                                    previewRect.center().y - sq * 0.5f, sq, sq};
                            draw::drawShadow(ren, sqRect, 14.f, 0.25f);
                            draw::drawTextureCoverRounded(ren, tex, sqRect, 14.f);
                        } else {
                            draw::drawTextureCoverRounded(ren, tex, previewRect, 12.f);
                        }
                    } else {
                        const std::string err = m_sgdb.candidateThumbError(thumb);
                        if (!err.empty()) {
                            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kWarning,
                                                    {previewRect.center().x, previewRect.center().y - 24.f},
                                                    pal.badgeTrophy.withAlpha(0.82f), 28.f);
                            const std::string errTxt = draw::ellipsize(err, m_fonts.small, previewRect.width - 20.f);
                            const nxui::Vec2 esz = m_fonts.small.measure(errTxt);
                            ren.drawText(errTxt,
                                         {previewRect.center().x - esz.x * 0.5f, previewRect.center().y - 2.f},
                                         &m_fonts.small, pal.textPrimary.withAlpha(0.88f));
                            const char* retryHint = (m_artPickerTab == 0) ? "Auto-retry..." : "Press X to retry";
                            const std::string hintTxt = draw::ellipsize(retryHint, m_fonts.micro, previewRect.width - 20.f);
                            const nxui::Vec2 hsz = m_fonts.micro.measure(hintTxt);
                            ren.drawText(hintTxt,
                                         {previewRect.center().x - hsz.x * 0.5f, previewRect.center().y + 20.f},
                                         &m_fonts.micro, pal.textMuted.withAlpha(0.85f));
                        } else if (m_sgdb.hasPendingThumbs() || !thumb.empty()) {
                            const float pulse = 0.42f + 0.36f * (0.5f + 0.5f * std::sin(m_time * 4.5f + static_cast<float>(vis) * 0.65f));
                            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kHeroView,
                                                    {previewRect.center().x, previewRect.center().y - 12.f},
                                                    pal.accentMint.withAlpha(pulse), 30.f);
                            const char* loadTxt = "Loading...";
                            const nxui::Vec2 lsz = m_fonts.micro.measure(loadTxt);
                            ren.drawText(loadTxt, {previewRect.center().x - lsz.x * 0.5f, previewRect.center().y + 10.f},
                                         &m_fonts.micro, pal.textMuted.withAlpha(0.55f + 0.35f * pulse));
                        } else {
                            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kWarning,
                                                    {previewRect.center().x, previewRect.center().y - 14.f},
                                                    pal.textMuted.withAlpha(0.80f), 28.f);
                            const char* noPreview = "No preview";
                            const nxui::Vec2 nsz = m_fonts.micro.measure(noPreview);
                            ren.drawText(noPreview, {previewRect.center().x - nsz.x * 0.5f, previewRect.center().y + 10.f},
                                         &m_fonts.micro, pal.textMuted);
                        }
                    }

                    // Bottom metadata pill tucked cleanly below previewRect (zero image overlap)
                    char metaBuf[96]{};
                    if (cands[idx].score > 0 && !cands[idx].author.empty()) {
                        std::snprintf(metaBuf, sizeof(metaBuf), "%dx%d  •  +%d  •  %s",
                                      cands[idx].width, cands[idx].height, cands[idx].score, cands[idx].author.c_str());
                    } else if (cands[idx].score > 0) {
                        std::snprintf(metaBuf, sizeof(metaBuf), "%dx%d  •  +%d  •  %s",
                                      cands[idx].width, cands[idx].height, cands[idx].score, cands[idx].style.c_str());
                    } else if (!cands[idx].author.empty()) {
                        std::snprintf(metaBuf, sizeof(metaBuf), "%dx%d  •  %s",
                                      cands[idx].width, cands[idx].height, cands[idx].author.c_str());
                    } else {
                        std::snprintf(metaBuf, sizeof(metaBuf), "%dx%d  %s",
                                      cands[idx].width, cands[idx].height, cands[idx].style.c_str());
                    }
                    const nxui::Rect cap{rr.x + 6.f, rr.bottom() - 26.f, rr.width - 12.f, 22.f};
                    ren.drawRoundedRect(cap, nxui::Color(0x10131CD8u), 11.f);
                    ren.drawText(draw::ellipsize(metaBuf, m_fonts.micro, cap.width - 14.f),
                                 {cap.x + 8.f, cap.y + 4.f}, &m_fonts.micro, nxui::Color::white());

                    if (foc) {
                        draw::drawMintGlowRing(ren, rr, 16.f, m_time, pal);
                    } else {
                        ren.drawRoundedRectOutline(rr, pal.cardDivider, 16.f, 1.f);
                    }
                }
            }

            if (totalRows > kVisRows) {
                const float scrollFrac = static_cast<float>(m_artPickerScroll) /
                                         static_cast<float>(std::max(1, totalRows - kVisRows));
                const float visFrac = static_cast<float>(kVisRows) / static_cast<float>(totalRows);
                draw::drawScrollbar(ren, m_theme,
                                    {body.right() - 8.f, body.y, 6.f, body.height},
                                    scrollFrac, visFrac);
            }
        }
    }

    const std::string foot = (m_artPickerTab == 4)
        ? "Up/Down: Choose File   •   Left/Right/X: Target Slot   •   A/Tap: Apply   •   L/R: Tabs   •   B: Close"
        : (m_artPickerTab == 0)
            ? "D-Pad: Browse   •   A/Tap: Apply   •   X: Crop Hero   •   Y: Wrong Game?   •   L/R: Tabs   •   B: Close"
            : hasCustomTileIcon
                ? "D-Pad: Browse   •   A/Tap: Apply Tile Cover   •   X: Reset Icon   •   Y: Wrong Game?   •   L/R: Tabs   •   B: Close"
                : "D-Pad: Browse   •   A/Tap: Apply   •   X: Reload Previews   •   Y: Wrong Game?   •   L/R: Tabs   •   B: Close";
    ren.drawText(draw::ellipsize(foot, m_fonts.micro, card.width - 52.f),
                 {card.x + 26.f, card.bottom() - 28.f}, &m_fonts.micro, pal.textMuted);

    // ── Sub-overlay: "Wrong Game? Search SteamGridDB" results sheet ──────────
    if (m_artGameSearchOpen) {
        const bool searching = m_sgdb.isSearchingGames();
        if (searching || m_artCachedGameSearchVer == 0) {
            m_artCachedGameResults = m_sgdb.gameSearchResults();
            m_artCachedGameStatus = m_sgdb.gameSearchStatus();
            m_artCachedGameSearchVer = searching ? 0 : 1;
        }
        ren.drawRect(card, nxui::Color(0.f, 0.f, 0.f, 0.56f));
        const nxui::Rect sheet = artGameSearchSheetRect();
        draw::drawShadow(ren, sheet, 24.f, 0.48f);
        ren.drawRoundedRect(sheet, pal.cardBg, 24.f);
        ren.drawRoundedRectOutline(sheet, pal.accentMint, 24.f, 2.0f);

        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSearch,
                                {sheet.x + 34.f, sheet.y + 34.f}, pal.accentMint, 24.f);
        ren.drawText("SteamGridDB Game Search", {sheet.x + 56.f, sheet.y + 18.f}, &m_fonts.heading, pal.textPrimary);
        std::string qSub = "Query: \"" + m_artGameSearchQuery + "\"";
        if (!m_artCachedGameStatus.empty()) qSub += "   •   " + m_artCachedGameStatus;
        ren.drawText(draw::ellipsize(qSub, m_fonts.micro, sheet.width - 80.f),
                     {sheet.x + 56.f, sheet.y + 46.f}, &m_fonts.micro, pal.textSecondary);
        ren.drawRect({sheet.x + 20.f, sheet.y + 72.f, sheet.width - 40.f, 1.f}, pal.cardDivider);

        for (auto& r : m_artGameRowRects) r = {};
        const auto& results = m_artCachedGameResults;
        const int n = std::min(8, static_cast<int>(results.size()));
        if (n == 0) {
            draw::drawEmptyStateCard(ren, m_fonts.body, m_theme,
                                     {sheet.x + 48.f, sheet.y + 116.f, sheet.width - 96.f, 280.f},
                                     searching ? "Searching SteamGridDB..." : "No Matching Games",
                                     searching ? "Querying SteamGridDB autocomplete index..."
                                               : "Press Y to try a different title or shorter keyword.",
                                     searching ? nullptr : "Y  Search Again");
        } else {
            m_artGameSearchCursor = std::clamp(m_artGameSearchCursor, 0, n - 1);
            float ry = sheet.y + 84.f;
            constexpr float rowH = 50.f;
            for (int i = 0; i < n; ++i) {
                const nxui::Rect rr{sheet.x + 22.f, ry, sheet.width - 44.f, rowH - 6.f};
                m_artGameRowRects[i] = rr;
                const bool foc = (i == m_artGameSearchCursor);
                ren.drawRoundedRect(rr, foc ? pal.accentMint.withAlpha(0.18f) : pal.cardSubtle, 14.f);
                if (foc) ren.drawRoundedRectOutline(rr, pal.accentMint, 14.f, 2.0f);

                std::string label = results[i].name;
                if (results[i].year > 0) label += " (" + std::to_string(results[i].year) + ")";
                ren.drawText(draw::ellipsize(label, m_fonts.body, rr.width - 140.f),
                             {rr.x + 16.f, rr.center().y - 9.f}, &m_fonts.body, pal.textPrimary);

                if (results[i].verified) {
                    const nxui::Rect vPill{rr.right() - 96.f, rr.center().y - 11.f, 82.f, 22.f};
                    ren.drawRoundedRect(vPill, pal.accentMint.withAlpha(0.22f), 11.f);
                    ren.drawRoundedRectOutline(vPill, pal.accentMint, 11.f, 1.f);
                    nxui::Vec2 vsz = m_fonts.micro.measure("VERIFIED");
                    ren.drawText("VERIFIED",
                                 {vPill.center().x - vsz.x * 0.5f, vPill.center().y - vsz.y * 0.5f - 0.5f},
                                 &m_fonts.micro, pal.accentMint);
                }
                ry += rowH;
            }
        }
        ren.drawText("A / Tap: Use This Game & Refresh Art   •   Y: Search Again   •   B: Back",
                     {sheet.x + 24.f, sheet.bottom() - 28.f}, &m_fonts.micro, pal.textMuted);
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// 5. LIVE HERO CROP / PAN / ZOOM / DIM EDITOR MODAL
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::openHeroCropEditor(const std::string& key, const std::string& title) {
    m_heroCropOpen = true;
    m_heroCropKey = key;
    m_heroCropTitle = title;
    auto it = m_cfg.heroCrops.find(key);
    m_heroCropDraft = (it != m_cfg.heroCrops.end()) ? it->second : HeroCrop{};
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::handleHeroCropInput(const NavDirs& nav, float dt) {
    auto& in = app().input();

    if (in.isDown(nxui::Button::B)) {
        m_heroCropOpen = false;
        m_audio.play(SoundId::Back);
        return;
    }
    if (in.isDown(nxui::Button::Y)) {
        m_heroCropDraft = HeroCrop{};
        m_audio.play(SoundId::Select);
        triggerHapticTick();
        showToast("Reset Hero Crop to Default", 1.6f);
        return;
    }
    if (in.isDown(nxui::Button::A)) {
        const bool isDefault = (std::abs(m_heroCropDraft.panX) < 0.005f &&
                                std::abs(m_heroCropDraft.panY) < 0.005f &&
                                std::abs(m_heroCropDraft.zoom - 1.0f) < 0.005f &&
                                std::abs(m_heroCropDraft.dim) < 0.005f);
        if (isDefault) m_cfg.heroCrops.erase(m_heroCropKey);
        else m_cfg.heroCrops[m_heroCropKey] = m_heroCropDraft;
        ++m_heroReloadGen;
        m_heroBlurCacheValid = false;
        m_cfg.save();
        m_heroCropOpen = false;
        triggerHapticTick();
        showToast("Saved Hero Crop for " + m_heroCropTitle, 2.0f);
        m_audio.play(SoundId::Select);
        return;
    }

    // Smooth analog stick OR stepped D-pad pan (V1-L09: never double-apply stick + nav!)
    float sx = in.leftStickX(), sy = in.leftStickY();
    if (std::abs(sx) > 0.12f) {
        m_heroCropDraft.panX = std::clamp(m_heroCropDraft.panX + sx * dt * 0.45f, -0.4f, 0.4f);
    } else {
        if (nav.left)  m_heroCropDraft.panX = std::clamp(m_heroCropDraft.panX - 0.04f, -0.4f, 0.4f);
        if (nav.right) m_heroCropDraft.panX = std::clamp(m_heroCropDraft.panX + 0.04f, -0.4f, 0.4f);
    }
    if (std::abs(sy) > 0.12f) {
        m_heroCropDraft.panY = std::clamp(m_heroCropDraft.panY - sy * dt * 0.45f, -0.4f, 0.4f);
    } else {
        if (nav.up)    m_heroCropDraft.panY = std::clamp(m_heroCropDraft.panY - 0.04f, -0.4f, 0.4f);
        if (nav.down)  m_heroCropDraft.panY = std::clamp(m_heroCropDraft.panY + 0.04f, -0.4f, 0.4f);
    }

    if (in.isHeld(nxui::Button::ZL)) m_heroCropDraft.zoom = std::clamp(m_heroCropDraft.zoom - dt * 0.55f, 1.0f, 1.8f);
    if (in.isHeld(nxui::Button::ZR)) m_heroCropDraft.zoom = std::clamp(m_heroCropDraft.zoom + dt * 0.55f, 1.0f, 1.8f);
    if (in.isHeld(nxui::Button::L))  m_heroCropDraft.dim  = std::clamp(m_heroCropDraft.dim  - dt * 0.40f, 0.0f, 0.6f);
    if (in.isHeld(nxui::Button::R))  m_heroCropDraft.dim  = std::clamp(m_heroCropDraft.dim  + dt * 0.40f, 0.0f, 0.6f);
}

void ChrysalisApp::renderHeroCropModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.78f));

    const nxui::Rect card{70.f, 44.f, kScreenW - 140.f, kScreenH - 88.f};
    draw::drawShadow(ren, card, 28.f, 0.45f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 2.0f);

    ren.drawText("Hero Crop, Zoom & Dim  •  " + draw::ellipsize(m_heroCropTitle, m_fonts.heading, 620.f),
                 {card.x + 28.f, card.y + 22.f}, &m_fonts.heading, pal.accentMint);

    // Live 16:7 Hero viewport matching Home HeroShelf aspect!
    const nxui::Rect preview{card.x + 28.f, card.y + 70.f, card.width - 56.f, 396.f};
    ren.drawRoundedRect(preview, nxui::Color(0x10131AFFu), 18.f);
    if (const auto* tex = m_sgdb.currentHero()) {
        draw::drawTextureCoverRoundedCropped(ren, tex, preview, 18.f, m_heroCropDraft);
    } else {
        nxui::Vec2 msz = m_fonts.body.measure("No Hero image loaded yet for this title");
        ren.drawText("No Hero image loaded yet for this title",
                     {preview.center().x - msz.x * 0.5f, preview.center().y - 10.f},
                     &m_fonts.body, pal.textMuted);
    }
    if (m_heroCropDraft.dim > 0.005f) {
        ren.drawRoundedRect(preview, nxui::Color(0.f, 0.f, 0.f, m_heroCropDraft.dim), 18.f);
    }
    ren.drawRoundedRectOutline(preview, pal.accentMint.withAlpha(0.7f), 18.f, 1.8f);

    char statBuf[128]{};
    std::snprintf(statBuf, sizeof(statBuf), "Pan: (%+.0f%%, %+.0f%%)     •     Zoom: %.2fx     •     Dim: %.0f%%",
                  m_heroCropDraft.panX * 100.f, m_heroCropDraft.panY * 100.f,
                  m_heroCropDraft.zoom, m_heroCropDraft.dim * 100.f);
    ren.drawText(statBuf, {card.x + 30.f, preview.bottom() + 22.f}, &m_fonts.heading, pal.textPrimary);

    ren.drawText("Stick / D-Pad: Pan   •   ZL / ZR: Zoom   •   L / R: Dim   •   Y: Reset   •   A: Save   •   B: Cancel",
                 {card.x + 30.f, card.bottom() - 34.f}, &m_fonts.small, pal.textSecondary);
}

// ═════════════════════════════════════════════════════════════════════════════
// 6. CUSTOM FOLDER ASSIGNMENT PICKER MODAL (Fixes #234 customOrder Shift Bug!)
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::openFolderPickerForEntry(const std::string& key, const std::string& title) {
    m_folderPickerOpen = true;
    m_folderPickerCursor = 0;
    m_folderPickerScroll = 0;
    m_folderPickerKey = key;
    m_folderPickerTitle = title;
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::handleFolderPickerInput(const NavDirs& nav) {
    auto& in = app().input();
    if (in.isDown(nxui::Button::B)) {
        m_folderPickerOpen = false;
        m_audio.play(SoundId::Back);
        return;
    }

    const int nFolders = static_cast<int>(m_cfg.customFolders.size());
    const int totalRows = nFolders + 1; // Last row = "+ Create New Folder"
    constexpr int kVisibleRows = 9;
    m_folderPickerCursor = std::clamp(m_folderPickerCursor, 0, totalRows - 1);

    if (nav.up)   { m_folderPickerCursor = (m_folderPickerCursor + totalRows - 1) % totalRows; m_audio.play(SoundId::Move); return; }
    if (nav.down) { m_folderPickerCursor = (m_folderPickerCursor + 1) % totalRows;             m_audio.play(SoundId::Move); return; }

    // [X] deletes the highlighted custom folder via 2-step confirmation (V1-L10)
    if (in.isDown(nxui::Button::X) && m_folderPickerCursor < nFolders) {
        const int delIdx = m_folderPickerCursor;
        const std::string fname = m_cfg.customFolders[delIdx].name;
        const size_t itemCnt = m_cfg.customFolders[delIdx].keys.size();
        openConfirmModal(
            "Delete Custom Folder?",
            "Delete folder \"" + fname + "\" (" + std::to_string(itemCnt) +
                (itemCnt == 1 ? " item" : " items") + ")?\n\nYour games remain untouched in your library.",
            "Delete Folder", true,
            [this, delIdx, fname]() {
                if (delIdx < 0 || delIdx >= static_cast<int>(m_cfg.customFolders.size()) ||
                    m_cfg.customFolders[delIdx].name != fname) {
                    return;
                }
                m_cfg.customFolders.erase(m_cfg.customFolders.begin() + delIdx);
                cleanupCustomOrderOnFolderDelete(m_cfg, delIdx);
                if (m_activeFolder.rfind("custom:", 0) == 0) {
                    int curIdx = -1;
                    try { curIdx = std::stoi(m_activeFolder.substr(7)); } catch (...) { curIdx = -1; }
                    if (curIdx == delIdx) {
                        m_activeFolder.clear();
                        if (m_screen == ActiveScreen::GameDetails) m_screen = ActiveScreen::Home;
                    } else if (curIdx > delIdx) {
                        m_activeFolder = "custom:" + std::to_string(curIdx - 1);
                    }
                }
                m_folderPickerCursor = std::clamp(m_folderPickerCursor, 0, static_cast<int>(m_cfg.customFolders.size()));
                m_cfg.save();
                rebuildVisibleList(true);
                triggerHapticTick();
                showToast("Deleted folder \"" + fname + "\"", 2.0f);
                m_audio.play(SoundId::Back);
            });
        return;
    }

    bool touchAct = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        for (int vis = 0; vis < kVisibleRows && (m_folderPickerScroll + vis) < totalRows; ++vis) {
            if (m_folderPickerRects[vis].width > 0.f && m_folderPickerRects[vis].contains(tx, ty)) {
                m_folderPickerCursor = m_folderPickerScroll + vis;
                touchAct = true;
                break;
            }
        }
    }

    if (!in.isDown(nxui::Button::A) && !touchAct) return;

    if (m_folderPickerCursor == nFolders) {
        std::string gkey = m_folderPickerKey;
        openKeyboard("New Custom Folder Name", [this, gkey](const std::string& name) {
            if (name.empty()) return;
            CustomFolder cf;
            cf.name = name;
            cf.keys.push_back(gkey);
            m_cfg.customFolders.push_back(std::move(cf));
            m_cfg.save();
            rebuildVisibleList(true);
            triggerHapticTick();
            showToast("Created folder \"" + name + "\" & added title!", 2.2f);
        });
        return;
    }

    const int folderIdx = m_folderPickerCursor;
    auto& f = m_cfg.customFolders[folderIdx];
    auto it = std::find(f.keys.begin(), f.keys.end(), m_folderPickerKey);
    bool removedFromActiveFolder = false;
    if (it != f.keys.end()) {
        f.keys.erase(it);
        showToast("Removed from \"" + f.name + "\"", 1.8f);
        m_audio.play(SoundId::ToggleOff);
        if (m_activeFolder == ("custom:" + std::to_string(folderIdx))) {
            removedFromActiveFolder = true;
        }
    } else {
        f.keys.push_back(m_folderPickerKey);
        showToast("Added to \"" + f.name + "\"", 1.8f);
        m_audio.play(SoundId::ToggleOn);
    }
    triggerHapticTick(0.06f, 12);
    m_cfg.save();
    if (removedFromActiveFolder && m_screen == ActiveScreen::GameDetails) {
        m_folderPickerOpen = false;
        m_screen = ActiveScreen::Home;
        m_cachedSoftInfoKey.clear();
        rebuildVisibleList(false);
    } else {
        rebuildVisibleList(true);
    }
}

void ChrysalisApp::renderFolderPickerModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.68f));

    const nxui::Rect card{320.f, 96.f, 640.f, 528.f};
    draw::drawShadow(ren, card, 28.f, 0.40f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 1.8f);

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kMoveFolder,
                            {card.x + 38.f, card.y + 40.f}, pal.accentMint, 26.f);
    ren.drawText("Custom Folders", {card.x + 62.f, card.y + 22.f}, &m_fonts.heading, pal.textPrimary);
    ren.drawText(draw::ellipsize(m_folderPickerTitle, m_fonts.small, card.width - 88.f),
                 {card.x + 62.f, card.y + 49.f}, &m_fonts.small, pal.textSecondary);
    ren.drawRect({card.x + 24.f, card.y + 78.f, card.width - 48.f, 1.f}, pal.cardDivider);

    const int nFolders = static_cast<int>(m_cfg.customFolders.size());
    const int totalRows = nFolders + 1;
    constexpr int kVisibleRows = 9;
    m_folderPickerCursor = std::clamp(m_folderPickerCursor, 0, totalRows - 1);
    if (m_folderPickerCursor < m_folderPickerScroll) m_folderPickerScroll = m_folderPickerCursor;
    if (m_folderPickerCursor >= m_folderPickerScroll + kVisibleRows) m_folderPickerScroll = m_folderPickerCursor - kVisibleRows + 1;
    m_folderPickerScroll = std::clamp(m_folderPickerScroll, 0, std::max(0, totalRows - kVisibleRows));

    for (auto& r : m_folderPickerRects) r = {};

    float y = card.y + 90.f;
    constexpr float rowH = 44.f;
    for (int vis = 0; vis < kVisibleRows; ++vis) {
        const int i = m_folderPickerScroll + vis;
        if (i >= totalRows) break;
        const nxui::Rect rr{card.x + 24.f, y, card.width - 48.f, rowH - 6.f};
        m_folderPickerRects[vis] = rr;
        const bool foc = (i == m_folderPickerCursor);
        const bool isNew = (i == nFolders);

        bool member = false;
        if (!isNew) {
            const auto& keys = m_cfg.customFolders[i].keys;
            member = std::find(keys.begin(), keys.end(), m_folderPickerKey) != keys.end();
        }

        ren.drawRoundedRect(rr, foc ? pal.accentMint.withAlpha(0.20f) : pal.cardSubtle, 14.f);
        if (foc) ren.drawRoundedRectOutline(rr, pal.accentMint, 14.f, 2.0f);

        draw::drawGlyphCentered(ren, m_fonts.icons,
                                isNew ? draw::icon::kAdd : (member ? draw::icon::kCheckCircle : draw::icon::kFolder),
                                {rr.x + 22.f, rr.center().y},
                                (isNew || member || foc) ? pal.accentMint : pal.textMuted, 20.f);

        std::string lbl = isNew ? "Create New Folder..." : m_cfg.customFolders[i].name;
        ren.drawText(draw::ellipsize(lbl, m_fonts.body, rr.width - 130.f),
                     {rr.x + 44.f, rr.center().y - 9.f}, &m_fonts.body, pal.textPrimary);

        if (!isNew) {
            std::string cnt = std::to_string(m_cfg.customFolders[i].keys.size()) + " items";
            nxui::Vec2 csz = m_fonts.micro.measure(cnt);
            ren.drawText(cnt, {rr.right() - csz.x - 16.f, rr.center().y - csz.y * 0.5f},
                         &m_fonts.micro, member ? pal.accentMint : pal.textMuted);
        }
        y += rowH;
    }

    if (totalRows > kVisibleRows) {
        std::string sc = std::to_string(m_folderPickerCursor + 1) + " / " + std::to_string(totalRows);
        nxui::Vec2 scsz = m_fonts.micro.measure(sc);
        ren.drawText(sc, {card.right() - scsz.x - 26.f, card.bottom() - 30.f}, &m_fonts.micro, pal.textMuted);
    }

    ren.drawText("A / Tap: Toggle Membership   •   X: Delete Folder   •   B: Done",
                 {card.x + 26.f, card.bottom() - 30.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// 6B. CHANGE CONSOLE / PLATFORM PICKER MODAL (ALL 36 CONSOLES + AUTO FOLDER)
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::openConsolePickerForEntry(const std::string& key, const std::string& title) {
    if (key.empty() || !m_lib.findByKey(key)) return;
    m_consolePickerOpen = true;
    m_consolePickerKey = key;
    m_consolePickerTitle = title;
    m_consolePickerCursor = 0;
    m_consolePickerScroll = 0;

    std::string curSlug = m_cfg.getConsoleOverride(key);
    for (char& ch : curSlug) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (!curSlug.empty()) {
        const auto& opts = LibraryManager::allConsoleOptions();
        for (size_t i = 0; i < opts.size(); ++i) {
            if (curSlug == opts[i].slug) {
                m_consolePickerCursor = static_cast<int>(i) + 1;
                break;
            }
        }
    }
    constexpr int kCols = 3;
    constexpr int kVisRows = 4;
    const int curRow = m_consolePickerCursor / kCols;
    if (curRow >= kVisRows) {
        m_consolePickerScroll = curRow - kVisRows + 1;
    }
    m_audio.play(SoundId::OpenModal);
    app().requestRedraw();
}

void ChrysalisApp::applyConsoleOverrideForEntry(const std::string& key, const std::string& slug) {
    if (key.empty() || !m_lib.findByKey(key)) return;

    const bool isRetroSlug = (!slug.empty() && slug != "switch" && slug != "homebrew");
    const std::string newFolderId = isRetroSlug ? ("tico:" + slug) : std::string{};
    const bool hadFolderBefore = isRetroSlug ? m_lib.hasFolderId(newFolderId) : true;

    m_cfg.setConsoleOverride(key, slug);

    // Clear raw pointer caches BEFORE applyConsoleOverrides() rebuilds m_folders!
    m_visible.clear();
    m_folderPeekEntries.clear();
    m_lib.applyConsoleOverrides(m_cfg);

    // Invalidate all per-selection / TrophyNX / RA / Details caches immediately
    m_cachedPillKey.clear();
    m_cachedDetailsRaKey.clear();
    m_cachedDetailsTrophyTid = 0;
    m_cachedDetailsTrophyRev = ~0ULL;
    m_cachedSoftInfoKey.clear();
    m_heroBlurCacheValid = false;

    // If we were inside a console folder that just emptied out, exit cleanly
    if (m_activeFolder.rfind("tico:", 0) == 0 && !m_lib.hasFolderId(m_activeFolder)) {
        m_activeFolder.clear();
    }

    rebuildVisibleList(true, key);

    if (m_screen == ActiveScreen::GameDetails) {
        // Keep GameDetails locked onto this exact title even if it moved into a new console folder
        if (!selectedEntry() || selectedEntry()->key != key) {
            if (isRetroSlug && m_lib.hasFolderId(newFolderId)) {
                m_activeFolder = newFolderId;
                rebuildVisibleList(true, key);
            } else if (slug == "homebrew") {
                m_activeFolder = "hb";
                rebuildVisibleList(true, key);
            } else if (slug == "switch") {
                m_activeFolder = "switch";
                rebuildVisibleList(true, key);
            } else {
                m_activeFolder.clear();
                rebuildVisibleList(true, key);
                if (!selectedEntry() || selectedEntry()->key != key) {
                    if (const LibraryEntry* refreshed = m_lib.findByKey(key);
                        refreshed && !refreshed->ticoSystem.empty()) {
                        m_activeFolder = "tico:" + refreshed->ticoSystem;
                        rebuildVisibleList(true, key);
                    }
                }
            }
            if (!selectedEntry() || selectedEntry()->key != key) {
                m_screen = ActiveScreen::Home;
                m_activeFolder.clear();
                rebuildVisibleList(false);
            }
        }
        if (const LibraryEntry* sel = selectedEntry()) {
            refreshDetailsRaCache(sel);
            refreshDetailsTrophyCache(sel);
        }
    } else if (m_activeFolder.empty() && isRetroSlug &&
               (!selectedEntry() || selectedEntry()->key != key)) {
        // Game moved off root HOME into its console folder — highlight that folder right away!
        rebuildVisibleList(true, "fld:" + newFolderId);
    }

    if (slug.empty()) {
        showToast("Console reset to Auto (Default)", 2.2f);
        m_audio.play(SoundId::ToggleOff);
    } else {
        const ConsoleOption* opt = LibraryManager::findConsoleOption(slug);
        const std::string cname = opt ? opt->name : slug;
        if (isRetroSlug) {
            showToast(hadFolderBefore
                          ? ("Moved to " + cname + " folder")
                          : ("Set to " + cname + " — created " + cname + " folder!"),
                      2.6f);
        } else {
            showToast("Console set to " + cname, 2.2f);
        }
        m_audio.play(SoundId::ToggleOn);
    }
    triggerHapticTick(0.07f, 14);
    app().requestRedraw();
}

void ChrysalisApp::handleConsolePickerInput(const NavDirs& nav) {
    auto& in = app().input();
    if (in.isDown(nxui::Button::B)) {
        m_consolePickerOpen = false;
        m_audio.play(SoundId::Back);
        return;
    }

    const auto& opts = LibraryManager::allConsoleOptions();
    const int totalItems = 1 + static_cast<int>(opts.size()); // 0 = Auto (Default), 1..36 = consoles
    constexpr int kCols = 3;
    constexpr int kVisRows = 4;
    constexpr int kPageItems = kCols * kVisRows;
    m_consolePickerCursor = std::clamp(m_consolePickerCursor, 0, totalItems - 1);

    if (in.isDown(nxui::Button::Y)) {
        const std::string key = m_consolePickerKey;
        m_consolePickerOpen = false;
        applyConsoleOverrideForEntry(key, "");
        return;
    }

    if (nav.left && m_consolePickerCursor > 0) {
        --m_consolePickerCursor;
        m_audio.play(SoundId::Move);
        return;
    }
    if (nav.right && m_consolePickerCursor + 1 < totalItems) {
        ++m_consolePickerCursor;
        m_audio.play(SoundId::Move);
        return;
    }
    if (nav.up && m_consolePickerCursor >= kCols) {
        m_consolePickerCursor -= kCols;
        m_audio.play(SoundId::Move);
        return;
    }
    if (nav.down) {
        if (m_consolePickerCursor + kCols < totalItems) {
            m_consolePickerCursor += kCols;
            m_audio.play(SoundId::Move);
            return;
        } else if ((m_consolePickerCursor / kCols) < ((totalItems - 1) / kCols)) {
            m_consolePickerCursor = totalItems - 1;
            m_audio.play(SoundId::Move);
            return;
        }
    }
    if (in.isDown(nxui::Button::L) || in.isDown(nxui::Button::ZL)) {
        const int next = std::max(0, m_consolePickerCursor - kPageItems);
        if (next != m_consolePickerCursor) {
            m_consolePickerCursor = next;
            m_audio.play(SoundId::Tab);
        }
        return;
    }
    if (in.isDown(nxui::Button::R) || in.isDown(nxui::Button::ZR)) {
        const int next = std::min(totalItems - 1, m_consolePickerCursor + kPageItems);
        if (next != m_consolePickerCursor) {
            m_consolePickerCursor = next;
            m_audio.play(SoundId::Tab);
        }
        return;
    }

    bool touchAct = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (m_consolePickerCardRect.width > 0.f && !m_consolePickerCardRect.contains(tx, ty)) {
            m_consolePickerOpen = false;
            m_audio.play(SoundId::Back);
            return;
        }
        const int startIdx = m_consolePickerScroll * kCols;
        for (int vis = 0; vis < kPageItems && (startIdx + vis) < totalItems; ++vis) {
            if (m_consolePickerItemRects[vis].width > 0.f &&
                m_consolePickerItemRects[vis].contains(tx, ty)) {
                m_consolePickerCursor = startIdx + vis;
                touchAct = true;
                break;
            }
        }
    }

    if (!in.isDown(nxui::Button::A) && !touchAct) return;

    const std::string key = m_consolePickerKey;
    const std::string chosenSlug = (m_consolePickerCursor == 0)
        ? std::string{}
        : std::string(opts[static_cast<size_t>(m_consolePickerCursor - 1)].slug);
    m_consolePickerOpen = false;
    applyConsoleOverrideForEntry(key, chosenSlug);
}

void ChrysalisApp::renderConsolePickerModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.72f));

    const nxui::Rect card{130.f, 54.f, 1020.f, 612.f};
    m_consolePickerCardRect = card;
    draw::drawShadow(ren, card, 28.f, 0.44f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 1.8f);

    const LibraryEntry* ent = m_lib.findByKey(m_consolePickerKey);
    std::string curOverride = m_cfg.getConsoleOverride(m_consolePickerKey);
    for (char& ch : curOverride) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    const std::string curPlat = ent ? ent->platform : std::string("Switch");
    const std::string autoPlat = (ent && !ent->origPlatform.empty()) ? ent->origPlatform : curPlat;

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kRetro,
                            {card.x + 40.f, card.y + 42.f}, pal.accentMint, 28.f);
    ren.drawText("Change Console / Platform", {card.x + 66.f, card.y + 20.f},
                 &m_fonts.heading, pal.textPrimary);
    ren.drawText(draw::ellipsize(m_consolePickerTitle, m_fonts.small, 560.f),
                 {card.x + 66.f, card.y + 49.f}, &m_fonts.small, pal.textSecondary);

    // Current console status badge on header right
    const std::string badgeTxt = curOverride.empty()
        ? ("Auto: " + curPlat)
        : ("Current: " + curPlat);
    const nxui::Vec2 bsz = m_fonts.small.measure(badgeTxt);
    const nxui::Rect statusPill{card.right() - bsz.x - 52.f, card.y + 26.f, bsz.x + 28.f, 32.f};
    ren.drawRoundedRect(statusPill, pal.accentMint.withAlpha(0.16f), 16.f);
    ren.drawRoundedRectOutline(statusPill, pal.accentMint.withAlpha(0.60f), 16.f, 1.2f);
    ren.drawText(badgeTxt, {statusPill.x + 14.f, statusPill.center().y - bsz.y * 0.5f - 0.5f},
                 &m_fonts.small, pal.accentMint);

    ren.drawRect({card.x + 24.f, card.y + 78.f, card.width - 48.f, 1.f}, pal.cardDivider);

    const auto& opts = LibraryManager::allConsoleOptions();
    const int totalItems = 1 + static_cast<int>(opts.size());
    constexpr int kCols = 3;
    constexpr int kVisRows = 4;
    constexpr int kPageItems = kCols * kVisRows;
    const int totalRows = (totalItems + kCols - 1) / kCols;

    m_consolePickerCursor = std::clamp(m_consolePickerCursor, 0, totalItems - 1);
    const int curRow = m_consolePickerCursor / kCols;
    if (curRow < m_consolePickerScroll) m_consolePickerScroll = curRow;
    if (curRow >= m_consolePickerScroll + kVisRows) m_consolePickerScroll = curRow - kVisRows + 1;
    m_consolePickerScroll = std::clamp(m_consolePickerScroll, 0, std::max(0, totalRows - kVisRows));

    for (auto& r : m_consolePickerItemRects) r = {};

    const float gridX = card.x + 24.f;
    const float gridY = card.y + 92.f;
    constexpr float gapX = 12.f;
    constexpr float gapY = 12.f;
    const float gridW = card.width - 62.f; // Leaves space for scrollbar on right
    const float cellW = (gridW - gapX * (kCols - 1)) / static_cast<float>(kCols);
    constexpr float cellH = 106.f;

    const int startIdx = m_consolePickerScroll * kCols;
    for (int vis = 0; vis < kPageItems; ++vis) {
        const int idx = startIdx + vis;
        if (idx >= totalItems) break;

        const int r = vis / kCols;
        const int c = vis % kCols;
        const nxui::Rect cr{gridX + c * (cellW + gapX), gridY + r * (cellH + gapY), cellW, cellH};
        m_consolePickerItemRects[vis] = cr;

        const bool foc = (idx == m_consolePickerCursor);
        const bool isAuto = (idx == 0);
        const ConsoleOption* opt = isAuto ? nullptr : &opts[static_cast<size_t>(idx - 1)];
        const bool isActive = isAuto
            ? curOverride.empty()
            : (!curOverride.empty() && curOverride == opt->slug);

        const nxui::Color tileBg = foc
            ? pal.accentMint.withAlpha(0.18f)
            : (isActive ? pal.accentMint.withAlpha(0.09f) : pal.cardSubtle);
        ren.drawRoundedRect(cr, tileBg, 16.f);
        if (foc) {
            ren.drawRoundedRectOutline(cr, pal.accentMint, 16.f, 2.2f);
        } else if (isActive) {
            ren.drawRoundedRectOutline(cr, pal.accentMint.withAlpha(0.55f), 16.f, 1.3f);
        }

        // Left console logo medallion (96x74px)
        const nxui::Rect med{cr.x + 12.f, cr.center().y - 37.f, 96.f, 74.f};
        if (isAuto) {
            ren.drawRoundedRect(med, pal.accentMint.withAlpha(0.18f), 13.f);
            ren.drawRoundedRectOutline(med, pal.accentMint.withAlpha(0.55f), 13.f, 1.2f);
            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kRefresh,
                                    med.center(), pal.accentMint, 30.f);
        } else {
            const nxui::Color colTop(opt->colorTop);
            const bool isSwitch = (std::string_view(opt->slug) == "switch");
            const bool isHb = (std::string_view(opt->slug) == "homebrew");
            if (isSwitch) {
                ren.drawRoundedRect(med, colTop, 13.f);
                ren.drawRoundedRectOutline(med, nxui::Color(1.f, 1.f, 1.f, 0.35f), 13.f, 1.1f);
            } else {
                ren.drawRoundedRect(med, nxui::Color(0x131722F0u), 13.f);
                ren.drawRoundedRectOutline(med, colTop.withAlpha(0.82f), 13.f, 1.4f);
            }
            const nxui::Rect logoBox{med.x + 10.f, med.y + 10.f, med.width - 20.f, med.height - 20.f};
            if (!draw::drawPlatformLogoContain(ren, logoBox, opt->badgeTag, isHb, opt->isRetro)) {
                draw::drawGlyphCentered(ren, m_fonts.icons,
                                        isHb ? draw::icon::kCode : draw::icon::kGamepad,
                                        med.center(), colTop, 28.f);
            }
        }

        // Right-side title, folder status & ACTIVE pill
        const float tx = med.right() + 12.f;
        const float maxTextW = cr.right() - tx - 12.f;
        const std::string titleStr = isAuto ? "Auto (Default)" : std::string(opt->name);

        if (isActive) {
            const nxui::Vec2 asz = m_fonts.micro.measure("ACTIVE");
            const nxui::Rect aPill{cr.right() - asz.x - 22.f, cr.y + 9.f, asz.x + 14.f, 19.f};
            ren.drawRoundedRect(aPill, pal.accentMint, 9.5f);
            ren.drawText("ACTIVE", {aPill.x + 7.f, aPill.center().y - asz.y * 0.5f - 0.5f},
                         &m_fonts.micro, nxui::Color(0x0E131BFFu));
        }

        const float titleY = isActive ? (cr.y + 34.f) : (cr.y + 30.f);
        const float subY   = isActive ? (cr.y + 60.f) : (cr.y + 56.f);
        ren.drawText(draw::ellipsize(titleStr, m_fonts.body, maxTextW),
                     {tx, titleY}, &m_fonts.body, pal.textPrimary);

        std::string subStr;
        nxui::Color subCol = pal.textMuted;
        if (isAuto) {
            subStr = "Default: " + autoPlat;
        } else if (opt->isRetro) {
            const bool exists = m_lib.hasFolderId(std::string("tico:") + opt->slug);
            subStr = exists ? "Moves to folder" : "+ Creates new folder";
            subCol = exists ? pal.textSecondary : pal.accentMint;
        } else if (std::string_view(opt->slug) == "switch") {
            subStr = "Switch library";
        } else {
            subStr = "Homebrew folder";
        }
        ren.drawText(draw::ellipsize(subStr, m_fonts.micro, maxTextW),
                     {tx, subY}, &m_fonts.micro, subCol);
    }

    // Vertical scrollbar on right of grid
    if (totalRows > kVisRows) {
        const nxui::Rect sbTrack{card.right() - 24.f, gridY, 6.f, kVisRows * cellH + (kVisRows - 1) * gapY};
        const float maxScroll = static_cast<float>(totalRows - kVisRows);
        const float scrollFrac = (maxScroll > 0.f) ? (static_cast<float>(m_consolePickerScroll) / maxScroll) : 0.f;
        const float visFrac = static_cast<float>(kVisRows) / static_cast<float>(totalRows);
        draw::drawScrollbar(ren, pal, sbTrack, scrollFrac, visFrac);
    }

    // Footer bar
    ren.drawRect({card.x + 24.f, card.bottom() - 48.f, card.width - 48.f, 1.f}, pal.cardDivider);
    ren.drawText("A / Tap: Set Console   •   L / R: Page   •   Y: Reset to Auto   •   B: Cancel",
                 {card.x + 26.f, card.bottom() - 32.f}, &m_fonts.micro, pal.textMuted);

    const std::string cntStr = std::to_string(m_consolePickerCursor + 1) + " / " + std::to_string(totalItems);
    const nxui::Vec2 csz = m_fonts.micro.measure(cntStr);
    ren.drawText(cntStr, {card.right() - csz.x - 26.f, card.bottom() - 32.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// 7. v2.0 QR PHONE-TO-SWITCH COMPANION MODAL
// ═════════════════════════════════════════════════════════════════════════════

namespace {
CompanionCallbacks buildCompanionCallbacks(ChrysalisApp* /*app*/,
                                           const LibraryEntry* sel,
                                           const Config& cfg,
                                           AlbumManager& album) {
    CompanionCallbacks cb{};
    if (sel && sel->kind != EntryKind::Folder) {
        cb.activeGameKey   = sel->key;
        cb.activeTitleId   = sel->titleId;
        cb.activeGameTitle = LibraryManager::displayTitle(*sel, cfg);
    }

    // Bridge Snapshots AlbumManager cleanly when scanned; otherwise CompanionServer runs its own caps:a + SD scan
    // V1-M27: Cache uniqueKey->AlbumShot map across /api/album + /api/album/thumb & serialize lazy capsa init!
    if (album.totalCount() > 0) {
        struct AlbumLookupCache {
            std::mutex mu;
            std::unordered_map<std::string, AlbumShot> byId;
        };
        auto cache = std::make_shared<AlbumLookupCache>();

        cb.listAlbum = [&album, cache]() -> std::vector<CompanionAlbumItem> {
            auto shots = album.shotsSnapshot();
            std::unordered_map<std::string, AlbumShot> nextMap;
            nextMap.reserve(shots.size());
            std::vector<CompanionAlbumItem> out;
            out.reserve(shots.size());
            std::error_code ec;
            for (size_t i = 0; i < shots.size(); ++i) {
                const auto& s = shots[i];
                nextMap[s.uniqueKey] = s;
                CompanionAlbumItem it{};
                it.id        = s.uniqueKey;
                it.isVideo   = s.isVideo;
                it.titleId   = s.titleId;
                it.filePath  = s.isVideo ? album.resolveVideoPath(static_cast<int>(i)) : s.path;
                it.dateLabel = s.dateLabel;
                it.timeLabel = s.timeLabel;
                if (!it.filePath.empty()) {
                    it.filename  = fs::path(it.filePath).filename().string();
                    ec.clear();
                    if (fs::is_regular_file(it.filePath, ec) && !ec) {
                        ec.clear();
                        const auto sz = fs::file_size(it.filePath, ec);
                        it.sizeBytes = (!ec && sz != static_cast<uintmax_t>(-1)) ? static_cast<uint64_t>(sz) : 0;
                    }
                } else {
                    const std::string stem = s.sortKey.empty() ? std::to_string(i) : s.sortKey;
                    it.filename = stem + (s.isVideo ? ".mp4" : ".jpg");
                }
                out.push_back(std::move(it));
            }
            {
                std::lock_guard<std::mutex> lk(cache->mu);
                cache->byId = std::move(nextMap);
            }
            return out;
        };

        cb.loadAlbumAsset = [&album, cache](const std::string& id, bool thumb,
                                            std::vector<uint8_t>& outBytes,
                                            std::string& outMime) -> bool {
            AlbumShot foundShot{};
            bool hasFound = false;
            {
                std::lock_guard<std::mutex> lk(cache->mu);
                auto it = cache->byId.find(id);
                if (it != cache->byId.end()) {
                    foundShot = it->second;
                    hasFound = true;
                }
            }
            if (!hasFound) {
                auto shots = album.shotsSnapshot();
                std::unordered_map<std::string, AlbumShot> nextMap;
                nextMap.reserve(shots.size());
                for (const auto& s : shots) {
                    if (s.uniqueKey == id) {
                        foundShot = s;
                        hasFound = true;
                    }
                    nextMap[s.uniqueKey] = s;
                }
                std::lock_guard<std::mutex> lk(cache->mu);
                cache->byId = std::move(nextMap);
            }
            if (!hasFound) return false;

            if (foundShot.useCapsa) {
                static std::mutex s_capsaMu;
                std::lock_guard<std::mutex> capsaLock(s_capsaMu);
                const bool alreadyInit = serviceIsActive(capsaGetServiceSession());
                bool openedHere = false;
                if (alreadyInit || R_SUCCEEDED(capsaInitialize())) {
                    openedHere = !alreadyInit;
                    u64 outSz = 0;
                    Result rc = MAKERESULT(Module_Libnx, 1);
                    if (thumb) {
                        std::vector<uint8_t> buf(256u * 1024u);
                        rc = capsaLoadAlbumFileThumbnail(&foundShot.fileId, &outSz, buf.data(), buf.size());
                        if ((R_FAILED(rc) || outSz <= 32) && !foundShot.isVideo) {
                            buf.resize(4u * 1024u * 1024u);
                            rc = capsaLoadAlbumFile(&foundShot.fileId, &outSz, buf.data(), buf.size());
                        }
                        if (R_SUCCEEDED(rc) && outSz > 32 && outSz <= buf.size()) {
                            buf.resize(static_cast<size_t>(outSz));
                            outBytes = std::move(buf);
                            outMime = "image/jpeg";
                        }
                    } else if (!foundShot.isVideo) {
                        u64 fileSz = 0;
                        if (R_FAILED(capsaGetAlbumFileSize(&foundShot.fileId, &fileSz)) || fileSz == 0) {
                            fileSz = 4u * 1024u * 1024u;
                        }
                        if (fileSz <= 8u * 1024u * 1024u) {
                            std::vector<uint8_t> buf(static_cast<size_t>(fileSz));
                            rc = capsaLoadAlbumFile(&foundShot.fileId, &outSz, buf.data(), buf.size());
                            if (R_SUCCEEDED(rc) && outSz > 32 && outSz <= buf.size()) {
                                buf.resize(static_cast<size_t>(outSz));
                                outBytes = std::move(buf);
                                outMime = "image/jpeg";
                            }
                        }
                    }
                    if (openedHere) capsaExit();
                    if (!outBytes.empty()) return true;
                }
            }

            if (!foundShot.path.empty()) {
                std::ifstream f(foundShot.path, std::ios::binary | std::ios::ate);
                if (f.is_open()) {
                    const std::streamsize sz = f.tellg();
                    if (sz > 0 && sz <= static_cast<std::streamsize>(16u * 1024u * 1024u)) {
                        f.seekg(0);
                        outBytes.resize(static_cast<size_t>(sz));
                        f.read(reinterpret_cast<char*>(outBytes.data()), sz);
                        const std::string ext = toLowerAsciiModal(fs::path(foundShot.path).extension().string());
                        outMime = foundShot.isVideo ? "video/mp4"
                                : (ext == ".png") ? "image/png" : "image/jpeg";
                        return f.good() || f.gcount() == sz;
                    }
                }
            }
            return false;
        };
    }
    return cb;
}
} // namespace

void ChrysalisApp::openCompanionModal() {
    m_quickDrawerSlide = 0.f;
    m_overlay = OverlayScreen::Companion;
    m_companionCursor = 0;

    if (!m_companion.isRunning()) {
        CompanionCallbacks cb = buildCompanionCallbacks(this, selectedEntry(), m_cfg, m_album);
        if (!m_companion.start(cb)) {
            const std::string err = m_companion.lastError();
            if (!err.empty()) showToast(err, 3.0f);
        }
    } else if (const LibraryEntry* sel = selectedEntry(); sel && sel->kind != EntryKind::Folder) {
        m_companion.setActiveGame(sel->key, sel->titleId, LibraryManager::displayTitle(*sel, m_cfg));
    }
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::handleCompanionInput(const NavDirs& nav, float dt) {
    (void)dt;
    auto& in = app().input();

    auto closeCleanly = [&]() {
        m_companion.stop();
        m_overlay = OverlayScreen::None;
        m_audio.play(SoundId::Back);
    };

    if (in.isDown(nxui::Button::B)) {
        closeCleanly();
        return;
    }

    // 3 action buttons: 0 = Restart / Start, 1 = Stop, 2 = Close
    if (nav.left)  { m_companionCursor = (m_companionCursor + 2) % 3; m_audio.play(SoundId::Move); return; }
    if (nav.right) { m_companionCursor = (m_companionCursor + 1) % 3; m_audio.play(SoundId::Move); return; }

    bool touchAct = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (m_companionRestartRect.contains(tx, ty))      { m_companionCursor = 0; touchAct = true; }
        else if (m_companionStopRect.contains(tx, ty))    { m_companionCursor = 1; touchAct = true; }
        else if (s_companionCloseRect.contains(tx, ty))   { m_companionCursor = 2; touchAct = true; }
    }

    if (in.isDown(nxui::Button::Y)) {
        m_companionCursor = 0;
        touchAct = true;
    }
    if (in.isDown(nxui::Button::X)) {
        m_companionCursor = 1;
        touchAct = true;
    }

    if (!in.isDown(nxui::Button::A) && !touchAct) return;
    triggerHapticTick();

    if (m_companionCursor == 0) {
        m_companion.stop();
        CompanionCallbacks cb = buildCompanionCallbacks(this, selectedEntry(), m_cfg, m_album);
        if (m_companion.start(cb)) {
            m_audio.play(SoundId::Select);
            showToast("Companion server restarted with fresh PIN", 2.2f);
        } else {
            m_audio.play(SoundId::Back);
            showToast(m_companion.lastError().empty() ? "Failed to start Companion server" : m_companion.lastError(), 2.8f);
        }
    } else if (m_companionCursor == 1) {
        if (m_companion.isRunning()) {
            m_companion.stop();
            m_audio.play(SoundId::ToggleOff);
            showToast("Companion LAN server stopped", 2.0f);
        } else {
            CompanionCallbacks cb = buildCompanionCallbacks(this, selectedEntry(), m_cfg, m_album);
            if (m_companion.start(cb)) {
                m_audio.play(SoundId::ToggleOn);
                showToast("Companion LAN server started", 2.0f);
            } else {
                m_audio.play(SoundId::Back);
                showToast(m_companion.lastError().empty() ? "Unable to start server" : m_companion.lastError(), 2.6f);
            }
        }
    } else {
        closeCleanly();
    }
}

void ChrysalisApp::renderCompanionModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const CompanionStatus st = m_companion.status();

    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.72f));

    const nxui::Rect card{104.f, 54.f, kScreenW - 208.f, kScreenH - 108.f};
    draw::drawShadow(ren, card, 28.f, 0.44f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 2.0f);

    // Header
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kCast,
                            {card.x + 38.f, card.y + 40.f}, pal.accentMint, 28.f);
    ren.drawText("QR Phone-to-Switch Companion", {card.x + 64.f, card.y + 22.f}, &m_fonts.title, pal.textPrimary);
    ren.drawText("Scan on your phone over the same Wi-Fi network — no app install required",
                 {card.x + 64.f, card.y + 56.f}, &m_fonts.small, pal.textSecondary);

    // Status pill top-right
    const nxui::Color statusCol = st.running ? pal.accentMint : nxui::Color(0xF25C68FFu);
    const std::string statusLbl = st.running
        ? ("LIVE  •  " + std::to_string(st.requestsServed) + " reqs")
        : (st.autoStopped ? "AUTO-STOPPED" : "STOPPED");
    nxui::Vec2 stsz = m_fonts.small.measure(statusLbl);
    const nxui::Rect stPill{card.right() - stsz.x - 54.f, card.y + 24.f, stsz.x + 32.f, 34.f};
    ren.drawRoundedRect(stPill, statusCol.withAlpha(0.18f), 17.f);
    ren.drawRoundedRectOutline(stPill, statusCol, 17.f, 1.3f);
    ren.drawCircle({stPill.x + 14.f, stPill.center().y}, 4.5f, statusCol);
    ren.drawText(statusLbl, {stPill.x + 24.f, stPill.center().y - stsz.y * 0.5f - 0.5f},
                 &m_fonts.small, statusCol);

    ren.drawRect({card.x + 26.f, card.y + 84.f, card.width - 52.f, 1.f}, pal.cardDivider);

    // Left: Crisp Scannable QR Card
    const nxui::Rect qrArea{card.x + 34.f, card.y + 106.f, 332.f, 332.f};
    if (st.running && st.qrSize > 0 && !st.qrModules.empty()) {
        draw::drawQrMatrix(ren, qrArea, st.qrSize, st.qrModules);
    } else {
        draw::drawEmptyStateCard(ren, m_fonts.body, m_theme, qrArea,
                                 st.running ? "Generating QR..." : "Server Offline",
                                 st.lastError.empty() ? "Connect Switch to Wi-Fi and press Restart" : st.lastError.c_str(),
                                 "Y  Start Server");
    }

    // Right: Connection Info, 6-char PIN, Capabilities & Live Event Toast
    const float rx = qrArea.right() + 30.f;
    const float rw = card.right() - 34.f - rx;

    const nxui::Rect urlCard{rx, card.y + 106.f, rw, 108.f};
    ren.drawRoundedRect(urlCard, pal.cardSubtle, 18.f);
    ren.drawRoundedRectOutline(urlCard, pal.cardDivider, 18.f, 1.2f);
    ren.drawText("COMPANION URL", {urlCard.x + 18.f, urlCard.y + 12.f}, &m_fonts.micro, pal.textMuted);
    std::string urlDisp = st.running
        ? ("http://" + st.ipAddress + ":" + std::to_string(st.port))
        : (st.lastError.empty() ? "Server stopped" : st.lastError);
    ren.drawText(draw::ellipsize(urlDisp, m_fonts.heading, urlCard.width - 36.f),
                 {urlCard.x + 18.f, urlCard.y + 30.f}, &m_fonts.heading,
                 st.running ? pal.accentMint : pal.textSecondary);

    ren.drawText("6-CHAR ACCESS PIN", {urlCard.x + 18.f, urlCard.y + 66.f}, &m_fonts.micro, pal.textMuted);
    std::string pinDisp = st.token.empty() ? "------" : st.token;
    ren.drawText(pinDisp, {urlCard.x + 162.f, urlCard.y + 61.f}, &m_fonts.heading, pal.textPrimary);

    if (!st.activeGameTitle.empty()) {
        std::string gTxt = "Target Game: " + draw::ellipsize(st.activeGameTitle, m_fonts.micro, urlCard.width - 260.f);
        nxui::Vec2 gsz = m_fonts.micro.measure(gTxt);
        ren.drawText(gTxt, {urlCard.right() - gsz.x - 16.f, urlCard.y + 68.f}, &m_fonts.micro, pal.textSecondary);
    }

    // Capabilities Card
    const nxui::Rect featCard{rx, urlCard.bottom() + 14.f, rw, 152.f};
    ren.drawRoundedRect(featCard, pal.cardSubtle, 18.f);
    ren.drawRoundedRectOutline(featCard, pal.cardDivider, 18.f, 1.0f);
    ren.drawText("WHAT YOU CAN DO FROM YOUR PHONE", {featCard.x + 18.f, featCard.y + 12.f}, &m_fonts.micro, pal.accentMint);

    struct Feat { uint32_t glyph; const char* text; nxui::Color col; };
    const Feat feats[3] = {
        {draw::icon::kKey,      "Paste SteamGridDB, RetroAchievements & Discord API keys", pal.accentMint},
        {draw::icon::kHeroView, "Upload Home Wallpapers, Lock Screens & Custom Heroes/Logos (auto HEIC/WebP)", pal.badgeTime},
        {draw::icon::kSnapshots,   "Browse & download Snapshots screenshots and MP4 gameplay videos", pal.badgeTrophy},
    };
    float fy = featCard.y + 40.f;
    for (const auto& f : feats) {
        draw::drawGlyphCentered(ren, m_fonts.icons, f.glyph, {featCard.x + 28.f, fy + 10.f}, f.col, 19.f);
        ren.drawText(draw::ellipsize(f.text, m_fonts.small, featCard.width - 62.f),
                     {featCard.x + 48.f, fy + 2.f}, &m_fonts.small, pal.textPrimary);
        fy += 35.f;
    }

    // Live Last-Event Banner
    const nxui::Rect evBanner{rx, featCard.bottom() + 14.f, rw, 44.f};
    const bool flash = (m_companionEventFlash > 0.05f && !m_companionLastEvent.empty());
    ren.drawRoundedRect(evBanner,
                        flash ? pal.accentMint.withAlpha(0.24f) : pal.cardSubtle, 14.f);
    ren.drawRoundedRectOutline(evBanner,
                               flash ? pal.accentMint : pal.cardDivider, 14.f, flash ? 1.8f : 1.0f);
    draw::drawGlyphCentered(ren, m_fonts.icons,
                            flash ? draw::icon::kCheckCircle : draw::icon::kWifi,
                            {evBanner.x + 22.f, evBanner.center().y},
                            flash ? pal.accentMint : pal.textMuted, 18.f);
    const std::string evTxt = m_companionLastEvent.empty()
        ? "Waiting for phone connection — scan the QR code to begin..."
        : ("Last Event: " + m_companionLastEvent);
    ren.drawText(draw::ellipsize(evTxt, m_fonts.small, evBanner.width - 52.f),
                 {evBanner.x + 42.f, evBanner.center().y - 8.f},
                 &m_fonts.small, flash ? pal.accentMint : pal.textSecondary);

    // Bottom 3 Action Buttons: Restart / Stop / Close
    const float btnY = card.bottom() - 88.f;
    const float btnH = 46.f;
    const float gap = 16.f;
    const float btnW = (card.width - 68.f - gap * 2.f) / 3.f;
    m_companionRestartRect = {card.x + 34.f, btnY, btnW, btnH};
    m_companionStopRect    = {m_companionRestartRect.right() + gap, btnY, btnW, btnH};
    s_companionCloseRect   = {m_companionStopRect.right() + gap, btnY, btnW, btnH};

    auto drawBtn = [&](const nxui::Rect& r, int idx, uint32_t glyph, const char* lbl, const nxui::Color& col) {
        const bool foc = (m_companionCursor == idx);
        ren.drawRoundedRect(r, foc ? col : col.withAlpha(0.16f), 23.f);
        ren.drawRoundedRectOutline(r, col, 23.f, foc ? 2.2f : 1.2f);
        nxui::Vec2 sz = m_fonts.body.measure(lbl);
        const float cx = r.center().x - (sz.x + 28.f) * 0.5f;
        draw::drawGlyphCentered(ren, m_fonts.icons, glyph, {cx + 10.f, r.center().y},
                                foc ? nxui::Color::white() : col, 20.f);
        ren.drawText(lbl, {cx + 26.f, r.center().y - sz.y * 0.5f - 0.5f},
                     &m_fonts.body, foc ? nxui::Color::white() : pal.textPrimary);
    };

    drawBtn(m_companionRestartRect, 0, draw::icon::kRefresh, "Y  Restart / New PIN", pal.accentMint);
    drawBtn(m_companionStopRect,    1, st.running ? draw::icon::kClose : draw::icon::kPlay,
            st.running ? "X  Stop Server" : "X  Start Server",
            st.running ? nxui::Color(0xF25C68FFu) : pal.badgeTime);
    drawBtn(s_companionCloseRect,   2, draw::icon::kBack, "B  Close & Stop", pal.textSecondary);

    ren.drawText("Closing this window stops the LAN server cleanly so no port lingers in the background.",
                 {card.x + 34.f, card.bottom() - 28.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// 8. v2.0 "PICK FOR ME" WEIGHTED BACKLOG ROULETTE
// ═════════════════════════════════════════════════════════════════════════════

namespace {
bool containsWordToken(const std::string& hay, const char* word) {
    const size_t wlen = std::strlen(word);
    if (wlen == 0 || hay.size() < wlen) return false;
    size_t pos = 0;
    while ((pos = hay.find(word, pos)) != std::string::npos) {
        const bool leftOk = (pos == 0) || !std::isalpha(static_cast<unsigned char>(hay[pos - 1]));
        const bool rightOk = (pos + wlen >= hay.size()) || !std::isalpha(static_cast<unsigned char>(hay[pos + wlen]));
        if (leftOk && rightOk) return true;
        pos += 1;
    }
    return false;
}

bool isExcludedPickUtility(const LibraryEntry& e) {
    if (e.kind == EntryKind::HomebrewNro) return true;
    if (e.kind == EntryKind::TicoRom) return false; // Playable retro ROMs are always eligible

    static constexpr const char* kSubstrTokens[] = {
        "hbmenu", "homebrew menu", "sphaira", "tinfoil", "awoo", "goldleaf",
        "jksv", "chrysalis", "cardsnx", "switchu", "heliumnx",
        "fizeau", "sys-clk", "edizon", "ftpd", "retroarch",
        "aio-switch-updater", "nxdumptool", "checkpoint", "daybreak",
        "tinwoo", "hekate", "chromium", "browsenx", "netsurf", "brewser",
        "tinleaf", "lithium", "nx-shell", "nxshell", "moonlightnx", "chiaki",
        "sysdvr", "nxmp", "switchfin", "youtube", "crunchyroll",
        "dbinx", "ticonx",
    };
    static constexpr const char* kWordTokens[] = {
        "dbi", "tico", "hulu", "moonlight", "breeze", "twitch",
    };

    auto matches = [&](const std::string& raw) -> bool {
        if (raw.empty()) return false;
        const std::string lo = toLowerAsciiModal(raw);
        for (const char* tok : kSubstrTokens) {
            if (lo.find(tok) != std::string::npos) return true;
        }
        for (const char* tok : kWordTokens) {
            if (containsWordToken(lo, tok)) return true;
        }
        return false;
    };

    return matches(e.title) || matches(e.englishTitle);
}

void rebuildPickPoolAndSpin(Config& cfg,
                            LibraryManager& lib,
                            SystemInfo& sys,
                            PickForMeFilter filter,
                            std::vector<std::string>& outKeys,
                            std::vector<float>& outWeights,
                            bool& outSpinning,
                            float& outWheelPos,
                            float& outVelocity,
                            int& outWinnerIdx,
                            std::string& outWinnerKey,
                            std::string& outReason,
                            int& outLastTickIdx,
                            float& outRevealAnim) {
    const std::string prevWinner = outWinnerKey;
    outKeys.clear();
    outWeights.clear();
    outWinnerIdx = -1;
    outWinnerKey.clear();
    outReason.clear();
    outSpinning = false;
    outVelocity = 0.f;
    outRevealAnim = 0.f;

    const auto playMap = sys.playSecondsSnapshot();
    const auto ticoPlayMap = sys.ticoPlaySecondsSnapshot();

    auto playSecFor = [&](const LibraryEntry& e) -> uint64_t {
        if (e.kind == EntryKind::TicoRom && !e.key.empty()) {
            auto it = ticoPlayMap.find(e.key);
            return (it != ticoPlayMap.end()) ? it->second : 0;
        }
        if (e.titleId == 0) return 0;
        auto it = playMap.find(e.titleId);
        return (it != playMap.end()) ? it->second : 0;
    };

    for (const auto& up : lib.allItems()) {
        if (!up || up->kind == EntryKind::Folder) continue;
        if (up->kind == EntryKind::HomebrewNro) continue;
        if (cfg.isPubliclyExcluded(up->key)) continue;
        if (isExcludedPickUtility(*up)) continue;

        const uint64_t psec = playSecFor(*up);
        const uint8_t st = cfg.getGameStatus(up->key);
        const bool fav = (up->titleId != 0 && cfg.isFavorite(up->titleId));

        bool match = false;
        switch (filter) {
            case PickForMeFilter::All:
                match = (st != static_cast<uint8_t>(GameStatus::Dropped));
                break;
            case PickForMeFilter::Unplayed:
                match = (psec == 0 && st != static_cast<uint8_t>(GameStatus::Beaten) &&
                         st != static_cast<uint8_t>(GameStatus::Perfect) &&
                         st != static_cast<uint8_t>(GameStatus::Dropped));
                break;
            case PickForMeFilter::Under5h:
                match = (psec < 5ULL * 3600ULL && st != static_cast<uint8_t>(GameStatus::Dropped));
                break;
            case PickForMeFilter::Switch:
                match = (up->kind == EntryKind::SwitchTitle);
                break;
            case PickForMeFilter::Retro:
                // V1-C02: Side-effect-free predicate (never call lib.buildView() here — it wipes m_visible folders!)
                match = lib.isRetroEntry(*up);
                break;
            case PickForMeFilter::Favorites:
                match = fav;
                break;
            case PickForMeFilter::Backlog:
                match = (st == static_cast<uint8_t>(GameStatus::Backlog));
                break;
            default:
                match = true;
                break;
        }
        if (!match) continue;

        float w = 1.0f;
        if (st == static_cast<uint8_t>(GameStatus::Backlog))      w *= 3.0f;
        else if (st == static_cast<uint8_t>(GameStatus::Playing)) w *= 1.8f;
        else if (st == static_cast<uint8_t>(GameStatus::Beaten) ||
                 st == static_cast<uint8_t>(GameStatus::Perfect)) w *= 0.35f;
        else if (st == static_cast<uint8_t>(GameStatus::Dropped)) w *= 0.15f;

        if (psec == 0)                     w *= 2.4f;
        else if (psec < 2ULL * 3600ULL)    w *= 1.8f;
        else if (psec < 5ULL * 3600ULL)    w *= 1.3f;

        if (fav) w *= 1.4f;
        if (up->key == prevWinner) w *= 0.25f;

        outKeys.push_back(up->key);
        outWeights.push_back(std::max(0.05f, w));
    }

    if (outKeys.empty()) return;

    static std::mt19937 rng([] {
        std::random_device rd;
        return static_cast<uint32_t>(rd() ^ static_cast<uint32_t>(armGetSystemTick()));
    }());
    std::discrete_distribution<int> dist(outWeights.begin(), outWeights.end());
    int winner = dist(rng);
    if (outKeys.size() > 1 && outKeys[winner] == prevWinner) {
        winner = dist(rng);
    }
    outWinnerIdx = winner;
    outWinnerKey = outKeys[winner];

    // Build human-readable recommendation reason pill
    if (const LibraryEntry* we = lib.findByKey(outWinnerKey)) {
        const uint64_t psec = playSecFor(*we);
        const uint8_t st = cfg.getGameStatus(we->key);
        const bool fav = (we->titleId != 0 && cfg.isFavorite(we->titleId));
        if (st == static_cast<uint8_t>(GameStatus::Backlog) && psec == 0) {
            outReason = "Unplayed in your Backlog";
        } else if (st == static_cast<uint8_t>(GameStatus::Backlog)) {
            outReason = "Waiting in your Backlog";
        } else if (st == static_cast<uint8_t>(GameStatus::Playing)) {
            outReason = "Jump back into Playing";
        } else if (psec == 0) {
            outReason = "Unplayed gem ready to start";
        } else if (psec < 2ULL * 3600ULL) {
            outReason = "Under 2h played — barely started";
        } else if (psec < 5ULL * 3600ULL) {
            outReason = "Under 5h played";
        } else if (fav) {
            outReason = "Favorite pick";
        } else if (we->kind == EntryKind::TicoRom) {
            outReason = we->platform + " classic";
        } else {
            outReason = "Haven't played in a while";
        }
    }

    const int n = static_cast<int>(outKeys.size());
    if (n == 1) {
        outWheelPos = 0.f;
        outSpinning = false;
        outRevealAnim = 0.01f;
        return;
    }

    // V1-M15: O(1) bounded spin distance (24..34 tiles regardless of pool size!) landing cleanly on outWinnerIdx
    const int desiredSteps = 24 + static_cast<int>(rng() % 11u);
    int startMod = (outWinnerIdx - desiredSteps) % n;
    if (startMod < 0) startMod += n;
    outWheelPos = static_cast<float>(startMod);
    const float targetPos = outWheelPos + static_cast<float>(desiredSteps);
    const float totalDist = static_cast<float>(desiredSteps);
    s_pickTargetPos = targetPos;
    s_pickDecel = 15.f;
    outVelocity = std::sqrt(2.f * s_pickDecel * totalDist);
    outLastTickIdx = static_cast<int>(std::floor(outWheelPos + 0.5f));
    outSpinning = true;
}
} // namespace

void ChrysalisApp::openPickForMe() {
    m_quickDrawerSlide = 0.f;
    m_overlay = OverlayScreen::PickForMe;
    m_pickFilter = PickForMeFilter::All;
    m_pickWheelPos = 0.f;
    rebuildPickPoolAndSpin(m_cfg, m_lib, m_sys, m_pickFilter,
                           m_pickPoolKeys, m_pickPoolWeights, m_pickSpinning,
                           m_pickWheelPos, m_pickVelocity, m_pickWinnerIdx,
                           m_pickWinnerKey, m_pickReason, m_pickLastTickIdx, m_pickRevealAnim);
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::handlePickForMeInput(const NavDirs& nav, float dt) {
    auto& in = app().input();

    // Update roulette reel deceleration physics
    if (m_pickSpinning && !m_pickPoolKeys.empty()) {
        const float step = std::min(dt, 0.05f);
        const float nextV = std::max(0.f, m_pickVelocity - s_pickDecel * step);
        m_pickWheelPos += 0.5f * (m_pickVelocity + nextV) * step;
        m_pickVelocity = nextV;

        const int tickIdx = static_cast<int>(std::floor(m_pickWheelPos + 0.5f));
        if (tickIdx != m_pickLastTickIdx) {
            m_pickLastTickIdx = tickIdx;
            m_audio.play(SoundId::Move);
            triggerHapticTick(0.06f, 10);
        }

        if (m_pickVelocity <= 0.05f || m_pickWheelPos >= s_pickTargetPos - 0.02f) {
            m_pickWheelPos = s_pickTargetPos;
            m_pickVelocity = 0.f;
            m_pickSpinning = false;
            m_pickRevealAnim = 0.01f;
            m_audio.play(SoundId::GiftUnwrap);
            triggerHapticTick(0.12f, 18);
        }
    } else if (!m_pickSpinning && m_pickWinnerIdx >= 0 && m_pickRevealAnim < 1.f) {
        m_pickRevealAnim = std::min(1.f, m_pickRevealAnim + dt * 3.8f);
    }

    if (in.isDown(nxui::Button::B)) {
        m_pickSpinning = false;
        m_overlay = OverlayScreen::None;
        m_audio.play(SoundId::Back);
        return;
    }

    auto setFilterAndSpin = [&](PickForMeFilter nextF) {
        m_pickFilter = nextF;
        m_pickWheelPos = 0.f;
        rebuildPickPoolAndSpin(m_cfg, m_lib, m_sys, m_pickFilter,
                               m_pickPoolKeys, m_pickPoolWeights, m_pickSpinning,
                               m_pickWheelPos, m_pickVelocity, m_pickWinnerIdx,
                               m_pickWinnerKey, m_pickReason, m_pickLastTickIdx, m_pickRevealAnim);
        m_audio.play(SoundId::Tab);
    };

    constexpr int kFilterCnt = static_cast<int>(PickForMeFilter::Count);
    if (in.isDown(nxui::Button::L) || nav.left) {
        int nf = (static_cast<int>(m_pickFilter) + kFilterCnt - 1) % kFilterCnt;
        setFilterAndSpin(static_cast<PickForMeFilter>(nf));
        return;
    }
    if (in.isDown(nxui::Button::R) || nav.right) {
        int nf = (static_cast<int>(m_pickFilter) + 1) % kFilterCnt;
        setFilterAndSpin(static_cast<PickForMeFilter>(nf));
        return;
    }

    bool touchSpin = false;
    bool touchLaunch = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        for (int i = 0; i < kFilterCnt; ++i) {
            if (m_pickFilterRects[i].width > 0.f && m_pickFilterRects[i].contains(tx, ty)) {
                setFilterAndSpin(static_cast<PickForMeFilter>(i));
                return;
            }
        }
        if (m_pickSpinBtnRect.contains(tx, ty))   touchSpin = true;
        if (m_pickLaunchBtnRect.contains(tx, ty)) touchLaunch = true;
    }

    if (in.isDown(nxui::Button::Y) || touchSpin) {
        rebuildPickPoolAndSpin(m_cfg, m_lib, m_sys, m_pickFilter,
                               m_pickPoolKeys, m_pickPoolWeights, m_pickSpinning,
                               m_pickWheelPos, m_pickVelocity, m_pickWinnerIdx,
                               m_pickWinnerKey, m_pickReason, m_pickLastTickIdx, m_pickRevealAnim);
        m_audio.play(SoundId::Select);
        return;
    }

    if (in.isDown(nxui::Button::A) || touchLaunch) {
        if (m_pickSpinning) {
            // Fast-snap to winner cleanly
            m_pickWheelPos = s_pickTargetPos;
            m_pickVelocity = 0.f;
            m_pickSpinning = false;
            m_pickRevealAnim = 0.01f;
            m_audio.play(SoundId::GiftUnwrap);
            triggerHapticTick(0.12f, 18);
            return;
        }
        if (!m_pickWinnerKey.empty()) {
            if (const LibraryEntry* winner = m_lib.findByKey(m_pickWinnerKey)) {
                LibraryEntry snap{};
                snap.kind         = winner->kind;
                snap.key          = winner->key;
                snap.title        = winner->title;
                snap.englishTitle = winner->englishTitle;
                snap.platform     = winner->platform;
                snap.titleId      = winner->titleId;
                snap.nroPath      = winner->nroPath;
                snap.romPath      = winner->romPath;
                snap.ticoSystem   = winner->ticoSystem;
                m_overlay = OverlayScreen::None;
                m_settingsOpen = false;
                m_settingsSlide = 0.f;
                triggerHapticTick(0.10f, 16);
                launchSelectedEntry(snap);
            }
        }
    }
}

void ChrysalisApp::renderPickForMeModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.74f));

    const nxui::Rect card{76.f, 44.f, kScreenW - 152.f, kScreenH - 88.f};
    draw::drawShadow(ren, card, 28.f, 0.44f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 2.0f);

    // Header
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kShuffle,
                            {card.x + 38.f, card.y + 38.f}, pal.accentMint, 28.f);
    ren.drawText("Pick for Me", {card.x + 64.f, card.y + 20.f}, &m_fonts.title, pal.textPrimary);
    std::string poolInfo = "Weighted Backlog Roulette  •  " + std::to_string(m_pickPoolKeys.size()) + " eligible titles";
    ren.drawText(poolInfo, {card.x + 64.f, card.y + 54.f}, &m_fonts.small, pal.textSecondary);

    // Filter Chips Row (m_pickFilterRects[7])
    constexpr int kFilterCnt = static_cast<int>(PickForMeFilter::Count);
    float fx = card.x + 26.f;
    const float fy = card.y + 84.f;
    for (int i = 0; i < kFilterCnt; ++i) {
        const auto f = static_cast<PickForMeFilter>(i);
        const char* lbl = pickForMeFilterLabel(f);
        nxui::Vec2 sz = m_fonts.small.measure(lbl);
        const float w = sz.x + 28.f;
        const nxui::Rect pr{fx, fy, w, 32.f};
        m_pickFilterRects[i] = pr;
        const bool act = (m_pickFilter == f);
        ren.drawRoundedRect(pr, act ? pal.accentMint : pal.cardSubtle, 16.f);
        if (!act) ren.drawRoundedRectOutline(pr, pal.cardDivider, 16.f, 1.f);
        ren.drawText(lbl, {pr.center().x - sz.x * 0.5f, pr.center().y - sz.y * 0.5f - 0.5f},
                     &m_fonts.small, act ? nxui::Color::white() : pal.textPrimary);
        fx += w + 8.f;
    }

    ren.drawRect({card.x + 26.f, fy + 44.f, card.width - 52.f, 1.f}, pal.cardDivider);

    m_pickLaunchBtnRect = {};
    m_pickSpinBtnRect = {};

    const int n = static_cast<int>(m_pickPoolKeys.size());
    if (n == 0) {
        draw::drawEmptyStateCard(ren, m_fonts.body, m_theme,
                                 {card.x + 140.f, fy + 92.f, card.width - 280.f, 320.f},
                                 "No Games Match This Filter",
                                 "Try switching filter chips above (e.g. All Games, Switch, or Unplayed), or tag games as Backlog in Game Details!",
                                 "L / R  Switch Filter");
        ren.drawText("L / R / Tap: Switch Filter   •   B: Close",
                     {card.x + 28.f, card.bottom() - 28.f}, &m_fonts.micro, pal.textMuted);
        return;
    }

    // Roulette Reel Viewport
    const nxui::Rect reel{card.x + 26.f, fy + 62.f, card.width - 52.f, 198.f};
    ren.drawRoundedRect(reel, pal.cardSubtle, 22.f);
    ren.drawRoundedRectOutline(reel, pal.cardDivider, 22.f, 1.2f);

    ren.pushClipRect(reel.shrunk(4.f));
    const float tileSz = 148.f;
    const float tileStep = 176.f;
    const int centerSlot = static_cast<int>(std::floor(m_pickWheelPos + 0.5f));
    const float frac = m_pickWheelPos - static_cast<float>(centerSlot);

    for (int d = -4; d <= 4; ++d) {
        int slot = centerSlot + d;
        int idx = slot % n;
        if (idx < 0) idx += n;
        const float distFromCenter = static_cast<float>(d) - frac;
        const float absDist = std::abs(distFromCenter);
        const float scale = std::clamp(1.06f - absDist * 0.10f, 0.78f, 1.08f);
        const float sz = tileSz * scale;
        const float cx = reel.center().x + distFromCenter * tileStep;
        const float cy = reel.center().y;
        const nxui::Rect tr{cx - sz * 0.5f, cy - sz * 0.5f, sz, sz};

        const LibraryEntry* e = m_lib.findByKey(m_pickPoolKeys[idx]);
        if (e) {
            m_lib.requestIcon(*const_cast<LibraryEntry*>(e));
            const bool isCenter = (absDist < 0.45f);
            draw::drawChrysalisGameTile(ren, tr, *e, isCenter && !m_pickSpinning, m_time, pal, m_fonts,
                                     m_cfg.isFavorite(e->titleId), -1, isEntrySuspended(*e), false,
                                     m_cfg.showPlatformBadges, m_cfg.getGameStatus(e->key));
        }
    }
    ren.popClipRect();

    // Center Spotlight Frame + Top/Bottom Pointer Pips
    const nxui::Rect spot{reel.center().x - 82.f, reel.center().y - 82.f, 164.f, 164.f};
    ren.drawRoundedRectOutline(spot, pal.accentMint, 24.f, m_pickSpinning ? 2.5f : 3.5f);
    ren.drawRoundedRect({reel.center().x - 16.f, reel.y + 4.f, 32.f, 6.f}, pal.accentMint, 3.f);
    ren.drawRoundedRect({reel.center().x - 16.f, reel.bottom() - 10.f, 32.f, 6.f}, pal.accentMint, 3.f);

    // Winner Reveal Panel
    const nxui::Rect winCard{card.x + 26.f, reel.bottom() + 18.f, card.width - 52.f, 152.f};
    const float pop = m_pickSpinning ? 0.f : std::clamp(m_pickRevealAnim, 0.f, 1.f);
    ren.drawRoundedRect(winCard,
                        pop > 0.1f ? pal.accentMint.withAlpha(0.11f * pop) : pal.cardSubtle, 22.f);
    ren.drawRoundedRectOutline(winCard,
                               pop > 0.1f ? pal.accentMint.withAlpha(0.65f * pop) : pal.cardDivider,
                               22.f, pop > 0.1f ? 1.8f : 1.0f);

    if (m_pickSpinning) {
        const std::string spinningTxt = "Spinning your weighted library...";
        nxui::Vec2 sz = m_fonts.heading.measure(spinningTxt);
        ren.drawText(spinningTxt, {winCard.center().x - sz.x * 0.5f, winCard.center().y - 12.f},
                     &m_fonts.heading, pal.accentMint);
    } else if (const LibraryEntry* winner = m_lib.findByKey(m_pickWinnerKey)) {
        m_lib.requestIcon(*const_cast<LibraryEntry*>(winner));
        const float icSz = 104.f + 6.f * std::sin(pop * 3.14159f);
        const nxui::Rect icR{winCard.x + 22.f, winCard.center().y - icSz * 0.5f, icSz, icSz};
        draw::drawChrysalisGameTile(ren, icR, *winner, true, m_time, pal, m_fonts,
                                 m_cfg.isFavorite(winner->titleId), -1, isEntrySuspended(*winner), false,
                                 m_cfg.showPlatformBadges, m_cfg.getGameStatus(winner->key));

        const float tx = icR.right() + 22.f;
        const float maxTextW = winCard.width - 420.f;
        std::string wTitle = LibraryManager::displayTitle(*winner, m_cfg);
        ren.drawText(draw::ellipsize(wTitle, m_fonts.title, maxTextW),
                     {tx, winCard.y + 22.f}, &m_fonts.title, pal.textPrimary);

        // V1-M30: Cache winner playtime per (key, statsRevision) — zero per-frame getGameActivity() lock!
        const uint64_t sRev = m_sys.statsRevision();
        if (m_pickCachedWinnerKey != winner->key || m_pickWinnerStatsRev != sRev) {
            m_pickCachedWinnerKey = winner->key;
            m_pickWinnerStatsRev = sRev;
            if (winner->kind == EntryKind::TicoRom && !winner->key.empty()) {
                m_pickWinnerPlaySec = m_sys.getTicoActivity(winner->key).totalPlaySec;
            } else {
                m_pickWinnerPlaySec = (winner->titleId != 0) ? m_sys.getGameActivity(winner->titleId).totalPlaySec : 0;
            }
        }
        std::string meta = winner->platform + "   •   " +
                           (m_pickWinnerPlaySec > 0 ? ("Played " + SystemInfo::formatDuration(m_pickWinnerPlaySec))
                                                    : "Unplayed");
        ren.drawText(draw::ellipsize(meta, m_fonts.body, maxTextW),
                     {tx, winCard.y + 62.f}, &m_fonts.body, pal.textSecondary);

        // Human-readable Reason Pill + Status Badge
        float px = tx;
        const float py = winCard.y + 98.f;
        if (!m_pickReason.empty()) {
            px += draw::drawStatPill(ren, px, py, 30.f, pal.accentMint, draw::icon::kSparkle,
                                     m_pickReason, m_fonts) + 10.f;
        }
        const uint8_t gst = m_cfg.getGameStatus(winner->key);
        if (gst >= 1 && gst <= 5) {
            draw::drawGameStatusStatPill(ren, px, py, 30.f, gst, m_fonts);
        }

        // Right-side 1-tap Action Buttons: Launch Now + Spin Again
        m_pickLaunchBtnRect = {winCard.right() - 216.f, winCard.y + 24.f, 194.f, 48.f};
        m_pickSpinBtnRect   = {winCard.right() - 216.f, winCard.y + 84.f, 194.f, 44.f};

        ren.drawRoundedRect(m_pickLaunchBtnRect, pal.accentMint, 24.f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPlay,
                                {m_pickLaunchBtnRect.x + 28.f, m_pickLaunchBtnRect.center().y},
                                nxui::Color::white(), 22.f);
        ren.drawText("A  Launch Now", {m_pickLaunchBtnRect.x + 48.f, m_pickLaunchBtnRect.center().y - 9.f},
                     &m_fonts.body, nxui::Color::white());

        ren.drawRoundedRect(m_pickSpinBtnRect, pal.cardBg, 22.f);
        ren.drawRoundedRectOutline(m_pickSpinBtnRect, pal.accentMint, 22.f, 1.5f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kShuffle,
                                {m_pickSpinBtnRect.x + 28.f, m_pickSpinBtnRect.center().y},
                                pal.accentMint, 20.f);
        ren.drawText("Y  Spin Again", {m_pickSpinBtnRect.x + 48.f, m_pickSpinBtnRect.center().y - 9.f},
                     &m_fonts.body, pal.textPrimary);
    }

    ren.drawText("L / R / Left / Right: Filter   •   Y: Spin Again   •   A: Launch Now   •   B: Close",
                 {card.x + 28.f, card.bottom() - 26.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// 9. v2.0 ATMOSPHERE SYSMODULES MANAGER MODAL
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::openSysmodulesModal() {
    m_quickDrawerSlide = 0.f;
    m_overlay = OverlayScreen::Sysmodules;
    m_sysmodules.refresh();
    m_sysmodList = m_sysmodules.modules();
    m_sysmodCursor = 0;
    m_sysmodScroll = 0;
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::handleSysmodulesInput(const NavDirs& nav, float dt) {
    (void)dt;
    auto& in = app().input();

    if (in.isDown(nxui::Button::B)) {
        m_overlay = OverlayScreen::None;
        m_audio.play(SoundId::Back);
        return;
    }

    if (in.isDown(nxui::Button::Y)) {
        m_sysmodules.refresh();
        m_sysmodList = m_sysmodules.modules();
        m_audio.play(SoundId::Select);
        showToast("Rescanned Atmosphère sysmodules", 1.8f);
        return;
    }

    auto triggerRebootPrompt = [&]() {
        if (hasActiveCriticalSdWrite()) {
            showToast("Wait for active transfer/update to finish first!", 2.5f);
            m_audio.play(SoundId::Back);
            return;
        }
        openConfirmModal(
            "Restart to Apply Sysmodules?",
            "Sysmodule boot flags were updated on your microSD card.\n\nReboot now so Atmosphère applies your changes?",
            "Restart Now", false,
            [this]() {
                if (!prepareSafePowerAction()) return;
                if (DaemonBridge::isQLaunchBuild()) m_daemon.rebootConsole();
                else spsmShutdown(true);
            });
    };

    if (m_sysmodules.rebootNeeded() && in.isDown(nxui::Button::X)) {
        triggerRebootPrompt();
        return;
    }

    const int n = static_cast<int>(m_sysmodList.size());
    bool touchToggle = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (m_sysmodules.rebootNeeded() && m_sysmodRebootBtnRect.width > 0.f &&
            m_sysmodRebootBtnRect.contains(tx, ty)) {
            triggerRebootPrompt();
            return;
        }
        constexpr int kMaxVis = 7;
        for (int vis = 0; vis < kMaxVis && (m_sysmodScroll + vis) < n; ++vis) {
            if (m_sysmodRowRects[vis].width > 0.f && m_sysmodRowRects[vis].contains(tx, ty)) {
                m_sysmodCursor = m_sysmodScroll + vis;
                touchToggle = true;
                break;
            }
        }
    }

    if (n == 0) return;
    m_sysmodCursor = std::clamp(m_sysmodCursor, 0, n - 1);
    if (nav.up)   { m_sysmodCursor = (m_sysmodCursor + n - 1) % n; m_audio.play(SoundId::Move); return; }
    if (nav.down) { m_sysmodCursor = (m_sysmodCursor + 1) % n;     m_audio.play(SoundId::Move); return; }

    if (in.isDown(nxui::Button::A) || touchToggle) {
        const SysmoduleInfo mod = m_sysmodList[m_sysmodCursor];
        if (mod.isProtected) {
            m_audio.play(SoundId::Back);
            showToast(mod.name + " is a protected system module and cannot be disabled", 2.6f);
            return;
        }
        std::string err;
        if (m_sysmodules.toggleBoot(mod.tid, &err)) {
            m_sysmodList = m_sysmodules.modules();
            bool nowOn = !mod.bootEnabled;
            SysmoduleInfo updated{};
            if (m_sysmodules.findModule(mod.tid, updated)) nowOn = updated.bootEnabled;
            m_audio.play(nowOn ? SoundId::ToggleOn : SoundId::ToggleOff);
            triggerHapticTick(0.08f, 14);
            showToast(mod.name + (nowOn ? " enabled on boot (reboot to apply)" : " disabled on boot (reboot to apply)"), 2.4f);
        } else {
            m_audio.play(SoundId::Back);
            showToast(err.empty() ? "Failed to update boot2.flag" : err, 2.8f);
        }
    }
}

void ChrysalisApp::renderSysmodulesModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.72f));

    const nxui::Rect card{96.f, 44.f, kScreenW - 192.f, kScreenH - 88.f};
    draw::drawShadow(ren, card, 28.f, 0.44f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 1.8f);

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kTune,
                            {card.x + 38.f, card.y + 40.f}, pal.accentMint, 28.f);
    ren.drawText("Sysmodules Manager", {card.x + 64.f, card.y + 20.f}, &m_fonts.title, pal.textPrimary);

    char subBuf[128]{};
    std::snprintf(subBuf, sizeof(subBuf), "%zu Installed   •   %zu Running   •   %zu Boot Enabled",
                  m_sysmodules.count(), m_sysmodules.runningCount(), m_sysmodules.bootEnabledCount());
    ren.drawText(subBuf, {card.x + 64.f, card.y + 54.f}, &m_fonts.small, pal.textSecondary);
    ren.drawRect({card.x + 26.f, card.y + 84.f, card.width - 52.f, 1.f}, pal.cardDivider);

    float listTopY = card.y + 96.f;
    m_sysmodRebootBtnRect = {};

    if (m_sysmodules.rebootNeeded()) {
        const nxui::Rect ban{card.x + 26.f, listTopY, card.width - 52.f, 46.f};
        ren.drawRoundedRect(ban, pal.badgeTrophy.withAlpha(0.18f), 14.f);
        ren.drawRoundedRectOutline(ban, pal.badgeTrophy, 14.f, 1.4f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kRestart,
                                {ban.x + 24.f, ban.center().y}, pal.badgeTrophy, 20.f);
        ren.drawText("Boot flags changed — reboot your Switch for Atmosphère to apply changes",
                     {ban.x + 44.f, ban.center().y - 8.f}, &m_fonts.small, pal.textPrimary);

        m_sysmodRebootBtnRect = {ban.right() - 164.f, ban.y + 6.f, 152.f, 34.f};
        ren.drawRoundedRect(m_sysmodRebootBtnRect, pal.badgeTrophy, 17.f);
        nxui::Vec2 rsz = m_fonts.small.measure("X  Reboot Now");
        ren.drawText("X  Reboot Now",
                     {m_sysmodRebootBtnRect.center().x - rsz.x * 0.5f,
                      m_sysmodRebootBtnRect.center().y - rsz.y * 0.5f - 0.5f},
                     &m_fonts.small, nxui::Color::white());
        listTopY += 56.f;
    }

    for (auto& r : m_sysmodRowRects) r = {};
    const int n = static_cast<int>(m_sysmodList.size());
    if (n == 0) {
        draw::drawEmptyStateCard(ren, m_fonts.body, m_theme,
                                 {card.x + 140.f, listTopY + 50.f, card.width - 280.f, 300.f},
                                 "No Sysmodules Discovered",
                                 "Atmosphère sysmodules with exefs.nsp under sdmc:/atmosphere/contents/ will appear here.",
                                 "Y  Rescan SD Card");
    } else {
        const float listBotY = card.bottom() - 44.f;
        constexpr float rowH = 62.f;
        const int kMaxVis = std::clamp(static_cast<int>((listBotY - listTopY) / rowH), 1, 7);
        m_sysmodCursor = std::clamp(m_sysmodCursor, 0, n - 1);
        if (m_sysmodCursor < m_sysmodScroll) m_sysmodScroll = m_sysmodCursor;
        if (m_sysmodCursor >= m_sysmodScroll + kMaxVis) m_sysmodScroll = m_sysmodCursor - kMaxVis + 1;
        m_sysmodScroll = std::clamp(m_sysmodScroll, 0, std::max(0, n - kMaxVis));

        const float listW = card.width - 52.f - (n > kMaxVis ? 16.f : 0.f);
        for (int vis = 0; vis < kMaxVis; ++vis) {
            int idx = m_sysmodScroll + vis;
            if (idx >= n) break;
            const auto& mod = m_sysmodList[idx];
            const nxui::Rect rr{card.x + 26.f, listTopY + vis * rowH, listW, rowH - 6.f};
            m_sysmodRowRects[vis] = rr;
            const bool foc = (idx == m_sysmodCursor);

            ren.drawRoundedRect(rr, foc ? pal.accentMint.withAlpha(0.18f) : pal.cardSubtle, 16.f);
            if (foc) ren.drawRoundedRectOutline(rr, pal.accentMint, 16.f, 2.0f);
            else ren.drawRoundedRectOutline(rr, pal.cardDivider, 16.f, 0.9f);

            draw::drawGlyphCentered(ren, m_fonts.icons,
                                    mod.isProtected ? draw::icon::kLock : draw::icon::kCode,
                                    {rr.x + 26.f, rr.center().y},
                                    mod.isProtected ? pal.badgeTrophy : (mod.isRunning ? pal.accentMint : pal.textSecondary),
                                    21.f);

            ren.drawText(draw::ellipsize(mod.name, m_fonts.body, rr.width - 360.f),
                         {rr.x + 52.f, rr.y + 8.f}, &m_fonts.body, pal.textPrimary);
            std::string sub = mod.tidHex;
            if (!mod.description.empty()) sub += "  •  " + mod.description;
            ren.drawText(draw::ellipsize(sub, m_fonts.micro, rr.width - 360.f),
                         {rr.x + 52.f, rr.y + 32.f}, &m_fonts.micro, pal.textMuted);

            // Right-side status badges + Boot pill toggle
            float rightX = rr.right() - 18.f;
            if (mod.isProtected) {
                const nxui::Rect prot{rightX - 96.f, rr.center().y - 12.f, 96.f, 24.f};
                ren.drawRoundedRect(prot, pal.badgeTrophy.withAlpha(0.20f), 12.f);
                ren.drawRoundedRectOutline(prot, pal.badgeTrophy, 12.f, 1.f);
                nxui::Vec2 psz = m_fonts.micro.measure("PROTECTED");
                ren.drawText("PROTECTED",
                             {prot.center().x - psz.x * 0.5f, prot.center().y - psz.y * 0.5f - 0.5f},
                             &m_fonts.micro, pal.badgeTrophy);
                rightX = prot.x - 12.f;
            } else {
                const float togX = rightX - 46.f;
                const float togY = rr.center().y - 12.f;
                draw::drawPillToggle(ren, m_theme, togX, togY, mod.bootEnabled, -1.f, foc);
                nxui::Vec2 bsz = m_fonts.micro.measure("Boot");
                ren.drawText("Boot", {togX - bsz.x - 8.f, rr.center().y - bsz.y * 0.5f},
                             &m_fonts.micro, mod.bootEnabled ? pal.accentMint : pal.textMuted);
                rightX = togX - bsz.x - 20.f;
            }

            if (mod.isRunning) {
                const nxui::Rect runP{rightX - 82.f, rr.center().y - 12.f, 82.f, 24.f};
                ren.drawRoundedRect(runP, nxui::Color(0x25D39428u), 12.f);
                ren.drawRoundedRectOutline(runP, nxui::Color(0x25D394CCu), 12.f, 1.f);
                ren.drawCircle({runP.x + 12.f, runP.center().y}, 3.5f, nxui::Color(0x25D394FFu));
                ren.drawText("RUNNING", {runP.x + 21.f, runP.y + 5.f}, &m_fonts.micro, nxui::Color(0x25D394FFu));
            }
        }

        if (n > kMaxVis) {
            const float scrollFrac = static_cast<float>(m_sysmodScroll) /
                                     static_cast<float>(std::max(1, n - kMaxVis));
            const float visFrac = static_cast<float>(kMaxVis) / static_cast<float>(n);
            draw::drawScrollbar(ren, m_theme,
                                {card.right() - 28.f, listTopY, 6.f, kMaxVis * rowH - 6.f},
                                scrollFrac, visFrac);
        }
    }

    ren.drawText("A / Tap: Toggle Boot Flag   •   Y: Refresh   •   X: Reboot (when needed)   •   B: Close",
                 {card.x + 28.f, card.bottom() - 26.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// 10. v2.0 HB APP STORE .NRO UPDATER MODAL
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::openHbUpdaterModal() {
    m_quickDrawerSlide = 0.f;
    m_overlay = OverlayScreen::HbUpdater;
    m_hbCursor = 0;
    m_hbScroll = 0;
    m_hbFilterUpdatesOnly = false;
    m_hbPkgList = m_hbUpdater.packages();
    m_hbLastRev = m_hbUpdater.revision();
    if (!m_hbUpdater.hasChecked() && !m_hbUpdater.isBusy()) {
        m_hbUpdater.checkForUpdates(false);
    }
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::handleHbUpdaterInput(const NavDirs& nav, float dt) {
    (void)dt;
    auto& in = app().input();

    if (in.isDown(nxui::Button::B)) {
        m_overlay = OverlayScreen::None;
        m_audio.play(SoundId::Back);
        return;
    }

    if (in.isDown(nxui::Button::L) || in.isDown(nxui::Button::R)) {
        m_hbFilterUpdatesOnly = !m_hbFilterUpdatesOnly;
        m_hbCursor = 0;
        m_hbScroll = 0;
        m_audio.play(SoundId::Tab);
        return;
    }

    auto buildFiltered = [&]() -> std::vector<int> {
        std::vector<int> idx;
        for (size_t i = 0; i < m_hbPkgList.size(); ++i) {
            if (!m_hbFilterUpdatesOnly || m_hbPkgList[i].updateAvailable) {
                idx.push_back(static_cast<int>(i));
            }
        }
        return idx;
    };

    auto triggerForceRefresh = [&]() {
        if (m_hbUpdater.isBusy()) {
            m_hbUpdater.cancel();
            m_audio.play(SoundId::Back);
            showToast("Cancelling HB App Store operation...", 2.0f);
        } else {
            m_hbUpdater.checkForUpdates(true);
            m_audio.play(SoundId::Select);
            showToast("Force-refreshing HB App Store catalog...", 2.0f);
        }
    };

    auto triggerUpdateAll = [&]() {
        if (m_hbUpdater.isBusy()) {
            showToast("Already busy — please wait...", 1.8f);
            m_audio.play(SoundId::Back);
            return;
        }
        if (m_lib.moveStatus().active || m_updater.isInstalling()) {
            showToast("Wait for active transfer/update to finish first!", 2.4f);
            m_audio.play(SoundId::Back);
            return;
        }
        const int avail = m_hbUpdater.availableUpdateCount();
        if (avail <= 0) {
            showToast("All installed homebrew apps are up to date!", 2.2f);
            m_audio.play(SoundId::Select);
            return;
        }
        if (m_mtp.isActive()) {
            m_mtp.stop();
            syncExternalConfigAfterMtp(false);
        }
        m_hbUpdater.updateAll();
        triggerHapticTick();
        m_audio.play(SoundId::Select);
        showToast("Updating " + std::to_string(avail) + " homebrew packages...", 2.4f);
    };

    if (in.isDown(nxui::Button::Y)) { triggerForceRefresh(); return; }
    if (in.isDown(nxui::Button::X)) { triggerUpdateAll();    return; }

    auto filtered = buildFiltered();
    const int n = static_cast<int>(filtered.size());

    bool touchAct = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (m_hbCheckBtnRect.contains(tx, ty))      { triggerForceRefresh(); return; }
        if (m_hbUpdateAllBtnRect.contains(tx, ty))  { triggerUpdateAll();    return; }
        if (s_hbFilterRect.contains(tx, ty)) {
            m_hbFilterUpdatesOnly = !m_hbFilterUpdatesOnly;
            m_hbCursor = 0;
            m_hbScroll = 0;
            m_audio.play(SoundId::Tab);
            return;
        }
        constexpr int kMaxVis = 7;
        for (int vis = 0; vis < kMaxVis && (m_hbScroll + vis) < n; ++vis) {
            if (m_hbRowRects[vis].width > 0.f && m_hbRowRects[vis].contains(tx, ty)) {
                m_hbCursor = m_hbScroll + vis;
                touchAct = true;
                break;
            }
        }
    }

    if (n == 0) return;
    m_hbCursor = std::clamp(m_hbCursor, 0, n - 1);
    if (nav.up)   { m_hbCursor = (m_hbCursor + n - 1) % n; m_audio.play(SoundId::Move); return; }
    if (nav.down) { m_hbCursor = (m_hbCursor + 1) % n;     m_audio.play(SoundId::Move); return; }

    if (in.isDown(nxui::Button::A) || touchAct) {
        const auto& pkg = m_hbPkgList[filtered[m_hbCursor]];
        if (m_hbUpdater.isBusy()) {
            showToast("Wait for current download to finish...", 1.8f);
            m_audio.play(SoundId::Back);
            return;
        }
        if (pkg.isProtected) {
            showToast(pkg.title + " is protected — update Chrysalis from Settings", 2.6f);
            m_audio.play(SoundId::Back);
            return;
        }
        if (m_lib.moveStatus().active || m_updater.isInstalling()) {
            showToast("Wait for active transfer/update to finish first!", 2.4f);
            m_audio.play(SoundId::Back);
            return;
        }
        if (m_mtp.isActive()) {
            m_mtp.stop();
            syncExternalConfigAfterMtp(false);
        }
        m_hbUpdater.updatePackage(pkg.pkgName);
        triggerHapticTick();
        m_audio.play(SoundId::Select);
        showToast("Downloading " + pkg.title + " v" + pkg.remoteVersion + "...", 2.4f);
    }
}

void ChrysalisApp::renderHbUpdaterModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.72f));

    const nxui::Rect card{72.f, 38.f, kScreenW - 144.f, kScreenH - 76.f};
    draw::drawShadow(ren, card, 28.f, 0.44f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 1.8f);

    const bool busy = m_hbUpdater.isBusy();
    const int availCnt = m_hbUpdater.availableUpdateCount();

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kDownload,
                            {card.x + 38.f, card.y + 38.f}, pal.accentMint, 28.f);
    ren.drawText("HB App Store Updater", {card.x + 64.f, card.y + 20.f}, &m_fonts.title, pal.textPrimary);

    char subBuf[128]{};
    std::snprintf(subBuf, sizeof(subBuf), "%zu Installed .nro Packages   •   %d Updates Available",
                  m_hbPkgList.size(), availCnt);
    ren.drawText(subBuf, {card.x + 64.f, card.y + 54.f}, &m_fonts.small, pal.textSecondary);

    // Top-right Controls: Filter Pill + [Y] Force Refresh + [X] Update All
    m_hbUpdateAllBtnRect = {card.right() - 196.f, card.y + 22.f, 170.f, 36.f};
    m_hbCheckBtnRect     = {m_hbUpdateAllBtnRect.x - 178.f, card.y + 22.f, 168.f, 36.f};
    s_hbFilterRect       = {m_hbCheckBtnRect.x - 168.f, card.y + 22.f, 158.f, 36.f};

    ren.drawRoundedRect(s_hbFilterRect, pal.cardSubtle, 18.f);
    ren.drawRoundedRectOutline(s_hbFilterRect, pal.cardDivider, 18.f, 1.f);
    const char* fLbl = m_hbFilterUpdatesOnly ? "L/R: Updates Only" : "L/R: All Apps";
    nxui::Vec2 fsz = m_fonts.micro.measure(fLbl);
    ren.drawText(fLbl, {s_hbFilterRect.center().x - fsz.x * 0.5f, s_hbFilterRect.center().y - fsz.y * 0.5f},
                 &m_fonts.micro, m_hbFilterUpdatesOnly ? pal.accentMint : pal.textPrimary);

    ren.drawRoundedRect(m_hbCheckBtnRect, pal.badgeTime.withAlpha(0.18f), 18.f);
    ren.drawRoundedRectOutline(m_hbCheckBtnRect, pal.badgeTime, 18.f, 1.2f);
    const char* cLbl = busy ? "Y  Cancel" : "Y  Force Refresh";
    nxui::Vec2 csz = m_fonts.micro.measure(cLbl);
    ren.drawText(cLbl, {m_hbCheckBtnRect.center().x - csz.x * 0.5f, m_hbCheckBtnRect.center().y - csz.y * 0.5f},
                 &m_fonts.micro, pal.textPrimary);

    const bool canUpAll = (!busy && availCnt > 0);
    ren.drawRoundedRect(m_hbUpdateAllBtnRect, canUpAll ? pal.accentMint : pal.cardSubtle, 18.f);
    if (!canUpAll) ren.drawRoundedRectOutline(m_hbUpdateAllBtnRect, pal.cardDivider, 18.f, 1.f);
    std::string upAllLbl = "X  Update All (" + std::to_string(availCnt) + ")";
    nxui::Vec2 usz = m_fonts.micro.measure(upAllLbl);
    ren.drawText(upAllLbl,
                 {m_hbUpdateAllBtnRect.center().x - usz.x * 0.5f, m_hbUpdateAllBtnRect.center().y - usz.y * 0.5f},
                 &m_fonts.micro, canUpAll ? nxui::Color::white() : pal.textMuted);

    // Status + Progress Bar Strip
    const float barStripY = card.y + 84.f;
    const std::string stTxt = m_hbUpdater.statusText();
    const std::string errTxt = m_hbUpdater.lastError();
    const nxui::Rect progStrip{card.x + 26.f, barStripY, card.width - 52.f, 38.f};
    ren.drawRoundedRect(progStrip, pal.cardSubtle, 12.f);
    if (!errTxt.empty() && !busy) {
        ren.drawText(draw::ellipsize("Error: " + errTxt, m_fonts.micro, progStrip.width - 28.f),
                     {progStrip.x + 14.f, progStrip.center().y - 6.f}, &m_fonts.micro, nxui::Color(0xF25C68FFu));
    } else {
        std::string line = stTxt.empty()
            ? (m_hbUpdater.hasChecked() ? "Ready — select any homebrew package to update or reinstall" : "Checking HB App Store...")
            : stTxt;
        ren.drawText(draw::ellipsize(line, m_fonts.micro, progStrip.width - 250.f),
                     {progStrip.x + 14.f, progStrip.center().y - 6.f}, &m_fonts.micro,
                     busy ? pal.accentMint : pal.textSecondary);
        if (busy) {
            const float pct = std::clamp(m_hbUpdater.progress() / 100.f, 0.f, 1.f);
            const nxui::Rect pb{progStrip.right() - 220.f, progStrip.center().y - 5.f, 160.f, 10.f};
            ren.drawRoundedRect(pb, pal.cardDivider, 5.f);
            if (pct > 0.01f) {
                ren.drawRoundedRect({pb.x, pb.y, std::max(10.f, pb.width * pct), pb.height}, pal.accentMint, 5.f);
            }
            char pbuf[16]{};
            std::snprintf(pbuf, sizeof(pbuf), "%d%%", static_cast<int>(std::round(pct * 100.f)));
            ren.drawText(pbuf, {pb.right() + 10.f, progStrip.center().y - 6.f}, &m_fonts.micro, pal.accentMint);
        }
    }

    std::vector<int> filtered;
    for (size_t i = 0; i < m_hbPkgList.size(); ++i) {
        if (!m_hbFilterUpdatesOnly || m_hbPkgList[i].updateAvailable) {
            filtered.push_back(static_cast<int>(i));
        }
    }

    for (auto& r : m_hbRowRects) r = {};
    const float listTopY = progStrip.bottom() + 12.f;
    const float listBotY = card.bottom() - 40.f;
    const int n = static_cast<int>(filtered.size());

    if (n == 0) {
        draw::drawEmptyStateCard(ren, m_fonts.body, m_theme,
                                 {card.x + 140.f, listTopY + 40.f, card.width - 280.f, 300.f},
                                 busy ? "Scanning Installed Homebrew..."
                                      : (m_hbFilterUpdatesOnly ? "Everything Is Up to Date!" : "No Matched Homebrew Packages"),
                                 busy ? "Comparing /switch/**/*.nro against switch.cdn.fortheusers.org"
                                      : (m_hbFilterUpdatesOnly ? "Press L or R to view all installed HB App Store apps."
                                                               : "Press Y to force refresh the HB App Store catalog."),
                                 busy ? nullptr : (m_hbFilterUpdatesOnly ? "L / R  Show All Apps" : "Y  Force Refresh"));
    } else {
        constexpr float rowH = 62.f;
        const int kMaxVis = std::clamp(static_cast<int>((listBotY - listTopY) / rowH), 1, 7);
        m_hbCursor = std::clamp(m_hbCursor, 0, n - 1);
        if (m_hbCursor < m_hbScroll) m_hbScroll = m_hbCursor;
        if (m_hbCursor >= m_hbScroll + kMaxVis) m_hbScroll = m_hbCursor - kMaxVis + 1;
        m_hbScroll = std::clamp(m_hbScroll, 0, std::max(0, n - kMaxVis));

        const float listW = card.width - 52.f - (n > kMaxVis ? 16.f : 0.f);
        for (int vis = 0; vis < kMaxVis; ++vis) {
            int fIdx = m_hbScroll + vis;
            if (fIdx >= n) break;
            const auto& pkg = m_hbPkgList[filtered[fIdx]];
            const nxui::Rect rr{card.x + 26.f, listTopY + vis * rowH, listW, rowH - 6.f};
            m_hbRowRects[vis] = rr;
            const bool foc = (fIdx == m_hbCursor);

            ren.drawRoundedRect(rr, foc ? pal.accentMint.withAlpha(0.18f) : pal.cardSubtle, 16.f);
            if (foc) ren.drawRoundedRectOutline(rr, pal.accentMint, 16.f, 2.0f);
            else ren.drawRoundedRectOutline(rr, pal.cardDivider, 16.f, 0.9f);

            const uint32_t g = pkg.isProtected ? draw::icon::kLock
                             : pkg.updatedThisSession ? draw::icon::kCheckCircle
                             : pkg.updateAvailable ? draw::icon::kDownload : draw::icon::kCode;
            const nxui::Color gc = pkg.isProtected ? pal.badgeTrophy
                                 : (pkg.updateAvailable || pkg.updatedThisSession) ? pal.accentMint : pal.textSecondary;
            draw::drawGlyphCentered(ren, m_fonts.icons, g, {rr.x + 26.f, rr.center().y}, gc, 21.f);

            std::string titleLine = pkg.title.empty() ? pkg.pkgName : pkg.title;
            ren.drawText(draw::ellipsize(titleLine, m_fonts.body, rr.width - 390.f),
                         {rr.x + 52.f, rr.y + 8.f}, &m_fonts.body, pal.textPrimary);

            std::string subLine = pkg.author.empty() ? pkg.installedPath : ("by " + pkg.author);
            if (!pkg.lastError.empty()) {
                subLine = "Error: " + pkg.lastError;
            } else {
                const std::string szStr = formatKbSize(pkg.filesizeKb);
                if (!szStr.empty()) subLine += "  •  " + szStr;
            }
            ren.drawText(draw::ellipsize(subLine, m_fonts.micro, rr.width - 390.f),
                         {rr.x + 52.f, rr.y + 32.f}, &m_fonts.micro,
                         pkg.lastError.empty() ? pal.textMuted : nxui::Color(0xF25C68FFu));

            // Right Version Transition Pill + Status Badge
            std::string instV = pkg.installedVersion.empty() ? "?" : pkg.installedVersion;
            std::string remV  = pkg.remoteVersion.empty() ? "?" : pkg.remoteVersion;
            std::string verStr = (pkg.updateAvailable && instV != remV)
                ? ("v" + instV + " -> v" + remV)
                : ("v" + instV);
            nxui::Vec2 vsz = m_fonts.small.measure(verStr);
            const float vpW = std::min(220.f, vsz.x + 24.f);
            const nxui::Rect vp{rr.right() - vpW - 110.f, rr.center().y - 13.f, vpW, 26.f};
            ren.drawRoundedRect(vp, pkg.updateAvailable ? pal.accentMint.withAlpha(0.18f) : pal.cardBg, 13.f);
            ren.drawRoundedRectOutline(vp, pkg.updateAvailable ? pal.accentMint : pal.cardDivider, 13.f, 1.f);
            ren.drawText(draw::ellipsize(verStr, m_fonts.small, vp.width - 14.f),
                         {vp.center().x - std::min(vsz.x, vp.width - 14.f) * 0.5f, vp.center().y - vsz.y * 0.5f - 0.5f},
                         &m_fonts.small, pkg.updateAvailable ? pal.accentMint : pal.textSecondary);

            const nxui::Rect badge{rr.right() - 98.f, rr.center().y - 13.f, 84.f, 26.f};
            const char* bTxt = pkg.isProtected ? "PROTECTED"
                             : pkg.updatedThisSession ? "UPDATED"
                             : pkg.updateAvailable ? "UPDATE" : "CURRENT";
            const nxui::Color bCol = pkg.isProtected ? pal.badgeTrophy
                                   : pkg.updatedThisSession ? nxui::Color(0x25D394FFu)
                                   : pkg.updateAvailable ? pal.accentMint : pal.textMuted;
            ren.drawRoundedRect(badge, bCol.withAlpha(pkg.updateAvailable ? 0.90f : 0.18f), 13.f);
            nxui::Vec2 bsz = m_fonts.micro.measure(bTxt);
            ren.drawText(bTxt, {badge.center().x - bsz.x * 0.5f, badge.center().y - bsz.y * 0.5f - 0.5f},
                         &m_fonts.micro, pkg.updateAvailable ? nxui::Color::white() : bCol);
        }

        if (n > kMaxVis) {
            const float scrollFrac = static_cast<float>(m_hbScroll) /
                                     static_cast<float>(std::max(1, n - kMaxVis));
            const float visFrac = static_cast<float>(kMaxVis) / static_cast<float>(n);
            draw::drawScrollbar(ren, m_theme,
                                {card.right() - 28.f, listTopY, 6.f, kMaxVis * rowH - 6.f},
                                scrollFrac, visFrac);
        }
    }

    ren.drawText("A / Tap: Update Package   •   X: Update All   •   Y: Force Refresh   •   L / R: Filter   •   B: Close",
                 {card.x + 28.f, card.bottom() - 24.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// 11. v2.0 CONFIG BACKUP & RESTORE MODAL
// ═════════════════════════════════════════════════════════════════════════════

void ChrysalisApp::openBackupsModal() {
    m_quickDrawerSlide = 0.f;
    m_overlay = OverlayScreen::Backups;
    m_backupList = m_backup.listBackups();
    m_backupCursor = 0;
    m_backupScroll = 0;
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::handleBackupsInput(const NavDirs& nav, float dt) {
    (void)dt;
    auto& in = app().input();

    if (in.isDown(nxui::Button::B)) {
        m_overlay = OverlayScreen::None;
        m_audio.play(SoundId::Back);
        return;
    }

    auto createSnapshot = [&]() {
        // V1-H27: Flush config synchronously before snapshotting on-disk config.json!
        m_cfg.saveSync();
        std::string newId, err;
        if (m_backup.createBackup("manual", &newId, &err)) {
            m_backupList = m_backup.listBackups();
            m_backupCursor = 0;
            m_backupScroll = 0;
            m_audio.play(SoundId::Select);
            triggerHapticTick(0.08f, 14);
            showToast("Created backup snapshot: " + newId, 2.4f);
        } else {
            m_audio.play(SoundId::Back);
            showToast(err.empty() ? "Failed to create backup snapshot" : err, 2.8f);
        }
    };

    if (in.isDown(nxui::Button::Y)) {
        createSnapshot();
        return;
    }

    const int n = static_cast<int>(m_backupList.size());
    bool touchAct = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (m_backupCreateBtnRect.contains(tx, ty)) {
            createSnapshot();
            return;
        }
        constexpr int kMaxVis = 7;
        for (int vis = 0; vis < kMaxVis && (m_backupScroll + vis) < n; ++vis) {
            if (m_backupRowRects[vis].width > 0.f && m_backupRowRects[vis].contains(tx, ty)) {
                m_backupCursor = m_backupScroll + vis;
                touchAct = true;
                break;
            }
        }
    }

    if (n == 0) return;
    m_backupCursor = std::clamp(m_backupCursor, 0, n - 1);
    if (nav.up)   { m_backupCursor = (m_backupCursor + n - 1) % n; m_audio.play(SoundId::Move); return; }
    if (nav.down) { m_backupCursor = (m_backupCursor + 1) % n;     m_audio.play(SoundId::Move); return; }

    if (in.isDown(nxui::Button::X)) {
        const BackupEntry target = m_backupList[m_backupCursor];
        openConfirmModal(
            "Delete Backup Snapshot?",
            "Permanently delete \"" + target.label + "\" (" + target.dateLabel + ") from microSD?",
            "Delete", true,
            [this, target]() {
                std::string err;
                if (m_backup.deleteBackup(target.id, &err)) {
                    m_backupList = m_backup.listBackups();
                    m_backupCursor = std::clamp(m_backupCursor, 0, std::max(0, static_cast<int>(m_backupList.size()) - 1));
                    showToast("Deleted backup snapshot", 2.0f);
                } else {
                    showToast(err.empty() ? "Failed to delete backup" : err, 2.6f);
                }
            });
        return;
    }

    if (in.isDown(nxui::Button::A) || touchAct) {
        const BackupEntry target = m_backupList[m_backupCursor];
        openConfirmModal(
            "Restore Config Snapshot?",
            "Restore \"" + target.label + "\" from " + target.dateLabel + "?\n\nChrysalis will automatically save a pre_restore backup of your current setup first.",
            "Restore Now", false,
            [this, target]() {
                // V1-H27: Flush pending config before pre_restore backup, then reload ALL subsystems!
                m_cfg.saveSync();
                std::string err;
                if (m_backup.restoreBackup(target.id, &err)) {
                    m_cfg.load();
                    m_sgdb.reloadGameOverrides();
                    m_theme.scanPacks();
                    m_theme.apply(m_cfg.visualMode, m_cfg.activeThemePack, app().gpu(), app().renderer());
                    updateDynamicAccent(1.0f);
                    m_heroBlurCacheValid = false;
                    ++m_heroReloadGen;
                    applyAudioSettings();
                    m_sgdb.setOptions(m_cfg.sgdbApiKey, m_cfg.autoFetchSgdb);
                    m_sgdb.setHighQuality(m_cfg.heroHighQuality);
                    m_sgdb.setZeroKeyFallback(m_cfg.zeroKeyArtFallback);
                    m_ra.shutdown();
                    m_ra.initialize(m_cfg.raUsername, m_cfg.raApiKey);
                    m_social.updateConfig(m_cfg);
                    m_daemon.setLockScreenConfig(m_cfg.lockScreenEnabled);
                    m_cachedPillRaRev = ~0ULL;
                    m_cachedDetailsRaRev = ~0ULL;
                    m_cachedGlobalRaRev = ~0ULL;
                    m_cachedPillKey.clear();
                    if (m_lockScreenOpen && !m_cfg.customLockWallpaper.empty()) {
                        loadLockWallpaper();
                    } else {
                        clearLockWallpaper();
                    }
                    invalidateSettingsRowsCache();
                    rebuildVisibleList(true);
                    m_backupList = m_backup.listBackups();
                    m_backupCursor = 0;
                    m_backupScroll = 0;
                    triggerHapticTick(0.10f, 16);
                    showToast("Backup restored & settings reloaded!", 2.6f);
                } else {
                    showToast(err.empty() ? "Failed to restore backup" : err, 2.8f);
                }
            });
    }
}

void ChrysalisApp::renderBackupsModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.72f));

    const nxui::Rect card{104.f, 48.f, kScreenW - 208.f, kScreenH - 96.f};
    draw::drawShadow(ren, card, 28.f, 0.44f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 1.8f);

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSave,
                            {card.x + 38.f, card.y + 40.f}, pal.accentMint, 28.f);
    ren.drawText("Config Backup & Restore", {card.x + 64.f, card.y + 20.f}, &m_fonts.title, pal.textPrimary);
    ren.drawText("Snapshots include config.json, folders, custom order & SteamGridDB game overrides",
                 {card.x + 64.f, card.y + 54.f}, &m_fonts.small, pal.textSecondary);

    m_backupCreateBtnRect = {card.right() - 242.f, card.y + 22.f, 214.f, 38.f};
    ren.drawRoundedRect(m_backupCreateBtnRect, pal.accentMint, 19.f);
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kAdd,
                            {m_backupCreateBtnRect.x + 22.f, m_backupCreateBtnRect.center().y},
                            nxui::Color::white(), 20.f);
    ren.drawText("Y  Create Snapshot",
                 {m_backupCreateBtnRect.x + 40.f, m_backupCreateBtnRect.center().y - 8.f},
                 &m_fonts.small, nxui::Color::white());

    ren.drawRect({card.x + 26.f, card.y + 84.f, card.width - 52.f, 1.f}, pal.cardDivider);

    for (auto& r : m_backupRowRects) r = {};
    const float listTopY = card.y + 98.f;
    const float listBotY = card.bottom() - 42.f;
    const int n = static_cast<int>(m_backupList.size());

    if (n == 0) {
        draw::drawEmptyStateCard(ren, m_fonts.body, m_theme,
                                 {card.x + 140.f, listTopY + 46.f, card.width - 280.f, 300.f},
                                 "No Config Snapshots Yet",
                                 "Create a snapshot anytime to safely back up your Chrysalis layout, folders, favorites & API settings.",
                                 "Y  Create Snapshot Now");
    } else {
        constexpr float rowH = 62.f;
        const int kMaxVis = std::clamp(static_cast<int>((listBotY - listTopY) / rowH), 1, 7);
        m_backupCursor = std::clamp(m_backupCursor, 0, n - 1);
        if (m_backupCursor < m_backupScroll) m_backupScroll = m_backupCursor;
        if (m_backupCursor >= m_backupScroll + kMaxVis) m_backupScroll = m_backupCursor - kMaxVis + 1;
        m_backupScroll = std::clamp(m_backupScroll, 0, std::max(0, n - kMaxVis));

        const float listW = card.width - 52.f - (n > kMaxVis ? 16.f : 0.f);
        for (int vis = 0; vis < kMaxVis; ++vis) {
            int idx = m_backupScroll + vis;
            if (idx >= n) break;
            const auto& bk = m_backupList[idx];
            const nxui::Rect rr{card.x + 26.f, listTopY + vis * rowH, listW, rowH - 6.f};
            m_backupRowRects[vis] = rr;
            const bool foc = (idx == m_backupCursor);

            ren.drawRoundedRect(rr, foc ? pal.accentMint.withAlpha(0.18f) : pal.cardSubtle, 16.f);
            if (foc) ren.drawRoundedRectOutline(rr, pal.accentMint, 16.f, 2.0f);
            else ren.drawRoundedRectOutline(rr, pal.cardDivider, 16.f, 0.9f);

            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kHistory,
                                    {rr.x + 26.f, rr.center().y},
                                    foc ? pal.accentMint : pal.textSecondary, 21.f);

            std::string title = bk.dateLabel.empty() ? bk.id : bk.dateLabel;
            if (!bk.label.empty()) title += "   •   " + bk.label;
            ren.drawText(draw::ellipsize(title, m_fonts.body, rr.width - 330.f),
                         {rr.x + 52.f, rr.y + 8.f}, &m_fonts.body, pal.textPrimary);

            std::string meta = std::to_string(bk.fileCount) + (bk.fileCount == 1 ? " file  •  " : " files  •  ") +
                               LibraryManager::formatBytes(bk.totalBytes);
            ren.drawText(meta, {rr.x + 52.f, rr.y + 32.f}, &m_fonts.micro, pal.textMuted);

            float px = rr.right() - 16.f;
            if (bk.hasSgdbOverrides) {
                const nxui::Rect pill{px - 116.f, rr.center().y - 12.f, 116.f, 24.f};
                ren.drawRoundedRect(pill, pal.badgeTime.withAlpha(0.18f), 12.f);
                ren.drawRoundedRectOutline(pill, pal.badgeTime, 12.f, 1.f);
                nxui::Vec2 sz = m_fonts.micro.measure("SGDB Overrides");
                ren.drawText("SGDB Overrides",
                             {pill.center().x - sz.x * 0.5f, pill.center().y - sz.y * 0.5f - 0.5f},
                             &m_fonts.micro, pal.badgeTime);
                px = pill.x - 10.f;
            }
            if (bk.hasConfig) {
                const nxui::Rect pill{px - 72.f, rr.center().y - 12.f, 72.f, 24.f};
                ren.drawRoundedRect(pill, pal.accentMint.withAlpha(0.18f), 12.f);
                ren.drawRoundedRectOutline(pill, pal.accentMint, 12.f, 1.f);
                nxui::Vec2 sz = m_fonts.micro.measure("Config");
                ren.drawText("Config",
                             {pill.center().x - sz.x * 0.5f, pill.center().y - sz.y * 0.5f - 0.5f},
                             &m_fonts.micro, pal.accentMint);
            }
        }

        if (n > kMaxVis) {
            const float scrollFrac = static_cast<float>(m_backupScroll) /
                                     static_cast<float>(std::max(1, n - kMaxVis));
            const float visFrac = static_cast<float>(kMaxVis) / static_cast<float>(n);
            draw::drawScrollbar(ren, m_theme,
                                {card.right() - 28.f, listTopY, 6.f, kMaxVis * rowH - 6.f},
                                scrollFrac, visFrac);
        }
    }

    ren.drawText("A / Tap: Restore Snapshot   •   Y: Create Snapshot Now   •   X: Delete   •   B: Close",
                 {card.x + 28.f, card.bottom() - 26.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// 12. v2.0 PLAYTIME INSIGHTS & MOST PLAYED VISUAL BAR CHART MODAL
// ═════════════════════════════════════════════════════════════════════════════

namespace {
std::vector<PlayStatSummary> buildPlaytimeRanking(SystemInfo& sys, const LibraryManager& lib, int range) {
    if (range == 0) {
        return sys.topPlayedGames(20);
    }
    // Range 1 = Last 7 Days: aggregate 7-day dailyHours across Switch titles & Tico ROMs
    std::unordered_set<uint64_t> seenTid;
    std::unordered_set<std::string> seenKey;
    std::vector<PlayStatSummary> out;
    auto considerTid = [&](uint64_t tid) {
        if (tid == 0 || !seenTid.insert(tid).second) return;
        const auto act = sys.getGameActivity(tid);
        float hrs = 0.f;
        for (float h : act.dailyHours) hrs += std::max(0.f, h);
        const uint64_t sec7 = static_cast<uint64_t>(std::round(hrs * 3600.f));
        if (sec7 == 0) return;
        PlayStatSummary s{};
        s.titleId = tid;
        s.playTimeSeconds = sec7;
        s.playCount = act.timesPlayed;
        s.lastPlayedTimestamp = act.lastPlayedPosix;
        out.push_back(std::move(s));
    };
    auto considerTico = [&](const std::string& key) {
        if (key.empty() || !seenKey.insert(key).second) return;
        const auto act = sys.getTicoActivity(key);
        float hrs = 0.f;
        for (float h : act.dailyHours) hrs += std::max(0.f, h);
        const uint64_t sec7 = static_cast<uint64_t>(std::round(hrs * 3600.f));
        if (sec7 == 0) return;
        PlayStatSummary s{};
        s.titleId = 0;
        s.entryKey = key;
        s.playTimeSeconds = sec7;
        s.playCount = act.timesPlayed;
        s.lastPlayedTimestamp = act.lastPlayedPosix;
        out.push_back(std::move(s));
    };
    for (const auto& t : sys.topPlayedGames(40)) {
        if (t.titleId != 0) considerTid(t.titleId);
        else if (!t.entryKey.empty()) considerTico(t.entryKey);
    }
    for (const auto& up : lib.allItems()) {
        if (!up) continue;
        if (up->kind == EntryKind::SwitchTitle && up->titleId != 0) considerTid(up->titleId);
        else if (up->kind == EntryKind::TicoRom && !up->key.empty()) considerTico(up->key);
    }
    std::sort(out.begin(), out.end(), [](const PlayStatSummary& a, const PlayStatSummary& b) {
        return a.playTimeSeconds > b.playTimeSeconds;
    });
    if (out.size() > 20) out.resize(20);
    return out;
}
} // namespace

void ChrysalisApp::openPlaytimeChartModal() {
    m_quickDrawerSlide = 0.f;
    m_overlay = OverlayScreen::PlaytimeChart;
    m_playtimeRange = 0;
    m_playtimeTop = buildPlaytimeRanking(m_sys, m_lib, m_playtimeRange);
    m_playtimeOverall = m_sys.getOverallActivity();
    m_playtimeStatsRev = m_sys.statsRevision();
    m_playtimeCursor = 0;
    m_playtimeScroll = 0;
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::handlePlaytimeChartInput(const NavDirs& nav, float dt) {
    (void)dt;
    auto& in = app().input();

    if (in.isDown(nxui::Button::B)) {
        m_overlay = OverlayScreen::None;
        m_audio.play(SoundId::Back);
        return;
    }

    auto setRange = [&](int r) {
        r = std::clamp(r, 0, 1);
        if (r == m_playtimeRange) return;
        m_playtimeRange = r;
        m_playtimeTop = buildPlaytimeRanking(m_sys, m_lib, m_playtimeRange);
        m_playtimeOverall = m_sys.getOverallActivity();
        m_playtimeStatsRev = m_sys.statsRevision();
        m_playtimeCursor = 0;
        m_playtimeScroll = 0;
        m_audio.play(SoundId::Tab);
    };

    if (in.isDown(nxui::Button::L) || in.isDown(nxui::Button::R) || nav.left || nav.right) {
        setRange(1 - m_playtimeRange);
        return;
    }

    const int n = static_cast<int>(m_playtimeTop.size());
    bool touchAct = false;
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        for (int r = 0; r < 2; ++r) {
            if (m_playtimeRangeRects[r].width > 0.f && m_playtimeRangeRects[r].contains(tx, ty)) {
                setRange(r);
                return;
            }
        }
        constexpr int kMaxVis = 8;
        for (int vis = 0; vis < kMaxVis && (m_playtimeScroll + vis) < n; ++vis) {
            if (m_playtimeRowRects[vis].width > 0.f && m_playtimeRowRects[vis].contains(tx, ty)) {
                m_playtimeCursor = m_playtimeScroll + vis;
                touchAct = true;
                break;
            }
        }
    }

    if (n == 0) return;
    m_playtimeCursor = std::clamp(m_playtimeCursor, 0, n - 1);
    if (nav.up)   { m_playtimeCursor = (m_playtimeCursor + n - 1) % n; m_audio.play(SoundId::Move); return; }
    if (nav.down) { m_playtimeCursor = (m_playtimeCursor + 1) % n;     m_audio.play(SoundId::Move); return; }

    if (in.isDown(nxui::Button::A) || touchAct) {
        const auto& pickedRow = m_playtimeTop[m_playtimeCursor];
        const LibraryEntry* target = (pickedRow.titleId != 0)
            ? m_lib.findByTitleId(pickedRow.titleId)
            : (!pickedRow.entryKey.empty() ? m_lib.findMutableByKey(pickedRow.entryKey) : nullptr);
        if (!target) {
            showToast("This title is not currently installed on your Switch", 2.4f);
            m_audio.play(SoundId::Back);
            return;
        }
        const std::string targetKey = target->key;
        const std::string targetTicoSys = (target->kind == EntryKind::TicoRom) ? target->ticoSystem : std::string{};
        m_overlay = OverlayScreen::None;
        m_settingsOpen = false;
        m_settingsSlide = 0.f;
        m_dockFocused = false;
        m_categoryBarFocused = false;

        auto findIdx = [&]() -> int {
            for (size_t i = 0; i < m_visible.size(); ++i) {
                if (m_visible[i] && m_visible[i]->key == targetKey) return static_cast<int>(i);
            }
            return -1;
        };
        int idx = findIdx();
        if (idx < 0) {
            m_activeFolder.clear();
            m_searchQuery.clear();
            m_categoryFilter = CategoryFilter::All;
            rebuildVisibleList(false);
            idx = findIdx();
        }
        if (idx < 0 && !targetTicoSys.empty()) {
            m_activeFolder = "tico:" + targetTicoSys;
            rebuildVisibleList(false);
            idx = findIdx();
        }
        if (idx >= 0) {
            m_selectedIndex = idx;
            resetTileSpring(true);
            triggerHapticTick();
            openDetailsForSelected(DetailsTab::ActivityLog);
        } else {
            showToast("Title is currently hidden — unhide it from Settings", 2.4f);
            m_audio.play(SoundId::Back);
        }
    }
}

void ChrysalisApp::renderPlaytimeChartModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.72f));

    const nxui::Rect card{72.f, 36.f, kScreenW - 144.f, kScreenH - 72.f};
    draw::drawShadow(ren, card, 28.f, 0.44f);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card, pal.accentMint, 28.f, 1.8f);

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kBarChart,
                            {card.x + 38.f, card.y + 38.f}, pal.accentMint, 28.f);
    ren.drawText("Playtime Insights", {card.x + 64.f, card.y + 20.f}, &m_fonts.title, pal.textPrimary);

    // V1-M30 & V1-L10: Auto-refresh only when statsRevision changes (zero per-frame PDM lock!)
    const uint64_t sRev = m_sys.statsRevision();
    if (sRev != m_playtimeStatsRev) {
        m_playtimeStatsRev = sRev;
        m_playtimeTop = buildPlaytimeRanking(m_sys, m_lib, m_playtimeRange);
        m_playtimeOverall = m_sys.getOverallActivity();
    }
    const auto& overall = m_playtimeOverall;
    uint64_t rangeTotalSec = 0;
    for (const auto& row : m_playtimeTop) rangeTotalSec += row.playTimeSeconds;
    const uint64_t dispTotalSec = (m_playtimeRange == 0 && overall.totalPlaySec > rangeTotalSec)
                                ? overall.totalPlaySec : rangeTotalSec;

    char sumBuf[160]{};
    if (m_playtimeRange == 0) {
        std::snprintf(sumBuf, sizeof(sumBuf), "Total: %s   •   %zu Top Titles   •   %u Sessions",
                      SystemInfo::formatDuration(dispTotalSec).c_str(),
                      m_playtimeTop.size(), overall.timesPlayed);
    } else {
        std::snprintf(sumBuf, sizeof(sumBuf), "Last 7 Days: %s   •   %zu Active Titles",
                      SystemInfo::formatDuration(dispTotalSec).c_str(),
                      m_playtimeTop.size());
    }
    ren.drawText(sumBuf, {card.x + 64.f, card.y + 54.f}, &m_fonts.small, pal.textSecondary);

    // Top-right Range Switcher Pills (All-Time / Last 7 Days)
    static constexpr const char* kRangeLbls[2] = {"All-Time", "Last 7 Days"};
    float rx = card.right() - 282.f;
    for (int r = 0; r < 2; ++r) {
        const nxui::Rect rr{rx, card.y + 22.f, 124.f, 34.f};
        m_playtimeRangeRects[r] = rr;
        const bool act = (m_playtimeRange == r);
        ren.drawRoundedRect(rr, act ? pal.accentMint : pal.cardSubtle, 17.f);
        if (!act) ren.drawRoundedRectOutline(rr, pal.cardDivider, 17.f, 1.f);
        nxui::Vec2 sz = m_fonts.small.measure(kRangeLbls[r]);
        ren.drawText(kRangeLbls[r], {rr.center().x - sz.x * 0.5f, rr.center().y - sz.y * 0.5f - 0.5f},
                     &m_fonts.small, act ? nxui::Color::white() : pal.textPrimary);
        rx += 132.f;
    }

    ren.drawRect({card.x + 26.f, card.y + 84.f, card.width - 52.f, 1.f}, pal.cardDivider);

    for (auto& r : m_playtimeRowRects) r = {};
    const float listTopY = card.y + 96.f;
    const float listBotY = card.bottom() - 40.f;
    const int n = static_cast<int>(m_playtimeTop.size());

    if (n == 0) {
        draw::drawEmptyStateCard(ren, m_fonts.body, m_theme,
                                 {card.x + 140.f, listTopY + 50.f, card.width - 280.f, 300.f},
                                 m_playtimeRange == 1 ? "No Activity in Last 7 Days" : "No Playtime Data Yet",
                                 "Play Switch titles or Tico retro ROMs and Chrysalis will automatically record your playtime here.",
                                 m_playtimeRange == 1 ? "L / R  Switch to All-Time" : nullptr);
    } else {
        constexpr float rowH = 62.f;
        const int kMaxVis = std::clamp(static_cast<int>((listBotY - listTopY) / rowH), 1, 8);
        m_playtimeCursor = std::clamp(m_playtimeCursor, 0, n - 1);
        if (m_playtimeCursor < m_playtimeScroll) m_playtimeScroll = m_playtimeCursor;
        if (m_playtimeCursor >= m_playtimeScroll + kMaxVis) m_playtimeScroll = m_playtimeCursor - kMaxVis + 1;
        m_playtimeScroll = std::clamp(m_playtimeScroll, 0, std::max(0, n - kMaxVis));

        const uint64_t maxSec = std::max<uint64_t>(1ULL, m_playtimeTop[0].playTimeSeconds);
        const float listW = card.width - 52.f - (n > kMaxVis ? 16.f : 0.f);

        for (int vis = 0; vis < kMaxVis; ++vis) {
            int idx = m_playtimeScroll + vis;
            if (idx >= n) break;
            const auto& row = m_playtimeTop[idx];
            const nxui::Rect rr{card.x + 26.f, listTopY + vis * rowH, listW, rowH - 6.f};
            m_playtimeRowRects[vis] = rr;
            const bool foc = (idx == m_playtimeCursor);

            ren.drawRoundedRect(rr, foc ? pal.accentMint.withAlpha(0.18f) : pal.cardSubtle, 16.f);
            if (foc) ren.drawRoundedRectOutline(rr, pal.accentMint, 16.f, 2.0f);
            else ren.drawRoundedRectOutline(rr, pal.cardDivider, 16.f, 0.9f);

            // Rank pill (#1 Gold, #2 Silver, #3 Bronze, else subtle)
            const nxui::Color rankCol = (idx == 0) ? nxui::Color(0xF5B942FFu)
                                      : (idx == 1) ? nxui::Color(0xA6B4C8FFu)
                                      : (idx == 2) ? nxui::Color(0xD48A55FFu) : pal.textMuted;
            const nxui::Rect rnk{rr.x + 12.f, rr.center().y - 14.f, 38.f, 28.f};
            ren.drawRoundedRect(rnk, rankCol.withAlpha(idx < 3 ? 0.24f : 0.12f), 14.f);
            std::string rnkStr = "#" + std::to_string(idx + 1);
            nxui::Vec2 rsz = m_fonts.small.measure(rnkStr);
            ren.drawText(rnkStr, {rnk.center().x - rsz.x * 0.5f, rnk.center().y - rsz.y * 0.5f - 0.5f},
                         &m_fonts.small, idx < 3 ? rankCol : pal.textSecondary);

            // 40x40 rounded game icon (Switch Title or Tico Retro ROM!)
            const LibraryEntry* ent = (row.titleId != 0)
                ? m_lib.findByTitleId(row.titleId)
                : (!row.entryKey.empty() ? m_lib.findMutableByKey(row.entryKey) : nullptr);
            const nxui::Rect ic{rnk.right() + 10.f, rr.center().y - 20.f, 40.f, 40.f};
            if (ent) {
                m_lib.requestIcon(*const_cast<LibraryEntry*>(ent));
            }
            if (ent && ent->iconTex && ent->iconTex->valid()) {
                draw::drawTextureCoverRounded(ren, ent->iconTex.get(), ic, 10.f);
            } else {
                ren.drawRoundedRect(ic, pal.cardBg, 10.f);
                draw::drawGlyphCentered(ren, m_fonts.icons,
                                        (!row.entryKey.empty() ? draw::icon::kRetro : draw::icon::kGamepad),
                                        ic.center(), pal.textMuted, 20.f);
            }

            // Title + Horizontal Accent-Gradient Playtime Bar
            std::string title;
            if (ent) {
                title = LibraryManager::displayTitle(*ent, m_cfg);
            } else if (!row.entryKey.empty()) {
                const size_t sep = row.entryKey.rfind(':');
                title = (sep != std::string::npos && sep + 1 < row.entryKey.size())
                    ? row.entryKey.substr(sep + 1) : row.entryKey;
            } else {
                char tidBuf[32]{};
                std::snprintf(tidBuf, sizeof(tidBuf), "Title %016lX", static_cast<unsigned long>(row.titleId));
                title = tidBuf;
            }
            const float barX = ic.right() + 14.f;
            const float rightMetaW = 196.f;
            const float barMaxW = std::max(120.f, rr.width - (barX - rr.x) - rightMetaW - 18.f);

            ren.drawText(draw::ellipsize(title, m_fonts.body, barMaxW),
                         {barX, rr.y + 7.f}, &m_fonts.body, pal.textPrimary);

            const float frac = std::clamp(static_cast<float>(row.playTimeSeconds) / static_cast<float>(maxSec), 0.f, 1.f);
            const nxui::Rect barBg{barX, rr.y + 33.f, barMaxW, 11.f};
            ren.drawRoundedRect(barBg, pal.cardDivider, 5.5f);
            if (frac > 0.005f) {
                const float fw = std::max(14.f, barBg.width * frac);
                const nxui::Color barEnd = nxui::Color::lerp(pal.accentMint, pal.badgeTime, 0.45f);
                ren.drawRoundedRect({barBg.x, barBg.y, fw, barBg.height},
                                    foc ? pal.accentMint : nxui::Color::lerp(pal.accentMint, barEnd, 0.35f), 5.5f);
            }

            // Right-side duration + play count
            const std::string durStr = SystemInfo::formatDuration(row.playTimeSeconds);
            nxui::Vec2 dsz = m_fonts.heading.measure(durStr);
            ren.drawText(durStr, {rr.right() - dsz.x - 18.f, rr.y + 7.f},
                         &m_fonts.heading, foc ? pal.accentMint : pal.textPrimary);

            std::string playsStr = std::to_string(row.playCount) + (row.playCount == 1 ? " play" : " plays");
            nxui::Vec2 psz = m_fonts.micro.measure(playsStr);
            ren.drawText(playsStr, {rr.right() - psz.x - 18.f, rr.y + 33.f}, &m_fonts.micro, pal.textMuted);
        }

        if (n > kMaxVis) {
            const float scrollFrac = static_cast<float>(m_playtimeScroll) /
                                     static_cast<float>(std::max(1, n - kMaxVis));
            const float visFrac = static_cast<float>(kMaxVis) / static_cast<float>(n);
            draw::drawScrollbar(ren, m_theme,
                                {card.right() - 28.f, listTopY, 6.f, kMaxVis * rowH - 6.f},
                                scrollFrac, visFrac);
        }
    }

    ren.drawText("A / Tap: Open Game Details   •   L / R: All-Time / Last 7 Days   •   B: Close",
                 {card.x + 28.f, card.bottom() - 24.f}, &m_fonts.micro, pal.textMuted);
}

// ═════════════════════════════════════════════════════════════════════════════
// INTERACTIVE BOTTOM DOCK BUTTON EDITOR (Redirect any slot to Homebrew / Action)
// ═════════════════════════════════════════════════════════════════════════════

namespace {
constexpr DockAction kDockBuiltinActions[] = {
    DockAction::Home,
    DockAction::LayoutCycle,
    DockAction::Snapshots,
    DockAction::Eshop,
    DockAction::Browser,
    DockAction::Music,
    DockAction::VisualMode,
    DockAction::Settings,
    DockAction::PowerMenu,
    DockAction::PickForMe,
    DockAction::ActivityLog,
    DockAction::QuickDrawer,
};
constexpr int kDockBuiltinCount = static_cast<int>(sizeof(kDockBuiltinActions) / sizeof(kDockBuiltinActions[0]));
constexpr int kDockEditMaxVis   = 6;
} // namespace

void ChrysalisApp::openDockEditorModal() {
    m_quickDrawerSlide = 0.f;
    m_overlay = OverlayScreen::DockEditor;
    m_dockEditSlot = std::clamp(m_dockEditSlot, 0, Config::kDockSlotCount - 1);

    // Collect all discovered Homebrew .nro apps cleanly (sorted A-Z, deduplicated by path)
    m_dockEditHomebrews.clear();
    std::unordered_set<std::string> seenPaths;
    for (const auto& up : m_lib.allItems()) {
        if (!up || up->kind != EntryKind::HomebrewNro || up->nroPath.empty()) continue;
        if (!seenPaths.insert(up->nroPath).second) continue;
        DockHbCandidate c{};
        c.key     = up->key;
        c.title   = LibraryManager::displayTitle(*up, m_cfg);
        c.nroPath = up->nroPath;
        if (c.title.empty()) {
            c.title = std::filesystem::path(c.nroPath).stem().string();
        }
        m_dockEditHomebrews.push_back(std::move(c));
    }
    std::sort(m_dockEditHomebrews.begin(), m_dockEditHomebrews.end(),
              [](const DockHbCandidate& a, const DockHbCandidate& b) {
                  std::string la = a.title, lb = b.title;
                  for (char& ch : la) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                  for (char& ch : lb) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                  if (la != lb) return la < lb;
                  return a.nroPath < b.nroPath;
              });

    // Auto-select tab & cursor matching current slot assignment
    const auto& cur = m_cfg.dockSlots[m_dockEditSlot];
    if (cur.action == DockAction::HomebrewApp && !m_dockEditHomebrews.empty()) {
        m_dockEditTab = 1;
        m_dockEditCursor = 0;
        for (int i = 0; i < static_cast<int>(m_dockEditHomebrews.size()); ++i) {
            if (m_dockEditHomebrews[i].nroPath == cur.nroPath) {
                m_dockEditCursor = i;
                break;
            }
        }
    } else {
        m_dockEditTab = 0;
        m_dockEditCursor = 0;
        for (int i = 0; i < kDockBuiltinCount; ++i) {
            if (kDockBuiltinActions[i] == cur.action) {
                m_dockEditCursor = i;
                break;
            }
        }
    }
    m_dockEditScroll = std::max(0, m_dockEditCursor - kDockEditMaxVis + 1);
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::handleDockEditorInput(const NavDirs& nav, float dt) {
    (void)dt;
    auto& in = app().input();

    if (in.isDown(nxui::Button::B)) {
        m_overlay = OverlayScreen::None;
        invalidateSettingsRowsCache();
        m_audio.play(SoundId::Back);
        return;
    }

    auto syncCursorToCurrentSlot = [&]() {
        const auto& cur = m_cfg.dockSlots[m_dockEditSlot];
        if (m_dockEditTab == 0) {
            m_dockEditCursor = 0;
            for (int i = 0; i < kDockBuiltinCount; ++i) {
                if (kDockBuiltinActions[i] == cur.action) {
                    m_dockEditCursor = i;
                    break;
                }
            }
            m_dockEditScroll = std::clamp(m_dockEditCursor - kDockEditMaxVis + 1,
                                          0, std::max(0, kDockBuiltinCount - kDockEditMaxVis));
        } else {
            const int n = static_cast<int>(m_dockEditHomebrews.size());
            m_dockEditCursor = 0;
            for (int i = 0; i < n; ++i) {
                if (cur.action == DockAction::HomebrewApp &&
                    m_dockEditHomebrews[i].nroPath == cur.nroPath) {
                    m_dockEditCursor = i;
                    break;
                }
            }
            m_dockEditScroll = std::clamp(m_dockEditCursor - kDockEditMaxVis + 1,
                                          0, std::max(0, n - kDockEditMaxVis));
        }
    };

    auto selectSlot = [&](int s) {
        s = ((s % Config::kDockSlotCount) + Config::kDockSlotCount) % Config::kDockSlotCount;
        if (s == m_dockEditSlot) return;
        m_dockEditSlot = s;
        const auto& cur = m_cfg.dockSlots[m_dockEditSlot];
        m_dockEditTab = (cur.action == DockAction::HomebrewApp && !m_dockEditHomebrews.empty()) ? 1 : 0;
        syncCursorToCurrentSlot();
        m_audio.play(SoundId::Move);
        triggerHapticTick(0.04f, 10);
    };

    auto swapSlot = [&](int dir) {
        const int target = m_dockEditSlot + dir;
        if (target < 0 || target >= Config::kDockSlotCount) {
            m_audio.play(SoundId::Back);
            return;
        }
        std::swap(m_cfg.dockSlots[m_dockEditSlot], m_cfg.dockSlots[target]);
        m_dockEditSlot = target;
        m_cfg.save();
        invalidateSettingsRowsCache();
        m_audio.play(SoundId::Tab);
        triggerHapticTick(0.06f, 12);
        showToast("Moved button to Slot " + std::to_string(m_dockEditSlot + 1), 1.5f);
    };

    auto resetDefaults = [&]() {
        m_cfg.dockSlots = Config::defaultDockSlots();
        m_cfg.save();
        invalidateSettingsRowsCache();
        m_dockEditTab = 0;
        syncCursorToCurrentSlot();
        m_audio.play(SoundId::ToggleOn);
        triggerHapticTick(0.08f, 14);
        showToast("Bottom Dock restored to Chrysalis defaults", 2.0f);
    };

    auto assignCurrentItem = [&](int itemIdx) {
        if (m_dockEditTab == 0) {
            if (itemIdx < 0 || itemIdx >= kDockBuiltinCount) return;
            DockSlotConfig slot{};
            slot.action = kDockBuiltinActions[itemIdx];
            m_cfg.dockSlots[m_dockEditSlot] = std::move(slot);
            m_cfg.save();
            invalidateSettingsRowsCache();
            m_audio.play(SoundId::Select);
            triggerHapticTick(0.07f, 14);
            showToast("Dock Slot " + std::to_string(m_dockEditSlot + 1) + " -> " +
                      Config::dockActionName(kDockBuiltinActions[itemIdx]), 1.8f);
        } else {
            const int n = static_cast<int>(m_dockEditHomebrews.size());
            if (itemIdx < 0 || itemIdx >= n) return;
            const auto& hb = m_dockEditHomebrews[itemIdx];
            DockSlotConfig slot{};
            slot.action  = DockAction::HomebrewApp;
            slot.nroPath = hb.nroPath;
            slot.label   = hb.title;
            m_cfg.dockSlots[m_dockEditSlot] = std::move(slot);
            m_cfg.save();
            invalidateSettingsRowsCache();
            m_audio.play(SoundId::Select);
            triggerHapticTick(0.07f, 14);
            showToast("Dock Slot " + std::to_string(m_dockEditSlot + 1) + " -> " + hb.title, 1.8f);
        }
    };

    // Touch support across slots, tabs, swap/reset buttons, and list rows
    if (in.touchDown()) {
        const float tx = in.touchX(), ty = in.touchY();
        const nxui::Rect card{110.f, 44.f, 1060.f, 632.f};
        if (!card.contains(tx, ty)) {
            m_overlay = OverlayScreen::None;
            invalidateSettingsRowsCache();
            m_audio.play(SoundId::Back);
            return;
        }
        for (int i = 0; i < Config::kDockSlotCount; ++i) {
            if (m_dockEditSlotRects[i].expanded(4.f).contains(tx, ty)) {
                selectSlot(i);
                return;
            }
        }
        if (m_dockEditSwapLRect.width > 1.f && m_dockEditSwapLRect.contains(tx, ty)) {
            swapSlot(-1);
            return;
        }
        if (m_dockEditSwapRRect.width > 1.f && m_dockEditSwapRRect.contains(tx, ty)) {
            swapSlot(+1);
            return;
        }
        if (m_dockEditResetRect.width > 1.f && m_dockEditResetRect.contains(tx, ty)) {
            resetDefaults();
            return;
        }
        for (int t = 0; t < 2; ++t) {
            if (m_dockEditTabRects[t].contains(tx, ty)) {
                if (m_dockEditTab != t) {
                    m_dockEditTab = t;
                    syncCursorToCurrentSlot();
                    m_audio.play(SoundId::Tab);
                }
                return;
            }
        }
        const int totalCount = (m_dockEditTab == 0) ? kDockBuiltinCount
                                                    : static_cast<int>(m_dockEditHomebrews.size());
        for (int vis = 0; vis < kDockEditMaxVis; ++vis) {
            const int idx = m_dockEditScroll + vis;
            if (idx >= totalCount) break;
            if (m_dockEditRowRects[vis].contains(tx, ty)) {
                m_dockEditCursor = idx;
                assignCurrentItem(idx);
                return;
            }
        }
    }

    if (in.isDown(nxui::Button::L))  { selectSlot(m_dockEditSlot - 1); return; }
    if (in.isDown(nxui::Button::R))  { selectSlot(m_dockEditSlot + 1); return; }
    if (in.isDown(nxui::Button::ZL)) { swapSlot(-1); return; }
    if (in.isDown(nxui::Button::ZR)) { swapSlot(+1); return; }
    if (in.isDown(nxui::Button::Y))  { resetDefaults(); return; }

    if (nav.left || nav.right) {
        m_dockEditTab = 1 - m_dockEditTab;
        syncCursorToCurrentSlot();
        m_audio.play(SoundId::Tab);
        return;
    }

    const int totalCount = (m_dockEditTab == 0) ? kDockBuiltinCount
                                                : static_cast<int>(m_dockEditHomebrews.size());
    if (totalCount > 0) {
        if (nav.up) {
            m_dockEditCursor = (m_dockEditCursor - 1 + totalCount) % totalCount;
            if (m_dockEditCursor < m_dockEditScroll) m_dockEditScroll = m_dockEditCursor;
            else if (m_dockEditCursor >= m_dockEditScroll + kDockEditMaxVis)
                m_dockEditScroll = m_dockEditCursor - kDockEditMaxVis + 1;
            m_audio.play(SoundId::Move);
        } else if (nav.down) {
            m_dockEditCursor = (m_dockEditCursor + 1) % totalCount;
            if (m_dockEditCursor < m_dockEditScroll) m_dockEditScroll = m_dockEditCursor;
            else if (m_dockEditCursor >= m_dockEditScroll + kDockEditMaxVis)
                m_dockEditScroll = m_dockEditCursor - kDockEditMaxVis + 1;
            m_audio.play(SoundId::Move);
        }
        if (in.isDown(nxui::Button::A)) {
            assignCurrentItem(m_dockEditCursor);
        }
    }
}

void ChrysalisApp::renderDockEditorModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.64f));

    const nxui::Rect card{110.f, 44.f, 1060.f, 632.f};
    draw::drawShadow(ren, card, 24.f, 0.42f);
    ren.drawRoundedRect(card, pal.cardBg, 24.f);
    ren.drawRoundedRectOutline(card, pal.accentMint.withAlpha(0.70f), 24.f, 1.8f);

    // Header
    ren.drawText("Bottom Dock Button Editor", {card.x + 28.f, card.y + 18.f}, &m_fonts.heading, pal.textPrimary);
    ren.drawText("Select any of the 8 bottom dock slots, reorder with ZL / ZR, or redirect it to any Homebrew app.",
                 {card.x + 28.f, card.y + 48.f}, &m_fonts.micro, pal.textMuted);

    // Top-right quick utility pills: Move Left | Move Right | Reset
    const float btnY = card.y + 18.f;
    m_dockEditResetRect = {card.right() - 126.f, btnY, 100.f, 32.f};
    m_dockEditSwapRRect = {m_dockEditResetRect.x - 108.f, btnY, 100.f, 32.f};
    m_dockEditSwapLRect = {m_dockEditSwapRRect.x - 108.f, btnY, 100.f, 32.f};

    auto drawHeaderBtn = [&](const nxui::Rect& r, const char* lbl, bool enabled, bool danger) {
        const nxui::Color bg = !enabled ? pal.surfacePill.withAlpha(0.45f)
                             : (danger ? nxui::Color(0xE84C5C28u) : pal.surfacePill);
        const nxui::Color rim = !enabled ? pal.cardDivider
                              : (danger ? nxui::Color(0xE84C5CAAu) : pal.surfacePillBorder);
        const nxui::Color fg = !enabled ? pal.textMuted
                             : (danger ? nxui::Color(0xFF6B7AFFu) : pal.textPrimary);
        ren.drawRoundedRect(r, bg, 16.f);
        ren.drawRoundedRectOutline(r, rim, 16.f, 1.1f);
        const nxui::Vec2 sz = m_fonts.micro.measure(lbl);
        ren.drawText(lbl, {r.center().x - sz.x * 0.5f, r.center().y - sz.y * 0.5f - 0.5f}, &m_fonts.micro, fg);
    };
    drawHeaderBtn(m_dockEditSwapLRect, "< Move Left",  m_dockEditSlot > 0, false);
    drawHeaderBtn(m_dockEditSwapRRect, "Move Right >", m_dockEditSlot + 1 < Config::kDockSlotCount, false);
    drawHeaderBtn(m_dockEditResetRect, "Y Reset",      true, true);

    // ── Live Visual 8-Button Dock Preview Strip ──────────────────────────────
    draw::DockRenderSlot renderSlots[Config::kDockSlotCount]{};
    buildDockRenderSlots(renderSlots);
    const bool updateBadge = m_updater.hasUpdateAvailable() || m_updater.isReadyToReboot();

    constexpr float kPodSize = 52.f;
    constexpr float kPodGap  = 16.f;
    constexpr float kPadX    = 22.f;
    const float stripW = kPadX * 2.f + Config::kDockSlotCount * kPodSize + (Config::kDockSlotCount - 1) * kPodGap;
    const float stripH = 68.f;
    const nxui::Rect dockPill{card.center().x - stripW * 0.5f, card.y + 78.f, stripW, stripH};
    draw::drawShadow(ren, dockPill, stripH * 0.5f, pal.isDark ? 0.28f : 0.14f);
    ren.drawRoundedRect(dockPill, pal.isDark ? nxui::Color(0x161B26EEu) : pal.dockBg, stripH * 0.5f);
    ren.drawRoundedRectOutline(dockPill, pal.surfacePillBorder, stripH * 0.5f, 1.3f);

    for (int i = 0; i < Config::kDockSlotCount; ++i) {
        const float ix = dockPill.x + kPadX + static_cast<float>(i) * (kPodSize + kPodGap);
        const float iy = dockPill.y + (stripH - kPodSize) * 0.5f;
        const nxui::Rect baseR{ix, iy, kPodSize, kPodSize};
        m_dockEditSlotRects[i] = baseR;

        const bool selSlot = (i == m_dockEditSlot);
        nxui::Rect drawR = selSlot ? baseR.expanded(4.f) : baseR;
        if (selSlot) drawR.y -= 3.f;

        draw::drawDockSlotPod(ren, drawR, renderSlots[i], selSlot,
                              m_cfg.layoutMode, m_cfg.visualMode, pal, m_fonts, updateBadge);
        if (selSlot) {
            ren.drawRoundedRectOutline(drawR.expanded(2.5f), pal.accentMint,
                                       (drawR.width + 5.f) * 0.5f, 3.2f);
        }

        // Crisp slot index pill beneath pod ("1".."8")
        char numBuf[8]{};
        std::snprintf(numBuf, sizeof(numBuf), "%d", i + 1);
        const nxui::Vec2 nsz = m_fonts.micro.measure(numBuf);
        const nxui::Vec2 nc{baseR.center().x, dockPill.bottom() + 12.f};
        if (selSlot) {
            ren.drawCircle(nc, 9.5f, pal.accentMint);
            ren.drawText(numBuf, {nc.x - nsz.x * 0.5f, nc.y - nsz.y * 0.5f - 0.5f},
                         &m_fonts.micro, nxui::Color::white());
        } else {
            ren.drawText(numBuf, {nc.x - nsz.x * 0.5f, nc.y - nsz.y * 0.5f - 0.5f},
                         &m_fonts.micro, pal.textMuted);
        }
    }

    // Active Slot Assignment Summary Bar
    const auto& curCfg = m_cfg.dockSlots[m_dockEditSlot];
    std::string curDesc = "Slot " + std::to_string(m_dockEditSlot + 1) + ":  ";
    if (curCfg.action == DockAction::HomebrewApp) {
        curDesc += "Homebrew  •  " + (renderSlots[m_dockEditSlot].label.empty()
                                      ? std::string("Custom App")
                                      : renderSlots[m_dockEditSlot].label);
    } else {
        curDesc += Config::dockActionName(curCfg.action);
    }
    const nxui::Vec2 csz = m_fonts.small.measure(curDesc);
    ren.drawText(curDesc, {card.center().x - csz.x * 0.5f, dockPill.bottom() + 26.f},
                 &m_fonts.small, pal.accentMint);

    // ── 2-Tab Bar: Built-In Actions | Homebrew Apps (.nro) ───────────────────
    const float tabY = card.y + 196.f;
    const float tabW = 246.f;
    const float tabH = 36.f;
    const std::string hbTabLbl = "Homebrew Apps (" + std::to_string(m_dockEditHomebrews.size()) + ")";
    const std::string tabLabels[2] = {
        "Built-In Actions (" + std::to_string(kDockBuiltinCount) + ")",
        hbTabLbl
    };
    const uint32_t tabGlyphs[2] = {draw::icon::kApps, draw::icon::kCode};

    for (int t = 0; t < 2; ++t) {
        const nxui::Rect tr{card.x + 28.f + static_cast<float>(t) * (tabW + 12.f), tabY, tabW, tabH};
        m_dockEditTabRects[t] = tr;
        const bool active = (m_dockEditTab == t);
        ren.drawRoundedRect(tr, active ? pal.accentMint : pal.surfacePill, 18.f);
        if (!active) {
            ren.drawRoundedRectOutline(tr, pal.surfacePillBorder, 18.f, 1.f);
        }
        draw::drawGlyphCentered(ren, m_fonts.icons, tabGlyphs[t], {tr.x + 22.f, tr.center().y},
                                active ? nxui::Color::white() : pal.textSecondary, 18.f);
        const nxui::Vec2 lsz = m_fonts.small.measure(tabLabels[t]);
        ren.drawText(tabLabels[t], {tr.x + 38.f, tr.center().y - lsz.y * 0.5f - 0.5f},
                     &m_fonts.small, active ? nxui::Color::white() : pal.textSecondary);
    }

    // Gentle anti-lockout tip on right side of tab row
    const char* tipNote = "Tip: Settings is always accessible via [R] Quick Controls";
    const nxui::Vec2 tnsz = m_fonts.micro.measure(tipNote);
    ren.drawText(tipNote, {card.right() - 28.f - tnsz.x, tabY + (tabH - tnsz.y) * 0.5f},
                 &m_fonts.micro, pal.textMuted);

    // ── Scrollable Assignment Picker List ────────────────────────────────────
    const float listTopY = tabY + tabH + 12.f;
    const float rowH     = 52.f;
    const float listW    = card.width - 68.f;
    for (int i = 0; i < kDockEditMaxVis; ++i) m_dockEditRowRects[i] = {};

    const int totalCount = (m_dockEditTab == 0) ? kDockBuiltinCount
                                                : static_cast<int>(m_dockEditHomebrews.size());

    if (totalCount == 0) {
        draw::drawEmptyStateCard(ren, m_fonts.body, m_theme,
                                 {card.x + 28.f, listTopY, card.width - 56.f, rowH * kDockEditMaxVis},
                                 "No Homebrew Apps Found",
                                 "Place .nro homebrew apps inside sdmc:/switch/ to pin them to the bottom dock.",
                                 "Switch to Built-In Actions with Left / Right");
    } else {
        for (int vis = 0; vis < kDockEditMaxVis; ++vis) {
            const int idx = m_dockEditScroll + vis;
            if (idx >= totalCount) break;
            const nxui::Rect rr{card.x + 28.f, listTopY + static_cast<float>(vis) * rowH, listW, rowH - 6.f};
            m_dockEditRowRects[vis] = rr;
            const bool foc = (idx == m_dockEditCursor);

            bool isAssigned = false;
            draw::DockRenderSlot previewSlot{};
            std::string rowTitle;
            std::string rowSub;

            if (m_dockEditTab == 0) {
                const DockAction act = kDockBuiltinActions[idx];
                isAssigned = (curCfg.action == act);
                previewSlot.action = act;
                rowTitle = Config::dockActionName(act);
                rowSub   = Config::dockActionDescription(act);
            } else {
                const auto& hb = m_dockEditHomebrews[idx];
                isAssigned = (curCfg.action == DockAction::HomebrewApp && curCfg.nroPath == hb.nroPath);
                previewSlot.action = DockAction::HomebrewApp;
                previewSlot.label  = hb.title;
                if (LibraryEntry* ent = m_lib.findMutableByKey(hb.key)) {
                    if (ent->iconTex && ent->iconTex->valid()) {
                        previewSlot.customIcon = ent->iconTex.get();
                    } else if (!ent->iconRequested && !ent->iconFailed) {
                        m_lib.requestIcon(*ent);
                    }
                }
                rowTitle = hb.title;
                rowSub   = hb.nroPath;
                if (rowSub.rfind("sdmc:", 0) == 0) rowSub = rowSub.substr(5);
            }

            const nxui::Color rowBg = foc
                ? pal.accentMint.withAlpha(pal.isDark ? 0.22f : 0.14f)
                : (isAssigned ? pal.accentMint.withAlpha(0.08f) : pal.surfacePill);
            ren.drawRoundedRect(rr, rowBg, 13.f);
            ren.drawRoundedRectOutline(rr, foc ? pal.accentMint : (isAssigned ? pal.accentMint.withAlpha(0.45f) : pal.cardDivider),
                                       13.f, foc ? 1.8f : 1.f);

            const nxui::Rect podR{rr.x + 12.f, rr.center().y - 17.f, 34.f, 34.f};
            draw::drawDockSlotPod(ren, podR, previewSlot, foc,
                                  m_cfg.layoutMode, m_cfg.visualMode, pal, m_fonts, false);

            const float textX = podR.right() + 14.f;
            const float rightReserve = isAssigned ? 116.f : 24.f;
            const float maxTW = std::max(120.f, rr.width - (textX - rr.x) - rightReserve);

            ren.drawText(draw::ellipsize(rowTitle, m_fonts.body, maxTW),
                         {textX, rr.y + 5.f}, &m_fonts.body, pal.textPrimary);
            ren.drawText(draw::ellipsize(rowSub, m_fonts.micro, maxTW),
                         {textX, rr.y + 27.f}, &m_fonts.micro, pal.textMuted);

            if (isAssigned) {
                const nxui::Rect badge{rr.right() - 96.f, rr.center().y - 12.f, 82.f, 24.f};
                ren.drawRoundedRect(badge, pal.accentMint, 12.f);
                const nxui::Vec2 bsz = m_fonts.micro.measure("ASSIGNED");
                ren.drawText("ASSIGNED", {badge.center().x - bsz.x * 0.5f, badge.center().y - bsz.y * 0.5f - 0.5f},
                             &m_fonts.micro, nxui::Color::white());
            }
        }

        if (totalCount > kDockEditMaxVis) {
            const float scrollFrac = static_cast<float>(m_dockEditScroll) /
                                     static_cast<float>(std::max(1, totalCount - kDockEditMaxVis));
            const float visFrac = static_cast<float>(kDockEditMaxVis) / static_cast<float>(totalCount);
            draw::drawScrollbar(ren, m_theme,
                                {card.right() - 26.f, listTopY, 6.f, kDockEditMaxVis * rowH - 6.f},
                                scrollFrac, visFrac);
        }
    }

    // Crisp bottom native-Switch button prompt bar
    const float hintY = card.bottom() - 40.f;
    float hx = card.x + 28.f;
    float hw = 0.f;
    draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hintY, "L/R", "Select Slot", &hw); hx += hw + 10.f;
    draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hintY, "ZL",  "Move Left",   &hw); hx += hw + 10.f;
    draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hintY, "ZR",  "Move Right",  &hw); hx += hw + 10.f;
    draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hintY, "A",   "Assign",      &hw); hx += hw + 10.f;
    draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hintY, "Y",   "Reset",       &hw); hx += hw + 10.f;
    draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hintY, "B",   "Done");
}

} // namespace chrysalis

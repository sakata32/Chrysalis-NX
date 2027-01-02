#include "ui/ChrysalisApp.hpp"
#include "third_party/qrcodegen.hpp"
#include <nxui/Application.hpp>
#include <nxui/core/Input.hpp>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace chrysalis {

namespace {
constexpr float kScreenW   = 1280.f;
constexpr float kScreenH   = 720.f;
constexpr int   kStepCount = 6; // 0=Profile, 1=Discord, 2=Layout+Theme, 3=Logos+Folders, 4=Extras, 5=Ready

constexpr const char* kStepLabels[kStepCount] = {
    "Profile",
    "Discord",
    "Layout",
    "Logos",
    "Extras",
    "Ready",
};

const char* layoutTitle(HomeLayoutMode m) {
    switch (m) {
        case HomeLayoutMode::HeroShelf:    return "Hero Shelf";
        case HomeLayoutMode::FullGrid:     return "Full Grid";
        case HomeLayoutMode::CinemaCovers: return "Cover Flow";
        case HomeLayoutMode::DeckStage:    return "PlayStation Top";
        default:                           return "Hero Shelf";
    }
}

const char* layoutSubtitle(HomeLayoutMode m) {
    switch (m) {
        case HomeLayoutMode::HeroShelf:    return "Hero art + sleek shelf";
        case HomeLayoutMode::FullGrid:     return "3DS / Wii U icon grid";
        case HomeLayoutMode::CinemaCovers: return "Portrait 2:3 box art";
        case HomeLayoutMode::DeckStage:    return "Top ribbon + stage";
        default:                           return "";
    }
}

const char* visualModeName(VisualMode m) {
    switch (m) {
        case VisualMode::Light:        return "Light Porcelain";
        case VisualMode::Dark:         return "Dark Slate";
        case VisualMode::FrostedGlass: return "Frosted Glass";
        default:                       return "Light Porcelain";
    }
}

// Crisp miniature wireframe preview for each of the 4 HOME layouts (zero extra textures!)
void drawLayoutMiniPreview(nxui::Renderer& ren, const nxui::Rect& box,
                           HomeLayoutMode mode, const ChrysalisPalette& pal, bool selected) {
    const nxui::Color frameBg = pal.isDark ? nxui::Color(0x111520FFu) : nxui::Color(0xE8EEF8FFu);
    const nxui::Color accent  = selected ? pal.accentMint : pal.accentMint.withAlpha(0.68f);
    const nxui::Color tileCol = pal.isDark ? nxui::Color(0x283248FFu) : nxui::Color(0xFFFFFFEEu);
    const nxui::Color dimCol  = pal.isDark ? nxui::Color(0x1D2436FFu) : nxui::Color(0xD4DDECFFu);

    ren.drawRoundedRect(box, frameBg, 12.f);
    ren.drawRoundedRectOutline(box, selected ? accent : pal.cardDivider, 12.f, selected ? 1.6f : 1.f);

    // Tiny status bar pills
    ren.drawRoundedRect({box.x + 8.f, box.y + 7.f, 34.f, 6.f}, dimCol, 3.f);
    ren.drawRoundedRect({box.right() - 42.f, box.y + 7.f, 34.f, 6.f}, dimCol, 3.f);

    // Tiny bottom dock pill
    const float dockW = box.width * 0.48f;
    ren.drawRoundedRect({box.center().x - dockW * 0.5f, box.bottom() - 12.f, dockW, 7.f}, dimCol, 3.5f);

    switch (mode) {
        case HomeLayoutMode::HeroShelf: {
            // Top hero banner + 1 horizontal shelf row
            ren.drawRoundedRect({box.x + 8.f, box.y + 18.f, box.width - 16.f, box.height * 0.38f},
                                accent.withAlpha(0.22f), 7.f);
            ren.drawRoundedRect({box.x + 15.f, box.y + 26.f, box.width * 0.42f, 7.f}, accent, 3.5f);
            ren.drawRoundedRect({box.x + 15.f, box.y + 37.f, box.width * 0.28f, 5.f}, dimCol, 2.5f);
            const float ty = box.y + box.height * 0.62f;
            const float ts = 22.f;
            const float gap = 6.f;
            const float sx = box.center().x - (4.f * ts + 3.f * gap) * 0.5f;
            for (int i = 0; i < 4; ++i) {
                const nxui::Rect tr{sx + static_cast<float>(i) * (ts + gap), ty, ts, ts};
                ren.drawRoundedRect(tr, (i == 0) ? accent : tileCol, 5.f);
            }
            break;
        }
        case HomeLayoutMode::FullGrid: {
            // Crisp 4x2 squircle grid
            const float ts = 22.f;
            const float gapX = 7.f;
            const float gapY = 6.f;
            const float sx = box.center().x - (4.f * ts + 3.f * gapX) * 0.5f;
            const float sy = box.y + 22.f;
            for (int r = 0; r < 2; ++r) {
                for (int c = 0; c < 4; ++c) {
                    const nxui::Rect tr{sx + static_cast<float>(c) * (ts + gapX),
                                        sy + static_cast<float>(r) * (ts + gapY), ts, ts};
                    ren.drawRoundedRect(tr, (r == 0 && c == 1) ? accent : tileCol, 5.f);
                }
            }
            break;
        }
        case HomeLayoutMode::CinemaCovers: {
            // 3 portrait cover cards (tall center card!)
            const float cw = 30.f, ch = 46.f;
            const float sw = 24.f, sh = 38.f;
            const float cy = box.center().y - 3.f;
            ren.drawRoundedRect({box.center().x - cw * 0.5f - sw - 8.f, cy - sh * 0.5f, sw, sh}, tileCol.withAlpha(0.75f), 5.f);
            ren.drawRoundedRect({box.center().x + cw * 0.5f + 8.f, cy - sh * 0.5f, sw, sh}, tileCol.withAlpha(0.75f), 5.f);
            ren.drawRoundedRect({box.center().x - cw * 0.5f, cy - ch * 0.5f, cw, ch}, accent, 6.f);
            break;
        }
        case HomeLayoutMode::DeckStage: {
            // Top horizontal game ribbon + large bottom-left stage glow
            const float ts = 19.f;
            const float gap = 5.f;
            const float sx = box.x + 12.f;
            const float sy = box.y + 19.f;
            for (int i = 0; i < 5; ++i) {
                const float s = (i == 0) ? 22.f : ts;
                ren.drawRoundedRect({sx + static_cast<float>(i) * (ts + gap), sy, s, s},
                                    (i == 0) ? accent : tileCol, 4.5f);
            }
            ren.drawRoundedRect({box.x + 12.f, box.y + 49.f, box.width * 0.50f, 9.f}, accent, 4.f);
            ren.drawRoundedRect({box.x + 12.f, box.y + 62.f, box.width * 0.32f, 6.f}, dimCol, 3.f);
            ren.drawRoundedRect({box.x + 12.f, box.y + 72.f, 34.f, 10.f}, accent.withAlpha(0.85f), 5.f);
            break;
        }
    }
}
} // namespace

void ChrysalisApp::openSetupWizard(bool fromSettings) {
    m_quickDrawerSlide = 0.f;
    m_overlay = OverlayScreen::SetupWizard;
    m_setupFromSettings = fromSettings;
    m_setupStep = 0;
    m_setupStepAnim = 0.f;
    m_setupQrStarted = false;
    m_setupDiscordAutoAdvanced = false;

    // Pre-highlight current default user (clamped strictly to visible cards)
    m_setupCursor = 0;
    const auto& accs = m_sys.accounts();
    const int shownAccs = std::min<int>(static_cast<int>(accs.size()), 6);
    if (!m_cfg.defaultUserUidHex.empty()) {
        for (int i = 0; i < shownAccs; ++i) {
            if (accs[i].uidHex == m_cfg.defaultUserUidHex) {
                m_setupCursor = i;
                break;
            }
        }
    }

    m_audio.stopConsoleSfx();
    if (!m_safeModeRecovery) {
        m_audio.setSetupMusicActive(true);
    }
    if (fromSettings) {
        m_audio.play(SoundId::OpenModal);
    }
}

void ChrysalisApp::closeSetupWizard(bool markCompleted) {
    if (m_discord.state() == DiscordService::State::QrLogin) {
        m_discord.cancelQrLogin();
    }
    m_setupQrStarted = false;
    m_audio.setSetupMusicActive(false);

    if (markCompleted) {
        m_cfg.setupCompleted = true;
        m_cfg.save();
    }
    m_overlay = OverlayScreen::None;
    if (markCompleted || !m_setupFromSettings) {
        m_settingsOpen = false;
        m_settingsSlide = 0.f;
    }
    invalidateSettingsRowsCache();
    rebuildVisibleList(false);
}

void ChrysalisApp::handleSetupWizardInput(const NavDirs& nav, float dt) {
    m_setupStepAnim = std::min(1.f, m_setupStepAnim + dt * 4.8f);
    auto& in = app().input();

    // Auto-advance Step 1 cleanly the moment Discord QR login succeeds!
    if (m_setupStep == 1 && m_setupQrStarted && !m_setupDiscordAutoAdvanced &&
        m_discord.state() == DiscordService::State::Ready) {
        m_setupDiscordAutoAdvanced = true;
        m_setupQrStarted = false;
        m_audio.play(SoundId::GiftUnwrap);
        triggerHapticTick(0.09f, 18);
        showToast("Discord connected as " + m_discord.myName() + "!", 2.4f);
        m_setupStep = 2;
        m_setupStepAnim = 0.f;
        m_setupCursor = static_cast<int>(m_cfg.layoutMode);
        return;
    }

    auto leaveDiscordQrIfNeeded = [&]() {
        if (m_discord.state() == DiscordService::State::QrLogin) {
            m_discord.cancelQrLogin();
        }
        m_setupQrStarted = false;
    };

    auto goToStep = [&](int nextStep) {
        nextStep = std::clamp(nextStep, 0, kStepCount - 1);
        if (m_setupStep == 1 && nextStep != 1) {
            leaveDiscordQrIfNeeded();
        }
        m_setupStep = nextStep;
        m_setupStepAnim = 0.f;
        if (m_setupStep == 0) {
            m_setupCursor = 0;
            const auto& accs = m_sys.accounts();
            const int shownAccs = std::min<int>(static_cast<int>(accs.size()), 6);
            if (m_cfg.defaultUserUidHex.empty() && shownAccs > 1) {
                m_setupCursor = shownAccs; // "Ask Every Time"
            } else {
                for (int i = 0; i < shownAccs; ++i) {
                    if (accs[i].uidHex == m_cfg.defaultUserUidHex) {
                        m_setupCursor = i;
                        break;
                    }
                }
            }
        } else if (m_setupStep == 1) {
            m_setupCursor = (m_discord.state() == DiscordService::State::Ready) ? 0 : 1; // Safe default on Skip or QR
        } else if (m_setupStep == 2) {
            m_setupCursor = std::clamp(static_cast<int>(m_cfg.layoutMode), 0, 3);
        } else if (m_setupStep == 3) {
            m_setupCursor = std::clamp(m_cfg.platformBadgeStyle, 0, 3);
        } else if (m_setupStep == 4) {
            m_setupCursor = 0;
        } else {
            m_setupCursor = 0;
        }
        m_audio.play(SoundId::Tab);
        triggerHapticTick(0.05f, 10);
    };

    auto applyVisualModeLive = [&](VisualMode mode) {
        if (m_cfg.visualMode == mode) return;
        m_cfg.visualMode = mode;
        m_theme.apply(m_cfg.visualMode, m_cfg.activeThemePack, app().gpu(), app().renderer());
        updateDynamicAccent(1.0f);
        m_heroBlurCacheValid = false;
        m_cfg.save();
        m_audio.play(SoundId::Select);
        triggerHapticTick(0.06f, 12);
    };

    auto applyLogoStyleLive = [&](int style) {
        style = std::clamp(style, 0, 3);
        m_setupCursor = style;
        if (m_cfg.platformBadgeStyle != style) {
            m_cfg.platformBadgeStyle = style;
            reloadPlatformBadgeAtlas();
            m_cfg.save();
        }
        m_audio.play(SoundId::Select);
        triggerHapticTick(0.06f, 12);
    };

    auto applyDockStyleLive = [&](int dockStyle) {
        dockStyle = (dockStyle == 1) ? 1 : 0;
        if (m_cfg.dockIconStyle == dockStyle) return;
        m_cfg.dockIconStyle = dockStyle;
        draw::setDockIconStyle(m_cfg.dockIconStyle);
        m_cfg.save();
        m_audio.play(SoundId::Select);
        triggerHapticTick(0.06f, 12);
    };

    auto applyFolderCoverLive = [&](int coverStyle) {
        coverStyle = std::clamp(coverStyle, 0, 3);
        if (m_cfg.folderCoverStyle == coverStyle) return;
        m_cfg.folderCoverStyle = coverStyle;
        m_cfg.folderPeekIcons = (coverStyle == 0);
        reloadPlatformBadgeAtlas();
        m_cfg.save();
        m_audio.play(SoundId::Select);
        triggerHapticTick(0.06f, 12);
    };

    auto toggleExtraOption = [&](int idx) {
        switch (idx) {
            case 0: // Include Retro ROMs on HOME
                m_cfg.showPortsRetroOnHome = !m_cfg.showPortsRetroOnHome;
                m_audio.play(m_cfg.showPortsRetroOnHome ? SoundId::ToggleOn : SoundId::ToggleOff);
                break;
            case 1: // Folders Placement (Folders First / End / Hidden)
                m_cfg.folderPlacement = (m_cfg.folderPlacement + 1) % 3;
                m_audio.play(SoundId::Select);
                break;
            case 2: // Folder Cover Icon (Game Icons 2x2 / Compact Icon / Full-Color Logo / Minimal White)
                m_cfg.folderCoverStyle = (m_cfg.folderCoverStyle + 1) % 4;
                m_cfg.folderPeekIcons = (m_cfg.folderCoverStyle == 0);
                reloadPlatformBadgeAtlas();
                m_audio.play(SoundId::Select);
                break;
            case 3: // Homebrew Folder
                m_cfg.showHomebrewFolder = !m_cfg.showHomebrewFolder;
                m_audio.play(m_cfg.showHomebrewFolder ? SoundId::ToggleOn : SoundId::ToggleOff);
                break;
            case 4: // SFX Sound Pack (audition live!)
                m_cfg.sfxPack = (m_cfg.sfxPack + 1) % 5; // Cycle clean-room packs 0..4
                m_audio.previewSfxPack(m_cfg.sfxPack);
                break;
            case 5: // Console Folder Sounds
                m_cfg.consoleFolderSounds = !m_cfg.consoleFolderSounds;
                m_audio.play(m_cfg.consoleFolderSounds ? SoundId::ToggleOn : SoundId::ToggleOff);
                break;
            case 6: // 24-Hour Clock
                m_cfg.use24HourClock = !m_cfg.use24HourClock;
                m_sys.forcePollNow();
                m_audio.play(m_cfg.use24HourClock ? SoundId::ToggleOn : SoundId::ToggleOff);
                break;
            case 7: // 3DS Gift Wrap New Installs
                m_cfg.giftWrapNewInstalls = !m_cfg.giftWrapNewInstalls;
                m_audio.play(m_cfg.giftWrapNewInstalls ? SoundId::ToggleOn : SoundId::ToggleOff);
                break;
            default:
                return;
        }
        triggerHapticTick(0.06f, 12);
        m_cfg.save();
    };

    // Global Skip Setup (+) anytime
    if (in.isDown(nxui::Button::Plus)) {
        m_audio.play(SoundId::Select);
        closeSetupWizard(true);
        showToast("Welcome to Chrysalis-NX! Re-run setup anytime in Settings.", 2.4f);
        return;
    }

    // Touch handling across nav buttons, cards & sub-pills
    if (in.touchDown()) {
        const float tx = in.touchX(), ty = in.touchY();
        if (m_setupSkipBtnRect.width > 1.f && m_setupSkipBtnRect.expanded(4.f).contains(tx, ty)) {
            m_audio.play(SoundId::Select);
            closeSetupWizard(true);
            showToast("Setup skipped — re-run anytime in Settings.", 2.2f);
            return;
        }
        if (m_setupBackBtnRect.width > 1.f && m_setupBackBtnRect.expanded(4.f).contains(tx, ty)) {
            if (m_setupStep > 0) {
                goToStep(m_setupStep - 1);
                return;
            }
            if (m_setupFromSettings) {
                m_audio.play(SoundId::Back);
                closeSetupWizard(false);
                return;
            }
        }
        if (m_setupNextBtnRect.width > 1.f && m_setupNextBtnRect.expanded(4.f).contains(tx, ty)) {
            if (m_setupStep + 1 < kStepCount) {
                goToStep(m_setupStep + 1);
            } else {
                m_audio.play(SoundId::Launch);
                triggerHapticTick(0.09f, 18);
                closeSetupWizard(true);
                showToast("Welcome to Chrysalis-NX!", 2.2f);
            }
            return;
        }

        if (m_setupStep == 0) {
            const auto& accs = m_sys.accounts();
            const int maxCards = std::min<int>(static_cast<int>(accs.size()), 6) + 1;
            for (int i = 0; i < maxCards && i < 8; ++i) {
                if (m_setupCardRects[i].width > 1.f && m_setupCardRects[i].contains(tx, ty)) {
                    m_setupCursor = i;
                    const int shownAccs = std::min<int>(static_cast<int>(accs.size()), 6);
                    if (i < shownAccs) {
                        m_cfg.defaultUserUidHex = accs[i].uidHex;
                        m_sys.setActiveAccount(i);
                    } else {
                        m_cfg.defaultUserUidHex.clear();
                    }
                    m_cfg.save();
                    m_audio.play(SoundId::Select);
                    triggerHapticTick(0.07f, 14);
                    goToStep(1);
                    return;
                }
            }
        } else if (m_setupStep == 1) {
            if (m_discord.state() == DiscordService::State::Ready) {
                if (m_setupCardRects[0].width > 1.f && m_setupCardRects[0].contains(tx, ty)) {
                    goToStep(2);
                    return;
                }
            } else if (!m_setupQrStarted) {
                if (m_setupCardRects[0].width > 1.f && m_setupCardRects[0].contains(tx, ty)) {
                    m_setupCursor = 0;
                    m_setupQrStarted = true;
                    m_discord.activate();
                    m_discord.startQrLogin();
                    m_audio.play(SoundId::Select);
                    return;
                }
                if (m_setupCardRects[1].width > 1.f && m_setupCardRects[1].contains(tx, ty)) {
                    goToStep(2);
                    return;
                }
            } else {
                if (m_setupCardRects[0].width > 1.f && m_setupCardRects[0].contains(tx, ty) &&
                    (m_discord.state() == DiscordService::State::Failed ||
                     m_discord.state() == DiscordService::State::SignedOut)) {
                    m_discord.activate();
                    m_discord.startQrLogin();
                    m_audio.play(SoundId::Select);
                    return;
                }
                if (m_setupCardRects[1].width > 1.f && m_setupCardRects[1].contains(tx, ty)) {
                    goToStep(2);
                    return;
                }
            }
        } else if (m_setupStep == 2) {
            for (int i = 0; i < 4; ++i) {
                if (m_setupCardRects[i].width > 1.f && m_setupCardRects[i].contains(tx, ty)) {
                    m_setupCursor = i;
                    m_cfg.layoutMode = static_cast<HomeLayoutMode>(i);
                    m_sgdb.setCoverPreloadEnabled(m_cfg.layoutMode == HomeLayoutMode::CinemaCovers);
                    m_cfg.save();
                    m_audio.play(SoundId::Select);
                    triggerHapticTick(0.06f, 12);
                    return;
                }
            }
            for (int v = 0; v < 3; ++v) {
                if (m_setupSubRects[v].width > 1.f && m_setupSubRects[v].contains(tx, ty)) {
                    applyVisualModeLive(static_cast<VisualMode>(v));
                    return;
                }
            }
            for (int d = 0; d < 2; ++d) {
                if (m_setupSubRects[3 + d].width > 1.f && m_setupSubRects[3 + d].contains(tx, ty)) {
                    applyDockStyleLive(d);
                    return;
                }
            }
        } else if (m_setupStep == 3) {
            for (int i = 0; i < 4; ++i) {
                if (m_setupCardRects[i].width > 1.f && m_setupCardRects[i].contains(tx, ty)) {
                    applyLogoStyleLive(i);
                    return;
                }
            }
            for (int k = 0; k < 4; ++k) {
                if (m_setupSubRects[k].width > 1.f && m_setupSubRects[k].contains(tx, ty)) {
                    applyFolderCoverLive(k);
                    return;
                }
            }
            if (m_setupSubRects[4].width > 1.f && m_setupSubRects[4].expanded(4.f).contains(tx, ty)) {
                m_cfg.showPlatformBadges = !m_cfg.showPlatformBadges;
                m_cfg.save();
                m_audio.play(m_cfg.showPlatformBadges ? SoundId::ToggleOn : SoundId::ToggleOff);
                triggerHapticTick(0.06f, 12);
                return;
            }
        } else if (m_setupStep == 4) {
            for (int i = 0; i < 8; ++i) {
                if (m_setupCardRects[i].width > 1.f && m_setupCardRects[i].contains(tx, ty)) {
                    m_setupCursor = i;
                    toggleExtraOption(i);
                    return;
                }
            }
        }
    }

    // Back / Previous Step (B)
    if (in.isDown(nxui::Button::B)) {
        if (m_setupStep == 1 && m_setupQrStarted) {
            leaveDiscordQrIfNeeded();
            m_audio.play(SoundId::Back);
            return;
        }
        if (m_setupStep > 0) {
            goToStep(m_setupStep - 1);
            return;
        }
        if (m_setupFromSettings) {
            m_audio.play(SoundId::Back);
            closeSetupWizard(false);
            return;
        }
    }

    // Quick Step Jump (R = Next, L = Back)
    if (in.isDown(nxui::Button::R) && m_setupStep + 1 < kStepCount) {
        goToStep(m_setupStep + 1);
        return;
    }
    if (in.isDown(nxui::Button::L) && m_setupStep > 0) {
        goToStep(m_setupStep - 1);
        return;
    }

    // Per-step D-pad / Stick + A controls
    switch (m_setupStep) {
        case 0: { // Default Profile
            const auto& accs = m_sys.accounts();
            const int shownAccs = std::min<int>(static_cast<int>(accs.size()), 6);
            const int total = shownAccs + 1; // profiles + "Ask Every Time"
            if (nav.left) {
                m_setupCursor = (m_setupCursor - 1 + total) % total;
                m_audio.play(SoundId::Move);
            } else if (nav.right) {
                m_setupCursor = (m_setupCursor + 1) % total;
                m_audio.play(SoundId::Move);
            } else if (in.isDown(nxui::Button::A)) {
                if (m_setupCursor < shownAccs) {
                    m_cfg.defaultUserUidHex = accs[m_setupCursor].uidHex;
                    m_sys.setActiveAccount(m_setupCursor);
                } else {
                    m_cfg.defaultUserUidHex.clear();
                }
                m_cfg.save();
                m_audio.play(SoundId::Select);
                triggerHapticTick(0.07f, 14);
                goToStep(1);
            }
            break;
        }
        case 1: { // Discord (Optional)
            const bool signedIn = (m_discord.state() == DiscordService::State::Ready);
            if (signedIn) {
                if (in.isDown(nxui::Button::A)) {
                    goToStep(2);
                }
                break;
            }
            if (m_setupQrStarted) {
                const auto st = m_discord.state();
                if (in.isDown(nxui::Button::X)) {
                    goToStep(2); // Skip / continue
                } else if (in.isDown(nxui::Button::A) &&
                           (st == DiscordService::State::Failed || st == DiscordService::State::SignedOut)) {
                    m_discord.activate();
                    m_discord.startQrLogin();
                    m_audio.play(SoundId::Select);
                    triggerHapticTick(0.06f, 12);
                }
                break;
            }
            if (nav.left || nav.right) {
                m_setupCursor = 1 - std::clamp(m_setupCursor, 0, 1);
                m_audio.play(SoundId::Move);
            } else if (in.isDown(nxui::Button::X)) {
                goToStep(2);
            } else if (in.isDown(nxui::Button::A)) {
                if (m_setupCursor == 0) {
                    m_setupQrStarted = true;
                    m_discord.activate();
                    m_discord.startQrLogin();
                    m_audio.play(SoundId::Select);
                    triggerHapticTick(0.06f, 12);
                } else {
                    goToStep(2);
                }
            }
            break;
        }
        case 2: { // Layout + Visual Theme + Bottom Dock Icons
            if (in.isDown(nxui::Button::ZL) || in.isDown(nxui::Button::ZR)) {
                applyDockStyleLive(1 - m_cfg.dockIconStyle);
                break;
            }
            if (nav.left) {
                m_setupCursor = (m_setupCursor + 3) % 4;
                m_cfg.layoutMode = static_cast<HomeLayoutMode>(m_setupCursor);
                m_sgdb.setCoverPreloadEnabled(m_cfg.layoutMode == HomeLayoutMode::CinemaCovers);
                m_cfg.save();
                m_audio.play(SoundId::Move);
            } else if (nav.right) {
                m_setupCursor = (m_setupCursor + 1) % 4;
                m_cfg.layoutMode = static_cast<HomeLayoutMode>(m_setupCursor);
                m_sgdb.setCoverPreloadEnabled(m_cfg.layoutMode == HomeLayoutMode::CinemaCovers);
                m_cfg.save();
                m_audio.play(SoundId::Move);
            } else if (nav.down || nav.up) {
                const int vm = (static_cast<int>(m_cfg.visualMode) + (nav.down ? 1 : 2)) % 3;
                applyVisualModeLive(static_cast<VisualMode>(vm));
            } else if (in.isDown(nxui::Button::A)) {
                m_cfg.layoutMode = static_cast<HomeLayoutMode>(std::clamp(m_setupCursor, 0, 3));
                m_sgdb.setCoverPreloadEnabled(m_cfg.layoutMode == HomeLayoutMode::CinemaCovers);
                m_cfg.save();
                goToStep(3);
            }
            break;
        }
        case 3: { // Platform Logo Style + Show/Hide Tile Logos + Standalone Folder Cover Icon
            if (in.isDown(nxui::Button::Y)) {
                m_cfg.showPlatformBadges = !m_cfg.showPlatformBadges;
                m_cfg.save();
                m_audio.play(m_cfg.showPlatformBadges ? SoundId::ToggleOn : SoundId::ToggleOff);
                triggerHapticTick(0.06f, 12);
                break;
            }
            if (in.isDown(nxui::Button::ZL) || nav.up) {
                applyFolderCoverLive((m_cfg.folderCoverStyle + 3) % 4);
                break;
            }
            if (in.isDown(nxui::Button::ZR) || nav.down) {
                applyFolderCoverLive((m_cfg.folderCoverStyle + 1) % 4);
                break;
            }
            if (nav.left) {
                applyLogoStyleLive((m_setupCursor + 3) % 4);
            } else if (nav.right) {
                applyLogoStyleLive((m_setupCursor + 1) % 4);
            } else if (in.isDown(nxui::Button::A)) {
                applyLogoStyleLive(m_setupCursor);
                goToStep(4);
            }
            break;
        }
        case 4: { // Library & Quick Extras (2 columns x 4 rows = 8 options on one page!)
            int col = (m_setupCursor >= 4) ? 1 : 0;
            int row = m_setupCursor % 4;
            if (nav.up) {
                row = (row + 3) % 4;
                m_setupCursor = col * 4 + row;
                m_audio.play(SoundId::Move);
            } else if (nav.down) {
                row = (row + 1) % 4;
                m_setupCursor = col * 4 + row;
                m_audio.play(SoundId::Move);
            } else if (nav.left || nav.right) {
                col = 1 - col;
                m_setupCursor = col * 4 + row;
                m_audio.play(SoundId::Move);
            } else if (in.isDown(nxui::Button::A)) {
                toggleExtraOption(m_setupCursor);
            }
            break;
        }
        case 5: { // All Set!
            if (in.isDown(nxui::Button::A)) {
                m_audio.play(SoundId::Launch);
                triggerHapticTick(0.09f, 18);
                closeSetupWizard(true);
                showToast("Welcome to Chrysalis-NX!", 2.2f);
            }
            break;
        }
        default: break;
    }
}

void ChrysalisApp::renderSetupWizardModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();

    // Reset hit rects cleanly every frame
    for (auto& r : m_setupCardRects) r = {};
    for (auto& r : m_setupSubRects)  r = {};
    m_setupNextBtnRect = {};
    m_setupBackBtnRect = {};
    m_setupSkipBtnRect = {};

    // Serene animated Wii U / 3DS-inspired full-screen setup stage
    draw::drawChrysalisPatternBg(ren, pal, m_time);
    ren.drawGradientRect({0.f, 0.f, kScreenW, 240.f},
                         pal.accentMint.withAlpha(pal.isDark ? 0.14f : 0.12f),
                         nxui::Color(0.f, 0.f, 0.f, 0.f));

    // ── Top Floating Header: Brand Pill | 5-Step Progress Dots | Skip Pill ───
    {
        const nxui::Vec2 bsz = m_fonts.small.measure("Chrysalis-NX Setup");
        const nxui::Rect brandPill{36.f, 22.f, std::max(216.f, bsz.x + 56.f), 40.f};
        draw::drawShadow(ren, brandPill, 20.f, pal.isDark ? 0.25f : 0.10f);
        ren.drawRoundedRect(brandPill, pal.surfacePill, 20.f);
        ren.drawRoundedRectOutline(brandPill, pal.surfacePillBorder, 20.f, 1.f);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSparkle,
                                {brandPill.x + 22.f, brandPill.center().y}, pal.accentMint, 19.f);
        ren.drawText("Chrysalis-NX Setup",
                     {brandPill.x + 38.f, brandPill.center().y - bsz.y * 0.5f - 0.5f},
                     &m_fonts.small, pal.textPrimary);
    }

    // Centered 6-step Nintendo-style pill stepper
    {
        const float stepW = 94.f;
        const float gap   = 8.f;
        const float totalW = kStepCount * stepW + (kStepCount - 1) * gap;
        float sx = (kScreenW - totalW) * 0.5f;
        const float sy = 26.f;
        for (int i = 0; i < kStepCount; ++i) {
            const nxui::Rect sr{sx, sy, stepW, 32.f};
            const bool done   = (i < m_setupStep);
            const bool active = (i == m_setupStep);
            const nxui::Color bg = active ? pal.accentMint
                                 : (done  ? pal.accentMint.withAlpha(pal.isDark ? 0.26f : 0.18f)
                                          : pal.surfacePill);
            ren.drawRoundedRect(sr, bg, 16.f);
            ren.drawRoundedRectOutline(sr, active ? pal.accentMint
                                                  : (done ? pal.accentMint.withAlpha(0.55f) : pal.surfacePillBorder),
                                       16.f, active ? 1.5f : 1.f);
            std::string lbl = std::to_string(i + 1) + ". " + kStepLabels[i];
            const nxui::Vec2 lsz = m_fonts.micro.measure(lbl);
            const nxui::Color fg = active ? nxui::Color::white()
                                 : (done  ? pal.accentMint : pal.textMuted);
            ren.drawText(lbl, {sr.center().x - lsz.x * 0.5f, sr.center().y - lsz.y * 0.5f - 0.5f},
                         &m_fonts.micro, fg);
            sx += stepW + gap;
        }
    }

    // Top-right Skip Setup pill (dynamically sized from measured text so zero clipping)
    {
        const nxui::Vec2 ssz = m_fonts.small.measure("Skip Setup");
        const float skipW = std::max(150.f, ssz.x + 58.f);
        m_setupSkipBtnRect = {kScreenW - 36.f - skipW, 22.f, skipW, 40.f};
        draw::drawShadow(ren, m_setupSkipBtnRect, 20.f, pal.isDark ? 0.25f : 0.10f);
        ren.drawRoundedRect(m_setupSkipBtnRect, pal.surfacePill, 20.f);
        ren.drawRoundedRectOutline(m_setupSkipBtnRect, pal.surfacePillBorder, 20.f, 1.f);
        const float chipW = draw::drawButtonChip(ren, m_setupSkipBtnRect.x + 12.f,
                                                 m_setupSkipBtnRect.center().y, "+", pal, m_fonts);
        ren.drawText("Skip Setup",
                     {m_setupSkipBtnRect.x + 18.f + chipW, m_setupSkipBtnRect.center().y - ssz.y * 0.5f - 0.5f},
                     &m_fonts.small, pal.textSecondary);
    }

    // ── Main Glass Center Stage Card ─────────────────────────────────────────
    const float slideOff = (1.f - m_setupStepAnim) * 14.f;
    const nxui::Rect card{100.f, 82.f + slideOff, 1080.f, 544.f};
    draw::drawShadow(ren, card, 26.f, pal.isDark ? 0.42f : 0.16f);
    ren.drawRoundedRect(card, pal.cardBg, 26.f);
    ren.drawRoundedRectOutline(card, pal.accentMint.withAlpha(0.55f), 26.f, 1.6f);

    auto drawStepHeading = [&](const char* title, const char* sub) {
        const nxui::Vec2 tsz = m_fonts.title.measure(title);
        ren.drawText(title, {card.center().x - tsz.x * 0.5f, card.y + 26.f}, &m_fonts.title, pal.textPrimary);
        if (sub && sub[0]) {
            const nxui::Vec2 ssz = m_fonts.body.measure(sub);
            ren.drawText(sub, {card.center().x - ssz.x * 0.5f, card.y + 68.f}, &m_fonts.body, pal.textSecondary);
        }
    };

    if (m_setupStep == 0) {
        // ── STEP 0: DEFAULT USER PROFILE ─────────────────────────────────────
        drawStepHeading("Welcome to Chrysalis-NX",
                        "Choose your default Switch profile (or choose Ask Every Time).");

        const auto& accs = m_sys.accounts();
        const int shownAccs = std::min<int>(static_cast<int>(accs.size()), 6);
        const int totalCards = shownAccs + 1;
        const float cw = (totalCards <= 4) ? 200.f : (totalCards <= 5 ? 176.f : 138.f);
        const float ch = 228.f;
        const float gap = (totalCards <= 5) ? 20.f : 12.f;
        const float rowW = static_cast<float>(totalCards) * cw + static_cast<float>(totalCards - 1) * gap;
        const float startX = card.center().x - rowW * 0.5f;
        const float cardY = card.y + 138.f;

        for (int i = 0; i < totalCards && i < 8; ++i) {
            const nxui::Rect r{startX + static_cast<float>(i) * (cw + gap), cardY, cw, ch};
            m_setupCardRects[i] = r;
            const bool foc = (m_setupCursor == i);
            const bool isAskCard = (i == shownAccs);
            const bool isCurrent = isAskCard
                ? m_cfg.defaultUserUidHex.empty()
                : (accs[i].uidHex == m_cfg.defaultUserUidHex);

            nxui::Rect dr = foc ? r.expanded(4.f) : r;
            if (foc) dr.y -= 4.f;

            draw::drawShadow(ren, dr, 20.f, foc ? 0.30f : 0.14f);
            ren.drawRoundedRect(dr, foc ? pal.accentMint.withAlpha(pal.isDark ? 0.22f : 0.14f) : pal.surfacePill, 20.f);
            ren.drawRoundedRectOutline(dr, foc ? pal.accentMint : (isCurrent ? pal.accentMint.withAlpha(0.50f) : pal.cardDivider),
                                       20.f, foc ? 2.4f : 1.1f);

            const float avSize = std::min(92.f, cw * 0.56f);
            const nxui::Rect avR{dr.center().x - avSize * 0.5f, dr.y + 28.f, avSize, avSize};
            if (!isAskCard) {
                ren.drawCircle(avR.center(), avSize * 0.5f + 3.f, foc ? pal.accentMint : pal.cardDivider);
                if (accs[i].avatar && accs[i].avatar->valid()) {
                    draw::drawTextureCoverRounded(ren, accs[i].avatar.get(), avR, avSize * 0.5f);
                } else {
                    ren.drawCircle(avR.center(), avSize * 0.5f, pal.accentMint.withAlpha(0.8f));
                    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPerson,
                                            avR.center(), nxui::Color::white(), avSize * 0.52f);
                }
            } else {
                ren.drawCircle(avR.center(), avSize * 0.5f, pal.badgeSessions.withAlpha(0.22f));
                ren.drawRoundedRectOutline(avR, pal.badgeSessions.withAlpha(0.75f), avSize * 0.5f, 1.8f);
                draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kGroup,
                                        avR.center(), pal.badgeSessions, avSize * 0.48f);
            }

            const std::string name = isAskCard ? "Ask Every Time" : accs[i].nickname;
            const std::string fit = draw::ellipsize(name, m_fonts.body, dr.width - 18.f);
            const nxui::Vec2 nsz = m_fonts.body.measure(fit);
            ren.drawText(fit, {dr.center().x - nsz.x * 0.5f, avR.bottom() + 18.f},
                         &m_fonts.body, pal.textPrimary);

            const char* sub = isAskCard ? "Pick per launch" : (isCurrent ? "Current Default" : "Press A to pick");
            const nxui::Vec2 ssz = m_fonts.micro.measure(sub);
            ren.drawText(sub, {dr.center().x - ssz.x * 0.5f, avR.bottom() + 44.f},
                         &m_fonts.micro, isCurrent ? pal.accentMint : pal.textMuted);
        }

        const char* foot = "Games launch straight into your default profile — change anytime in Settings.";
        const nxui::Vec2 fsz = m_fonts.micro.measure(foot);
        ren.drawText(foot, {card.center().x - fsz.x * 0.5f, card.bottom() - 40.f}, &m_fonts.micro, pal.textMuted);

    } else if (m_setupStep == 1) {
        // ── STEP 1: DISCORD SETUP (OPTIONAL + 1-TAP SKIP!) ───────────────────
        drawStepHeading("Connect Discord (Optional)",
                        "See friends online, receive DM alerts, and share Now Playing from your Switch.");

        const bool signedIn = (m_discord.state() == DiscordService::State::Ready);
        if (signedIn) {
            const nxui::Rect okCard{card.center().x - 270.f, card.y + 148.f, 540.f, 220.f};
            m_setupCardRects[0] = okCard;
            ren.drawRoundedRect(okCard, pal.accentMint.withAlpha(0.14f), 22.f);
            ren.drawRoundedRectOutline(okCard, pal.accentMint, 22.f, 2.f);
            ren.drawCircle({okCard.center().x, okCard.y + 66.f}, 34.f, nxui::Color(0x5865F2FFu));
            if (!draw::drawUiIconContain(ren, draw::UiIconId::BrandDiscord,
                                         {okCard.center().x - 20.f, okCard.y + 46.f, 40.f, 40.f},
                                         nxui::Color::white())) {
                draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kCheckCircle,
                                        {okCard.center().x, okCard.y + 66.f}, nxui::Color::white(), 32.f);
            }
            const std::string connTxt = "Signed in as " + m_discord.myName();
            const nxui::Vec2 csz = m_fonts.heading.measure(connTxt);
            ren.drawText(connTxt, {okCard.center().x - csz.x * 0.5f, okCard.y + 116.f},
                         &m_fonts.heading, pal.textPrimary);
            const char* sub = "Press A or tap Continue to choose your HOME layout!";
            const nxui::Vec2 ssz = m_fonts.small.measure(sub);
            ren.drawText(sub, {okCard.center().x - ssz.x * 0.5f, okCard.y + 158.f},
                         &m_fonts.small, pal.accentMint);

        } else if (m_setupQrStarted) {
            // Live scannable QR card on left + instructions & Skip on right
            const nxui::Rect qrBox{card.x + 124.f, card.y + 132.f, 260.f, 260.f};
            ren.drawRoundedRect(qrBox, nxui::Color::white(), 20.f);
            ren.drawRoundedRectOutline(qrBox, nxui::Color(0x5865F2CCu), 20.f, 2.2f);

            const auto dState = m_discord.state();
            const std::string qrUrl = m_discord.qrUrl();
            if (dState == DiscordService::State::QrLogin && !qrUrl.empty()) {
                if (qrUrl != m_cachedQrUrl) {
                    try {
                        const auto qr = qrcodegen::QrCode::encodeText(qrUrl.c_str(), qrcodegen::QrCode::Ecc::LOW);
                        m_cachedQrUrl = qrUrl;
                        m_cachedQrSize = qr.getSize();
                        m_cachedQrModules.assign(static_cast<size_t>(m_cachedQrSize * m_cachedQrSize), 0);
                        for (int y = 0; y < m_cachedQrSize; ++y)
                            for (int x = 0; x < m_cachedQrSize; ++x)
                                m_cachedQrModules[static_cast<size_t>(y * m_cachedQrSize + x)] = qr.getModule(x, y) ? 1 : 0;
                    } catch (...) {
                        m_cachedQrUrl = qrUrl;
                        m_cachedQrSize = 0;
                        m_cachedQrModules.clear();
                    }
                }
                if (m_cachedQrSize > 0 && !m_cachedQrModules.empty()) {
                    draw::drawQrMatrix(ren, qrBox.shrunk(14.f), m_cachedQrSize, m_cachedQrModules);
                }
            } else if (dState == DiscordService::State::Connecting) {
                ren.drawCircle({qrBox.center().x, qrBox.center().y - 18.f}, 28.f, nxui::Color(0x5865F2FFu));
                draw::drawUiIconContain(ren, draw::UiIconId::BrandDiscord,
                                        {qrBox.center().x - 16.f, qrBox.center().y - 34.f, 32.f, 32.f},
                                        nxui::Color::white());
                const char* waitTxt = "Signing in...";
                const nxui::Vec2 wsz = m_fonts.small.measure(waitTxt);
                ren.drawText(waitTxt, {qrBox.center().x - wsz.x * 0.5f, qrBox.center().y + 22.f},
                             &m_fonts.small, nxui::Color(0x283044FFu));
            } else if (dState == DiscordService::State::Failed || dState == DiscordService::State::SignedOut) {
                const char* errHdr = (dState == DiscordService::State::Failed) ? "Connection Failed" : "QR Code Expired";
                const nxui::Vec2 esz = m_fonts.body.measure(errHdr);
                ren.drawText(errHdr, {qrBox.center().x - esz.x * 0.5f, qrBox.center().y - 24.f},
                             &m_fonts.body, nxui::Color(0xD93B4EFFu));
                const std::string detail = m_discord.error().empty() ? "Check Wi-Fi and press A to retry" : m_discord.error();
                const std::string fitD = draw::ellipsize(detail, m_fonts.micro, qrBox.width - 28.f);
                const nxui::Vec2 dsz = m_fonts.micro.measure(fitD);
                ren.drawText(fitD, {qrBox.center().x - dsz.x * 0.5f, qrBox.center().y + 8.f},
                             &m_fonts.micro, nxui::Color(0x4A5368FFu));
            } else {
                const char* waitTxt = "Generating QR Code...";
                const nxui::Vec2 wsz = m_fonts.small.measure(waitTxt);
                ren.drawText(waitTxt, {qrBox.center().x - wsz.x * 0.5f, qrBox.center().y - wsz.y * 0.5f},
                             &m_fonts.small, nxui::Color(0x283044FFu));
            }

            const float rx = qrBox.right() + 48.f;
            float ry = card.y + 148.f;
            ren.drawText("Scan with Discord Mobile", {rx, ry}, &m_fonts.heading, pal.textPrimary);
            ry += 42.f;
            ren.drawText("1. Open Discord on your phone", {rx, ry}, &m_fonts.body, pal.textSecondary); ry += 32.f;
            ren.drawText("2. Tap You  ->  Settings  ->  Scan QR Code", {rx, ry}, &m_fonts.body, pal.textSecondary); ry += 32.f;
            ren.drawText("3. Confirm sign-in (we'll advance automatically!)", {rx, ry}, &m_fonts.body, pal.textSecondary); ry += 42.f;

            std::string stTxt = (dState == DiscordService::State::Failed && !m_discord.error().empty())
                ? m_discord.error()
                : m_discord.qrStatus();
            if (stTxt.empty()) {
                stTxt = (dState == DiscordService::State::Connecting)
                    ? "Connecting to Discord..."
                    : "Waiting for Discord phone scan...";
            }
            ren.drawText(draw::ellipsize(stTxt, m_fonts.small, 470.f), {rx, ry}, &m_fonts.small,
                         (dState == DiscordService::State::Failed) ? nxui::Color(0xFF6B7AFFu) : nxui::Color(0x7B88FFFFu));
            ry += 38.f;

            float btnX = rx;
            if (dState == DiscordService::State::Failed || dState == DiscordService::State::SignedOut) {
                m_setupCardRects[0] = {btnX, ry, 174.f, 42.f};
                ren.drawRoundedRect(m_setupCardRects[0], nxui::Color(0x5865F2FFu), 21.f);
                const nxui::Vec2 rsz = m_fonts.small.measure("Retry QR (A)");
                ren.drawText("Retry QR (A)",
                             {m_setupCardRects[0].center().x - rsz.x * 0.5f,
                              m_setupCardRects[0].center().y - rsz.y * 0.5f - 0.5f},
                             &m_fonts.small, nxui::Color::white());
                btnX += 188.f;
            }
            m_setupCardRects[1] = {btnX, ry, 210.f, 42.f};
            ren.drawRoundedRect(m_setupCardRects[1], pal.surfacePill, 21.f);
            ren.drawRoundedRectOutline(m_setupCardRects[1], pal.surfacePillBorder, 21.f, 1.3f);
            const nxui::Vec2 sksz = m_fonts.small.measure("Skip for Now (X)");
            ren.drawText("Skip for Now (X)",
                         {m_setupCardRects[1].center().x - sksz.x * 0.5f,
                          m_setupCardRects[1].center().y - sksz.y * 0.5f - 0.5f},
                         &m_fonts.small, pal.textPrimary);

        } else {
            // Clean 2-card choice: Sign In with QR Code vs Skip for Now
            const float cw = 370.f, ch = 240.f, gap = 36.f;
            const float sx = card.center().x - (cw * 2.f + gap) * 0.5f;
            const float cy = card.y + 140.f;

            for (int i = 0; i < 2; ++i) {
                const nxui::Rect r{sx + static_cast<float>(i) * (cw + gap), cy, cw, ch};
                m_setupCardRects[i] = r;
                const bool foc = (m_setupCursor == i);
                nxui::Rect dr = foc ? r.expanded(4.f) : r;
                if (foc) dr.y -= 4.f;

                const nxui::Color accentCol = (i == 0) ? nxui::Color(0x5865F2FFu) : pal.accentMint;
                draw::drawShadow(ren, dr, 22.f, foc ? 0.30f : 0.14f);
                ren.drawRoundedRect(dr, foc ? accentCol.withAlpha(pal.isDark ? 0.24f : 0.14f) : pal.surfacePill, 22.f);
                ren.drawRoundedRectOutline(dr, foc ? accentCol : pal.cardDivider, 22.f, foc ? 2.4f : 1.1f);

                const nxui::Vec2 ic{dr.center().x, dr.y + 68.f};
                ren.drawCircle(ic, 34.f, accentCol.withAlpha(i == 0 ? 1.f : 0.20f));
                if (i == 0) {
                    if (!draw::drawUiIconContain(ren, draw::UiIconId::BrandDiscord,
                                                 {ic.x - 20.f, ic.y - 20.f, 40.f, 40.f}, nxui::Color::white())) {
                        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kGroup, ic, nxui::Color::white(), 32.f);
                    }
                } else {
                    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kChevron, ic, pal.accentMint, 34.f);
                }

                const char* title = (i == 0) ? "Sign In with QR Code" : "Skip for Now";
                const char* desc1 = (i == 0) ? "Scan with the Discord phone app" : "Jump straight into Chrysalis";
                const char* desc2 = (i == 0) ? "Requires an active Wi-Fi connection" : "Sign in anytime by pressing [L] on HOME";

                const nxui::Vec2 tsz = m_fonts.heading.measure(title);
                ren.drawText(title, {dr.center().x - tsz.x * 0.5f, dr.y + 120.f}, &m_fonts.heading, pal.textPrimary);
                const nxui::Vec2 d1 = m_fonts.small.measure(desc1);
                ren.drawText(desc1, {dr.center().x - d1.x * 0.5f, dr.y + 158.f}, &m_fonts.small, pal.textSecondary);
                const nxui::Vec2 d2 = m_fonts.micro.measure(desc2);
                ren.drawText(desc2, {dr.center().x - d2.x * 0.5f, dr.y + 186.f}, &m_fonts.micro, pal.textMuted);
            }
        }

    } else if (m_setupStep == 2) {
        // ── STEP 2: HOME LAYOUT + LIVE VISUAL THEME ──────────────────────────
        drawStepHeading("Pick Your HOME Layout", nullptr);

        // Prominent native-glyph tip pill telling the user they can press X anytime!
        {
            const char* tipText = "You can switch layouts anytime on HOME by pressing X!";
            const nxui::Vec2 tsz = m_fonts.small.measure(tipText);
            const float pw = tsz.x + 62.f;
            const nxui::Rect pill{card.center().x - pw * 0.5f, card.y + 72.f, pw, 32.f};
            ren.drawRoundedRect(pill, pal.accentMint.withAlpha(pal.isDark ? 0.22f : 0.14f), 16.f);
            ren.drawRoundedRectOutline(pill, pal.accentMint.withAlpha(0.65f), 16.f, 1.2f);
            const float cw = draw::drawButtonChip(ren, pill.x + 12.f, pill.center().y, "X", pal, m_fonts);
            ren.drawText(tipText, {pill.x + 18.f + cw, pill.center().y - tsz.y * 0.5f - 0.5f},
                         &m_fonts.small, pal.textPrimary);
        }

        // 4 live interactive miniature wireframe layout cards
        const float cw = 228.f, ch = 220.f, gap = 20.f;
        const float sx = card.center().x - (4.f * cw + 3.f * gap) * 0.5f;
        const float cy = card.y + 122.f;

        for (int i = 0; i < 4; ++i) {
            const HomeLayoutMode lm = static_cast<HomeLayoutMode>(i);
            const nxui::Rect r{sx + static_cast<float>(i) * (cw + gap), cy, cw, ch};
            m_setupCardRects[i] = r;
            const bool sel = (m_cfg.layoutMode == lm);
            const bool foc = (m_setupCursor == i);
            nxui::Rect dr = foc ? r.expanded(4.f) : r;
            if (foc) dr.y -= 3.f;

            draw::drawShadow(ren, dr, 18.f, foc ? 0.28f : 0.12f);
            ren.drawRoundedRect(dr, sel ? pal.accentMint.withAlpha(pal.isDark ? 0.20f : 0.12f) : pal.surfacePill, 18.f);
            ren.drawRoundedRectOutline(dr, foc ? pal.accentMint : (sel ? pal.accentMint.withAlpha(0.65f) : pal.cardDivider),
                                       18.f, foc ? 2.4f : 1.1f);

            const nxui::Rect prevR{dr.x + 14.f, dr.y + 14.f, dr.width - 28.f, 114.f};
            drawLayoutMiniPreview(ren, prevR, lm, pal, sel || foc);

            const char* lt = layoutTitle(lm);
            const char* ls = layoutSubtitle(lm);
            const nxui::Vec2 lsz = m_fonts.body.measure(lt);
            ren.drawText(lt, {dr.center().x - lsz.x * 0.5f, prevR.bottom() + 14.f},
                         &m_fonts.body, sel ? pal.accentMint : pal.textPrimary);
            const nxui::Vec2 ssz = m_fonts.micro.measure(ls);
            ren.drawText(ls, {dr.center().x - ssz.x * 0.5f, prevR.bottom() + 40.f},
                         &m_fonts.micro, pal.textMuted);

            if (sel) {
                const nxui::Rect b{dr.center().x - 38.f, dr.bottom() - 28.f, 76.f, 20.f};
                ren.drawRoundedRect(b, pal.accentMint, 10.f);
                const nxui::Vec2 bsz = m_fonts.micro.measure("SELECTED");
                ren.drawText("SELECTED", {b.center().x - bsz.x * 0.5f, b.center().y - bsz.y * 0.5f - 0.5f},
                             &m_fonts.micro, nxui::Color::white());
            }
        }

        // Bottom Controls Row: Visual Theme (Left) | Bottom Dock Icons with LIVE pod previews (Right)!
        const float ctrlLblY = cy + ch + 22.f;
        const float ctrlPillY = ctrlLblY + 28.f;

        // Left: Visual Theme (Light / Dark / Glass)
        {
            const float lx = card.x + 42.f;
            ren.drawText("Visual Theme  (Up / Down):", {lx, ctrlLblY}, &m_fonts.small, pal.textSecondary);
            const float pw = 168.f, ph = 44.f, pgap = 12.f;
            const uint32_t vGlyphs[3] = {draw::icon::kSun, draw::icon::kMoon, draw::icon::kBlur};
            const char* vShort[3] = {"Light", "Dark", "Glass"};
            for (int v = 0; v < 3; ++v) {
                const VisualMode vm = static_cast<VisualMode>(v);
                const nxui::Rect pr{lx + static_cast<float>(v) * (pw + pgap), ctrlPillY, pw, ph};
                m_setupSubRects[v] = pr;
                const bool active = (m_cfg.visualMode == vm);
                ren.drawRoundedRect(pr, active ? pal.accentMint : pal.surfacePill, 22.f);
                ren.drawRoundedRectOutline(pr, active ? pal.accentMint : pal.surfacePillBorder, 22.f, active ? 1.8f : 1.f);
                draw::drawGlyphCentered(ren, m_fonts.icons, vGlyphs[v], {pr.x + 28.f, pr.center().y},
                                        active ? nxui::Color::white() : pal.textSecondary, 19.f);
                const nxui::Vec2 vsz = m_fonts.small.measure(vShort[v]);
                ren.drawText(vShort[v], {pr.x + 48.f, pr.center().y - vsz.y * 0.5f - 0.5f},
                             &m_fonts.small, active ? nxui::Color::white() : pal.textPrimary);
            }
        }

        // Right: Bottom Dock Icons (New Sculpted Glossy vs Classic Minimal Old) with live rendered dock pods!
        {
            const float rx = card.x + 596.f;
            ren.drawText("Bottom Dock Icons  (ZL / ZR):", {rx, ctrlLblY}, &m_fonts.small, pal.textSecondary);
            const float dw = 212.f, dh = 44.f, dgap = 16.f;
            const char* dLabels[2] = {"New Glossy", "Classic Old"};
            const draw::DockRenderSlot sampleA{DockAction::Snapshots, "", nullptr};
            const draw::DockRenderSlot sampleB{DockAction::Settings,  "", nullptr};
            for (int d = 0; d < 2; ++d) {
                const nxui::Rect pr{rx + static_cast<float>(d) * (dw + dgap), ctrlPillY, dw, dh};
                m_setupSubRects[3 + d] = pr;
                const bool active = (m_cfg.dockIconStyle == d);
                ren.drawRoundedRect(pr, active ? pal.accentMint : pal.surfacePill, 22.f);
                ren.drawRoundedRectOutline(pr, active ? pal.accentMint : pal.surfacePillBorder, 22.f, active ? 1.8f : 1.f);
                // Live side-by-side miniature dock pods rendered directly in New vs Classic style!
                const nxui::Rect pod1{pr.x + 12.f, pr.center().y - 12.f, 24.f, 24.f};
                const nxui::Rect pod2{pr.x + 40.f, pr.center().y - 12.f, 24.f, 24.f};
                draw::drawDockSlotPod(ren, pod1, sampleA, false, m_cfg.layoutMode, m_cfg.visualMode, pal, m_fonts, false, d);
                draw::drawDockSlotPod(ren, pod2, sampleB, false, m_cfg.layoutMode, m_cfg.visualMode, pal, m_fonts, false, d);
                const nxui::Vec2 dsz = m_fonts.small.measure(dLabels[d]);
                ren.drawText(dLabels[d], {pr.x + 74.f, pr.center().y - dsz.y * 0.5f - 0.5f},
                             &m_fonts.small, active ? nxui::Color::white() : pal.textPrimary);
            }
        }

    } else if (m_setupStep == 3) {
        // ── STEP 3: LIVE VISUAL PLATFORM LOGO STYLE & FOLDER COVER PICKER ───
        drawStepHeading("Platform Logos & Folder Covers",
                        "Left / Right picks logos  •  Y hides or shows logos on game icons  •  Up / Down flips folder covers.");

        // Live Interactive Preview Stage (uses REAL active atlas & draw helpers!)
        const nxui::Rect stage{card.x + 42.f, card.y + 106.f, card.width - 84.f, 152.f};
        ren.drawRoundedRect(stage, pal.cardSubtle, 20.f);
        ren.drawRoundedRectOutline(stage, pal.cardDivider, 20.f, 1.1f);

        // Column 1: Live Hero Platform Pills + Toggleable Tile Logos
        {
            const float c1x = stage.x + 22.f;
            ren.drawText("Hero & Tile Logos", {c1x, stage.y + 12.f}, &m_fonts.micro, pal.textMuted);
            // Interactive toggle pill to show/hide console logos on game icons (Y or Tap!)
            const nxui::Rect togR{stage.x + 164.f, stage.y + 7.f, 156.f, 24.f};
            m_setupSubRects[4] = togR;
            ren.drawRoundedRect(togR, m_cfg.showPlatformBadges ? pal.accentMint : pal.surfacePill, 12.f);
            ren.drawRoundedRectOutline(togR, m_cfg.showPlatformBadges ? pal.accentMint : pal.surfacePillBorder, 12.f, 1.1f);
            const char* togLbl = m_cfg.showPlatformBadges ? "Y  Icon Logos: On" : "Y  Icon Logos: Off";
            const nxui::Vec2 tsz = m_fonts.micro.measure(togLbl);
            ren.drawText(togLbl, {togR.center().x - tsz.x * 0.5f, togR.center().y - tsz.y * 0.5f - 0.5f},
                         &m_fonts.micro, m_cfg.showPlatformBadges ? nxui::Color::white() : pal.textSecondary);

            const float pw1 = draw::drawPlatformStatPill(ren, c1x, stage.y + 38.f, 34.f, pal.badgePlatform,
                                                         "NS", false, false, "Switch", m_fonts);
            if (c1x + pw1 + 10.f < stage.x + 310.f) {
                draw::drawPlatformStatPill(ren, c1x + pw1 + 10.f, stage.y + 38.f, 34.f, pal.badgePlatform,
                                           "psp", false, true, "PSP", m_fonts);
            }
            // Live tile micro-badges preview row (reflects m_cfg.showPlatformBadges live!)
            const float by = stage.y + 92.f;
            if (m_cfg.showPlatformBadges) {
                draw::drawPlatformMicroBadge(ren, m_fonts.micro, c1x,         by, "NS",  false, false);
                draw::drawPlatformMicroBadge(ren, m_fonts.micro, c1x + 70.f,  by, "3DS", false, true);
                draw::drawPlatformMicroBadge(ren, m_fonts.micro, c1x + 148.f, by, "WII", false, true);
                draw::drawPlatformMicroBadge(ren, m_fonts.micro, c1x + 216.f, by, "PSP", false, true);
            } else {
                const nxui::Rect offR{c1x, by - 3.f, 290.f, 26.f};
                ren.drawRoundedRect(offR, pal.surfacePill, 13.f);
                ren.drawRoundedRectOutline(offR, pal.cardDivider, 13.f, 1.f);
                const std::string offTxt = draw::ellipsize("Hidden on game icons (clean icons only)",
                                                           m_fonts.micro, offR.width - 16.f);
                const nxui::Vec2 osz = m_fonts.micro.measure(offTxt);
                ren.drawText(offTxt, {offR.center().x - osz.x * 0.5f, offR.center().y - osz.y * 0.5f - 0.5f},
                             &m_fonts.micro, pal.textMuted);
            }
            const char* modeHint = !m_cfg.showPlatformBadges
                                 ? "Clean game icons  •  HD headers kept"
                                 : (m_cfg.platformBadgeStyle == 0) ? "Compact tile badges  •  HD logo headers"
                                 : (m_cfg.platformBadgeStyle == 1) ? "HD Color Logo only (no text)"
                                 : (m_cfg.platformBadgeStyle == 2) ? "Minimal White Logo only (no text)"
                                                                   : "Clean Text badges only";
            ren.drawText(modeHint, {c1x, stage.bottom() - 24.f}, &m_fonts.micro, pal.accentMint);
        }

        // Divider 1
        ren.drawRect({stage.x + 332.f, stage.y + 16.f, 1.f, stage.height - 32.f}, pal.cardDivider);

        // Column 2: Live Inside-Folder Branded Header Pill (exact PSP preview!)
        {
            const float c2Mid = stage.x + 548.f;
            const nxui::Vec2 hsz = m_fonts.micro.measure("Inside Folder Header (e.g. PSP)");
            ren.drawText("Inside Folder Header (e.g. PSP)", {c2Mid - hsz.x * 0.5f, stage.y + 12.f},
                         &m_fonts.micro, pal.textMuted);
            draw::drawBrandedFolderPill(ren, "tico:psp", "PlayStation Portable", 8,
                                        pal, m_fonts, -1, c2Mid, stage.y + 52.f);
            const char* hdrNote = (m_cfg.platformBadgeStyle == 3)
                ? "Clean text folder header"
                : "Crisp HD logo only — zero duplicate title text!";
            const nxui::Vec2 nsz = m_fonts.micro.measure(hdrNote);
            ren.drawText(hdrNote, {c2Mid - nsz.x * 0.5f, stage.bottom() - 24.f}, &m_fonts.micro, pal.textSecondary);
        }

        // Divider 2
        ren.drawRect({stage.x + 768.f, stage.y + 16.f, 1.f, stage.height - 32.f}, pal.cardDivider);

        // Column 3: Live Folder Cover Preview (2x2 Games | Compact Icon | Full-Color Logo | Minimal White!)
        {
            const float c3Mid = stage.x + 882.f;
            const nxui::Vec2 flsz = m_fonts.micro.measure("Folder Cover Icon");
            ren.drawText("Folder Cover Icon", {c3Mid - flsz.x * 0.5f, stage.y + 12.f},
                         &m_fonts.micro, pal.textMuted);

            LibraryEntry mockFld{};
            mockFld.kind            = EntryKind::Folder;
            mockFld.folderId        = "switch";
            mockFld.title           = "Switch";
            mockFld.folderItemCount = 12;
            mockFld.folderColorTop  = nxui::Color(0xE6303EFFu);
            mockFld.folderColorBot  = nxui::Color(0xB41E2AFFu);
            mockFld.folderGlyphCp   = draw::icon::kGamepad;

            std::vector<const nxui::Texture*> previewIcons;
            if (m_cfg.folderCoverStyle == 0) {
                for (const auto& up : m_lib.allItems()) {
                    if (up && up->iconTex && up->iconTex->valid()) {
                        previewIcons.push_back(up->iconTex.get());
                        if (previewIcons.size() >= 4) break;
                    }
                }
            }
            const nxui::Rect fldR{c3Mid - 44.f, stage.y + 34.f, 88.f, 88.f};
            draw::drawChrysalisFolder(ren, fldR, mockFld, false, m_time, pal, m_fonts, -1, previewIcons);
            if (m_cfg.folderCoverStyle == 0 && previewIcons.empty()) {
                // Fresh boot before library scan finishes: draw tiny 2x2 mock game squares so toggle is visually clear!
                const float g = 4.f, s = 24.f;
                const float gx = fldR.center().x - s - g * 0.5f;
                const float gy = fldR.center().y - s - g * 0.5f + 4.f;
                const nxui::Color cols[4] = {
                    nxui::Color(0xFF6B7AFFu), nxui::Color(0x49B6F7FFu),
                    nxui::Color(0x36D99AFFu), nxui::Color(0xF6B338FFu)
                };
                for (int k = 0; k < 4; ++k) {
                    ren.drawRoundedRect({gx + (k % 2) * (s + g), gy + (k / 2) * (s + g), s, s}, cols[k], 5.f);
                }
            }
            const char* fLbl = Config::folderCoverStyleName(m_cfg.folderCoverStyle);
            const nxui::Vec2 flv = m_fonts.micro.measure(fLbl);
            ren.drawText(fLbl, {c3Mid - flv.x * 0.5f, stage.bottom() - 20.f}, &m_fonts.micro, pal.accentMint);
        }

        // 4 Selectable Logo Style Cards
        struct LogoCardSpec { const char* title; const char* sub1; const char* sub2; uint32_t glyph; };
        constexpr LogoCardSpec kLogoSpecs[4] = {
            {"Compact Emblems",  "Compact tile icons + HD pills", "White Switch, color retro", draw::icon::kGamepad},
            {"Full-Color Logos", "HD color logo everywhere",      "No duplicate text",         draw::icon::kPalette},
            {"Minimal White",    "HD clean white logo only",      "Sleek minimal style",       draw::icon::kSparkle},
            {"Classic Text",     "Simple text badges only",       "No platform graphics",      draw::icon::kApps},
        };
        const float cw = 234.f, ch = 134.f, cgap = 20.f;
        const float csx = card.center().x - (4.f * cw + 3.f * cgap) * 0.5f;
        const float csy = stage.bottom() + 18.f;

        for (int i = 0; i < 4; ++i) {
            const nxui::Rect r{csx + static_cast<float>(i) * (cw + cgap), csy, cw, ch};
            m_setupCardRects[i] = r;
            const bool sel = (m_cfg.platformBadgeStyle == i);
            const bool foc = (m_setupCursor == i);
            nxui::Rect dr = foc ? r.expanded(3.5f) : r;
            if (foc) dr.y -= 3.f;

            draw::drawShadow(ren, dr, 18.f, foc ? 0.28f : 0.12f);
            ren.drawRoundedRect(dr, sel ? pal.accentMint.withAlpha(pal.isDark ? 0.22f : 0.14f) : pal.surfacePill, 18.f);
            ren.drawRoundedRectOutline(dr, foc ? pal.accentMint : (sel ? pal.accentMint.withAlpha(0.65f) : pal.cardDivider),
                                       18.f, foc ? 2.4f : 1.1f);

            const nxui::Vec2 ic{dr.center().x, dr.y + 28.f};
            ren.drawCircle(ic, 16.f, pal.accentMint.withAlpha(sel ? 0.26f : 0.14f));
            draw::drawGlyphCentered(ren, m_fonts.icons, kLogoSpecs[i].glyph, ic, pal.accentMint, 18.f);

            const nxui::Vec2 tsz = m_fonts.body.measure(kLogoSpecs[i].title);
            ren.drawText(kLogoSpecs[i].title, {dr.center().x - tsz.x * 0.5f, dr.y + 52.f},
                         &m_fonts.body, sel ? pal.accentMint : pal.textPrimary);
            const nxui::Vec2 s1 = m_fonts.micro.measure(kLogoSpecs[i].sub1);
            ren.drawText(kLogoSpecs[i].sub1, {dr.center().x - s1.x * 0.5f, dr.y + 78.f},
                         &m_fonts.micro, pal.textSecondary);
            if (sel) {
                const nxui::Rect b{dr.center().x - 38.f, dr.bottom() - 26.f, 76.f, 20.f};
                ren.drawRoundedRect(b, pal.accentMint, 10.f);
                const nxui::Vec2 bsz = m_fonts.micro.measure("SELECTED");
                ren.drawText("SELECTED", {b.center().x - bsz.x * 0.5f, b.center().y - bsz.y * 0.5f - 0.5f},
                             &m_fonts.micro, nxui::Color::white());
            } else {
                const nxui::Vec2 s2 = m_fonts.micro.measure(kLogoSpecs[i].sub2);
                ren.drawText(kLogoSpecs[i].sub2, {dr.center().x - s2.x * 0.5f, dr.bottom() - 22.f},
                             &m_fonts.micro, pal.textMuted);
            }
        }

        // Standalone Folder Cover Icon 4-Pill Row right beneath the 4 logo cards (completely independent!)
        const float fLblY = csy + ch + 18.f;
        const char* fPrompt = "Folder Cover Icon  (Up / Down or ZL / ZR — independent of tile logos):";
        const nxui::Vec2 fpsz = m_fonts.small.measure(fPrompt);
        ren.drawText(fPrompt, {card.center().x - fpsz.x * 0.5f, fLblY}, &m_fonts.small, pal.textSecondary);

        const float fpw = 228.f, fph = 40.f, fpgap = 16.f;
        const float fpsx = card.center().x - (fpw * 4.f + fpgap * 3.f) * 0.5f;
        const float fpy = fLblY + 28.f;
        const uint32_t fGlyphs[4] = {
            draw::icon::kGridView, draw::icon::kGamepad, draw::icon::kPalette, draw::icon::kSparkle
        };
        for (int k = 0; k < 4; ++k) {
            const nxui::Rect pr{fpsx + static_cast<float>(k) * (fpw + fpgap), fpy, fpw, fph};
            m_setupSubRects[k] = pr;
            const bool active = (m_cfg.folderCoverStyle == k);
            ren.drawRoundedRect(pr, active ? pal.accentMint : pal.surfacePill, 20.f);
            ren.drawRoundedRectOutline(pr, active ? pal.accentMint : pal.surfacePillBorder, 20.f, active ? 1.8f : 1.f);
            draw::drawGlyphCentered(ren, m_fonts.icons, fGlyphs[k], {pr.x + 22.f, pr.center().y},
                                    active ? nxui::Color::white() : pal.textSecondary, 17.f);
            const char* fn = Config::folderCoverStyleName(k);
            const nxui::Vec2 lsz = m_fonts.small.measure(fn);
            ren.drawText(fn, {pr.x + 38.f, pr.center().y - lsz.y * 0.5f - 0.5f},
                         &m_fonts.small, active ? nxui::Color::white() : pal.textPrimary);
        }

    } else if (m_setupStep == 4) {
        // ── STEP 4: LIBRARY & QUICK EXTRAS (ALL ON ONE CLEAN 2x4 PAGE!) ──────
        drawStepHeading("Library & Quick Extras",
                        "All the remaining preferences in one place — toggle with A, everything stays editable in Settings.");

        struct ExtraItem {
            const char* title;
            const char* subtitle;
            std::string value;
            bool isToggle;
            bool toggleOn;
            uint32_t glyph;
        };
        const char* folderPosLbl = (m_cfg.folderPlacement == 0) ? "Folders First"
                                 : (m_cfg.folderPlacement == 1) ? "Folders Last" : "Hidden";
        const ExtraItem items[8] = {
            {"Include Retro ROMs on HOME", "Show Tico ROMs on the main shelf (not just Folders)",
             m_cfg.showPortsRetroOnHome ? "On" : "Folders Only", true, m_cfg.showPortsRetroOnHome, draw::icon::kRetro},
            {"Folders Position on HOME", "Place console & custom folders first, last, or hidden",
             folderPosLbl, false, false, draw::icon::kFolder},
            {"Folder Cover Icon", "2x2 games, Compact Icon, Full-Color, or Minimal White",
             Config::folderCoverStyleName(m_cfg.folderCoverStyle), false, false, draw::icon::kGridView},
            {"Show Homebrew Folder", "Keep your Homebrew .nro folder on HOME",
             m_cfg.showHomebrewFolder ? "On" : "Off", true, m_cfg.showHomebrewFolder, draw::icon::kCode},
            {"UI Sound Pack (Audition)", "Retro Nintendo sound-pack style for menu clicks",
             Config::sfxPackName(m_cfg.sfxPack), false, false, draw::icon::kSparkle},
            {"Console Folder Sounds", "Hover/enter chimes & SD drop-in console audio",
             m_cfg.consoleFolderSounds ? "On" : "Off", true, m_cfg.consoleFolderSounds, draw::icon::kMusic},
            {"24-Hour Clock", "Switch between 24:00 and 12:00 AM/PM",
             m_cfg.use24HourClock ? "24-Hour" : "12-Hour", true, m_cfg.use24HourClock, draw::icon::kClock},
            {"3DS Gift Wrap New Games", "Wrap newly installed titles with a satin ribbon bow",
             m_cfg.giftWrapNewInstalls ? "On" : "Off", true, m_cfg.giftWrapNewInstalls, draw::icon::kGift},
        };

        const float colW = 486.f;
        const float colGap = 24.f;
        const float rowH = 82.f;
        const float rowGap = 12.f;
        const float startX = card.center().x - (colW * 2.f + colGap) * 0.5f;
        const float startY = card.y + 114.f;

        for (int i = 0; i < 8; ++i) {
            const int col = i / 4;
            const int row = i % 4;
            const nxui::Rect r{startX + static_cast<float>(col) * (colW + colGap),
                               startY + static_cast<float>(row) * (rowH + rowGap),
                               colW, rowH};
            m_setupCardRects[i] = r;
            const bool foc = (m_setupCursor == i);

            ren.drawRoundedRect(r, foc ? pal.accentMint.withAlpha(pal.isDark ? 0.22f : 0.14f) : pal.surfacePill, 16.f);
            ren.drawRoundedRectOutline(r, foc ? pal.accentMint : pal.cardDivider, 16.f, foc ? 2.0f : 1.f);

            const nxui::Vec2 ic{r.x + 30.f, r.center().y};
            ren.drawCircle(ic, 18.f, pal.accentMint.withAlpha(foc ? 0.28f : 0.14f));
            draw::drawGlyphCentered(ren, m_fonts.icons, items[i].glyph, ic, pal.accentMint, 19.f);

            const float tx = r.x + 58.f;
            const float maxTW = items[i].isToggle ? (colW - 134.f) : (colW - 216.f);
            ren.drawText(draw::ellipsize(items[i].title, m_fonts.body, maxTW),
                         {tx, r.y + 15.f}, &m_fonts.body, pal.textPrimary);
            ren.drawText(draw::ellipsize(items[i].subtitle, m_fonts.micro, maxTW),
                         {tx, r.y + 44.f}, &m_fonts.micro, pal.textMuted);

            if (items[i].isToggle) {
                draw::drawPillToggle(ren, pal, r.right() - 62.f, r.center().y - 12.f,
                                     items[i].toggleOn, -1.f, foc);
            } else {
                const std::string fitVal = draw::ellipsize(items[i].value, m_fonts.micro, 134.f);
                const nxui::Vec2 vsz = m_fonts.micro.measure(fitVal);
                const float vw = std::max(84.f, vsz.x + 22.f);
                const nxui::Rect vp{r.right() - vw - 14.f, r.center().y - 15.f, vw, 30.f};
                ren.drawRoundedRect(vp, pal.accentMint.withAlpha(pal.isDark ? 0.26f : 0.18f), 15.f);
                ren.drawRoundedRectOutline(vp, pal.accentMint.withAlpha(0.75f), 15.f, 1.1f);
                ren.drawText(fitVal, {vp.center().x - vsz.x * 0.5f, vp.center().y - vsz.y * 0.5f - 0.5f},
                             &m_fonts.micro, pal.isDark ? nxui::Color::white() : pal.accentMint.darker(0.65f));
            }
        }

    } else {
        // ── STEP 5: ALL SET! SUMMARY & QUICK CONTROLS ────────────────────────
        drawStepHeading("You're All Set!",
                        "Your Switch HOME menu is tuned and ready to go.");

        std::string userLbl = "Ask Every Time";
        if (!m_cfg.defaultUserUidHex.empty()) {
            for (const auto& u : m_sys.accounts()) {
                if (u.uidHex == m_cfg.defaultUserUidHex) { userLbl = u.nickname; break; }
            }
        }
        const std::string discLbl = (m_discord.state() == DiscordService::State::Ready)
            ? ("Connected (" + m_discord.myName() + ")")
            : "Skipped (Press L anytime)";

        struct SummaryRow { const char* k; std::string v; uint32_t g; };
        const SummaryRow rows[6] = {
            {"Default Profile",  userLbl,                                         draw::icon::kPerson},
            {"Discord Social",   discLbl,                                         draw::icon::kGroup},
            {"HOME Layout",      layoutTitle(m_cfg.layoutMode),                   draw::icon::kGridView},
            {"Visual & Dock",    std::string(visualModeName(m_cfg.visualMode))
                                 + "  •  " + Config::dockIconStyleName(m_cfg.dockIconStyle), draw::icon::kPalette},
            {"Logos & Folders",  std::string(m_cfg.showPlatformBadges
                                     ? Config::platformBadgeStyleName(m_cfg.platformBadgeStyle)
                                     : "Hidden on Icons")
                                 + "  •  " + Config::folderCoverStyleName(m_cfg.folderCoverStyle),
                                                                                  draw::icon::kGamepad},
            {"ROMs & Audio",     std::string(m_cfg.showPortsRetroOnHome ? "ROMs on HOME" : "Folders Only")
                                 + "  •  " + Config::sfxPackName(m_cfg.sfxPack),  draw::icon::kMusic},
        };

        const float cw = 468.f, ch = 52.f, cgap = 20.f, rgap = 9.f;
        const float sx = card.center().x - (cw * 2.f + cgap) * 0.5f;
        const float sy = card.y + 108.f;
        for (int i = 0; i < 6; ++i) {
            const int col = i / 3;
            const int row = i % 3;
            const nxui::Rect r{sx + static_cast<float>(col) * (cw + cgap),
                               sy + static_cast<float>(row) * (ch + rgap),
                               cw, ch};
            ren.drawRoundedRect(r, pal.surfacePill, 14.f);
            ren.drawRoundedRectOutline(r, pal.cardDivider, 14.f, 1.f);
            draw::drawGlyphCentered(ren, m_fonts.icons, rows[i].g, {r.x + 26.f, r.center().y}, pal.accentMint, 19.f);
            ren.drawText(rows[i].k, {r.x + 50.f, r.y + 7.f}, &m_fonts.micro, pal.textMuted);
            ren.drawText(draw::ellipsize(rows[i].v, m_fonts.body, cw - 66.f),
                         {r.x + 50.f, r.y + 23.f}, &m_fonts.body, pal.textPrimary);
        }

        // Handy quick controls strip (collision-guarded right-side tip)
        const nxui::Rect tipCard{sx, sy + 3.f * (ch + rgap) + 4.f, cw * 2.f + cgap, 48.f};
        ren.drawRoundedRect(tipCard, pal.accentMint.withAlpha(pal.isDark ? 0.16f : 0.10f), 15.f);
        ren.drawRoundedRectOutline(tipCard, pal.accentMint.withAlpha(0.55f), 15.f, 1.2f);
        float tx = tipCard.x + 16.f;
        const float ty = tipCard.center().y - 14.f;
        float tw = 0.f;
        draw::drawButtonHintPill(ren, m_fonts.small, pal, tx, ty, "X", "Switch Layout", &tw);  tx += tw + 10.f;
        draw::drawButtonHintPill(ren, m_fonts.small, pal, tx, ty, "L", "Discord", &tw);        tx += tw + 10.f;
        draw::drawButtonHintPill(ren, m_fonts.small, pal, tx, ty, "R", "Quick Controls", &tw); tx += tw + 10.f;
        draw::drawButtonHintPill(ren, m_fonts.small, pal, tx, ty, "-", "Game Actions", &tw);   tx += tw + 14.f;
        const float remW = tipCard.right() - 16.f - tx;
        if (remW > 60.f) {
            const std::string dockHint = draw::ellipsize("Customize Dock in Settings", m_fonts.micro, remW);
            const nxui::Vec2 dhsz = m_fonts.micro.measure(dockHint);
            ren.drawText(dockHint, {tipCard.right() - dhsz.x - 16.f, tipCard.center().y - dhsz.y * 0.5f},
                         &m_fonts.micro, pal.accentMint);
        }

        // Side-by-side pro-tip cards: Custom Background Music + Integrated TrophyNX & RetroAchievements!
        const float tipRowY = tipCard.bottom() + 10.f;
        const nxui::Rect musicCard{sx, tipRowY, cw, 58.f};
        ren.drawRoundedRect(musicCard, pal.surfacePill, 15.f);
        ren.drawRoundedRectOutline(musicCard, pal.cardDivider, 15.f, 1.1f);
        const nxui::Vec2 mc{musicCard.x + 28.f, musicCard.center().y};
        ren.drawCircle(mc, 17.f, pal.accentMint.withAlpha(pal.isDark ? 0.24f : 0.16f));
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kMusic, mc, pal.accentMint, 19.f);
        ren.drawText("Add Your Own Background Music",
                     {musicCard.x + 54.f, musicCard.y + 9.f}, &m_fonts.small, pal.textPrimary);
        const std::string musicTip = draw::ellipsize(
            "Drop .mp3/.ogg/.flac/.wav in sdmc:/switch/ChrysalisNX/music/",
            m_fonts.micro, musicCard.width - 68.f);
        ren.drawText(musicTip, {musicCard.x + 54.f, musicCard.y + 32.f}, &m_fonts.micro, pal.textSecondary);

        const nxui::Rect trophyCard{sx + cw + cgap, tipRowY, cw, 58.f};
        ren.drawRoundedRect(trophyCard, pal.surfacePill, 15.f);
        ren.drawRoundedRectOutline(trophyCard, pal.cardDivider, 15.f, 1.1f);
        const nxui::Vec2 tc{trophyCard.x + 28.f, trophyCard.center().y};
        ren.drawCircle(tc, 17.f, pal.badgeTrophy.withAlpha(pal.isDark ? 0.24f : 0.16f));
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kTrophy, tc, pal.badgeTrophy, 19.f);
        ren.drawText("TrophyNX & RetroAchievements",
                     {trophyCard.x + 54.f, trophyCard.y + 9.f}, &m_fonts.small, pal.textPrimary);
        const std::string trophyTip = draw::ellipsize(
            "Switch trophies sync from TrophyNX; retro ROMs use RetroAchievements.",
            m_fonts.micro, trophyCard.width - 68.f);
        ren.drawText(trophyTip, {trophyCard.x + 54.f, trophyCard.y + 32.f}, &m_fonts.micro, pal.textSecondary);

        // Big glowing Start Chrysalis CTA
        const nxui::Rect cta{card.center().x - 160.f, card.bottom() - 74.f, 320.f, 52.f};
        m_setupNextBtnRect = cta;
        draw::drawShadow(ren, cta, 26.f, 0.30f);
        ren.drawRoundedRect(cta, pal.accentMint, 26.f);
        ren.drawRoundedRectOutline(cta, nxui::Color(1.f, 1.f, 1.f, 0.50f), 26.f, 1.5f);
        const nxui::Vec2 csz = m_fonts.heading.measure("Start Chrysalis");
        ren.drawText("Start Chrysalis", {cta.center().x - csz.x * 0.5f, cta.center().y - csz.y * 0.5f - 1.f},
                     &m_fonts.heading, nxui::Color::white());
    }

    // ── Bottom Navigation Bar ────────────────────────────────────────────────
    const float navY = 648.f;
    if (m_setupStep > 0 || m_setupFromSettings) {
        const char* backLbl = (m_setupStep > 0) ? "Back" : "Cancel";
        m_setupBackBtnRect = {100.f, navY, 144.f, 42.f};
        ren.drawRoundedRect(m_setupBackBtnRect, pal.surfacePill, 21.f);
        ren.drawRoundedRectOutline(m_setupBackBtnRect, pal.surfacePillBorder, 21.f, 1.1f);
        const float cw = draw::drawButtonChip(ren, m_setupBackBtnRect.x + 14.f,
                                              m_setupBackBtnRect.center().y, "B", pal, m_fonts);
        const nxui::Vec2 bsz = m_fonts.small.measure(backLbl);
        ren.drawText(backLbl, {m_setupBackBtnRect.x + 22.f + cw, m_setupBackBtnRect.center().y - bsz.y * 0.5f - 0.5f},
                     &m_fonts.small, pal.textPrimary);
    }

    // Center native Switch button hints (balanced cleanly per step)
    {
        const float hy = navY + 7.f;
        float hw = 0.f;
        if (m_setupStep == 1 && m_setupQrStarted && m_discord.state() != DiscordService::State::Ready) {
            const bool canRetry = (m_discord.state() == DiscordService::State::Failed ||
                                   m_discord.state() == DiscordService::State::SignedOut);
            float hx = canRetry ? 420.f : 470.f;
            if (canRetry) {
                draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hy, "A", "Retry QR", &hw); hx += hw + 12.f;
            }
            draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hy, "X", "Skip Discord", &hw); hx += hw + 12.f;
            draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hy, "R", "Next Step");
        } else {
            float hx = (m_setupStep == 3) ? 340.f
                     : (m_setupStep == 2) ? 380.f
                     : ((m_setupStep == 5) ? 556.f : 458.f);
            const char* aLbl = (m_setupStep == 4) ? "Toggle / Cycle"
                             : (m_setupStep == 5) ? "Start Chrysalis"
                                                  : "Select";
            draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hy, "A", aLbl, &hw); hx += hw + 12.f;
            if (m_setupStep == 2) {
                draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hy, "ZL", "Dock Icons", &hw); hx += hw + 12.f;
            } else if (m_setupStep == 3) {
                draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hy, "Y",  "Icon Logos",   &hw); hx += hw + 12.f;
                draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hy, "ZL", "Folder Cover", &hw); hx += hw + 12.f;
            }
            if (m_setupStep + 1 < kStepCount) {
                draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hy, "R", "Next Step");
            }
        }
    }

    if (m_setupStep + 1 < kStepCount) {
        m_setupNextBtnRect = {kScreenW - 100.f - 168.f, navY, 168.f, 42.f};
        draw::drawShadow(ren, m_setupNextBtnRect, 21.f, 0.22f);
        ren.drawRoundedRect(m_setupNextBtnRect, pal.accentMint, 21.f);
        ren.drawRoundedRectOutline(m_setupNextBtnRect, nxui::Color(1.f, 1.f, 1.f, 0.45f), 21.f, 1.2f);
        const char* nextLbl = (m_setupStep == 1 && m_discord.state() != DiscordService::State::Ready)
            ? "Skip / Next" : "Next Step";
        const nxui::Vec2 nsz = m_fonts.small.measure(nextLbl);
        ren.drawText(nextLbl, {m_setupNextBtnRect.center().x - nsz.x * 0.5f,
                               m_setupNextBtnRect.center().y - nsz.y * 0.5f - 0.5f},
                     &m_fonts.small, nxui::Color::white());
    }
}

} // namespace chrysalis

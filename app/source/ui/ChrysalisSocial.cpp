#include "ui/ChrysalisApp.hpp"
#include "third_party/qrcodegen.hpp"
#include <nxui/Application.hpp>
#include <nxui/core/Input.hpp>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <vector>

namespace chrysalis {

namespace {
constexpr float kScreenW = 1280.f;
constexpr float kScreenH = 720.f;

constexpr const char* kQuickReplies[5] = {
    "On Switch rn!",
    "Hop on!",
    "Be right there!",
    "GG!",
    "One sec!"
};

std::string normSearch(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (std::isalnum(c)) out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

nxui::Color statusColor(const std::string& st, const ChrysalisPalette& pal) {
    if (st == "online") return pal.accentMint;
    if (st == "dnd")    return nxui::Color(0xF25C68FFu);
    if (st == "idle")   return nxui::Color(0xF6B338FFu);
    return pal.textMuted;
}

// UTF-8 safe helpers (never slice multi-byte CJK/emoji/accented characters mid-codepoint!)
bool isUtf8Continuation(unsigned char b) {
    return (b & 0xC0u) == 0x80u;
}

size_t utf8SeqLen(unsigned char lead) {
    if ((lead & 0x80u) == 0x00u) return 1;
    if ((lead & 0xE0u) == 0xC0u) return 2;
    if ((lead & 0xF0u) == 0xE0u) return 3;
    if ((lead & 0xF8u) == 0xF0u) return 4;
    return 1;
}

void utf8PopLastCodepoint(std::string& s) {
    while (!s.empty() && isUtf8Continuation(static_cast<unsigned char>(s.back()))) {
        s.pop_back();
    }
    if (!s.empty()) s.pop_back();
}

size_t utf8AlignForward(const std::string& s, size_t idx) {
    if (idx > s.size()) return s.size();
    while (idx < s.size() && isUtf8Continuation(static_cast<unsigned char>(s[idx]))) {
        ++idx;
    }
    return idx;
}

size_t utf8NextBoundary(const std::string& s, size_t idx) {
    if (idx >= s.size()) return s.size();
    size_t step = utf8SeqLen(static_cast<unsigned char>(s[idx]));
    size_t next = std::min(s.size(), idx + step);
    while (next < s.size() && isUtf8Continuation(static_cast<unsigned char>(s[next]))) {
        ++next;
    }
    return next;
}

std::string utf8Initial(const std::string& s) {
    size_t start = utf8AlignForward(s, 0);
    if (start >= s.size()) return "?";
    size_t len = utf8SeqLen(static_cast<unsigned char>(s[start]));
    if (start + len > s.size()) return "?";
    for (size_t i = 1; i < len; ++i) {
        if (!isUtf8Continuation(static_cast<unsigned char>(s[start + i]))) {
            len = 1;
            break;
        }
    }
    return s.substr(start, len);
}

// Native Chrysalis On-Screen Keyboard layout (zero Horizon swkbdShow!)
struct KbdRowSpec {
    const char* keys[10];
    int count;
};

const KbdRowSpec* kbdRowsFor(bool shift, bool symbols) {
    static constexpr KbdRowSpec kLower[4] = {
        {{"q","w","e","r","t","y","u","i","o","p"}, 10},
        {{"a","s","d","f","g","h","j","k","l","'"}, 10},
        {{"SHF","z","x","c","v","b","n","m",",","."}, 10},
        {{"123","SPACE","BACK","SEND","","","","","",""}, 4}
    };
    static constexpr KbdRowSpec kUpper[4] = {
        {{"Q","W","E","R","T","Y","U","I","O","P"}, 10},
        {{"A","S","D","F","G","H","J","K","L","\""}, 10},
        {{"SHF","Z","X","C","V","B","N","M","!","?"}, 10},
        {{"123","SPACE","BACK","SEND","","","","","",""}, 4}
    };
    static constexpr KbdRowSpec kSym[4] = {
        {{"1","2","3","4","5","6","7","8","9","0"}, 10},
        {{"@","#","$","%","&","-","+","(",")","/"}, 10},
        {{"ABC","*","\"",":",";","!","?","_","=","~"}, 10},
        {{"ABC","SPACE","BACK","SEND","","","","","",""}, 4}
    };
    if (symbols) return kSym;
    return shift ? kUpper : kLower;
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// Helpers
// ─────────────────────────────────────────────────────────────────────────────

void ChrysalisApp::rebuildNormLibTitles() {
    m_normLibTitles.clear();
    const auto& items = m_lib.allItems();
    m_normLibTitles.reserve(items.size());
    for (const auto& up : items) {
        if (!up || up->kind == EntryKind::Folder) continue;
        std::string nt = normSearch(up->title);
        if (nt.size() >= 3) {
            m_normLibTitles.push_back({std::move(nt), up.get()});
        }
    }
}

const LibraryEntry* ChrysalisApp::findLibraryEntryMatchingActivity(const std::string& activity) const {
    if (activity.size() < 3) return nullptr;
    const std::string na = normSearch(activity);
    if (na.size() < 3) return nullptr;
    for (const auto& item : m_normLibTitles) {
        const std::string& nt = item.norm;
        if (nt == na || (na.size() >= 5 && nt.find(na) != std::string::npos) ||
            (nt.size() >= 5 && na.find(nt) != std::string::npos)) {
            return item.entry;
        }
    }
    return nullptr;
}

void ChrysalisApp::rebuildChatBubbleLayout(float maxBubbleW) {
    m_cachedChatBubbles.clear();
    m_cachedChatTotalH = 0.f;
    m_cachedChatMaxBubbleW = maxBubbleW;
    m_cachedChatFontRev = m_fonts.small.revision() ^ (m_fonts.micro.revision() << 1);
    if (m_cachedChatLines.empty()) return;

    m_cachedChatBubbles.reserve(m_cachedChatLines.size());
    for (const auto& ln : m_cachedChatLines) {
        CachedChatBubble b{};
        b.hasMedia = !ln.media.empty();
        std::string body = ln.text;
        if (body.empty() && !b.hasMedia) body = ln.emojis.empty() ? "[attachment]" : "[emoji]";
        if (!body.empty()) {
            b.wrapped = draw::wrapLines(body, m_fonts.small, maxBubbleW - 28.f, 5);
        }

        float textW = 0.f;
        for (const auto& wline : b.wrapped) {
            textW = std::max(textW, m_fonts.small.measure(wline).x);
        }
        b.hdrLine = ln.mine ? (ln.pending ? "Sending..." : (ln.failed ? "Failed" : ln.time))
                            : (ln.author + (ln.time.empty() ? "" : ("  •  " + ln.time)));
        textW = std::max(textW, m_fonts.micro.measure(b.hdrLine).x);

        if (b.hasMedia) {
            const auto& md = ln.media[0];
            float mw = (md.w > 0) ? static_cast<float>(md.w) : 220.f;
            float mh = (md.h > 0) ? static_cast<float>(md.h) : 140.f;
            const float sc = std::min(std::min(260.f / mw, 168.f / mh), 1.0f);
            b.mediaW = std::max(84.f, mw * sc);
            b.mediaH = std::max(64.f, mh * sc);
            textW = std::max(textW, b.mediaW);
        }

        b.bw = std::clamp(textW + 30.f, 118.f, maxBubbleW);
        b.bh = 28.f + static_cast<float>(b.wrapped.size()) * 20.f
             + (b.hasMedia ? (b.mediaH + 10.f) : 0.f) + 10.f;
        m_cachedChatTotalH += b.bh + 10.f;
        m_cachedChatBubbles.push_back(std::move(b));
    }
}

void ChrysalisApp::resetDiscordSessionUiState() {
    m_chatOpen = false;
    m_chatSlide = 0.f;
    m_socialFocus = 0;
    m_activeChannelId = 0;
    m_activeChatTitle.clear();
    m_activeChatAvatar.clear();
    m_activeChatSubtitle.clear();
    m_selectedGuildId = 0;
    m_selectedGuildName.clear();
    m_quickReplyOpen = false;
    m_chatScrollLines = 0;
    m_chatMaxScrollLines = 0;
    m_cachedSocialFriends.clear();
    m_cachedFriendPlayingEnt.clear();
    m_cachedSocialServers.clear();
    m_cachedSocialChannels.clear();
    m_cachedChatLines.clear();
    m_cachedChatBubbles.clear();
    m_cachedChatTotalH = 0.f;
    m_cachedSocialGuildId = 0;
    m_cachedChatLinesChan = 0;
    m_cachedSocialUiVer = ~0ULL;
}

void ChrysalisApp::refreshSocialCaches() {
    constexpr float kDefaultChatMaxBubbleW = (768.f - 36.f) * 0.72f;
    const bool dcReady = (m_discord.state() == DiscordService::State::Ready);
    const uint64_t ver = m_discord.version();
    if (!dcReady) {
        if (m_chatOpen || m_activeChannelId != 0 || m_selectedGuildId != 0 ||
            !m_cachedSocialFriends.empty() || !m_cachedSocialServers.empty() || !m_cachedChatLines.empty()) {
            resetDiscordSessionUiState();
        }
        return;
    }

    if (ver != m_cachedSocialUiVer) {
        m_cachedSocialUiVer = ver;
        m_cachedSocialFriends = m_discord.socialList(50);
        m_cachedFriendPlayingEnt.assign(m_cachedSocialFriends.size(), nullptr);
        std::unordered_map<std::string, const LibraryEntry*> actMemo;
        for (size_t i = 0; i < m_cachedSocialFriends.size(); ++i) {
            const auto& f = m_cachedSocialFriends[i];
            if (!f.activityIsGame || f.activity.empty()) continue;
            auto it = actMemo.find(f.activity);
            if (it != actMemo.end()) {
                m_cachedFriendPlayingEnt[i] = it->second;
            } else {
                const LibraryEntry* matched = findLibraryEntryMatchingActivity(f.activity);
                actMemo.emplace(f.activity, matched);
                m_cachedFriendPlayingEnt[i] = matched;
            }
        }
        m_cachedSocialServers = m_discord.servers();
        if (m_selectedGuildId != 0) {
            m_cachedSocialGuildId = m_selectedGuildId;
            m_cachedSocialChannels = m_discord.channels(m_selectedGuildId);
        } else {
            m_cachedSocialGuildId = 0;
            m_cachedSocialChannels.clear();
        }
        if (m_activeChannelId != 0) {
            m_cachedChatLinesChan = m_activeChannelId;
            m_cachedChatLines = m_discord.lines(m_activeChannelId, 40);
            rebuildChatBubbleLayout(m_cachedChatMaxBubbleW > 10.f ? m_cachedChatMaxBubbleW : kDefaultChatMaxBubbleW);
        } else {
            m_cachedChatLinesChan = 0;
            m_cachedChatLines.clear();
            m_cachedChatBubbles.clear();
            m_cachedChatTotalH = 0.f;
        }
        return;
    }

    if (m_selectedGuildId != m_cachedSocialGuildId) {
        m_cachedSocialGuildId = m_selectedGuildId;
        m_cachedSocialChannels = (m_selectedGuildId != 0) ? m_discord.channels(m_selectedGuildId)
                                                          : std::vector<DiscordService::ChannelRow>{};
    }
    if (m_activeChannelId != m_cachedChatLinesChan) {
        m_cachedChatLinesChan = m_activeChannelId;
        m_cachedChatLines = (m_activeChannelId != 0) ? m_discord.lines(m_activeChannelId, 40)
                                                     : std::vector<DiscordService::Line>{};
        rebuildChatBubbleLayout(m_cachedChatMaxBubbleW > 10.f ? m_cachedChatMaxBubbleW : kDefaultChatMaxBubbleW);
    }
}

void ChrysalisApp::openSocialDrawer(bool jumpToAlert) {
    if (m_cfg.hasDiscordPinLock()) {
        openDiscordPinModal(DiscordPinMode::Unlock, jumpToAlert);
        return;
    }
    openSocialDrawerUnlocked(jumpToAlert);
}

void ChrysalisApp::openSocialDrawerUnlocked(bool jumpToAlert) {
    m_socialOpen = true;
    // Nudge slide immediately above render threshold so unlocking via PIN renders on Frame 0!
    if (m_socialSlide < 0.05f) m_socialSlide = 0.05f;
    if (!m_chatOpen) m_socialFocus = 0;
    m_socialQrModal = false;
    m_quickReplyOpen = false;
    m_social.refreshNow();
    m_cachedSocialSnap = m_social.snapshot();
    m_socialSnapTimer = 0.f;
    m_cachedSocialUiVer = ~0ULL;
    if (!m_discord.started()) {
        m_discord.activate();
    } else if (m_discord.state() == DiscordService::State::Failed) {
        m_discord.retry();
    }
    refreshSocialCaches();
    app().requestRedraw();
    if (jumpToAlert && m_discordAlert.channelId != 0) {
        m_discordAlertTimer = 0.f;
        m_socialTab = (m_discordAlert.guildId != 0) ? 1 : 0;
        openDiscordChat(m_discordAlert.channelId,
                        m_discordAlert.chat.empty() ? m_discordAlert.title : m_discordAlert.chat,
                        m_discordAlert.chatAvatar.empty() ? m_discordAlert.avatarUrl : m_discordAlert.chatAvatar,
                        m_discordAlert.guildId != 0 ? "Server Channel" : "Direct Message");
        m_audio.play(SoundId::OpenModal);
        return;
    }
    m_audio.play(SoundId::OpenModal);
}

void ChrysalisApp::openDiscordPinModal(DiscordPinMode mode, bool jumpToAlert) {
    if (mode == DiscordPinMode::Unlock) {
        // Ensure a closing Discord drawer never lingers visibly behind the PIN prompt
        m_socialOpen = false;
        m_socialSlide = 0.f;
        m_chatOpen = false;
        m_chatSlide = 0.f;
        m_socialFocus = 0;
    }
    if (mode != DiscordPinMode::VaultSetNew && mode != DiscordPinMode::VaultConfirmNew) {
        m_pinPendingLockKey.clear();
        m_pinPendingLockTitle.clear();
    }
    m_discordPinOpen = true;
    m_discordPinMode = mode;
    m_discordPinJumpAlert = jumpToAlert;
    m_discordPinDigits.clear();
    m_discordPinFirstEntry.clear();
    m_discordPinError.clear();
    m_discordPinCursor = 0;
    m_discordPinShake = 0.f;
    for (auto& r : m_discordPinKeyRects) r = {};
    m_audio.play(SoundId::OpenModal);
    triggerHapticTick(0.05f, 10);
    app().requestRedraw();
}

void ChrysalisApp::handleDiscordPinInput(const NavDirs& nav, float dt) {
    (void)dt;
    auto& in = app().input();

    if (in.isDown(nxui::Button::B) ||
        (m_discordPinMode == DiscordPinMode::Unlock && in.isDown(nxui::Button::L))) {
        m_discordPinOpen = false;
        m_discordPinDigits.clear();
        m_discordPinFirstEntry.clear();
        m_discordPinError.clear();
        m_pinPendingLockKey.clear();
        m_pinPendingLockTitle.clear();
        m_audio.play(SoundId::Back);
        app().requestRedraw();
        return;
    }

    auto triggerWrongPin = [&](const char* msg) {
        m_discordPinDigits.clear();
        m_discordPinError = msg ? msg : "Incorrect PIN";
        m_discordPinShake = 0.42f;
        m_audio.play(SoundId::Back);
        triggerHapticTick(0.11f, 22);
        app().requestRedraw();
    };

    auto submitPin = [&]() {
        if (m_discordPinDigits.size() != 4u) return;
        const std::string entered = m_discordPinDigits;
        switch (m_discordPinMode) {
            case DiscordPinMode::Unlock:
                if (m_cfg.verifyDiscordPin(entered)) {
                    const bool jump = m_discordPinJumpAlert;
                    m_discordPinOpen = false;
                    m_discordPinDigits.clear();
                    m_discordPinError.clear();
                    triggerHapticTick(0.07f, 14);
                    openSocialDrawerUnlocked(jump);
                } else {
                    triggerWrongPin("Incorrect PIN — try again");
                }
                break;
            case DiscordPinMode::SetNew:
                m_discordPinFirstEntry = entered;
                m_discordPinDigits.clear();
                m_discordPinError.clear();
                m_discordPinMode = DiscordPinMode::ConfirmNew;
                m_audio.play(SoundId::Select);
                triggerHapticTick(0.05f, 10);
                break;
            case DiscordPinMode::ConfirmNew:
                if (entered == m_discordPinFirstEntry) {
                    const bool wasEnabled = m_cfg.hasDiscordPinLock();
                    m_cfg.discordPinHash = Config::hashDiscordPin(entered);
                    m_cfg.discordPinEnabled = true;
                    m_cfg.save();
                    invalidateSettingsRowsCache();
                    m_discordPinOpen = false;
                    m_discordPinDigits.clear();
                    m_discordPinFirstEntry.clear();
                    m_discordPinError.clear();
                    m_audio.play(SoundId::ToggleOn);
                    triggerHapticTick(0.08f, 16);
                    showToast(wasEnabled ? "Discord PIN updated!" : "Discord PIN Lock enabled!", 2.4f);
                } else {
                    m_discordPinFirstEntry.clear();
                    m_discordPinMode = DiscordPinMode::SetNew;
                    triggerWrongPin("PINs did not match — enter new PIN again");
                }
                break;
            case DiscordPinMode::Disable:
                if (m_cfg.verifyDiscordPin(entered)) {
                    m_cfg.discordPinEnabled = false;
                    m_cfg.discordPinHash.clear();
                    m_cfg.save();
                    invalidateSettingsRowsCache();
                    m_discordPinOpen = false;
                    m_discordPinDigits.clear();
                    m_discordPinError.clear();
                    m_audio.play(SoundId::ToggleOff);
                    triggerHapticTick(0.07f, 14);
                    showToast("Discord PIN Lock disabled", 2.2f);
                } else {
                    triggerWrongPin("Incorrect current PIN");
                }
                break;
            case DiscordPinMode::ChangeOld:
                if (m_cfg.verifyDiscordPin(entered)) {
                    m_discordPinDigits.clear();
                    m_discordPinFirstEntry.clear();
                    m_discordPinError.clear();
                    m_discordPinMode = DiscordPinMode::SetNew;
                    m_audio.play(SoundId::Select);
                    triggerHapticTick(0.06f, 12);
                } else {
                    triggerWrongPin("Incorrect current PIN");
                }
                break;
            case DiscordPinMode::VaultUnlock:
                if (m_cfg.verifyVaultPin(entered)) {
                    m_discordPinOpen = false;
                    m_discordPinDigits.clear();
                    m_discordPinError.clear();
                    triggerHapticTick(0.07f, 14);
                    openVaultFolderUnlocked();
                } else {
                    triggerWrongPin("Incorrect Vault PIN — try again");
                }
                break;
            case DiscordPinMode::VaultSetNew:
                m_discordPinFirstEntry = entered;
                m_discordPinDigits.clear();
                m_discordPinError.clear();
                m_discordPinMode = DiscordPinMode::VaultConfirmNew;
                m_audio.play(SoundId::Select);
                triggerHapticTick(0.05f, 10);
                break;
            case DiscordPinMode::VaultConfirmNew:
                if (entered == m_discordPinFirstEntry) {
                    const bool wasEnabled = m_cfg.hasVaultPin();
                    m_cfg.lockedFolderPinHash = Config::hashVaultPin(entered);
                    const std::string lockKey = m_pinPendingLockKey;
                    const std::string lockTitle = m_pinPendingLockTitle;
                    m_pinPendingLockKey.clear();
                    m_pinPendingLockTitle.clear();
                    if (!lockKey.empty()) {
                        m_cfg.setLocked(lockKey, true);
                        if (m_screen == ActiveScreen::GameDetails) {
                            m_screen = ActiveScreen::Home;
                            m_cachedSoftInfoKey.clear();
                        }
                    } else {
                        m_cfg.save();
                    }
                    invalidateSettingsRowsCache();
                    rebuildVisibleList(false);
                    m_discordPinOpen = false;
                    m_discordPinDigits.clear();
                    m_discordPinFirstEntry.clear();
                    m_discordPinError.clear();
                    m_audio.play(SoundId::ToggleOn);
                    triggerHapticTick(0.08f, 16);
                    if (!lockKey.empty()) {
                        showToast("Vault PIN set & locked " + (lockTitle.empty() ? "game" : lockTitle) + "!", 2.6f);
                    } else {
                        showToast(wasEnabled ? "Locked Games PIN updated!" : "Locked Games PIN enabled!", 2.4f);
                    }
                } else {
                    m_discordPinFirstEntry.clear();
                    m_discordPinMode = DiscordPinMode::VaultSetNew;
                    triggerWrongPin("PINs did not match — enter new PIN again");
                }
                break;
            case DiscordPinMode::VaultDisable:
                if (m_cfg.verifyVaultPin(entered)) {
                    m_cfg.lockedFolderPinHash.clear();
                    m_cfg.lockedKeys.clear();
                    m_cfg.lockedSet.clear();
                    m_cfg.save();
                    if (m_activeFolder == "locked") {
                        m_activeFolder.clear();
                        if (m_screen == ActiveScreen::GameDetails) {
                            m_screen = ActiveScreen::Home;
                            m_cachedSoftInfoKey.clear();
                        }
                    }
                    invalidateSettingsRowsCache();
                    rebuildVisibleList(false);
                    m_discordPinOpen = false;
                    m_discordPinDigits.clear();
                    m_discordPinError.clear();
                    m_audio.play(SoundId::ToggleOff);
                    triggerHapticTick(0.07f, 14);
                    showToast("Vault PIN removed & all games unlocked", 2.4f);
                } else {
                    triggerWrongPin("Incorrect current Vault PIN");
                }
                break;
            case DiscordPinMode::VaultChangeOld:
                if (m_cfg.verifyVaultPin(entered)) {
                    m_discordPinDigits.clear();
                    m_discordPinFirstEntry.clear();
                    m_discordPinError.clear();
                    m_pinPendingLockKey.clear();
                    m_pinPendingLockTitle.clear();
                    m_discordPinMode = DiscordPinMode::VaultSetNew;
                    m_audio.play(SoundId::Select);
                    triggerHapticTick(0.06f, 12);
                } else {
                    triggerWrongPin("Incorrect current Vault PIN");
                }
                break;
        }
        app().requestRedraw();
    };

    auto pressKey = [&](int keyIdx) {
        if (keyIdx < 0 || keyIdx >= 12) return;
        m_discordPinError.clear();
        if (keyIdx == 9) { // Clear
            if (!m_discordPinDigits.empty()) {
                m_discordPinDigits.clear();
                m_audio.play(SoundId::Back);
            }
            return;
        }
        if (keyIdx == 11) { // Backspace
            if (!m_discordPinDigits.empty()) {
                m_discordPinDigits.pop_back();
                m_audio.play(SoundId::Back);
            }
            return;
        }
        const char ch = (keyIdx == 10) ? '0' : static_cast<char>('1' + keyIdx);
        if (m_discordPinDigits.size() < 4u) {
            m_discordPinDigits.push_back(ch);
            m_audio.play(SoundId::Move);
            triggerHapticTick(0.04f, 8);
            if (m_discordPinDigits.size() == 4u) {
                submitPin();
            }
        }
    };

    // Touch keypad + tap-outside-to-close
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        if (m_discordPinCardRect.width > 1.f && !m_discordPinCardRect.contains(tx, ty)) {
            m_discordPinOpen = false;
            m_discordPinDigits.clear();
            m_discordPinFirstEntry.clear();
            m_discordPinError.clear();
            m_pinPendingLockKey.clear();
            m_pinPendingLockTitle.clear();
            m_audio.play(SoundId::Back);
            app().requestRedraw();
            return;
        }
        for (int i = 0; i < 12; ++i) {
            if (m_discordPinKeyRects[i].width > 1.f && m_discordPinKeyRects[i].contains(tx, ty)) {
                m_discordPinCursor = i;
                pressKey(i);
                return;
            }
        }
    }

    if (in.isDown(nxui::Button::Y)) {
        pressKey(11);
        return;
    }

    // 3x4 keypad navigation
    int row = m_discordPinCursor / 3;
    int col = m_discordPinCursor % 3;
    if (nav.left)       { col = (col + 2) % 3; m_audio.play(SoundId::Move); }
    else if (nav.right) { col = (col + 1) % 3; m_audio.play(SoundId::Move); }
    if (nav.up)         { row = (row + 3) % 4; m_audio.play(SoundId::Move); }
    else if (nav.down)  { row = (row + 1) % 4; m_audio.play(SoundId::Move); }
    m_discordPinCursor = row * 3 + col;

    if (in.isDown(nxui::Button::A)) {
        pressKey(m_discordPinCursor);
    }
}

void ChrysalisApp::renderDiscordPinModal(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.72f));

    const float shakeDx = (m_discordPinShake > 0.f)
        ? (std::sin(m_discordPinShake * 52.f) * 10.f * (m_discordPinShake / 0.42f))
        : 0.f;
    const float cardW = 424.f, cardH = 492.f;
    const nxui::Rect card{(kScreenW - cardW) * 0.5f + shakeDx, (kScreenH - cardH) * 0.5f, cardW, cardH};
    m_discordPinCardRect = card;

    const bool isVault = (m_discordPinMode == DiscordPinMode::VaultUnlock ||
                          m_discordPinMode == DiscordPinMode::VaultSetNew ||
                          m_discordPinMode == DiscordPinMode::VaultConfirmNew ||
                          m_discordPinMode == DiscordPinMode::VaultDisable ||
                          m_discordPinMode == DiscordPinMode::VaultChangeOld);
    const nxui::Color pinAccent = isVault ? nxui::Color(0xF5B041FFu) : nxui::Color(0x5865F2FFu);
    const nxui::Color errCol(0xFF5A6EFFu);

    draw::drawShadow(ren, card, 26.f, 0.44f);
    ren.drawRoundedRect(card, pal.cardBg, 26.f);
    ren.drawRoundedRectOutline(card, m_discordPinError.empty() ? pinAccent.withAlpha(0.85f) : errCol, 26.f, 1.8f);

    // Top Lock Emblem (Blurple for Discord, Warm Gold for Locked Games Vault)
    const nxui::Vec2 lc{card.center().x, card.y + 42.f};
    ren.drawCircle(lc, 22.f, pinAccent.withAlpha(pal.isDark ? 0.28f : 0.18f));
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kLock, lc, pinAccent, 24.f);

    const char* title = "Discord Locked";
    const char* sub = "Enter your 4-digit PIN to open Discord";
    switch (m_discordPinMode) {
        case DiscordPinMode::Unlock:
            title = "Discord Locked";
            sub   = "Enter your 4-digit PIN to open Discord";
            break;
        case DiscordPinMode::SetNew:
            title = "Set Discord PIN";
            sub   = "Choose a 4-digit PIN to lock Discord";
            break;
        case DiscordPinMode::ConfirmNew:
            title = "Confirm Discord PIN";
            sub   = "Re-enter your 4-digit PIN to confirm";
            break;
        case DiscordPinMode::Disable:
            title = "Disable Discord PIN";
            sub   = "Enter your current 4-digit PIN to turn off";
            break;
        case DiscordPinMode::ChangeOld:
            title = "Change Discord PIN";
            sub   = "Enter your current 4-digit PIN first";
            break;
        case DiscordPinMode::VaultUnlock:
            title = "Locked Games";
            sub   = "Enter your 4-digit PIN to open Locked Games";
            break;
        case DiscordPinMode::VaultSetNew:
            title = "Set Locked Games PIN";
            sub   = m_pinPendingLockKey.empty()
                  ? "Choose a 4-digit PIN for Locked Games"
                  : "Set a 4-digit PIN to lock this game";
            break;
        case DiscordPinMode::VaultConfirmNew:
            title = "Confirm Vault PIN";
            sub   = "Re-enter your 4-digit PIN to confirm";
            break;
        case DiscordPinMode::VaultDisable:
            title = "Remove Vault PIN";
            sub   = "Enter current PIN (unlocks all locked games)";
            break;
        case DiscordPinMode::VaultChangeOld:
            title = "Change Vault PIN";
            sub   = "Enter your current 4-digit Vault PIN first";
            break;
    }

    const nxui::Vec2 tsz = m_fonts.heading.measure(title);
    ren.drawText(title, {card.center().x - tsz.x * 0.5f, card.y + 72.f}, &m_fonts.heading, pal.textPrimary);
    const nxui::Vec2 ssz = m_fonts.small.measure(sub);
    ren.drawText(sub, {card.center().x - ssz.x * 0.5f, card.y + 100.f}, &m_fonts.small, pal.textSecondary);

    // 4 Glowing PIN Dots
    constexpr float kDotSpacing = 38.f;
    const float dotStartX = card.center().x - kDotSpacing * 1.5f;
    const float dotY = card.y + 144.f;
    for (int d = 0; d < 4; ++d) {
        const nxui::Vec2 dc{dotStartX + static_cast<float>(d) * kDotSpacing, dotY};
        const bool filled = (static_cast<int>(m_discordPinDigits.size()) > d);
        if (filled) {
            ren.drawCircle(dc, 10.f, pinAccent);
        } else {
            ren.drawCircle(dc, 10.f, m_discordPinError.empty() ? pal.cardSubtle : errCol.withAlpha(0.18f));
            ren.drawRoundedRectOutline({dc.x - 10.f, dc.y - 10.f, 20.f, 20.f},
                                       m_discordPinError.empty() ? pal.cardDivider : errCol, 10.f, 1.5f);
        }
    }

    if (!m_discordPinError.empty()) {
        const std::string errFit = draw::ellipsize(m_discordPinError, m_fonts.micro, cardW - 44.f);
        const nxui::Vec2 esz = m_fonts.micro.measure(errFit);
        ren.drawText(errFit, {card.center().x - esz.x * 0.5f, card.y + 164.f}, &m_fonts.micro, errCol);
    }

    // 3x4 Tactile Numeric Keypad
    static constexpr const char* kKeyLabels[12] = {
        "1", "2", "3",
        "4", "5", "6",
        "7", "8", "9",
        "Clear", "0", "Del"
    };
    constexpr float kKeyW = 104.f;
    constexpr float kKeyH = 52.f;
    constexpr float kGapX = 12.f;
    constexpr float kGapY = 10.f;
    const float gridW = kKeyW * 3.f + kGapX * 2.f;
    const float gx0 = card.center().x - gridW * 0.5f;
    const float gy0 = card.y + 190.f;

    for (int i = 0; i < 12; ++i) {
        const int r = i / 3;
        const int c = i % 3;
        const nxui::Rect kr{gx0 + static_cast<float>(c) * (kKeyW + kGapX),
                            gy0 + static_cast<float>(r) * (kKeyH + kGapY),
                            kKeyW, kKeyH};
        m_discordPinKeyRects[i] = kr;
        const bool foc = (i == m_discordPinCursor);
        const bool isAction = (i == 9 || i == 11);

        ren.drawRoundedRect(kr, foc ? pinAccent : (isAction ? pal.cardSubtle : pal.surfacePill), 14.f);
        ren.drawRoundedRectOutline(kr, foc ? nxui::Color::white().withAlpha(0.75f) : pal.cardDivider,
                                   14.f, foc ? 2.0f : 1.f);
        nxui::Font& kf = isAction ? m_fonts.small : m_fonts.heading;
        const nxui::Vec2 ksz = kf.measure(kKeyLabels[i]);
        const nxui::Color focTxt = isVault ? nxui::Color(0x16120AFFu) : nxui::Color::white();
        ren.drawText(kKeyLabels[i], {kr.center().x - ksz.x * 0.5f, kr.center().y - ksz.y * 0.5f - 0.5f},
                     &kf, foc ? focTxt : (isAction ? pal.textSecondary : pal.textPrimary));
    }

    // Bottom quick controls strip
    const float hy = card.bottom() - 40.f;
    float hx = card.x + 56.f;
    float hw = 0.f;
    draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hy, "A", "Enter",  &hw); hx += hw + 10.f;
    draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hy, "Y", "Delete", &hw); hx += hw + 10.f;
    draw::drawButtonHintPill(ren, m_fonts.small, pal, hx, hy, "B", "Cancel");
}

void ChrysalisApp::openDiscordChat(Snowflake channelId, const std::string& title,
                                const std::string& avatarUrl, const std::string& subtitle) {
    if (!channelId) return;
    m_activeChannelId = channelId;
    m_activeChatTitle = title;
    m_activeChatAvatar = avatarUrl;
    m_activeChatSubtitle = subtitle;
    m_chatOpen = true;
    m_socialFocus = 1;
    m_chatScrollLines = 0;
    m_quickReplyOpen = false;
    m_discord.openChannel(channelId);
}

void ChrysalisApp::openKeyboard(const std::string& prompt,
                             std::function<void(const std::string&)> onSubmit,
                             bool allowEmpty) {
    m_kbdOpen = true;
    m_kbdPrompt = prompt;
    m_kbdText.clear();
    m_kbdOnSubmit = std::move(onSubmit);
    m_kbdAllowEmpty = allowEmpty;
    m_kbdRow = 0;
    m_kbdCol = 0;
    m_kbdShift = false;
    m_kbdSymbols = false;
    m_audio.play(SoundId::OpenModal);
}

// ─────────────────────────────────────────────────────────────────────────────
// Input: [L] Social & Live Discord Drawer + Right-Side Chat Card
// ─────────────────────────────────────────────────────────────────────────────

void ChrysalisApp::handleSocialInput(const NavDirs& nav, float dt) {
    (void)dt;
    auto& in = app().input();

    // Quick-Reply strip modal inside chat
    if (m_quickReplyOpen) {
        if (in.isDown(nxui::Button::B) || in.isDown(nxui::Button::X)) {
            m_quickReplyOpen = false;
            m_audio.play(SoundId::Back);
            return;
        }
        if (nav.left && m_quickReplyCursor > 0) { --m_quickReplyCursor; m_audio.play(SoundId::Move); }
        else if (nav.right && m_quickReplyCursor < 4) { ++m_quickReplyCursor; m_audio.play(SoundId::Move); }
        if (in.isDown(nxui::Button::A) && m_activeChannelId != 0) {
            m_discord.send(m_activeChannelId, kQuickReplies[m_quickReplyCursor]);
            m_quickReplyOpen = false;
            m_chatScrollLines = 0;
            m_audio.play(SoundId::Select);
            return;
        }
        if (in.touchUp() && in.touchDuration() < 0.35f) {
            const float tx = in.touchX(), ty = in.touchY();
            if (ty >= 566.f && ty <= 616.f && tx >= 514.f && tx <= 1246.f) {
                int idx = std::clamp(static_cast<int>((tx - 514.f) / ((1246.f - 514.f) / 5.f)), 0, 4);
                m_discord.send(m_activeChannelId, kQuickReplies[idx]);
                m_quickReplyOpen = false;
                m_chatScrollLines = 0;
                m_audio.play(SoundId::Select);
            } else {
                m_quickReplyOpen = false;
                m_audio.play(SoundId::Back);
            }
        }
        return;
    }

    // Account / Multi-Account Switcher / QR & Token Login modal inside left drawer
    // (V1-H24: gate matches renderSocialDrawer so active QrLogin is always controllable!)
    const bool qrModalActive = m_socialQrModal || (m_socialTab != 2 && m_discord.state() == DiscordService::State::QrLogin);
    if (qrModalActive) {
        const auto& accs = m_discord.accounts();
        const int accN = static_cast<int>(accs.size());
        auto cancelQrIfActive = [&]() {
            if (m_discord.state() == DiscordService::State::QrLogin) {
                m_discord.cancelQrLogin();
            }
        };
        auto openTokenKbd = [&]() {
            cancelQrIfActive();
            m_socialQrModal = false;
            openKeyboard("Enter Discord User Session Token...", [this](const std::string& tok) {
                m_discord.signInWithUserToken(tok);
                showToast("Signing in with Discord token...", 2.4f);
            });
        };
        if (in.isDown(nxui::Button::L)) {
            cancelQrIfActive();
            m_socialQrModal = false;
            m_socialOpen = false;
            m_audio.play(SoundId::Back);
            return;
        }
        if (in.isDown(nxui::Button::B)) {
            cancelQrIfActive();
            m_socialQrModal = false;
            m_audio.play(SoundId::Back);
            return;
        }
        if (accN > 0 && m_discord.state() != DiscordService::State::QrLogin) {
            m_socialAccCursor = std::clamp(m_socialAccCursor, 0, accN - 1);
            if (nav.up && m_socialAccCursor > 0) { --m_socialAccCursor; m_audio.play(SoundId::Move); return; }
            if (nav.down && m_socialAccCursor + 1 < accN) { ++m_socialAccCursor; m_audio.play(SoundId::Move); return; }
        }
        if (in.isDown(nxui::Button::A)) {
            if (m_discord.state() != DiscordService::State::QrLogin) {
                if (accN > 1 && m_socialAccCursor >= 0 && m_socialAccCursor < accN &&
                    accs[m_socialAccCursor].id != m_discord.currentAccount()) {
                    std::string switchName = accs[m_socialAccCursor].name();
                    m_discord.switchAccount(accs[m_socialAccCursor].id);
                    resetDiscordSessionUiState();
                    m_socialQrModal = false;
                    showToast("Switched Discord account to " + switchName, 2.2f);
                    m_audio.play(SoundId::Select);
                } else {
                    m_socialQrModal = true;
                    m_discord.startQrLogin();
                    m_audio.play(SoundId::Select);
                }
            }
            return;
        }
        if (in.isDown(nxui::Button::Y)) {
            m_socialQrModal = true;
            m_discord.startQrLogin();
            m_audio.play(SoundId::Select);
            return;
        }
        if (in.isDown(nxui::Button::X)) {
            openTokenKbd();
            return;
        }
        if (in.isDown(nxui::Button::R)) {
            cancelQrIfActive();
            m_discord.retry();
            m_socialQrModal = false;
            m_audio.play(SoundId::Select);
            return;
        }
        if (in.isDown(nxui::Button::Minus)) {
            cancelQrIfActive();
            m_discord.signOut();
            resetDiscordSessionUiState();
            showToast("Signed out of Discord", 2.0f);
            m_audio.play(SoundId::Back);
            return;
        }
        // Full touch support inside QR / Account Switcher view (V1-M24)
        if (in.touchUp() && in.touchDuration() < 0.35f) {
            const float tx = in.touchX(), ty = in.touchY();
            if ((!m_chatOpen && tx > 492.f) || tx > 1268.f) {
                cancelQrIfActive();
                m_socialQrModal = false;
                m_socialOpen = false;
                m_audio.play(SoundId::Back);
                return;
            }
            if (m_socialQrBackBtnRect.width > 0.f && m_socialQrBackBtnRect.expanded(4.f).contains(tx, ty)) {
                cancelQrIfActive();
                m_socialQrModal = false;
                m_audio.play(SoundId::Back);
                return;
            }
            if (m_discord.state() != DiscordService::State::QrLogin) {
                for (int i = 0; i < m_socialQrAccCount && i < 4; ++i) {
                    if (m_socialQrAccRects[i].width > 0.f && m_socialQrAccRects[i].contains(tx, ty)) {
                        int idx = m_socialQrAccIndices[i];
                        if (idx >= 0 && idx < accN) {
                            m_socialAccCursor = idx;
                            if (accs[idx].id != m_discord.currentAccount()) {
                                std::string switchName = accs[idx].name();
                                m_discord.switchAccount(accs[idx].id);
                                resetDiscordSessionUiState();
                                m_socialQrModal = false;
                                showToast("Switched Discord account to " + switchName, 2.2f);
                                m_audio.play(SoundId::Select);
                            } else {
                                showToast("Account already active", 1.6f);
                                m_audio.play(SoundId::Tab);
                            }
                        }
                        return;
                    }
                }
                if (m_socialQrAddBtnRect.width > 0.f && m_socialQrAddBtnRect.contains(tx, ty)) {
                    m_socialQrModal = true;
                    m_discord.startQrLogin();
                    m_audio.play(SoundId::Select);
                    return;
                }
                if (m_socialQrTokenBtnRect.width > 0.f && m_socialQrTokenBtnRect.contains(tx, ty)) {
                    openTokenKbd();
                    return;
                }
                if (m_socialQrReconnectRect.width > 0.f && m_socialQrReconnectRect.contains(tx, ty)) {
                    cancelQrIfActive();
                    m_discord.retry();
                    m_socialQrModal = false;
                    m_audio.play(SoundId::Select);
                    return;
                }
                if (m_socialQrSignOutRect.width > 0.f && m_socialQrSignOutRect.contains(tx, ty)) {
                    cancelQrIfActive();
                    m_discord.signOut();
                    resetDiscordSessionUiState();
                    showToast("Signed out of Discord", 2.0f);
                    m_audio.play(SoundId::Back);
                    return;
                }
            }
        }
        return;
    }

    // Global [L] closes the entire drawer cleanly
    if (in.isDown(nxui::Button::L)) {
        m_socialOpen = false;
        m_audio.play(SoundId::Back);
        return;
    }

    // [-] opens Quick Switch Main User Profile Picker right over the [L] drawer!
    if (in.isDown(nxui::Button::Minus)) {
        openAccountPickerForSwitch();
        return;
    }

    // [Y] opens Account / QR Code Login view (matches the circular filter/account button on right!)
    if (in.isDown(nxui::Button::Y)) {
        m_socialQrModal = true;
        if (m_discord.state() == DiscordService::State::SignedOut ||
            m_discord.state() == DiscordService::State::Failed) {
            m_discord.startQrLogin();
        }
        m_audio.play(SoundId::OpenModal);
        return;
    }

    refreshSocialCaches();

    // Helper: pick next/prev non-category channel index in a server (M6 fix!)
    auto nextNonCategory = [&](int start, int step) -> int {
        const int n = static_cast<int>(m_cachedSocialChannels.size());
        int idx = start;
        while (idx >= 0 && idx < n) {
            if (!m_cachedSocialChannels[idx].category) return idx;
            idx += step;
        }
        return -1;
    };

    // Touch handling across both Left Chrysalis Rail and Right Chat Card
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        // Tap outside both cards -> close
        if ((!m_chatOpen && tx > 492.f) || tx > 1268.f) {
            m_socialOpen = false;
            m_audio.play(SoundId::Back);
            return;
        }
        // Tap Switch Profile pill in top-right header of [L] drawer -> Switch Main Profile!
        if (m_socialSwitchUserRect.width > 0.f && m_socialSwitchUserRect.expanded(4.f).contains(tx, ty)) {
            openAccountPickerForSwitch();
            return;
        }
        // Tap inside Right Chat Card
        if (m_chatOpen && tx >= 496.f) {
            m_socialFocus = 1;
            if (ty >= 624.f && ty <= 694.f) {
                if (!m_discord.canSend(m_activeChannelId)) {
                    showToast("Read-only channel (no permission to send)", 2.0f);
                    m_audio.play(SoundId::Back);
                    return;
                }
                if (tx >= 1110.f) {
                    m_quickReplyOpen = true;
                    m_quickReplyCursor = 0;
                    m_audio.play(SoundId::Tab);
                } else {
                    openKeyboard("Message " + m_activeChatTitle);
                }
                return;
            }
            if (ty <= 78.f && tx >= 1150.f) {
                m_chatOpen = false;
                m_socialFocus = 0;
                m_audio.play(SoundId::Back);
                return;
            }
            return;
        }
        // Tap inside Left Drawer: Pill Tab Bar + Circular [Y] Account Button
        const bool hasAvStrip = !m_cachedSocialFriends.empty();
        const float barY = hasAvStrip ? 156.f : 98.f;
        if (ty >= barY - 6.f && ty <= barY + 50.f && tx >= 24.f && tx <= 478.f) {
            if (tx >= 420.f) {
                m_socialQrModal = true;
                if (m_discord.state() == DiscordService::State::SignedOut) m_discord.startQrLogin();
                m_audio.play(SoundId::OpenModal);
                return;
            }
            int tappedTab = std::clamp(static_cast<int>((tx - 32.f) / 128.f), 0, 2);
            if (tappedTab != m_socialTab) {
                m_socialTab = tappedTab;
                m_socialCursor = 0;
                m_selectedGuildId = 0;
                m_socialFocus = 0;
                m_audio.play(SoundId::Tab);
            }
            return;
        }
        // Tap SignedOut / Failed CTA or Token pill (V1-M24)
        if (m_socialTab != 2 && (m_discord.state() == DiscordService::State::SignedOut ||
                                 m_discord.state() == DiscordService::State::Failed)) {
            if (m_socialAuthCtaRect.width > 0.f && m_socialAuthCtaRect.expanded(4.f).contains(tx, ty)) {
                if (m_discord.state() == DiscordService::State::Failed && m_discord.hasSavedAccount()) {
                    m_discord.retry();
                } else {
                    m_socialQrModal = true;
                    m_discord.startQrLogin();
                }
                m_audio.play(SoundId::Select);
                return;
            }
            if (m_socialAuthTokenRect.width > 0.f && m_socialAuthTokenRect.expanded(4.f).contains(tx, ty)) {
                openKeyboard("Enter Discord User Session Token...", [this](const std::string& tok) {
                    m_discord.signInWithUserToken(tok);
                    showToast("Signing in with Discord token...", 2.4f);
                });
                return;
            }
        }
        // Tap a friend / server / channel row inside Left List Box (M6 fix!)
        const float listTop = barY + 58.f;
        const float listBottom = kScreenH - 54.f;
        if (tx >= 34.f && tx <= 464.f && ty >= listTop && ty <= listBottom) {
            m_socialFocus = 0;
            if (m_socialTab == 0 && !m_cachedSocialFriends.empty()) {
                constexpr float rowH = 68.f;
                const int maxVis = std::max(1, static_cast<int>((listBottom - listTop) / rowH));
                const int startIdx = std::clamp(m_socialCursor - maxVis + 2, 0,
                                                std::max(0, static_cast<int>(m_cachedSocialFriends.size()) - maxVis));
                int idx = startIdx + static_cast<int>((ty - listTop - 6.f) / rowH);
                if (idx >= 0 && idx < static_cast<int>(m_cachedSocialFriends.size())) {
                    m_socialCursor = idx;
                    const auto& item = m_cachedSocialFriends[idx];
                    std::string sub = !item.activity.empty()
                        ? (item.activityIsGame ? ("Playing " + item.activity) : item.activity)
                        : (item.members > 0 ? (std::to_string(item.members) + " members")
                        : (item.status.empty() ? "Offline" : item.status));
                    if (item.channelId != 0) openDiscordChat(item.channelId, item.name, item.avatarUrl, sub);
                    else if (item.recipientId != 0) {
                        std::string nm = item.name, av = item.avatarUrl;
                        m_discord.openDmWithUser(item.recipientId, [this, nm, av, sub](Snowflake cid) {
                            if (!m_socialOpen) return;
                            openDiscordChat(cid, nm, av, sub);
                        });
                    }
                    m_audio.play(SoundId::Select);
                }
                return;
            } else if (m_socialTab == 1) {
                if (m_selectedGuildId == 0 && !m_cachedSocialServers.empty()) {
                    constexpr float rowH = 58.f;
                    const int maxVis = std::max(1, static_cast<int>((listBottom - listTop) / rowH));
                    const int startIdx = std::clamp(m_socialCursor - maxVis + 2, 0,
                                                    std::max(0, static_cast<int>(m_cachedSocialServers.size()) - maxVis));
                    int idx = startIdx + static_cast<int>((ty - listTop - 6.f) / rowH);
                    if (idx >= 0 && idx < static_cast<int>(m_cachedSocialServers.size())) {
                        m_selectedGuildId = m_cachedSocialServers[idx].id;
                        m_selectedGuildName = m_cachedSocialServers[idx].name;
                        refreshSocialCaches();
                        int firstCh = nextNonCategory(0, 1);
                        m_socialCursor = (firstCh >= 0) ? firstCh : 0;
                        m_audio.play(SoundId::Folder);
                    }
                    return;
                } else if (m_selectedGuildId != 0) {
                    if (ty <= listTop + 46.f) {
                        m_selectedGuildId = 0;
                        m_selectedGuildName.clear();
                        m_socialCursor = 0;
                        m_audio.play(SoundId::Back);
                        return;
                    }
                    constexpr float rowH = 42.f;
                    const float bodyTop = listTop + 50.f;
                    const int maxVis = std::max(1, static_cast<int>((listBottom - bodyTop) / rowH));
                    const int startIdx = std::clamp(m_socialCursor - maxVis + 2, 0,
                                                    std::max(0, static_cast<int>(m_cachedSocialChannels.size()) - maxVis));
                    int idx = startIdx + static_cast<int>((ty - bodyTop) / rowH);
                    if (idx >= 0 && idx < static_cast<int>(m_cachedSocialChannels.size())) {
                        const auto& ch = m_cachedSocialChannels[idx];
                        if (!ch.category) {
                            m_socialCursor = idx;
                            if (ch.voice) {
                                showToast("Voice channels aren't supported on Switch", 2.0f);
                                m_audio.play(SoundId::Back);
                            } else {
                                openDiscordChat(ch.id, "#" + ch.name, "", m_selectedGuildName);
                                m_audio.play(SoundId::Select);
                            }
                        }
                    }
                    return;
                }
            }
        }
    }

    // ── Focus 1: Right-Side Live Discord Chat Card ───────────────────────────
    if (m_chatOpen && m_socialFocus == 1) {
        if (in.isDown(nxui::Button::B) || nav.left) {
            m_socialFocus = 0;
            m_audio.play(SoundId::Back);
            return;
        }
        if (nav.up) {
            m_chatScrollLines = std::min(m_chatScrollLines + 3, std::max(0, m_chatMaxScrollLines));
            m_audio.play(SoundId::Move);
            return;
        }
        if (nav.down) {
            m_chatScrollLines = std::max(m_chatScrollLines - 3, 0);
            m_audio.play(SoundId::Move);
            return;
        }
        if (in.isDown(nxui::Button::A)) {
            if (!m_discord.canSend(m_activeChannelId)) {
                showToast("Read-only channel (no permission to send)", 2.0f);
                m_audio.play(SoundId::Back);
                return;
            }
            openKeyboard("Message " + m_activeChatTitle);
            return;
        }
        if (in.isDown(nxui::Button::X)) {
            if (!m_discord.canSend(m_activeChannelId)) {
                showToast("Read-only channel (no permission to send)", 2.0f);
                m_audio.play(SoundId::Back);
                return;
            }
            m_quickReplyOpen = true;
            m_quickReplyCursor = 0;
            m_audio.play(SoundId::Tab);
            return;
        }
        return;
    }

    // ── Focus 0: Left Chrysalis Social Rail ─────────────────────────────────────
    if (in.isDown(nxui::Button::B)) {
        if (m_socialTab == 1 && m_selectedGuildId != 0) {
            m_selectedGuildId = 0;
            m_selectedGuildName.clear();
            m_socialCursor = 0;
            m_audio.play(SoundId::Back);
            return;
        }
        if (m_chatOpen) {
            m_chatOpen = false;
            m_audio.play(SoundId::Back);
            return;
        }
        m_socialOpen = false;
        m_audio.play(SoundId::Back);
        return;
    }

    if (in.isDown(nxui::Button::ZL) || (nav.left && !m_chatOpen)) {
        m_socialTab = (m_socialTab + 2) % 3;
        m_socialCursor = 0;
        m_selectedGuildId = 0;
        m_audio.play(SoundId::Tab);
        return;
    }
    if (in.isDown(nxui::Button::ZR)) {
        m_socialTab = (m_socialTab + 1) % 3;
        m_socialCursor = 0;
        m_selectedGuildId = 0;
        m_audio.play(SoundId::Tab);
        return;
    }
    if (nav.right) {
        if (m_chatOpen) {
            m_socialFocus = 1;
            m_audio.play(SoundId::Move);
        } else {
            m_socialTab = (m_socialTab + 1) % 3;
            m_socialCursor = 0;
            m_selectedGuildId = 0;
            m_audio.play(SoundId::Tab);
        }
        return;
    }

    // Handle SignedOut / Failed quick connect right from [A] or Token paste from [X] (V1-M24)
    const auto st = m_discord.state();
    if (m_socialTab != 2 && (st == DiscordService::State::SignedOut || st == DiscordService::State::Failed)) {
        if (in.isDown(nxui::Button::A)) {
            if (st == DiscordService::State::Failed && m_discord.hasSavedAccount()) {
                m_discord.retry();
            } else {
                m_socialQrModal = true;
                m_discord.startQrLogin();
            }
            m_audio.play(SoundId::Select);
        } else if (in.isDown(nxui::Button::X)) {
            openKeyboard("Enter Discord User Session Token...", [this](const std::string& tok) {
                m_discord.signInWithUserToken(tok);
                showToast("Signing in with Discord token...", 2.4f);
            });
        }
        return;
    }

    if (m_socialTab == 0) {
        // Discord Friends & DMs (uses cached list!)
        const auto& list = m_cachedSocialFriends;
        const int n = static_cast<int>(list.size());
        if (n > 0) {
            m_socialCursor = std::clamp(m_socialCursor, 0, n - 1);
            if (nav.up && m_socialCursor > 0) { --m_socialCursor; m_audio.play(SoundId::Move); }
            else if (nav.down && m_socialCursor + 1 < n) { ++m_socialCursor; m_audio.play(SoundId::Move); }

            if (in.isDown(nxui::Button::A)) {
                const auto& item = list[m_socialCursor];
                std::string sub = !item.activity.empty()
                                    ? (item.activityIsGame ? ("Playing " + item.activity) : item.activity)
                                : (item.members > 0 ? (std::to_string(item.members) + " members")
                                : (item.status.empty() ? "Offline" : item.status));
                if (item.channelId != 0) {
                    openDiscordChat(item.channelId, item.name, item.avatarUrl, sub);
                } else if (item.recipientId != 0) {
                    std::string nm = item.name, av = item.avatarUrl;
                    m_discord.openDmWithUser(item.recipientId, [this, nm, av, sub](Snowflake cid) {
                        if (!m_socialOpen) return;
                        openDiscordChat(cid, nm, av, sub);
                    });
                }
                m_audio.play(SoundId::Select);
                return;
            }
        }
    } else if (m_socialTab == 1) {
        // Discord Servers & Channels (uses cached vectors + skips categories + guards voice!)
        if (m_selectedGuildId == 0) {
            const auto& svs = m_cachedSocialServers;
            const int n = static_cast<int>(svs.size());
            if (n > 0) {
                m_socialCursor = std::clamp(m_socialCursor, 0, n - 1);
                if (nav.up && m_socialCursor > 0) { --m_socialCursor; m_audio.play(SoundId::Move); }
                else if (nav.down && m_socialCursor + 1 < n) { ++m_socialCursor; m_audio.play(SoundId::Move); }
                if (in.isDown(nxui::Button::A)) {
                    m_selectedGuildId = svs[m_socialCursor].id;
                    m_selectedGuildName = svs[m_socialCursor].name;
                    refreshSocialCaches();
                    int firstCh = nextNonCategory(0, 1);
                    m_socialCursor = (firstCh >= 0) ? firstCh : 0;
                    m_audio.play(SoundId::Folder);
                    return;
                }
            }
        } else {
            const auto& chs = m_cachedSocialChannels;
            const int n = static_cast<int>(chs.size());
            if (n > 0) {
                m_socialCursor = std::clamp(m_socialCursor, 0, n - 1);
                if (chs[m_socialCursor].category) {
                    int firstCh = nextNonCategory(m_socialCursor, 1);
                    if (firstCh >= 0) m_socialCursor = firstCh;
                }
                if (nav.up) {
                    int prev = nextNonCategory(m_socialCursor - 1, -1);
                    if (prev >= 0) { m_socialCursor = prev; m_audio.play(SoundId::Move); }
                } else if (nav.down) {
                    int nxt = nextNonCategory(m_socialCursor + 1, 1);
                    if (nxt >= 0) { m_socialCursor = nxt; m_audio.play(SoundId::Move); }
                }
                if (in.isDown(nxui::Button::A)) {
                    const auto& ch = chs[m_socialCursor];
                    if (!ch.category) {
                        if (ch.voice) {
                            showToast("Voice channels aren't supported on Switch", 2.0f);
                            m_audio.play(SoundId::Back);
                        } else {
                            openDiscordChat(ch.id, "#" + ch.name, "", m_selectedGuildName);
                            m_audio.play(SoundId::Select);
                        }
                    }
                    return;
                }
            }
        }
    } else {
        // RA Friends (uses cached snapshot; refreshed on drawer open / X / 1 Hz in onUpdate)
        const auto& snap = m_cachedSocialSnap;
        const int n = static_cast<int>(snap.raFriends.size());
        if (n > 0) {
            m_socialCursor = std::clamp(m_socialCursor, 0, n - 1);
            if (nav.up && m_socialCursor > 0) { --m_socialCursor; m_audio.play(SoundId::Move); }
            else if (nav.down && m_socialCursor + 1 < n) { ++m_socialCursor; m_audio.play(SoundId::Move); }
        }
        if (in.isDown(nxui::Button::X)) {
            m_social.refreshNow();
            m_cachedSocialSnap = m_social.snapshot();
            showToast("Refreshing RA Friends...", 1.8f);
            m_audio.play(SoundId::Select);
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Input & Render: Native Chrysalis On-Screen Keyboard (ZERO swkbdShow!)
// ─────────────────────────────────────────────────────────────────────────────

void ChrysalisApp::handleKeyboardInput(const NavDirs& nav, float dt) {
    (void)dt;
    auto& in = app().input();
    const KbdRowSpec* rows = kbdRowsFor(m_kbdShift, m_kbdSymbols);

    auto submitMessage = [&]() {
        if (!m_kbdText.empty() || (m_kbdAllowEmpty && m_kbdOnSubmit)) {
            std::string submitted = m_kbdText;
            auto cb = std::move(m_kbdOnSubmit);
            m_kbdOnSubmit = nullptr;
            m_kbdAllowEmpty = false;
            m_kbdOpen = false;
            m_kbdText.clear();
            if (cb) {
                cb(submitted);
                m_audio.play(SoundId::Select);
            } else if (m_activeChannelId != 0) {
                m_discord.send(m_activeChannelId, submitted);
                m_chatScrollLines = 0;
                m_audio.play(SoundId::Select);
            }
            return;
        }
        m_kbdOnSubmit = nullptr;
        m_kbdAllowEmpty = false;
        m_kbdOpen = false;
        m_kbdText.clear();
    };

    auto triggerKey = [&](int r, int c) {
        if (r < 0 || r >= 4 || c < 0 || c >= rows[r].count) return;
        std::string k = rows[r].keys[c];
        if (k == "SHF") {
            m_kbdShift = !m_kbdShift;
            m_audio.play(SoundId::Tab);
        } else if (k == "123") {
            m_kbdSymbols = true;
            m_kbdShift = false;
            m_audio.play(SoundId::Tab);
        } else if (k == "ABC") {
            m_kbdSymbols = false;
            m_audio.play(SoundId::Tab);
        } else if (k == "SPACE") {
            if (m_kbdText.size() + 1 <= 4096) m_kbdText.push_back(' ');
            m_audio.play(SoundId::Move);
        } else if (k == "BACK") {
            utf8PopLastCodepoint(m_kbdText);
            m_audio.play(SoundId::Back);
        } else if (k == "SEND") {
            submitMessage();
        } else {
            if (m_kbdText.size() + k.size() <= 4096) m_kbdText += k;
            if (m_kbdShift) m_kbdShift = false; // Auto-unshift after one capital letter!
            m_audio.play(SoundId::Move);
        }
    };

    if (in.isDown(nxui::Button::B)) {
        m_kbdOpen = false;
        m_kbdOnSubmit = nullptr;
        m_kbdAllowEmpty = false;
        m_audio.play(SoundId::Back);
        return;
    }
    if (in.isDown(nxui::Button::Plus)) {
        submitMessage();
        return;
    }
    if (in.isDown(nxui::Button::X)) {
        utf8PopLastCodepoint(m_kbdText);
        m_audio.play(SoundId::Back);
        return;
    }
    if (in.isDown(nxui::Button::Y)) {
        if (m_kbdText.size() + 1 <= 4096) m_kbdText.push_back(' ');
        m_audio.play(SoundId::Move);
        return;
    }
    if (in.isDown(nxui::Button::L)) {
        m_kbdShift = !m_kbdShift;
        m_audio.play(SoundId::Tab);
        return;
    }
    if (in.isDown(nxui::Button::ZL)) {
        m_kbdSymbols = !m_kbdSymbols;
        m_audio.play(SoundId::Tab);
        return;
    }

    if (nav.up) {
        m_kbdRow = (m_kbdRow + 3) % 4;
        m_kbdCol = std::clamp(m_kbdCol, 0, rows[m_kbdRow].count - 1);
        m_audio.play(SoundId::Move);
    } else if (nav.down) {
        m_kbdRow = (m_kbdRow + 1) % 4;
        m_kbdCol = std::clamp(m_kbdCol, 0, rows[m_kbdRow].count - 1);
        m_audio.play(SoundId::Move);
    } else if (nav.left) {
        m_kbdCol = (m_kbdCol + rows[m_kbdRow].count - 1) % rows[m_kbdRow].count;
        m_audio.play(SoundId::Move);
    } else if (nav.right) {
        m_kbdCol = (m_kbdCol + 1) % rows[m_kbdRow].count;
        m_audio.play(SoundId::Move);
    }

    if (in.isDown(nxui::Button::A)) {
        triggerKey(m_kbdRow, m_kbdCol);
        return;
    }

    // Full touchscreen tap support on every key!
    if (in.touchUp() && in.touchDuration() < 0.35f) {
        const float tx = in.touchX(), ty = in.touchY();
        const float kx = 110.f, ky = 374.f, kw = 1060.f;
        if (ty < ky - 10.f) {
            m_kbdOpen = false;
            m_kbdOnSubmit = nullptr;
            m_kbdAllowEmpty = false;
            m_audio.play(SoundId::Back);
            return;
        }
        // Top preview SEND button tap
        if (ty >= ky + 14.f && ty <= ky + 66.f && tx >= kx + kw - 148.f && tx <= kx + kw - 18.f) {
            submitMessage();
            return;
        }
        // Key rows start at ky + 80 (matching renderKeyboardOverlay), each 52px tall + 8px gap (V1-M22)
        const float gridTop = ky + 80.f;
        const float rowStep = 60.f;
        if (ty >= gridTop && tx >= kx + 18.f && tx <= kx + kw - 18.f) {
            int r = static_cast<int>((ty - gridTop) / rowStep);
            if (r >= 0 && r < 4) {
                const float innerW = kw - 36.f;
                if (r < 3) {
                    int c = std::clamp(static_cast<int>((tx - (kx + 18.f)) / (innerW / 10.f)), 0, 9);
                    m_kbdRow = r; m_kbdCol = c;
                    triggerKey(r, c);
                } else {
                    // Row 3: 123 (16%), SPACE (46%), BACK (18%), SEND (20%)
                    float rel = (tx - (kx + 18.f)) / innerW;
                    int c = (rel < 0.16f) ? 0 : (rel < 0.62f) ? 1 : (rel < 0.80f) ? 2 : 3;
                    m_kbdRow = 3; m_kbdCol = c;
                    triggerKey(3, c);
                }
            }
        }
    }
}

void ChrysalisApp::renderKeyboardOverlay(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const KbdRowSpec* rows = kbdRowsFor(m_kbdShift, m_kbdSymbols);

    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.45f));

    const nxui::Rect card{110.f, 374.f, 1060.f, 332.f};
    draw::drawShadow(ren, card, 26.f, 0.34f);
    ren.drawRoundedRect(card, pal.cardBg, 26.f);
    ren.drawRoundedRectOutline(card, pal.accentMint.withAlpha(0.7f), 26.f, 1.5f);

    // Top input preview bar + SEND button
    const nxui::Rect inp{card.x + 18.f, card.y + 14.f, card.width - 168.f, 52.f};
    ren.drawRoundedRect(inp, pal.cardSubtle, 16.f);
    ren.drawRoundedRectOutline(inp, pal.cardDivider, 16.f, 1.2f);

    const bool blink = (static_cast<int>(m_time * 2.2f) % 2) == 0;
    const float maxTextW = inp.width - 36.f;
    if (m_kbdText.empty()) {
        ren.drawText(draw::ellipsize(m_kbdPrompt, m_fonts.body, maxTextW),
                     {inp.x + 16.f, inp.center().y - 10.f}, &m_fonts.body, pal.textMuted);
    } else {
        // V1-M30: Cache visible UTF-8-aligned tail via binary search on text/font change + 2px caret rect
        const uint64_t fRev = m_fonts.body.revision();
        if (m_kbdCachedInput != m_kbdText || m_kbdCachedFontRev != fRev) {
            m_kbdCachedInput = m_kbdText;
            m_kbdCachedFontRev = fRev;
            const float fullW = m_fonts.body.measure(m_kbdText).x;
            if (fullW <= maxTextW) {
                m_kbdCachedTail = m_kbdText;
                m_kbdCachedTailW = fullW;
            } else {
                std::vector<size_t> bounds;
                size_t pos = m_kbdText.size() > 256
                    ? utf8AlignForward(m_kbdText, m_kbdText.size() - 256)
                    : 0;
                bounds.reserve(128);
                while (pos < m_kbdText.size()) {
                    bounds.push_back(pos);
                    size_t nxt = utf8NextBoundary(m_kbdText, pos);
                    if (nxt <= pos) break;
                    pos = nxt;
                }
                size_t lo = 0, hi = bounds.size();
                while (lo < hi) {
                    const size_t mid = lo + (hi - lo) / 2;
                    std::string cand = "..." + m_kbdText.substr(bounds[mid]);
                    if (m_fonts.body.measure(cand).x <= maxTextW) hi = mid;
                    else lo = mid + 1;
                }
                if (lo < bounds.size()) {
                    m_kbdCachedTail = "..." + m_kbdText.substr(bounds[lo]);
                } else {
                    m_kbdCachedTail = "...";
                }
                m_kbdCachedTailW = m_fonts.body.measure(m_kbdCachedTail).x;
            }
        }
        ren.drawText(m_kbdCachedTail, {inp.x + 16.f, inp.center().y - 10.f}, &m_fonts.body, pal.textPrimary);
        if (blink) {
            const float caretX = std::min(inp.right() - 14.f, inp.x + 16.f + m_kbdCachedTailW + 2.f);
            ren.drawRect({caretX, inp.center().y - 11.f, 2.f, 22.f}, pal.accentMint);
        }
    }

    const nxui::Rect sendBtn{inp.right() + 12.f, inp.y, 120.f, 52.f};
    const bool canSend = !m_kbdText.empty() || m_kbdAllowEmpty;
    ren.drawRoundedRect(sendBtn, canSend ? pal.accentMint : pal.cardSubtle, 16.f);
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSend,
                            {sendBtn.x + 28.f, sendBtn.center().y},
                            canSend ? nxui::Color::white() : pal.textMuted, 20.f);
    ren.drawText("Send", {sendBtn.x + 48.f, sendBtn.center().y - 10.f}, &m_fonts.body,
                 canSend ? nxui::Color::white() : pal.textMuted);

    // 4 Rows of crisp rounded Chrysalis keys
    const float innerX = card.x + 18.f;
    const float innerW = card.width - 36.f;
    const float gridTop = card.y + 80.f;
    const float rowH = 52.f;
    const float gap = 8.f;

    for (int r = 0; r < 4; ++r) {
        const float y = gridTop + r * (rowH + gap);
        if (r < 3) {
            const float kw = (innerW - 9.f * gap) / 10.f;
            for (int c = 0; c < 10; ++c) {
                const nxui::Rect kr{innerX + c * (kw + gap), y, kw, rowH};
                const bool sel = (m_kbdRow == r && m_kbdCol == c);
                const std::string lbl = rows[r].keys[c];
                const bool special = (lbl == "SHF" || lbl == "ABC");
                nxui::Color bg = sel ? pal.accentMint
                               : (special && m_kbdShift) ? pal.accentMint.withAlpha(0.28f)
                               : pal.cardSubtle;
                ren.drawRoundedRect(kr, bg, 13.f);
                if (sel) ren.drawRoundedRectOutline(kr, nxui::Color::white().withAlpha(0.9f), 13.f, 2.f);
                nxui::Vec2 sz = m_fonts.body.measure(lbl);
                ren.drawText(lbl, {kr.center().x - sz.x * 0.5f, kr.center().y - sz.y * 0.5f - 1.f},
                             &m_fonts.body, sel ? nxui::Color::white() : pal.textPrimary);
            }
        } else {
            static constexpr float kFrac[4] = {0.16f, 0.46f, 0.18f, 0.20f};
            float x = innerX;
            for (int c = 0; c < 4; ++c) {
                const float kw = innerW * kFrac[c] - (c < 3 ? gap : 0.f);
                const nxui::Rect kr{x, y, kw, rowH};
                const bool sel = (m_kbdRow == 3 && m_kbdCol == c);
                const std::string lbl = rows[3].keys[c];
                nxui::Color bg = sel ? pal.accentMint
                               : (c == 3 && canSend) ? pal.accentMint.withAlpha(0.26f)
                               : pal.cardSubtle;
                ren.drawRoundedRect(kr, bg, 13.f);
                if (sel) ren.drawRoundedRectOutline(kr, nxui::Color::white().withAlpha(0.9f), 13.f, 2.f);
                nxui::Vec2 sz = m_fonts.body.measure(lbl);
                ren.drawText(lbl, {kr.center().x - sz.x * 0.5f, kr.center().y - sz.y * 0.5f - 1.f},
                             &m_fonts.body, sel ? nxui::Color::white() : pal.textPrimary);
                x += kw + gap;
            }
        }
    }

    ren.drawText("A: Type   •   X: Backspace   •   Y: Space   •   L: Shift   •   +: Send   •   B: Cancel",
                 {card.x + 26.f, card.bottom() - 19.f}, &m_fonts.micro, pal.textMuted);
}

// ─────────────────────────────────────────────────────────────────────────────
// Render: Live Incoming Discord DM / Mention Alert Banner right on HOME!
// ─────────────────────────────────────────────────────────────────────────────

void ChrysalisApp::renderDiscordAlertBanner(nxui::Renderer& ren) {
    const auto& pal = m_theme.palette();
    const float alpha = std::clamp(m_discordAlertTimer * 2.2f, 0.f, 1.f);
    const float slide = std::clamp((6.5f - m_discordAlertTimer) * 6.5f, 0.f, 1.f);

    const float w = 470.f, h = 64.f;
    const nxui::Rect r{(kScreenW - w) * 0.5f, 16.f + 56.f * slide, w, h};
    m_discordAlertRect = r;

    draw::drawShadow(ren, r, 22.f, 0.28f * alpha);
    ren.drawRoundedRect(r, pal.cardBg.withAlpha(0.96f * alpha), 22.f);
    ren.drawRoundedRectOutline(r, nxui::Color(0x5865F2FFu).withAlpha(0.85f * alpha), 22.f, 1.8f);

    const bool pinLocked = m_cfg.hasDiscordPinLock();
    const nxui::Rect av{r.x + 12.f, r.center().y - 21.f, 42.f, 42.f};
    if (!pinLocked) {
        if (const auto* tex = m_social.getAvatarTexture(m_discordAlert.avatarUrl)) {
            draw::drawTextureCoverRounded(ren, tex, av, 21.f);
        } else {
            ren.drawCircle(av.center(), 21.f, nxui::Color(0x5865F2FFu).withAlpha(alpha));
            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kChat, av.center(),
                                    nxui::Color::white().withAlpha(alpha), 20.f);
        }
    } else {
        ren.drawCircle(av.center(), 21.f, nxui::Color(0x5865F2FFu).withAlpha(alpha));
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kLock, av.center(),
                                nxui::Color::white().withAlpha(alpha), 20.f);
    }

    const std::string alertTitle = pinLocked ? "Discord (Locked)" : m_discordAlert.title;
    const std::string alertBody  = pinLocked ? "New message — press L and enter PIN" : m_discordAlert.text;
    ren.drawText(draw::ellipsize(alertTitle, m_fonts.small, w - 156.f),
                 {av.right() + 12.f, r.y + 11.f}, &m_fonts.small, pal.textPrimary.withAlpha(alpha));
    ren.drawText(draw::ellipsize(alertBody, m_fonts.small, w - 156.f),
                 {av.right() + 12.f, r.y + 33.f}, &m_fonts.small, pal.textSecondary.withAlpha(alpha));

    const nxui::Rect replyPill{r.right() - 88.f, r.center().y - 15.f, 76.f, 30.f};
    ren.drawRoundedRect(replyPill, pal.badgeTrophy.withAlpha(0.92f * alpha), 15.f);
    ren.drawText(pinLocked ? "L Unlock" : "L Reply", {replyPill.x + (pinLocked ? 8.f : 12.f), replyPill.center().y - 8.5f},
                 &m_fonts.micro, nxui::Color::white().withAlpha(alpha));
}

// ─────────────────────────────────────────────────────────────────────────────
// Render: [L] Chrysalis Social & Live Discord Drawer (exact discord_social.png!)
// ─────────────────────────────────────────────────────────────────────────────

void ChrysalisApp::renderSocialDrawer(nxui::Renderer& ren) {
    refreshSocialCaches();
    const auto& pal = m_theme.palette();
    const auto st = m_discord.state();
    const bool dcReady = (st == DiscordService::State::Ready);

    ren.drawRect({0.f, 0.f, kScreenW, kScreenH}, nxui::Color(0.f, 0.f, 0.f, 0.48f * m_socialSlide));

    const float panelW = 466.f;
    const float panelX = -panelW + (panelW + 16.f) * m_socialSlide;
    const nxui::Rect panel{panelX, 14.f, panelW, kScreenH - 28.f};

    draw::drawShadow(ren, panel, 28.f, 0.30f);
    ren.drawRoundedRect(panel, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(panel,
        (m_chatOpen && m_socialFocus == 0) ? pal.accentMint.withAlpha(0.8f) : pal.surfacePillBorder,
        28.f, 1.4f);

    // 1. Top Header Row: [L] + Your Real Discord Avatar + Purple Friends + Orange Messages (exact discord_social.png!)
    float hx = panel.x + 20.f;
    const float hy = panel.y + 38.f;
    hx += draw::drawButtonChip(ren, hx, hy, "L", pal, m_fonts) + 12.f;

    const nxui::Rect myAv{hx, hy - 22.f, 44.f, 44.f};
    ren.drawCircle(myAv.center(), 24.f, dcReady ? nxui::Color(0x5865F2CCu) : pal.accentMint.withAlpha(0.8f));
    const nxui::Texture* myTex = (dcReady && !m_cachedDcAvatarUrl.empty())
                                     ? m_social.getAvatarTexture(m_cachedDcAvatarUrl) : nullptr;
    if (!myTex) myTex = m_sys.profileAvatar();
    if (myTex && myTex->valid()) {
        draw::drawTextureCoverRounded(ren, myTex, myAv, 22.f);
    } else {
        ren.drawCircle(myAv.center(), 22.f, pal.accentMint);
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPerson, myAv.center(), nxui::Color::white(), 24.f);
    }
    if (dcReady) {
        ren.drawCircle({myAv.right() - 5.f, myAv.bottom() - 5.f}, 7.f, pal.cardBg);
        ren.drawCircle({myAv.right() - 5.f, myAv.bottom() - 5.f}, 5.f, statusColor(m_cachedDcMyStatus, pal));
    }
    hx += 56.f;

    const int onlineCnt = dcReady ? m_cachedDcFriends : m_cachedSocialSnap.onlineCount;
    const int unreadCnt = dcReady ? m_cachedDcUnread : 0;

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kGroup, {hx + 10.f, hy},
                            nxui::Color(0x7A68F8FFu), 21.f);
    hx += 26.f;
    std::string onStr = std::to_string(onlineCnt);
    ren.drawText(onStr, {hx, hy - 11.f}, &m_fonts.heading, nxui::Color(0x7A68F8FFu));
    hx += m_fonts.heading.measure(onStr).x + 18.f;

    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kChat, {hx + 10.f, hy},
                            pal.badgeTrophy, 20.f);
    hx += 26.f;
    ren.drawText(std::to_string(unreadCnt), {hx, hy - 11.f}, &m_fonts.heading, pal.badgeTrophy);

    // Interactive Switch Main Profile Pill (top-right of [L] header — press [-] or tap!)
    {
        const std::string swName = draw::ellipsize(m_sys.profileName(), m_fonts.small, 94.f);
        const nxui::Vec2 nsz = m_fonts.small.measure(swName);
        const float pillW = std::clamp(nsz.x + 76.f, 124.f, 178.f);
        const nxui::Rect pill{panel.right() - pillW - 18.f, hy - 18.f, pillW, 36.f};
        m_socialSwitchUserRect = pill;
        ren.drawRoundedRect(pill, pal.cardSubtle, 18.f);
        ren.drawRoundedRectOutline(pill, pal.accentMint.withAlpha(0.55f), 18.f, 1.2f);

        const nxui::Rect swAv{pill.x + 4.f, pill.center().y - 14.f, 28.f, 28.f};
        if (const auto* avTex = m_sys.profileAvatar(); avTex && avTex->valid()) {
            draw::drawTextureCoverRounded(ren, avTex, swAv, 14.f);
        } else {
            ren.drawCircle(swAv.center(), 14.f, pal.accentMint);
            draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kPerson, swAv.center(), nxui::Color::white(), 16.f);
        }
        ren.drawText(swName, {swAv.right() + 7.f, pill.center().y - nsz.y * 0.5f - 0.5f},
                     &m_fonts.small, pal.textPrimary);

        // Compact [-] button hint circle on right of pill
        const nxui::Rect minusChip{pill.right() - 26.f, pill.center().y - 10.f, 20.f, 20.f};
        ren.drawCircle(minusChip.center(), 10.f, pal.accentMint.withAlpha(0.22f));
        nxui::Vec2 msz = m_fonts.micro.measure("-");
        ren.drawText("-", {minusChip.center().x - msz.x * 0.5f, minusChip.center().y - msz.y * 0.5f - 0.5f},
                     &m_fonts.micro, pal.accentMint);
    }

    // 2. Active Friends Circular Avatar Strip with Mini Game Icon Badges (uses cached list + cached library matches!)
    const auto& friendsList = m_cachedSocialFriends;
    float avX = panel.x + 22.f;
    const float avY = panel.y + 74.f;
    int shownAv = 0;
    for (size_t fi = 0; fi < friendsList.size(); ++fi) {
        const auto& f = friendsList[fi];
        if (shownAv >= 6) break;
        const bool active = (f.status == "online" || f.status == "idle" || f.status == "dnd" || !f.activity.empty());
        if (!active && shownAv >= 3) break;
        const nxui::Rect cr{avX, avY, 54.f, 54.f};
        draw::drawShadow(ren, cr, 27.f, 0.14f);
        ren.drawCircle(cr.center(), 27.f, pal.cardSubtle);
        if (const auto* tex = m_social.getAvatarTexture(f.avatarUrl)) {
            draw::drawTextureCoverRounded(ren, tex, cr, 27.f);
        } else {
            ren.drawCircle(cr.center(), 26.f, nxui::Color(0x5865F2FFu));
            std::string init = utf8Initial(f.name);
            nxui::Vec2 isz = m_fonts.heading.measure(init);
            ren.drawText(init, {cr.center().x - isz.x * 0.5f, cr.center().y - isz.y * 0.5f},
                         &m_fonts.heading, nxui::Color::white());
        }
        const LibraryEntry* playingEnt = (fi < m_cachedFriendPlayingEnt.size()) ? m_cachedFriendPlayingEnt[fi] : nullptr;
        if (playingEnt && playingEnt->iconTex && playingEnt->iconTex->valid()) {
            const nxui::Rect mini{cr.right() - 22.f, cr.bottom() - 22.f, 24.f, 24.f};
            ren.drawRoundedRect(mini.expanded(2.f), pal.cardBg, 7.f);
            draw::drawTextureCoverRounded(ren, playingEnt->iconTex.get(), mini, 5.f);
        } else {
            ren.drawCircle({cr.right() - 8.f, cr.bottom() - 8.f}, 9.f, pal.cardBg);
            ren.drawCircle({cr.right() - 8.f, cr.bottom() - 8.f}, 6.5f, statusColor(f.status, pal));
        }
        avX += 68.f;
        ++shownAv;
    }

    // 3. Chrysalis Pill Service Switcher Bar + Right Circular [Y] Account/QR Button (exact discord_social.png!)
    const float barY = (shownAv > 0) ? (panel.y + 142.f) : (panel.y + 84.f);
    const nxui::Rect tabBar{panel.x + 18.f, barY, panel.width - 88.f, 44.f};
    ren.drawRoundedRect(tabBar, pal.cardSubtle, 22.f);

    const float tabW = (tabBar.width - 12.f) / 3.f;
    static constexpr const char* kTabLabels[3] = {"Friends", "Servers", "RA"};
    static constexpr uint32_t kTabGlyphs[3] = {draw::icon::kHeadset, draw::icon::kForum, draw::icon::kTrophy};
    for (int t = 0; t < 3; ++t) {
        const nxui::Rect tr{tabBar.x + 6.f + t * tabW, tabBar.y + 5.f, tabW - 3.f, 34.f};
        const bool act = (m_socialTab == t);
        if (act) {
            draw::drawShadow(ren, tr, 17.f, 0.14f);
            ren.drawRoundedRect(tr, pal.isDark ? nxui::Color(0x2E333EFFu) : nxui::Color::white(), 17.f);
        }
        const nxui::Color gc = act
            ? (t == 0 ? nxui::Color(0x5865F2FFu) : (t == 1 ? pal.accentMint : pal.badgeTrophy))
            : pal.textMuted;
        draw::drawGlyphCentered(ren, m_fonts.icons, kTabGlyphs[t], {tr.x + 21.f, tr.center().y}, gc, 18.f);
        ren.drawText(kTabLabels[t], {tr.x + 36.f, tr.center().y - 8.5f}, &m_fonts.small,
                     act ? pal.textPrimary : pal.textSecondary);
    }

    // Circular [Y] Account / QR button right beside the pill bar!
    const nxui::Rect accBtn{tabBar.right() + 10.f, barY, 44.f, 44.f};
    ren.drawCircle(accBtn.center(), 22.f, m_socialQrModal ? pal.accentMint : pal.cardSubtle);
    draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kSettings, accBtn.center(),
                            m_socialQrModal ? nxui::Color::white() : pal.textPrimary, 21.f);

    // 4. Main Content Area (Account/QR Modal OR Friends/Servers/RA List!)
    const float listTop = tabBar.bottom() + 14.f;
    const float listBottom = panel.bottom() - 40.f;
    const nxui::Rect listBox{panel.x + 18.f, listTop, panel.width - 36.f, listBottom - listTop};
    ren.drawRoundedRect(listBox, pal.isDark ? nxui::Color(0x1B1E24FFu) : nxui::Color(0xF5F7FAFFu), 20.f);
    ren.drawRoundedRectOutline(listBox, pal.cardDivider, 20.f, 1.f);

    m_socialQrAccCount = 0;
    for (int i = 0; i < 4; ++i) { m_socialQrAccRects[i] = {}; m_socialQrAccIndices[i] = -1; }
    m_socialQrAddBtnRect = {};
    m_socialQrTokenBtnRect = {};
    m_socialQrReconnectRect = {};
    m_socialQrSignOutRect = {};
    m_socialQrBackBtnRect = {};
    m_socialAuthCtaRect = {};
    m_socialAuthTokenRect = {};

    if (m_socialQrModal || (m_socialTab != 2 && st == DiscordService::State::QrLogin)) {
        // Cached QR Code Sign-In + Multi-Account Switcher + Token Login!
        ren.drawText("Discord Accounts & Login", {listBox.x + 20.f, listBox.y + 16.f},
                     &m_fonts.heading, pal.textPrimary);
        const std::string qrUrl = m_discord.qrUrl();
        if (st == DiscordService::State::QrLogin && !qrUrl.empty()) {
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
            const int sz = m_cachedQrSize;
            const float box = 216.f;
            const nxui::Rect qrCard{listBox.center().x - (box + 20.f) * 0.5f, listBox.y + 58.f, box + 20.f, box + 20.f};
            ren.drawRoundedRect(qrCard, nxui::Color::white(), 18.f);
            if (sz > 0) {
                const float cell = box / static_cast<float>(sz);
                const float ox = qrCard.x + 10.f, oy = qrCard.y + 10.f;
                for (int y = 0; y < sz; ++y) {
                    for (int x = 0; x < sz; ++x) {
                        if (m_cachedQrModules[static_cast<size_t>(y * sz + x)]) {
                            ren.drawRect({ox + x * cell, oy + y * cell, cell + 0.35f, cell + 0.35f},
                                         nxui::Color(0x14171CFFu));
                        }
                    }
                }
            } else {
                const std::string errTxt = "QR unavailable — press X for token";
                nxui::Vec2 esz = m_fonts.micro.measure(errTxt);
                ren.drawText(errTxt, {qrCard.center().x - esz.x * 0.5f, qrCard.center().y - esz.y * 0.5f},
                             &m_fonts.micro, nxui::Color(0x20242CFFu));
            }
            std::string rawQst = m_discord.qrStatus().empty() ? "Scan with Discord Mobile App" : m_discord.qrStatus();
            const std::string& qst = draw::ellipsize(rawQst, m_fonts.small, listBox.width - 32.f);
            nxui::Vec2 qsz = m_fonts.small.measure(qst);
            ren.drawText(qst, {listBox.center().x - qsz.x * 0.5f, qrCard.bottom() + 16.f},
                         &m_fonts.small, pal.accentMint);

            const nxui::Rect btnCancel{listBox.x + 20.f, listBox.bottom() - 50.f, listBox.width - 40.f, 38.f};
            m_socialQrBackBtnRect = btnCancel;
            ren.drawRoundedRect(btnCancel, pal.cardSubtle, 15.f);
            ren.drawRoundedRectOutline(btnCancel, pal.cardDivider, 15.f, 1.f);
            const std::string cancelLbl = "B: Cancel QR   •   X: Token Login";
            nxui::Vec2 csz = m_fonts.micro.measure(cancelLbl);
            ren.drawText(cancelLbl, {btnCancel.center().x - csz.x * 0.5f, btnCancel.center().y - csz.y * 0.5f},
                         &m_fonts.micro, pal.textSecondary);
        } else {
            const auto& accs = m_discord.accounts();
            const int accN = static_cast<int>(accs.size());
            float ty = listBox.y + 54.f;
            if (accN > 0) {
                ren.drawText("Saved Accounts (Up/Down + A to Switch):",
                             {listBox.x + 20.f, ty}, &m_fonts.micro, pal.textMuted);
                ty += 22.f;
                const int maxShow = std::min(accN, 4);
                const int startAcc = std::clamp(m_socialAccCursor - maxShow + 1, 0, std::max(0, accN - maxShow));
                m_socialQrAccCount = maxShow;
                for (int row = 0; row < maxShow; ++row) {
                    const int i = startAcc + row;
                    const auto& a = accs[i];
                    const bool curAcc = (a.id == m_discord.currentAccount());
                    const bool selAcc = (i == m_socialAccCursor);
                    const nxui::Rect ar{listBox.x + 16.f, ty, listBox.width - 32.f, 44.f};
                    m_socialQrAccRects[row] = ar;
                    m_socialQrAccIndices[row] = i;
                    ren.drawRoundedRect(ar, selAcc ? pal.accentMint.withAlpha(0.20f) : pal.cardSubtle, 14.f);
                    if (selAcc) ren.drawRoundedRectOutline(ar, pal.accentMint, 14.f, 1.5f);
                    const nxui::Rect aav{ar.x + 8.f, ar.center().y - 14.f, 28.f, 28.f};
                    if (const auto* tex = m_social.getAvatarTexture(a.avatarUrl())) {
                        draw::drawTextureCoverRounded(ren, tex, aav, 14.f);
                    } else {
                        ren.drawCircle(aav.center(), 14.f, nxui::Color(0x5865F2FFu));
                    }
                    ren.drawText(draw::ellipsize(a.name(), m_fonts.small, ar.width - 120.f),
                                 {aav.right() + 10.f, ar.center().y - 8.f}, &m_fonts.small, pal.textPrimary);
                    if (curAcc) {
                        ren.drawText("ACTIVE", {ar.right() - 56.f, ar.center().y - 6.5f},
                                     &m_fonts.micro, pal.accentMint);
                    }
                    ty += 50.f;
                }
            } else {
                ren.drawText("Not signed in to Discord", {listBox.x + 20.f, ty + 10.f}, &m_fonts.body, pal.textPrimary);
                ty += 42.f;
            }

            if (!m_alertHistory.empty() && ty < listBox.bottom() - 180.f) {
                ren.drawText("Recent Notifications:", {listBox.x + 20.f, ty + 6.f}, &m_fonts.micro, pal.textMuted);
                ty += 24.f;
                int shownH = 0;
                for (const auto& al : m_alertHistory) {
                    if (shownH >= 2 || ty > listBox.bottom() - 154.f) break;
                    std::string line = al.title + ": " + al.text;
                    ren.drawText(draw::ellipsize(line, m_fonts.micro, listBox.width - 40.f),
                                 {listBox.x + 20.f, ty}, &m_fonts.micro, pal.textSecondary);
                    ty += 18.f;
                    ++shownH;
                }
            }

            const nxui::Rect btnQr{listBox.x + 20.f, listBox.bottom() - 142.f, listBox.width - 40.f, 40.f};
            m_socialQrAddBtnRect = btnQr;
            ren.drawRoundedRect(btnQr, nxui::Color(0x5865F2FFu), 15.f);
            ren.drawText("Y / A: Add Account via QR Code",
                         {btnQr.x + 20.f, btnQr.center().y - 8.f}, &m_fonts.small, nxui::Color::white());

            const nxui::Rect btnTok{listBox.x + 20.f, listBox.bottom() - 94.f, listBox.width - 40.f, 38.f};
            m_socialQrTokenBtnRect = btnTok;
            ren.drawRoundedRect(btnTok, pal.accentMint.withAlpha(0.18f), 15.f);
            ren.drawRoundedRectOutline(btnTok, pal.accentMint.withAlpha(0.75f), 15.f, 1.2f);
            ren.drawText("X: Sign In with User Token",
                         {btnTok.x + 20.f, btnTok.center().y - 8.f}, &m_fonts.small, pal.textPrimary);

            const float segY = listBox.bottom() - 48.f;
            const float segW = (listBox.width - 40.f - 12.f) / 3.f;
            m_socialQrReconnectRect = {listBox.x + 20.f, segY, segW, 36.f};
            m_socialQrSignOutRect   = {m_socialQrReconnectRect.right() + 6.f, segY, segW, 36.f};
            m_socialQrBackBtnRect   = {m_socialQrSignOutRect.right() + 6.f, segY, segW, 36.f};
            auto drawMiniBtn = [&](const nxui::Rect& r, const char* lbl) {
                ren.drawRoundedRect(r, pal.cardSubtle, 12.f);
                nxui::Vec2 sz = m_fonts.micro.measure(lbl);
                ren.drawText(lbl, {r.center().x - sz.x * 0.5f, r.center().y - sz.y * 0.5f},
                             &m_fonts.micro, pal.textSecondary);
            };
            drawMiniBtn(m_socialQrReconnectRect, "R: Reconnect");
            drawMiniBtn(m_socialQrSignOutRect, "-: Sign Out");
            drawMiniBtn(m_socialQrBackBtnRect, "B: Back");
        }
    } else if (m_socialTab != 2 && !dcReady) {
        // Connecting / Signed Out / Failed state
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kHeadset,
                                {listBox.center().x, listBox.center().y - 54.f},
                                nxui::Color(0x5865F2FFu), 44.f);
        std::string title = (st == DiscordService::State::Connecting) ? "Connecting to Discord..."
                          : (st == DiscordService::State::TokenLogin) ? "Verifying Discord Token..."
                          : (st == DiscordService::State::Failed)     ? "Discord Connection Error"
                                                                      : "Sign In to Discord";
        nxui::Vec2 tsz = m_fonts.heading.measure(title);
        ren.drawText(title, {listBox.center().x - tsz.x * 0.5f, listBox.center().y - 10.f},
                     &m_fonts.heading, pal.textPrimary);

        std::string desc = (st == DiscordService::State::Connecting || st == DiscordService::State::TokenLogin)
            ? "Loading your live Friends, DMs, and Servers..."
            : !m_discord.error().empty()
                ? m_discord.error()
                : "Press A to scan a Discord QR code with your phone (or press X to paste a session token).";
        auto lines = draw::wrapLines(desc, m_fonts.small, listBox.width - 44.f, 4);
        float ly = listBox.center().y + 24.f;
        for (const auto& ln : lines) {
            nxui::Vec2 lsz = m_fonts.small.measure(ln);
            ren.drawText(ln, {listBox.center().x - lsz.x * 0.5f, ly}, &m_fonts.small, pal.textSecondary);
            ly += 21.f;
        }
        if (st != DiscordService::State::Connecting && st != DiscordService::State::TokenLogin) {
            const nxui::Rect cta{listBox.center().x - 120.f, ly + 14.f, 240.f, 40.f};
            m_socialAuthCtaRect = cta;
            ren.drawRoundedRect(cta, nxui::Color(0x5865F2FFu), 20.f);
            std::string ctaLbl = (st == DiscordService::State::Failed) ? "A: Retry / Y: QR" : "A: Sign In with QR";
            nxui::Vec2 csz = m_fonts.small.measure(ctaLbl);
            ren.drawText(ctaLbl, {cta.center().x - csz.x * 0.5f, cta.center().y - csz.y * 0.5f},
                         &m_fonts.small, nxui::Color::white());

            const nxui::Rect tokBtn{listBox.center().x - 120.f, cta.bottom() + 10.f, 240.f, 36.f};
            m_socialAuthTokenRect = tokBtn;
            ren.drawRoundedRect(tokBtn, pal.accentMint.withAlpha(0.18f), 18.f);
            ren.drawRoundedRectOutline(tokBtn, pal.accentMint.withAlpha(0.75f), 18.f, 1.2f);
            const char* tokLbl = "X: Sign In with Token";
            nxui::Vec2 tks = m_fonts.small.measure(tokLbl);
            ren.drawText(tokLbl, {tokBtn.center().x - tks.x * 0.5f, tokBtn.center().y - tks.y * 0.5f},
                         &m_fonts.small, pal.textPrimary);
        }
    } else if (m_socialTab == 0) {
        // TAB 0: Live Discord Friends & DMs (exact discord_social.png card list!)
        ren.pushClipRect(listBox);
        constexpr float rowH = 68.f;
        const int maxVis = std::max(1, static_cast<int>(listBox.height / rowH));
        const int startIdx = std::clamp(m_socialCursor - maxVis + 2, 0,
                                        std::max(0, static_cast<int>(friendsList.size()) - maxVis));
        for (int i = 0; i < maxVis + 1; ++i) {
            int idx = startIdx + i;
            if (idx >= static_cast<int>(friendsList.size())) break;
            const auto& f = friendsList[idx];
            const nxui::Rect row{listBox.x + 8.f, listBox.y + 6.f + i * rowH, listBox.width - 16.f, rowH - 6.f};
            const bool sel = (idx == m_socialCursor && m_socialFocus == 0);
            const bool activeChat = (m_chatOpen && f.channelId != 0 && f.channelId == m_activeChannelId);
            const bool playing = !f.activity.empty();
            const bool isGame  = playing && f.activityIsGame;

            if (sel) {
                ren.drawRoundedRect(row, pal.accentMint.withAlpha(0.18f), 14.f);
                ren.drawRoundedRectOutline(row, pal.accentMint, 14.f, 1.6f);
            } else if (activeChat) {
                ren.drawRoundedRect(row, nxui::Color(0x5865F228u), 14.f);
                ren.drawRoundedRectOutline(row, nxui::Color(0x5865F299u), 14.f, 1.2f);
            } else if (isGame) {
                // Soft Chrysalis tinted banner behind friends playing a game (matching discord_social.png!)
                ren.drawGradientRect(row, pal.accentMint.withAlpha(0.08f), nxui::Color(0x5865F21Cu));
            }

            const nxui::Rect av{row.x + 10.f, row.center().y - 22.f, 44.f, 44.f};
            if (const auto* tex = m_social.getAvatarTexture(f.avatarUrl)) {
                draw::drawTextureCoverRounded(ren, tex, av, 22.f);
            } else {
                ren.drawCircle(av.center(), 22.f, nxui::Color(0x5865F2FFu));
                std::string init = utf8Initial(f.name);
                nxui::Vec2 isz = m_fonts.body.measure(init);
                ren.drawText(init, {av.center().x - isz.x * 0.5f, av.center().y - isz.y * 0.5f},
                             &m_fonts.body, nxui::Color::white());
            }
            ren.drawCircle({av.right() - 6.f, av.bottom() - 6.f}, 7.5f, pal.cardBg);
            ren.drawCircle({av.right() - 6.f, av.bottom() - 6.f}, 5.5f, statusColor(f.status, pal));

            ren.drawText(draw::ellipsize(f.name, m_fonts.body, row.width - 118.f),
                         {av.right() + 12.f, row.y + 9.f}, &m_fonts.body, pal.textPrimary);

            std::string sub;
            if (playing) sub = f.activity;
            else if (f.members > 0) sub = std::to_string(f.members) + " members";
            else if (f.status == "online") sub = "Online";
            else if (f.status == "idle")   sub = "Away";
            else if (f.status == "dnd")    sub = "Do Not Disturb";
            else sub = "Offline";

            float subX = av.right() + 12.f;
            if (isGame) {
                draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kGamepad,
                                        {subX + 7.f, row.y + 42.f}, pal.accentMint, 15.f);
                subX += 18.f;
            }
            ren.drawText(draw::ellipsize(sub, m_fonts.small, row.width - (subX - row.x) - 44.f),
                         {subX, row.y + 33.f}, &m_fonts.small,
                         isGame ? pal.accentMint : (playing ? pal.textPrimary : pal.textSecondary));

            // Warm orange unread message badge (exact discord_social.png!)
            if (f.unread || f.mentions > 0) {
                const nxui::Rect b{row.right() - 36.f, row.center().y - 13.f, 26.f, 26.f};
                ren.drawRoundedRect(b, pal.badgeTrophy, 8.f);
                std::string mstr = f.mentions > 0 ? std::to_string(f.mentions) : "!";
                nxui::Vec2 msz = m_fonts.micro.measure(mstr);
                ren.drawText(mstr, {b.center().x - msz.x * 0.5f, b.center().y - msz.y * 0.5f - 0.5f},
                             &m_fonts.micro, nxui::Color::white());
            }
            if (i + 1 < maxVis && idx + 1 < static_cast<int>(friendsList.size())) {
                ren.drawRect({listBox.x + 18.f, row.bottom() + 2.f, listBox.width - 36.f, 1.f}, pal.cardDivider);
            }
        }
        ren.popClipRect();
    } else if (m_socialTab == 1) {
        // TAB 1: Discord Servers -> Channels (uses cached vectors!)
        ren.pushClipRect(listBox);
        if (m_selectedGuildId == 0) {
            const auto& svs = m_cachedSocialServers;
            constexpr float rowH = 58.f;
            const int maxVis = std::max(1, static_cast<int>(listBox.height / rowH));
            const int startIdx = std::clamp(m_socialCursor - maxVis + 2, 0,
                                            std::max(0, static_cast<int>(svs.size()) - maxVis));
            for (int i = 0; i < maxVis + 1; ++i) {
                int idx = startIdx + i;
                if (idx >= static_cast<int>(svs.size())) break;
                const auto& sv = svs[idx];
                const nxui::Rect row{listBox.x + 8.f, listBox.y + 6.f + i * rowH, listBox.width - 16.f, rowH - 6.f};
                const bool sel = (idx == m_socialCursor && m_socialFocus == 0);
                if (sel) {
                    ren.drawRoundedRect(row, pal.accentMint.withAlpha(0.18f), 14.f);
                    ren.drawRoundedRectOutline(row, pal.accentMint, 14.f, 1.5f);
                }
                const nxui::Rect ic{row.x + 10.f, row.center().y - 19.f, 38.f, 38.f};
                if (const auto* tex = m_social.getAvatarTexture(sv.iconUrl)) {
                    draw::drawTextureCoverRounded(ren, tex, ic, 12.f);
                } else {
                    ren.drawRoundedRect(ic, nxui::Color(0x5865F2FFu), 12.f);
                    nxui::Vec2 isz = m_fonts.small.measure(sv.initials);
                    ren.drawText(sv.initials, {ic.center().x - isz.x * 0.5f, ic.center().y - isz.y * 0.5f},
                                 &m_fonts.small, nxui::Color::white());
                }
                ren.drawText(draw::ellipsize(sv.name, m_fonts.body, row.width - 96.f),
                             {ic.right() + 12.f, row.center().y - 10.f}, &m_fonts.body, pal.textPrimary);
                if (sv.unread || sv.mentions > 0) {
                    ren.drawCircle({row.right() - 20.f, row.center().y}, 6.f, pal.badgeTrophy);
                }
            }
        } else {
            // Server Header + Text Channels
            const nxui::Rect hdr{listBox.x + 10.f, listBox.y + 8.f, listBox.width - 20.f, 36.f};
            ren.drawRoundedRect(hdr, pal.cardSubtle, 12.f);
            ren.drawText("B: Servers  •  " + draw::ellipsize(m_selectedGuildName, m_fonts.small, hdr.width - 110.f),
                         {hdr.x + 12.f, hdr.center().y - 8.5f}, &m_fonts.small, pal.accentMint);

            const auto& chs = m_cachedSocialChannels;
            constexpr float rowH = 42.f;
            const float bodyTop = hdr.bottom() + 6.f;
            const int maxVis = std::max(1, static_cast<int>((listBox.bottom() - bodyTop) / rowH));
            const int startIdx = std::clamp(m_socialCursor - maxVis + 2, 0,
                                            std::max(0, static_cast<int>(chs.size()) - maxVis));
            for (int i = 0; i < maxVis + 1; ++i) {
                int idx = startIdx + i;
                if (idx >= static_cast<int>(chs.size())) break;
                const auto& ch = chs[idx];
                const nxui::Rect row{listBox.x + 8.f, bodyTop + i * rowH, listBox.width - 16.f, rowH - 4.f};
                const bool sel = (idx == m_socialCursor && m_socialFocus == 0);
                if (ch.category) {
                    ren.drawText(draw::ellipsize(ch.name, m_fonts.micro, row.width - 16.f),
                                 {row.x + 12.f, row.center().y - 6.f}, &m_fonts.micro, pal.textMuted);
                    continue;
                }
                if (sel) {
                    ren.drawRoundedRect(row, pal.accentMint.withAlpha(0.18f), 11.f);
                    ren.drawRoundedRectOutline(row, pal.accentMint, 11.f, 1.4f);
                }
                std::string label = (ch.voice ? "[Voice] " : "# ") + ch.name;
                ren.drawText(draw::ellipsize(label, m_fonts.small, row.width - 42.f),
                             {row.x + 14.f, row.center().y - 8.5f}, &m_fonts.small,
                             ch.unread ? pal.textPrimary : pal.textSecondary);
                if (ch.unread || ch.mentions > 0) {
                    ren.drawCircle({row.right() - 16.f, row.center().y}, 5.f, pal.badgeTrophy);
                }
            }
        }
        ren.popClipRect();
    } else {
        // TAB 2: RetroAchievements Friends (uses cached snapshot — zero per-frame deep copy!)
        const auto& snap = m_cachedSocialSnap;
        if (snap.raFriends.empty()) {
            ren.drawText("Follow players on RetroAchievements.org!",
                         {listBox.x + 28.f, listBox.center().y - 10.f}, &m_fonts.small, pal.textSecondary);
        } else {
            ren.pushClipRect(listBox);
            constexpr float rowH = 64.f;
            const int maxVis = std::max(1, static_cast<int>(listBox.height / rowH));
            const int startIdx = std::clamp(m_socialCursor - maxVis + 2, 0,
                                            std::max(0, static_cast<int>(snap.raFriends.size()) - maxVis));
            for (int i = 0; i < maxVis + 1; ++i) {
                int idx = startIdx + i;
                if (idx >= static_cast<int>(snap.raFriends.size())) break;
                const auto& f = snap.raFriends[idx];
                const nxui::Rect row{listBox.x + 8.f, listBox.y + 6.f + i * rowH, listBox.width - 16.f, rowH - 6.f};
                const bool sel = (idx == m_socialCursor && m_socialFocus == 0);
                if (sel) {
                    ren.drawRoundedRect(row, pal.accentMint.withAlpha(0.18f), 14.f);
                    ren.drawRoundedRectOutline(row, pal.accentMint, 14.f, 1.5f);
                }
                const nxui::Rect av{row.x + 10.f, row.center().y - 20.f, 40.f, 40.f};
                if (const auto* tex = m_social.getAvatarTexture(f.avatarUrl)) {
                    draw::drawTextureCoverRounded(ren, tex, av, 20.f);
                } else {
                    ren.drawCircle(av.center(), 20.f, pal.badgeTrophy);
                }
                ren.drawText(draw::ellipsize(f.name, m_fonts.body, row.width - 80.f),
                             {av.right() + 12.f, row.y + 8.f}, &m_fonts.body, pal.textPrimary);
                ren.drawText(draw::ellipsize(f.activity, m_fonts.small, row.width - 80.f),
                             {av.right() + 12.f, row.y + 32.f}, &m_fonts.small,
                             f.isPlaying ? pal.accentMint : pal.textSecondary);
            }
            ren.popClipRect();
        }
    }

    ren.drawText("A: Chat  •  ZL/ZR: Tabs  •  -: Switch User  •  Y: Discord  •  L: Close",
                 {panel.x + 18.f, panel.bottom() - 24.f}, &m_fonts.micro, pal.textMuted);

    // 5. Right-Side Floating Chrysalis Live Chat Card!
    if (m_chatSlide > 0.01f && m_activeChannelId != 0) {
        renderDiscordChatPane(ren, m_chatSlide);
    }
}

void ChrysalisApp::renderDiscordChatPane(nxui::Renderer& ren, float slide) {
    const auto& pal = m_theme.palette();
    const float w = 768.f;
    const float x = 496.f + (1.f - slide) * 160.f;
    const nxui::Rect card{x, 14.f, w, kScreenH - 28.f};

    draw::drawShadow(ren, card, 28.f, 0.30f * slide);
    ren.drawRoundedRect(card, pal.cardBg, 28.f);
    ren.drawRoundedRectOutline(card,
        (m_socialFocus == 1) ? pal.accentMint : pal.surfacePillBorder, 28.f, 1.6f);

    // Chat Header
    const nxui::Rect hdr{card.x + 18.f, card.y + 14.f, card.width - 36.f, 58.f};
    const nxui::Rect av{hdr.x + 4.f, hdr.center().y - 22.f, 44.f, 44.f};
    if (const auto* tex = m_social.getAvatarTexture(m_activeChatAvatar)) {
        draw::drawTextureCoverRounded(ren, tex, av, 22.f);
    } else {
        ren.drawCircle(av.center(), 22.f, nxui::Color(0x5865F2FFu));
        draw::drawGlyphCentered(ren, m_fonts.icons, draw::icon::kChat, av.center(), nxui::Color::white(), 20.f);
    }
    ren.drawText(draw::ellipsize(m_activeChatTitle, m_fonts.heading, hdr.width - 170.f),
                 {av.right() + 14.f, hdr.y + 5.f}, &m_fonts.heading, pal.textPrimary);
    ren.drawText(draw::ellipsize(m_activeChatSubtitle, m_fonts.small, hdr.width - 170.f),
                 {av.right() + 14.f, hdr.y + 33.f}, &m_fonts.small, pal.accentMint);

    // Back hint pill on right
    const nxui::Rect backPill{hdr.right() - 94.f, hdr.center().y - 16.f, 90.f, 32.f};
    ren.drawRoundedRect(backPill, pal.cardSubtle, 16.f);
    ren.drawText("B: Rail", {backPill.x + 22.f, backPill.center().y - 8.5f}, &m_fonts.small, pal.textSecondary);

    ren.drawRect({card.x + 20.f, hdr.bottom() + 4.f, card.width - 40.f, 1.f}, pal.cardDivider);

    // Messages Feed Area (uses cached m_cachedChatLines -> ZERO 7,200 time* IPCs/sec! + Inline Images!)
    const nxui::Rect msgArea{card.x + 18.f, hdr.bottom() + 12.f, card.width - 36.f, card.height - 166.f};
    const auto& lines = m_cachedChatLines;
    const bool loading = m_discord.loading(m_activeChannelId);

    ren.pushClipRect(msgArea);
    if (loading && lines.empty()) {
        m_chatMaxScrollLines = 0;
        ren.drawText("Loading messages...", {msgArea.center().x - 80.f, msgArea.center().y - 10.f},
                     &m_fonts.body, pal.textSecondary);
    } else if (lines.empty()) {
        m_chatMaxScrollLines = 0;
        ren.drawText("No messages yet — press A to say hi!",
                     {msgArea.center().x - 140.f, msgArea.center().y - 10.f}, &m_fonts.body, pal.textSecondary);
    } else {
        const float maxBubbleW = msgArea.width * 0.72f;
        const uint64_t chatFontRev = m_fonts.small.revision() ^ (m_fonts.micro.revision() << 1);
        if (m_cachedChatBubbles.size() != lines.size() ||
            std::abs(m_cachedChatMaxBubbleW - maxBubbleW) > 1.f ||
            m_cachedChatFontRev != chatFontRev) {
            rebuildChatBubbleLayout(maxBubbleW);
        }

        // V1-H30: Render directly from precomputed m_cachedChatBubbles (ZERO per-frame wrapLines/measure!)
        float curY = msgArea.bottom() - 8.f + static_cast<float>(m_chatScrollLines) * 28.f;
        const float totalContentH = m_cachedChatTotalH;

        for (int i = static_cast<int>(lines.size()) - 1; i >= 0; --i) {
            const auto& ln = lines[i];
            const auto& cb = m_cachedChatBubbles[static_cast<size_t>(i)];
            curY -= cb.bh;

            if (curY + cb.bh >= msgArea.y - 20.f && curY <= msgArea.bottom() + 20.f) {
                const float bx = ln.mine ? (msgArea.right() - cb.bw - 6.f) : (msgArea.x + 48.f);
                const nxui::Rect bub{bx, curY, cb.bw, cb.bh};

                if (!ln.mine) {
                    const nxui::Rect mav{msgArea.x + 4.f, curY + 4.f, 34.f, 34.f};
                    if (const auto* tex = m_social.getAvatarTexture(ln.avatarUrl)) {
                        draw::drawTextureCoverRounded(ren, tex, mav, 17.f);
                    } else {
                        ren.drawCircle(mav.center(), 17.f, nxui::Color(0x5865F2FFu));
                    }
                }

                nxui::Color bubBg = ln.mine
                    ? (ln.failed ? nxui::Color(0xE05252FFu) : pal.accentMint)
                    : (pal.isDark ? nxui::Color(0x272C37FFu) : nxui::Color(0xEFF3F8FFu));
                ren.drawRoundedRect(bub, bubBg, 16.f);

                nxui::Color nameCol = ln.mine ? nxui::Color(0xFFFFFFCCu)
                                    : (ln.color ? nxui::Color((ln.color << 8) | 0xFFu) : pal.accentMint);
                ren.drawText(draw::ellipsize(cb.hdrLine, m_fonts.micro, cb.bw - 24.f),
                             {bub.x + 14.f, bub.y + 8.f}, &m_fonts.micro, nameCol);

                float ty = bub.y + 26.f;
                const nxui::Color txtCol = ln.mine ? nxui::Color::white() : pal.textPrimary;
                for (const auto& wl : cb.wrapped) {
                    ren.drawText(wl, {bub.x + 14.f, ty}, &m_fonts.small, txtCol);
                    ty += 20.f;
                }

                // Inline Discord image / GIF preview / sticker!
                if (cb.hasMedia) {
                    const auto& md = ln.media[0];
                    const std::string& imgUrl = md.fallback.empty() ? md.url : md.fallback;
                    const nxui::Rect imgR{bub.x + 14.f, ty + 4.f, cb.mediaW, cb.mediaH};
                    if (const auto* mtex = m_social.getAvatarTexture(imgUrl, 320)) {
                        draw::drawTextureCoverRounded(ren, mtex, imgR, 12.f);
                    } else {
                        ren.drawRoundedRect(imgR, pal.cardSubtle, 12.f);
                        ren.drawText(md.animated ? "Loading GIF..." : "Loading image...",
                                     {imgR.x + 12.f, imgR.center().y - 7.f}, &m_fonts.micro, pal.textMuted);
                    }
                    if (md.animated) {
                        const nxui::Rect gBadge{imgR.x + 8.f, imgR.y + 8.f, 34.f, 18.f};
                        ren.drawRoundedRect(gBadge, nxui::Color(0x000000B0u), 6.f);
                        ren.drawText("GIF", {gBadge.x + 7.f, gBadge.y + 2.f}, &m_fonts.micro, nxui::Color::white());
                    }
                }
            }
            curY -= 10.f;
        }
        m_chatMaxScrollLines = (totalContentH > msgArea.height)
            ? (static_cast<int>((totalContentH - msgArea.height) / 28.f) + 2)
            : 0;
        if (m_chatScrollLines > m_chatMaxScrollLines) m_chatScrollLines = m_chatMaxScrollLines;
    }
    ren.popClipRect();

    // Optional 1-Tap Quick-Reply Strip right above composer
    if (m_quickReplyOpen) {
        const float qrY = card.bottom() - 134.f;
        const float qrW = (card.width - 36.f - 32.f) / 5.f;
        for (int i = 0; i < 5; ++i) {
            const nxui::Rect qr{card.x + 18.f + i * (qrW + 8.f), qrY, qrW, 40.f};
            const bool sel = (i == m_quickReplyCursor);
            ren.drawRoundedRect(qr, sel ? pal.accentMint : pal.cardSubtle, 20.f);
            if (sel) ren.drawRoundedRectOutline(qr, nxui::Color::white(), 20.f, 1.5f);
            std::string ql = draw::ellipsize(kQuickReplies[i], m_fonts.micro, qrW - 14.f);
            nxui::Vec2 qsz = m_fonts.micro.measure(ql);
            ren.drawText(ql, {qr.center().x - qsz.x * 0.5f, qr.center().y - qsz.y * 0.5f},
                         &m_fonts.micro, sel ? nxui::Color::white() : pal.textPrimary);
        }
    }

    // Bottom Message Composer Bar (respects read-only channel permissions!)
    const bool chanCanSend = m_discord.canSend(m_activeChannelId);
    const nxui::Rect comp{card.x + 18.f, card.bottom() - 80.f,
                          chanCanSend ? (card.width - 160.f) : (card.width - 36.f), 48.f};
    ren.drawRoundedRect(comp, pal.cardSubtle, 24.f);
    ren.drawRoundedRectOutline(comp,
        (chanCanSend && m_socialFocus == 1) ? pal.accentMint.withAlpha(0.75f) : pal.cardDivider, 24.f, 1.3f);
    draw::drawGlyphCentered(ren, m_fonts.icons, chanCanSend ? draw::icon::kChat : draw::icon::kLock,
                            {comp.x + 24.f, comp.center().y}, chanCanSend ? pal.accentMint : pal.textMuted, 19.f);
    if (chanCanSend) {
        ren.drawText("A: Type message to " + draw::ellipsize(m_activeChatTitle, m_fonts.small, comp.width - 190.f) + "...",
                     {comp.x + 44.f, comp.center().y - 8.5f}, &m_fonts.small, pal.textSecondary);
    } else {
        ren.drawText("Read-only channel (no permission to send messages)",
                     {comp.x + 44.f, comp.center().y - 8.5f}, &m_fonts.small, pal.textMuted);
    }

    if (chanCanSend) {
        const nxui::Rect qrBtn{comp.right() + 10.f, comp.y, 114.f, 48.f};
        ren.drawRoundedRect(qrBtn, m_quickReplyOpen ? pal.accentMint : nxui::Color(0x5865F2FFu), 24.f);
        nxui::Vec2 qrsz = m_fonts.small.measure("X: Quick");
        ren.drawText("X: Quick", {qrBtn.center().x - qrsz.x * 0.5f, qrBtn.center().y - qrsz.y * 0.5f - 0.5f},
                     &m_fonts.small, nxui::Color::white());
    }

    ren.drawText(chanCanSend
                     ? "Up/Down: Scroll   •   A: Keyboard   •   X: Quick Reply   •   B / Left: Back to Friends"
                     : "Up/Down: Scroll   •   B / Left: Back to Friends",
                 {card.x + 24.f, card.bottom() - 22.f}, &m_fonts.micro, pal.textMuted);
}

} // namespace chrysalis

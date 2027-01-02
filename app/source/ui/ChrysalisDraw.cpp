#include "ui/ChrysalisDraw.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <unordered_map>

namespace chrysalis::draw {

namespace {
const nxui::Texture* s_badgeAtlases[3]  = {nullptr, nullptr, nullptr}; // 0=Emblem, 1=Full-Color HD, 2=Minimal White HD
int                  s_badgeStyle       = 0;  // 0=Compact Emblems (default), 1=Full-Color Logos, 2=Minimal White, 3=Classic Text
int                  s_folderBadgeStyle = -1; // -1=inherit/peek, 0=Compact, 1=Full-Color HD, 2=Minimal White HD
int                  s_dockIconStyle    = 0;  // 0=Sculpted Glossy (New), 1=Classic Minimal (Old)
const nxui::Texture* s_uiAtlas          = nullptr;
nxui::Font*          s_swGlyphFont      = nullptr;

struct CachedGlyph {
    std::string utf8Str;
    nxui::Vec2 sz{};
};
std::unordered_map<uint64_t, CachedGlyph>& glyphCache() {
    static std::unordered_map<uint64_t, CachedGlyph> c;
    return c;
}

struct EllipsizeCache {
    static constexpr size_t kSlots = 512;
    struct Slot {
        uint64_t hash = 0;
        uint64_t fontRev = 0;
        int ptSize = 0;
        int maxW = 0;
        bool valid = false;
        std::string input;
        std::string output;
    };
    std::array<Slot, kSlots> ring{};
    std::unordered_map<uint64_t, uint16_t> index;
    uint32_t cursor = 0;

    EllipsizeCache() { index.reserve(kSlots * 2); }
};

EllipsizeCache& ellipsizeCache() {
    static EllipsizeCache c;
    return c;
}

uint64_t hashEllipsizeKey(uint64_t fontRev, int ptSize, int maxW, std::string_view text) {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](uint64_t v) {
        h ^= v;
        h *= 1099511628211ULL;
    };
    mix(fontRev);
    mix(static_cast<uint64_t>(static_cast<uint32_t>(ptSize)));
    mix(static_cast<uint64_t>(static_cast<uint32_t>(maxW)));
    mix(static_cast<uint64_t>(text.size()));
    for (unsigned char c : text) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string utf8Initials(std::string_view text) {
    std::string out;
    size_t i = 0;
    int count = 0;
    while (i < text.size() && count < 2) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x80u) {
            out.push_back(static_cast<char>(std::toupper(c)));
            ++i;
            ++count;
        } else {
            size_t len = 1;
            if ((c & 0xE0u) == 0xC0u)      len = 2;
            else if ((c & 0xF0u) == 0xE0u) len = 3;
            else if ((c & 0xF8u) == 0xF0u) len = 4;
            else { ++i; continue; }
            if (i + len > text.size()) break;
            out.append(text.data() + i, len);
            i += len;
            ++count;
        }
    }
    return out;
}

// Delicate translucent top-edge white specular highlight strip hugging the top rounded curve
void drawTopSpecularHighlight(nxui::Renderer& ren, const nxui::Rect& r, float radius,
                              float alpha, float thickness = 2.2f) {
    if (r.width < 12.f || r.height < 8.f || alpha <= 0.005f) return;
    const float rad = std::min(radius, std::min(r.width, r.height) * 0.5f);
    const float dy  = std::min(2.0f, r.height * 0.18f);
    const float th  = std::min(thickness, std::max(1.f, r.height * 0.16f));
    float insetX = 3.f;
    if (rad > dy) {
        const float under = std::max(0.f, 2.f * rad * dy - dy * dy);
        insetX = (rad - std::sqrt(under)) + 2.5f;
    } else {
        insetX = rad + 2.f;
    }
    const float stripW = r.width - insetX * 2.f;
    if (stripW < 8.f) return;
    ren.drawRoundedRect({r.x + insetX, r.y + dy, stripW, th},
                        nxui::Color(1.f, 1.f, 1.f, std::clamp(alpha, 0.f, 1.f)),
                        th * 0.5f);
}

// Mode-aware top specular helper: very subtle on Frosted Glass (<= 0.14) and Light porcelain
// cards (<= 0.35), and NEVER drawn on Dark Mode (avoids stray white horizontal lines on dark pills/tiles).
void drawSurfaceTopSpecular(nxui::Renderer& ren, const nxui::Rect& r, float radius,
                            const ChrysalisPalette& pal,
                            float lightAlpha = 0.30f, float glassAlpha = 0.12f,
                            float thickness = 1.6f) {
    if (pal.useLiquidGlass) {
        drawTopSpecularHighlight(ren, r, radius, std::min(glassAlpha, 0.14f), thickness);
    } else if (!pal.isDark) {
        drawTopSpecularHighlight(ren, r, radius, std::min(lightAlpha, 0.35f), thickness);
    }
}

std::string toUpperAscii(const std::string& in) {
    std::string out = in;
    for (char& ch : out) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u < 128u) ch = static_cast<char>(std::toupper(u));
    }
    return out;
}

struct PlatformBadgeStyle {
    std::string    label;
    nxui::Color    color;
    PlatformLogoId logoId = PlatformLogoId::None;
};

PlatformBadgeStyle makeBadge(const char* lbl, PlatformLogoId id) {
    const uint8_t idx = static_cast<uint8_t>(id);
    const uint32_t col = (idx < 36u) ? kPlatformBadgeColors[idx] : 0x8C5AE8FFu;
    return {lbl, nxui::Color(col), id};
}

PlatformBadgeStyle resolvePlatformBadge(const std::string& platformTag,
                                        bool isHomebrew, bool isRetro) {
    std::string up;
    up.reserve(platformTag.size());
    for (char ch : platformTag) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u >= 'a' && u <= 'z') up.push_back(static_cast<char>(u - 'a' + 'A'));
        else if ((u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9')) up.push_back(static_cast<char>(u));
    }

    if (isHomebrew || up == "HB" || up == "HOMEBREW" || up == "NRO") {
        return makeBadge("HB", PlatformLogoId::Homebrew);
    }
    if (up == "3DS" || up == "NINTENDO3DS" || up == "N3DS" || up == "CITRA") {
        return makeBadge("3DS", PlatformLogoId::N3ds);
    }
    if (up == "DS" || up == "NDS" || up == "NINTENDODS" || up == "DSI") {
        return makeBadge("DS", PlatformLogoId::Nds);
    }
    if (up == "GC" || up == "GCN" || up == "GAMECUBE" || up == "NGC" || up == "NINTENDOGAMECUBE") {
        return makeBadge("GC", PlatformLogoId::GameCube);
    }
    if (up == "WIIU") {
        return {"WIIU", nxui::Color(0x269AD8FFu), PlatformLogoId::None};
    }
    if (up == "WII" || up == "NINTENDOWII") {
        return makeBadge("WII", PlatformLogoId::Wii);
    }
    if (up == "GBA" || up == "GAMEBOYADVANCE" || up == "GAMEBOYADV") {
        return makeBadge("GBA", PlatformLogoId::Gba);
    }
    if (up == "GBC" || up == "GAMEBOYCOLOR") {
        return makeBadge("GBC", PlatformLogoId::GameBoyColor);
    }
    if (up == "GB" || up == "GAMEBOY") {
        return makeBadge("GB", PlatformLogoId::GameBoy);
    }
    if (up == "VB" || up == "VIRTUALBOY") {
        return makeBadge("VB", PlatformLogoId::VirtualBoy);
    }
    if (up == "SNES" || up == "SFC" || up == "SUPERNINTENDO" || up == "SUPERNES" || up == "SUPERFAMICOM") {
        return makeBadge("SNES", PlatformLogoId::Snes);
    }
    if (up == "N64" || up == "NINTENDO64") {
        return makeBadge("N64", PlatformLogoId::N64);
    }
    if (up == "NES" || up == "FC" || up == "FAMICOM" || up == "NINTENDOENTERTAINMENTSYSTEM") {
        return makeBadge("NES", PlatformLogoId::Nes);
    }
    if (up == "PS2" || up == "PLAYSTATION2") {
        return makeBadge("PS2", PlatformLogoId::Ps2);
    }
    if (up == "PSP" || up == "PLAYSTATIONPORTABLE") {
        return makeBadge("PSP", PlatformLogoId::Psp);
    }
    if (up == "PS1" || up == "PSX" || up == "PLAYSTATION") {
        return makeBadge("PS1", PlatformLogoId::Psx);
    }
    if (up == "DC" || up == "DREAMCAST" || up == "SEGADREAMCAST") {
        return makeBadge("DC", PlatformLogoId::Dreamcast);
    }
    if (up == "SATURN" || up == "SAT" || up == "SEGASATURN") {
        return makeBadge("SAT", PlatformLogoId::Saturn);
    }
    if (up == "MASTERSYSTEM" || up == "SMS" || up == "SEGAMASTERSYSTEM") {
        return makeBadge("SMS", PlatformLogoId::MasterSystem);
    }
    if (up == "GEN" || up == "GENESIS" || up == "SEGAGENESIS") {
        return makeBadge("GEN", PlatformLogoId::Genesis);
    }
    if (up == "MD" || up == "MEGADRIVE" || up == "SEGAMEGADRIVE" || up == "GENESISMD" || up == "SEGA") {
        return makeBadge("MD", PlatformLogoId::MegaDrive);
    }
    if (up == "SEGACD" || up == "SCD" || up == "MEGACD") {
        return makeBadge("SCD", PlatformLogoId::SegaCd);
    }
    if (up == "SEGA32X" || up == "32X") {
        return makeBadge("32X", PlatformLogoId::Sega32x);
    }
    if (up == "GAMEGEAR" || up == "GG" || up == "SEGAGAMEGEAR") {
        return makeBadge("GG", PlatformLogoId::GameGear);
    }
    if (up == "SG1000" || up == "SEGASG1000") {
        return makeBadge("SG1K", PlatformLogoId::Sg1000);
    }
    if (up == "NAOMI" || up == "SEGANAOMI") {
        return makeBadge("NAOM", PlatformLogoId::Naomi);
    }
    if (up == "ATOMISWAVE" || up == "AW") {
        return makeBadge("ATOM", PlatformLogoId::Atomiswave);
    }
    if (up == "FBNEO" || up == "FBN" || up == "FBA" || up == "FINALBURNNEO") {
        return makeBadge("FBN", PlatformLogoId::FbNeo);
    }
    if (up == "ARCADE" || up == "MAME") {
        return makeBadge("ARC", PlatformLogoId::Arcade);
    }
    if (up == "ATARI2600" || up == "2600" || up == "ATARI") {
        return makeBadge("2600", PlatformLogoId::Atari2600);
    }
    if (up == "WONDERSWANCOLOR" || up == "WSC") {
        return makeBadge("WSC", PlatformLogoId::WonderSwanColor);
    }
    if (up == "WONDERSWAN" || up == "WS") {
        return makeBadge("WS", PlatformLogoId::WonderSwan);
    }
    if (up == "MSX" || up == "MSX2") {
        return makeBadge("MSX", PlatformLogoId::Msx);
    }
    if (up == "COLECOVISION" || up == "COLECO") {
        return makeBadge("COL", PlatformLogoId::ColecoVision);
    }
    if (up == "PCENGINE" || up == "PCE" || up == "TG16" || up == "TURBOGRAFX16" || up == "TURBOGRAFX") {
        return makeBadge("PCE", PlatformLogoId::PcEngine);
    }
    if (up == "NEOGEO" || up == "NG" || up == "SNKNEOGEO") {
        return makeBadge("NG", PlatformLogoId::NeoGeo);
    }
    if (up == "NS" || up == "SWITCH" || up == "NINTENDOSWITCH" || up == "NX" ||
        (!isRetro && up.empty())) {
        return makeBadge("NS", PlatformLogoId::Switch);
    }
    if (isRetro) {
        std::string tag = up.empty() ? "RET" : up.substr(0, std::min<size_t>(up.size(), 4));
        return {tag, nxui::Color(0x8C5AE8FFu), PlatformLogoId::None};
    }
    std::string tag = up.substr(0, std::min<size_t>(up.size(), 4));
    return {tag.empty() ? "NS" : tag, nxui::Color(0xE6303EFFu), PlatformLogoId::None};
}

const PlatformBadgeSprite* spriteForAtlas(PlatformLogoId id, int atlasIdx, const nxui::Texture*& outAtlas) {
    outAtlas = nullptr;
    const uint8_t idx = static_cast<uint8_t>(id);
    if (idx >= 36u || atlasIdx < 0 || atlasIdx > 2) return nullptr;
    const nxui::Texture* tex = s_badgeAtlases[atlasIdx];
    if (!tex || !tex->valid()) return nullptr;
    outAtlas = tex;
    switch (atlasIdx) {
        case 0:  return &kBadgeRectsEmblem[idx];
        case 1:  return &kBadgeRectsColor[idx];
        case 2:  return &kBadgeRectsWhite[idx];
        default: return nullptr;
    }
}

const PlatformBadgeSprite* activePlatformSprite(PlatformLogoId id, const nxui::Texture*& outAtlas) {
    return spriteForAtlas(id, s_badgeStyle, outAtlas);
}

// Hero bar & Top-Middle Folder Headers: ALWAYS clean standalone HD Logo ONLY (zero compact-icon+text!).
// Default Style 0 (Compact Emblems): White HD Switch logo (cleanest on Nintendo Red) + Full-Color HD for all other consoles!
const PlatformBadgeSprite* activeHeaderLogoSprite(PlatformLogoId id, const nxui::Texture*& outAtlas) {
    outAtlas = nullptr;
    if (s_badgeStyle == 3) return nullptr; // Classic Text mode
    int targetAtlas = 1; // Full-Color HD
    if (s_badgeStyle == 2) {
        targetAtlas = 2; // Minimal White HD
    } else if (s_badgeStyle == 0) {
        targetAtlas = (id == PlatformLogoId::Switch) ? 2 : 1;
    }
    if (const PlatformBadgeSprite* sp = spriteForAtlas(id, targetAtlas, outAtlas)) {
        return sp;
    }
    return spriteForAtlas(id, s_badgeStyle, outAtlas);
}

const PlatformBadgeSprite* activeFolderCoverSprite(PlatformLogoId id, const nxui::Texture*& outAtlas) {
    if (s_folderBadgeStyle >= 0 && s_folderBadgeStyle <= 2) {
        if (const PlatformBadgeSprite* sp = spriteForAtlas(id, s_folderBadgeStyle, outAtlas)) {
            return sp;
        }
    }
    return activePlatformSprite(id, outAtlas);
}

PlatformLogoId resolveFolderLogoId(const std::string& folderId) {
    if (folderId == "switch") return PlatformLogoId::Switch;
    if (folderId == "hb")     return PlatformLogoId::Homebrew;
    if (folderId.rfind("tico:", 0) == 0) {
        return resolvePlatformBadge(folderId.substr(5), false, true).logoId;
    }
    return PlatformLogoId::None;
}

// Verified PlSharedFontType_NintendoExt PUA codepoints (matching Horizon OS / Sphaira)
int resolveSwitchButtonGlyphs(std::string_view label, uint32_t outCp[2]) {
    if (label == "A")     { outCp[0] = 0xE0E0u; return 1; }
    if (label == "B")     { outCp[0] = 0xE0E1u; return 1; }
    if (label == "X")     { outCp[0] = 0xE0E2u; return 1; }
    if (label == "Y")     { outCp[0] = 0xE0E3u; return 1; }
    if (label == "L")     { outCp[0] = 0xE0E4u; return 1; }
    if (label == "R")     { outCp[0] = 0xE0E5u; return 1; }
    if (label == "ZL")    { outCp[0] = 0xE0E6u; return 1; }
    if (label == "ZR")    { outCp[0] = 0xE0E7u; return 1; }
    if (label == "SL")    { outCp[0] = 0xE0E8u; return 1; }
    if (label == "SR")    { outCp[0] = 0xE0E9u; return 1; }
    if (label == "D-Pad") { outCp[0] = 0xE0EAu; return 1; }
    if (label == "+")     { outCp[0] = 0xE0EFu; return 1; }
    if (label == "-")     { outCp[0] = 0xE0F0u; return 1; }
    if (label == "LS")    { outCp[0] = 0xE101u; return 1; }
    if (label == "RS")    { outCp[0] = 0xE102u; return 1; }
    if (label == "L3")    { outCp[0] = 0xE104u; return 1; }
    if (label == "R3")    { outCp[0] = 0xE105u; return 1; }
    if (label == "L/R")   { outCp[0] = 0xE0E4u; outCp[1] = 0xE0E5u; return 2; }
    return 0;
}

struct StatusBadgeMetrics {
    const char* label = "";
    nxui::Color bg{};
    nxui::Color border{};
    float width = 0.f;
    float height = 0.f;
    float scale = 1.f;
    nxui::Vec2 textSz{};
};

bool resolveStatusBadge(nxui::Font& font, uint8_t status, bool compact, StatusBadgeMetrics& out) {
    switch (status) {
        case 1: // Playing
            out.label  = compact ? "PLAY" : "Playing";
            out.bg     = nxui::Color(0x12BD96FFu);
            out.border = nxui::Color(0xA6FFE888u);
            break;
        case 2: // Backlog
            out.label  = compact ? "LOG" : "Backlog";
            out.bg     = nxui::Color(0xE28B1AFFu);
            out.border = nxui::Color(0xFFE0A888u);
            break;
        case 3: // Beaten
            out.label  = compact ? "BEAT" : "Beaten";
            out.bg     = nxui::Color(0x22B862FFu);
            out.border = nxui::Color(0xAEFFD088u);
            break;
        case 4: // 100%
            out.label  = "100%";
            out.bg     = nxui::Color(0xD8980EFFu);
            out.border = nxui::Color(0xFFE680C0u);
            break;
        case 5: // Dropped
            out.label  = compact ? "DROP" : "Dropped";
            out.bg     = nxui::Color(0xC45B6AFFu);
            out.border = nxui::Color(0xFFB8C277u);
            break;
        default:
            return false;
    }
    out.height = compact ? 18.f : 22.f;
    out.textSz = font.valid() ? font.measure(out.label) : nxui::Vec2{28.f, 11.f};
    const float maxTextH = compact ? 12.f : 14.5f;
    out.scale = (out.textSz.y > maxTextH && out.textSz.y > 1.f) ? (maxTextH / out.textSz.y) : 1.f;
    const float dotSpace = compact ? 0.f : 10.f;
    const float padX = compact ? 6.5f : 9.f;
    out.width = std::max(compact ? 32.f : 56.f, out.textSz.x * out.scale + dotSpace + padX * 2.f);
    return true;
}
} // namespace

std::string utf8(uint32_t cp) {
    std::string out;
    if (cp == 0) return out;
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
    return out;
}

void drawGlyphCentered(nxui::Renderer& ren, nxui::Font& font, uint32_t cp,
                       nxui::Vec2 center, const nxui::Color& color, float pxSize) {
    if (!font.valid() || cp == 0 || pxSize < 4.f) return;
    auto& gc = glyphCache();
    const uint64_t fontPtrHash = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&font)) * 11400714819323198485ULL;
    const uint64_t key = (fontPtrHash & 0xFFFF000000000000ULL)
                       ^ (static_cast<uint64_t>(font.revision() & 0xFFFFu) << 36)
                       ^ (static_cast<uint64_t>(static_cast<uint32_t>(font.ptSize()) & 0xFFFu) << 24)
                       ^ static_cast<uint64_t>(cp & 0xFFFFFFu);
    auto it = gc.find(key);
    if (it == gc.end()) {
        if (gc.size() > 256) gc.clear();
        std::string s = utf8(cp);
        nxui::Vec2 sz = font.measure(s);
        it = gc.emplace(key, CachedGlyph{std::move(s), sz}).first;
    }
    const nxui::Vec2 sz = it->second.sz;
    if (sz.x < 1.f || sz.y < 1.f) return;
    float sc = std::clamp(pxSize / sz.y, 0.25f, 3.0f);
    ren.drawText(it->second.utf8Str, {center.x - sz.x * sc * 0.5f, center.y - sz.y * sc * 0.5f},
                 &font, color, sc);
}

const std::string& ellipsize(std::string_view text, nxui::Font& font, float maxWidth) {
    static const std::string kEmpty;
    if (text.empty()) return kEmpty;

    auto& ec = ellipsizeCache();
    const uint64_t fontRev = font.revision();
    const int ptSize = font.ptSize();
    const int maxWi = static_cast<int>(maxWidth);
    const bool bypass = (!font.valid() || maxWidth <= 8.f);
    const uint64_t h = hashEllipsizeKey(bypass ? ~0ULL : fontRev, ptSize, bypass ? -1 : maxWi, text);

    auto it = ec.index.find(h);
    if (it != ec.index.end()) {
        const auto& slot = ec.ring[it->second];
        if (slot.valid && slot.ptSize == ptSize &&
            slot.maxW == (bypass ? -1 : maxWi) &&
            slot.fontRev == (bypass ? ~0ULL : fontRev) &&
            slot.input == text) {
            return slot.output;
        }
    }

    std::string inputStr(text);
    std::string out;
    if (bypass || font.measure(inputStr).x <= maxWidth) {
        out = inputStr;
    } else {
        out = inputStr;
        bool fitted = false;
        while (out.size() > 1) {
            // Pop one complete UTF-8 codepoint cleanly (continuations + lead byte)
            while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80)
                out.pop_back();
            if (!out.empty())
                out.pop_back();
            while (!out.empty() && out.back() == ' ')
                out.pop_back();
            std::string cand = out + "...";
            if (font.measure(cand).x <= maxWidth) {
                out = std::move(cand);
                fitted = true;
                break;
            }
        }
        if (!fitted) out = "...";
    }

    const uint16_t slotIdx = static_cast<uint16_t>(ec.cursor++ & (EllipsizeCache::kSlots - 1));
    auto& slot = ec.ring[slotIdx];
    if (slot.valid) {
        auto oldIt = ec.index.find(slot.hash);
        if (oldIt != ec.index.end() && oldIt->second == slotIdx) {
            ec.index.erase(oldIt);
        }
    }
    slot.hash = h;
    slot.fontRev = bypass ? ~0ULL : fontRev;
    slot.ptSize = ptSize;
    slot.maxW = bypass ? -1 : maxWi;
    slot.valid = true;
    slot.input = std::move(inputStr);
    slot.output = std::move(out);
    ec.index[h] = slotIdx;
    return slot.output;
}

std::vector<std::string> wrapLines(const std::string& text, nxui::Font& font,
                                   float maxWidth, int maxLines) {
    std::vector<std::string> lines;
    if (text.empty() || maxLines <= 0) return lines;

    bool truncated = false;
    size_t pos = 0;
    while (pos < text.size() && static_cast<int>(lines.size()) < maxLines) {
        if (text[pos] == '\n') {
            lines.push_back("");
            ++pos;
            continue;
        }
        size_t nl = text.find('\n', pos);
        std::string para = (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? text.size() : (nl + 1);

        std::string cur;
        size_t i = 0;
        while (i < para.size() && static_cast<int>(lines.size()) < maxLines) {
            while (i < para.size() && para[i] == ' ') ++i;
            size_t j = i;
            while (j < para.size() && para[j] != ' ') ++j;
            if (i == j) break;
            std::string word = para.substr(i, j - i);
            i = j;

            std::string cand = cur.empty() ? word : (cur + " " + word);
            if (font.measure(cand).x <= maxWidth) {
                cur = std::move(cand);
            } else {
                if (!cur.empty()) {
                    lines.push_back(cur);
                    cur = word;
                } else {
                    lines.push_back(ellipsize(word, font, maxWidth));
                    cur.clear();
                }
            }
        }
        if (!cur.empty()) {
            if (static_cast<int>(lines.size()) < maxLines) {
                lines.push_back(cur);
            } else {
                truncated = true;
            }
        }
        while (i < para.size() && para[i] == ' ') ++i;
        if (i < para.size()) truncated = true;
    }
    if (pos < text.size()) truncated = true;
    if (!lines.empty() && truncated) {
        const std::string& last = lines.back();
        const bool hasEll = (last.size() >= 3 && last.compare(last.size() - 3, 3, "...") == 0);
        lines.back() = hasEll ? ellipsize(last, font, maxWidth)
                              : ellipsize(last + "...", font, maxWidth);
    }
    return lines;
}

void drawShadow(nxui::Renderer& ren, const nxui::Rect& r, float radius, float alpha) {
    ren.drawRoundedRect({r.x - 2.f, r.y + 6.5f, r.width + 4.f, r.height + 2.f},
                        nxui::Color(0.f, 0.f, 0.f, alpha * 0.44f), radius + 3.f);
    ren.drawRoundedRect({r.x, r.y + 2.5f, r.width, r.height},
                        nxui::Color(0.f, 0.f, 0.f, alpha * 0.72f), radius + 1.f);
}

void drawSurface(nxui::Renderer& ren, const nxui::Rect& r, float radius,
                 const ChrysalisPalette& pal, int glassTarget,
                 const nxui::Color* overrideBg) {
    drawShadow(ren, r, radius, pal.isDark ? 0.28f : 0.13f);

    if (pal.useLiquidGlass && glassTarget >= 0 && !overrideBg) {
        auto& gs = ren.liquidGlassSettings();
        gs.blurIntensity = pal.glassBlur;
        gs.refractionIntensity = 0.055f;
        gs.glowIntensity = 0.18f;
        gs.opacityMultiplier = 0.34f;
        ren.drawLiquidGlass(glassTarget, r, radius, pal.surfacePill, pal.glassOpacity, 0.15f);
        ren.drawRoundedRect(r, pal.surfacePill.withAlpha(pal.surfacePill.a * 0.52f), radius);
        drawTopSpecularHighlight(ren, r, radius, 0.12f, 1.6f);
        ren.drawRoundedRectOutline(r, pal.surfacePillBorder, radius, 1.3f);
        return;
    }

    const nxui::Color bg = overrideBg ? *overrideBg : pal.surfacePill;
    ren.drawRoundedRect(r, bg, radius);
    // Subtle top specular bevel on Light porcelain / Frosted Glass only (never Dark Mode)
    drawSurfaceTopSpecular(ren, r, radius, pal, 0.32f, 0.12f, 1.6f);
    if (!pal.isDark && r.width >= 24.f && r.height >= 20.f) {
        ren.drawRoundedRectOutline(r.shrunk(1.f), nxui::Color(1.f, 1.f, 1.f, 0.48f),
                                   std::max(0.f, radius - 1.f), 1.f);
    }
    ren.drawRoundedRectOutline(r, pal.surfacePillBorder, radius, 1.1f);
}

void drawMintGlowRing(nxui::Renderer& ren, const nxui::Rect& r, float radius,
                      float pulseTime, const ChrysalisPalette& pal) {
    const float breath = 0.82f + 0.18f * std::sin(pulseTime * 3.8f);
    // Soft grounded floor reflection/ambient shadow cast beneath lifted tile
    const float floorPad = std::max(8.f, r.width * 0.08f);
    ren.drawRoundedRect({r.x + floorPad, r.bottom() - 2.f, r.width - floorPad * 2.f, 11.f},
                        nxui::Color(0.f, 0.f, 0.f, pal.isDark ? 0.34f : 0.16f), 5.5f);
    ren.drawRoundedRect({r.x + floorPad * 1.4f, r.bottom() + 1.f, r.width - floorPad * 2.8f, 7.f},
                        pal.accentMint.withAlpha(0.20f * breath), 3.5f);

    // Multi-layer breathing Horizon / Cocoon luminous focus halo + crisp inner specular rim
    ren.drawRoundedRectOutline(r.expanded(7.5f), pal.accentMint.withAlpha(0.14f * breath), radius + 7.5f, 5.f);
    ren.drawRoundedRectOutline(r.expanded(4.2f), pal.accentMint.withAlpha(0.34f * breath), radius + 4.2f, 4.f);
    ren.drawRoundedRectOutline(r.expanded(1.5f), pal.accentMint, radius + 1.5f, 4.2f);
    ren.drawRoundedRectOutline(r.expanded(0.4f), nxui::Color(1.f, 1.f, 1.f, 0.32f * breath), radius + 0.4f, 1.2f);
}

void drawTileGlossGleam(nxui::Renderer& ren, const nxui::Rect& tileRect, float progress01) {
    const float t = std::clamp(progress01, 0.f, 1.f);
    if (t <= 0.01f || t >= 0.99f) return;
    const float pad = std::max(4.f, tileRect.width * 0.045f);
    const nxui::Rect inner = tileRect.shrunk(pad);
    if (inner.width < 12.f || inner.height < 12.f) return;

    const float env = std::sin(t * 3.14159265f);
    const float bandW = std::max(26.f, inner.width * 0.32f);
    const float skew  = inner.height * 0.42f;
    const float sweepX = inner.x - bandW - skew + t * (inner.width + bandW * 2.f + skew * 1.4f);

    const nxui::Vec2 p0{sweepX + skew, inner.y};
    const nxui::Vec2 p1{sweepX + skew + bandW, inner.y};
    const nxui::Vec2 p2{sweepX + bandW, inner.bottom()};
    const nxui::Vec2 p3{sweepX, inner.bottom()};

    ren.pushClipRect(inner);
    const nxui::Color col(1.f, 1.f, 1.f, 0.24f * env);
    ren.drawTriangle(p0, p1, p2, col);
    ren.drawTriangle(p0, p2, p3, col);
    ren.popClipRect();
}

void drawFloatingTileCallout(nxui::Renderer& ren, const nxui::Rect& tileRect,
                             float clampMinX, float clampMaxX, bool flipBelow,
                             const std::string& title, bool isPlaying,
                             const ChrysalisPalette& pal, ChrysalisFonts& fonts) {
    if (title.empty()) return;
    const float maxOuterW = std::max(120.f, std::min(340.f, clampMaxX - clampMinX));
    const std::string suffix = isPlaying ? "  •  Resume" : "";
    const float sufW = isPlaying ? fonts.micro.measure(suffix).x : 0.f;
    const std::string fitTitle = ellipsize(title, fonts.small, std::max(72.f, maxOuterW - 28.f - sufW));
    const nxui::Vec2 tsz = fonts.small.measure(fitTitle);

    const float pillW = std::min(maxOuterW, tsz.x + sufW + 26.f);
    const float pillH = 30.f;
    const float caretH = 6.f;
    const float pillX = std::clamp(tileRect.center().x - pillW * 0.5f,
                                   clampMinX, std::max(clampMinX, clampMaxX - pillW));
    const float pillY = flipBelow ? (tileRect.bottom() + caretH + 6.f)
                                  : (tileRect.y - pillH - caretH - 6.f);
    const nxui::Rect pill{pillX, pillY, pillW, pillH};

    const nxui::Color bg  = pal.isDark ? nxui::Color(0x131722F0u) : nxui::Color(0xFFFFFFF4u);
    const nxui::Color rim = pal.accentMint.withAlpha(pal.isDark ? 0.80f : 0.72f);

    drawShadow(ren, pill, pillH * 0.5f, pal.isDark ? 0.34f : 0.18f);
    ren.drawRoundedRect(pill, bg, pillH * 0.5f);
    ren.drawRoundedRectOutline(pill, rim, pillH * 0.5f, 1.3f);

    // Crisp matching triangle caret pointing right at focused tile center
    const float cx = std::clamp(tileRect.center().x, pill.x + 16.f, pill.right() - 16.f);
    if (flipBelow) {
        ren.drawTriangle({cx, pill.y - caretH}, {cx - 6.5f, pill.y + 0.5f}, {cx + 6.5f, pill.y + 0.5f}, rim);
        ren.drawTriangle({cx, pill.y - caretH + 1.6f}, {cx - 5.2f, pill.y + 1.f}, {cx + 5.2f, pill.y + 1.f}, bg);
    } else {
        ren.drawTriangle({cx, pill.bottom() + caretH}, {cx - 6.5f, pill.bottom() - 0.5f}, {cx + 6.5f, pill.bottom() - 0.5f}, rim);
        ren.drawTriangle({cx, pill.bottom() + caretH - 1.6f}, {cx - 5.2f, pill.bottom() - 1.f}, {cx + 5.2f, pill.bottom() - 1.f}, bg);
    }

    const float contentX = pill.center().x - (tsz.x + sufW) * 0.5f;
    ren.drawText(fitTitle, {contentX, pill.center().y - tsz.y * 0.5f - 0.5f}, &fonts.small, pal.textPrimary);
    if (isPlaying) {
        const nxui::Vec2 ssz = fonts.micro.measure(suffix);
        ren.drawText(suffix, {contentX + tsz.x, pill.center().y - ssz.y * 0.5f - 0.5f}, &fonts.micro, pal.accentMint);
    }
}

void drawBrandedFolderPill(nxui::Renderer& ren, const std::string& folderId,
                           const std::string& title, int itemCount,
                           const ChrysalisPalette& pal, ChrysalisFonts& fonts,
                           int glassTarget, float centerX, float topY) {
    // Resolve console logo & signature accent color for console/Switch/Homebrew folders
    std::string pTag;
    bool isHb = false;
    bool isRetro = false;
    uint32_t fallbackGlyph = icon::kFolder;
    nxui::Color accent = pal.accentMint;

    if (folderId == "switch") {
        pTag = "NS";
        fallbackGlyph = icon::kGamepad;
    } else if (folderId == "hb") {
        pTag = "HB";
        isHb = true;
        fallbackGlyph = icon::kCode;
    } else if (folderId.rfind("tico:", 0) == 0) {
        pTag = folderId.substr(5);
        isRetro = true;
        fallbackGlyph = icon::kRetro;
    } else if (folderId == "fav") {
        fallbackGlyph = icon::kFavorite;
        accent = nxui::Color(0xFF5A7EFFu);
    } else if (folderId == "hidden") {
        fallbackGlyph = icon::kHide;
        accent = pal.textSecondary;
    } else if (folderId == "locked") {
        fallbackGlyph = icon::kLock;
        accent = nxui::Color(0xF5B041FFu);
    }

    const nxui::Texture* logoAtlas = nullptr;
    const PlatformBadgeSprite* sp = nullptr;
    if (!pTag.empty()) {
        const PlatformBadgeStyle st = resolvePlatformBadge(pTag, isHb, isRetro);
        accent = st.color;
        sp = activeHeaderLogoSprite(st.logoId, logoAtlas);
    }

    const std::string cntStr = std::to_string(std::max(0, itemCount));
    const nxui::Vec2 cntSz = fonts.micro.measure(cntStr);
    const float cntW = std::max(26.f, cntSz.x + 14.f);

    // ALWAYS standalone crisp HD console logo ONLY (no redundant text title next to logo!)
    // Style 0 (Compact default): White Switch HD + Full-Color HD for all other consoles!
    // Style 1: Full-Color HD | Style 2: Minimal White HD | Style 3 / non-console folders: text header.
    const bool hasLogoTex = (sp && sp->w > 0 && sp->h > 0 && logoAtlas && logoAtlas->valid());
    if (hasLogoTex) {
        const float aspect = static_cast<float>(sp->w) / static_cast<float>(sp->h);
        const float maxH = (aspect < 1.55f) ? 28.f : 24.f;
        const float maxW = (aspect < 1.55f) ? 34.f : 154.f;
        const float logoW = std::min(maxW, maxH * aspect);
        const float logoH = logoW / aspect;
        const bool boxedOnLight = !pal.isDark;
        const float innerPadX = boxedOnLight ? 10.f : 0.f;
        const float logoSlotW = logoW + innerPadX * 2.f;

        const float chipEst = 28.f;
        const float pillW = std::min(340.f, 12.f + chipEst + 12.f + logoSlotW + 12.f + cntW + 12.f);
        const nxui::Rect pill{centerX - pillW * 0.5f, topY, pillW, 46.f};
        drawSurface(ren, pill, 23.f, pal, glassTarget);
        ren.drawRoundedRectOutline(pill, accent.withAlpha(0.76f), 23.f, 1.5f);

        float cx = pill.x + 12.f;
        const float cy = pill.center().y;
        cx += drawButtonChip(ren, cx, cy, "B", pal, fonts) + 12.f;

        const float slotRight = pill.right() - cntW - 22.f;
        const float slotMidX  = (cx + slotRight) * 0.5f;
        const nxui::Rect dst{
            std::round(slotMidX - logoW * 0.5f),
            std::round(cy - logoH * 0.5f),
            logoW, logoH
        };
        if (boxedOnLight) {
            const nxui::Rect plate{
                dst.x - innerPadX,
                pill.y + 6.f,
                logoW + innerPadX * 2.f,
                pill.height - 12.f
            };
            const nxui::Color plateBg = (sp->bgMode == 0) ? nxui::Color(0x131722E6u) : accent;
            ren.drawRoundedRect(plate, plateBg, plate.height * 0.5f);
            ren.drawRoundedRectOutline(plate, nxui::Color(1.f, 1.f, 1.f, 0.28f), plate.height * 0.5f, 1.f);
        }
        const nxui::Rect src{
            static_cast<float>(sp->x), static_cast<float>(sp->y),
            static_cast<float>(sp->w), static_cast<float>(sp->h)
        };
        ren.drawTextureSub(logoAtlas, src, dst, nxui::Color::white());

        const nxui::Rect cntPill{pill.right() - cntW - 10.f, cy - 11.f, cntW, 22.f};
        ren.drawRoundedRect(cntPill, accent.withAlpha(pal.isDark ? 0.28f : 0.18f), 11.f);
        ren.drawRoundedRectOutline(cntPill, accent.withAlpha(0.65f), 11.f, 1.f);
        ren.drawText(cntStr, {cntPill.center().x - cntSz.x * 0.5f, cntPill.center().y - cntSz.y * 0.5f - 0.5f},
                     &fonts.micro, pal.isDark ? nxui::Color::white() : accent.darker(0.65f));
        return;
    }

    // Classic Text style OR non-console folder (Favorites / Hidden / Custom): clean glyph + folder name
    const std::string fitTitle = ellipsize(title, fonts.body, 250.f);
    const nxui::Vec2 tsz = fonts.body.measure(fitTitle);

    const float chipEst = 28.f;
    const float pillW = std::min(460.f, 12.f + chipEst + 10.f + 26.f + tsz.x + 12.f + cntW + 12.f);
    const nxui::Rect pill{centerX - pillW * 0.5f, topY, pillW, 46.f};
    drawSurface(ren, pill, 23.f, pal, glassTarget);
    ren.drawRoundedRectOutline(pill, accent.withAlpha(0.72f), 23.f, 1.5f);

    float cx = pill.x + 12.f;
    const float cy = pill.center().y;
    cx += drawButtonChip(ren, cx, cy, "B", pal, fonts) + 10.f;
    drawGlyphCentered(ren, fonts.icons, fallbackGlyph, {cx + 9.f, cy}, accent, 20.f);
    cx += 26.f;

    const float textMaxW = std::max(40.f, pill.right() - cntW - 22.f - cx);
    const std::string drawnTitle = ellipsize(title, fonts.body, textMaxW);
    const nxui::Vec2 dsz = fonts.body.measure(drawnTitle);
    ren.drawText(drawnTitle, {cx, cy - dsz.y * 0.5f - 0.5f}, &fonts.body, pal.textPrimary);

    const nxui::Rect cntPill{pill.right() - cntW - 10.f, cy - 11.f, cntW, 22.f};
    ren.drawRoundedRect(cntPill, accent.withAlpha(pal.isDark ? 0.28f : 0.18f), 11.f);
    ren.drawRoundedRectOutline(cntPill, accent.withAlpha(0.65f), 11.f, 1.f);
    ren.drawText(cntStr, {cntPill.center().x - cntSz.x * 0.5f, cntPill.center().y - cntSz.y * 0.5f - 0.5f},
                 &fonts.micro, pal.isDark ? nxui::Color::white() : accent.darker(0.65f));
}

// Authentic stepped Wi-Fi signal strength meter (driven by live nifm wifiStrength 0..3)
void drawWifiSignal(nxui::Renderer& ren, float x, float cy,
                    bool connected, int strength,
                    const nxui::Color& activeCol, const nxui::Color& mutedCol) {
    constexpr float kBarW = 3.2f;
    constexpr float kGap  = 2.2f;
    constexpr float kHeights[4] = {5.0f, 8.5f, 12.0f, 15.5f};
    const float baseY = cy + 7.5f;
    const int activeBars = connected ? (std::clamp(strength, 0, 3) + 1) : 0;

    for (int i = 0; i < 4; ++i) {
        const float bh = kHeights[i];
        const float bx = x + static_cast<float>(i) * (kBarW + kGap);
        const nxui::Color col = (i < activeBars) ? activeCol : mutedCol.withAlpha(0.28f);
        ren.drawRoundedRect({bx, baseY - bh, kBarW, bh}, col, kBarW * 0.45f);
    }
    if (!connected) {
        ren.drawLine({x + 1.f, baseY - 14.5f}, {x + 18.5f, baseY - 0.5f},
                     mutedCol.withAlpha(0.85f), 1.8f);
    }
}

// Authentic Horizon OS-style live proportional horizontal battery gauge + charging bolt
void drawBatteryGauge(nxui::Renderer& ren, float x, float cy,
                      int percent, bool charging,
                      const nxui::Color& fillCol, const nxui::Color& frameCol) {
    const float bodyW = 24.f;
    const float bodyH = 13.f;
    const float bx = x;
    const float by = cy - bodyH * 0.5f;
    const nxui::Rect body{bx, by, bodyW, bodyH};

    ren.drawRoundedRect(body, nxui::Color(0.f, 0.f, 0.f, 0.16f), 3.4f);

    const float frac = std::clamp(static_cast<float>(percent) / 100.f, 0.f, 1.f);
    const float pad = 2.2f;
    const float maxInnerW = bodyW - pad * 2.f;
    const float fillW = (percent > 0) ? std::max(2.2f, maxInnerW * frac) : 0.f;
    if (fillW > 0.f) {
        ren.drawRoundedRect({bx + pad, by + pad, fillW, bodyH - pad * 2.f}, fillCol, 1.6f);
    }

    ren.drawRoundedRectOutline(body, frameCol, 3.4f, 1.45f);
    ren.drawRoundedRect({body.right() + 0.8f, cy - 3.0f, 2.4f, 6.0f}, frameCol, 1.1f);

    if (charging) {
        const float lx = body.center().x;
        const float ly = body.center().y;
        const nxui::Color boltBg(0x10141ED8u);
        ren.drawTriangle({lx + 1.2f, ly - 5.2f}, {lx - 3.8f, ly + 0.8f}, {lx + 0.4f, ly + 0.8f}, boltBg);
        ren.drawTriangle({lx - 1.2f, ly + 5.2f}, {lx + 3.8f, ly - 0.8f}, {lx - 0.4f, ly - 0.8f}, boltBg);
        ren.drawTriangle({lx + 0.9f, ly - 4.4f}, {lx - 2.9f, ly + 0.4f}, {lx + 0.3f, ly + 0.4f}, nxui::Color::white());
        ren.drawTriangle({lx - 0.9f, ly + 4.4f}, {lx + 2.9f, ly - 0.4f}, {lx - 0.3f, ly - 0.4f}, nxui::Color::white());
    }
}

// Authentic Horizon OS live Switch Handheld / Dual Joy-Con / Pro Controller silhouette with real Joy-Con colors!
float drawControllerIcon(nxui::Renderer& ren, float x, float cy,
                         const SystemStatusSnapshot& status,
                         const ChrysalisPalette& pal, float scale) {
    const float s = std::clamp(scale, 0.7f, 2.0f);
    const nxui::Color colL(status.ctrlColorLeft);
    const nxui::Color colR(status.ctrlColorRight);
    const nxui::Color rim = pal.isDark ? nxui::Color(1.f, 1.f, 1.f, 0.55f)
                                       : nxui::Color(0.14f, 0.18f, 0.26f, 0.52f);
    const nxui::Color darkDot(0x141822E6u);

    switch (status.controllerKind) {
        case ControllerKind::Handheld: {
            // Left Joy-Con + Center Switch tablet screen + Right Joy-Con
            const float jw = 6.2f * s, jh = 15.2f * s;
            const float sw = 13.6f * s, sh = 14.4f * s;
            const float yTop = cy - jh * 0.5f;
            const nxui::Rect jcL{x, yTop, jw, jh};
            const nxui::Rect scr{x + jw + 0.8f * s, cy - sh * 0.5f, sw, sh};
            const nxui::Rect jcR{scr.right() + 0.8f * s, yTop, jw, jh};

            ren.drawRoundedRect(jcL, colL, 2.8f * s);
            ren.drawRoundedRect(jcR, colR, 2.8f * s);
            ren.drawRoundedRect(scr, pal.isDark ? nxui::Color(0x1C2230FFu) : nxui::Color(0x283040FFu), 1.6f * s);
            ren.drawRoundedRect(scr.shrunk(1.4f * s), nxui::Color(0x101520FFu), 0.9f * s);
            ren.drawRoundedRectOutline(jcL, rim, 2.8f * s, 0.85f * s);
            ren.drawRoundedRectOutline(jcR, rim, 2.8f * s, 0.85f * s);
            // Tiny thumbsticks on Joy-Con L (top) and Joy-Con R (lower)
            ren.drawCircle({jcL.center().x, jcL.y + 4.4f * s}, 1.35f * s, darkDot);
            ren.drawCircle({jcR.center().x, jcR.bottom() - 4.8f * s}, 1.35f * s, darkDot);
            return jcR.right() - x;
        }
        case ControllerKind::DualJoyCon: {
            // Detached L & R Joy-Cons side-by-side in real colors
            const float jw = 7.4f * s, jh = 15.6f * s, gap = 4.2f * s;
            const nxui::Rect jcL{x + 3.f * s, cy - jh * 0.5f, jw, jh};
            const nxui::Rect jcR{jcL.right() + gap, cy - jh * 0.5f, jw, jh};
            ren.drawRoundedRect(jcL, colL, 3.2f * s);
            ren.drawRoundedRect(jcR, colR, 3.2f * s);
            ren.drawRoundedRectOutline(jcL, rim, 3.2f * s, 0.9f * s);
            ren.drawRoundedRectOutline(jcR, rim, 3.2f * s, 0.9f * s);
            ren.drawCircle({jcL.center().x, jcL.y + 4.5f * s}, 1.5f * s, darkDot);
            ren.drawCircle({jcR.center().x, jcR.bottom() - 5.0f * s}, 1.5f * s, darkDot);
            return 25.f * s;
        }
        case ControllerKind::ProController: {
            // Iconic Switch Pro Controller silhouette
            const float w = 24.f * s, h = 15.f * s;
            const nxui::Rect body{x + 1.f * s, cy - h * 0.5f, w, h * 0.72f};
            const nxui::Rect gripL{x + 1.5f * s, cy - 1.5f * s, 6.2f * s, 9.0f * s};
            const nxui::Rect gripR{x + w - 5.7f * s, cy - 1.5f * s, 6.2f * s, 9.0f * s};
            ren.drawRoundedRect(gripL, colL, 3.0f * s);
            ren.drawRoundedRect(gripR, colL, 3.0f * s);
            ren.drawRoundedRect(body, colL, 5.2f * s);
            ren.drawRoundedRectOutline(body, rim, 5.2f * s, 0.9f * s);
            ren.drawCircle({body.x + 6.4f * s, body.y + 4.8f * s}, 1.7f * s, darkDot);
            ren.drawCircle({body.right() - 7.8f * s, body.y + 7.2f * s}, 1.5f * s, darkDot);
            ren.drawCircle({body.right() - 5.2f * s, body.y + 4.2f * s}, 1.2f * s, nxui::Color(1.f, 1.f, 1.f, 0.85f));
            return 26.f * s;
        }
        case ControllerKind::SingleJoyCon:
        default: {
            // Horizontal single Joy-Con capsule
            const float w = 22.f * s, h = 10.6f * s;
            const nxui::Rect jc{x + 2.f * s, cy - h * 0.5f, w, h};
            ren.drawRoundedRect(jc, colL, 5.0f * s);
            ren.drawRoundedRectOutline(jc, rim, 5.0f * s, 0.9f * s);
            ren.drawCircle({jc.x + 6.2f * s, jc.center().y}, 1.8f * s, darkDot);
            ren.drawCircle({jc.right() - 6.0f * s, jc.center().y - 1.8f * s}, 1.0f * s, darkDot);
            ren.drawCircle({jc.right() - 6.0f * s, jc.center().y + 1.8f * s}, 1.0f * s, darkDot);
            return 26.f * s;
        }
    }
}

void drawMoveChargeRing(nxui::Renderer& ren, const nxui::Rect& r, float radius, float progress) {
    const float t = std::clamp(progress, 0.f, 1.f);
    if (t <= 0.01f) return;
    const nxui::Color gold(0xFFB830FFu);
    ren.drawRoundedRectOutline(r.expanded(5.f * t), gold.withAlpha(0.28f * t), radius + 5.f * t, 4.f);
    ren.drawRoundedRectOutline(r.expanded(2.f), gold.withAlpha(0.88f * t), radius + 2.f, 4.5f);
}

void drawMoveTileOverlay(nxui::Renderer& ren, const nxui::Rect& r, float radius,
                         float pulseTime, int slotNumber,
                         bool canLeft, bool canRight, bool canUp, bool canDown,
                         ChrysalisFonts& fonts) {
    const float breath = 0.82f + 0.18f * std::sin(pulseTime * 6.2f);
    const float nudge  = 2.2f * std::sin(pulseTime * 6.2f);
    const nxui::Color gold(0xFFB830FFu);

    // Multi-layer warm amber-gold pickup glow
    ren.drawRoundedRectOutline(r.expanded(8.f), gold.withAlpha(0.18f * breath), radius + 8.f, 5.5f);
    ren.drawRoundedRectOutline(r.expanded(4.5f), gold.withAlpha(0.42f * breath), radius + 4.5f, 4.5f);
    ren.drawRoundedRectOutline(r.expanded(1.5f), gold, radius + 1.5f, 4.5f);

    // Top-center floating "#N" move pill badge
    const std::string badgeTxt = "#" + std::to_string(slotNumber);
    const nxui::Vec2 tsz = fonts.micro.measure(badgeTxt);
    const float bw = std::max(46.f, tsz.x + 28.f);
    const float bh = 22.f;
    const nxui::Rect badge{r.center().x - bw * 0.5f, r.y - 11.f, bw, bh};
    ren.drawRoundedRect(badge, nxui::Color(0x181B22EBu), bh * 0.5f);
    ren.drawRoundedRectOutline(badge, gold, bh * 0.5f, 1.6f);
    drawGlyphCentered(ren, fonts.icons, icon::kMove, {badge.x + 12.f, badge.center().y}, gold, 13.f);
    ren.drawText(badgeTxt, {badge.x + 21.f, badge.center().y - tsz.y * 0.5f - 0.5f},
                 &fonts.micro, nxui::Color::white());

    // Pulsing directional arrow pips around the floating tile
    auto drawArrowPip = [&](nxui::Vec2 c, uint32_t cp) {
        ren.drawCircle(c, 12.f, nxui::Color(0x161A22DCu));
        ren.drawRoundedRectOutline({c.x - 12.f, c.y - 12.f, 24.f, 24.f}, gold.withAlpha(0.9f), 12.f, 1.5f);
        drawGlyphCentered(ren, fonts.icons, cp, c, gold, 18.f);
    };
    if (canLeft)  drawArrowPip({r.x - 12.f - nudge, r.center().y}, icon::kChevronLeft);
    if (canRight) drawArrowPip({r.right() + 12.f + nudge, r.center().y}, icon::kChevron);
    if (canUp)    drawArrowPip({r.center().x, r.y - 23.f - nudge}, icon::kChevronUp);
    if (canDown)  drawArrowPip({r.center().x, r.bottom() + 13.f + nudge}, icon::kChevronDown);
}

void drawTextureCoverRounded(nxui::Renderer& ren, const nxui::Texture* tex,
                             const nxui::Rect& dest, float radius,
                             const nxui::Color& tint) {
    if (!tex || !tex->valid() || dest.width <= 0.f || dest.height <= 0.f) return;
    const float tw = static_cast<float>(tex->width());
    const float th = static_cast<float>(tex->height());
    if (tw <= 0.f || th <= 0.f) return;

    const float srcAspect = tw / th;
    const float dstAspect = dest.width / dest.height;

    nxui::Rect src{0.f, 0.f, tw, th};
    if (srcAspect > dstAspect) {
        const float cropW = th * dstAspect;
        src.x = (tw - cropW) * 0.5f;
        src.width = cropW;
    } else {
        const float cropH = tw / dstAspect;
        src.y = (th - cropH) * 0.5f;
        src.height = cropH;
    }
    if (radius > 0.f)
        ren.drawTextureSubRounded(tex, src, dest, radius, tint);
    else
        ren.drawTextureSub(tex, src, dest, tint);
}

void drawTextureCoverRoundedCropped(nxui::Renderer& ren, const nxui::Texture* tex,
                                    const nxui::Rect& dest, float radius,
                                    const HeroCrop& crop,
                                    const nxui::Color& tint) {
    if (!tex || !tex->valid() || dest.width <= 0.f || dest.height <= 0.f) return;
    const float tw = static_cast<float>(tex->width());
    const float th = static_cast<float>(tex->height());
    if (tw <= 0.f || th <= 0.f) return;

    const float srcAspect = tw / th;
    const float dstAspect = dest.width / dest.height;

    float baseW = tw, baseH = th;
    if (srcAspect > dstAspect) baseW = th * dstAspect;
    else baseH = tw / dstAspect;

    const float zoom = std::clamp(crop.zoom, 1.0f, 1.8f);
    const float cropW = baseW / zoom;
    const float cropH = baseH / zoom;
    const float cx = tw * 0.5f + std::clamp(crop.panX, -0.4f, 0.4f) * tw;
    const float cy = th * 0.5f + std::clamp(crop.panY, -0.4f, 0.4f) * th;

    nxui::Rect src{};
    src.width  = std::clamp(cropW, 1.f, tw);
    src.height = std::clamp(cropH, 1.f, th);
    src.x = std::clamp(cx - src.width * 0.5f, 0.f, std::max(0.f, tw - src.width));
    src.y = std::clamp(cy - src.height * 0.5f, 0.f, std::max(0.f, th - src.height));

    if (radius > 0.f)
        ren.drawTextureSubRounded(tex, src, dest, radius, tint);
    else
        ren.drawTextureSub(tex, src, dest, tint);
}

void drawTextureContain(nxui::Renderer& ren, const nxui::Texture* tex,
                        const nxui::Rect& bounds, bool alignLeft,
                        const nxui::Color& tint) {
    if (!tex || !tex->valid() || bounds.width <= 0.f || bounds.height <= 0.f) return;
    const float tw = static_cast<float>(tex->width());
    const float th = static_cast<float>(tex->height());
    if (tw <= 0.f || th <= 0.f) return;

    const float scale = std::min(bounds.width / tw, bounds.height / th);
    const float dw = tw * scale;
    const float dh = th * scale;
    const float dx = alignLeft ? bounds.x : (bounds.x + (bounds.width - dw) * 0.5f);
    const float dy = bounds.y + (bounds.height - dh) * 0.5f;
    ren.drawTexture(tex, {dx, dy, dw, dh}, tint);
}

void drawChrysalisPatternBg(nxui::Renderer& ren, const ChrysalisPalette& pal, float time) {
    ren.drawGradientRect({0.f, 0.f, 1280.f, 720.f}, pal.bgTop, pal.bgBottom);

    // Subtle Chrysalis signature geometric tiles drifting gently (24 tiles vs 77 = 70% less GPU overdraw!)
    const nxui::Color tileCol = pal.isDark
        ? pal.accentMint.withAlpha(0.045f)
        : pal.accentMint.withAlpha(0.075f);
    const float drift = std::fmod(time * 8.f, 240.f);
    for (int row = 0; row < 4; ++row) {
        for (int col = -1; col < 6; ++col) {
            float x = col * 240.f + (row % 2) * 120.f + drift - 120.f;
            float y = row * 195.f + 18.f;
            ren.drawRoundedRect({x, y, 148.f, 122.f}, tileCol, 28.f);
        }
    }

    // Wii U / Cocoon serene drifting glass bokeh light orbs (9 deterministic orbs, 0 allocations, <0.05ms!)
    struct BokehSpec { float bx, by, r, sx, sy, ph; int tint; };
    static constexpr BokehSpec kBokeh[9] = {
        { 140.f, 140.f, 74.f, 0.21f, 0.17f, 0.0f, 0},
        { 420.f, 520.f, 96.f, 0.16f, 0.23f, 1.1f, 1},
        { 710.f, 180.f, 82.f, 0.19f, 0.14f, 2.3f, 2},
        {1040.f, 130.f, 90.f, 0.14f, 0.20f, 3.4f, 0},
        {1160.f, 470.f, 78.f, 0.22f, 0.15f, 4.2f, 1},
        { 260.f, 350.f, 54.f, 0.27f, 0.19f, 5.0f, 2},
        { 610.f, 610.f, 66.f, 0.18f, 0.25f, 0.8f, 0},
        { 890.f, 390.f, 62.f, 0.24f, 0.16f, 2.9f, 1},
        { 510.f, 290.f, 48.f, 0.20f, 0.22f, 4.6f, 2},
    };
    const nxui::Color c0 = pal.accentMint;
    const nxui::Color c1 = pal.isDark ? nxui::Color(0x529CF8FFu) : nxui::Color(0x74C8FFFFu);
    const nxui::Color c2 = pal.isDark ? nxui::Color(0xA688FFFFu) : nxui::Color(0xFFFFFFFFu);
    const float baseAlpha = pal.isDark ? 0.055f : 0.085f;
    for (const auto& b : kBokeh) {
        const float ox = b.bx + std::sin(time * b.sx + b.ph) * 26.f;
        const float oy = b.by + std::cos(time * b.sy + b.ph * 0.7f) * 18.f;
        const nxui::Color c = (b.tint == 0) ? c0 : ((b.tint == 1) ? c1 : c2);
        ren.drawCircle({ox, oy}, b.r, c.withAlpha(baseAlpha * 0.55f));
        ren.drawCircle({ox - b.r * 0.14f, oy - b.r * 0.14f}, b.r * 0.52f, c.withAlpha(baseAlpha));
    }
}

void drawSnapshotsGinghamBg(nxui::Renderer& ren, bool isDark) {
    // Iconic Chrysalis Snapshots pastel pink gingham (Light) or deep sakura charcoal (Dark)
    const nxui::Color base   = isDark ? nxui::Color(0x221922FFu) : nxui::Color(0xF6F1F4FFu);
    const nxui::Color stripe = isDark ? nxui::Color(0x5A2A4066u) : nxui::Color(0xFF9EB948u);
    const nxui::Color leftBg = isDark ? nxui::Color(0x191B22FFu) : nxui::Color(0xEDF0F5FFu);

    ren.drawRect({0.f, 0.f, 1280.f, 720.f}, base);

    // Checkered pink bands on right 72%
    const float cell = 84.f;
    for (float x = 320.f; x < 1280.f; x += cell * 2.f) {
        ren.drawRect({x, 0.f, cell, 720.f}, stripe);
    }
    for (float y = 0.f; y < 720.f; y += cell * 2.f) {
        ren.drawRect({320.f, y, 960.f, cell}, stripe);
    }

    // Crisp angled left panel (exact snapshots aesthetic!)
    ren.drawRect({0.f, 0.f, 340.f, 720.f}, leftBg);
    ren.drawTriangle({340.f, 0.f}, {445.f, 720.f}, {340.f, 720.f}, leftBg);
}

float drawStatPill(nxui::Renderer& ren, float x, float y, float height,
                   const nxui::Color& bgColor, uint32_t glyphCp,
                   const std::string& text, ChrysalisFonts& fonts) {
    const float padL = 12.f;
    const float padR = 14.f;
    const float iconW = glyphCp ? 20.f : 0.f;
    const float gap = glyphCp ? 6.f : 0.f;
    const nxui::Vec2 tSz = fonts.small.measure(text);
    const float w = padL + iconW + gap + tSz.x + padR;
    const float rad = height * 0.5f;

    drawShadow(ren, {x, y, w, height}, rad, 0.18f);
    ren.drawRoundedRect({x, y, w, height}, bgColor, rad);
    ren.drawRoundedRectOutline({x, y, w, height}, nxui::Color(1.f, 1.f, 1.f, 0.28f), rad, 1.f);

    if (glyphCp) {
        drawGlyphCentered(ren, fonts.icons, glyphCp,
                          {x + padL + iconW * 0.5f, y + height * 0.5f},
                          nxui::Color::white(), 18.f);
    }
    ren.drawText(text, {x + padL + iconW + gap, y + (height - tSz.y) * 0.5f - 1.f},
                 &fonts.small, nxui::Color::white());
    return w;
}

void setPlatformBadgeAtlases(const nxui::Texture* emblemTex,
                             const nxui::Texture* colorTex,
                             const nxui::Texture* whiteTex,
                             int tileStyle, int folderStyle) {
    s_badgeAtlases[0]  = (emblemTex && emblemTex->valid()) ? emblemTex : nullptr;
    s_badgeAtlases[1]  = (colorTex  && colorTex->valid())  ? colorTex  : nullptr;
    s_badgeAtlases[2]  = (whiteTex  && whiteTex->valid())  ? whiteTex  : nullptr;
    s_badgeStyle       = std::clamp(tileStyle, 0, 3);
    s_folderBadgeStyle = (folderStyle >= 0 && folderStyle <= 2) ? folderStyle : -1;
}

void setDockIconStyle(int style) {
    s_dockIconStyle = (style == 1) ? 1 : 0;
}

void setUiIconAtlas(const nxui::Texture* tex) {
    s_uiAtlas = (tex && tex->valid()) ? tex : nullptr;
}

void setNativeSwitchGlyphFont(nxui::Font* swGlyphs) {
    s_swGlyphFont = (swGlyphs && swGlyphs->valid()) ? swGlyphs : nullptr;
}

bool hasUiIconAtlas() {
    return s_uiAtlas && s_uiAtlas->valid();
}

bool drawUiIcon(nxui::Renderer& ren, UiIconId id, const nxui::Rect& dest,
                const nxui::Color& tint) {
    if (!s_uiAtlas || !s_uiAtlas->valid()) return false;
    const uint8_t idx = static_cast<uint8_t>(id);
    if (idx >= static_cast<uint8_t>(UiIconId::Count)) return false;
    const UiIconSprite& sp = kUiIconRects[idx];
    const nxui::Rect src{
        static_cast<float>(sp.x), static_cast<float>(sp.y),
        static_cast<float>(sp.w), static_cast<float>(sp.h)
    };
    ren.drawTextureSub(s_uiAtlas, src, dest, tint);
    return true;
}

bool drawUiIconContain(nxui::Renderer& ren, UiIconId id, const nxui::Rect& bounds,
                       const nxui::Color& tint) {
    if (!s_uiAtlas || !s_uiAtlas->valid()) return false;
    const uint8_t idx = static_cast<uint8_t>(id);
    if (idx >= static_cast<uint8_t>(UiIconId::Count)) return false;
    const UiIconSprite& sp = kUiIconRects[idx];
    if (sp.w == 0 || sp.h == 0) return false;
    const float sc = std::min(bounds.width / static_cast<float>(sp.w),
                              bounds.height / static_cast<float>(sp.h));
    const float dw = static_cast<float>(sp.w) * sc;
    const float dh = static_cast<float>(sp.h) * sc;
    const nxui::Rect dest{
        bounds.center().x - dw * 0.5f,
        bounds.center().y - dh * 0.5f,
        dw, dh
    };
    const nxui::Rect src{
        static_cast<float>(sp.x), static_cast<float>(sp.y),
        static_cast<float>(sp.w), static_cast<float>(sp.h)
    };
    ren.drawTextureSub(s_uiAtlas, src, dest, tint);
    return true;
}

float drawPlatformStatPill(nxui::Renderer& ren, float x, float y, float height,
                           const nxui::Color& bgColor,
                           const std::string& platformTag, bool isHomebrew, bool isRetro,
                           const std::string& displayText, ChrysalisFonts& fonts) {
    const PlatformBadgeStyle st = resolvePlatformBadge(platformTag, isHomebrew, isRetro);
    const nxui::Texture* logoAtlas = nullptr;
    const PlatformBadgeSprite* sp = activeHeaderLogoSprite(st.logoId, logoAtlas);
    if (!sp || !logoAtlas || !logoAtlas->valid() || sp->w == 0 || sp->h == 0) {
        return drawStatPill(ren, x, y, height, bgColor, icon::kGamepad, displayText, fonts);
    }

    // ALWAYS standalone crisp HD logo ONLY (zero redundant text next to logo!).
    // Style 0 (default): pure white Switch HD logo on Nintendo Red + Full-Color HD for all other consoles!
    const float aspect = static_cast<float>(sp->w) / static_cast<float>(sp->h);
    const float rad = height * 0.5f;
    const nxui::Color pillCol = (st.logoId != PlatformLogoId::None) ? st.color : bgColor;

    const float maxLogoH = (aspect < 1.55f) ? std::min(24.f, height - 10.f) : std::min(21.f, height - 12.f);
    const float maxLogoW = (aspect < 1.55f) ? 28.f : 112.f;
    const float logoW = std::min(maxLogoW, maxLogoH * aspect);
    const float logoH = logoW / aspect;
    const float w = std::max(58.f, std::ceil(logoW + 26.f));

    drawShadow(ren, {x, y, w, height}, rad, 0.22f);
    if (sp->bgMode == 0) {
        ren.drawRoundedRect({x, y, w, height}, nxui::Color(0x131722E8u), rad);
        ren.drawRoundedRectOutline({x, y, w, height}, pillCol.withAlpha(0.86f), rad, 1.4f);
    } else {
        ren.drawRoundedRect({x, y, w, height}, pillCol, rad);
        ren.drawRoundedRectOutline({x, y, w, height}, nxui::Color(1.f, 1.f, 1.f, 0.36f), rad, 1.1f);
    }

    const nxui::Rect src{
        static_cast<float>(sp->x), static_cast<float>(sp->y),
        static_cast<float>(sp->w), static_cast<float>(sp->h)
    };
    const nxui::Rect dst{
        std::round(x + (w - logoW) * 0.5f),
        std::round(y + (height - logoH) * 0.5f),
        logoW, logoH
    };
    ren.drawTextureSub(logoAtlas, src, dst, nxui::Color::white());
    return w;
}

bool drawPlatformLogoContain(nxui::Renderer& ren, const nxui::Rect& bounds,
                             const std::string& platformTag, bool isHomebrew, bool isRetro) {
    if (bounds.width <= 1.f || bounds.height <= 1.f) return false;
    const PlatformBadgeStyle st = resolvePlatformBadge(platformTag, isHomebrew, isRetro);
    if (st.logoId == PlatformLogoId::None) return false;

    const nxui::Texture* logoAtlas = nullptr;
    // Prefer white Switch logo on red pill and full-color HD logos for all other consoles
    const int primaryAtlas = (st.logoId == PlatformLogoId::Switch) ? 2 : 1;
    const PlatformBadgeSprite* sp = spriteForAtlas(st.logoId, primaryAtlas, logoAtlas);
    if (!sp) sp = spriteForAtlas(st.logoId, 1, logoAtlas);
    if (!sp) sp = spriteForAtlas(st.logoId, 2, logoAtlas);
    if (!sp) sp = spriteForAtlas(st.logoId, 0, logoAtlas);
    if (!sp || !logoAtlas || !logoAtlas->valid() || sp->w == 0 || sp->h == 0) return false;

    const float sc = std::min(bounds.width / static_cast<float>(sp->w),
                              bounds.height / static_cast<float>(sp->h));
    const float dw = static_cast<float>(sp->w) * sc;
    const float dh = static_cast<float>(sp->h) * sc;
    const nxui::Rect src{
        static_cast<float>(sp->x), static_cast<float>(sp->y),
        static_cast<float>(sp->w), static_cast<float>(sp->h)
    };
    const nxui::Rect dst{
        std::round(bounds.center().x - dw * 0.5f),
        std::round(bounds.center().y - dh * 0.5f),
        dw, dh
    };
    ren.drawTextureSub(logoAtlas, src, dst, nxui::Color::white());
    return true;
}

float measureGameStatusStatPill(uint8_t status, ChrysalisFonts& fonts) {
    const char* label = nullptr;
    switch (status) {
        case 1: label = "Playing"; break;
        case 2: label = "Backlog"; break;
        case 3: label = "Beaten";  break;
        case 4: label = "100%";    break;
        case 5: label = "Dropped"; break;
        default: return 0.f;
    }
    const nxui::Vec2 tSz = fonts.small.measure(label);
    return 12.f + 20.f + 6.f + tSz.x + 14.f;
}

float drawGameStatusStatPill(nxui::Renderer& ren, float x, float y, float height,
                             uint8_t status, ChrysalisFonts& fonts) {
    const char* label = nullptr;
    uint32_t glyph = 0;
    nxui::Color bg{};
    switch (status) {
        case 1: label = "Playing"; glyph = icon::kPlay;        bg = nxui::Color(0x12BD96FFu); break;
        case 2: label = "Backlog"; glyph = icon::kBookmark;    bg = nxui::Color(0xE28B1AFFu); break;
        case 3: label = "Beaten";  glyph = icon::kCheckCircle; bg = nxui::Color(0x22B862FFu); break;
        case 4: label = "100%";    glyph = icon::kTrophy;      bg = nxui::Color(0xD8980EFFu); break;
        case 5: label = "Dropped"; glyph = icon::kClose;       bg = nxui::Color(0xC45B6AFFu); break;
        default: return 0.f;
    }
    return drawStatPill(ren, x, y, height, bg, glyph, label, fonts);
}

// Measure rendered width of a native NintendoExt glyph at target pxSize; returns 0 if unavailable.
float measureSwitchGlyphWidth(nxui::Font& swFont, uint32_t cp, float pxSize) {
    if (!swFont.valid() || cp == 0 || pxSize < 4.f) return 0.f;
    const nxui::Vec2 sz = swFont.measure(utf8(cp));
    if (sz.x < 1.f || sz.y < 1.f) return 0.f;
    const float sc = std::clamp(pxSize / sz.y, 0.25f, 3.0f);
    return sz.x * sc;
}

float drawButtonChip(nxui::Renderer& ren, float x, float centerY,
                     const std::string& label, const ChrysalisPalette& pal, ChrysalisFonts& fonts) {
    uint32_t cps[2] = {};
    const int nCp = (fonts.swGlyphsNative && fonts.swGlyphs.valid())
        ? resolveSwitchButtonGlyphs(label, cps)
        : 0;
    if (nCp > 0) {
        const float glyphPx = 21.f;
        const float w0 = measureSwitchGlyphWidth(fonts.swGlyphs, cps[0], glyphPx);
        const float w1 = (nCp == 2) ? measureSwitchGlyphWidth(fonts.swGlyphs, cps[1], glyphPx) : 0.f;
        if (w0 >= 4.f && (nCp == 1 || w1 >= 4.f)) {
            const float gap = (nCp == 2) ? 3.f : 0.f;
            const float w = std::ceil(std::max(22.f, w0 + gap + w1));
            const nxui::Color glyphCol = pal.isDark
                ? nxui::Color(0xEEF4FFEBu)
                : nxui::Color(0x2B3345EBu);
            if (nCp == 1) {
                drawGlyphCentered(ren, fonts.swGlyphs, cps[0], {x + w * 0.5f, centerY - 0.5f}, glyphCol, glyphPx);
            } else {
                const float startX = x + (w - (w0 + gap + w1)) * 0.5f;
                drawGlyphCentered(ren, fonts.swGlyphs, cps[0], {startX + w0 * 0.5f, centerY - 0.5f}, glyphCol, glyphPx);
                drawGlyphCentered(ren, fonts.swGlyphs, cps[1], {startX + w0 + gap + w1 * 0.5f, centerY - 0.5f}, glyphCol, glyphPx);
            }
            return w;
        }
    }

    nxui::Vec2 sz = fonts.micro.measure(label);
    const float w = std::max(24.f, sz.x + 12.f);
    const float h = 20.f;
    const float y = centerY - h * 0.5f;
    ren.drawRoundedRect({x, y, w, h}, pal.btnBadgeBg, 7.f);
    ren.drawText(label, {x + (w - sz.x) * 0.5f, y + (h - sz.y) * 0.5f - 0.5f},
                 &fonts.micro, pal.btnBadgeText);
    return w;
}

void drawChrysalisFolder(nxui::Renderer& ren, const nxui::Rect& r,
                      const LibraryEntry& entry, bool focused, float pulseTime,
                      const ChrysalisPalette& pal, ChrysalisFonts& fonts, int glassTarget,
                      const std::vector<const nxui::Texture*>& peekIcons) {
    (void)glassTarget;
    const float rad = std::min(pal.tileRadius, r.width * 0.22f);

    if (focused) {
        drawMintGlowRing(ren, r, rad, pulseTime, pal);
    } else {
        drawShadow(ren, r, rad, pal.isDark ? 0.30f : 0.16f);
    }

    // Back folder tab sticking up on top-left (exact 3DS/Wii U/Cocoon layered folder depth!)
    const float tabH = r.height * 0.22f;
    const float tabW = r.width * 0.44f;
    const nxui::Color tabColor = entry.folderColorTop.lighter(1.14f);
    const nxui::Rect tabRect{r.x + 1.f, r.y, tabW, tabH + rad};
    ren.drawRoundedRect(tabRect, tabColor, rad * 0.65f);
    drawSurfaceTopSpecular(ren, {tabRect.x, tabRect.y, tabRect.width, tabH},
                           rad * 0.65f, pal, 0.30f, 0.14f, 1.6f);

    // Main folder body slightly lower than tab top with crisp crease shadow separating tab & body
    const float bodyY = r.y + r.height * 0.11f;
    const float bodyH = r.height - r.height * 0.11f;
    const nxui::Rect body{r.x, bodyY, r.width, bodyH};
    ren.drawRoundedRect({body.x + 2.f, body.y - 1.5f, body.width - 4.f, 7.f},
                        nxui::Color(0.f, 0.f, 0.f, 0.18f), 3.f);

    // Rich tactile vertical gradient inside folder squircle
    ren.drawRoundedRect(body, entry.folderColorTop, rad);
    ren.drawRoundedRect({body.x, body.y + body.height * 0.46f, body.width, body.height * 0.54f},
                        entry.folderColorBot.withAlpha(0.58f), rad);
    drawSurfaceTopSpecular(ren, body, rad, pal, 0.30f, 0.14f, 1.7f);
    ren.drawRoundedRectOutline(body.shrunk(1.f), nxui::Color(1.f, 1.f, 1.f, 0.40f),
                               std::max(4.f, rad - 1.f), 1.5f);

    const PlatformLogoId folderLogo = resolveFolderLogoId(entry.folderId);
    const nxui::Texture* folderBadgeAtlas = nullptr;
    const PlatformBadgeSprite* folderSp = activePlatformSprite(folderLogo, folderBadgeAtlas);

    // Collect up to 4 valid mini-thumbnail textures for Wii U / 3DS 2x2 folder peek
    const nxui::Texture* validPeek[4] = {};
    int peekCount = 0;
    for (const nxui::Texture* tex : peekIcons) {
        if (tex && tex->valid()) {
            validPeek[peekCount++] = tex;
            if (peekCount >= 4) break;
        }
    }

    if (peekCount > 0) {
        // Recessed frosted pocket housing 2x2 mini rounded thumbnails
        const float insetX   = std::max(7.f, body.width * 0.085f);
        const float insetTop = std::max(7.f, body.height * 0.095f);
        const float insetBot = std::max(7.f, body.height * 0.095f);
        const nxui::Rect pocket{
            body.x + insetX, body.y + insetTop,
            std::max(16.f, body.width - insetX * 2.f),
            std::max(16.f, body.height - insetTop - insetBot)
        };
        const float pocketRad = std::max(6.f, rad * 0.58f);
        // Subtle inner pocket depth shadow at top edge + dark recessed bay
        ren.drawRoundedRect(pocket, nxui::Color(0.04f, 0.07f, 0.12f, 0.28f), pocketRad);
        ren.drawRoundedRect({pocket.x, pocket.y, pocket.width, std::min(10.f, pocket.height * 0.18f)},
                            nxui::Color(0.f, 0.f, 0.f, 0.14f), pocketRad);
        ren.drawRoundedRectOutline(pocket, nxui::Color(1.f, 1.f, 1.f, 0.28f), pocketRad, 1.f);

        const float pad = std::max(4.f, pocket.width * 0.055f);
        const float gap = std::max(4.f, pocket.width * 0.055f);
        const float cellSize = std::max(8.f, std::min(
            (pocket.width - pad * 2.f - gap) * 0.5f,
            (pocket.height - pad * 2.f - gap) * 0.5f));
        const float gridSpan = cellSize * 2.f + gap;
        const float gx0 = pocket.center().x - gridSpan * 0.5f;
        const float gy0 = pocket.center().y - gridSpan * 0.5f;
        const float miniRad = std::max(4.f, cellSize * 0.22f);

        for (int i = 0; i < 4; ++i) {
            const int col = i % 2;
            const int row = i / 2;
            const nxui::Rect cell{
                gx0 + static_cast<float>(col) * (cellSize + gap),
                gy0 + static_cast<float>(row) * (cellSize + gap),
                cellSize, cellSize
            };
            if (i < peekCount) {
                ren.drawRoundedRect({cell.x, cell.y + 1.8f, cell.width, cell.height},
                                    nxui::Color(0.f, 0.f, 0.f, 0.28f), miniRad);
                drawTextureCoverRounded(ren, validPeek[i], cell, miniRad);
                ren.drawRoundedRectOutline(cell, nxui::Color(1.f, 1.f, 1.f, 0.36f), miniRad, 1.f);
            } else {
                ren.drawRoundedRect(cell, nxui::Color(1.f, 1.f, 1.f, 0.11f), miniRad);
                ren.drawRoundedRectOutline(cell, nxui::Color(1.f, 1.f, 1.f, 0.18f), miniRad, 0.9f);
            }
        }

        // Tactile translucent front-flap lip hugging the lower edge of the folder sleeve
        const float lipH = std::max(12.f, body.height * 0.16f);
        const nxui::Rect frontLip{body.x + 1.5f, body.bottom() - lipH, body.width - 3.f, lipH};
        ren.drawRoundedRect(frontLip, entry.folderColorBot.withAlpha(0.42f), std::max(4.f, rad - 1.5f));
        ren.drawLine({frontLip.x + rad * 0.55f, frontLip.y + 0.5f},
                     {frontLip.right() - rad * 0.55f, frontLip.y + 0.5f},
                     nxui::Color(1.f, 1.f, 1.f, 0.30f), 1.1f);

        // Bottom-right badge pill: real console logo (for Switch/HB/Tico folders) + item count!
        const bool hasCount = entry.folderItemCount > 0;
        const std::string cnt = hasCount ? std::to_string(entry.folderItemCount) : "";
        const nxui::Vec2 cSz = hasCount ? fonts.micro.measure(cnt) : nxui::Vec2{0.f, 0.f};
        const float bh = 22.f;

        if (folderSp && folderBadgeAtlas && folderBadgeAtlas->valid() && folderSp->w > 0 && folderSp->h > 0) {
            const float aspect = static_cast<float>(folderSp->w) / static_cast<float>(folderSp->h);
            const float maxLH = (aspect < 1.55f) ? 14.5f : 12.5f;
            const float maxLW = (aspect < 1.55f) ? 16.f : std::min(40.f, std::max(22.f, body.width * 0.34f));
            const float lw = std::min(maxLW, maxLH * aspect);
            const float lh = lw / aspect;
            const float bw = hasCount
                ? std::max(40.f, 8.f + lw + 6.f + cSz.x + 8.f)
                : std::max(24.f, lw + 12.f);
            const nxui::Rect pill{body.right() - bw - 6.f, body.bottom() - bh - 6.f, bw, bh};
            ren.drawRoundedRect({pill.x, pill.y + 1.5f, pill.width, pill.height},
                                nxui::Color(0.f, 0.f, 0.f, 0.34f), bh * 0.5f);
            ren.drawRoundedRect(pill, nxui::Color(0x101520E4u), bh * 0.5f);
            ren.drawRoundedRectOutline(pill, nxui::Color(1.f, 1.f, 1.f, 0.38f), bh * 0.5f, 1.1f);
            const nxui::Rect src{
                static_cast<float>(folderSp->x), static_cast<float>(folderSp->y),
                static_cast<float>(folderSp->w), static_cast<float>(folderSp->h)
            };
            const float lx = hasCount ? (pill.x + 8.f) : (pill.center().x - lw * 0.5f);
            const float ly = pill.center().y - lh * 0.5f;
            ren.drawTextureSub(folderBadgeAtlas, src, {std::round(lx), std::round(ly), lw, lh}, nxui::Color::white());
            if (hasCount) {
                ren.drawText(cnt, {lx + lw + 6.f, pill.center().y - cSz.y * 0.5f - 0.5f},
                             &fonts.micro, nxui::Color::white());
            }
            return;
        }

        const float bw = hasCount ? std::max(38.f, 22.f + cSz.x + 8.f) : 22.f;
        const nxui::Rect pill{body.right() - bw - 6.f, body.bottom() - bh - 6.f, bw, bh};
        ren.drawRoundedRect({pill.x, pill.y + 1.5f, pill.width, pill.height},
                            nxui::Color(0.f, 0.f, 0.f, 0.30f), bh * 0.5f);
        ren.drawRoundedRect(pill, nxui::Color(0x101520DCu), bh * 0.5f);
        ren.drawRoundedRectOutline(pill, nxui::Color(1.f, 1.f, 1.f, 0.38f), bh * 0.5f, 1.1f);
        if (hasCount) {
            drawGlyphCentered(ren, fonts.icons, entry.folderGlyphCp,
                              {pill.x + 11.5f, pill.center().y}, nxui::Color::white(), 13.f);
            ren.drawText(cnt, {pill.x + 20.5f, pill.center().y - cSz.y * 0.5f - 0.5f},
                         &fonts.micro, nxui::Color::white());
        } else {
            drawGlyphCentered(ren, fonts.icons, entry.folderGlyphCp,
                              pill.center(), nxui::Color::white(), 13.f);
        }
        return;
    }

    // Console Logo folder cover (when Folder Cover Style = Compact Icon / Full-Color Logo / Minimal White, or empty folder)
    const nxui::Texture* coverAtlas = nullptr;
    const PlatformBadgeSprite* coverSp = activeFolderCoverSprite(folderLogo, coverAtlas);
    if (coverSp && coverAtlas && coverAtlas->valid() && coverSp->w > 0 && coverSp->h > 0) {
        const float aspect = static_cast<float>(coverSp->w) / static_cast<float>(coverSp->h);
        const float maxW = body.width * 0.78f;
        const float maxH = (aspect < 1.55f) ? (body.height * 0.50f) : (body.height * 0.38f);
        const float dw = std::min(maxW, maxH * aspect);
        const float dh = dw / aspect;
        const nxui::Rect dst{
            std::round(body.center().x - dw * 0.5f),
            std::round(body.center().y - dh * 0.5f - 3.f),
            dw, dh
        };
        if (coverSp->bgMode == 0) {
            const nxui::Rect plate = dst.expanded(11.f);
            const float prad = std::min(16.f, plate.height * 0.38f);
            ren.drawRoundedRect({plate.x, plate.y + 2.f, plate.width, plate.height},
                                nxui::Color(0.f, 0.f, 0.f, 0.25f), prad);
            ren.drawRoundedRect(plate, nxui::Color(0x121622D8u), prad);
            ren.drawRoundedRectOutline(plate, nxui::Color(1.f, 1.f, 1.f, 0.28f), prad, 1.1f);
        }
        const nxui::Rect src{
            static_cast<float>(coverSp->x), static_cast<float>(coverSp->y),
            static_cast<float>(coverSp->w), static_cast<float>(coverSp->h)
        };
        ren.drawTextureSub(coverAtlas, src, dst, nxui::Color::white());
    } else {
        drawGlyphCentered(ren, fonts.icons, entry.folderGlyphCp,
                          {body.center().x, body.center().y - 3.f},
                          nxui::Color::white(), r.width * 0.44f);
    }

    // Tiny subtle item count chip at bottom-right
    if (entry.folderItemCount > 0) {
        std::string cnt = std::to_string(entry.folderItemCount);
        nxui::Vec2 cSz = fonts.micro.measure(cnt);
        const float cw = std::max(22.f, cSz.x + 10.f);
        const float ch = 19.f;
        const nxui::Rect chip{body.right() - cw - 8.f, body.bottom() - ch - 7.f, cw, ch};
        ren.drawRoundedRect(chip, nxui::Color(0.f, 0.f, 0.f, 0.28f), ch * 0.5f);
        ren.drawText(cnt, {chip.x + (cw - cSz.x) * 0.5f, chip.y + (ch - cSz.y) * 0.5f - 0.5f},
                     &fonts.micro, nxui::Color::white());
    }
}

void drawChrysalisGameTile(nxui::Renderer& ren, const nxui::Rect& r,
                        const LibraryEntry& entry, bool focused, float pulseTime,
                        const ChrysalisPalette& pal, ChrysalisFonts& fonts,
                        bool isFavorite, int glassTarget,
                        bool isPlaying, bool showGiftWrap,
                        bool showPlatformBadge, uint8_t gameStatus) {
    const float rad = std::min(pal.tileRadius, r.width * 0.22f);

    if (focused) {
        drawMintGlowRing(ren, r, rad, pulseTime, pal);
    } else {
        drawShadow(ren, r, rad, pal.isDark ? 0.30f : 0.16f);
    }

    // Outer Chrysalis bezel frame (porcelain white in Light, dark slate in Dark, frosted glass in Glass mode)
    if (pal.useLiquidGlass && glassTarget >= 0) {
        ren.drawLiquidGlass(glassTarget, r, rad, pal.tileFrame, 0.72f, 0.1f);
        drawTopSpecularHighlight(ren, r, rad, 0.12f, 1.6f);
        ren.drawRoundedRectOutline(r, nxui::Color(1.f, 1.f, 1.f, 0.36f), rad, 1.3f);
    } else {
        ren.drawRoundedRect(r, pal.tileFrame, rad);
        drawSurfaceTopSpecular(ren, r, rad, pal, 0.32f, 0.12f, 1.6f);
        ren.drawRoundedRectOutline(r, pal.surfacePillBorder, rad, 1.f);
    }

    const float pad = std::max(4.f, r.width * 0.045f);
    const nxui::Rect inner = r.shrunk(pad);
    const float innerRad = std::max(6.f, rad - pad * 0.7f);

    if (showGiftWrap) {
        // Authentic 3DS-style tactile gift box with warm wrapping paper, satin ribbons & sculpted bow!
        const nxui::Color paperTop = pal.isDark ? nxui::Color(0x283146FFu) : nxui::Color(0xFFFDF8FFu);
        const nxui::Color paperBot = pal.isDark ? nxui::Color(0x1D2436FFu) : nxui::Color(0xEFEAE0FFu);
        ren.drawRoundedRect(inner, paperTop, innerRad);
        ren.drawRoundedRect({inner.x, inner.y + inner.height * 0.52f, inner.width, inner.height * 0.48f},
                            paperBot.withAlpha(0.75f), innerRad);
        // Subtle festive wrapping paper sheen band
        const nxui::Color sheen = pal.isDark ? nxui::Color(1.f, 1.f, 1.f, 0.05f) : nxui::Color(1.f, 1.f, 1.f, 0.42f);
        ren.drawRoundedRect({inner.x + inner.width * 0.14f, inner.y + 4.f, inner.width * 0.16f, inner.height - 8.f},
                            sheen, 6.f);

        // Satin crossing ribbons with crisp contact shadow + center silk sheen
        const float ribW = std::max(13.f, inner.width * 0.16f);
        const nxui::Color ribCol = nxui::Color(0xE8385CFFu);
        const nxui::Color ribHi  = nxui::Color(0xFF96AC88u);
        ren.drawRect({inner.center().x - ribW * 0.5f + 1.5f, inner.y + 1.f, ribW, inner.height - 2.f},
                     nxui::Color(0.f, 0.f, 0.f, 0.18f));
        ren.drawRect({inner.x + 1.f, inner.center().y - ribW * 0.5f + 2.f, inner.width - 2.f, ribW},
                     nxui::Color(0.f, 0.f, 0.f, 0.18f));
        ren.drawRect({inner.center().x - ribW * 0.5f, inner.y, ribW, inner.height}, ribCol);
        ren.drawRect({inner.x, inner.center().y - ribW * 0.5f, inner.width, ribW}, ribCol);
        ren.drawRect({inner.center().x - ribW * 0.14f, inner.y, ribW * 0.28f, inner.height}, ribHi);
        ren.drawRect({inner.x, inner.center().y - ribW * 0.14f, inner.width, ribW * 0.28f}, ribHi);
        ren.drawRoundedRectOutline(inner, nxui::Color(1.f, 1.f, 1.f, pal.isDark ? 0.22f : 0.65f), innerRad, 1.2f);

        // Sculpted 3DS satin bow sprite (graceful fallback to gift glyph if atlas missing)
        const float bowW = std::max(44.f, inner.width * 0.50f);
        const float bowH = bowW * 0.80f;
        const nxui::Rect bowRect{
            inner.center().x - bowW * 0.5f,
            inner.center().y - bowH * 0.48f,
            bowW, bowH
        };
        if (!drawUiIconContain(ren, UiIconId::GiftBow, bowRect)) {
            const float badgeR = std::max(18.f, inner.width * 0.20f);
            ren.drawCircle(inner.center(), badgeR, nxui::Color::white());
            ren.drawRoundedRectOutline({inner.center().x - badgeR, inner.center().y - badgeR, badgeR * 2.f, badgeR * 2.f},
                                       ribCol, badgeR, 2.2f);
            drawGlyphCentered(ren, fonts.icons, icon::kGift, inner.center(), ribCol, badgeR * 1.15f);
        }
        return;
    }

    if (entry.iconTex && entry.iconTex->valid()) {
        drawTextureCoverRounded(ren, entry.iconTex.get(), inner, innerRad);
    } else {
        // Sleek colored fallback tile with bold initials
        uint32_t hash = 2166136261u;
        for (char c : entry.title) hash = (hash ^ static_cast<uint8_t>(c)) * 16777619u;
        float hue = static_cast<float>(hash % 360) / 360.f;
        nxui::Color bg = nxui::Color::fromHSL(hue, 0.52f, pal.isDark ? 0.34f : 0.54f, 1.f);
        ren.drawRoundedRect(inner, bg, innerRad);

        const std::string init = utf8Initials(entry.title);
        nxui::Vec2 sz = fonts.heading.measure(init);
        ren.drawText(init, {inner.center().x - sz.x * 0.5f, inner.center().y - sz.y * 0.5f},
                     &fonts.heading, nxui::Color::white());
    }

    // Physical recessed bevel around icon artwork (subtle inner seat + crisp outer rim)
    ren.drawRoundedRectOutline(inner.expanded(0.6f),
                               pal.isDark ? nxui::Color(0.f, 0.f, 0.f, 0.38f) : nxui::Color(0.f, 0.f, 0.f, 0.14f),
                               innerRad + 0.5f, 1.2f);
    ren.drawRoundedRectOutline(inner,
                               pal.isDark ? nxui::Color(1.f, 1.f, 1.f, 0.18f) : nxui::Color(1.f, 1.f, 1.f, 0.42f),
                               innerRad, 1.f);

    // Subtle favorite heart pip in top-right corner
    if (isFavorite) {
        const nxui::Vec2 c{inner.right() - 13.f, inner.y + 13.f};
        ren.drawCircle({c.x, c.y + 1.2f}, 10.f, nxui::Color(0.f, 0.f, 0.f, 0.28f));
        ren.drawCircle(c, 10.f, nxui::Color(0xFF5A7EFFu));
        drawGlyphCentered(ren, fonts.icons, icon::kFavorite, c, nxui::Color::white(), 12.f);
    }

    // Authentic Nintendo Switch GameCard cartridge badge (solid when inserted, hollow outline when ejected!)
    if (entry.isGameCard) {
        const nxui::Rect gc{inner.x + 6.f, inner.y + 6.f, 22.f, 22.f};
        ren.drawRoundedRect({gc.x, gc.y + 1.5f, gc.width, gc.height},
                            nxui::Color(0.f, 0.f, 0.f, 0.34f), 6.5f);
        if (entry.gameCardInserted) {
            ren.drawRoundedRect(gc, pal.accentMint, 6.5f);
            ren.drawRoundedRectOutline(gc, nxui::Color(1.f, 1.f, 1.f, 0.42f), 6.5f, 1.f);
            if (!drawUiIconContain(ren, UiIconId::GameCardSolid, gc.shrunk(3.2f), nxui::Color::white())) {
                drawGlyphCentered(ren, fonts.icons, icon::kSdStorage, gc.center(), nxui::Color::white(), 14.f);
            }
        } else {
            ren.drawRoundedRect(gc, nxui::Color(0x141822DCu), 6.5f);
            ren.drawRoundedRectOutline(gc, nxui::Color(0xC2CCE0AAu), 6.5f, 1.1f);
            if (!drawUiIconContain(ren, UiIconId::GameCardOutline, gc.shrunk(3.2f), nxui::Color(0xD8E2F4EEu))) {
                drawGlyphCentered(ren, fonts.icons, icon::kSdStorage, gc.center(), nxui::Color(0xB8C2D4CCu), 13.f);
            }
        }
    }

    // Optional iiSU corner platform micro-badge (non-overlapping with GameCard icon)
    if (showPlatformBadge) {
        const float px = entry.isGameCard ? (inner.x + 31.f) : (inner.x + 6.f);
        const bool isRetro = !entry.ticoSystem.empty();
        const bool isHb = !isRetro && (entry.platform == "Homebrew" || (!entry.hasConsoleOverride && entry.kind == EntryKind::HomebrewNro));
        const std::string& tag = !entry.ticoSystem.empty() ? entry.ticoSystem : entry.platform;
        drawPlatformMicroBadge(ren, fonts.micro, px, inner.y + 6.f, tag, isHb, isRetro);
    }

    // Pulsing accent "PLAYING" pill + subtle backlit perimeter aura on currently suspended software
    if (isPlaying) {
        const float pulse = 0.78f + 0.22f * std::sin(pulseTime * 4.2f);
        ren.drawRoundedRectOutline(r.expanded(2.5f), pal.accentMint.withAlpha(0.32f * pulse), rad + 2.5f, 2.8f);
        const float ph = 21.f;
        const float pw = std::min(inner.width - 10.f, 84.f);
        const nxui::Rect pp{inner.center().x - pw * 0.5f, inner.bottom() - ph - 6.f, pw, ph};
        ren.drawRoundedRect(pp, nxui::Color(0x0E131CE2u), ph * 0.5f);
        ren.drawRoundedRectOutline(pp, pal.accentMint.withAlpha(0.85f * pulse), ph * 0.5f, 1.3f);
        const float dotX = pp.x + 11.f;
        ren.drawCircle({dotX, pp.center().y}, 4.8f, pal.accentMint.withAlpha(0.28f * pulse));
        ren.drawCircle({dotX, pp.center().y}, 3.1f, pal.accentMint);
        nxui::Vec2 psz = fonts.micro.measure("PLAYING");
        ren.drawText("PLAYING", {dotX + 7.f, pp.center().y - psz.y * 0.5f - 0.5f},
                     &fonts.micro, nxui::Color::white());
    }
    (void)gameStatus; // Keep game icons clean; full-size status pill is shown in the hero/info bar
}

void drawTopStatusPills(nxui::Renderer& ren, const SystemStatusSnapshot& status,
                        const std::string& profileName, const nxui::Texture* avatar,
                        int totalGames, int raPoints,
                        const ChrysalisPalette& pal, ChrysalisFonts& fonts, int glassTarget,
                        bool discordOnline, int friendsOnline, int unreadDms,
                        bool showSocTemp) {
    // ── Top-Left Profile + Live Discord Social Pill (exact Chrysalis discord_social.png!) ──
    const std::string gamesStr = std::to_string(totalGames);
    const std::string ptsStr   = raPoints > 0 ? std::to_string(raPoints) : "";
    const std::string shortName = ellipsize(profileName, fonts.small, 110.f);
    const std::string onStr  = std::to_string(friendsOnline);
    const std::string dmStr  = std::to_string(unreadDms);

    float lw = 14.f + 26.f + 8.f + 34.f + 10.f;
    if (discordOnline) {
        lw += 20.f + fonts.small.measure(onStr).x + 14.f
            + 20.f + fonts.small.measure(dmStr).x + 14.f;
        if (unreadDms > 0) lw += 10.f;
    } else {
        lw += fonts.small.measure(shortName).x + 14.f
            + 18.f + 4.f + fonts.small.measure(gamesStr).x + 14.f;
        if (!ptsStr.empty())
            lw += 12.f + 18.f + 4.f + fonts.small.measure(ptsStr).x;
    }

    const nxui::Rect leftPill{26.f, 18.f, lw, 46.f};
    drawSurface(ren, leftPill, 23.f, pal, glassTarget);

    float cx = leftPill.x + 12.f;
    const float cy = leftPill.center().y;
    cx += drawButtonChip(ren, cx, cy, "L", pal, fonts) + 8.f;

    // Circular profile/Discord avatar with mint ring (+ online status pip when Discord live)
    const nxui::Rect avRect{cx, cy - 16.f, 32.f, 32.f};
    ren.drawCircle(avRect.center(), 17.5f, discordOnline ? nxui::Color(0x5865F2CCu) : pal.accentMint.withAlpha(0.75f));
    if (avatar && avatar->valid()) {
        drawTextureCoverRounded(ren, avatar, avRect, 16.f);
    } else {
        ren.drawCircle(avRect.center(), 16.f, pal.accentMint);
        drawGlyphCentered(ren, fonts.icons, icon::kPerson, avRect.center(), nxui::Color::white(), 20.f);
    }
    if (discordOnline) {
        // Real Discord Clyde badge nestled cleanly on the avatar ring
        const nxui::Vec2 dc{avRect.right() - 2.f, avRect.bottom() - 2.f};
        ren.drawCircle(dc, 8.2f, pal.cardBg);
        ren.drawCircle(dc, 6.8f, nxui::Color(0x5865F2FFu));
        if (!drawUiIconContain(ren, UiIconId::BrandDiscord,
                               {dc.x - 4.8f, dc.y - 4.8f, 9.6f, 9.6f}, nxui::Color::white())) {
            ren.drawCircle(dc, 4.3f, pal.accentMint);
        }
    }
    cx += 40.f;

    if (discordOnline) {
        // Purple Friends Online (exact Chrysalis top bar!)
        drawGlyphCentered(ren, fonts.icons, icon::kGroup, {cx + 8.f, cy},
                          nxui::Color(0x7A68F8FFu), 19.f);
        cx += 21.f;
        nxui::Vec2 oSz = fonts.small.measure(onStr);
        ren.drawText(onStr, {cx, cy - oSz.y * 0.5f - 0.5f}, &fonts.small, nxui::Color(0x7A68F8FFu));
        cx += oSz.x + 14.f;

        // Warm Orange Messages / Unread Counter (highlighted pill when > 0!)
        nxui::Vec2 dSz = fonts.small.measure(dmStr);
        if (unreadDms > 0) {
            const nxui::Rect badge{cx - 6.f, cy - 13.f, 22.f + dSz.x + 12.f, 26.f};
            ren.drawRoundedRect(badge, pal.badgeTrophy.withAlpha(0.18f), 13.f);
            ren.drawRoundedRectOutline(badge, pal.badgeTrophy.withAlpha(0.75f), 13.f, 1.2f);
        }
        drawGlyphCentered(ren, fonts.icons, icon::kChat, {cx + 8.f, cy},
                          pal.badgeTrophy, 18.f);
        cx += 21.f;
        ren.drawText(dmStr, {cx, cy - dSz.y * 0.5f - 0.5f}, &fonts.small, pal.badgeTrophy);
    } else {
        nxui::Vec2 nSz = fonts.small.measure(shortName);
        ren.drawText(shortName, {cx, cy - nSz.y * 0.5f - 0.5f}, &fonts.small, pal.textPrimary);
        cx += nSz.x + 14.f;

        drawGlyphCentered(ren, fonts.icons, icon::kGamepad, {cx + 8.f, cy},
                          nxui::Color(0x7A68F8FFu), 18.f);
        cx += 20.f;
        nxui::Vec2 gSz = fonts.small.measure(gamesStr);
        ren.drawText(gamesStr, {cx, cy - gSz.y * 0.5f - 0.5f}, &fonts.small, nxui::Color(0x7A68F8FFu));
        cx += gSz.x;

        if (!ptsStr.empty()) {
            cx += 12.f;
            drawGlyphCentered(ren, fonts.icons, icon::kTrophy, {cx + 8.f, cy},
                              pal.badgeTrophy, 18.f);
            cx += 20.f;
            nxui::Vec2 pSz = fonts.small.measure(ptsStr);
            ren.drawText(ptsStr, {cx, cy - pSz.y * 0.5f - 0.5f}, &fonts.small, pal.badgeTrophy);
        }
    }

    // ── Top-Right Status Pill (Horizon OS Live Controller + Wi-Fi + Battery + Clock) ──
    char battBuf[16]{};
    std::snprintf(battBuf, sizeof(battBuf), "%d%%", status.batteryPercent);
    std::string battStr(battBuf);

    nxui::Vec2 clkSz  = fonts.body.measure(status.clockText);
    nxui::Vec2 battSz = fonts.small.measure(battStr);
    const float rw = 14.f + 26.f + 8.f + 28.f + 10.f + 22.f + 11.f + 30.f + 6.f + battSz.x + 14.f + clkSz.x + 16.f;
    const nxui::Rect rightPill{1280.f - 26.f - rw, 18.f, rw, 46.f};
    drawSurface(ren, rightPill, 23.f, pal, glassTarget);

    float rx = rightPill.x + 12.f;
    rx += drawButtonChip(ren, rx, cy, "R", pal, fonts) + 8.f;

    // Live Switch Handheld / Dual Joy-Con / Pro Controller icon tinted with real physical Joy-Con colors!
    rx += drawControllerIcon(ren, rx, cy, status, pal, 0.96f) + 10.f;

    // Live 4-bar Wi-Fi signal strength meter (reflects actual nifm signal strength 0..3!)
    const nxui::Color wifiCol = status.wifiConnected
        ? nxui::Color(0x49B6F7FFu)
        : pal.textMuted;
    drawWifiSignal(ren, rx, cy, status.wifiConnected, status.wifiStrength, wifiCol, pal.textMuted);
    rx += 31.f;

    // Live proportional Switch-style horizontal Battery gauge + %
    const nxui::Color battCol = status.charging
        ? nxui::Color(0xF6B338FFu)
        : (status.batteryPercent <= 15 ? nxui::Color(0xF25C68FFu) : pal.accentMint);
    const nxui::Color battFrame = pal.isDark
        ? nxui::Color(1.f, 1.f, 1.f, 0.72f)
        : nxui::Color(0.18f, 0.22f, 0.30f, 0.72f);
    drawBatteryGauge(ren, rx, cy, status.batteryPercent, status.charging, battCol, battFrame);
    rx += 32.f;
    ren.drawText(battStr, {rx, cy - battSz.y * 0.5f - 0.5f}, &fonts.small, pal.textSecondary);
    rx += battSz.x + 14.f;

    // Crisp Clock
    ren.drawText(status.clockText, {rx, cy - clkSz.y * 0.5f - 0.5f}, &fonts.body, pal.textPrimary);

    // Optional subtle SoC Temp + GPU MHz pill nestled cleanly left of top-right status pill
    if (showSocTemp && (status.socTempC > 0 || status.gpuMhz > 0)) {
        char thBuf[32]{};
        if (status.socTempC > 0 && status.gpuMhz > 0)
            std::snprintf(thBuf, sizeof(thBuf), "%dC · %dMHz", status.socTempC, status.gpuMhz);
        else if (status.socTempC > 0)
            std::snprintf(thBuf, sizeof(thBuf), "%dC", status.socTempC);
        else
            std::snprintf(thBuf, sizeof(thBuf), "%dMHz", status.gpuMhz);
        nxui::Vec2 tsz = fonts.small.measure(thBuf);
        const float tw = tsz.x + 28.f;
        const nxui::Rect tp{rightPill.x - tw - 10.f, 22.f, tw, 38.f};
        drawSurface(ren, tp, 19.f, pal, glassTarget);
        const nxui::Color tempCol = (status.socTempC >= 60) ? nxui::Color(0xF25C68FFu)
                                  : (status.socTempC >= 48) ? pal.badgeTrophy : pal.accentMint;
        ren.drawText(thBuf, {tp.center().x - tsz.x * 0.5f, tp.center().y - tsz.y * 0.5f - 0.5f},
                     &fonts.small, tempCol);
    }
}

DockLayout computeDockLayout(float screenW, float screenH) {
    DockLayout out{};
    constexpr int kCount = 8;
    constexpr float kItem = 45.f;
    constexpr float kGap = 10.f;
    constexpr float kPadX = 16.f;
    const float pillW = kPadX * 2.f + kCount * kItem + (kCount - 1) * kGap;
    const float pillH = 57.f;
    out.pillRect = {(screenW - pillW) * 0.5f, screenH - pillH - 12.f, pillW, pillH};
    for (int i = 0; i < kCount; ++i) {
        float ix = out.pillRect.x + kPadX + i * (kItem + kGap);
        float iy = out.pillRect.y + (pillH - kItem) * 0.5f;
        out.itemRects[i] = {ix, iy, kItem, kItem};
    }
    return out;
}

void drawDockSlotPod(nxui::Renderer& ren, const nxui::Rect& ir,
                     const DockRenderSlot& slot, bool active,
                     HomeLayoutMode layoutMode, VisualMode visualMode,
                     const ChrysalisPalette& pal, ChrysalisFonts& fonts,
                     bool showUpdateBadge, int overrideDockStyle) {
    // 1. Custom Homebrew .nro app shortcut: circular real app icon inside a crisp glossy rim!
    if (slot.action == DockAction::HomebrewApp) {
        const float r = ir.width * 0.5f;
        ren.drawCircle({ir.center().x, ir.center().y + 1.5f}, r, nxui::Color(0.f, 0.f, 0.f, 0.28f));
        if (slot.customIcon && slot.customIcon->valid()) {
            drawTextureCoverRounded(ren, slot.customIcon, ir, r);
            ren.drawRoundedRectOutline(ir, nxui::Color(1.f, 1.f, 1.f, 0.52f), r, 1.6f);
        } else {
            ren.drawCircle(ir.center(), r, nxui::Color(0x1EC98EFFu));
            ren.drawRoundedRectOutline(ir, nxui::Color(1.f, 1.f, 1.f, 0.45f), r, 1.4f);
            const std::string init = utf8Initials(slot.label.empty() ? "HB" : slot.label);
            if (fonts.small.valid() && !init.empty()) {
                const nxui::Vec2 sz = fonts.small.measure(init);
                ren.drawText(init, {ir.center().x - sz.x * 0.5f, ir.center().y - sz.y * 0.5f - 0.5f},
                             &fonts.small, nxui::Color::white());
            } else {
                drawGlyphCentered(ren, fonts.icons, icon::kCode, ir.center(), nxui::Color::white(),
                                  active ? 22.f : 19.f);
            }
        }
        return;
    }

    // 2. Sculpted 2x Retina pods for primary built-in actions, sleek color pods for bonus actions
    uint32_t glyph = icon::kApps;
    nxui::Color bg = pal.accentMint;
    nxui::Color fg = nxui::Color::white();
    bool hasPod = true;
    UiIconId pod = UiIconId::DockHome;

    switch (slot.action) {
        case DockAction::Home:
            glyph = icon::kApps; bg = pal.accentMint.withAlpha(0.22f); fg = pal.accentMint;
            pod = UiIconId::DockHome;
            break;
        case DockAction::LayoutCycle:
            bg = nxui::Color(0x557CF8FFu);
            switch (layoutMode) {
                case HomeLayoutMode::HeroShelf:    glyph = icon::kGridView;   pod = UiIconId::DockGrid;      break;
                case HomeLayoutMode::FullGrid:     glyph = icon::kHeroView;   pod = UiIconId::DockCoverFlow; break;
                case HomeLayoutMode::CinemaCovers: glyph = icon::kFullscreen; pod = UiIconId::DockHero;      break;
                case HomeLayoutMode::DeckStage:    glyph = icon::kHeroView;   pod = UiIconId::DockHero;      break;
            }
            break;
        case DockAction::Snapshots:
            glyph = icon::kSnapshots; bg = nxui::Color(0xFF6B8BFFu); pod = UiIconId::DockSnapshots;
            break;
        case DockAction::Eshop:
            glyph = icon::kEshop; bg = nxui::Color(0xFF7B24FFu); pod = UiIconId::DockEshop;
            break;
        case DockAction::Browser:
            glyph = icon::kBrowser; bg = nxui::Color(0x2D8CFFFFu); pod = UiIconId::DockBrowser;
            break;
        case DockAction::Music:
            glyph = icon::kMusic; bg = nxui::Color(0xFF3E52FFu); pod = UiIconId::DockYtMusic;
            break;
        case DockAction::VisualMode:
            bg = nxui::Color(0x8C62F8FFu);
            if (visualMode == VisualMode::Light) {
                glyph = icon::kSun;  pod = UiIconId::DockVisualLight;
            } else if (visualMode == VisualMode::Dark) {
                glyph = icon::kMoon; pod = UiIconId::DockVisualDark;
            } else {
                glyph = icon::kBlur; pod = UiIconId::DockVisualGlass;
            }
            break;
        case DockAction::Settings:
            glyph = icon::kSettings; bg = nxui::Color(0x24C992FFu); pod = UiIconId::DockSettings;
            break;
        case DockAction::PowerMenu:
            glyph = icon::kPower; bg = nxui::Color(0xE84C5CFFu); hasPod = false;
            break;
        case DockAction::PickForMe:
            glyph = icon::kShuffle; bg = nxui::Color(0xA45CEEFFu); hasPod = false;
            break;
        case DockAction::ActivityLog:
            glyph = icon::kBarChart; bg = nxui::Color(0x24A8D8FFu); hasPod = false;
            break;
        case DockAction::QuickDrawer:
            glyph = icon::kTune; bg = nxui::Color(0x4E74E8FFu); hasPod = false;
            break;
        default:
            break;
    }

    const int effDockStyle = (overrideDockStyle >= 0) ? overrideDockStyle : s_dockIconStyle;
    if (effDockStyle == 1) {
        // Authentic Classic Old Chrysalis bottom dock icons: clean flat circle + crisp Material glyph
        const float r = ir.width * 0.5f;
        const nxui::Color flatBg = (slot.action == DockAction::Home) ? pal.accentMint.withAlpha(0.18f) : bg;
        ren.drawCircle(ir.center(), r, flatBg);
        drawGlyphCentered(ren, fonts.icons, glyph, ir.center(), fg,
                          std::min(active ? 24.f : 21.f, ir.width * 0.54f));
    } else if (!hasPod || !drawUiIconContain(ren, pod, ir.expanded(1.f), nxui::Color::white())) {
        const float r = ir.width * 0.5f;
        ren.drawCircle({ir.center().x, ir.center().y + 1.5f}, r, nxui::Color(0.f, 0.f, 0.f, 0.24f));
        ren.drawCircle(ir.center(), r, bg);
        ren.drawRoundedRectOutline(ir, nxui::Color(1.f, 1.f, 1.f, 0.40f), r, 1.4f);
        drawGlyphCentered(ren, fonts.icons, glyph, ir.center(), fg, std::min(active ? 23.f : 20.f, ir.width * 0.52f));
    }

    if (slot.action == DockAction::Settings && showUpdateBadge) {
        const nxui::Vec2 bc{ir.right() - 4.5f, ir.y + 4.5f};
        ren.drawCircle(bc, 6.8f, pal.cardBg);
        ren.drawCircle(bc, 5.0f, nxui::Color(0xFF5A6EFFu));
    }
}

void drawBottomDock(nxui::Renderer& ren, const DockLayout& layout,
                    int focusedIdx, bool dockFocused,
                    HomeLayoutMode layoutMode, VisualMode visualMode,
                    const ChrysalisPalette& pal, ChrysalisFonts& fonts, int glassTarget,
                    const DockIconSet* dockIcons,
                    bool settingsBadge,
                    const DockRenderSlot* customSlots) {
    drawSurface(ren, layout.pillRect, layout.pillRect.height * 0.5f, pal, glassTarget,
                pal.useLiquidGlass ? nullptr : &pal.dockBg);

    static const DockAction kDefaultActions[8] = {
        DockAction::Home, DockAction::LayoutCycle, DockAction::Snapshots, DockAction::Eshop,
        DockAction::Browser, DockAction::Music, DockAction::VisualMode, DockAction::Settings,
    };

    const char* layoutLabel = "Grid View";
    switch (layoutMode) {
        case HomeLayoutMode::HeroShelf:    layoutLabel = "Grid View";         break;
        case HomeLayoutMode::FullGrid:     layoutLabel = "Cover Flow";        break;
        case HomeLayoutMode::CinemaCovers: layoutLabel = "PlayStation (Top)"; break;
        case HomeLayoutMode::DeckStage:    layoutLabel = "Hero View";         break;
    }

    (void)dockIcons;
    for (int i = 0; i < 8; ++i) {
        DockRenderSlot slot{};
        if (customSlots) {
            slot = customSlots[i];
        } else {
            slot.action = kDefaultActions[i];
        }

        std::string tipLabel = slot.label;
        if (tipLabel.empty()) {
            if (slot.action == DockAction::LayoutCycle) {
                tipLabel = layoutLabel;
            } else {
                tipLabel = Config::dockActionName(slot.action);
            }
        }

        const bool active = dockFocused && (focusedIdx == i);
        nxui::Rect ir = active ? layout.itemRects[i].expanded(3.5f) : layout.itemRects[i];
        if (active) ir.y -= 2.5f;

        drawDockSlotPod(ren, ir, slot, active, layoutMode, visualMode, pal, fonts, settingsBadge);

        if (active) {
            ren.drawRoundedRectOutline(ir.expanded(2.f), pal.accentMint,
                                       (ir.width + 4.f) * 0.5f, 3.2f);
        }

        // Cute floating 3DS/Wii U tooltip pill right above focused dock icon!
        if (active && !tipLabel.empty()) {
            const std::string fit = ellipsize(tipLabel, fonts.micro, 180.f);
            nxui::Vec2 lsz = fonts.micro.measure(fit);
            const float tw = lsz.x + 18.f;
            const float tx = std::clamp(ir.center().x - tw * 0.5f, 16.f, 1280.f - tw - 16.f);
            const nxui::Rect tip{tx, layout.pillRect.y - 29.f, tw, 23.f};
            ren.drawRoundedRect(tip, nxui::Color(0x161B24E6u), 11.5f);
            ren.drawRoundedRectOutline(tip, pal.accentMint.withAlpha(0.8f), 11.5f, 1.f);
            ren.drawText(fit, {tip.center().x - lsz.x * 0.5f, tip.center().y - lsz.y * 0.5f - 0.5f},
                         &fonts.micro, nxui::Color::white());
        }
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// v2.0 Tactile Retro-Modern Primitives & Reusable Widgets
// ═════════════════════════════════════════════════════════════════════════════

void drawPlatformMicroBadge(nxui::Renderer& r, nxui::Font& font,
                            float x, float y,
                            const std::string& platformTag,
                            bool isHomebrew, bool isRetro) {
    const PlatformBadgeStyle st = resolvePlatformBadge(platformTag, isHomebrew, isRetro);
    const nxui::Texture* badgeAtlas = nullptr;
    const PlatformBadgeSprite* sp = activePlatformSprite(st.logoId, badgeAtlas);

    if (sp && badgeAtlas && badgeAtlas->valid() && sp->w > 0 && sp->h > 0) {
        const float aspect = static_cast<float>(sp->w) / static_cast<float>(sp->h);
        const bool isCompactMark = (aspect < 1.55f);
        const float bh = 20.f;
        const float rad = 6.5f;
        const float maxLogoH = isCompactMark ? 14.5f : 13.5f;
        const float maxLogoW = (s_badgeStyle == 0 && isCompactMark) ? 17.5f : 54.f;
        const float drawW = std::min(maxLogoW, maxLogoH * aspect);
        const float drawH = drawW / aspect;
        const float padX  = isCompactMark ? 4.5f : 5.5f;
        const float bw    = std::max(22.f, std::ceil(drawW + padX * 2.f));
        const nxui::Rect badge{x, y, bw, bh};

        // Crisp drop shadow + dark frosted glass (Color style/emblems) OR platform-colored pill (White style/emblems)
        r.drawRoundedRect({badge.x, badge.y + 1.5f, badge.width, badge.height},
                          nxui::Color(0.f, 0.f, 0.f, 0.38f), rad);
        if (sp->bgMode == 0) {
            r.drawRoundedRect(badge, nxui::Color(0x12151FE6u), rad);
            r.drawRoundedRectOutline(badge, nxui::Color(1.f, 1.f, 1.f, 0.30f), rad, 1.f);
        } else {
            r.drawRoundedRect(badge, st.color, rad);
            r.drawRoundedRectOutline(badge, nxui::Color(1.f, 1.f, 1.f, 0.44f), rad, 1.f);
        }

        const nxui::Rect src{
            static_cast<float>(sp->x), static_cast<float>(sp->y),
            static_cast<float>(sp->w), static_cast<float>(sp->h)
        };
        const nxui::Rect dst{
            std::round(badge.center().x - drawW * 0.5f),
            std::round(badge.center().y - drawH * 0.5f),
            drawW, drawH
        };
        r.drawTextureSub(badgeAtlas, src, dst, nxui::Color::white());
        return;
    }

    // Classic Text style (or graceful fallback if PNG atlas is absent / unknown platform)
    const nxui::Vec2 tsz = font.valid() ? font.measure(st.label) : nxui::Vec2{14.f, 11.f};
    const float sc = (tsz.y > 13.5f && tsz.y > 1.f) ? (11.5f / tsz.y) : 1.0f;
    const float bh = 18.f;
    const float bw = std::max(20.f, tsz.x * sc + 8.f);
    const float rad = 6.f;
    const nxui::Rect badge{x, y, bw, bh};

    // Crisp drop shadow + vibrant colored pill + hairline white rim
    r.drawRoundedRect({badge.x, badge.y + 1.5f, badge.width, badge.height},
                      nxui::Color(0.f, 0.f, 0.f, 0.36f), rad);
    r.drawRoundedRect(badge, st.color, rad);
    r.drawRoundedRectOutline(badge, nxui::Color(1.f, 1.f, 1.f, 0.42f), rad, 1.f);

    if (font.valid()) {
        const float tx = badge.center().x - (tsz.x * sc) * 0.5f;
        const float ty = badge.center().y - (tsz.y * sc) * 0.5f - 0.5f;
        r.drawText(st.label, {tx, ty}, &font, nxui::Color::white(), sc);
    }
}

void drawGameStatusBadge(nxui::Renderer& r, nxui::Font& font,
                         float x, float y,
                         uint8_t status, bool compact) {
    StatusBadgeMetrics m{};
    if (!resolveStatusBadge(font, status, compact, m)) return;

    const float rad = m.height * 0.5f;
    const nxui::Rect badge{x, y, m.width, m.height};

    r.drawRoundedRect({badge.x, badge.y + 1.5f, badge.width, badge.height},
                      nxui::Color(0.f, 0.f, 0.f, 0.32f), rad);
    r.drawRoundedRect(badge, m.bg, rad);
    r.drawRoundedRectOutline(badge, m.border, rad, 1.f);

    const float textW = m.textSz.x * m.scale;
    const float textH = m.textSz.y * m.scale;
    if (!compact) {
        const float dotR = 3.0f;
        const float contentW = dotR * 2.f + 5.f + textW;
        const float startX = badge.center().x - contentW * 0.5f;
        r.drawCircle({startX + dotR, badge.center().y}, dotR, nxui::Color(1.f, 1.f, 1.f, 0.92f));
        if (font.valid()) {
            r.drawText(m.label, {startX + dotR * 2.f + 5.f, badge.center().y - textH * 0.5f - 0.5f},
                       &font, nxui::Color::white(), m.scale);
        }
    } else if (font.valid()) {
        r.drawText(m.label, {badge.center().x - textW * 0.5f, badge.center().y - textH * 0.5f - 0.5f},
                   &font, nxui::Color::white(), m.scale);
    }
}

void drawSectionCard(nxui::Renderer& r, nxui::Font& font,
                     const ChrysalisPalette& pal, const nxui::Rect& rect,
                     const char* headerTitle) {
    if (rect.width <= 4.f || rect.height <= 4.f) return;
    const float rad = std::min(pal.cardRadius, 18.f);

    drawShadow(r, rect, rad, pal.isDark ? 0.24f : 0.11f);
    r.drawRoundedRect(rect, pal.cardBg, rad);
    drawSurfaceTopSpecular(r, rect, rad, pal, 0.30f, 0.12f, 1.6f);
    if (!pal.isDark && rect.width >= 28.f && rect.height >= 24.f) {
        r.drawRoundedRectOutline(rect.shrunk(1.f), nxui::Color(1.f, 1.f, 1.f, 0.48f),
                                 std::max(0.f, rad - 1.f), 1.f);
    }
    r.drawRoundedRectOutline(rect, pal.surfacePillBorder, rad, 1.1f);

    if (headerTitle && headerTitle[0] != '\0' && rect.height >= 36.f) {
        const std::string upper = toUpperAscii(headerTitle);
        const float pipX = rect.x + 16.f;
        const float pipY = rect.y + 12.f;
        const float pipH = 13.f;
        r.drawRoundedRect({pipX, pipY, 3.5f, pipH}, pal.accentMint, 1.75f);

        if (font.valid()) {
            const nxui::Vec2 sz = font.measure(upper);
            const float sc = (sz.y > 14.5f && sz.y > 1.f) ? (12.5f / sz.y) : 1.0f;
            const float maxW = std::max(24.f, rect.width - 42.f);
            const std::string fit = (sz.x * sc > maxW) ? ellipsize(upper, font, maxW / sc) : upper;
            const nxui::Color hdrCol = nxui::Color::lerp(pal.textSecondary, pal.accentMint, 0.22f);
            r.drawText(fit, {pipX + 10.f, pipY + (pipH - sz.y * sc) * 0.5f - 0.5f},
                       &font, hdrCol, sc);
        }

        if (rect.height >= 44.f) {
            r.drawRect({rect.x + 14.f, rect.y + 33.f, std::max(0.f, rect.width - 28.f), 1.f},
                       pal.cardDivider);
        }
    }
}

void drawSectionCard(nxui::Renderer& r, nxui::Font& font,
                     const ChrysalisTheme& t, const nxui::Rect& rect,
                     const char* headerTitle) {
    drawSectionCard(r, font, t.palette(), rect, headerTitle);
}

void drawPillToggle(nxui::Renderer& r, const ChrysalisPalette& pal,
                    float x, float y, bool on,
                    float animT, bool focused) {
    constexpr float kW = 46.f;
    constexpr float kH = 24.f;
    constexpr float kRad = kH * 0.5f;
    const float p = (animT >= 0.f) ? std::clamp(animT, 0.f, 1.f) : (on ? 1.f : 0.f);
    const nxui::Rect track{x, y, kW, kH};

    if (focused) {
        r.drawRoundedRectOutline(track.expanded(3.f), pal.accentMint.withAlpha(0.32f), kRad + 3.f, 3.2f);
    }

    const nxui::Color offBg = pal.isDark ? nxui::Color(0x393F4DFFu) : nxui::Color(0xCBD3E2FFu);
    const nxui::Color trackCol = nxui::Color::lerp(offBg, pal.accentMint, p);
    r.drawRoundedRect(track, trackCol, kRad);
    drawSurfaceTopSpecular(r, track, kRad, pal, 0.24f, 0.12f, 1.4f);

    const nxui::Color rimCol = focused
        ? pal.accentMint.lighter(1.15f)
        : nxui::Color::lerp(pal.surfacePillBorder, pal.accentMint.lighter(1.16f).withAlpha(0.65f), p);
    r.drawRoundedRectOutline(track, rimCol, kRad, focused ? 1.5f : 1.0f);

    const float thumbR = 9.f;
    const float cx = nxui::lerpf(x + 12.f, x + kW - 12.f, p);
    const float cy = y + kH * 0.5f;

    if (p > 0.08f) {
        r.drawCircle({cx, cy}, thumbR + 2.0f, pal.accentMint.lighter(1.25f).withAlpha(0.34f * p));
    }
    r.drawCircle({cx, cy + 1.2f}, thumbR + 0.3f, nxui::Color(0.f, 0.f, 0.f, 0.24f));
    r.drawCircle({cx, cy}, thumbR, nxui::Color::white());
    r.drawRoundedRectOutline({cx - thumbR, cy - thumbR, thumbR * 2.f, thumbR * 2.f},
                             nxui::Color(0.f, 0.f, 0.f, 0.12f), thumbR, 0.9f);
}

void drawPillToggle(nxui::Renderer& r, const ChrysalisTheme& t,
                    float x, float y, bool on,
                    float animT, bool focused) {
    drawPillToggle(r, t.palette(), x, y, on, animT, focused);
}

void drawSliderBar(nxui::Renderer& r, nxui::Font& font,
                   const ChrysalisPalette& pal, const nxui::Rect& barRect,
                   float value01, const char* labelRight,
                   bool focused) {
    if (barRect.width < 20.f || barRect.height < 6.f) return;
    const float val = std::clamp(value01, 0.f, 1.f);

    char pctBuf[16]{};
    std::string labelStr;
    if (labelRight && labelRight[0] != '\0') {
        labelStr = labelRight;
    } else {
        std::snprintf(pctBuf, sizeof(pctBuf), "%d%%", static_cast<int>(std::round(val * 100.f)));
        labelStr = pctBuf;
    }

    const bool showBadge = font.valid() && (barRect.width >= 96.f);
    nxui::Vec2 lsz = showBadge ? font.measure(labelStr) : nxui::Vec2{};
    const float lScale = (showBadge && lsz.y > 14.5f && lsz.y > 1.f) ? (12.5f / lsz.y) : 1.0f;
    const float badgeW = showBadge ? std::max(44.f, lsz.x * lScale + 14.f) : 0.f;
    const float badgeGap = showBadge ? 12.f : 0.f;

    const float knobPad = 9.f;
    const float trackX = barRect.x + knobPad;
    const float trackW = std::max(18.f, barRect.width - knobPad * 2.f - badgeW - badgeGap);
    const float trackH = std::clamp(barRect.height * 0.34f, 6.f, 10.f);
    const float trackY = barRect.center().y - trackH * 0.5f;
    const float trackRad = trackH * 0.5f;
    const nxui::Rect track{trackX, trackY, trackW, trackH};

    const nxui::Color trackBg = pal.isDark ? nxui::Color(0x363C4AFFu) : nxui::Color(0xD2DAE8FFu);
    r.drawRoundedRect(track, trackBg, trackRad);
    r.drawRoundedRectOutline(track, pal.surfacePillBorder, trackRad, 0.9f);

    if (val > 0.004f) {
        const float fillW = std::clamp(trackW * val, trackH, trackW);
        const nxui::Rect fill{trackX, trackY, fillW, trackH};
        r.drawRoundedRect(fill, pal.accentMint, trackRad);
        drawSurfaceTopSpecular(r, fill, trackRad, pal, 0.24f, 0.12f, 1.4f);
    }

    // Circular knob
    const float knobR = focused ? 9.5f : 8.0f;
    const nxui::Vec2 knobC{trackX + trackW * val, barRect.center().y};
    if (focused) {
        r.drawCircle(knobC, knobR + 4.5f, pal.accentMint.withAlpha(0.28f));
    }
    r.drawCircle({knobC.x, knobC.y + 1.4f}, knobR + 0.4f, nxui::Color(0.f, 0.f, 0.f, 0.26f));
    r.drawCircle(knobC, knobR, nxui::Color::white());
    r.drawRoundedRectOutline({knobC.x - knobR, knobC.y - knobR, knobR * 2.f, knobR * 2.f},
                             pal.accentMint, knobR, focused ? 2.4f : 1.8f);

    // Right value pill badge
    if (showBadge) {
        const float bh = 22.f;
        const nxui::Rect badge{barRect.right() - badgeW, barRect.center().y - bh * 0.5f, badgeW, bh};
        const nxui::Color badgeBg = focused
            ? pal.accentMint.withAlpha(pal.isDark ? 0.24f : 0.16f)
            : pal.cardSubtle;
        const nxui::Color badgeRim = focused
            ? pal.accentMint.withAlpha(0.75f)
            : pal.surfacePillBorder;
        r.drawRoundedRect(badge, badgeBg, bh * 0.5f);
        r.drawRoundedRectOutline(badge, badgeRim, bh * 0.5f, 1.f);

        const nxui::Color txtCol = focused
            ? (pal.isDark ? pal.accentMint.lighter(1.12f) : pal.accentMint.darker(0.74f))
            : pal.textSecondary;
        r.drawText(labelStr,
                   {badge.center().x - (lsz.x * lScale) * 0.5f,
                    badge.center().y - (lsz.y * lScale) * 0.5f - 0.5f},
                   &font, txtCol, lScale);
    }
}

void drawSliderBar(nxui::Renderer& r, nxui::Font& font,
                   const ChrysalisTheme& t, const nxui::Rect& barRect,
                   float value01, const char* labelRight,
                   bool focused) {
    drawSliderBar(r, font, t.palette(), barRect, value01, labelRight, focused);
}

void drawScrollbar(nxui::Renderer& r, const ChrysalisPalette& pal,
                   const nxui::Rect& trackRect,
                   float scrollFrac, float visibleFrac) {
    if (trackRect.width <= 0.f || trackRect.height <= 4.f) return;
    const float vis = std::clamp(visibleFrac, 0.f, 1.f);
    if (vis >= 0.999f) return;
    const float sf = std::clamp(scrollFrac, 0.f, 1.f);

    const float rad = trackRect.width * 0.5f;
    const nxui::Color trackBg = pal.isDark
        ? nxui::Color(1.f, 1.f, 1.f, 0.08f)
        : nxui::Color(0.08f, 0.12f, 0.20f, 0.09f);
    r.drawRoundedRect(trackRect, trackBg, rad);

    const float minThumb = std::min(trackRect.height, 26.f);
    const float thumbH = std::clamp(trackRect.height * vis, minThumb, trackRect.height);
    const float travel = std::max(0.f, trackRect.height - thumbH);
    const nxui::Rect thumb{trackRect.x, trackRect.y + travel * sf, trackRect.width, thumbH};

    const nxui::Color thumbCol = nxui::Color::lerp(pal.textMuted, pal.accentMint, 0.55f)
                                     .withAlpha(pal.isDark ? 0.80f : 0.74f);
    r.drawRoundedRect(thumb, thumbCol, rad);
    if (trackRect.width >= 5.f && thumbH >= 14.f) {
        r.drawRoundedRect({thumb.x + 1.f, thumb.y + 2.f, 1.5f, thumbH - 4.f},
                          nxui::Color(1.f, 1.f, 1.f, 0.30f), 0.75f);
    }
}

void drawScrollbar(nxui::Renderer& r, const ChrysalisTheme& t,
                   const nxui::Rect& trackRect,
                   float scrollFrac, float visibleFrac) {
    drawScrollbar(r, t.palette(), trackRect, scrollFrac, visibleFrac);
}

void drawSegmentedStorageBar(nxui::Renderer& r, nxui::Font& font,
                             const ChrysalisPalette& pal, const nxui::Rect& rect,
                             float gamesFrac, float albumFrac,
                             float cacheFrac, float otherFrac) {
    if (rect.width < 24.f || rect.height < 8.f) return;

    float g = std::max(0.f, gamesFrac);
    float a = std::max(0.f, albumFrac);
    float c = std::max(0.f, cacheFrac);
    float o = std::max(0.f, otherFrac);
    float sum = g + a + c + o;
    if (sum > 1.f) {
        g /= sum; a /= sum; c /= sum; o /= sum;
        sum = 1.f;
    }
    const float freeFrac = std::max(0.f, 1.f - sum);

    const bool showLegend = font.valid() && (rect.height >= 36.f);
    const float barH = showLegend ? std::clamp(rect.height * 0.40f, 12.f, 18.f) : rect.height;
    const nxui::Rect barRect{rect.x, rect.y, rect.width, barH};
    const float barRad = barH * 0.5f;

    const nxui::Color freeBg = pal.isDark ? nxui::Color(0x2E3442FFu) : nxui::Color(0xDCE2EEFFu);
    r.drawRoundedRect(barRect, freeBg, barRad);

    struct Seg {
        const char* name;
        float frac;
        nxui::Color col;
    };
    const Seg segs[4] = {
        {"Games", g, pal.accentMint},
        {"Album", a, nxui::Color(0xFF6B7EFFu)},
        {"Cache", c, nxui::Color(0x49AEF8FFu)},
        {"Other", o, nxui::Color(0x8C97ADFFu)},
    };

    // Draw individual rounded segments inside recessed bar track with crisp 2px separation
    const nxui::Rect inner = barRect.shrunk(2.f);
    if (inner.width > 4.f && inner.height > 2.f) {
        int activeCount = 0;
        for (const auto& s : segs) {
            if (s.frac > 0.002f) ++activeCount;
        }
        const float gap = (activeCount > 1) ? 2.f : 0.f;
        const float availW = std::max(0.f, inner.width - gap * static_cast<float>(std::max(0, activeCount - 1)));
        const float innerRad = inner.height * 0.5f;

        float widths[4] = {};
        float totalW = 0.f;
        for (int i = 0; i < 4; ++i) {
            if (segs[i].frac > 0.002f) {
                widths[i] = std::max(5.f, availW * segs[i].frac);
                totalW += widths[i];
            }
        }
        if (totalW > availW && totalW > 0.01f) {
            const float shrink = availW / totalW;
            for (float& w : widths) w *= shrink;
        }

        float sx = inner.x;
        for (int i = 0; i < 4; ++i) {
            if (widths[i] <= 0.5f) continue;
            const float segRad = std::min(innerRad, widths[i] * 0.5f);
            r.drawRoundedRect({sx, inner.y, widths[i], inner.height}, segs[i].col, segRad);
            sx += widths[i] + gap;
        }
    }

    drawSurfaceTopSpecular(r, barRect, barRad, pal, 0.28f, 0.12f, 1.5f);
    r.drawRoundedRectOutline(barRect, pal.surfacePillBorder, barRad, 1.f);

    if (showLegend) {
        const float ly = barRect.bottom() + 9.f;
        float lx = rect.x + 2.f;

        struct LegendItem {
            const char* name;
            float frac;
            nxui::Color col;
        };
        const LegendItem items[5] = {
            {"Games", g, pal.accentMint},
            {"Album", a, nxui::Color(0xFF6B7EFFu)},
            {"Cache", c, nxui::Color(0x49AEF8FFu)},
            {"Other", o, nxui::Color(0x8C97ADFFu)},
            {"Free",  freeFrac, pal.isDark ? nxui::Color(0x525B6EFFu) : nxui::Color(0xB8C2D4FFu)},
        };

        for (const auto& it : items) {
            char lbl[32]{};
            std::snprintf(lbl, sizeof(lbl), "%s %d%%", it.name, static_cast<int>(std::round(it.frac * 100.f)));
            const nxui::Vec2 tsz = font.measure(lbl);
            const float sc = (tsz.y > 14.f && tsz.y > 1.f) ? (12.f / tsz.y) : 1.0f;
            const float itemW = 10.f + 5.f + tsz.x * sc;
            if (lx + itemW > rect.right() + 2.f) break;

            const float cy = ly + (tsz.y * sc) * 0.5f;
            r.drawCircle({lx + 4.f, cy}, 4.f, it.col);
            r.drawText(lbl, {lx + 12.f, ly - 0.5f}, &font, pal.textSecondary, sc);
            lx += itemW + 14.f;
        }
    }
}

void drawSegmentedStorageBar(nxui::Renderer& r, nxui::Font& font,
                             const ChrysalisTheme& t, const nxui::Rect& rect,
                             float gamesFrac, float albumFrac,
                             float cacheFrac, float otherFrac) {
    drawSegmentedStorageBar(r, font, t.palette(), rect, gamesFrac, albumFrac, cacheFrac, otherFrac);
}

void drawFftVisualizer(nxui::Renderer& r, const ChrysalisPalette& pal,
                       const nxui::Rect& rect,
                       const float* bands, int bandCount,
                       float alpha, bool mirrored) {
    if (!bands || bandCount <= 0 || rect.width <= 4.f || rect.height <= 4.f || alpha <= 0.01f)
        return;

    const float a = std::clamp(alpha, 0.f, 1.f);
    // Adapt bar count smoothly to rect width so mini-pills stay crisp even with 32 input bands
    const int maxFit = std::max(1, static_cast<int>((rect.width + 1.5f) / 3.5f));
    const int effCount = std::min(bandCount, maxFit);
    const float gap = (effCount > 1)
        ? std::clamp(rect.width / (static_cast<float>(effCount) * 4.5f), 1.5f, 5.f)
        : 0.f;
    const float barW = std::max(2.f, (rect.width - gap * static_cast<float>(effCount - 1)) / static_cast<float>(effCount));
    const float rad = std::min(barW * 0.5f, 4.f);

    float h = 0.f, s = 0.f, l = 0.f;
    pal.accentMint.toHSL(h, s, l);
    const nxui::Color highCol = nxui::Color::fromHSL(std::fmod(h + 0.12f, 1.f),
                                                     std::min(1.f, s + 0.08f),
                                                     std::min(0.76f, l + 0.12f), 1.f);

    for (int i = 0; i < effCount; ++i) {
        const int b0 = (i * bandCount) / effCount;
        const int b1 = std::max(b0 + 1, ((i + 1) * bandCount) / effCount);
        float peak = 0.f;
        float avg = 0.f;
        for (int b = b0; b < b1; ++b) {
            const float v = std::clamp(bands[b], 0.f, 1.f);
            peak = std::max(peak, v);
            avg += v;
        }
        avg /= static_cast<float>(b1 - b0);
        const float energy = std::clamp(0.55f * peak + 0.45f * avg, 0.06f, 1.f);

        const float bx = rect.x + static_cast<float>(i) * (barW + gap);
        const float freqT = (effCount > 1) ? static_cast<float>(i) / static_cast<float>(effCount - 1) : 0.f;
        const nxui::Color barCol = nxui::Color::lerp(pal.accentMint, highCol, freqT * 0.80f);
        const nxui::Color capCol = nxui::Color::lerp(barCol, nxui::Color::white(), 0.52f);

        if (!mirrored) {
            const float barH = std::max(std::min(barW, rect.height * 0.28f), rect.height * energy);
            const float by = rect.bottom() - barH;
            const nxui::Rect bar{bx, by, barW, barH};

            if (energy > 0.35f && barW >= 4.f) {
                r.drawRoundedRect(bar.expanded(1.5f), barCol.withAlpha(0.20f * a * energy), rad + 1.5f);
            }
            r.drawRoundedRect(bar, barCol.withAlpha(0.92f * a), rad);
            if (barH >= 7.f) {
                const float capH = std::min(3.5f, barH * 0.30f);
                r.drawRoundedRect({bx, by, barW, capH}, capCol.withAlpha(0.95f * a), std::min(rad, capH * 0.5f));
            }
        } else {
            const float halfMax = rect.height * 0.5f;
            const float halfH = std::max(std::min(barW * 0.5f, halfMax * 0.25f), halfMax * energy);
            const float midY = rect.center().y;
            const nxui::Rect topBar{bx, midY - halfH, barW, halfH};
            const nxui::Rect botBar{bx, midY, barW, halfH};

            if (energy > 0.35f && barW >= 4.f) {
                r.drawRoundedRect({bx - 1.5f, midY - halfH - 1.5f, barW + 3.f, halfH * 2.f + 3.f},
                                  barCol.withAlpha(0.18f * a * energy), rad + 1.5f);
            }
            r.drawRoundedRect(topBar, barCol.withAlpha(0.94f * a), rad);
            r.drawRoundedRect(botBar, barCol.withAlpha(0.50f * a), rad);
            if (halfH >= 6.f) {
                const float capH = std::min(3.f, halfH * 0.30f);
                r.drawRoundedRect({bx, midY - halfH, barW, capH}, capCol.withAlpha(0.95f * a), std::min(rad, capH * 0.5f));
            }
        }
    }
}

void drawFftVisualizer(nxui::Renderer& r, const ChrysalisTheme& t,
                       const nxui::Rect& rect,
                       const float* bands, int bandCount,
                       float alpha, bool mirrored) {
    drawFftVisualizer(r, t.palette(), rect, bands, bandCount, alpha, mirrored);
}

void drawEmptyStateCard(nxui::Renderer& r, nxui::Font& font,
                        const ChrysalisPalette& pal, const nxui::Rect& rect,
                        const char* title, const char* subtitle,
                        const char* actionHint) {
    if (rect.width < 40.f || rect.height < 40.f) return;
    const float rad = std::min(pal.cardRadius, 24.f);

    drawShadow(r, rect, rad, pal.isDark ? 0.28f : 0.13f);
    r.drawRoundedRect(rect, pal.cardBg, rad);
    drawSurfaceTopSpecular(r, rect, rad, pal, 0.32f, 0.12f, 1.6f);
    const nxui::Color rimCol = nxui::Color::lerp(pal.surfacePillBorder, pal.accentMint.withAlpha(0.36f), 0.45f);
    r.drawRoundedRectOutline(rect, rimCol, rad, 1.2f);

    const bool hasTitle    = (title && title[0] != '\0');
    const bool hasSubtitle = (subtitle && subtitle[0] != '\0');
    const bool hasHint     = (actionHint && actionHint[0] != '\0');
    const bool showEmblem  = (rect.height >= 148.f);

    const float maxTextW = std::max(40.f, rect.width - 56.f);
    std::vector<std::string> subLines;
    if (hasSubtitle && font.valid()) {
        subLines = wrapLines(subtitle, font, maxTextW, 2);
    }

    const float titleScale = (font.valid() && font.ptSize() <= 16) ? 1.15f : 1.0f;
    const nxui::Vec2 titleSz = (hasTitle && font.valid()) ? font.measure(title) : nxui::Vec2{0.f, 0.f};
    const float titleH = hasTitle ? (titleSz.y * titleScale) : 0.f;
    const float subLineH = (font.valid() && !subLines.empty()) ? (font.measure("Ag").y + 4.f) : 0.f;
    const float subH = static_cast<float>(subLines.size()) * subLineH;
    const float emblemH = showEmblem ? 56.f : 0.f;
    const float hintH = hasHint ? 32.f : 0.f;

    float totalH = emblemH + (showEmblem && hasTitle ? 14.f : 0.f)
                 + titleH + (hasTitle && !subLines.empty() ? 8.f : 0.f)
                 + subH + ((hasTitle || !subLines.empty()) && hasHint ? 18.f : 0.f)
                 + hintH;
    float cy = rect.center().y - totalH * 0.5f;

    if (showEmblem) {
        const nxui::Vec2 ec{rect.center().x, cy + 26.f};
        r.drawCircle(ec, 27.f, pal.accentMint.withAlpha(0.13f));
        r.drawCircle(ec, 20.f, pal.accentMint.withAlpha(0.22f));
        r.drawRoundedRectOutline({ec.x - 20.f, ec.y - 20.f, 40.f, 40.f},
                                 pal.accentMint.withAlpha(0.65f), 20.f, 1.4f);
        // Clean geometric 2x2 Chrysalis squircle grid emblem (zero extra icon font dependency)
        const float sq = 7.5f;
        const float gp = 3.f;
        const float gx = ec.x - sq - gp * 0.5f;
        const float gy = ec.y - sq - gp * 0.5f;
        r.drawRoundedRect({gx, gy, sq, sq}, pal.accentMint, 2.5f);
        r.drawRoundedRect({gx + sq + gp, gy, sq, sq}, pal.accentMint.withAlpha(0.65f), 2.5f);
        r.drawRoundedRect({gx, gy + sq + gp, sq, sq}, pal.accentMint.withAlpha(0.65f), 2.5f);
        r.drawRoundedRect({gx + sq + gp, gy + sq + gp, sq, sq}, pal.accentMint.withAlpha(0.38f), 2.5f);
        cy += emblemH + 14.f;
    }

    if (hasTitle && font.valid()) {
        const std::string fitTitle = (titleSz.x * titleScale > maxTextW)
            ? ellipsize(title, font, maxTextW / titleScale)
            : std::string(title);
        const nxui::Vec2 fsz = font.measure(fitTitle);
        r.drawText(fitTitle, {rect.center().x - (fsz.x * titleScale) * 0.5f, cy},
                   &font, pal.textPrimary, titleScale);
        cy += titleH + (!subLines.empty() ? 8.f : 0.f);
    }

    if (!subLines.empty() && font.valid()) {
        for (const auto& line : subLines) {
            const nxui::Vec2 lsz = font.measure(line);
            r.drawText(line, {rect.center().x - lsz.x * 0.5f, cy}, &font, pal.textSecondary);
            cy += subLineH;
        }
    }

    if (hasHint && font.valid()) {
        cy += (hasTitle || !subLines.empty()) ? 16.f : 0.f;
        const std::string fitHint = ellipsize(actionHint, font, std::max(40.f, maxTextW - 28.f));
        const nxui::Vec2 hsz = font.measure(fitHint);
        const float sc = (hsz.y > 16.f && hsz.y > 1.f) ? (14.f / hsz.y) : 1.0f;
        const float pw = std::min(rect.width - 40.f, hsz.x * sc + 30.f);
        const nxui::Rect pill{rect.center().x - pw * 0.5f, cy, pw, hintH};
        r.drawRoundedRect(pill, pal.accentMint.withAlpha(pal.isDark ? 0.22f : 0.15f), hintH * 0.5f);
        drawSurfaceTopSpecular(r, pill, hintH * 0.5f, pal, 0.28f, 0.12f, 1.5f);
        r.drawRoundedRectOutline(pill, pal.accentMint.withAlpha(0.76f), hintH * 0.5f, 1.2f);
        const nxui::Color txtCol = pal.isDark ? nxui::Color::white() : pal.accentMint.darker(0.72f);
        r.drawText(fitHint,
                   {pill.center().x - (hsz.x * sc) * 0.5f,
                    pill.center().y - (hsz.y * sc) * 0.5f - 0.5f},
                   &font, txtCol, sc);
    }
}

void drawEmptyStateCard(nxui::Renderer& r, nxui::Font& font,
                        const ChrysalisTheme& t, const nxui::Rect& rect,
                        const char* title, const char* subtitle,
                        const char* actionHint) {
    drawEmptyStateCard(r, font, t.palette(), rect, title, subtitle, actionHint);
}

void drawButtonHintPill(nxui::Renderer& r, nxui::Font& font,
                        const ChrysalisPalette& pal, float x, float y,
                        const char* glyph, const char* label,
                        float* outWidth) {
    const bool hasGlyph = (glyph && glyph[0] != '\0');
    const bool hasLabel = (label && label[0] != '\0');
    if (!hasGlyph && !hasLabel) {
        if (outWidth) *outWidth = 0.f;
        return;
    }

    constexpr float kH = 28.f;
    constexpr float kRad = kH * 0.5f;
    constexpr float kCapH = 20.f;
    constexpr float kSwGlyphPx = 19.f;

    uint32_t swCps[2] = {};
    int nSwCp = (hasGlyph && s_swGlyphFont && s_swGlyphFont->valid())
        ? resolveSwitchButtonGlyphs(glyph, swCps)
        : 0;
    float swW0 = 0.f, swW1 = 0.f;
    if (nSwCp > 0) {
        swW0 = measureSwitchGlyphWidth(*s_swGlyphFont, swCps[0], kSwGlyphPx);
        swW1 = (nSwCp == 2) ? measureSwitchGlyphWidth(*s_swGlyphFont, swCps[1], kSwGlyphPx) : 0.f;
        if (swW0 < 4.f || (nSwCp == 2 && swW1 < 4.f)) {
            nSwCp = 0; // Fallback cleanly to text chip if glyph width is invalid
        }
    }

    const nxui::Vec2 gsz = (hasGlyph && nSwCp == 0 && font.valid()) ? font.measure(glyph) : nxui::Vec2{};
    const float gScale = (hasGlyph && nSwCp == 0 && gsz.y > 13.5f && gsz.y > 1.f) ? (12.f / gsz.y) : 1.0f;
    const float swGap = (nSwCp == 2) ? 2.5f : 0.f;
    const float capW = !hasGlyph ? 0.f
                     : (nSwCp > 0 ? std::ceil(std::max(19.f, swW0 + swGap + swW1))
                     : std::max(kCapH, gsz.x * gScale + 10.f));

    const nxui::Vec2 lsz = (hasLabel && font.valid()) ? font.measure(label) : nxui::Vec2{};
    const float lScale = (hasLabel && lsz.y > 16.f && lsz.y > 1.f) ? (14.f / lsz.y) : 1.0f;
    const float lblW = hasLabel ? (lsz.x * lScale) : 0.f;

    const float padL = hasGlyph ? (nSwCp > 0 ? 7.f : 5.f) : 12.f;
    const float gap  = (hasGlyph && hasLabel) ? (nSwCp > 0 ? 6.f : 7.f) : 0.f;
    const float padR = hasLabel ? 12.f : 7.f;
    const float totalW = padL + capW + gap + lblW + padR;
    if (outWidth) *outWidth = totalW;

    const nxui::Rect pill{x, y, totalW, kH};
    drawShadow(r, pill, kRad, pal.isDark ? 0.22f : 0.10f);
    r.drawRoundedRect(pill, pal.surfacePill, kRad);
    drawSurfaceTopSpecular(r, pill, kRad, pal, 0.30f, 0.12f, 1.5f);
    r.drawRoundedRectOutline(pill, pal.surfacePillBorder, kRad, 1.f);

    float cx = x + padL;
    if (hasGlyph) {
        if (nSwCp > 0) {
            const nxui::Color gCol = pal.isDark
                ? nxui::Color(0xF0F5FFECu)
                : nxui::Color(0x283042ECu);
            if (nSwCp == 1) {
                drawGlyphCentered(r, *s_swGlyphFont, swCps[0], {cx + capW * 0.5f, pill.center().y - 0.5f}, gCol, kSwGlyphPx);
            } else {
                const float startX = cx + (capW - (swW0 + swGap + swW1)) * 0.5f;
                drawGlyphCentered(r, *s_swGlyphFont, swCps[0], {startX + swW0 * 0.5f, pill.center().y - 0.5f}, gCol, kSwGlyphPx);
                drawGlyphCentered(r, *s_swGlyphFont, swCps[1], {startX + swW0 + swGap + swW1 * 0.5f, pill.center().y - 0.5f}, gCol, kSwGlyphPx);
            }
        } else {
            const nxui::Rect cap{cx, pill.center().y - kCapH * 0.5f, capW, kCapH};
            r.drawRoundedRect(cap, pal.btnBadgeBg, kCapH * 0.5f);
            if (font.valid()) {
                r.drawText(glyph,
                           {cap.center().x - (gsz.x * gScale) * 0.5f,
                            cap.center().y - (gsz.y * gScale) * 0.5f - 0.5f},
                           &font, pal.btnBadgeText, gScale);
            }
        }
        cx += capW + gap;
    }

    if (hasLabel && font.valid()) {
        r.drawText(label, {cx, pill.center().y - (lsz.y * lScale) * 0.5f - 0.5f},
                   &font, pal.textPrimary, lScale);
    }
}

void drawButtonHintPill(nxui::Renderer& r, nxui::Font& font,
                        const ChrysalisTheme& t, float x, float y,
                        const char* glyph, const char* label,
                        float* outWidth) {
    drawButtonHintPill(r, font, t.palette(), x, y, glyph, label, outWidth);
}

void drawQrMatrix(nxui::Renderer& r, const nxui::Rect& rect,
                  int qrSize, const std::vector<uint8_t>& modules) {
    if (rect.width <= 16.f || rect.height <= 16.f) return;

    const float side = std::min(rect.width, rect.height);
    const nxui::Rect card{rect.center().x - side * 0.5f, rect.center().y - side * 0.5f, side, side};
    const float rad = std::min(16.f, side * 0.08f);

    // High-contrast quiet-zone white card so phone cameras lock instantaneously
    drawShadow(r, card, rad, 0.24f);
    r.drawRoundedRect(card, nxui::Color::white(), rad);
    r.drawRoundedRectOutline(card, nxui::Color(0x0000001Eu), rad, 1.2f);

    if (qrSize <= 0 || qrSize > 256 ||
        static_cast<size_t>(qrSize) * static_cast<size_t>(qrSize) > modules.size()) {
        return;
    }

    // Reserve >= 2 modules quiet zone on every side (total = qrSize + 4)
    const float rawCell = side / static_cast<float>(qrSize + 4);
    const float cell = (rawCell >= 2.f) ? std::floor(rawCell) : rawCell;
    if (cell <= 0.25f) return;

    const float matrixPx = cell * static_cast<float>(qrSize);
    const float ox = std::floor(card.center().x - matrixPx * 0.5f);
    const float oy = std::floor(card.center().y - matrixPx * 0.5f);
    const nxui::Color darkCol(0x0A0D12FFu);

    // Horizontal run-length merge per row: fewer quads AND zero subpixel hairline seams
    for (int row = 0; row < qrSize; ++row) {
        const int rowOff = row * qrSize;
        int col = 0;
        while (col < qrSize) {
            if (!modules[static_cast<size_t>(rowOff + col)]) {
                ++col;
                continue;
            }
            int runEnd = col + 1;
            while (runEnd < qrSize && modules[static_cast<size_t>(rowOff + runEnd)]) {
                ++runEnd;
            }
            r.drawRect({ox + static_cast<float>(col) * cell,
                        oy + static_cast<float>(row) * cell,
                        static_cast<float>(runEnd - col) * cell,
                        cell},
                       darkCol);
            col = runEnd;
        }
    }
}

void drawPortraitCoverTile(nxui::Renderer& r, nxui::Font& font,
                           const ChrysalisPalette& pal, const nxui::Rect& rect,
                           const nxui::Texture* coverTex,
                           const nxui::Texture* fallbackIcon,
                           const std::string& title,
                           bool focused, float focusAnim,
                           bool suspended, uint8_t gameStatus,
                           const std::string& platformTag,
                           bool showPlatformBadge) {
    if (rect.width < 24.f || rect.height < 36.f) return;

    const float fa = std::clamp(focusAnim, 0.f, 1.f);
    const float glowT = focused ? std::max(fa, 0.35f) : fa;
    const float rad = std::min(pal.tileRadius, rect.width * 0.12f);

    // Elevated shadow + smooth focus bloom ring
    drawShadow(r, rect, rad, (pal.isDark ? 0.34f : 0.18f) + glowT * 0.14f);
    if (glowT > 0.02f) {
        r.drawRoundedRectOutline(rect.expanded(7.f), pal.accentMint.withAlpha(0.14f * glowT), rad + 7.f, 5.f);
        r.drawRoundedRectOutline(rect.expanded(4.f), pal.accentMint.withAlpha(0.32f * glowT), rad + 4.f, 4.f);
        r.drawRoundedRectOutline(rect.expanded(1.5f), pal.accentMint.withAlpha(std::min(1.f, 0.55f + 0.45f * glowT)),
                                 rad + 1.5f, 4.2f);
    }

    // Outer porcelain/glass frame
    r.drawRoundedRect(rect, pal.tileFrame, rad);
    drawSurfaceTopSpecular(r, rect, rad, pal, 0.32f, 0.12f, 1.6f);
    r.drawRoundedRectOutline(rect, pal.surfacePillBorder, rad, 1.f);

    const float pad = std::max(3.5f, rect.width * 0.028f);
    const nxui::Rect inner = rect.shrunk(pad);
    const float innerRad = std::max(6.f, rad - pad * 0.75f);

    const bool hasCover = (coverTex && coverTex->valid());
    const bool hasIcon  = (fallbackIcon && fallbackIcon->valid());

    if (hasCover) {
        drawTextureCoverRounded(r, coverTex, inner, innerRad);
    } else {
        // Curated poster backdrop derived deterministically from title hash
        uint32_t hash = 2166136261u;
        for (char c : title) hash = (hash ^ static_cast<uint8_t>(c)) * 16777619u;
        const float hue = static_cast<float>(hash % 360) / 360.f;
        const nxui::Color topTone = nxui::Color::fromHSL(hue, 0.46f, pal.isDark ? 0.28f : 0.40f, 1.f);
        const nxui::Color botTone = nxui::Color::fromHSL(std::fmod(hue + 0.06f, 1.f), 0.52f,
                                                         pal.isDark ? 0.14f : 0.22f, 1.f);
        r.drawRoundedRect(inner, topTone, innerRad);
        r.drawRoundedRect({inner.x, inner.y + inner.height * 0.45f, inner.width, inner.height * 0.55f},
                          botTone.withAlpha(0.85f), innerRad);

        if (hasIcon) {
            const float iconSide = std::min(inner.width * 0.76f, inner.height * 0.52f);
            const nxui::Rect iconRect{
                inner.center().x - iconSide * 0.5f,
                inner.y + inner.height * 0.16f,
                iconSide, iconSide
            };
            const float iconRad = std::min(16.f, iconSide * 0.18f);
            drawShadow(r, iconRect, iconRad, 0.32f);
            drawTextureCoverRounded(r, fallbackIcon, iconRect, iconRad);
            r.drawRoundedRectOutline(iconRect, nxui::Color(1.f, 1.f, 1.f, 0.32f), iconRad, 1.1f);
        } else if (font.valid() && !title.empty()) {
            const std::string init = utf8Initials(title);
            const nxui::Vec2 isz = font.measure(init);
            const float sc = std::clamp((inner.width * 0.30f) / std::max(1.f, isz.y), 1.0f, 2.6f);
            r.drawText(init,
                       {inner.center().x - (isz.x * sc) * 0.5f,
                        inner.y + inner.height * 0.34f - (isz.y * sc) * 0.5f},
                       &font, nxui::Color(1.f, 1.f, 1.f, 0.88f), sc);
        }
    }

    // Subtle hairline border around poster art (never draw flat white bars over artwork)
    r.drawRoundedRectOutline(inner, nxui::Color(1.f, 1.f, 1.f, 0.18f), innerRad, 1.f);

    // Rounded bottom scrim matching innerRad (no sharp corners protruding past rounded frame)
    const bool showBottomTitle = (!hasCover && !title.empty()) || (hasCover && glowT > 0.15f && !title.empty());
    if (showBottomTitle || suspended) {
        const float scrimH = std::min(inner.height * 0.36f, (!hasCover ? 82.f : 56.f));
        const float lowerH = std::min(scrimH, std::max(innerRad * 2.f, scrimH * 0.62f));
        r.drawRoundedRect({inner.x, inner.bottom() - scrimH, inner.width, scrimH},
                          nxui::Color(0x0A0E1666u), innerRad);
        r.drawRoundedRect({inner.x, inner.bottom() - lowerH, inner.width, lowerH},
                          nxui::Color(0x0A0E169Cu), innerRad);
    }

    // Top-left iiSU platform micro-badge
    if (showPlatformBadge) {
        const std::string up = toUpperAscii(platformTag);
        const bool isHb = (up == "HB" || up == "HOMEBREW" || up == "NRO");
        const bool isRetro = (!isHb && !up.empty() && up != "NS" && up != "SWITCH" && up != "NINTENDO SWITCH");
        drawPlatformMicroBadge(r, font, inner.x + 7.f, inner.y + 7.f, platformTag, isHb, isRetro);
    }

    // Keep Cover Flow artwork clean: completion status is rendered full-size in the info bar below
    (void)gameStatus;

    // Bottom badges & title
    if (suspended) {
        const float ph = 20.f;
        const float pw = std::min(inner.width - 16.f, 78.f);
        const nxui::Rect pp{inner.center().x - pw * 0.5f, inner.bottom() - ph - 8.f, pw, ph};
        r.drawRoundedRect(pp, pal.accentMint, ph * 0.5f);
        if (font.valid()) {
            const nxui::Vec2 psz = font.measure("PLAYING");
            const float sc = (psz.y > 13.f && psz.y > 1.f) ? (11.5f / psz.y) : 1.0f;
            r.drawText("PLAYING",
                       {pp.center().x - (psz.x * sc) * 0.5f,
                        pp.center().y - (psz.y * sc) * 0.5f - 0.5f},
                       &font, nxui::Color::white(), sc);
            if (!hasCover && !title.empty()) {
                const float maxW = std::max(24.f, inner.width - 20.f);
                const std::string fit = ellipsize(title, font, maxW);
                const nxui::Vec2 tsz = font.measure(fit);
                r.drawText(fit, {inner.center().x - tsz.x * 0.5f, pp.y - tsz.y - 6.f},
                           &font, nxui::Color::white());
            }
        }
    } else if (!hasCover && font.valid() && !title.empty()) {
        const float maxW = std::max(24.f, inner.width - 20.f);
        const auto lines = wrapLines(title, font, maxW, 2);
        const float lh = font.measure("Ag").y + 2.f;
        const float blockH = static_cast<float>(lines.size()) * lh;
        float ty = inner.bottom() - blockH - 12.f;
        for (const auto& ln : lines) {
            const nxui::Vec2 lsz = font.measure(ln);
            r.drawText(ln, {inner.center().x - lsz.x * 0.5f, ty}, &font, nxui::Color::white());
            ty += lh;
        }
    } else if (hasCover && glowT > 0.15f && font.valid() && !title.empty()) {
        const float maxW = std::max(24.f, inner.width - 20.f);
        const std::string fit = ellipsize(title, font, maxW);
        const nxui::Vec2 tsz = font.measure(fit);
        const float sc = (tsz.y > 16.f && tsz.y > 1.f) ? (14.f / tsz.y) : 1.0f;
        r.drawText(fit,
                   {inner.center().x - (tsz.x * sc) * 0.5f,
                    inner.bottom() - (tsz.y * sc) - 10.f},
                   &font, nxui::Color(1.f, 1.f, 1.f, std::clamp(glowT, 0.f, 1.f)), sc);
    }
}

void drawPortraitCoverTile(nxui::Renderer& r, nxui::Font& font,
                           const ChrysalisTheme& t, const nxui::Rect& rect,
                           const nxui::Texture* coverTex,
                           const nxui::Texture* fallbackIcon,
                           const std::string& title,
                           bool focused, float focusAnim,
                           bool suspended, uint8_t gameStatus,
                           const std::string& platformTag,
                           bool showPlatformBadge) {
    drawPortraitCoverTile(r, font, t.palette(), rect, coverTex, fallbackIcon, title,
                          focused, focusAnim, suspended, gameStatus, platformTag, showPlatformBadge);
}

} // namespace chrysalis::draw

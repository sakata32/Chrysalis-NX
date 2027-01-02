#pragma once
#include "core/ChrysalisTheme.hpp"
#include "services/LibraryManager.hpp"
#include "services/SystemInfo.hpp"
#include "ui/PlatformBadgeAtlas.hpp"
#include "ui/UiIconAtlas.hpp"
#include <nxui/core/Font.hpp>
#include <nxui/core/Renderer.hpp>
#include <nxui/core/Texture.hpp>
#include <nxui/core/Types.hpp>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace chrysalis {

struct ChrysalisFonts {
    nxui::Font title;     // 30pt Bold
    nxui::Font heading;   // 21pt SemiBold
    nxui::Font body;      // 16pt Medium
    nxui::Font small;     // 13pt SemiBold
    nxui::Font micro;     // 11pt Bold
    nxui::Font icons;     // 26pt MaterialIcons
    nxui::Font swGlyphs;  // 22pt PlSharedFontType_NintendoExt (or fallback)
    bool swGlyphsNative = false;
};

namespace draw {

// Verified Material Icons codepoints
namespace icon {
    constexpr uint32_t kHome        = 0xE88A;
    constexpr uint32_t kApps        = 0xE5C3;
    constexpr uint32_t kGridView    = 0xE8F0;
    constexpr uint32_t kHeroView    = 0xE3F4;
    constexpr uint32_t kSnapshots      = 0xE413;
    constexpr uint32_t kClock       = 0xE8B5;
    constexpr uint32_t kHistory     = 0xE889;
    constexpr uint32_t kBarChart    = 0xE85C;
    constexpr uint32_t kTrophy      = 0xEA23;
    constexpr uint32_t kStar        = 0xE838;
    constexpr uint32_t kInfo        = 0xE88E;
    constexpr uint32_t kSettings    = 0xE8B8;
    constexpr uint32_t kPalette     = 0xE40A;
    constexpr uint32_t kFolder      = 0xE2C7;
    constexpr uint32_t kGamepad     = 0xEA28;
    constexpr uint32_t kRetro       = 0xE338;
    constexpr uint32_t kWifi        = 0xE63E;
    constexpr uint32_t kWifiOff     = 0xE648;
    constexpr uint32_t kBattery     = 0xE1A4;
    constexpr uint32_t kBatteryChg  = 0xE1A3;
    constexpr uint32_t kPerson      = 0xE7FD;
    constexpr uint32_t kCheckCircle = 0xE86C;
    constexpr uint32_t kRefresh     = 0xE5D5;
    constexpr uint32_t kPower       = 0xE8AC;
    constexpr uint32_t kBrightness  = 0xE3A9;
    constexpr uint32_t kVolume      = 0xE050;
    constexpr uint32_t kMusic       = 0xE405;
    constexpr uint32_t kFavorite    = 0xE87D;
    constexpr uint32_t kCode        = 0xE86F;
    constexpr uint32_t kBack        = 0xE5C4;
    constexpr uint32_t kChevron     = 0xE5CC;
    constexpr uint32_t kFullscreen  = 0xE5D0;
    constexpr uint32_t kSun         = 0xE430;
    constexpr uint32_t kMoon        = 0xEA46;
    constexpr uint32_t kBlur        = 0xE3A5;
    constexpr uint32_t kSparkle     = 0xE65F;
    constexpr uint32_t kUsb         = 0xE1E0;
    constexpr uint32_t kChat        = 0xE0B7;
    constexpr uint32_t kForum       = 0xE0BF;
    constexpr uint32_t kGroup       = 0xE7EF;
    constexpr uint32_t kCast        = 0xE307;
    constexpr uint32_t kSend        = 0xE163;
    constexpr uint32_t kFilter      = 0xE152;
    constexpr uint32_t kHeadset     = 0xE311;
    constexpr uint32_t kRepeat      = 0xE040;
    constexpr uint32_t kRepeatOne   = 0xE041;
    constexpr uint32_t kDelete      = 0xE872;
    constexpr uint32_t kBluetooth   = 0xE1A7;
    constexpr uint32_t kSdStorage   = 0xE623;
    constexpr uint32_t kTv          = 0xE333;
    constexpr uint32_t kWarning     = 0xE002;
    constexpr uint32_t kBedtime     = 0xEF44;
    constexpr uint32_t kNfc         = 0xE1BB;
    constexpr uint32_t kVibration   = 0xE62D;
    constexpr uint32_t kStorage     = 0xE1DB;
    constexpr uint32_t kTune        = 0xE429;
    constexpr uint32_t kTouchApp    = 0xE913;
    constexpr uint32_t kSave        = 0xE161;
    constexpr uint32_t kAirplane    = 0xE195;
    constexpr uint32_t kQueueMusic  = 0xE03D;
    constexpr uint32_t kPlaylistAdd = 0xE03B;
    constexpr uint32_t kPlaylistOk  = 0xE065;
    constexpr uint32_t kBookmark    = 0xE866;
    constexpr uint32_t kAdd         = 0xE145;
    constexpr uint32_t kSearch      = 0xE8B6;
    constexpr uint32_t kSort        = 0xE164;
    constexpr uint32_t kShuffle     = 0xE043;
    constexpr uint32_t kDownload    = 0xF090;
    constexpr uint32_t kLock        = 0xE897;
    constexpr uint32_t kPlay        = 0xE037;
    constexpr uint32_t kPause       = 0xE034;
    constexpr uint32_t kClose       = 0xE5CD;
    constexpr uint32_t kEdit        = 0xE3C9;
    constexpr uint32_t kHide        = 0xE8F5;
    constexpr uint32_t kMoveFolder  = 0xE2CC;
    constexpr uint32_t kCrop        = 0xE3BE;
    constexpr uint32_t kVideocam    = 0xE04B;
    constexpr uint32_t kGift        = 0xE8F6;
    constexpr uint32_t kRestart     = 0xE5D5;
    constexpr uint32_t kKey         = 0xE73C;
    constexpr uint32_t kSpeed       = 0xE9E4;
    constexpr uint32_t kEshop       = 0xE54C; // local_mall (Switch eShop bag)
    constexpr uint32_t kBrowser     = 0xE80B; // public (Web Browser globe)
    constexpr uint32_t kMove        = 0xE89F; // open_with (4-way icon reorder)
    constexpr uint32_t kChevronLeft = 0xE5CB;
    constexpr uint32_t kChevronUp   = 0xE5CE;
    constexpr uint32_t kChevronDown = 0xE5CF;
}

// Verified switch_icons.ttf codepoints
namespace btn {
    constexpr uint32_t kA     = 0xE0E0;
    constexpr uint32_t kB     = 0xE0E1;
    constexpr uint32_t kX     = 0xE0E2;
    constexpr uint32_t kY     = 0xE0E3;
    constexpr uint32_t kL     = 0xE0E4;
    constexpr uint32_t kR     = 0xE0E5;
    constexpr uint32_t kZL    = 0xE0E6;
    constexpr uint32_t kZR    = 0xE0E7;
    constexpr uint32_t kPlus  = 0xE0F1;
    constexpr uint32_t kMinus = 0xE0F2;
}

std::string utf8(uint32_t cp);

void drawGlyphCentered(nxui::Renderer& ren, nxui::Font& font, uint32_t cp,
                       nxui::Vec2 center, const nxui::Color& color, float pxSize);

const std::string& ellipsize(std::string_view text, nxui::Font& font, float maxWidth);
std::vector<std::string> wrapLines(const std::string& text, nxui::Font& font, float maxWidth, int maxLines);

// Soft Chrysalis ambient shadow + pill surface (supports real deko3d Liquid Glass!)
void drawShadow(nxui::Renderer& ren, const nxui::Rect& r, float radius, float alpha = 0.16f);
void drawSurface(nxui::Renderer& ren, const nxui::Rect& r, float radius,
                 const ChrysalisPalette& pal, int glassTarget = -1,
                 const nxui::Color* overrideBg = nullptr);

// Signature Chrysalis glowing mint ring around focused tile (with breathing bloom & floor shadow)
void drawMintGlowRing(nxui::Renderer& ren, const nxui::Rect& r, float radius,
                      float pulseTime, const ChrysalisPalette& pal);

// Brief 240ms diagonal specular glass sheen sweeping across a newly focused tile (0 textures!)
void drawTileGlossGleam(nxui::Renderer& ren, const nxui::Rect& tileRect, float progress01);

// Horizon OS floating game-title callout bubble with pointer caret above/below focused tile
void drawFloatingTileCallout(nxui::Renderer& ren, const nxui::Rect& tileRect,
                             float clampMinX, float clampMaxX, bool flipBelow,
                             const std::string& title, bool isPlaying,
                             const ChrysalisPalette& pal, ChrysalisFonts& fonts);

// Console-branded top-center folder header pill ([B] + real console logo + optional title + item count)
void drawBrandedFolderPill(nxui::Renderer& ren, const std::string& folderId,
                           const std::string& title, int itemCount,
                           const ChrysalisPalette& pal, ChrysalisFonts& fonts,
                           int glassTarget = -1,
                           float centerX = 640.f, float topY = 18.f);

// Authentic Horizon OS status bar primitives (reusable on HOME top bar, Lock Screen & Settings)
void drawWifiSignal(nxui::Renderer& ren, float x, float cy,
                    bool connected, int strength,
                    const nxui::Color& activeCol, const nxui::Color& mutedCol);
void drawBatteryGauge(nxui::Renderer& ren, float x, float cy,
                      int percent, bool charging,
                      const nxui::Color& fillCol, const nxui::Color& frameCol);
float drawControllerIcon(nxui::Renderer& ren, float x, float cy,
                         const SystemStatusSnapshot& status,
                         const ChrysalisPalette& pal, float scale = 1.0f);

// Subtle amber charge ring while holding A / touch to pick up a tile
void drawMoveChargeRing(nxui::Renderer& ren, const nxui::Rect& r, float radius, float progress);

// Vibrant lifted glow, slot badge & pulsing directional chevrons for a picked-up tile in Move Mode
void drawMoveTileOverlay(nxui::Renderer& ren, const nxui::Rect& r, float radius,
                         float pulseTime, int slotNumber,
                         bool canLeft, bool canRight, bool canUp, bool canDown,
                         ChrysalisFonts& fonts);

// Aspect-fill (cover) texture inside rounded rect (no stretching!)
void drawTextureCoverRounded(nxui::Renderer& ren, const nxui::Texture* tex,
                             const nxui::Rect& dest, float radius,
                             const nxui::Color& tint = nxui::Color::white());

// Aspect-fill with user HeroCrop (panX, panY, zoom) clamped safely within source bounds
void drawTextureCoverRoundedCropped(nxui::Renderer& ren, const nxui::Texture* tex,
                                    const nxui::Rect& dest, float radius,
                                    const HeroCrop& crop,
                                    const nxui::Color& tint = nxui::Color::white());

// Aspect-fit (contain) texture inside bounds (for transparent game logos!)
void drawTextureContain(nxui::Renderer& ren, const nxui::Texture* tex,
                        const nxui::Rect& bounds, bool alignLeft,
                        const nxui::Color& tint = nxui::Color::white());

// Chrysalis subtle diagonal pattern background (when no hero/wallpaper)
void drawChrysalisPatternBg(nxui::Renderer& ren, const ChrysalisPalette& pal, float time);

// Chrysalis Snapshots diagonal gingham checkered background
void drawSnapshotsGinghamBg(nxui::Renderer& ren, bool isDark);

// Colored hero stat pill (Trophy / Playtime / Sessions / Platform) -> returns rendered width
float drawStatPill(nxui::Renderer& ren, float x, float y, float height,
                   const nxui::Color& bgColor, uint32_t glyphCp,
                   const std::string& text, ChrysalisFonts& fonts);

// Platform hero stat pill featuring the real console logo (falls back to gamepad glyph if atlas unloaded)
float drawPlatformStatPill(nxui::Renderer& ren, float x, float y, float height,
                           const nxui::Color& bgColor,
                           const std::string& platformTag, bool isHomebrew, bool isRetro,
                           const std::string& displayText, ChrysalisFonts& fonts);

// Standalone crisp HD console logo fitted inside bounds (for Console Picker cards & previews)
bool drawPlatformLogoContain(nxui::Renderer& ren, const nxui::Rect& bounds,
                             const std::string& platformTag, bool isHomebrew, bool isRetro);

// Completion status stat pill matching the exact height & styling of Time Played / Plays / Platform pills
float measureGameStatusStatPill(uint8_t status, ChrysalisFonts& fonts);
float drawGameStatusStatPill(nxui::Renderer& ren, float x, float y, float height,
                             uint8_t status, ChrysalisFonts& fonts);

// Bind/unbind shared non-owning UI sprite atlases & native Switch firmware glyph font.
// Always clear with nullptr in onDestroy() BEFORE destroying the owning textures/fonts!
void setPlatformBadgeAtlases(const nxui::Texture* emblemTex,
                             const nxui::Texture* colorTex,
                             const nxui::Texture* whiteTex,
                             int tileStyle, int folderStyle);
void setDockIconStyle(int style); // 0=Sculpted Glossy, 1=Classic Minimal
void setUiIconAtlas(const nxui::Texture* tex);
void setNativeSwitchGlyphFont(nxui::Font* swGlyphs);
bool hasUiIconAtlas();
bool drawUiIcon(nxui::Renderer& ren, UiIconId id, const nxui::Rect& dest,
                const nxui::Color& tint = nxui::Color::white());
bool drawUiIconContain(nxui::Renderer& ren, UiIconId id, const nxui::Rect& bounds,
                       const nxui::Color& tint = nxui::Color::white());

// Small [L] / [R] / [A] rounded button keycap badge inside pills
float drawButtonChip(nxui::Renderer& ren, float x, float centerY,
                     const std::string& label, const ChrysalisPalette& pal, ChrysalisFonts& fonts);

// Chrysalis layered tabbed folder tile (supports optional Wii U / 3DS-style 2x2 live peek icons!)
void drawChrysalisFolder(nxui::Renderer& ren, const nxui::Rect& r,
                      const LibraryEntry& entry, bool focused, float pulseTime,
                      const ChrysalisPalette& pal, ChrysalisFonts& fonts, int glassTarget = -1,
                      const std::vector<const nxui::Texture*>& peekIcons = {});

// Chrysalis squircle game tile (optional iiSU platform micro-badge & completion status badge)
void drawChrysalisGameTile(nxui::Renderer& ren, const nxui::Rect& r,
                        const LibraryEntry& entry, bool focused, float pulseTime,
                        const ChrysalisPalette& pal, ChrysalisFonts& fonts,
                        bool isFavorite, int glassTarget = -1,
                        bool isPlaying = false, bool showGiftWrap = false,
                        bool showPlatformBadge = false, uint8_t gameStatus = 0);

// ── v2.0 Tactile Retro-Modern Primitives & Reusable Widgets ──────────────────

// iiSU corner platform micro-badge (crisp rounded colored pill/pip readable at 720p)
void drawPlatformMicroBadge(nxui::Renderer& r, nxui::Font& font,
                            float x, float y,
                            const std::string& platformTag,
                            bool isHomebrew, bool isRetro);

// Completion status pill badge (1=Playing, 2=Backlog, 3=Beaten, 4=100%, 5=Dropped)
void drawGameStatusBadge(nxui::Renderer& r, nxui::Font& font,
                         float x, float y,
                         uint8_t status, bool compact = false);

// Rounded glass/porcelain settings section card with uppercase micro-header & specular rim
void drawSectionCard(nxui::Renderer& r, nxui::Font& font,
                     const ChrysalisTheme& t, const nxui::Rect& rect,
                     const char* headerTitle);
void drawSectionCard(nxui::Renderer& r, nxui::Font& font,
                     const ChrysalisPalette& pal, const nxui::Rect& rect,
                     const char* headerTitle);

// 46x24px animated pill toggle switch with accent track & glowing sliding white circular thumb
void drawPillToggle(nxui::Renderer& r, const ChrysalisTheme& t,
                    float x, float y, bool on,
                    float animT = -1.0f, bool focused = false);
void drawPillToggle(nxui::Renderer& r, const ChrysalisPalette& pal,
                    float x, float y, bool on,
                    float animT = -1.0f, bool focused = false);

// Rounded pill slider track + accent fill + circular knob + right % value badge
void drawSliderBar(nxui::Renderer& r, nxui::Font& font,
                   const ChrysalisTheme& t, const nxui::Rect& barRect,
                   float value01, const char* labelRight = nullptr,
                   bool focused = false);
void drawSliderBar(nxui::Renderer& r, nxui::Font& font,
                   const ChrysalisPalette& pal, const nxui::Rect& barRect,
                   float value01, const char* labelRight = nullptr,
                   bool focused = false);

// Sleek vertical scrollbar track + thumb
void drawScrollbar(nxui::Renderer& r, const ChrysalisTheme& t,
                   const nxui::Rect& trackRect,
                   float scrollFrac, float visibleFrac);
void drawScrollbar(nxui::Renderer& r, const ChrysalisPalette& pal,
                   const nxui::Rect& trackRect,
                   float scrollFrac, float visibleFrac);

// Multi-segment Wii U / Switch-style storage bar + compact color legend
void drawSegmentedStorageBar(nxui::Renderer& r, nxui::Font& font,
                             const ChrysalisTheme& t, const nxui::Rect& rect,
                             float gamesFrac, float albumFrac,
                             float cacheFrac, float otherFrac);
void drawSegmentedStorageBar(nxui::Renderer& r, nxui::Font& font,
                             const ChrysalisPalette& pal, const nxui::Rect& rect,
                             float gamesFrac, float albumFrac,
                             float cacheFrac, float otherFrac);

// Live FFT spectrum equalizer bars (reusable in HOME pill, R Quick Drawer & YouTube Music)
void drawFftVisualizer(nxui::Renderer& r, const ChrysalisTheme& t,
                       const nxui::Rect& rect,
                       const float* bands, int bandCount,
                       float alpha = 1.0f, bool mirrored = false);
void drawFftVisualizer(nxui::Renderer& r, const ChrysalisPalette& pal,
                       const nxui::Rect& rect,
                       const float* bands, int bandCount,
                       float alpha = 1.0f, bool mirrored = false);

// Charming empty state glass card with emblem, title, subtitle & optional action hint pill
void drawEmptyStateCard(nxui::Renderer& r, nxui::Font& font,
                        const ChrysalisTheme& t, const nxui::Rect& rect,
                        const char* title, const char* subtitle,
                        const char* actionHint = nullptr);
void drawEmptyStateCard(nxui::Renderer& r, nxui::Font& font,
                        const ChrysalisPalette& pal, const nxui::Rect& rect,
                        const char* title, const char* subtitle,
                        const char* actionHint = nullptr);

// Frosted mini-pill button hint ([glyph] label); optionally outputs total rendered width
void drawButtonHintPill(nxui::Renderer& r, nxui::Font& font,
                        const ChrysalisTheme& t, float x, float y,
                        const char* glyph, const char* label,
                        float* outWidth = nullptr);
void drawButtonHintPill(nxui::Renderer& r, nxui::Font& font,
                        const ChrysalisPalette& pal, float x, float y,
                        const char* glyph, const char* label,
                        float* outWidth = nullptr);

// Scannable QR code card with quiet zone & crisp integer-aligned dark modules
void drawQrMatrix(nxui::Renderer& r, const nxui::Rect& rect,
                  int qrSize, const std::vector<uint8_t>& modules);

// Portrait 2:3 cover card renderer for Cinema Cover Flow layout
void drawPortraitCoverTile(nxui::Renderer& r, nxui::Font& font,
                           const ChrysalisTheme& t, const nxui::Rect& rect,
                           const nxui::Texture* coverTex,
                           const nxui::Texture* fallbackIcon,
                           const std::string& title,
                           bool focused, float focusAnim,
                           bool suspended, uint8_t gameStatus,
                           const std::string& platformTag,
                           bool showPlatformBadge);
void drawPortraitCoverTile(nxui::Renderer& r, nxui::Font& font,
                           const ChrysalisPalette& pal, const nxui::Rect& rect,
                           const nxui::Texture* coverTex,
                           const nxui::Texture* fallbackIcon,
                           const std::string& title,
                           bool focused, float focusAnim,
                           bool suspended, uint8_t gameStatus,
                           const std::string& platformTag,
                           bool showPlatformBadge);

// Floating Top-Left [L] Profile + Live Discord Social Pill & Top-Right [R] Status Pill
void drawTopStatusPills(nxui::Renderer& ren, const SystemStatusSnapshot& status,
                        const std::string& profileName, const nxui::Texture* avatar,
                        int totalGames, int raPoints,
                        const ChrysalisPalette& pal, ChrysalisFonts& fonts, int glassTarget = -1,
                        bool discordOnline = false, int friendsOnline = 0, int unreadDms = 0,
                        bool showSocTemp = false);

// Centered Floating Bottom Dock Pill (8 authentic Nintendo 3DS icon pods)
struct DockIconSet {
    // 0=Home, 1=Grid, 2=Hero, 3=Snapshots/Camera, 4=Activity, 5=Trophy, 6=Theme, 7=Settings, 8=YouTube Music (3DS Sound)
    std::unique_ptr<nxui::Texture> tex[9];
};
struct DockRenderSlot {
    DockAction           action = DockAction::Home;
    std::string          label;
    const nxui::Texture* customIcon = nullptr; // Non-owning per-frame .nro icon when action == HomebrewApp
};
struct DockLayout {
    nxui::Rect pillRect;
    nxui::Rect itemRects[8];
};
DockLayout computeDockLayout(float screenW, float screenH);
void drawDockSlotPod(nxui::Renderer& ren, const nxui::Rect& ir,
                     const DockRenderSlot& slot, bool active,
                     HomeLayoutMode layoutMode, VisualMode visualMode,
                     const ChrysalisPalette& pal, ChrysalisFonts& fonts,
                     bool showUpdateBadge = false,
                     int overrideDockStyle = -1);
void drawBottomDock(nxui::Renderer& ren, const DockLayout& layout,
                    int focusedIdx, bool dockFocused,
                    HomeLayoutMode layoutMode, VisualMode visualMode,
                    const ChrysalisPalette& pal, ChrysalisFonts& fonts, int glassTarget = -1,
                    const DockIconSet* dockIcons = nullptr,
                    bool settingsBadge = false,
                    const DockRenderSlot* customSlots = nullptr);

} // namespace draw
} // namespace chrysalis

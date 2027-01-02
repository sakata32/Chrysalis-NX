#pragma once
#include <nxui/core/Types.hpp>
#include "Texture.hpp"
#include <SDL2/SDL_ttf.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <list>
#include <vector>

namespace nxui {

class Renderer;
class GpuDevice;

class Font {
public:
    Font() = default;
    ~Font();

    Font(const Font&) = delete;
    Font& operator=(const Font&) = delete;

    bool load(GpuDevice& gpu, Renderer& ren,
              const std::string& path, int ptSize);

    // Open a TTF/OTF already mapped in memory (e.g. pl shared font). The buffer
    // must outlive this Font (Nintendo sharedmem does).
    bool loadFromMemory(GpuDevice& gpu, Renderer& ren,
                        const void* data, std::size_t size, int ptSize);

    // Extra faces consulted when the primary font lacks a glyph (CJK).
    bool addFallbackFromMemory(const void* data, std::size_t size);
    void clearFallbacks();

    // Render a string to a texture (cached) and draw it
    void draw(Renderer& ren, const std::string& text,
              const Vec2& pos, const Color& color, float scale = 1.f);

    // Measure text dimensions
    Vec2 measure(const std::string& text) const;

    // Clear all cached glyph textures (call before GPU descriptor reset)
    void clearCache();

    bool maintenanceRequested() const { return m_maintenanceRequested; }
    std::size_t cacheBytes() const { return m_cacheBytes; }
    std::size_t cacheEntryCount() const { return m_lruList.size(); }
    void trimCache(std::size_t maxEntries = 72,
                   std::size_t maxBytes = 2u * 1024u * 1024u);

    // Dynamic DPI raster scale (1.0 = 720p handheld, 1.5 = crisp 1080p docked).
    // Reopens in-memory TTF faces at logicalPtSize * scale with zero SD I/O;
    // measure() and draw() remain strictly in logical 1280x720 coordinates!
    bool setRasterScale(float scale);
    float rasterScale() const { return m_rasterScale; }

    int ptSize() const { return m_logicalPtSize > 0 ? m_logicalPtSize : m_ptSize; }
    std::uint64_t revision() const { return m_revision; }
    bool valid() const { return m_font != nullptr; }

private:
    Texture* getOrRender(GpuDevice& gpu, Renderer& ren, const std::string& text);
    SDL_Surface* renderTextSurface(const std::string& text) const;
    TTF_Font* fontForCodepoint(std::uint32_t cp) const;
    bool primaryCovers(const std::string& text) const;
    void closePrimary();

    TTF_Font* m_font = nullptr;
    std::vector<uint8_t> m_ownedFontData;
    const void* m_extFontData = nullptr;
    std::size_t m_extFontSize = 0;
    std::string m_fontPath;
    std::vector<TTF_Font*> m_fallbacks;
    std::vector<std::pair<const void*, std::size_t>> m_fallbackMemSources;
    int       m_ptSize = 0;
    int       m_logicalPtSize = 0;
    float     m_rasterScale = 1.0f;
    GpuDevice* m_gpu = nullptr;
    Renderer*  m_ren = nullptr;
    std::uint64_t m_revision = 0;

    static constexpr std::size_t kMaxCacheEntries = 160;
    static constexpr std::size_t kMaxCacheBytes = 3u * 1024u * 1024u;
    static constexpr std::size_t kGpuHeadroom = 768u * 1024u;

    struct CacheEntry {
        std::string   key;
        Texture       tex;
        int           w = 0, h = 0;
        std::uint64_t lastUsedFrame = 0;
    };
    using LruList = std::list<CacheEntry>;
    using LruMap  = std::unordered_map<std::string, LruList::iterator>;

    LruList m_lruList;
    LruMap  m_lruMap;
    mutable std::unordered_map<std::string, Vec2> m_measureCache;
    std::size_t m_cacheBytes = 0;
    bool m_maintenanceRequested = false;
};

} // namespace nxui

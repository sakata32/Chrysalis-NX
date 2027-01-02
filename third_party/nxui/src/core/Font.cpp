#include <nxui/core/Font.hpp>
#include <nxui/core/Renderer.hpp>
#include <nxui/core/GpuDevice.hpp>
#include <SDL2/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace nxui {

namespace {

bool nextUtf8(const char*& p, const char* end, std::uint32_t& cp) {
    if (p >= end)
        return false;
    const unsigned char c0 = static_cast<unsigned char>(*p++);
    if (c0 < 0x80) {
        cp = c0;
        return true;
    }
    if ((c0 & 0xE0) == 0xC0 && p < end) {
        const unsigned char c1 = static_cast<unsigned char>(*p++);
        cp = (std::uint32_t(c0 & 0x1F) << 6) | std::uint32_t(c1 & 0x3F);
        return true;
    }
    if ((c0 & 0xF0) == 0xE0 && p + 1 < end) {
        const unsigned char c1 = static_cast<unsigned char>(*p++);
        const unsigned char c2 = static_cast<unsigned char>(*p++);
        cp = (std::uint32_t(c0 & 0x0F) << 12) | (std::uint32_t(c1 & 0x3F) << 6)
            | std::uint32_t(c2 & 0x3F);
        return true;
    }
    if ((c0 & 0xF8) == 0xF0 && p + 2 < end) {
        const unsigned char c1 = static_cast<unsigned char>(*p++);
        const unsigned char c2 = static_cast<unsigned char>(*p++);
        const unsigned char c3 = static_cast<unsigned char>(*p++);
        cp = (std::uint32_t(c0 & 0x07) << 18) | (std::uint32_t(c1 & 0x3F) << 12)
            | (std::uint32_t(c2 & 0x3F) << 6) | std::uint32_t(c3 & 0x3F);
        return true;
    }
    cp = 0xFFFD;
    return true;
}

TTF_Font* openMemoryFace(const void* data, std::size_t size, int ptSize) {
    if (!data || size == 0 || ptSize <= 0)
        return nullptr;
    SDL_RWops* rw = SDL_RWFromConstMem(data, static_cast<int>(size));
    if (!rw)
        return nullptr;
    // freesrc=1 frees the RWops wrapper only; const sharedmem stays mapped.
    TTF_Font* font = TTF_OpenFontRW(rw, 1, ptSize);
    if (!font)
        std::fprintf(stderr, "[Font] TTF_OpenFontRW failed: %s\n", TTF_GetError());
    return font;
}

} // namespace

Font::~Font() {
    clearFallbacks();
    closePrimary();
}

void Font::closePrimary() {
    if (m_font) {
        TTF_CloseFont(m_font);
        m_font = nullptr;
    }
    m_ownedFontData.clear();
    m_ownedFontData.shrink_to_fit();
    m_extFontData = nullptr;
    m_extFontSize = 0;
    m_fontPath.clear();
}

void Font::clearFallbacks() {
    for (TTF_Font* face : m_fallbacks)
        TTF_CloseFont(face);
    m_fallbacks.clear();
    m_fallbackMemSources.clear();
}

bool Font::load(GpuDevice& gpu, Renderer& ren,
                const std::string& path, int ptSize)
{
    // Read the entire .ttf into RAM once so FreeType NEVER issues synchronous
    // SD card seeks/reads during onRender() when background workers touch SD!
    std::vector<uint8_t> memBuf;
    if (std::FILE* fp = std::fopen(path.c_str(), "rb")) {
        if (std::fseek(fp, 0, SEEK_END) == 0) {
            long sz = std::ftell(fp);
            if (sz > 0 && sz <= 8 * 1024 * 1024) {
                std::rewind(fp);
                memBuf.resize(static_cast<std::size_t>(sz));
                if (std::fread(memBuf.data(), 1, memBuf.size(), fp) != memBuf.size()) {
                    memBuf.clear();
                }
            }
        }
        std::fclose(fp);
    }

    TTF_Font* newFont = nullptr;
    if (!memBuf.empty()) {
        newFont = openMemoryFace(memBuf.data(), memBuf.size(), ptSize);
    }
    if (!newFont) {
        memBuf.clear();
        newFont = TTF_OpenFont(path.c_str(), ptSize);
    }
    if (!newFont) {
        std::fprintf(stderr, "[Font] TTF_OpenFont failed: %s\n", TTF_GetError());
        return false;
    }

    clearFallbacks();
    closePrimary();
    m_ownedFontData = std::move(memBuf);
    m_fontPath = path;
    m_font = newFont;
    m_gpu = &gpu;
    m_ren = &ren;
    m_ptSize = ptSize;
    m_logicalPtSize = ptSize;
    m_rasterScale = 1.0f;
    ++m_revision;
    clearCache();
    return true;
}

bool Font::loadFromMemory(GpuDevice& gpu, Renderer& ren,
                          const void* data, std::size_t size, int ptSize)
{
    TTF_Font* newFont = openMemoryFace(data, size, ptSize);
    if (!newFont)
        return false;

    clearFallbacks();
    closePrimary();
    m_extFontData = data;
    m_extFontSize = size;
    m_font = newFont;
    m_gpu = &gpu;
    m_ren = &ren;
    m_ptSize = ptSize;
    m_logicalPtSize = ptSize;
    m_rasterScale = 1.0f;
    ++m_revision;
    clearCache();
    return true;
}

bool Font::addFallbackFromMemory(const void* data, std::size_t size) {
    if (!m_font || m_ptSize <= 0)
        return false;
    TTF_Font* face = openMemoryFace(data, size, m_ptSize);
    if (!face)
        return false;
    m_fallbacks.push_back(face);
    m_fallbackMemSources.emplace_back(data, size);
    ++m_revision;
    clearCache();
    return true;
}

bool Font::setRasterScale(float scale) {
    scale = std::clamp(scale, 1.0f, 2.0f);
    if (!m_font || m_logicalPtSize <= 0)
        return false;
    if (std::fabs(scale - m_rasterScale) < 0.01f)
        return false;

    const int newPt = std::max(6, static_cast<int>(std::lround(static_cast<float>(m_logicalPtSize) * scale)));
    TTF_Font* newPrimary = nullptr;
    if (!m_ownedFontData.empty()) {
        newPrimary = openMemoryFace(m_ownedFontData.data(), m_ownedFontData.size(), newPt);
    } else if (m_extFontData && m_extFontSize > 0) {
        newPrimary = openMemoryFace(m_extFontData, m_extFontSize, newPt);
    } else if (!m_fontPath.empty()) {
        newPrimary = TTF_OpenFont(m_fontPath.c_str(), newPt);
    }
    if (!newPrimary)
        return false;

    if (m_gpu) {
        m_gpu->waitForTextureUploads();
        m_gpu->waitIdle();
    }

    std::vector<TTF_Font*> newFallbacks;
    newFallbacks.reserve(m_fallbackMemSources.size());
    for (const auto& [srcData, srcSize] : m_fallbackMemSources) {
        if (TTF_Font* fb = openMemoryFace(srcData, srcSize, newPt)) {
            newFallbacks.push_back(fb);
        }
    }

    TTF_CloseFont(m_font);
    m_font = newPrimary;
    for (TTF_Font* oldFb : m_fallbacks)
        TTF_CloseFont(oldFb);
    m_fallbacks = std::move(newFallbacks);

    m_ptSize = newPt;
    m_rasterScale = scale;
    ++m_revision;
    clearCache();
    return true;
}

TTF_Font* Font::fontForCodepoint(std::uint32_t cp) const {
    if (m_font && TTF_GlyphIsProvided32(m_font, cp))
        return m_font;
    for (TTF_Font* face : m_fallbacks) {
        if (face && TTF_GlyphIsProvided32(face, cp))
            return face;
    }
    return m_font;
}

bool Font::primaryCovers(const std::string& text) const {
    if (!m_font)
        return false;
    if (m_fallbacks.empty())
        return true;
    const char* p = text.data();
    const char* end = p + text.size();
    std::uint32_t cp = 0;
    while (nextUtf8(p, end, cp)) {
        if (cp == 0)
            continue;
        if (!TTF_GlyphIsProvided32(m_font, cp))
            return false;
    }
    return true;
}

SDL_Surface* Font::renderTextSurface(const std::string& text) const {
    if (!m_font || text.empty())
        return nullptr;

    SDL_Color white = {255, 255, 255, 255};
    if (primaryCovers(text))
        return TTF_RenderUTF8_Blended(m_font, text.c_str(), white);

    // Mixed-script path: render each glyph with the first face that provides it.
    struct GlyphBlit {
        SDL_Surface* surface = nullptr;
        int advance = 0;
        int minx = 0;
        int faceAscent = 0;
        GlyphBlit() = default;
        ~GlyphBlit() { if (surface) SDL_FreeSurface(surface); }
        GlyphBlit(const GlyphBlit&) = delete;
        GlyphBlit& operator=(const GlyphBlit&) = delete;
        GlyphBlit(GlyphBlit&& o) noexcept
            : surface(o.surface), advance(o.advance), minx(o.minx), faceAscent(o.faceAscent) {
            o.surface = nullptr;
        }
        GlyphBlit& operator=(GlyphBlit&& o) noexcept {
            if (this != &o) {
                if (surface) SDL_FreeSurface(surface);
                surface = o.surface;
                advance = o.advance;
                minx = o.minx;
                faceAscent = o.faceAscent;
                o.surface = nullptr;
            }
            return *this;
        }
    };
    std::vector<GlyphBlit> glyphs;
    glyphs.reserve(text.size());

    int totalAdvance = 0;
    int maxAscent = 0;
    int maxDescent = 0;
    const char* p = text.data();
    const char* end = p + text.size();
    std::uint32_t cp = 0;
    while (nextUtf8(p, end, cp)) {
        if (cp == 0)
            continue;
        TTF_Font* face = fontForCodepoint(cp);
        if (!face)
            face = m_font;
        int minx = 0, maxx = 0, miny = 0, maxy = 0, advance = 0;
        if (TTF_GlyphMetrics32(face, cp, &minx, &maxx, &miny, &maxy, &advance) != 0)
            advance = TTF_FontHeight(face) / 2;
        SDL_Surface* g = TTF_RenderGlyph32_Blended(face, cp, white);
        const bool isCombining = (cp >= 0x0300u && cp <= 0x036Fu);
        GlyphBlit blit;
        blit.surface = g;
        blit.advance = isCombining ? std::max(0, advance) : (advance > 0 ? advance : (g ? g->w : 0));
        blit.minx = minx;
        blit.faceAscent = TTF_FontAscent(face);
        totalAdvance += blit.advance;
        maxAscent = std::max(maxAscent, blit.faceAscent);
        maxDescent = std::max(maxDescent, -TTF_FontDescent(face));
        glyphs.push_back(std::move(blit));
    }

    if (glyphs.empty())
        return nullptr;

    const int width = std::max(1, totalAdvance + 4);
    const int height = std::max(1, maxAscent + maxDescent + 4);
    SDL_Surface* out = SDL_CreateRGBSurfaceWithFormat(0, width, height, 32,
                                                      SDL_PIXELFORMAT_ABGR8888);
    if (!out) {
        return nullptr;
    }
    SDL_SetSurfaceBlendMode(out, SDL_BLENDMODE_BLEND);

    int penX = 0;
    const int baseline = maxAscent;
    for (auto& g : glyphs) {
        if (g.surface) {
            // TTF_RenderGlyph32_Blended already positions the glyph relative to its face's top/ascent!
            const int rawX = (g.advance == 0)
                ? (penX + g.minx)
                : (penX + std::min(0, g.minx));
            SDL_Rect dst{
                std::clamp(rawX, 0, std::max(0, width - g.surface->w)),
                baseline - g.faceAscent,
                g.surface->w,
                g.surface->h};
            SDL_BlitSurface(g.surface, nullptr, out, &dst);
            SDL_FreeSurface(g.surface);
            g.surface = nullptr;
        }
        penX += g.advance;
    }
    return out;
}

Vec2 Font::measure(const std::string& text) const {
    if (!m_font || text.empty()) return {0, 0};
    const float invScale = (m_rasterScale > 0.01f) ? (1.0f / m_rasterScale) : 1.0f;
    const auto cached = m_lruMap.find(text);
    if (cached != m_lruMap.end())
        return {static_cast<float>(cached->second->w) * invScale,
                static_cast<float>(cached->second->h) * invScale};

    const auto mhit = m_measureCache.find(text);
    if (mhit != m_measureCache.end())
        return mhit->second;

    Vec2 result{};
    if (primaryCovers(text)) {
        int w = 0, h = 0;
        TTF_SizeUTF8(m_font, text.c_str(), &w, &h);
        result = {static_cast<float>(w) * invScale, static_cast<float>(h) * invScale};
    } else {
        int totalAdvance = 0;
        int maxAscent = 0;
        int maxDescent = 0;
        const char* p = text.data();
        const char* end = p + text.size();
        std::uint32_t cp = 0;
        while (nextUtf8(p, end, cp)) {
            if (cp == 0)
                continue;
            TTF_Font* face = fontForCodepoint(cp);
            if (!face)
                face = m_font;
            int minx = 0, maxx = 0, miny = 0, maxy = 0, advance = 0;
            if (TTF_GlyphMetrics32(face, cp, &minx, &maxx, &miny, &maxy, &advance) != 0)
                advance = TTF_FontHeight(face) / 2;
            totalAdvance += advance > 0 ? advance : 0;
            maxAscent = std::max(maxAscent, TTF_FontAscent(face));
            maxDescent = std::max(maxDescent, -TTF_FontDescent(face));
        }
        result = {static_cast<float>(std::max(1, totalAdvance)) * invScale,
                  static_cast<float>(std::max(1, maxAscent + maxDescent)) * invScale};
    }
    if (m_measureCache.size() > 512) m_measureCache.clear();
    m_measureCache[text] = result;
    return result;
}

void Font::clearCache() {
    m_lruList.clear();
    m_lruMap.clear();
    m_measureCache.clear();
    m_cacheBytes = 0;
    m_maintenanceRequested = false;
}

void Font::trimCache(std::size_t maxEntries, std::size_t maxBytes) {
    while (!m_lruList.empty() &&
           (m_lruList.size() > maxEntries || m_cacheBytes > maxBytes)) {
        auto victim = std::prev(m_lruList.end());
        const std::size_t bytes = victim->tex.allocationSize();
        m_lruMap.erase(victim->key);
        m_lruList.erase(victim);
        m_cacheBytes = bytes <= m_cacheBytes ? m_cacheBytes - bytes : 0;
    }
    m_maintenanceRequested = false;
}

Texture* Font::getOrRender(GpuDevice& gpu, Renderer& ren, const std::string& text) {
    const std::uint64_t curFrame = gpu.frameCount();
    auto it = m_lruMap.find(text);
    if (it != m_lruMap.end()) {
        it->second->lastUsedFrame = curFrame;
        m_lruList.splice(m_lruList.begin(), m_lruList, it->second);
        return &it->second->tex;
    }

    SDL_Surface* surface = renderTextSurface(text);
    if (!surface) return nullptr;

    // Skip redundant surface allocation + pixel conversion when already ABGR8888!
    SDL_Surface* rgba = surface;
    if (!surface->format || surface->format->format != SDL_PIXELFORMAT_ABGR8888) {
        rgba = SDL_ConvertSurfaceFormat(surface, SDL_PIXELFORMAT_ABGR8888, 0);
        SDL_FreeSurface(surface);
        if (!rgba) return nullptr;
    }

    SDL_LockSurface(rgba);
    const uint8_t* pixels = static_cast<const uint8_t*>(rgba->pixels);
    int w = rgba->w, h = rgba->h, pitch = rgba->pitch;

    constexpr std::size_t kTextureAllocationAlignment = 4096u;
    const std::size_t estimatedBytes =
        (static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u +
         kTextureAllocationAlignment - 1u) &
        ~(kTextureAllocationAlignment - 1u);

    const std::size_t maxCacheBytes = (m_rasterScale > 1.05f) ? (kMaxCacheBytes * 2u) : kMaxCacheBytes;
    auto overBudget = [&]() {
        return m_lruList.size() >= kMaxCacheEntries ||
               m_cacheBytes + estimatedBytes > maxCacheBytes ||
               gpu.imageMemoryAvailableEffective() < estimatedBytes + kGpuHeadroom;
    };

    if (overBudget()) {
        // Evict oldest stale LRU entries on-demand so continuous scrolling
        // never hits kMaxCacheEntries and drops text. Never evict an entry
        // already referenced by the current unsubmitted frame's command buffer.
        constexpr std::size_t kEvictBatch = 16u;
        const std::size_t cushionEntries =
            kMaxCacheEntries > kEvictBatch ? (kMaxCacheEntries - kEvictBatch) : 0u;
        std::size_t evicted = 0;
        while (!m_lruList.empty()) {
            const bool needMore = overBudget();
            const bool batching = (evicted > 0 && evicted < kEvictBatch &&
                                   m_lruList.size() > cushionEntries);
            if (!needMore && !batching)
                break;
            auto victim = std::prev(m_lruList.end());
            if (curFrame != 0 && victim->lastUsedFrame == curFrame)
                break; // Still referenced by the in-progress frame's command buffer.
            const std::size_t bytes = victim->tex.allocationSize();
            m_lruMap.erase(victim->key);
            m_lruList.erase(victim);
            m_cacheBytes = bytes <= m_cacheBytes ? m_cacheBytes - bytes : 0;
            ++evicted;
        }

        if (overBudget()) {
            // Allow a bounded single-frame burst when all cached entries were
            // drawn in this exact frame (so dense screens never vanish), while
            // still respecting hard GPU VRAM headroom.
            const bool gpuTight =
                gpu.imageMemoryAvailableEffective() < estimatedBytes + kGpuHeadroom;
            const bool hardBurstExceeded =
                m_lruList.size() >= kMaxCacheEntries + 64u ||
                m_cacheBytes + estimatedBytes > maxCacheBytes + (2u * 1024u * 1024u);
            m_maintenanceRequested = true;
            if (gpuTight || hardBurstExceeded) {
                SDL_UnlockSurface(rgba);
                SDL_FreeSurface(rgba);
                return nullptr;
            }
        }
    }

    m_lruList.emplace_front();
    auto& entry = m_lruList.front();
    entry.key = text;
    entry.w = w;
    entry.h = h;
    entry.lastUsedFrame = curFrame;
    if (!entry.tex.loadFromSurface(gpu, ren, pixels, w, h, pitch)) {
        m_lruList.pop_front();
        m_maintenanceRequested = true;
        SDL_UnlockSurface(rgba);
        SDL_FreeSurface(rgba);
        return nullptr;
    }
    m_cacheBytes += entry.tex.allocationSize();

    SDL_UnlockSurface(rgba);
    SDL_FreeSurface(rgba);

    m_lruMap[text] = m_lruList.begin();
    return &m_lruList.front().tex;
}

void Font::draw(Renderer& ren, const std::string& text,
                const Vec2& pos, const Color& color, float scale) {
    if (!m_font || !m_gpu || text.empty()) return;

    Texture* tex = getOrRender(*m_gpu, ren, text);
    if (!tex || !tex->valid()) return;

    const float invScale = (m_rasterScale > 0.01f) ? (1.0f / m_rasterScale) : 1.0f;
    float w = static_cast<float>(tex->width())  * invScale * scale;
    float h = static_cast<float>(tex->height()) * invScale * scale;
    ren.drawTexture(tex, {pos.x, pos.y, w, h}, color);
}

} // namespace nxui

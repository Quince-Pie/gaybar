#include "images.h"
#include "include/core/SkColorSpace.h"
#include "include/gpu/graphite/Image.h"
#include <cerrno>
#include <map>
#include <memory_resource>
#include <tuple>
#include <variant>

struct GraphiteImageCache::Storage final : std::pmr::memory_resource {
    struct Key {
        const GraphiteImages *provider;
        uint32_t source_id = 0;
        uint32_t w = 0, h = 0;
        uint64_t layer = 0;
    };
    struct Less {
        bool operator()(Key a, Key b) const
        {
            if (a.provider != b.provider)
                return std::less<const GraphiteImages *>{}(a.provider, b.provider);
            return std::tie(a.source_id, a.layer, a.w, a.h) <
                   std::tie(b.source_id, b.layer, b.w, b.h);
        }
    };
    struct Asset {
        sk_sp<SkImage> texture;
    };
    struct Working {
        sk_sp<SkSurface> surface;
        gb_working_stamp stamp;
    };
    using Value = std::variant<Asset, std::unique_ptr<Working>>;
    struct Entry {
        Value value;
        size_t charge = 0;
        Entry *newer = nullptr, *older = nullptr;
        const Key *key = nullptr;
    };
    size_t limit = 0, used = 0, peak = 0, node_bytes = 0;
    std::pmr::map<Key, Entry, Less> entries{this};
    Entry *newest = nullptr, *oldest = nullptr;
    void unlink(Entry *e)
    {
        if (e->older)
            e->older->newer = e->newer;
        else
            oldest = e->newer;
        if (e->newer)
            e->newer->older = e->older;
        else
            newest = e->older;
    }
    void front(Entry *e)
    {
        e->newer = nullptr;
        e->older = newest;
        if (newest)
            newest->newer = e;
        else
            oldest = e;
        newest = e;
    }
    void erase(Entry *e)
    {
        Key k = *e->key;
        unlink(e);
        used -= e->charge;
        entries.erase(k);
    }
    void forget(const GraphiteImages *provider)
    {
        auto it = entries.lower_bound({provider, 0});
        while (it != entries.end() && it->first.provider == provider) {
            auto *e = &(it++)->second;
            erase(e);
        }
    }
    void store(Key k, size_t charge, Value value)
    {
        /* All nodes in this ordered directory have the same allocator request.
         * Learn its exact size on first insertion. An entry that cannot ever
         * fit must not evict other images from this optional cache. */
        if (node_bytes > limit || charge > limit - node_bytes)
            return;
        size_t need = charge + node_bytes;
        while (oldest && need > limit - used)
            erase(oldest);
        used += charge;
        try {
            auto [it, inserted] = entries.try_emplace(k);
            if (!inserted) {
                used -= charge;
                return;
            }
            Entry &e = it->second;
            e.key = &it->first;
            e.charge = charge;
            e.value = std::move(value);
            front(&e);
        } catch (const std::bad_alloc &) {
            used -= charge;
        }
    }
    ~Storage()
    {
        while (oldest)
            erase(oldest);
    }

  private:
    void *do_allocate(size_t n, size_t alignment) override
    {
        node_bytes = n;
        if (n > limit - used)
            throw std::bad_alloc();
        void *p = std::pmr::new_delete_resource()->allocate(n, alignment);
        used += n;
        peak = std::max(peak, used);
        return p;
    }
    void do_deallocate(void *p, size_t n, size_t alignment) override
    {
        used -= n;
        std::pmr::new_delete_resource()->deallocate(p, n, alignment);
    }
    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override
    {
        return this == &other;
    }
};
GraphiteImageCache::GraphiteImageCache() : storage(std::make_unique<Storage>())
{
}
GraphiteImageCache::~GraphiteImageCache() = default;
gb_gpu_cache_metrics GraphiteImageCache::metrics() const
{
    return {uploads, hits, wraps, scratch_builds, scratch_hits, storage->used, storage->peak};
}
void GraphiteImageCache::limit(size_t n)
{
    while (storage->used > n && storage->oldest)
        storage->erase(storage->oldest);
    storage->limit = n;
}
GraphiteImages::~GraphiteImages()
{
    if (cache)
        cache->storage->forget(this);
}
sk_sp<SkImage> GraphiteImages::findOrCreate(skgpu::graphite::Recorder *r, const SkImage *src,
                                            SkImage::RequiredProperties props)
{
    GraphiteImageCache::Storage::Key key{this, src ? src->uniqueID() : 0u,
                                         props.fMipmapped ? 0u : 1u, 0u, 0u};
    if (cache && key.source_id && !props.fMipmapped) {
        auto &c = *cache->storage;
        auto it = c.entries.find(key);
        if (it != c.entries.end()) {
            auto *e = &it->second;
            c.unlink(e);
            c.front(e);
            ++cache->hits;
            return std::get<GraphiteImageCache::Storage::Asset>(e->value).texture;
        }
    }
    auto texture = SkImages::TextureFromImage(r, src, props);
    if (!texture || texture->width() != src->width() || texture->height() != src->height() ||
        texture->alphaType() != src->alphaType() ||
        !SkColorSpace::Equals(texture->colorSpace(), src->colorSpace()) ||
        (props.fMipmapped && (src->width() > 1 || src->height() > 1) && !texture->hasMipmaps())) {
        error = -ENOTSUP;
        return nullptr;
    }
    if (cache) {
        ++cache->uploads;
        if (key.source_id && !props.fMipmapped) {
            size_t gpu_bytes = texture->textureSize();
            if (gpu_bytes)
                cache->storage->store(key, gpu_bytes, GraphiteImageCache::Storage::Asset{texture});
        }
    }
    return texture;
}
sk_sp<SkImage> GraphiteImages::asset(skgpu::graphite::Recorder *r, const SkImage *src,
                                     uint64_t bytes)
{
    (void)bytes;
    GraphiteImageCache::Storage::Key key{this, src ? src->uniqueID() : 0u};
    if (cache) {
        auto &c = *cache->storage;
        auto it = c.entries.find(key);
        if (it != c.entries.end()) {
            auto *e = &it->second;
            c.unlink(e);
            c.front(e);
            ++cache->hits;
            return std::get<GraphiteImageCache::Storage::Asset>(e->value).texture;
        }
    }
    auto texture = findOrCreate(r, src, {.fMipmapped = src->width() > 1 || src->height() > 1});
    if (!texture || (texture->colorType() != kRGBA_F16_SkColorType &&
                     texture->colorType() != kRGBA_8888_SkColorType &&
                     texture->colorType() != kBGRA_8888_SkColorType)) {
        error = -ENOTSUP;
        return nullptr;
    }
    size_t gpu_bytes = texture->textureSize();
    if (cache && gpu_bytes)
        cache->storage->store(key, gpu_bytes, GraphiteImageCache::Storage::Asset{texture});
    return texture;
}

void GraphiteImages::clear()
{
    if (cache)
        cache->storage->forget(this);
}
void GraphiteImages::drop_layer(uint64_t scene)
{
    if (!cache || !scene)
        return;
    auto &c = *cache->storage;
    auto it = c.entries.lower_bound({this, 0, 0, 0, scene});
    while (it != c.entries.end() && it->first.provider == this && !it->first.source_id &&
           it->first.layer == scene)
        c.erase(&(it++)->second);
}
sk_sp<SkSurface> GraphiteImages::working(uint32_t w, uint32_t h, uint64_t layer, bool rec2020,
                                         gb_working_stamp *previous)
{
    if (!cache)
        return nullptr;
    auto &c = *cache->storage;
    // SkSurface dimensions fit in int. Group the two working gamuts without
    // increasing the directory node size for ordinary immutable assets.
    constexpr uint32_t gamut_bit = UINT32_C(1) << 31;
    uint32_t width_key = w | (rec2020 ? gamut_bit : 0);
    GraphiteImageCache::Storage::Key key{this, 0, width_key, h, layer};
    auto chosen = c.entries.find(key);
    if (chosen == c.entries.end()) {
        uint64_t best = UINT64_MAX;
        for (auto it = c.entries.lower_bound({this, 0, width_key, 0, layer}); it != c.entries.end();
             ++it) {
            const auto &k = it->first;
            if (k.provider != this || k.source_id || k.layer != layer ||
                ((k.w ^ width_key) & gamut_bit))
                break;
            uint64_t area = uint64_t(k.w & ~gamut_bit) * k.h;
            if (k.h >= h && area < best) {
                best = area;
                chosen = it;
            }
        }
    }
    if (chosen == c.entries.end())
        return nullptr;
    auto &e = chosen->second;
    c.unlink(&e);
    c.front(&e);
    ++cache->scratch_hits;
    auto &work = *std::get<std::unique_ptr<GraphiteImageCache::Storage::Working>>(e.value);
    *previous = work.stamp;
    work.stamp = {};
    return work.surface;
}
void GraphiteImages::keep(const sk_sp<SkSurface> &s, size_t charge, uint64_t layer, bool rec2020,
                          const gb_working_stamp &next)
{
    using Working = GraphiteImageCache::Storage::Working;
    if (!cache || !charge || charge > SIZE_MAX - sizeof(Working))
        return;
    auto &c = *cache->storage;
    GraphiteImageCache::Storage::Key key{this, 0,
                                         ((uint32_t)s->width() | (rec2020 ? UINT32_C(1) << 31 : 0)),
                                         (uint32_t)s->height(), layer};
    if (auto it = c.entries.find(key); it != c.entries.end()) {
        auto &work = *std::get<std::unique_ptr<Working>>(it->second.value);
        work.stamp = next;
        return;
    }
    if (charge + sizeof(Working) <= c.limit) {
        std::unique_ptr<Working> work(new (std::nothrow) Working{s, next});
        if (work)
            c.store(key, charge + sizeof(Working), std::move(work));
    }
}

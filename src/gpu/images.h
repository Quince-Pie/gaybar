#ifndef GAYBAR_GPU_IMAGES_H
#define GAYBAR_GPU_IMAGES_H
#include "include/core/SkSurface.h"
#include "include/gpu/graphite/ImageProvider.h"
#include "render/patch.h"
#include "vulkan.h"
#include <cstdint>
#include <memory>
struct GraphiteImageCache {
    GraphiteImageCache();
    ~GraphiteImageCache();
    struct Storage;
    std::unique_ptr<Storage> storage;
    void limit(size_t bytes);
    uint64_t uploads = 0, hits = 0, wraps = 0, scratch_builds = 0, scratch_hits = 0;
    gb_gpu_cache_metrics metrics() const;
};
class GraphiteImages final : public skgpu::graphite::ImageProvider
{
  public:
    explicit GraphiteImages(GraphiteImageCache *cache) : cache(cache)
    {
    }
    ~GraphiteImages() override;
    sk_sp<SkImage> findOrCreate(skgpu::graphite::Recorder *, const SkImage *,
                                SkImage::RequiredProperties) override;
    sk_sp<SkImage> asset(skgpu::graphite::Recorder *, const SkImage *, uint64_t source_bytes);
    sk_sp<SkSurface> working(uint32_t width, uint32_t height, uint64_t layer, bool rec2020,
                             gb_working_stamp *previous);
    void keep(const sk_sp<SkSurface> &surface, size_t bytes, uint64_t layer, bool rec2020,
              const gb_working_stamp &next);
    void clear();
    void drop_layer(uint64_t scene);
    int error = 0;

  private:
    GraphiteImageCache *cache;
};
#endif

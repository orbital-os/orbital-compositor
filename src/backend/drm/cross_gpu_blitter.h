// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ORBITAL_BACKEND_DRM_CROSS_GPU_BLITTER_H_
#define ORBITAL_BACKEND_DRM_CROSS_GPU_BLITTER_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "base/geometry.h"
#include "render/sync_fence.h"

struct gbm_bo;

namespace orbital::backend {

class DrmDeviceApi;
class DrmFramebuffer;

// Copies frames rendered on one GPU into buffers native to the GPU that scans
// them out, with that GPU's own EGL context. For drivers that cannot scan out
// another GPU's linear buffer, such as nvidia-drm.
class CrossGpuBlitter
{
public:
    struct Result {
        DrmFramebuffer *framebuffer = nullptr;
        std::shared_ptr<render::SyncFence> acquireFence;
        std::function<void()> release;
    };

    // Keeps a duplicate of `drmFd`. Results must be released before the blitter
    // is destroyed.
    static std::unique_ptr<CrossGpuBlitter> create(int drmFd, uint32_t format);
    ~CrossGpuBlitter();

    CrossGpuBlitter(const CrossGpuBlitter &) = delete;
    CrossGpuBlitter &operator=(const CrossGpuBlitter &) = delete;

    // Copies `srcBo` into a native scanout framebuffer on `device`; a null
    // framebuffer means failure.
    // - `srcSurfaceKey` is the gbm_surface that owns `srcBo`.
    // - `inFence` signals once `srcBo` is drawn; invalid means it already is.
    // - `useOutFence` returns an acquireFence for KMS IN_FENCE_FD where the
    //   driver has one; without it the copy has finished on return.
    // Preserves the caller's current EGL context and surfaces.
    Result blit(DrmDeviceApi *device, const void *srcSurfaceKey, gbm_bo *srcBo,
                const base::Size &size, const std::vector<uint64_t> &modifiers,
                const render::SyncFence &inFence, bool useOutFence);

    // Must be called before a source surface is destroyed.
    void retireSourceSurface(const void *srcSurfaceKey);

private:
    struct Impl;

    explicit CrossGpuBlitter(std::unique_ptr<Impl> impl);

    std::unique_ptr<Impl> m_impl;
};

} // namespace orbital::backend

#endif // ORBITAL_BACKEND_DRM_CROSS_GPU_BLITTER_H_

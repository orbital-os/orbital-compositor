// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ORBITAL_BACKEND_DRM_FOREIGN_BUFFER_COPIER_H_
#define ORBITAL_BACKEND_DRM_FOREIGN_BUFFER_COPIER_H_

#include <memory>

#include "render/dmabuf.h"

struct gbm_device;

namespace orbital::backend {

// Lets the rendering GPU read client buffers only another GPU understands, such
// as a game's block-linear buffers in NVIDIA video memory: the GPU that owns
// them copies them into linear memory of the rendering GPU. With Vulkan, since
// nvidia's GL cannot write another GPU's memory, and on a queue of its own where
// there is one, so the copy does not wait behind the game.
class ForeignBufferCopier
{
public:
    // `drmFd` is any node of the GPU that owns the buffers. Null without a
    // Vulkan driver that can do this.
    static std::shared_ptr<ForeignBufferCopier> create(int drmFd);
    ~ForeignBufferCopier();

    ForeignBufferCopier(const ForeignBufferCopier &) = delete;
    ForeignBufferCopier &operator=(const ForeignBufferCopier &) = delete;

    // What prepare() accepts, never linear or implicit layouts.
    const render::DmaBufFormats &formats() const;

    // Null when the GPU cannot read the buffer. `target` allocates the linear
    // memory, on the first copy only, and must outlive that.
    std::unique_ptr<render::DmaBufCopy> prepare(const render::DmaBufAttributes &source,
                                                gbm_device *target);

private:
    class Copy;
    struct Impl;

    explicit ForeignBufferCopier(std::shared_ptr<Impl> impl);

    std::shared_ptr<Impl> m_impl;
};

} // namespace orbital::backend

#endif // ORBITAL_BACKEND_DRM_FOREIGN_BUFFER_COPIER_H_

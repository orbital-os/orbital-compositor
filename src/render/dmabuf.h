// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/gfx/native_pixmap_handle.h
//           chromium/src/gpu/command_buffer/common/capabilities.h
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#ifndef ORBITAL_RENDER_DMABUF_H_
#define ORBITAL_RENDER_DMABUF_H_

#include <sys/types.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <vector>


#include "core/scoped_fd.h"
#include "render/sync_fence.h"
#include "render/texture.h"
#include "base/geometry.h"

namespace orbital::render {

// linux-dmabuf allows at most four planes per buffer.
constexpr size_t kMaxDmaBufPlanes = 4;

struct DmaBufPlane {
    ScopedFd fd;
    uint32_t offset = 0;
    uint32_t stride = 0;
};

// One modifier shared by every plane; kept whole so the same description can go
// to KMS for scanout.
struct DmaBufAttributes {
    base::Size size;
    uint32_t format = 0; // DRM fourcc
    uint64_t modifier = 0;
    bool yInvert = false;
    std::vector<DmaBufPlane> planes;
};

// DRM_FORMAT_MOD_INVALID stands for the implicit modifier.
using DmaBufFormats = std::map<uint32_t, std::vector<uint64_t>>;

// What an output can show without composition.
struct DmaBufScanoutTarget {
    // The display device; 0 is the main device's own.
    dev_t device = 0;
    DmaBufFormats formats;
    // Another GPU's output. `formats` then holds only what can be composited as
    // well, whether or not the main device imports it itself.
    bool foreign = false;
    // Buffers allocated for `device` can also be composited.
    bool sampled = false;
};

// One client buffer that another GPU copies into memory this one can read.
class DmaBufCopy
{
public:
    virtual ~DmaBufCopy() = default;

    // The readable buffer, allocated on first use; null when that failed.
    virtual const DmaBufAttributes *target() = 0;

    // Copies the buffer's contents once `drawn` signals. Returns the fence of
    // the copy, or nothing when it failed.
    virtual std::optional<SyncFence> copy(const SyncFence &drawn) = 0;
};

// Null in tests and headless runs, in which case no linux-dmabuf global is
// advertised.
class DmaBufDevice
{
public:
    virtual ~DmaBufDevice() = default;

    virtual const DmaBufFormats& dmaBufFormats() const = 0;

    // 0 when it could not be determined, which downgrades the advertised
    // protocol version.
    virtual dev_t dmaBufMainDevice() const = 0;

    // The KMS device that scans buffers out, named by the scanout tranche. It
    // differs from the main device where display and render are split (Apple
    // silicon); on single-GPU hardware it is the same device.
    virtual dev_t dmaBufScanoutDevice() const { return dmaBufMainDevice(); }

    // The plane fds must outlive the returned texture; null when the import
    // fails.
    virtual std::shared_ptr<Texture> importDmaBuf(const DmaBufAttributes& attributes) = 0;
};

} // namespace orbital::render

#endif // ORBITAL_RENDER_DMABUF_H_

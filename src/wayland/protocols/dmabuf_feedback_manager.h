// Copyright 2022 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/wayland/wayland_dmabuf_feedback_manager.h
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#ifndef ORBITAL_WAYLAND_PROTOCOLS_DMABUF_FEEDBACK_MANAGER_H_
#define ORBITAL_WAYLAND_PROTOCOLS_DMABUF_FEEDBACK_MANAGER_H_

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "compositor/surface_observer.h"
#include "core/scoped_fd.h"
#include "render/dmabuf.h"

struct wl_client;
struct wl_resource;

namespace orbital::compositor {
class Compositor;
class Surface;
}

namespace orbital::wayland {

class DmaBufFeedback;
class DmaBufFeedbackTranche;
class DmaBufSurfaceFeedback;
class DmaBufSurfaceFeedbackRef;

// DRM fourcc -> (index into the format table -> modifier). The indices are what
// tranches actually carry over the wire.
using IndexedDrmFormatsAndModifiers = std::map<uint32_t, std::map<size_t, uint64_t>>;

class DmaBufFeedbackManager : public compositor::SurfaceObserver
{
public:
    DmaBufFeedbackManager(compositor::Compositor* compositor, render::DmaBufDevice* device);
    DmaBufFeedbackManager(const DmaBufFeedbackManager&) = delete;
    DmaBufFeedbackManager& operator=(const DmaBufFeedbackManager&) = delete;
    ~DmaBufFeedbackManager() override;

    compositor::Compositor* compositor() const { return m_compositor; }

    // The highest zwp_linux_dmabuf_v1 version this platform can honour: 6 when
    // the main device is known and a format table could be built, 3 otherwise.
    uint32_t versionSupportedByPlatform() const { return m_version; }

    bool isFormatSupported(uint32_t format) const;

    // The version < 4 way of advertising capabilities.
    void sendFormatsAndModifiers(wl_resource* resource) const;

    void getDefaultFeedback(wl_client* client, wl_resource* dmaBufResource, uint32_t feedbackId);
    void getSurfaceFeedback(wl_client* client, wl_resource* dmaBufResource, uint32_t feedbackId,
                            wl_resource* surfaceResource);

    const IndexedDrmFormatsAndModifiers& formatsAndModifiers() const
    {
        return m_formatsAndModifiers;
    }

    // What the output under a surface can scan out; an empty modifier list means
    // it only knows the implicit one. Absent, or without formats, no scanout
    // tranche is sent.
    using ScanoutTargetProvider =
        std::function<render::DmaBufScanoutTarget(const compositor::Surface*)>;
    void setScanoutTargets(ScanoutTargetProvider provider);

    // Takes a window's root surface and counts for its subsurfaces too. Every
    // change is re-sent to their feedback objects.
    void setScanoutCandidate(compositor::Surface* surface, bool candidate);
    bool isScanoutCandidate(const compositor::Surface* surface) const;

    void refreshScanoutTranches();
    // The surface may have moved to another output.
    void refreshScanoutTranche(compositor::Surface* surface);

    size_t surfaceFeedbackCount() const { return m_surfaceFeedbacks.size(); }

    // On the candidate surfaces: a dead candidate must not be found again by a surface reusing its address.
    void onSurfaceDestroying(compositor::Surface* surface) override;

private:
    friend class DmaBufSurfaceFeedback;
    friend class DmaBufSurfaceFeedbackRef;

    void sendFeedback(const DmaBufFeedback* feedback, wl_resource* resource) const;
    void sendTranche(const DmaBufFeedbackTranche* tranche, wl_resource* resource) const;
    void sendSurfaceFeedback(DmaBufSurfaceFeedback* surfaceFeedback) const;
    void removeSurfaceFeedback(compositor::Surface* surface);
    // Null when nothing the surface could use can be scanned out.
    std::unique_ptr<DmaBufFeedbackTranche> makeScanoutTranche(const compositor::Surface* surface);
    // Its place in the format table, which grows when it is new. Nothing when
    // the table is full.
    std::optional<size_t> tableIndex(uint32_t format, uint64_t modifier);

    compositor::Compositor* const m_compositor;
    uint32_t m_version = 0;
    IndexedDrmFormatsAndModifiers m_formatsAndModifiers;
    std::vector<std::pair<uint32_t, uint64_t>> m_formatTable;
    ScopedFd m_formatTableFd;
    size_t m_formatTableSize = 0;
    std::unique_ptr<DmaBufFeedback> m_defaultFeedback;
    // The KMS device; the main device may be a separate render node.
    dev_t m_scanoutDevice = 0;
    ScanoutTargetProvider m_scanoutTargets;
    std::set<compositor::Surface*> m_scanoutCandidates;
    std::map<compositor::Surface*, std::unique_ptr<DmaBufSurfaceFeedback>> m_surfaceFeedbacks;
};

} // namespace orbital::wayland

#endif // ORBITAL_WAYLAND_PROTOCOLS_DMABUF_FEEDBACK_MANAGER_H_

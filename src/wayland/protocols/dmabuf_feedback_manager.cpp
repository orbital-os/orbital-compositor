// Copyright 2022 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/wayland/wayland_dmabuf_feedback_manager.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "wayland/protocols/dmabuf_feedback_manager.h"

#include <drm_fourcc.h>
#include <linux-dmabuf-v1-server-protocol.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <set>
#include <utility>
#include <vector>

#include "compositor/surface.h"
#include "compositor/surface_observer.h"
#include "core/logging.h"
#include "render/dmabuf.h"
#include "wayland/server_util.h"

namespace orbital::wayland {

namespace {

enum TrancheFlags : uint32_t { kScanout = 1, kSampling = 2, kScanoutAndSampling = 3 };

// The wire layout of one format table entry.
struct DmaBufFeedbackFormat {
    uint32_t format;
    uint32_t padding;
    uint64_t modifier;
};

void feedback_destroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

const struct zwp_linux_dmabuf_feedback_v1_interface feedback_implementation = {
    feedback_destroy,
};

// Intel CCS modifiers leak memory on GBM to GL import, and one YVU420 modifier fails in minigbm.
const std::set<std::pair<uint64_t, uint64_t>>& modifierBlockList()
{
    static const std::set<std::pair<uint64_t, uint64_t>> list = {
        { DRM_FORMAT_INVALID, I915_FORMAT_MOD_Y_TILED_CCS },
        { DRM_FORMAT_INVALID, I915_FORMAT_MOD_Yf_TILED_CCS },
        { DRM_FORMAT_INVALID, I915_FORMAT_MOD_Y_TILED_GEN12_RC_CCS },
        { DRM_FORMAT_INVALID, I915_FORMAT_MOD_Y_TILED_GEN12_MC_CCS },
        { DRM_FORMAT_INVALID, I915_FORMAT_MOD_Y_TILED_GEN12_RC_CCS_CC },
        { DRM_FORMAT_INVALID, I915_FORMAT_MOD_4_TILED_DG2_RC_CCS },
        { DRM_FORMAT_INVALID, I915_FORMAT_MOD_4_TILED_DG2_MC_CCS },
        { DRM_FORMAT_INVALID, I915_FORMAT_MOD_4_TILED_DG2_RC_CCS_CC },
        { DRM_FORMAT_YVU420, DRM_FORMAT_MOD_QCOM_COMPRESSED },
    };
    return list;
}

// A sealed memfd holding `table`. Clients map it read-only, so it must not be
// growable or writable once handed out.
ScopedFd createFormatTable(const std::vector<std::pair<uint32_t, uint64_t>>& entries)
{
    std::vector<DmaBufFeedbackFormat> table;
    table.reserve(entries.size());
    for (const auto& [format, modifier] : entries)
        table.push_back({ format, 0, modifier });

    const size_t size = table.size() * sizeof(DmaBufFeedbackFormat);
    if (size == 0)
        return ScopedFd();

    ScopedFd fd(memfd_create("orbital-dmabuf-format-table",
                             MFD_CLOEXEC | MFD_ALLOW_SEALING));
    if (!fd.isValid()) {
        CF_WARNING(cfWayland) << "memfd_create failed for the dmabuf format table";
        return ScopedFd();
    }

    if (ftruncate(fd.get(), static_cast<off_t>(size)) != 0) {
        CF_WARNING(cfWayland) << "ftruncate failed for the dmabuf format table";
        return ScopedFd();
    }

    void* data = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
    if (data == MAP_FAILED) {
        CF_WARNING(cfWayland) << "mmap failed for the dmabuf format table";
        return ScopedFd();
    }
    std::memcpy(data, table.data(), size);
    munmap(data, size);

    if (fcntl(fd.get(), F_ADD_SEALS,
              F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE)
        != 0) {
        CF_WARNING(cfWayland) << "Failed to seal the dmabuf format table";
        return ScopedFd();
    }

    return fd;
}

} // namespace

class DmaBufFeedbackTranche
{
public:
    DmaBufFeedbackTranche(dev_t targetDeviceId, TrancheFlags flags,
                          IndexedDrmFormatsAndModifiers formatsAndModifiers)
        : m_targetDeviceId(targetDeviceId)
        , m_flags(flags)
        , m_formatsAndModifiers(std::move(formatsAndModifiers))
    {
    }

    DmaBufFeedbackTranche(const DmaBufFeedbackTranche&) = delete;
    DmaBufFeedbackTranche& operator=(const DmaBufFeedbackTranche&) = delete;

    dev_t targetDeviceId() const { return m_targetDeviceId; }

    TrancheFlags flags() const { return m_flags; }

    const IndexedDrmFormatsAndModifiers& formatsAndModifiers() const
    {
        return m_formatsAndModifiers;
    }

private:
    const dev_t m_targetDeviceId;
    const TrancheFlags m_flags;
    const IndexedDrmFormatsAndModifiers m_formatsAndModifiers;
};

// The default tranche must always be present; a scanout tranche goes first, since clients prefer earlier tranches.
class DmaBufFeedback
{
public:
    DmaBufFeedback(dev_t deviceId, std::unique_ptr<DmaBufFeedbackTranche> defaultTranche)
        : m_mainDeviceId(deviceId)
        , m_defaultTranche(std::move(defaultTranche))
    {
    }

    DmaBufFeedback(const DmaBufFeedback&) = delete;
    DmaBufFeedback& operator=(const DmaBufFeedback&) = delete;

    dev_t mainDeviceId() const { return m_mainDeviceId; }

    const DmaBufFeedbackTranche* defaultTranche() const { return m_defaultTranche.get(); }
    const DmaBufFeedbackTranche* scanoutTranche() const { return m_scanoutTranche.get(); }

    // Returns whether the tranche the client sees changed.
    bool setScanoutTranche(std::unique_ptr<DmaBufFeedbackTranche> tranche)
    {
        const bool changed = (tranche != nullptr) != (m_scanoutTranche != nullptr)
            || (tranche
                && (tranche->targetDeviceId() != m_scanoutTranche->targetDeviceId()
                    || tranche->flags() != m_scanoutTranche->flags()
                    || tranche->formatsAndModifiers()
                        != m_scanoutTranche->formatsAndModifiers()));
        m_scanoutTranche = std::move(tranche);
        return changed;
    }

private:
    const dev_t m_mainDeviceId;
    const std::unique_ptr<DmaBufFeedbackTranche> m_defaultTranche;
    std::unique_ptr<DmaBufFeedbackTranche> m_scanoutTranche;
};

class DmaBufSurfaceFeedbackRef
{
public:
    DmaBufSurfaceFeedbackRef(DmaBufSurfaceFeedback* surfaceFeedback, wl_resource* resource);
    DmaBufSurfaceFeedbackRef(const DmaBufSurfaceFeedbackRef&) = delete;
    DmaBufSurfaceFeedbackRef& operator=(const DmaBufSurfaceFeedbackRef&) = delete;
    ~DmaBufSurfaceFeedbackRef();

    wl_resource* resource() const { return m_resource; }
    void setInert() { m_surfaceFeedback = nullptr; }

private:
    DmaBufSurfaceFeedback* m_surfaceFeedback;
    wl_resource* const m_resource;
};

// Wine draws a game into a subsurface that covers the window's own surface.
static const compositor::Surface* rootOf(const compositor::Surface* surface)
{
    while (const compositor::Surface* parent = surface->parentSurface())
        surface = parent;
    return surface;
}

// A client may request one surface's feedback several times, so one surface feedback serves any number of resources.
class DmaBufSurfaceFeedback : public compositor::SurfaceObserver
{
public:
    DmaBufSurfaceFeedback(DmaBufFeedbackManager* manager, compositor::Surface* surface,
                          std::unique_ptr<DmaBufFeedback> feedback)
        : m_manager(manager)
        , m_surface(surface)
        , m_feedback(std::move(feedback))
    {
        m_surface->addSurfaceObserver(this);
    }

    ~DmaBufSurfaceFeedback() override
    {
        for (DmaBufSurfaceFeedbackRef* ref : m_refs)
            ref->setInert();
        m_surface->removeSurfaceObserver(this);
    }

    void onSurfaceDestroying(compositor::Surface* surface) override
    {
        // Deletes this; the manager drops the candidate through its own
        // observer, so nothing is re-sent for a surface on its way out.
        m_manager->removeSurfaceFeedback(surface);
    }

    void onSurfaceCommit(compositor::Surface*) override
    {
        // Feedback is often requested before the surface joins its window.
        if (rootOf(m_surface) != m_root)
            refresh();
    }

    // Tells the client when what its window can show has changed.
    void refresh()
    {
        m_root = rootOf(m_surface);
        if (m_feedback->setScanoutTranche(m_manager->makeScanoutTranche(m_surface)))
            m_manager->sendSurfaceFeedback(this);
    }

    void addRef(DmaBufSurfaceFeedbackRef* ref) { m_refs.insert(ref); }

    void removeRef(DmaBufSurfaceFeedbackRef* ref)
    {
        m_refs.erase(ref);
        if (m_refs.empty())
            m_manager->removeSurfaceFeedback(m_surface);
    }

    compositor::Surface* surface() const { return m_surface; }
    DmaBufFeedback* feedback() const { return m_feedback.get(); }
    const std::set<DmaBufSurfaceFeedbackRef*>& refs() const { return m_refs; }

private:
    DmaBufFeedbackManager* const m_manager;
    compositor::Surface* const m_surface;
    const std::unique_ptr<DmaBufFeedback> m_feedback;
    // Only compared; it may be gone.
    const compositor::Surface* m_root = nullptr;
    std::set<DmaBufSurfaceFeedbackRef*> m_refs;
};

DmaBufSurfaceFeedbackRef::DmaBufSurfaceFeedbackRef(DmaBufSurfaceFeedback* surfaceFeedback,
                                                   wl_resource* resource)
    : m_surfaceFeedback(surfaceFeedback)
    , m_resource(resource)
{
    m_surfaceFeedback->addRef(this);
}

DmaBufSurfaceFeedbackRef::~DmaBufSurfaceFeedbackRef()
{
    if (m_surfaceFeedback)
        m_surfaceFeedback->removeRef(this);
}

DmaBufFeedbackManager::DmaBufFeedbackManager(compositor::Compositor* compositor,
                                             render::DmaBufDevice* device)
    : m_compositor(compositor)
{
    size_t formatTableIndex = 0;

    for (const auto& [drmFormat, modifiers] : device->dmaBufFormats()) {
        std::map<size_t, uint64_t> modifierEntries;
        // The implicit modifier is always importable and always comes first.
        modifierEntries.emplace(formatTableIndex++, DRM_FORMAT_MOD_INVALID);
        m_formatTable.emplace_back(drmFormat, DRM_FORMAT_MOD_INVALID);

        for (uint64_t modifier : modifiers) {
            if (modifier == DRM_FORMAT_MOD_INVALID)
                continue;
            if (modifierBlockList().contains({ DRM_FORMAT_INVALID, modifier })
                || modifierBlockList().contains({ drmFormat, modifier })) {
                continue;
            }
            modifierEntries.emplace(formatTableIndex++, modifier);
            m_formatTable.emplace_back(drmFormat, modifier);
        }

        m_formatsAndModifiers.emplace(drmFormat, std::move(modifierEntries));
    }

    const dev_t mainDevice = device->dmaBufMainDevice();
    if (!mainDevice) {
        m_version = ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION;
        return;
    }

    m_formatTableFd = createFormatTable(m_formatTable);
    if (!m_formatTableFd.isValid()) {
        m_version = ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION;
        return;
    }
    m_formatTableSize = m_formatTable.size() * sizeof(DmaBufFeedbackFormat);

    auto tranche = std::make_unique<DmaBufFeedbackTranche>(mainDevice, TrancheFlags::kSampling,
                                                           m_formatsAndModifiers);
    m_defaultFeedback = std::make_unique<DmaBufFeedback>(mainDevice, std::move(tranche));
    m_scanoutDevice = device->dmaBufScanoutDevice();
    if (!m_scanoutDevice)
        m_scanoutDevice = mainDevice;

    m_version = ZWP_LINUX_BUFFER_PARAMS_V1_SET_SAMPLING_DEVICE_SINCE_VERSION;
}

DmaBufFeedbackManager::~DmaBufFeedbackManager()
{
    // Each surface feedback inerts its resources on the way out.
    m_surfaceFeedbacks.clear();
    for (compositor::Surface* surface : m_scanoutCandidates)
        surface->removeSurfaceObserver(this);
}

bool DmaBufFeedbackManager::isFormatSupported(uint32_t format) const
{
    return m_formatsAndModifiers.contains(format);
}

void DmaBufFeedbackManager::sendFormatsAndModifiers(wl_resource* resource) const
{
    for (const auto& [format, modifierEntries] : m_formatsAndModifiers) {
        zwp_linux_dmabuf_v1_send_format(resource, format);
        if (wl_resource_get_version(resource) >= ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION) {
            for (const auto& [tableIndex, modifier] : modifierEntries) {
                zwp_linux_dmabuf_v1_send_modifier(resource, format, modifier >> 32,
                                                  modifier & 0xffffffff);
            }
        }
    }
}

void DmaBufFeedbackManager::getDefaultFeedback(wl_client* client, wl_resource* dmaBufResource,
                                               uint32_t feedbackId)
{
    wl_resource* feedbackResource =
        wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface,
                           wl_resource_get_version(dmaBufResource), feedbackId);
    if (!feedbackResource) {
        wl_client_post_no_memory(client);
        return;
    }

    wl_resource_set_implementation(feedbackResource, &feedback_implementation, nullptr, nullptr);

    sendFeedback(m_defaultFeedback.get(), feedbackResource);
}

void DmaBufFeedbackManager::getSurfaceFeedback(wl_client* client, wl_resource* dmaBufResource,
                                               uint32_t feedbackId, wl_resource* surfaceResource)
{
    compositor::Surface* surface = surfaceFromResource(surfaceResource);
    if (!surface) {
        getDefaultFeedback(client, dmaBufResource, feedbackId);
        return;
    }

    auto it = m_surfaceFeedbacks.find(surface);
    if (it == m_surfaceFeedbacks.end()) {
        auto tranche = std::make_unique<DmaBufFeedbackTranche>(
            m_defaultFeedback->mainDeviceId(), TrancheFlags::kSampling, m_formatsAndModifiers);
        auto feedback = std::make_unique<DmaBufFeedback>(m_defaultFeedback->mainDeviceId(),
                                                         std::move(tranche));
        it = m_surfaceFeedbacks.emplace_hint(
            it, surface,
            std::make_unique<DmaBufSurfaceFeedback>(this, surface, std::move(feedback)));
    }
    DmaBufSurfaceFeedback* surfaceFeedback = it->second.get();
    surfaceFeedback->refresh();

    wl_resource* feedbackResource =
        wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface,
                           wl_resource_get_version(dmaBufResource), feedbackId);
    if (!feedbackResource) {
        wl_client_post_no_memory(client);
        return;
    }

    // The ref removes itself from the surface feedback when the resource dies,
    // which may in turn retire the surface feedback.
    setImplementation(feedbackResource, &feedback_implementation,
                      std::make_unique<DmaBufSurfaceFeedbackRef>(surfaceFeedback,
                                                                 feedbackResource));

    sendFeedback(surfaceFeedback->feedback(), feedbackResource);
}

void DmaBufFeedbackManager::setScanoutTargets(ScanoutTargetProvider provider)
{
    m_scanoutTargets = std::move(provider);
    refreshScanoutTranches();
}

void DmaBufFeedbackManager::setScanoutCandidate(compositor::Surface* surface, bool candidate)
{
    if (!surface)
        return;
    if (candidate ? !m_scanoutCandidates.insert(surface).second
                  : m_scanoutCandidates.erase(surface) == 0) {
        return;
    }
    // A surface that is no candidate any more may already be gone; it is only
    // touched while the set says it is alive.
    if (candidate)
        surface->addSurfaceObserver(this);
    else
        surface->removeSurfaceObserver(this);

    refreshScanoutTranche(surface);
}

bool DmaBufFeedbackManager::isScanoutCandidate(const compositor::Surface* surface) const
{
    return m_scanoutCandidates.contains(const_cast<compositor::Surface*>(surface));
}

void DmaBufFeedbackManager::onSurfaceDestroying(compositor::Surface* surface)
{
    m_scanoutCandidates.erase(surface);
}

void DmaBufFeedbackManager::refreshScanoutTranches()
{
    for (const auto& [surface, surfaceFeedback] : m_surfaceFeedbacks)
        surfaceFeedback->refresh();
}

void DmaBufFeedbackManager::refreshScanoutTranche(compositor::Surface* surface)
{
    for (const auto& [other, surfaceFeedback] : m_surfaceFeedbacks) {
        if (rootOf(other) == surface)
            surfaceFeedback->refresh();
    }
}

void DmaBufFeedbackManager::removeSurfaceFeedback(compositor::Surface* surface)
{
    m_surfaceFeedbacks.erase(surface);
}

void DmaBufFeedbackManager::sendSurfaceFeedback(DmaBufSurfaceFeedback* surfaceFeedback) const
{
    for (DmaBufSurfaceFeedbackRef* ref : surfaceFeedback->refs())
        sendFeedback(surfaceFeedback->feedback(), ref->resource());
}

std::unique_ptr<DmaBufFeedbackTranche> DmaBufFeedbackManager::makeScanoutTranche(
    const compositor::Surface* surface)
{
    const compositor::Surface* root = rootOf(surface);
    if (!m_defaultFeedback || !m_scanoutTargets || !isScanoutCandidate(root))
        return nullptr;

    const render::DmaBufScanoutTarget target = m_scanoutTargets(root);
    const render::DmaBufFormats& scanoutFormats = target.formats;
    IndexedDrmFormatsAndModifiers scanout;
    for (const auto& [format, modifierEntries] : m_formatsAndModifiers) {
        const auto planeIt = scanoutFormats.find(format);
        if (planeIt == scanoutFormats.end())
            continue;

        std::map<size_t, uint64_t> entries;
        if (target.foreign) {
            for (const uint64_t modifier : planeIt->second) {
                if (const auto index = tableIndex(format, modifier))
                    entries.emplace(*index, modifier);
            }
        } else if (modifierEntries.size() == 1 || planeIt->second.empty()) {
            // Only the implicit modifier on one side or the other: the driver
            // picks the layout, and a plane without IN_FORMATS takes what its
            // legacy format list implies.
            const auto it = modifierEntries.begin();
            entries.emplace(it->first, it->second);
        } else {
            // With explicit modifiers on both sides the implicit entry is left
            // out: a client picking it would get the driver's default layout,
            // which is the one that cannot be scanned out.
            for (const auto& [tableIndex, modifier] : modifierEntries) {
                if (modifier != DRM_FORMAT_MOD_INVALID
                    && std::find(planeIt->second.begin(), planeIt->second.end(), modifier)
                           != planeIt->second.end()) {
                    entries.emplace(tableIndex, modifier);
                }
            }
        }
        if (!entries.empty())
            scanout.emplace(format, std::move(entries));
    }
    if (scanout.empty())
        return nullptr;

    return std::make_unique<DmaBufFeedbackTranche>(
        target.device ? target.device : m_scanoutDevice,
        target.sampled ? TrancheFlags::kScanoutAndSampling : TrancheFlags::kScanout,
        std::move(scanout));
}

std::optional<size_t> DmaBufFeedbackManager::tableIndex(uint32_t format, uint64_t modifier)
{
    const std::pair entry(format, modifier);
    if (const auto it = std::find(m_formatTable.begin(), m_formatTable.end(), entry);
        it != m_formatTable.end())
        return static_cast<size_t>(it - m_formatTable.begin());
    // Tranches carry 16-bit indices.
    if (m_formatTable.size() > UINT16_MAX)
        return std::nullopt;

    // Appending keeps the indices clients already hold; every feedback carries
    // the table again.
    m_formatTable.push_back(entry);
    ScopedFd table = createFormatTable(m_formatTable);
    if (!table.isValid()) {
        m_formatTable.pop_back();
        return std::nullopt;
    }
    m_formatTableFd = std::move(table);
    m_formatTableSize = m_formatTable.size() * sizeof(DmaBufFeedbackFormat);
    return m_formatTable.size() - 1;
}

void DmaBufFeedbackManager::sendFeedback(const DmaBufFeedback* feedback,
                                         wl_resource* resource) const
{
    if (!feedback)
        return;

    // Later versions read the sampling flag of the tranches instead.
    if (wl_resource_get_version(resource)
        < ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SAMPLING_SINCE_VERSION) {
        wl_array mainDeviceBuf;
        wl_array_init(&mainDeviceBuf);
        auto* deviceIdPtr = static_cast<dev_t*>(wl_array_add(&mainDeviceBuf, sizeof(dev_t)));
        *deviceIdPtr = feedback->mainDeviceId();
        zwp_linux_dmabuf_feedback_v1_send_main_device(resource, &mainDeviceBuf);
        wl_array_release(&mainDeviceBuf);
    }

    zwp_linux_dmabuf_feedback_v1_send_format_table(resource, m_formatTableFd.get(),
                                                   m_formatTableSize);

    if (const DmaBufFeedbackTranche* scanout = feedback->scanoutTranche())
        sendTranche(scanout, resource);
    sendTranche(feedback->defaultTranche(), resource);

    zwp_linux_dmabuf_feedback_v1_send_done(resource);
}

void DmaBufFeedbackManager::sendTranche(const DmaBufFeedbackTranche* tranche,
                                        wl_resource* resource) const
{
    wl_array targetDeviceBuf;
    wl_array_init(&targetDeviceBuf);
    auto* deviceIdPtr = static_cast<dev_t*>(wl_array_add(&targetDeviceBuf, sizeof(dev_t)));
    *deviceIdPtr = tranche->targetDeviceId();
    zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(resource, &targetDeviceBuf);
    wl_array_release(&targetDeviceBuf);

    auto flags = static_cast<uint32_t>(tranche->flags());
    if (wl_resource_get_version(resource)
        < ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SAMPLING_SINCE_VERSION)
        flags &= ~static_cast<uint32_t>(TrancheFlags::kSampling);
    zwp_linux_dmabuf_feedback_v1_send_tranche_flags(resource, flags);

    wl_array formatsArray;
    wl_array_init(&formatsArray);
    for (const auto& [format, modifierEntries] : tranche->formatsAndModifiers()) {
        for (const auto& [tableIndex, modifier] : modifierEntries) {
            auto* formatIndexPtr =
                static_cast<uint16_t*>(wl_array_add(&formatsArray, sizeof(uint16_t)));
            *formatIndexPtr = static_cast<uint16_t>(tableIndex);
        }
    }
    zwp_linux_dmabuf_feedback_v1_send_tranche_formats(resource, &formatsArray);
    wl_array_release(&formatsArray);

    zwp_linux_dmabuf_feedback_v1_send_tranche_done(resource);
}

} // namespace orbital::wayland

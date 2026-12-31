// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ORBITAL_BACKEND_DRM_DRM_BACKEND_H_
#define ORBITAL_BACKEND_DRM_DRM_BACKEND_H_

#include "backend/drm/drm_output.h"
#include "base/signal.h"

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

struct gbm_device;

namespace orbital::render {
class EglRenderer;
}

namespace orbital::backend {

class AmdgpuBoost;
class CrossGpuBlitter;
class ForeignBufferCopier;
class DrmDevice;
class DrmDeviceApi;
class DrmOutput;
class DrmHotplugMonitor;
class Session;

class DrmBackend
{
public:
    explicit DrmBackend(Session *session);
    ~DrmBackend();

    DrmBackend(const DrmBackend &) = delete;
    DrmBackend &operator=(const DrmBackend &) = delete;

    // An empty `devicePath` picks the first card with atomic modesetting.
    bool open(const std::string &devicePath = {});

    bool createOutputs();
    bool tryNextConfigurationResources(DrmDeviceApi *failedDevice);
    bool finishConfigurationRetry(bool keep);
    void quarantineOutput(uint32_t connector);
    bool outputQuarantined(uint32_t connector) const
    {
        return m_quarantinedConnectors.contains(connector);
    }
    bool reprobe();
    void retainFlipEvent(std::unique_ptr<DrmOutput::FlipEvent> event);

    bool initRenderer();
    bool refreshDevices();
    std::vector<DrmOutput *> allOutputs(bool retiring = false) const;

    bool hasMonotonicPresentationClock() const { return m_monotonicPresentationClock; }

    int fd() const { return m_fd; }

    const std::string &devicePath() const { return m_devicePath; }

    std::string deviceKey() const;

    const std::string &driverName() const { return m_driverName; }

    uint64_t topologyEpoch() const { return m_topologyEpoch; }

    gbm_device *gbmDevice() const { return m_renderBackend ? m_renderBackend->gbmDevice() : m_gbm; }

    bool usesForeignRenderer() const { return m_renderBackend != nullptr; }
    const DrmBackend *renderDevice() const { return m_renderBackend ? m_renderBackend : this; }

    uint32_t format() const { return m_format; }

    Session *session() const { return m_session; }

    render::EglRenderer *renderer() const
    {
        return m_renderBackend ? m_renderBackend->renderer() : m_renderer.get();
    }

    // Valid between open() and destruction.
    DrmDeviceApi *device() const;

    // Created on first use. A failure is final until the next reprobe.
    CrossGpuBlitter *crossGpuBlitter();
    // Reads this GPU's own buffers for the rendering GPU. Created on first use.
    ForeignBufferCopier *foreignBufferCopier();
    CrossGpuBlitter *existingBlitter() const { return m_blitter.get(); }

    DrmOutput *primaryOutput() const
    {
        const auto outputs = allOutputs();
        return outputs.empty() ? nullptr : outputs.front();
    }

    const std::vector<std::unique_ptr<DrmOutput>> &outputs() const { return m_outputs; }

    const std::vector<std::unique_ptr<DrmOutput>> &retiringOutputs() const
    {
        return m_retiringOutputs;
    }

    void expectAnimation();

    base::Signal<> outputsInvalidated;
    void invalidateOutputsLater();

private:
    bool tryNextLocalConfigurationResources();
    bool finishLocalConfigurationRetry(bool keep);
    void invalidateOutputs();
    void stopWatching();
    void onDrmEvent();
    void onSessionActiveChanged(bool active);
    void closeDevice();
    void retireDevice();

    static void pageFlipHandler(int fd, unsigned int sequence, unsigned int tvSec,
                                unsigned int tvUsec, unsigned int crtcId, void *userData);

    Session *m_session = nullptr;
    DrmBackend *m_renderBackend = nullptr;
    bool m_autoDevices = false;
    int m_routeAlternative = 0;
    bool m_linearAttempt = false;
    int m_routeBeforeRetry = 0;
    std::vector<bool> m_linearBeforeRetry;
    std::vector<bool> m_gpuCopyBeforeRetry;
    std::vector<std::unique_ptr<DrmOutput>> m_outputsBeforeRetry;
    std::set<uint32_t> m_quarantinedConnectors;
    std::vector<std::unique_ptr<DrmBackend>> m_devices;
    std::vector<std::unique_ptr<DrmBackend>> m_retiredDevices;

    bool m_monotonicPresentationClock = false;
    int m_fd = -1;
    int m_deviceId = -1;
    std::string m_devicePath;
    std::string m_driverName;

    std::unique_ptr<DrmDevice> m_device;
    std::unique_ptr<AmdgpuBoost> m_boost;
    std::unique_ptr<CrossGpuBlitter> m_blitter;
    bool m_blitterFailed = false;
    std::shared_ptr<ForeignBufferCopier> m_copier;
    bool m_copierFailed = false;
    gbm_device *m_gbm = nullptr;
    uint32_t m_format = 0;

    int m_watch = 0;
    base::Subscription m_sessionActive;
    base::Subscription m_forwardInvalidation;
    std::vector<base::Subscription> m_hotplugSubscriptions;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    std::unique_ptr<render::EglRenderer> m_renderer;
    std::vector<std::unique_ptr<DrmOutput>> m_outputs;
    std::vector<std::unique_ptr<DrmOutput>> m_retiringOutputs;
    std::unique_ptr<DrmHotplugMonitor> m_hotplugMonitor;
    uint64_t m_topologyEpoch = 0;
    std::vector<std::unique_ptr<DrmOutput::FlipEvent>> m_retiredEvents;
};

} // namespace orbital::backend

#endif // ORBITAL_BACKEND_DRM_DRM_BACKEND_H_

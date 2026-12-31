#ifndef ORBITAL_WAYLAND_PROTOCOLS_DMABUF_SCANOUT_POLICY_H_
#define ORBITAL_WAYLAND_PROTOCOLS_DMABUF_SCANOUT_POLICY_H_

#include <set>

#include "base/signal.h"
#include "wm/window_observer.h"

namespace orbital::wm {
class Window;
class WindowManager;
}

namespace orbital::wayland {

class DmaBufFeedbackManager;

// Must be destroyed before the WindowManager it observes.
class DmaBufScanoutPolicy : public wm::WindowObserver
{
public:
    DmaBufScanoutPolicy(DmaBufFeedbackManager* manager, wm::WindowManager* windowManager);
    ~DmaBufScanoutPolicy() override;

    void onWindowStateTypeChanged(wm::Window* window, wm::WindowStateType oldType) override;
    void onWindowBoundsChanged(wm::Window* window, const base::Rect& oldBounds) override;

private:
    void onWindowAdded(wm::Window* window);
    void onWindowRemoved(wm::Window* window);
    void apply(wm::Window* window, bool removed);

    DmaBufFeedbackManager* const m_manager;
    wm::WindowManager* const m_windowManager;
    std::set<wm::Window*> m_windows;
    base::Subscription m_windowAdded;
    base::Subscription m_windowRemoved;
};

} // namespace orbital::wayland

#endif // ORBITAL_WAYLAND_PROTOCOLS_DMABUF_SCANOUT_POLICY_H_

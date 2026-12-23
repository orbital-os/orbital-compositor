// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ORBITAL_WAYLAND_WINDOW_HINTS_H
#define ORBITAL_WAYLAND_WINDOW_HINTS_H

#include <wayland-server-core.h>

namespace orbital::wm {
class WindowManager;
}

namespace orbital::wayland {

// With `windows`, managers hear the work areas of its outputs.
wl_global *createWindowHintsGlobal(wl_display *display, wm::WindowManager *windows = nullptr);

void sendInteractiveResize(wl_resource *surface, bool active);

} // namespace orbital::wayland

#endif
